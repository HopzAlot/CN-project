// All modules together on real loopback sockets: join, share a file, late join, download while a
// holder crashes, re-replication. Node holds the glue the app still has to provide.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <thread>

#include "chat/chat.h"
#include "check.h"
#include "common/constants.h"
#include "common/crc32.h"
#include "common/socket_compat.h"
#include "common/time_util.h"
#include "membership/membership.h"
#include "protocol/packet.h"
#include "transfer/chunk_sender.h"
#include "transfer/downloader.h"

static const char* LO = "127.0.0.1";
static const char* TMP = "test_integration_tmp";
static const size_t FILE_QUEUE_LOW = 32;   // add the next chunk only when fewer packets are waiting

typedef std::pair<uint32_t, uint32_t> Key;   // (file_id, chunk index)

static bool wait_until(const std::function<bool()>& cond, int timeout_ms) {
    uint64_t end = now_ms() + timeout_ms;
    while (now_ms() < end) {
        if (cond()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return cond();
}

struct Node {
    // one chunk waiting to go out
    struct Job {
        uint32_t to, file_id, chunk;
        uint8_t type;                 // CHUNK_STORE or CHUNK_DATA
        std::vector<uint8_t> data;    // empty: load it from our store
    };

    uint32_t id;
    std::string name;
    sock_t sock;
    int port;
    ChunkStore store;
    StorageManager storage;
    PeerTable table;
    ReliableChannel ch;
    Membership mem;
    Chat chat;
    Downloader dl;

    std::atomic<bool> running;
    std::atomic<int> chats;
    std::atomic<int> send_failures;
    std::thread pump;
    std::mutex mu;                    // guards jobs and local
    std::deque<Job> jobs;
    std::deque<Key> local;            // chunks the download takes from our own disk

    // receiver thread only
    std::map<Key, std::unique_ptr<ChunkAssembler>> incoming;
    std::vector<Delivered> early;     // CHUNK_STORE that overtook its FILE_ANNOUNCE

    static sock_t open_sock(sock_t& out) {
        udp_open(0, out);
        return out;
    }

    Node(uint32_t id_, const std::string& name_)
        : id(id_), name(name_), sock(INVALID_SOCK), port(0),
          store(std::string(TMP) + "/" + name_), storage(id_, store), ch(open_sock(sock), id_),
          mem(ch, storage, table, id_, name_, udp_local_port(sock)), chat(ch, table, id_),
          running(true), chats(0), send_failures(0) {
        port = udp_local_port(sock);
        chat.set_on_chat([this](const PeerEntry&, const std::string&, bool) { chats++; });
        mem.set_on_copy_actions([this](const std::vector<CopyAction>& plan) {
            std::lock_guard<std::mutex> lock(mu);
            for (const CopyAction& a : plan)
                jobs.push_back(Job{a.to, a.file_id, a.index, MSG_CHUNK_STORE, {}});
        });
        ch.set_on_message([this](const Delivered& d) {
            if (mem.handle(d)) return;
            if (chat.handle(d)) return;
            on_file_message(d);
        });
        ch.set_on_unreachable([this](const std::string& ip, int p) { mem.handle_unreachable(ip, p); });
        ch.start();
        mem.start();
        pump = std::thread(&Node::pump_loop, this);
    }

    ~Node() { kill(); }

    // stops without LEAVE, which is what the others see when a peer crashes
    void kill() {
        if (!running.exchange(false)) return;
        pump.join();
        mem.stop();
        ch.stop();
        udp_close(sock);
    }

    void send_to(uint32_t peer, uint8_t type, const std::vector<uint8_t>& payload) {
        PeerEntry p;
        if (!table.find(peer, p)) return;
        if (!ch.send_reliable(p.ip, p.port, stream_of(type), type, payload)) send_failures++;
    }

    void send_everyone(uint8_t type, const std::vector<uint8_t>& payload) {
        for (uint32_t peer : table.ids()) send_to(peer, type, payload);
    }

    bool find_file(uint32_t file_id, FileAnnounceMsg& out) {
        for (const FileAnnounceMsg& f : storage.list_files())
            if (f.file_id == file_id) {
                out = f;
                return true;
            }
        return false;
    }

    void save_and_tell(uint32_t file_id, uint32_t chunk, const std::vector<uint8_t>& data) {
        if (!storage.store_chunk(file_id, chunk, data)) return;
        std::vector<uint8_t> p;
        encode_chunk_ref(ChunkRefMsg{file_id, chunk}, p);
        send_everyone(MSG_HAVE, p);
    }

    void on_chunk_store(const Delivered& d) {
        ChunkDataMsg m;
        if (!decode_chunk_data(d.payload.data(), d.payload.size(), m)) return;
        FileAnnounceMsg f;
        if (!find_file(m.file_id, f)) {
            early.push_back(d);
            return;
        }
        if (m.chunk_index >= f.chunk_count) return;
        Key k(m.file_id, m.chunk_index);
        std::unique_ptr<ChunkAssembler>& a = incoming[k];
        if (!a) {
            uint64_t left = f.size - (uint64_t)m.chunk_index * CHUNK_SIZE;
            a.reset(new ChunkAssembler((uint32_t)(left < CHUNK_SIZE ? left : CHUNK_SIZE)));
        }
        if (!a->add(m) || !a->complete()) return;
        if (a->crc_ok()) save_and_tell(m.file_id, m.chunk_index, a->data());
        incoming.erase(k);
    }

    void on_file_message(const Delivered& d) {
        const uint8_t* p = d.payload.data();
        size_t n = d.payload.size();
        if (d.type == MSG_FILE_ANNOUNCE) {
            FileAnnounceMsg f;
            if (!decode_file_announce(p, n, f)) return;
            storage.on_file_announce(f);
            std::vector<Delivered> waiting;
            waiting.swap(early);
            for (const Delivered& w : waiting) on_chunk_store(w);
        } else if (d.type == MSG_HAVE_MAP) {
            HaveMapMsg m;
            if (decode_have_map(p, n, m) && m.peer_id == d.sender_id) storage.on_have_map(m);
        } else if (d.type == MSG_CHUNK_STORE) {
            on_chunk_store(d);
        } else if (d.type == MSG_CHUNK_DATA) {
            ChunkDataMsg m;
            if (decode_chunk_data(p, n, m)) dl.on_chunk_data(d.sender_id, m, now_ms());
        } else {
            ChunkRefMsg r;
            if (!decode_chunk_ref(p, n, r)) return;
            if (d.type == MSG_HAVE) {
                storage.on_have(d.sender_id, r.file_id, r.chunk_index);
                dl.on_holder_added(r.file_id, r.chunk_index, d.sender_id, now_ms());
            } else if (d.type == MSG_CHUNK_ERR) {
                dl.on_chunk_err(d.sender_id, r, now_ms());
            } else if (d.type == MSG_CHUNK_REQUEST) {
                if (store.has(r.file_id, r.chunk_index)) {
                    // in front of the copies, a download is waiting for it
                    std::lock_guard<std::mutex> lock(mu);
                    jobs.push_front(Job{d.sender_id, r.file_id, r.chunk_index, MSG_CHUNK_DATA, {}});
                } else {
                    send_to(d.sender_id, MSG_CHUNK_ERR, d.payload);
                }
            }
        }
    }

    // Sends waiting chunks, but only to peers whose file stream has room.
    void send_jobs() {
        std::deque<Job> todo;
        {
            std::lock_guard<std::mutex> lock(mu);
            todo.swap(jobs);
        }
        std::deque<Job> later;
        for (Job& j : todo) {
            PeerEntry p;
            if (!table.find(j.to, p)) continue;
            if (ch.queued(p.ip, p.port, STREAM_FILE) >= FILE_QUEUE_LOW) {
                later.push_back(std::move(j));
                continue;
            }
            if (j.data.empty() && !storage.load_chunk(j.file_id, j.chunk, j.data)) continue;
            std::vector<std::vector<uint8_t>> payloads;
            if (!make_chunk_payloads(j.file_id, j.chunk, j.data.data(), j.data.size(), payloads)) continue;
            for (const auto& pl : payloads) send_to(j.to, j.type, pl);
        }
        std::lock_guard<std::mutex> lock(mu);
        jobs.insert(jobs.end(), std::make_move_iterator(later.begin()), std::make_move_iterator(later.end()));
    }

    void feed_local() {
        std::deque<Key> todo;
        {
            std::lock_guard<std::mutex> lock(mu);
            todo.swap(local);
        }
        for (const Key& k : todo) {
            std::vector<uint8_t> data;
            std::vector<std::vector<uint8_t>> payloads;
            if (!storage.load_chunk(k.first, k.second, data) ||
                !make_chunk_payloads(k.first, k.second, data.data(), data.size(), payloads)) {
                dl.on_chunk_err(id, ChunkRefMsg{k.first, k.second}, now_ms());
                continue;
            }
            for (const auto& pl : payloads) {
                ChunkDataMsg m;
                if (decode_chunk_data(pl.data(), pl.size(), m)) dl.on_chunk_data(id, m, now_ms());
            }
        }
    }

    void pump_loop() {
        std::set<uint32_t> known;
        while (running) {
            // membership has no "peer died" callback, so compare the table with the last pass
            std::vector<uint32_t> ids = table.ids();
            std::set<uint32_t> current(ids.begin(), ids.end());
            for (uint32_t old : known)
                if (!current.count(old)) dl.on_peer_dead(old, now_ms());
            known.swap(current);

            send_jobs();
            feed_local();
            dl.tick(now_ms());
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }

    void share(uint32_t file_id, const std::string& file_name, const std::vector<uint8_t>& content) {
        FileAnnounceMsg f;
        f.file_id = file_id;
        f.name = file_name;
        f.size = content.size();
        f.chunk_count = chunks_for_size(content.size());
        f.file_crc = crc32(content.data(), content.size());
        storage.on_file_announce(f);
        std::vector<uint8_t> p;
        CHECK(encode_file_announce(f, p));
        send_everyone(MSG_FILE_ANNOUNCE, p);

        std::vector<std::vector<uint32_t>> holders;
        CHECK(storage.place_file(file_id, holders));
        for (uint32_t i = 0; i < holders.size(); i++) {
            size_t from = (size_t)i * CHUNK_SIZE;
            size_t to = std::min(content.size(), from + CHUNK_SIZE);
            std::vector<uint8_t> chunk(content.begin() + from, content.begin() + to);
            for (uint32_t h : holders[i]) {
                if (h == id) {
                    save_and_tell(file_id, i, chunk);
                } else {
                    std::lock_guard<std::mutex> lock(mu);
                    jobs.push_back(Job{h, file_id, i, MSG_CHUNK_STORE, chunk});
                }
            }
        }
    }

    bool download(uint32_t file_id) {
        FileAnnounceMsg f;
        if (!find_file(file_id, f)) return false;
        std::vector<std::vector<uint32_t>> holders;
        for (uint32_t i = 0; i < f.chunk_count; i++) holders.push_back(storage.holders(file_id, i));
        return dl.start(f, holders, [this](uint32_t peer, uint32_t file, uint32_t chunk) {
            if (peer == id) {
                std::lock_guard<std::mutex> lock(mu);
                local.push_back(Key(file, chunk));
                return true;
            }
            PeerEntry p;
            if (!table.find(peer, p)) return false;
            std::vector<uint8_t> payload;
            encode_chunk_ref(ChunkRefMsg{file, chunk}, payload);
            return ch.send_reliable(p.ip, p.port, STREAM_FILE, MSG_CHUNK_REQUEST, payload);
        }, now_ms());
    }

    int on_disk(uint32_t file_id, uint32_t chunks) {
        int n = 0;
        for (uint32_t i = 0; i < chunks; i++)
            if (store.has(file_id, i)) n++;
        return n;
    }
};

// every peer sees at least REPLICATION live holders for every chunk, and those holders have it on disk
static bool replicated(const std::vector<Node*>& nodes, uint32_t file_id, uint32_t chunks) {
    for (Node* n : nodes) {
        std::set<uint32_t> live;
        for (Node* o : nodes) live.insert(o->id);
        for (uint32_t i = 0; i < chunks; i++) {
            int count = 0;
            for (uint32_t h : n->storage.holders(file_id, i))
                if (live.count(h)) count++;
            if (count < REPLICATION) return false;
        }
    }
    for (uint32_t i = 0; i < chunks; i++) {
        int copies = 0;
        for (Node* n : nodes)
            if (n->store.has(file_id, i)) copies++;
        if (copies < REPLICATION) return false;
    }
    return true;
}

static void run(int loss) {
    std::printf("--- loss %d %%\n", loss);
    std::filesystem::remove_all(TMP);
    const uint32_t FILE_ID = 7, CHUNKS = 48;
    std::vector<uint8_t> content(CHUNKS * CHUNK_SIZE - 5000);   // the last chunk is short
    for (size_t i = 0; i < content.size(); i++) content[i] = (uint8_t)(i * 31 + i / 997);

    Node a(11, "a"), b(22, "b"), c(33, "c"), d(44, "d");
    std::vector<Node*> four = {&a, &b, &c, &d};
    for (size_t i = 0; i < four.size(); i++) four[i]->ch.set_loss_percent(loss, (uint32_t)i + 1);

    uint64_t t = now_ms();
    for (Node* n : {&b, &c, &d}) CHECK(n->mem.join(LO, a.port, JOIN_TIMEOUT_MS));
    CHECK(wait_until([&] {
        for (Node* n : four)
            if (n->table.size() != 3) return false;
        return true;
    }, 8000));
    std::printf("joined in %llu ms\n", (unsigned long long)(now_ms() - t));
    // storage hears of a new peer only JOIN_SYNC_DELAY_MS after the table does, sharing before that fails
    CHECK(wait_until([&] {
        for (Node* n : four)
            if (n->storage.peers().size() != 4) return false;
        return true;
    }, 5000));
    std::printf("storage knows all peers after %llu ms\n", (unsigned long long)(now_ms() - t));

    t = now_ms();
    a.share(FILE_ID, "data.bin", content);
    std::string err;
    CHECK(c.chat.send_all("chat during the transfer", err));
    CHECK(wait_until([&] { return a.chats == 1 && b.chats == 1 && d.chats == 1; }, 5000));
    CHECK(wait_until([&] { return replicated(four, FILE_ID, CHUNKS); }, 60000));
    std::printf("shared %u chunks in %llu ms\n", CHUNKS, (unsigned long long)(now_ms() - t));

    // a late joiner learns the file and takes its share of chunks
    Node e(55, "e");
    e.ch.set_loss_percent(loss, 9);
    std::vector<Node*> five = {&a, &b, &c, &d, &e};
    t = now_ms();
    CHECK(e.mem.join(LO, a.port, JOIN_TIMEOUT_MS));
    FileAnnounceMsg f;
    CHECK(wait_until([&] { return e.find_file(FILE_ID, f) && e.table.size() == 4; }, 8000));
    CHECK(wait_until([&] { return e.on_disk(FILE_ID, CHUNKS) >= (int)(CHUNKS * REPLICATION / 5); }, 30000));
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));   // let the rest of the sync land
    std::printf("join sync: %d chunks after %llu ms\n", e.on_disk(FILE_ID, CHUNKS),
                (unsigned long long)(now_ms() - t));
    CHECK(wait_until([&] { return replicated(five, FILE_ID, CHUNKS); }, 10000));

    // download while a holder crashes
    t = now_ms();
    CHECK(e.download(FILE_ID));
    CHECK(wait_until([&] {
        uint32_t done = 0, total = 0;
        e.dl.progress(done, total);
        return done >= 4;
    }, 20000));
    uint32_t done = 0, total = 0;
    e.dl.progress(done, total);
    uint64_t killed = now_ms();
    b.kill();
    std::printf("killed b at %u/%u chunks\n", done, total);
    CHECK(wait_until([&] { return e.dl.state() == DL_DONE || e.dl.state() == DL_FAILED; }, 60000));
    CHECK(e.dl.state() == DL_DONE);
    if (e.dl.state() == DL_FAILED) std::printf("download failed: %s\n", e.dl.fail_reason().c_str());
    std::vector<uint8_t> got;
    CHECK(e.dl.take_file(got));
    CHECK(got == content);
    DownloadStats s = e.dl.stats();
    std::printf("download %llu ms, %d requests, %d timeouts, %d errors, %d failovers (%lld ms)\n",
                (unsigned long long)(s.end_ms - s.start_ms), s.requests, s.timeouts, s.errors,
                s.failovers, (long long)s.last_failover_ms);

    // the chunks b held get a second copy again
    std::vector<Node*> alive = {&a, &c, &d, &e};
    CHECK(wait_until([&] {
        for (Node* n : alive)
            if (n->table.has(22)) return false;
        return true;
    }, 12000));
    CHECK(wait_until([&] { return replicated(alive, FILE_ID, CHUNKS); }, 60000));
    std::printf("two copies of every chunk again, checked %llu ms after the kill\n",
                (unsigned long long)(now_ms() - killed));
    for (Node* n : alive) {
        CHECK(n->table.size() == 3);
        CHECK(n->send_failures == 0);
    }
}

int main() {
    net_init();
    run(0);
    run(5);
    std::filesystem::remove_all(TMP);
    net_cleanup();
    return test_result("test_integration");
}
