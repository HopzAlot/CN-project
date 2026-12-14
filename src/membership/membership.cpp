#include "membership/membership.h"

#include <algorithm>
#include <chrono>
#include <random>

#include "common/constants.h"
#include "common/log.h"
#include "common/time_util.h"
#include "membership/ip_util.h"
#include "protocol/control_messages.h"
#include "protocol/header.h"
#include "protocol/packet.h"

// A WELCOME is only believed from an address we sent a JOIN to, and only this long after.
static const uint64_t WELCOME_ACCEPT_MS = 30000;
// How long the table of "when did I last JOIN this address" keeps an entry.
static const uint64_t JOIN_MEMORY_MS = 60000;
// leave() waits this long for the LEAVE ACKs.
static const int LEAVE_WAIT_MS = 500;

uint32_t make_peer_id() {
    static std::mutex mu;
    static std::mt19937 rng((std::random_device())() ^ (uint32_t)now_ms());
    std::lock_guard<std::mutex> lock(mu);
    uint32_t id = 0;
    while (id == 0) id = (uint32_t)rng();
    return id;
}

bool is_valid_peer_name(const std::string& name) {
    if (name.empty() || name.size() > PEER_NAME_MAX) return false;
    bool all_digits = true;
    for (size_t i = 0; i < name.size(); i++) {
        unsigned char c = (unsigned char)name[i];
        if (c < 0x21 || c > 0x7E) return false;     // no space, no control, no non-ASCII
        if (c < '0' || c > '9') all_digits = false;
    }
    return !all_digits;
}

static bool is_membership_type(uint8_t t) {
    return t == MSG_JOIN || t == MSG_WELCOME || t == MSG_HEARTBEAT || t == MSG_LEAVE;
}

static bool any_bit(const std::vector<uint8_t>& bitmap) {
    for (size_t i = 0; i < bitmap.size(); i++)
        if (bitmap[i] != 0) return true;
    return false;
}

Membership::Membership(ReliableChannel& channel, StorageManager& storage, PeerTable& table,
                       uint32_t my_id, const std::string& my_name, int my_port)
    : ch_(channel), storage_(storage), table_(table), my_id_(my_id), my_name_(my_name),
      my_port_(my_port), running_(false) {}

Membership::~Membership() { stop(); }

void Membership::set_on_peer_joining(JoiningFn fn) { on_joining_ = fn; }

void Membership::set_on_copy_actions(CopyFn fn) {
    std::lock_guard<std::mutex> lock(mu_);
    on_copy_ = fn;
}

bool Membership::start() {
    if (running_.exchange(true)) return false;
    timer_ = std::thread(&Membership::timer_loop, this);
    return true;
}

void Membership::stop() {
    running_ = false;
    if (timer_.joinable()) timer_.join();
}

