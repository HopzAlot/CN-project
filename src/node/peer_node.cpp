#include "node/peer_node.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <set>

#include "common/constants.h"
#include "common/crc32.h"
#include "common/time_util.h"
#include "protocol/packet.h"
#include "storage/placement.h"
#include "transfer/chunk_sender.h"

namespace fs = std::filesystem;

static const size_t FILE_QUEUE_LOW = 32;
static const size_t EARLY_MAX = 512;
static const size_t INCOMING_MAX = 256;
static const uint64_t FILE_CHECK_MS = 1000;
// a file that has chunks with no copy and got no new chunk for this long is reported incomplete
static const uint64_t INCOMPLETE_AFTER_MS = 5000;
// right after our join the HAVE_MAPs of the others may still be on their way
static const uint64_t SETTLE_MS = 3000;

PeerNode::PeerNode(const std::string& name, int port, const std::string& dir)
    : name_(name), port_(port), dir_(dir) {}

PeerNode::~PeerNode() { crash(); }

void PeerNode::set_on_chat(Chat::ShowFn fn) { on_chat_ = fn; }
void PeerNode::set_on_notice(NoticeFn fn) { on_notice_ = fn; }
void PeerNode::set_on_history(Chat::HistoryFn fn) { on_history_ = fn; }
void PeerNode::set_loss_percent(int percent) {
    loss_ = percent;
    if (ch_) ch_->set_loss_percent(percent, 1);
}

void PeerNode::notice(const std::string& text) {
    if (on_notice_) on_notice_(text);
}

bool PeerNode::start(std::string& error) {
    if (started_) return true;
    if (!is_valid_peer_name(name_)) {
        error = "invalid name (1 to 20 printable characters, no spaces, not only digits)";
        return false;
    }
    if (!udp_open(port_, sock_)) {
        error = "cannot open UDP port " + std::to_string(port_);
        return false;
    }
    port_ = udp_local_port(sock_);
    if (!build(make_peer_id(), error)) {
        udp_close(sock_);
        sock_ = INVALID_SOCK;
        return false;
    }
    started_ = true;
    return true;
}

bool PeerNode::build(uint32_t id, std::string& error) {
    id_ = id;
    std::error_code ec;
    fs::create_directories(dir_ + "/chunks", ec);
    fs::create_directories(dir_ + "/downloads", ec);
    if (ec) {
        error = "cannot create folder " + dir_;
        return false;
    }
    store_.reset(new ChunkStore(dir_ + "/chunks"));
    storage_.reset(new StorageManager(id_, *store_));
    storage_->load_from_disk();
    table_.reset(new PeerTable());
    ch_.reset(new ReliableChannel(sock_, id_));
    mem_.reset(new Membership(*ch_, *storage_, *table_, id_, name_, port_));
    chat_.reset(new Chat(*ch_, *table_, id_));
    dl_.reset(new Downloader());

    if (loss_ > 0) ch_->set_loss_percent(loss_, 1);
    chat_->set_on_chat(on_chat_);
    chat_->set_on_history(on_history_);
    chat_->set_my_name(name_);
    mem_->set_on_peer_joining([this](uint32_t peer) { chat_->peer_joining(peer); });
    mem_->set_on_copy_actions([this](const std::vector<CopyAction>& plan) {
        std::lock_guard<std::mutex> lock(mu_);
        for (const CopyAction& a : plan) jobs_.push_back(Job{a.to, a.file_id, a.index, MSG_CHUNK_STORE, {}});
    });
    ch_->set_on_message([this](const Delivered& d) { on_message(d); });
    ch_->set_on_unreachable([this](const std::string& ip, int p) { mem_->handle_unreachable(ip, p); });

    if (!ch_->start() || !mem_->start()) {
        error = "cannot start the network threads";
        return false;
    }
    running_ = true;
    pump_ = std::thread(&PeerNode::pump_loop, this);
    return true;
}

