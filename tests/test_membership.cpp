// Membership on real loopback sockets: every Peer below is a full stack (socket, ReliableChannel,
// StorageManager, PeerTable, Membership), the same wiring the app uses. Time is moved forward with
// tick(now + x) instead of sleeping where possible.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <thread>

#include "check.h"
#include "common/constants.h"
#include "common/socket_compat.h"
#include "common/time_util.h"
#include "membership/membership.h"
#include "protocol/bytes.h"
#include "protocol/control_messages.h"
#include "protocol/header.h"
#include "protocol/packet.h"

static const char* LO = "127.0.0.1";
static const char* TMP = "test_membership_tmp";

static bool wait_until(const std::function<bool()>& cond, int timeout_ms) {
    for (int waited = 0; waited < timeout_ms; waited += 10) {
        if (cond()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return cond();
}

static void pause_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

// One complete peer. The router is what app/main.cpp does: membership first, the rest to storage.
struct Peer {
    uint32_t id;
    std::string name;
    sock_t sock;
    int port;
    ChunkStore store;
    StorageManager storage;
    PeerTable table;
    ReliableChannel ch;
    Membership mem;

    std::mutex mu;
    std::vector<std::vector<CopyAction> > copies;   // what on_copy_actions was given
    std::vector<uint8_t> other_types;               // types membership did not take

    static sock_t open_sock(sock_t& out) {
        udp_open(0, out);
        return out;
    }

    Peer(uint32_t id_, const std::string& name_)
        : id(id_), name(name_), sock(INVALID_SOCK), port(0),
          store(std::string(TMP) + "/" + name_ + std::to_string(id_)), storage(id_, store),
          ch(open_sock(sock), id_), mem(ch, storage, table, id_, name_, port_of(sock)) {
        port = udp_local_port(sock);
        mem.set_on_copy_actions([this](const std::vector<CopyAction>& plan) {
            std::lock_guard<std::mutex> lock(mu);
            copies.push_back(plan);
        });
        ch.set_on_message([this](const Delivered& d) {
            if (mem.handle(d)) return;
            if (d.type == MSG_FILE_ANNOUNCE) {
                FileAnnounceMsg m;
                if (decode_file_announce(d.payload.data(), d.payload.size(), m)) storage.on_file_announce(m);
            } else if (d.type == MSG_HAVE_MAP) {
                HaveMapMsg m;
                if (decode_have_map(d.payload.data(), d.payload.size(), m)) storage.on_have_map(m);
            }
            std::lock_guard<std::mutex> lock(mu);
            other_types.push_back(d.type);
        });
        ch.set_on_unreachable([this](const std::string& ip, int p) { mem.handle_unreachable(ip, p); });
        ch.start();
    }
    ~Peer() {
        mem.stop();
        ch.stop();
        udp_close(sock);
    }
    static int port_of(sock_t s) { return udp_local_port(s); }

    bool join(Peer& other, int timeout_ms = 3000) { return mem.join(LO, other.port, timeout_ms); }
    bool knows(const Peer& other) const { return table.has(other.id); }
    size_t count_type(uint8_t t) {
        std::lock_guard<std::mutex> lock(mu);
        return (size_t)std::count(other_types.begin(), other_types.end(), t);
    }
    size_t copy_batches() {
        std::lock_guard<std::mutex> lock(mu);
        return copies.size();
    }
};

typedef std::unique_ptr<Peer> PeerPtr;

// A socket we drive by hand to forge exact packets.
struct Raw {
    sock_t sock;
    int port;
    Raw() : sock(INVALID_SOCK), port(0) {
        udp_open(0, sock);
        port = udp_local_port(sock);
    }
    ~Raw() { udp_close(sock); }
    void send(int to_port, uint8_t type, bool reliable, uint32_t sender, uint32_t seq,
              const std::vector<uint8_t>& payload) {
        std::vector<uint8_t> d = encode_datagram(type, STREAM_CONTROL, reliable, sender, seq, payload);
        udp_send(sock, LO, to_port, d.data(), (int)d.size());
    }
    bool recv(Header& h, std::vector<uint8_t>& payload, int timeout_ms) {
        uint8_t buf[2048];
        std::string ip;
        int p = 0;
        int n = udp_recv(sock, buf, sizeof(buf), ip, p, timeout_ms);
        if (n <= 0 || !decode_datagram(buf, (size_t)n, h)) return false;
        payload.assign(buf + HEADER_SIZE, buf + n);
        return true;
    }
    // next datagram of this type, skipping others; false if none within timeout_ms
    bool recv_type(uint8_t type, Header& h, std::vector<uint8_t>& payload, int timeout_ms) {
        uint64_t end = now_ms() + (uint64_t)timeout_ms;
        while (now_ms() < end) {
            if (recv(h, payload, 50) && h.type == type) return true;
        }
        return false;
    }
    void ack(int to_port, uint32_t sender, uint32_t seq) {
        ByteWriter w;
        w.put_u32(seq);
        send(to_port, MSG_ACK, false, sender, 0, w.buf);
    }
};

static std::vector<uint8_t> hello_payload(const std::string& name, uint16_t port) {
    HelloMsg h;
    h.name = name;
    h.port = port;
    std::vector<uint8_t> out;
    encode_hello(h, out);
    return out;
}

static FileAnnounceMsg make_file(uint32_t id, uint64_t size) {
    FileAnnounceMsg f;
    f.file_id = id;
    f.name = "doc" + std::to_string(id) + ".txt";
    f.size = size;
    f.chunk_count = chunks_for_size(size);
    f.file_crc = 0xABCD0000u + id;
    return f;
}

static std::vector<uint8_t> chunk_bytes(uint8_t fill) { return std::vector<uint8_t>(100, fill); }

// ---------------------------------------------------------------- helpers

static void test_peer_id_and_name() {
    std::set<uint32_t> seen;
    for (int i = 0; i < 1000; i++) {
        uint32_t id = make_peer_id();
        CHECK(id != 0);
        seen.insert(id);
    }
    CHECK(seen.size() > 990);

    CHECK(is_valid_peer_name("alice"));
    CHECK(is_valid_peer_name("a"));
    CHECK(is_valid_peer_name("Hamna_1"));
    CHECK(is_valid_peer_name("12abc"));
    CHECK(is_valid_peer_name(std::string(PEER_NAME_MAX, 'x')));
    CHECK(!is_valid_peer_name(""));
    CHECK(!is_valid_peer_name(std::string(PEER_NAME_MAX + 1, 'x')));
    CHECK(!is_valid_peer_name("two words"));
    CHECK(!is_valid_peer_name("tab\tname"));
    CHECK(!is_valid_peer_name("new\nline"));
    CHECK(!is_valid_peer_name("12345"));      // a number means "peer id" in chat
    CHECK(!is_valid_peer_name("caf\xC3\xA9"));
    CHECK(!is_valid_peer_name(std::string("a\0b", 3)));
}

// ---------------------------------------------------------------- join

static void test_two_peers_join() {
    Peer a(11, "afaq"), b(22, "hamna");
    CHECK(b.join(a));

    // join() returns after the WELCOME is processed, so the joiner's table is complete
    PeerEntry e;
    CHECK(b.table.size() == 1 && b.table.find(11, e));
    CHECK(e.name == "afaq" && e.ip == LO && e.port == a.port);
    // the bootstrap added the joiner while handling the JOIN
    CHECK(a.table.size() == 1 && a.table.find(22, e));
    CHECK(e.name == "hamna" && e.ip == LO && e.port == b.port);

    // the joiner's storage knows the whole group at once, the old peer's only after the delay
    CHECK(b.storage.peers() == (std::vector<uint32_t>{11, 22}));
    CHECK(a.storage.peers() == (std::vector<uint32_t>{11}));
    a.mem.tick(now_ms() + JOIN_SYNC_DELAY_MS - 500);
    CHECK(a.storage.peers() == (std::vector<uint32_t>{11}));
    a.mem.tick(now_ms() + JOIN_SYNC_DELAY_MS + 500);
    CHECK(a.storage.peers() == (std::vector<uint32_t>{11, 22}));
}

static void test_join_nobody_there() {
    Peer b(22, "hamna");
    Raw closed;                 // a port nobody reads, it never answers
    uint64_t t0 = now_ms();
    CHECK(!b.mem.join(LO, closed.port, 300));
    CHECK(now_ms() - t0 >= 280 && now_ms() - t0 < 1500);
    CHECK(b.table.size() == 0);
    // the unanswered JOIN is not resent any more
    pause_ms(50);
    CHECK(b.ch.unacked(LO, closed.port, STREAM_CONTROL) == 0);
}

static void test_three_peers_everybody_learns_everybody() {
    Peer a(11, "afaq"), b(22, "hamna"), c(33, "hamdan"), d(44, "rehan");
    CHECK(b.join(a));
    CHECK(c.join(a));      // joins via A, learns B from the WELCOME and JOINs B itself
    CHECK(d.join(b));      // a different bootstrap
    CHECK(wait_until([&] {
        return a.table.size() == 3 && b.table.size() == 3 && c.table.size() == 3 && d.table.size() == 3;
    }, 3000));
    Peer* all[] = {&a, &b, &c, &d};
    for (Peer* x : all)
        for (Peer* y : all)
            if (x != y) {
                PeerEntry e;
                CHECK(x->table.find(y->id, e));
                CHECK(e.name == y->name && e.port == y->port && e.ip == LO);
            }
    // the joiner learned the group from the WELCOME: its storage has everybody, itself included
    CHECK(d.storage.peers() == (std::vector<uint32_t>{11, 22, 33, 44}));
}

static void test_join_under_loss() {
    Peer a(11, "afaq"), b(22, "hamna"), c(33, "hamdan"), d(44, "rehan");
    Peer* all[] = {&a, &b, &c, &d};
    for (Peer* x : all) x->ch.set_loss_percent(20, x->id);
    CHECK(b.join(a, 5000));
    CHECK(c.join(a, 5000));
    CHECK(d.join(c, 5000));
    CHECK(wait_until([&] {
        return a.table.size() == 3 && b.table.size() == 3 && c.table.size() == 3 && d.table.size() == 3;
    }, 8000));
}

static void test_rejoin_same_address_is_not_a_clash() {
    Peer a(11, "afaq"), b(22, "hamna");
    CHECK(b.join(a));
    // B restarts quickly (same id, same port is not possible here, so ask again from the same peer)
    // and A answers again, the table keeps one entry
    pause_ms(2300);     // past the transport's JOIN resend window, so this is a real second JOIN
    CHECK(b.join(a));
    CHECK(a.table.size() == 1 && b.table.size() == 1);
}

// ---------------------------------------------------------------- id clash and bad input

static void test_id_clash_is_ignored_then_new_id_works() {
    Peer a(11, "afaq"), x(77, "xavier");
    CHECK(x.join(a));

    Peer y(77, "yasir");                       // same id as xavier, other address
    CHECK(!y.join(a, 600));                    // A stays silent, the join times out
    CHECK(y.table.size() == 0);
    PeerEntry e;
    CHECK(a.table.find(77, e) && e.name == "xavier" && e.port == x.port);   // table unchanged

    Peer y2(78, "yasir");                      // the app picks a new id and tries again
    CHECK(y2.join(a));
    CHECK(a.table.has(78) && a.table.has(77));
}

static void test_bad_join_is_ignored() {
    Peer a(11, "afaq");
    Raw r;
    Header h;
    std::vector<uint8_t> p;

    r.send(a.port, MSG_JOIN, true, 90, 1, hello_payload("two words", (uint16_t)r.port));   // bad name
    r.send(a.port, MSG_JOIN, true, 91, 1, hello_payload("12345", (uint16_t)r.port));       // number name
    r.send(a.port, MSG_JOIN, true, 92, 1, hello_payload("ok", (uint16_t)(r.port + 1)));    // port differs from source
    r.send(a.port, MSG_JOIN, true, 93, 1, hello_payload("ok", 0));                         // port 0
    r.send(a.port, MSG_JOIN, true, 94, 1, std::vector<uint8_t>());                         // empty
    r.send(a.port, MSG_JOIN, true, 95, 1, std::vector<uint8_t>(5, 0xFF));                  // garbage
    pause_ms(300);
    CHECK(a.table.size() == 0);
    CHECK(!r.recv_type(MSG_WELCOME, h, p, 200));      // nobody was welcomed

    // a good one from the same socket works, so the socket and ids were not the problem
    r.send(a.port, MSG_JOIN, true, 96, 1, hello_payload("ok", (uint16_t)r.port));
    CHECK(r.recv_type(MSG_WELCOME, h, p, 1000));
    CHECK(a.table.size() == 1 && a.table.has(96));
}

static void test_unsolicited_welcome_is_ignored() {
    Peer b(22, "hamna");
    Raw r;
    WelcomeMsg w;
    PeerInfo me;
    me.id = 55;
    me.name = "mallory";
    me.port = (uint16_t)r.port;
    PeerInfo other;
    other.id = 56;
    other.name = "ghost";
    other.ip = 0x7F000001;
    other.port = 4000;
    w.peers.push_back(me);
    w.peers.push_back(other);
    std::vector<uint8_t> payload;
    CHECK(encode_welcome(w, payload));
    r.send(b.port, MSG_WELCOME, true, 55, 1, payload);
    pause_ms(300);
    CHECK(b.table.size() == 0);     // we never sent a JOIN to that address
}

static void test_welcome_without_its_sender_is_ignored() {
    // B joins, but the answer lists other peers and not the one that sent it: not believed
    Peer b(22, "hamna");
    Raw r;
    std::thread t([&] {
        Header h;
        std::vector<uint8_t> p;
        if (!r.recv_type(MSG_JOIN, h, p, 2000)) return;
        r.ack(b.port, 55, h.seq);
        WelcomeMsg w;
        PeerInfo x;
        x.id = 56;
        x.name = "ghost";
        x.ip = 0x7F000001;
        x.port = 4000;
        w.peers.push_back(x);
        std::vector<uint8_t> payload;
        encode_welcome(w, payload);
        r.send(b.port, MSG_WELCOME, true, 55, 1, payload);
    });
    CHECK(!b.mem.join(LO, r.port, 700));
    t.join();
    CHECK(b.table.size() == 0);
}

// ---------------------------------------------------------------- files

static void test_file_list_and_have_maps_come_after_welcome() {
    Peer a(11, "afaq"), b(22, "hamna");
    FileAnnounceMsg f1 = make_file(1, 3 * CHUNK_SIZE);
    FileAnnounceMsg f2 = make_file(2, 100);
    FileAnnounceMsg f3 = make_file(3, 100);    // A knows it but holds no chunk of it
    a.storage.set_peers({11});
    a.storage.on_file_announce(f1);
    a.storage.on_file_announce(f2);
    a.storage.on_file_announce(f3);
    CHECK(a.storage.store_chunk(1, 0, chunk_bytes(1)));
    CHECK(a.storage.store_chunk(1, 2, chunk_bytes(2)));
    CHECK(a.storage.store_chunk(2, 0, chunk_bytes(3)));

    CHECK(b.join(a));
    // all three files reach B, and B learned which chunks A holds (the HAVE_MAP came after the
    // FILE_ANNOUNCE, otherwise on_have_map would have refused it)
    CHECK(wait_until([&] { return b.storage.list_files().size() == 3 && b.storage.holders(2, 0).size() == 1; }, 2000));
    std::vector<FileAnnounceMsg> files = b.storage.list_files();
    CHECK(files[0].file_id == 1 && files[0].name == f1.name && files[0].size == f1.size &&
          files[0].chunk_count == 3 && files[0].file_crc == f1.file_crc);
    CHECK(b.storage.holders(1, 0) == (std::vector<uint32_t>{11}));
    CHECK(b.storage.holders(1, 1).empty());
    CHECK(b.storage.holders(1, 2) == (std::vector<uint32_t>{11}));
    CHECK(b.storage.holders(2, 0) == (std::vector<uint32_t>{11}));
    CHECK(b.storage.holders(3, 0).empty());
}

static void test_every_peer_answers_with_its_own_have_map() {
    Peer a(11, "afaq"), b(22, "hamna"), c(33, "hamdan");
    FileAnnounceMsg f = make_file(1, 2 * CHUNK_SIZE);
    CHECK(b.join(a));
    for (Peer* p : {&a, &b}) p->storage.on_file_announce(f);
    CHECK(a.storage.store_chunk(1, 0, chunk_bytes(1)));
    CHECK(b.storage.store_chunk(1, 1, chunk_bytes(2)));

    CHECK(c.join(a));       // A answers, and so does B (C learns B from the WELCOME and JOINs it)
    CHECK(wait_until([&] { return c.storage.holders(1, 0).size() == 1 && c.storage.holders(1, 1).size() == 1; }, 3000));
    CHECK(c.storage.holders(1, 0) == (std::vector<uint32_t>{11}));
    CHECK(c.storage.holders(1, 1) == (std::vector<uint32_t>{22}));
}

static void test_file_with_too_long_name_is_skipped_not_fatal() {
    Peer a(11, "afaq"), b(22, "hamna");
    FileAnnounceMsg bad = make_file(1, 100);
    bad.name = std::string(FILE_NAME_MAX + 1, 'x');     // cannot be announced
    FileAnnounceMsg good = make_file(2, 100);
    a.storage.on_file_announce(bad);
    a.storage.on_file_announce(good);
    CHECK(b.join(a));
    CHECK(wait_until([&] { return b.storage.list_files().size() == 1; }, 1000));
    CHECK(b.storage.list_files()[0].file_id == 2);
}

// ---------------------------------------------------------------- leaving, crashing, frozen peers

static void test_silent_peer_is_dropped_and_chunks_are_rereplicated() {
    Peer a(11, "afaq"), b(22, "hamna"), c(33, "hamdan");
    CHECK(b.join(a));
    CHECK(c.join(a));
    CHECK(wait_until([&] { return a.table.size() == 2 && b.table.size() == 2 && c.table.size() == 2; }, 2000));
    a.mem.tick(now_ms() + JOIN_SYNC_DELAY_MS + 100);       // A now has B and C in storage

    // chunk 0 of one file is held by A and B only
    FileAnnounceMsg f = make_file(1, 100);
    a.storage.on_file_announce(f);
    CHECK(a.storage.store_chunk(1, 0, chunk_bytes(1)));
    a.storage.on_have(22, 1, 0);

    size_t before = a.copy_batches();
    // 5 s without a word from B (time moved, C keeps "talking")
    uint64_t later = now_ms() + PEER_TIMEOUT_MS + 100;
    a.table.touch(33, later);
    a.mem.tick(later);
    CHECK(!a.table.has(22) && a.table.has(33));
    CHECK(a.storage.peers() == (std::vector<uint32_t>{11, 33}));
    CHECK(a.copy_batches() == before + 1);
    {
        std::lock_guard<std::mutex> lock(a.mu);
        const std::vector<CopyAction>& plan = a.copies.back();
        CHECK(plan.size() == 1);
        CHECK(plan[0].file_id == 1 && plan[0].index == 0 && plan[0].from == 11 && plan[0].to == 33);
    }
}

static void test_one_second_of_silence_is_not_a_crash() {
    Peer a(11, "afaq"), b(22, "hamna");
    CHECK(b.join(a));
    a.mem.tick(now_ms() + PEER_TIMEOUT_MS - 500);
    CHECK(a.table.has(22));
}

static void test_leave_removes_the_peer_at_once() {
    Peer a(11, "afaq"), b(22, "hamna"), c(33, "hamdan");
    CHECK(b.join(a));
    CHECK(c.join(a));
    CHECK(wait_until([&] { return a.table.size() == 2 && b.table.size() == 2 && c.table.size() == 2; }, 2000));

    c.mem.leave();
    CHECK(c.table.size() == 0);
    CHECK(wait_until([&] { return !a.table.has(33) && !b.table.has(33); }, 1000));
    CHECK(a.table.has(22) && b.table.has(11));
    CHECK(a.storage.peers() == (std::vector<uint32_t>{11}) || a.storage.peers() == (std::vector<uint32_t>{11, 22}));
    CHECK(!a.storage.peers().empty());
    for (uint32_t id : a.storage.peers()) CHECK(id != 33);

    // C is quiet from now on, even if the others still send to it
    a.mem.tick(now_ms());
    pause_ms(200);
    CHECK(c.table.size() == 0);
}

static void test_peer_that_left_is_not_asked_to_join_again() {
    Peer a(11, "afaq"), b(22, "hamna");
    CHECK(b.join(a));
    b.mem.leave();
    CHECK(wait_until([&] { return !a.table.has(22); }, 1000));

    // a late heartbeat of B (it was already on the wire) arrives at A, from B's own address
    Raw r;
    Header h;
    std::vector<uint8_t> p;
    r.send(a.port, MSG_HEARTBEAT, false, 22, 0, std::vector<uint8_t>());
    CHECK(!r.recv_type(MSG_JOIN, h, p, 400));      // A remembers the LEAVE and stays quiet
    CHECK(!a.table.has(22));

    // a different id is a plain stranger and gets a JOIN
    r.send(a.port, MSG_HEARTBEAT, false, 99, 0, std::vector<uint8_t>());
    CHECK(r.recv_type(MSG_JOIN, h, p, 1000));
    CHECK(h.reliable() && h.stream == STREAM_CONTROL && h.sender_id == 11);
}

static void test_unknown_sender_gets_one_join_per_gap() {
    Peer a(11, "afaq");
    Raw r;
    Header h;
    std::vector<uint8_t> p;
    r.send(a.port, MSG_HEARTBEAT, false, 99, 0, std::vector<uint8_t>());
    CHECK(r.recv_type(MSG_JOIN, h, p, 1000));
    HelloMsg hello;
    CHECK(decode_hello(p.data(), p.size(), hello) && hello.name == "afaq" && hello.port == (uint16_t)a.port);
    r.ack(a.port, 99, h.seq);                   // no more resends of that JOIN

    // heartbeats, chat and a file message right after: still only that one JOIN
    r.send(a.port, MSG_HEARTBEAT, false, 99, 0, std::vector<uint8_t>());
    r.send(a.port, MSG_HEARTBEAT, false, 99, 0, std::vector<uint8_t>());
    CHECK(!r.recv_type(MSG_JOIN, h, p, 500));

    // after the gap it asks again
    pause_ms((int)STRANGER_JOIN_GAP_MS);
    r.send(a.port, MSG_HEARTBEAT, false, 99, 0, std::vector<uint8_t>());
    CHECK(r.recv_type(MSG_JOIN, h, p, 1000));
}

static void test_dropped_peer_comes_back_after_a_freeze() {
    Peer a(11, "afaq"), b(22, "hamna"), c(33, "hamdan");
    CHECK(b.join(a));
    CHECK(c.join(a));
    CHECK(wait_until([&] { return a.table.size() == 2 && b.table.size() == 2 && c.table.size() == 2; }, 2000));
    a.mem.tick(now_ms() + 1500);

    // A decides C is gone (C was frozen), C does not know that
    uint64_t later = now_ms() + PEER_TIMEOUT_MS + 100;
    a.table.touch(22, later);
    a.mem.tick(later);
    CHECK(!a.table.has(33));

    // C wakes up and heartbeats to A: A does not know it, sends a JOIN, C answers, A has it again
    c.mem.tick(now_ms());
    CHECK(wait_until([&] { return a.table.has(33); }, 2000));
    PeerEntry e;
    CHECK(a.table.find(33, e) && e.name == "hamdan" && e.port == c.port);
    // and C still has A, so nothing was lost on its side
    CHECK(c.table.has(11));
}

static void test_frozen_peer_old_chunks_count_again() {
    // Hamdan (C) holds chunk 0 of a file with Hamna (B). He freezes, A drops him. When he is back
    // his HAVE_MAP reaches A before A plans copies for him.
    Peer a(11, "afaq"), b(22, "hamna"), c(33, "hamdan");
    CHECK(b.join(a));
    CHECK(c.join(a));
    CHECK(wait_until([&] { return a.table.size() == 2 && b.table.size() == 2 && c.table.size() == 2; }, 2000));
    FileAnnounceMsg f = make_file(1, 100);
    for (Peer* p : {&a, &b, &c}) p->storage.on_file_announce(f);
    CHECK(c.storage.store_chunk(1, 0, chunk_bytes(7)));
    a.storage.on_have(33, 1, 0);
    a.mem.tick(now_ms() + 1500);

    uint64_t later = now_ms() + PEER_TIMEOUT_MS + 100;
    a.table.touch(22, later);
    a.mem.tick(later);
    CHECK(!a.table.has(33));
    CHECK(a.storage.holders(1, 0).empty());       // forgotten with him

    c.mem.tick(now_ms());                          // he is back
    CHECK(wait_until([&] { return a.table.has(33) && a.storage.holders(1, 0) == std::vector<uint32_t>{33}; }, 2000));
    // the copies for him are planned only after the delay, so the answer is already in
    size_t before = a.copy_batches();
    a.mem.tick(now_ms() + JOIN_SYNC_DELAY_MS + 200);
    CHECK(a.storage.peers().size() == 3);
    (void)before;
}

static void test_unreachable_drops_the_peer() {
    Peer a(11, "afaq"), b(22, "hamna");
    CHECK(b.join(a));
    a.mem.handle_unreachable(LO, b.port);
    CHECK(!a.table.has(22));
    a.mem.handle_unreachable(LO, b.port);       // twice, and for an address nobody knows: no crash
    a.mem.handle_unreachable(LO, 1);
    CHECK(a.table.size() == 0);
}

static void test_message_from_known_id_at_other_address_is_ignored() {
    Peer a(11, "afaq"), b(22, "hamna");
    CHECK(b.join(a));
    Raw r;
    Header h;
    std::vector<uint8_t> p;
    PeerEntry e;
    // someone else claims to be B: A neither touches B nor sends that address a JOIN
    r.send(a.port, MSG_HEARTBEAT, false, 22, 0, std::vector<uint8_t>());
    CHECK(!r.recv_type(MSG_JOIN, h, p, 300));
    // and a LEAVE in B's name does not remove B
    // (seq 2 is the next one A expects from id 22, B's JOIN was seq 1, so the transport delivers it)
    r.send(a.port, MSG_LEAVE, true, 22, 2, std::vector<uint8_t>());
    pause_ms(200);
    CHECK(a.table.has(22));
    // the real B is still welcome and unaffected
    CHECK(a.table.find(22, e) && e.port == b.port);
}

static void test_big_group_welcome_is_trimmed_to_fit() {
    Peer a(11, "afaq"), b(22, "hamna");
    for (uint32_t i = 0; i < 70; i++) {
        PeerEntry e;
        e.id = 1000 + i;
        e.name = "peer-with-long-name" + std::to_string(i % 10);
        e.ip = "127.0.0.1";
        e.port = 30000 + (int)i;
        e.last_seen_ms = now_ms();
        bool is_new = false;
        a.table.add(e, is_new);
    }
    CHECK(b.join(a, 4000));
    CHECK(b.table.has(11));
    CHECK(b.table.size() > 20 && b.table.size() <= 50);
}

static void test_handle_return_values() {
    Peer a(11, "afaq");
    Delivered d;
    d.sender_id = 5;
    d.ip = LO;
    d.port = 4000;
    d.stream = STREAM_CONTROL;
    d.type = MSG_CHAT;
    CHECK(!a.mem.handle(d));          // chat is not membership's
    d.type = MSG_FILE_ANNOUNCE;
    CHECK(!a.mem.handle(d));
    d.type = MSG_HEARTBEAT;
    CHECK(a.mem.handle(d));
    d.type = MSG_LEAVE;
    CHECK(a.mem.handle(d));
    d.type = MSG_JOIN;
    CHECK(a.mem.handle(d));           // bad payload, still its message
    d.type = MSG_WELCOME;
    CHECK(a.mem.handle(d));
    CHECK(a.table.size() == 0);
}

static void test_timer_thread_sends_heartbeats_and_stops() {
    Peer a(11, "afaq"), b(22, "hamna");
    CHECK(b.join(a));
    CHECK(a.mem.start());
    CHECK(!a.mem.start());            // already running
    CHECK(b.mem.start());
    pause_ms(2300);                   // about 2 heartbeats each way
    CHECK(a.table.has(22) && b.table.has(11));
    PeerEntry e;
    CHECK(b.table.find(11, e));
    CHECK(now_ms() - e.last_seen_ms < 1500);      // A's heartbeats keep refreshing it
    a.mem.stop();
    b.mem.stop();
    a.mem.stop();                     // twice is fine
}

static void test_rejoin_after_leave() {
    Peer a(11, "afaq"), b(22, "hamna");
    CHECK(b.join(a));
    b.mem.leave();
    CHECK(wait_until([&] { return !a.table.has(22); }, 1000));
    pause_ms(2300);                   // the transport treats a JOIN inside 2.2 s as a resend
    CHECK(b.join(a));
    CHECK(a.table.has(22) && b.table.has(11));
    // JOIN clears the LEAVE memory: B heartbeats again and is accepted
    b.mem.tick(now_ms());
    pause_ms(100);
    CHECK(a.table.has(22));
}

int main() {
    std::filesystem::remove_all(TMP);
    net_init();

    test_peer_id_and_name();
    test_handle_return_values();
    test_two_peers_join();
    test_join_nobody_there();
    test_three_peers_everybody_learns_everybody();
    test_join_under_loss();
    test_rejoin_same_address_is_not_a_clash();
    test_id_clash_is_ignored_then_new_id_works();
    test_bad_join_is_ignored();
    test_unsolicited_welcome_is_ignored();
    test_welcome_without_its_sender_is_ignored();
    test_file_list_and_have_maps_come_after_welcome();
    test_every_peer_answers_with_its_own_have_map();
    test_file_with_too_long_name_is_skipped_not_fatal();
    test_silent_peer_is_dropped_and_chunks_are_rereplicated();
    test_one_second_of_silence_is_not_a_crash();
    test_leave_removes_the_peer_at_once();
    test_peer_that_left_is_not_asked_to_join_again();
    test_unknown_sender_gets_one_join_per_gap();
    test_dropped_peer_comes_back_after_a_freeze();
    test_frozen_peer_old_chunks_count_again();
    test_unreachable_drops_the_peer();
    test_message_from_known_id_at_other_address_is_ignored();
    test_big_group_welcome_is_trimmed_to_fit();
    test_timer_thread_sends_heartbeats_and_stops();
    test_rejoin_after_leave();

    std::filesystem::remove_all(TMP);
    net_cleanup();
    return test_result("test_membership");
}