void Membership::timer_loop() {
    while (running_) {
        tick(now_ms());
        for (int waited = 0; waited < HEARTBEAT_MS && running_; waited += 50)
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

// ---------------------------------------------------------------- sending

bool Membership::send_join(const std::string& ip, int port) {
    HelloMsg h;
    h.name = my_name_;
    h.port = (uint16_t)my_port_;
    std::vector<uint8_t> payload;
    if (!encode_hello(h, payload)) return false;
    {
        std::lock_guard<std::mutex> lock(mu_);
        join_sent_at_[Addr(ip, port)] = now_ms();
    }
    // JOIN is always reliable on stream 0, that is what resets the transport state
    return ch_.send_reliable(ip, port, STREAM_CONTROL, MSG_JOIN, payload);
}

void Membership::send_welcome(const std::string& ip, int port, size_t file_count) {
    WelcomeMsg w;
    PeerInfo me;
    me.id = my_id_;
    me.name = my_name_;
    me.ip = 0;   // we do not know our own address, the receiver uses the packet's source address
    me.port = (uint16_t)my_port_;
    w.peers.push_back(me);
    std::vector<PeerEntry> others = table_.list();
    for (size_t i = 0; i < others.size(); i++) {
        uint32_t ip_num = 0;
        if (!ipv4_to_u32(others[i].ip, ip_num)) continue;
        PeerInfo p;
        p.id = others[i].id;
        p.name = others[i].name;
        p.ip = ip_num;
        p.port = (uint16_t)others[i].port;
        w.peers.push_back(p);
    }
    w.file_count = (uint16_t)std::min<size_t>(file_count, 65535);

    // a WELCOME has to fit in one packet: drop the last peers until it does
    std::vector<uint8_t> payload;
    while (!encode_welcome(w, payload)) {
        payload.clear();
        if (w.peers.size() <= 1) return;
        w.peers.pop_back();
    }
    if (!ch_.send_reliable(ip, port, STREAM_CONTROL, MSG_WELCOME, payload))
        log_line("membership: could not queue WELCOME for " + ip + ":" + std::to_string(port));
}

void Membership::send_files(const std::string& ip, int port, const std::vector<FileAnnounceMsg>& files,
                            bool only_held) {
    std::vector<std::vector<uint8_t> > announces;
    std::vector<std::vector<uint8_t> > maps;
    for (size_t i = 0; i < files.size(); i++) {
        HaveMapMsg m;
        bool has_map = storage_.make_have_map(files[i].file_id, m);
        bool holds = has_map && any_bit(m.bitmap);
        if (only_held && !holds) continue;
        std::vector<uint8_t> a;
        if (!encode_file_announce(files[i], a)) continue;
        announces.push_back(a);
        std::vector<uint8_t> hm;
        if (holds && encode_have_map(m, hm)) maps.push_back(hm);
    }
    // every FILE_ANNOUNCE before any HAVE_MAP: the receiver needs the chunk count to size a bitmap
    for (size_t i = 0; i < announces.size(); i++)
        if (!ch_.send_reliable(ip, port, STREAM_CONTROL, MSG_FILE_ANNOUNCE, announces[i]))
            log_line("membership: could not queue FILE_ANNOUNCE for " + ip + ":" + std::to_string(port));
    for (size_t i = 0; i < maps.size(); i++)
        if (!ch_.send_reliable(ip, port, STREAM_CONTROL, MSG_HAVE_MAP, maps[i]))
            log_line("membership: could not queue HAVE_MAP for " + ip + ":" + std::to_string(port));
}

// ---------------------------------------------------------------- joining

bool Membership::join(const std::string& ip, int port, int timeout_ms) {
    {
        std::lock_guard<std::mutex> lock(mu_);
        left_ = false;
        joining_ = true;
        welcomed_ = false;
    }
    if (!send_join(ip, port)) {
        std::lock_guard<std::mutex> lock(mu_);
        joining_ = false;
        return false;
    }
    bool ok = false;
    {
        std::unique_lock<std::mutex> lock(mu_);
        welcomed_cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), [this] { return welcomed_; });
        ok = welcomed_;
        joining_ = false;
        if (!ok) join_sent_at_.erase(Addr(ip, port));
    }
    if (!ok) ch_.forget_peer(ip, port);   // stop resending a JOIN nobody answers
    return ok;
}

void Membership::on_join(const Delivered& d) {
    HelloMsg h;
    if (!decode_hello(d.payload.data(), d.payload.size(), h)) return;
    if (!is_valid_peer_name(h.name) || h.port == 0 || (int)h.port != d.port) {
        log_debug("membership: JOIN from " + d.ip + ":" + std::to_string(d.port) + " ignored (bad name or port)");
        return;
    }
    PeerEntry old;
    if (table_.find(d.sender_id, old) && (old.ip != d.ip || old.port != d.port)) {
        // the id is taken by another address: stay silent, that peer times out and picks a new id
        log_line("membership: JOIN from " + d.ip + ":" + std::to_string(d.port) + " ignored, id " +
                 std::to_string(d.sender_id) + " belongs to " + old.name);
        return;
    }
    PeerEntry p;
    p.id = d.sender_id;
    p.name = h.name;
    p.ip = d.ip;
    p.port = d.port;
    p.last_seen_ms = now_ms();
    {
        std::lock_guard<std::mutex> lock(mu_);
        left_at_.erase(p.id);   // a JOIN is a deliberate comeback
    }
    PeerEntry known;
    if (on_joining_ && !table_.find(p.id, known)) on_joining_(p.id);
    bool is_new = false;
    if (!table_.add(p, is_new)) return;
    if (is_new) {
        log_line("membership: " + p.name + " joined (" + p.ip + ":" + std::to_string(p.port) + ")");
        schedule_join_sync(p.id);
    }

    std::vector<FileAnnounceMsg> all = storage_.list_files();
    std::vector<FileAnnounceMsg> files;
    for (size_t i = 0; i < all.size(); i++) {
        std::vector<uint8_t> probe;
        if (encode_file_announce(all[i], probe)) files.push_back(all[i]);
    }
    send_welcome(d.ip, d.port, files.size());
    send_files(d.ip, d.port, files, false);
}