void PeerNode::teardown(bool leave) {
    if (!ch_) return;
    if (leave) mem_->leave();
    if (running_.exchange(false) && pump_.joinable()) pump_.join();
    mem_->stop();
    ch_->stop();
    dl_.reset();
    chat_.reset();
    mem_.reset();
    ch_.reset();
    table_.reset();
    storage_.reset();
    store_.reset();
    {
        std::lock_guard<std::mutex> lock(mu_);
        jobs_.clear();
        local_.clear();
        downloading_ = false;
        uploads_.clear();
        pending_.clear();
        incomplete_.clear();
    }
    incoming_.clear();
    early_.clear();
    watch_.clear();
    next_file_check_ms_ = 0;
}

bool PeerNode::join(const std::string& ip, int port, std::string& error) {
    if (!started_) {
        error = "not started";
        return false;
    }
    for (int attempt = 1; attempt <= JOIN_MAX_TRIES; attempt++) {
        if (!ch_ && !build(make_peer_id(), error)) return false;
        if (mem_->join(ip, port, JOIN_TIMEOUT_MS)) {
            joined_ms_ = now_ms();
            chat_->request_history(ip, port);
            return true;
        }
        teardown(false);
    }
    error = "no answer from " + ip + ":" + std::to_string(port) + " after " +
            std::to_string(JOIN_MAX_TRIES) + " tries";
    return false;
}

void PeerNode::stop() {
    if (!started_) return;
    started_ = false;
    teardown(true);
    udp_close(sock_);
    sock_ = INVALID_SOCK;
}

void PeerNode::crash() {
    if (!started_) return;
    started_ = false;
    teardown(false);
    udp_close(sock_);
    sock_ = INVALID_SOCK;
}

bool PeerNode::chat_all(const std::string& text, std::string& error) {
    if (!started_ || !chat_) {
        error = "not started";
        return false;
    }
    return chat_->send_all(text, error);
}

bool PeerNode::chat_private(const std::string& to, const std::string& text, std::string& error) {
    if (!started_ || !chat_) {
        error = "not started";
        return false;
    }
    return chat_->send_private(to, text, error);
}

void PeerNode::on_message(const Delivered& d) {
    if (mem_->handle(d)) return;
    if (chat_->handle(d)) return;
    on_file_message(d);
}

bool PeerNode::find_file(uint32_t file_id, FileAnnounceMsg& out) const {
    for (const FileAnnounceMsg& f : storage_->list_files())
        if (f.file_id == file_id) {
            out = f;
            return true;
        }
    return false;
}

void PeerNode::send_to(uint32_t peer, uint8_t type, const std::vector<uint8_t>& payload) {
    PeerEntry p;
    if (!table_->find(peer, p)) return;
    ch_->send_reliable(p.ip, p.port, stream_of(type), type, payload);
}

void PeerNode::send_everyone(uint8_t type, const std::vector<uint8_t>& payload) {
    for (uint32_t peer : table_->ids()) send_to(peer, type, payload);
}

void PeerNode::save_and_tell(uint32_t file_id, uint32_t chunk, const std::vector<uint8_t>& data) {
    if (!storage_->store_chunk(file_id, chunk, data)) return;
    std::vector<uint8_t> p;
    encode_chunk_ref(ChunkRefMsg{file_id, chunk}, p);
    send_everyone(MSG_HAVE, p);
}

void PeerNode::on_chunk_store(const Delivered& d) {
    ChunkDataMsg m;
    if (!decode_chunk_data(d.payload.data(), d.payload.size(), m)) return;
    FileAnnounceMsg f;
    if (!find_file(m.file_id, f)) {
        // the chunk overtook its FILE_ANNOUNCE (other stream), keep it for later
        if (early_.size() < EARLY_MAX) early_.push_back(d);
        return;
    }
    if (m.chunk_index >= f.chunk_count) return;
    Key k(m.file_id, m.chunk_index);
    if (incoming_.size() >= INCOMING_MAX && !incoming_.count(k)) incoming_.erase(incoming_.begin());
    std::unique_ptr<ChunkAssembler>& a = incoming_[k];
    if (!a) {
        uint64_t left = f.size - (uint64_t)m.chunk_index * CHUNK_SIZE;
        a.reset(new ChunkAssembler((uint32_t)(left < CHUNK_SIZE ? left : CHUNK_SIZE)));
    }
    if (!a->add(m) || !a->complete()) return;
    if (a->crc_ok()) save_and_tell(m.file_id, m.chunk_index, a->data());
    incoming_.erase(k);
}