void Membership::on_welcome(const Delivered& d) {
    WelcomeMsg w;
    if (!decode_welcome(d.payload.data(), d.payload.size(), w)) return;

    bool has_sender = false;
    for (size_t i = 0; i < w.peers.size(); i++)
        if (w.peers[i].id == d.sender_id) has_sender = true;
    if (!has_sender) return;   // a WELCOME always lists the peer that sends it

    uint64_t now = now_ms();
    bool first = false;
    {
        std::lock_guard<std::mutex> lock(mu_);
        std::map<Addr, uint64_t>::iterator it = join_sent_at_.find(Addr(d.ip, d.port));
        if (it == join_sent_at_.end() || now - it->second > WELCOME_ACCEPT_MS) {
            log_debug("membership: WELCOME from " + d.ip + ":" + std::to_string(d.port) + " ignored, we sent no JOIN");
            return;
        }
        first = joining_;
    }

    std::vector<PeerEntry> added;
    for (size_t i = 0; i < w.peers.size(); i++) {
        const PeerInfo& p = w.peers[i];
        if (p.id == 0 || p.id == my_id_ || !is_valid_peer_name(p.name) || p.port == 0) continue;
        PeerEntry e;
        e.id = p.id;
        e.name = p.name;
        e.port = p.port;
        e.last_seen_ms = now;
        if (p.id == d.sender_id) {
            e.ip = d.ip;
            e.port = d.port;
        } else {
            if (p.ip == 0) continue;
            e.ip = u32_to_ipv4(p.ip);
        }
        bool is_new = false;
        if (!table_.add(e, is_new)) continue;
        if (is_new) added.push_back(e);
    }

    for (size_t i = 0; i < added.size(); i++) {
        log_line("membership: " + added[i].name + " is in the group (" + added[i].ip + ":" +
                 std::to_string(added[i].port) + ")");
        if (added[i].id == d.sender_id) continue;   // it got our JOIN already, that is why it answered
        // tell every peer we learn about that we exist
        bool recent = false;
        {
            std::lock_guard<std::mutex> lock(mu_);
            std::map<Addr, uint64_t>::iterator it = join_sent_at_.find(Addr(added[i].ip, added[i].port));
            recent = it != join_sent_at_.end() && now - it->second < STRANGER_JOIN_GAP_MS;
        }
        if (!recent) send_join(added[i].ip, added[i].port);
    }

    if (first) {
        // we are new: everybody we were told about is an old member, nobody needs a join sync for them
        std::vector<uint32_t> ids = table_.ids();
        ids.push_back(my_id_);
        storage_.set_peers(ids);
    } else {
        for (size_t i = 0; i < added.size(); i++) schedule_join_sync(added[i].id);
    }

    // chunks we hold from before (restart, or a peer that forgot us): tell the sender
    send_files(d.ip, d.port, storage_.list_files(), true);

    if (first) {
        std::lock_guard<std::mutex> lock(mu_);
        joining_ = false;
        welcomed_ = true;
        welcomed_cv_.notify_all();
    }
}

void Membership::schedule_join_sync(uint32_t id) {
    std::lock_guard<std::mutex> lock(mu_);
    join_due_[id] = now_ms() + JOIN_SYNC_DELAY_MS;
}

// ---------------------------------------------------------------- the rest of the protocol

bool Membership::handle(const Delivered& d) {
    bool mine = is_membership_type(d.type);
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (left_) return mine;
    }
    if (d.sender_id == my_id_) return mine;

    if (d.type == MSG_JOIN) {
        on_join(d);
        return true;
    }
    if (d.type == MSG_WELCOME) {
        on_welcome(d);
        return true;
    }

    PeerEntry p;
    if (table_.find(d.sender_id, p)) {
        if (p.ip != d.ip || p.port != d.port) return mine;   // same id from another address: not that peer
        table_.touch(d.sender_id, now_ms());                 // any packet proves it is alive
    } else if (d.type != MSG_LEAVE) {
        note_unknown_sender(d);
        return mine;
    }
    if (d.type == MSG_LEAVE) on_leave(d);
    return mine;
}

void Membership::note_unknown_sender(const Delivered& d) {
    uint64_t now = now_ms();
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (joining_) return;   // our own JOINs are on their way, the answers will add them
        std::map<uint32_t, uint64_t>::iterator l = left_at_.find(d.sender_id);
        if (l != left_at_.end() && now - l->second < LEFT_MEMORY_MS) return;   // it said LEAVE
        std::map<Addr, uint64_t>::iterator it = join_sent_at_.find(Addr(d.ip, d.port));
        if (it != join_sent_at_.end() && now - it->second < STRANGER_JOIN_GAP_MS) return;
    }
    log_debug("membership: unknown sender " + std::to_string(d.sender_id) + " at " + d.ip + ":" +
              std::to_string(d.port) + ", sending JOIN");
    send_join(d.ip, d.port);
}