void PeerNode::on_file_message(const Delivered& d) {
    const uint8_t* p = d.payload.data();
    size_t n = d.payload.size();
    if (d.type == MSG_FILE_ANNOUNCE) {
        FileAnnounceMsg f;
        if (!decode_file_announce(p, n, f)) return;
        FileAnnounceMsg known;
        bool is_new = !find_file(f.file_id, known);
        storage_->on_file_announce(f);
        // chunks of this file on our disk from before a restart: the HAVE_MAPs sent when the
        // WELCOME arrived could not include it (the file was not known yet), so send them now
        HaveMapMsg m;
        std::vector<uint8_t> map;
        if (is_new && storage_->make_have_map(f.file_id, m) &&
            std::any_of(m.bitmap.begin(), m.bitmap.end(), [](uint8_t b) { return b != 0; }) &&
            encode_have_map(m, map))
            send_everyone(MSG_HAVE_MAP, map);
        std::vector<Delivered> waiting;
        waiting.swap(early_);
        for (const Delivered& w : waiting) on_chunk_store(w);
    } else if (d.type == MSG_HAVE_MAP) {
        HaveMapMsg m;
        if (decode_have_map(p, n, m) && m.peer_id == d.sender_id) storage_->on_have_map(m);
    } else if (d.type == MSG_CHUNK_STORE) {
        on_chunk_store(d);
    } else if (d.type == MSG_CHUNK_DATA) {
        ChunkDataMsg m;
        if (decode_chunk_data(p, n, m)) dl_->on_chunk_data(d.sender_id, m, now_ms());
    } else {
        ChunkRefMsg r;
        if (!decode_chunk_ref(p, n, r)) return;
        if (d.type == MSG_HAVE) {
            storage_->on_have(d.sender_id, r.file_id, r.chunk_index);
            upload_confirmed(d.sender_id, r.file_id, r.chunk_index);
            dl_->on_holder_added(r.file_id, r.chunk_index, d.sender_id, now_ms());
        } else if (d.type == MSG_CHUNK_ERR) {
            dl_->on_chunk_err(d.sender_id, r, now_ms());
        } else if (d.type == MSG_CHUNK_REQUEST) {
            if (store_->has(r.file_id, r.chunk_index)) {
                std::lock_guard<std::mutex> lock(mu_);
                jobs_.push_front(Job{d.sender_id, r.file_id, r.chunk_index, MSG_CHUNK_DATA, {}});
            } else {
                send_to(d.sender_id, MSG_CHUNK_ERR, d.payload);
            }
        }
    }
}

void PeerNode::send_jobs() {
    std::deque<Job> todo;
    {
        std::lock_guard<std::mutex> lock(mu_);
        todo.swap(jobs_);
    }
    std::deque<Job> later;
    for (Job& j : todo) {
        PeerEntry p;
        if (!table_->find(j.to, p)) continue;
        if (ch_->queued(p.ip, p.port, STREAM_FILE) >= FILE_QUEUE_LOW) {
            later.push_back(std::move(j));
            continue;
        }
        if (j.data.empty() && !storage_->load_chunk(j.file_id, j.chunk, j.data)) {
            // missing or damaged on disk: tell the requester now, so it asks another holder
            if (j.type == MSG_CHUNK_DATA) {
                std::vector<uint8_t> ref;
                encode_chunk_ref(ChunkRefMsg{j.file_id, j.chunk}, ref);
                send_to(j.to, MSG_CHUNK_ERR, ref);
            }
            continue;
        }
        std::vector<std::vector<uint8_t>> payloads;
        if (!make_chunk_payloads(j.file_id, j.chunk, j.data.data(), j.data.size(), payloads)) continue;
        for (const auto& pl : payloads) send_to(j.to, j.type, pl);
    }
    std::lock_guard<std::mutex> lock(mu_);
    jobs_.insert(jobs_.end(), std::make_move_iterator(later.begin()), std::make_move_iterator(later.end()));
}

void PeerNode::feed_local() {
    std::deque<Key> todo;
    {
        std::lock_guard<std::mutex> lock(mu_);
        todo.swap(local_);
    }
    for (const Key& k : todo) {
        std::vector<uint8_t> data;
        std::vector<std::vector<uint8_t>> payloads;
        if (!storage_->load_chunk(k.first, k.second, data) ||
            !make_chunk_payloads(k.first, k.second, data.data(), data.size(), payloads)) {
            dl_->on_chunk_err(id_, ChunkRefMsg{k.first, k.second}, now_ms());
            continue;
        }
        for (const auto& pl : payloads) {
            ChunkDataMsg m;
            if (decode_chunk_data(pl.data(), pl.size(), m)) dl_->on_chunk_data(id_, m, now_ms());
        }
    }
}

void PeerNode::check_download() {
    bool active;
    FileAnnounceMsg f;
    {
        std::lock_guard<std::mutex> lock(mu_);
        active = downloading_;
        f = current_;
    }
    if (!active) return;
    DownloadState st = dl_->state();
    if (st == DL_DONE) {
        std::vector<uint8_t> data;
        if (!dl_->take_file(data)) return;
        std::string path = dir_ + "/downloads/" + f.name;
        std::ofstream out(path, std::ios::binary);
        out.write((const char*)data.data(), (std::streamsize)data.size());
        bool ok = out.good();
        DownloadStats s = dl_->stats();
        {
            std::lock_guard<std::mutex> lock(mu_);
            downloading_ = false;
            result_.swap(data);
        }
        notice(ok ? "downloaded " + f.name + " to " + path + " in " +
                        std::to_string(s.end_ms - s.start_ms) + " ms"
                  : "downloaded " + f.name + " but could not write " + path);
    } else if (st == DL_FAILED) {
        {
            std::lock_guard<std::mutex> lock(mu_);
            downloading_ = false;
        }
        notice("download of " + f.name + " failed: " + dl_->fail_reason());
    }
}