void Membership::on_leave(const Delivered& d) {
    {
        std::lock_guard<std::mutex> lock(mu_);
        left_at_[d.sender_id] = now_ms();
    }
    PeerEntry p;
    if (table_.find(d.sender_id, p)) drop_peer(p, "left");
}

void Membership::drop_peer(const PeerEntry& p, const char* why) {
    PeerEntry removed;
    if (!table_.remove(p.id, removed)) return;   // somebody else was faster
    ch_.forget_peer(removed.ip, removed.port);
    {
        std::lock_guard<std::mutex> lock(mu_);
        join_due_.erase(removed.id);
    }
    log_line("membership: " + removed.name + " is gone (" + why + ")");
    run_copy_actions(storage_.on_peer_dead(removed.id));
}

void Membership::run_copy_actions(const std::vector<CopyAction>& plan) {
    if (plan.empty()) return;
    CopyFn fn;
    {
        std::lock_guard<std::mutex> lock(mu_);
        fn = on_copy_;
    }
    if (fn) fn(plan);
}

void Membership::handle_unreachable(const std::string& ip, int port) {
    PeerEntry p;
    if (table_.find_by_addr(ip, port, p)) drop_peer(p, "unreachable");
    else ch_.forget_peer(ip, port);
}

void Membership::leave() {
    {
        std::lock_guard<std::mutex> lock(mu_);
        left_ = true;
        joining_ = false;
        join_due_.clear();
    }
    std::vector<PeerEntry> peers = table_.list();
    std::vector<uint8_t> nothing;
    for (size_t i = 0; i < peers.size(); i++)
        ch_.send_reliable(peers[i].ip, peers[i].port, STREAM_CONTROL, MSG_LEAVE, nothing);

    // give the ACKs a moment, then forget everybody
    for (int waited = 0; waited < LEAVE_WAIT_MS; waited += 10) {
        bool pending = false;
        for (size_t i = 0; i < peers.size(); i++)
            if (ch_.unacked(peers[i].ip, peers[i].port, STREAM_CONTROL) +
                    ch_.queued(peers[i].ip, peers[i].port, STREAM_CONTROL) > 0)
                pending = true;
        if (!pending) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    for (size_t i = 0; i < peers.size(); i++) {
        PeerEntry removed;
        table_.remove(peers[i].id, removed);
        ch_.forget_peer(peers[i].ip, peers[i].port);
    }
}

void Membership::tick(uint64_t now) {
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (left_) return;
    }
    std::vector<PeerEntry> silent = table_.silent_peers(now, PEER_TIMEOUT_MS);
    for (size_t i = 0; i < silent.size(); i++) drop_peer(silent[i], "no heartbeat");

    std::vector<PeerEntry> peers = table_.list();
    std::vector<uint8_t> nothing;
    for (size_t i = 0; i < peers.size(); i++)
        ch_.send_unreliable(peers[i].ip, peers[i].port, STREAM_CONTROL, MSG_HEARTBEAT, nothing);

    // peers that joined a moment ago: now that their HAVE_MAPs had time to arrive, plan the copies
    std::vector<uint32_t> due;
    {
        std::lock_guard<std::mutex> lock(mu_);
        for (std::map<uint32_t, uint64_t>::iterator it = join_due_.begin(); it != join_due_.end();) {
            if (it->second <= now) {
                due.push_back(it->first);
                it = join_due_.erase(it);
            } else {
                ++it;
            }
        }
        for (std::map<uint32_t, uint64_t>::iterator it = left_at_.begin(); it != left_at_.end();) {
            if (now > it->second && now - it->second >= LEFT_MEMORY_MS) it = left_at_.erase(it);
            else ++it;
        }
        for (std::map<Addr, uint64_t>::iterator it = join_sent_at_.begin(); it != join_sent_at_.end();) {
            if (now > it->second && now - it->second >= JOIN_MEMORY_MS) it = join_sent_at_.erase(it);
            else ++it;
        }
    }
    for (size_t i = 0; i < due.size(); i++)
        if (table_.has(due[i])) run_copy_actions(storage_.on_peer_joined(due[i]));
}