void PeerNode::pump_loop() {
    std::map<uint32_t, std::string> known;
    while (running_) {
        std::map<uint32_t, std::string> current;
        for (const PeerEntry& p : table_->list()) current[p.id] = p.name;
        for (const auto& old : known)
            if (!current.count(old.first)) {
                dl_->on_peer_dead(old.first, now_ms());
                notice(old.second + " left the group");
                upload_peer_left(old.first, old.second);
            }
        for (const auto& now : current)
            if (!known.count(now.first)) notice(now.second + " joined the group");
        known.swap(current);

        send_jobs();
        feed_local();
        dl_->tick(now_ms());
        check_download();
        check_files(now_ms());
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

bool PeerNode::share(const std::string& path, std::string& error) {
    if (!started_) {
        error = "not started";
        return false;
    }
    std::error_code ec;
    if (!fs::is_regular_file(path, ec)) {
        error = "not a file: " + path;
        return false;
    }
    std::string file_name = fs::path(path).filename().string();
    if (!is_safe_file_name(file_name)) {
        error = "file name not allowed: " + file_name;
        return false;
    }
    uint64_t size = (uint64_t)fs::file_size(path, ec);
    if (ec || size == 0 || size > (uint64_t)FILE_CHUNKS_MAX * CHUNK_SIZE) {
        error = "file must be 1 byte to " + std::to_string((uint64_t)FILE_CHUNKS_MAX * CHUNK_SIZE / (1000 * 1000)) + " MB";
        return false;
    }
    if (storage_->peers().size() < (size_t)REPLICATION) {
        error = "need at least " + std::to_string(REPLICATION) + " peers that are known to storage, wait a few seconds after joining";
        return false;
    }

    std::vector<uint8_t> content((size_t)size);
    std::ifstream in(path, std::ios::binary);
    in.read((char*)content.data(), (std::streamsize)size);
    if (!in) {
        error = "cannot read " + path;
        return false;
    }
    uint32_t file_crc = crc32(content.data(), content.size());
    for (const FileAnnounceMsg& known : storage_->list_files())
        if (known.name == file_name) {
            if (known.size == size && known.file_crc == file_crc) return resume_share(known, content, error);
            error = "another file named " + file_name + " is already shared (different content)";
            return false;
        }

    std::mt19937 rng((unsigned)std::random_device()() ^ id_);
    FileAnnounceMsg f;
    FileAnnounceMsg dummy;
    do {
        f.file_id = (uint32_t)rng();
    } while (f.file_id == 0 || find_file(f.file_id, dummy));
    f.name = file_name;
    f.size = size;
    f.chunk_count = chunks_for_size(size);
    f.file_crc = file_crc;
    std::vector<uint8_t> ann;
    if (!encode_file_announce(f, ann)) {
        error = "file cannot be announced";
        return false;
    }
    storage_->on_file_announce(f);
    send_everyone(MSG_FILE_ANNOUNCE, ann);

    std::vector<std::vector<uint32_t>> holders;
    if (!storage_->place_file(f.file_id, holders)) {
        error = "not enough peers to place the chunks";
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(mu_);
        Upload& u = uploads_[f.file_id];
        u.name = f.name;
        u.chunk_count = f.chunk_count;
        for (uint32_t i = 0; i < holders.size(); i++) {
            u.planned[i] = holders[i];
            for (uint32_t h : holders[i])
                if (h != id_) pending_[Key(f.file_id, i)].insert(h);
        }
    }
    for (uint32_t i = 0; i < holders.size(); i++) {
        size_t from = (size_t)i * CHUNK_SIZE;
        size_t to = std::min(content.size(), from + (size_t)CHUNK_SIZE);
        std::vector<uint8_t> chunk(content.begin() + from, content.begin() + to);
        for (uint32_t h : holders[i]) {
            if (h == id_) {
                save_and_tell(f.file_id, i, chunk);
            } else {
                std::lock_guard<std::mutex> lock(mu_);
                jobs_.push_back(Job{h, f.file_id, i, MSG_CHUNK_STORE, chunk});
            }
        }
    }
    // keep the file until every holder confirmed, a chunk may have to go to another peer
    std::lock_guard<std::mutex> lock(mu_);
    auto up = uploads_.find(f.file_id);
    if (up != uploads_.end()) up->second.content.swap(content);
    return true;
}

static bool file_has_pending(const std::map<std::pair<uint32_t, uint32_t>, std::set<uint32_t>>& pending,
                             uint32_t file_id) {
    auto it = pending.lower_bound(std::make_pair(file_id, 0u));
    return it != pending.end() && it->first.first == file_id;
}

// The same file was shared before (by us before a restart, or by anyone): send again only the chunks
// no peer holds, so a share cut short by quit or crash can be completed. Same file id, no announce.
bool PeerNode::resume_share(const FileAnnounceMsg& f, std::vector<uint8_t>& content, std::string& error) {
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (uploads_.count(f.file_id)) {
            error = f.name + " is still being shared, wait for the 'shared' notice";
            return false;
        }
    }
    if (joined_ms_ != 0 && now_ms() - joined_ms_ < SETTLE_MS) {
        error = "joined just now, wait a few seconds until the others have said which chunks they hold";
        return false;
    }
    std::vector<uint32_t> missing;
    for (uint32_t i = 0; i < f.chunk_count; i++)
        if (storage_->holders(f.file_id, i).empty()) missing.push_back(i);
    if (missing.empty()) {
        error = f.name + " is already shared and complete, every chunk has a copy";
        return false;
    }
    std::vector<uint32_t> live = storage_->peers();
    std::vector<std::pair<uint32_t, std::vector<uint32_t>>> plan;   // chunk -> its new holders
    for (uint32_t i : missing) {
        std::vector<uint32_t> h;
        if (!choose_holders(f.file_id, i, live, h)) {
            error = "not enough peers to place the chunks";
            return false;
        }
        plan.push_back(std::make_pair(i, h));
    }
    notice("resuming " + f.name + ": " + std::to_string(missing.size()) + " of " +
           std::to_string(f.chunk_count) + " chunks had no copy, sending them again");
    std::vector<std::pair<uint32_t, std::vector<uint8_t>>> keep_here;
    {
        std::lock_guard<std::mutex> lock(mu_);
        Upload& u = uploads_[f.file_id];
        u.name = f.name;
        u.chunk_count = f.chunk_count;
        for (const auto& c : plan) {
            size_t from = (size_t)c.first * CHUNK_SIZE;
            size_t to = std::min(content.size(), from + (size_t)CHUNK_SIZE);
            std::vector<uint8_t> chunk(content.begin() + from, content.begin() + to);
            u.planned[c.first] = c.second;
            for (uint32_t h : c.second) {
                if (h == id_) {
                    keep_here.push_back(std::make_pair(c.first, chunk));
                } else {
                    pending_[Key(f.file_id, c.first)].insert(h);
                    jobs_.push_back(Job{h, f.file_id, c.first, MSG_CHUNK_STORE, chunk});
                }
            }
        }
        // keep the file until every holder confirmed, a chunk may have to go to another peer
        u.content.swap(content);
    }
    for (const auto& k : keep_here) save_and_tell(f.file_id, k.first, k.second);
    std::string text;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!file_has_pending(pending_, f.file_id)) text = finish_upload_locked(f.file_id);
    }
    if (!text.empty()) notice(text);
    return true;
}

// Called with mu_ held, once no copy of file_id is waiting for a HAVE. Returns the notice.
std::string PeerNode::finish_upload_locked(uint32_t file_id) {
    auto it = uploads_.find(file_id);
    if (it == uploads_.end()) return "";
    const Upload& u = it->second;
    std::string text = u.short_chunks.empty()
        ? u.name + " shared: all " + std::to_string(u.chunk_count) + " chunks stored on " +
              std::to_string(REPLICATION) + " peers each"
        : u.name + " shared, but " + std::to_string(u.short_chunks.size()) + " of " +
              std::to_string(u.chunk_count) + " chunks have fewer than " + std::to_string(REPLICATION) +
              " copies (a holder left)";
    uploads_.erase(it);
    return text;
}

void PeerNode::upload_confirmed(uint32_t holder, uint32_t file_id, uint32_t chunk) {
    std::string text;
    {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = pending_.find(Key(file_id, chunk));
        if (it == pending_.end() || !it->second.erase(holder)) return;
        if (!it->second.empty()) return;
        pending_.erase(it);
        if (!file_has_pending(pending_, file_id)) text = finish_upload_locked(file_id);
    }
    if (!text.empty()) notice(text);
}

// A holder left while one of our shares was still running. A chunk it was planned to hold is
// one copy short, and the copy that is left is safe only if its holder already has it:
// - we hold the chunk ourselves: re-replication copies it from our disk, nothing extra;
// - the leaver never confirmed it, or it did but the other holder has not confirmed yet: the
//   other holder may not have it, so nobody could copy it. We send it again from the file we
//   still keep, to the live peer with the fewest chunks of that file.
void PeerNode::upload_peer_left(uint32_t peer, const std::string& name) {
    std::map<uint32_t, std::vector<uint32_t>> missed;     // file -> chunks to send again
    std::map<uint32_t, size_t> unstored;                  // file -> chunks the peer never confirmed
    {
        std::lock_guard<std::mutex> lock(mu_);
        for (const auto& up : uploads_) {
            for (const auto& pc : up.second.planned) {
                if (std::find(pc.second.begin(), pc.second.end(), peer) == pc.second.end()) continue;
                auto it = pending_.find(Key(up.first, pc.first));
                if (it == pending_.end()) continue;       // every holder confirmed: re-replication's job
                if (it->second.erase(peer)) unstored[up.first]++;
                missed[up.first].push_back(pc.first);     // the leaver or the other holder is unconfirmed
                if (it->second.empty()) pending_.erase(it);
            }
        }
    }
    if (missed.empty()) return;

    std::vector<uint32_t> live = table_->ids();
    live.push_back(id_);
    live.erase(std::remove(live.begin(), live.end(), peer), live.end());
    std::sort(live.begin(), live.end());

    std::vector<std::string> texts;
    for (const auto& m : missed) {
        uint32_t file_id = m.first;
        FileAnnounceMsg f;
        if (!find_file(file_id, f)) continue;

        // who should get each lost copy: 0 = nobody can, decided outside the lock
        std::map<uint32_t, size_t> load;           // sorted by id, so ties go to the lowest id
        for (uint32_t p : live) load[p] = 0;
        for (uint32_t i = 0; i < f.chunk_count; i++)
            for (uint32_t h : storage_->holders(file_id, i))
                if (load.count(h)) load[h]++;
        std::vector<std::pair<uint32_t, uint32_t>> targets;   // chunk -> new holder
        for (uint32_t chunk : m.second) {
            std::vector<uint32_t> has = storage_->holders(file_id, chunk);
            has.erase(std::remove(has.begin(), has.end(), peer), has.end());
            if (std::find(has.begin(), has.end(), id_) != has.end()) continue;   // re-replication's job
            uint32_t best = 0;
            bool found = false;
            for (const auto& kv : load) {
                if (std::find(has.begin(), has.end(), kv.first) != has.end()) continue;
                if (!found || kv.second < load[best]) {
                    found = true;
                    best = kv.first;
                }
            }
            if (found) load[best]++;
            targets.push_back(std::make_pair(chunk, found ? best : 0));
        }

        std::vector<std::pair<uint32_t, std::vector<uint8_t>>> keep_here;
        size_t resent = 0;
        {
            std::lock_guard<std::mutex> lock(mu_);
            auto up = uploads_.find(file_id);
            if (up == uploads_.end()) continue;
            Upload& u = up->second;
            for (const auto& t : targets) {
                size_t from = (size_t)t.first * CHUNK_SIZE;
                if (t.second == 0 || from >= u.content.size()) {
                    u.short_chunks.insert(t.first);
                    continue;
                }
                size_t to = std::min(u.content.size(), from + (size_t)CHUNK_SIZE);
                std::vector<uint8_t> chunk(u.content.begin() + from, u.content.begin() + to);
                resent++;
                u.planned[t.first].push_back(t.second);
                if (t.second == id_) {
                    keep_here.push_back(std::make_pair(t.first, std::move(chunk)));
                } else {
                    pending_[Key(file_id, t.first)].insert(t.second);
                    jobs_.push_back(Job{t.second, file_id, t.first, MSG_CHUNK_STORE, std::move(chunk)});
                }
            }
            size_t never = unstored.count(file_id) ? unstored[file_id] : 0;
            std::string text = u.name + ": " + name + " left " +
                               (never > 0 ? "before storing " + std::to_string(never) + " chunks" : "during the share");
            if (resent > 0) text += ", sending " + std::to_string(resent) + " chunks again to other peers";
            texts.push_back(text);
            if (!file_has_pending(pending_, file_id)) texts.push_back(finish_upload_locked(file_id));
        }
        for (const auto& k : keep_here) save_and_tell(file_id, k.first, k.second);
    }
    for (const std::string& t : texts)
        if (!t.empty()) notice(t);
}

size_t PeerNode::upload_pending() const {
    std::lock_guard<std::mutex> lock(mu_);
    size_t n = 0;
    for (const auto& kv : pending_) n += kv.second.size();
    return n;
}

void PeerNode::check_files(uint64_t now) {
    if (now < next_file_check_ms_) return;
    next_file_check_ms_ = now + FILE_CHECK_MS;
    for (const FileAnnounceMsg& f : storage_->list_files()) {
        uint32_t available = 0;
        for (uint32_t i = 0; i < f.chunk_count; i++)
            if (!storage_->holders(f.file_id, i).empty()) available++;
        auto found = watch_.find(f.file_id);
        if (found == watch_.end()) {
            FileWatch fresh;
            fresh.last_progress_ms = now;
            found = watch_.insert(std::make_pair(f.file_id, fresh)).first;
        }
        FileWatch& w = found->second;
        if (available > w.available) w.last_progress_ms = now;
        w.available = available;
        if (available == f.chunk_count) {
            if (w.reported) {
                {
                    std::lock_guard<std::mutex> lock(mu_);
                    incomplete_.erase(f.file_id);
                }
                notice(f.name + " is complete again, every chunk has a copy");
            }
            w.reported = false;
            w.seen_complete = true;
        } else if (!w.reported && (w.seen_complete || now - w.last_progress_ms >= INCOMPLETE_AFTER_MS)) {
            // either chunks were lost (all their holders left), or the upload stopped half way
            {
                std::lock_guard<std::mutex> lock(mu_);
                incomplete_.insert(f.file_id);
            }
            notice(f.name + " is incomplete: " + std::to_string(f.chunk_count - available) + " of " +
                   std::to_string(f.chunk_count) + " chunks have no copy, a download will fail");
            w.reported = true;
        }
    }
}

bool PeerNode::download(const std::string& what, std::string& error, bool use_own_chunks) {
    if (!started_) {
        error = "not started";
        return false;
    }
    std::vector<FileAnnounceMsg> all = storage_->list_files();
    std::vector<FileAnnounceMsg> match;
    bool digits = !what.empty() && std::all_of(what.begin(), what.end(), [](char c) { return c >= '0' && c <= '9'; });
    for (const FileAnnounceMsg& f : all)
        if (f.name == what || (digits && std::to_string(f.file_id) == what)) match.push_back(f);
    if (match.empty()) {
        error = "no such file: " + what;
        return false;
    }
    if (match.size() > 1) {
        error = "several files are called " + what + ", use the file id from 'files'";
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (downloading_) {
            error = "a download is already running";
            return false;
        }
    }
    FileAnnounceMsg f = match[0];
    std::vector<std::vector<uint32_t>> holders;
    uint32_t missing = 0;
    for (uint32_t i = 0; i < f.chunk_count; i++) {
        holders.push_back(storage_->holders(f.file_id, i));
        if (!use_own_chunks) holders.back().erase(std::remove(holders.back().begin(), holders.back().end(), id_), holders.back().end());
        if (holders.back().empty()) missing++;
    }
    if (missing > 0) {
        bool lost;
        {
            std::lock_guard<std::mutex> lock(mu_);
            lost = incomplete_.count(f.file_id) > 0;
        }
        // not reported yet: the chunk maps may still be coming (after a join) or the upload is still running
        if (!lost)
            error = "holders of " + f.name + " are not known yet, try again in a few seconds";
        else
            error = f.name + " is incomplete: " + std::to_string(missing) + " of " + std::to_string(f.chunk_count) +
                    " chunks have no copy (their holders left), whoever has the file must share it again";
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(mu_);
        current_ = f;
        downloading_ = true;
    }
    bool ok = dl_->start(f, holders, [this](uint32_t peer, uint32_t file, uint32_t chunk) {
        if (peer == id_) {
            std::lock_guard<std::mutex> lock(mu_);
            local_.push_back(Key(file, chunk));
            return true;
        }
        PeerEntry p;
        if (!table_->find(peer, p)) return false;
        std::vector<uint8_t> payload;
        encode_chunk_ref(ChunkRefMsg{file, chunk}, payload);
        return ch_->send_reliable(p.ip, p.port, STREAM_FILE, MSG_CHUNK_REQUEST, payload);
    }, now_ms());
    if (!ok) {
        std::lock_guard<std::mutex> lock(mu_);
        downloading_ = false;
        error = "download could not start";
        return false;
    }
    return true;
}

std::vector<PeerEntry> PeerNode::peers() const {
    return table_ ? table_->list() : std::vector<PeerEntry>();
}

std::vector<FileAnnounceMsg> PeerNode::files() const {
    return storage_ ? storage_->list_files() : std::vector<FileAnnounceMsg>();
}

size_t PeerNode::chunks_on_disk() const { return store_ ? store_->list().size() : 0; }

size_t PeerNode::live_holders(uint32_t file_id, uint32_t chunk) const {
    if (!storage_) return 0;
    std::vector<uint32_t> h = storage_->holders(file_id, chunk);
    // during our own share the map also lists the planned holders, do not count one before its HAVE
    std::lock_guard<std::mutex> lock(mu_);
    auto it = pending_.find(Key(file_id, chunk));
    if (it == pending_.end()) return h.size();
    size_t n = 0;
    for (uint32_t p : h)
        if (!it->second.count(p)) n++;
    return n;
}

TransportStats PeerNode::transport_stats() const {
    return ch_ ? ch_->stats() : TransportStats();
}

DownloadInfo PeerNode::download_info() const {
    DownloadInfo info;
    if (!dl_) return info;
    info.state = dl_->state();
    info.file_id = dl_->file_id();
    dl_->progress(info.done, info.total);
    info.reason = dl_->fail_reason();
    std::lock_guard<std::mutex> lock(mu_);
    info.name = current_.name;
    return info;
}

DownloadStats PeerNode::download_stats() const {
    return dl_ ? dl_->stats() : DownloadStats();
}

bool PeerNode::take_downloaded(std::vector<uint8_t>& out) {
    std::lock_guard<std::mutex> lock(mu_);
    if (result_.empty()) return false;
    out.swap(result_);
    return true;
}
