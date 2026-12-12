// Chat on real loopback sockets. Most tests fill the peer tables by hand so that only chat is
// tested; the last one uses Membership too, wired the way the app will do it.
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

#include "chat/chat.h"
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
static const char* TMP = "test_chat_tmp";

static bool wait_until(const std::function<bool()>& cond, int timeout_ms) {
    for (int waited = 0; waited < timeout_ms; waited += 10) {
        if (cond()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return cond();
}

struct Got {
    uint32_t from_id;
    std::string from_name;
    std::string text;
    bool is_private;
};

// A peer with only the channel, the table and chat.
struct CPeer {
    uint32_t id;
    std::string name;
    sock_t sock;
    int port;
    PeerTable table;
    ReliableChannel ch;
    Chat chat;
    std::mutex mu;
    std::vector<Got> got;

    static sock_t open_sock(sock_t& out) {
        udp_open(0, out);
        return out;
    }
    CPeer(uint32_t id_, const std::string& name_, bool start = true)
        : id(id_), name(name_), sock(INVALID_SOCK), port(0), ch(open_sock(sock), id_),
          chat(ch, table, id_) {
        port = udp_local_port(sock);
        chat.set_on_chat([this](const PeerEntry& from, const std::string& text, bool priv) {
            std::lock_guard<std::mutex> lock(mu);
            Got g = {from.id, from.name, text, priv};
            got.push_back(g);
        });
        ch.set_on_message([this](const Delivered& d) { chat.handle(d); });
        if (start) ch.start();
    }
    ~CPeer() {
        ch.stop();
        udp_close(sock);
    }
    size_t count() {
        std::lock_guard<std::mutex> lock(mu);
        return got.size();
    }
    std::vector<Got> messages() {
        std::lock_guard<std::mutex> lock(mu);
        return got;
    }
    // message number i, or an empty one if there are fewer (a failing test must not crash)
    Got msg(size_t i) {
        std::lock_guard<std::mutex> lock(mu);
        if (i < got.size()) return got[i];
        Got none = {0, "", "", false};
        return none;
    }
    // texts received from one sender, in arrival order
    std::vector<std::string> texts_from(uint32_t sender) {
        std::vector<std::string> out;
        std::lock_guard<std::mutex> lock(mu);
        for (size_t i = 0; i < got.size(); i++)
            if (got[i].from_id == sender) out.push_back(got[i].text);
        return out;
    }
};

static void know(CPeer& a, CPeer& b) {
    PeerEntry e;
    e.id = b.id;
    e.name = b.name;
    e.ip = LO;
    e.port = b.port;
    e.last_seen_ms = now_ms();
    bool is_new = false;
    a.table.add(e, is_new);
}

static void introduce(CPeer& a, CPeer& b) {
    know(a, b);
    know(b, a);
}

static Delivered chat_packet(uint32_t sender, uint32_t target, const std::string& text, int port = 4000) {
    ChatMsg m;
    m.target_id = target;
    m.text = text;
    Delivered d;
    d.sender_id = sender;
    d.ip = LO;
    d.port = port;
    d.type = MSG_CHAT;
    d.stream = STREAM_CONTROL;
    encode_chat(m, d.payload);
    return d;
}

// ---------------------------------------------------------------- group chat

static void test_send_all_reaches_everybody_once() {
    CPeer a(11, "afaq"), b(22, "hamna"), c(33, "hamdan");
    introduce(a, b);
    introduce(a, c);
    introduce(b, c);

    std::string err;
    CHECK(b.chat.send_all("hello everyone", err));
    CHECK(err.empty());
    CHECK(wait_until([&] { return a.count() == 1 && c.count() == 1; }, 2000));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));   // a duplicate would show up now
    CHECK(a.count() == 1 && c.count() == 1);
    CHECK(b.count() == 0);                          // not echoed to the sender
    Got g = a.msg(0);
    CHECK(g.from_id == 22 && g.from_name == "hamna" && g.text == "hello everyone" && !g.is_private);
}

static void test_order_and_no_duplicates_under_loss() {
    CPeer a(11, "afaq"), b(22, "hamna"), c(33, "hamdan");
    introduce(a, b);
    introduce(a, c);
    introduce(b, c);
    a.ch.set_loss_percent(20, 1);
    b.ch.set_loss_percent(20, 2);
    c.ch.set_loss_percent(20, 3);

    const int N = 100;
    std::string err;
    for (int i = 0; i < N; i++) {
        CHECK(a.chat.send_all("a" + std::to_string(i), err));
        CHECK(b.chat.send_all("b" + std::to_string(i), err));     // everybody talks at the same time
    }
    CHECK(wait_until([&] { return a.count() == (size_t)N && b.count() == (size_t)N && c.count() == (size_t)(2 * N); }, 20000));
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    CHECK(a.count() == (size_t)N && b.count() == (size_t)N && c.count() == (size_t)(2 * N));

    // what each receiver got from one sender is exactly 0..N-1, in order, no repeats
    std::vector<std::string> want_a, want_b;
    for (int i = 0; i < N; i++) {
        want_a.push_back("a" + std::to_string(i));
        want_b.push_back("b" + std::to_string(i));
    }
    CHECK(b.texts_from(11) == want_a);
    CHECK(c.texts_from(11) == want_a);
    CHECK(a.texts_from(22) == want_b);
    CHECK(c.texts_from(22) == want_b);
}

static void test_limits_are_in_bytes() {
    CPeer a(11, "afaq"), b(22, "hamna");
    introduce(a, b);
    std::string err;

    std::string max(CHAT_TEXT_MAX, 'x');
    CHECK(a.chat.send_all(max, err));
    CHECK(wait_until([&] { return b.count() == 1; }, 2000));
    CHECK(b.msg(0).text == max);                    // all 1000 bytes arrive intact

    CHECK(!a.chat.send_all(max + "y", err));
    CHECK(err.find("1001") != std::string::npos && err.find("1000") != std::string::npos);

    // 3-byte characters: 333 of them are 999 bytes, 334 are 1002
    std::string euro;
    for (int i = 0; i < 333; i++) euro += "\xE2\x82\xAC";
    CHECK(a.chat.send_all(euro, err));
    CHECK(wait_until([&] { return b.count() == 2; }, 2000));
    CHECK(b.msg(1).text == euro);
    CHECK(!a.chat.send_all(euro + "\xE2\x82\xAC", err));

    CHECK(a.chat.send_private("hamna", max, err));
    CHECK(!a.chat.send_private("hamna", max + "y", err));
}

static void test_bad_text_is_refused_before_sending() {
    CPeer a(11, "afaq"), b(22, "hamna");
    introduce(a, b);
    std::string err;
    CHECK(!a.chat.send_all("", err) && !err.empty());
    CHECK(!a.chat.send_all("   ", err) && !err.empty());
    CHECK(!a.chat.send_all("\t \t", err) && !err.empty());
    CHECK(!a.chat.send_all("two\nlines", err) && !err.empty());
    CHECK(!a.chat.send_all("carriage\rreturn", err) && !err.empty());
    CHECK(!a.chat.send_all("escape\x1b[31m", err) && !err.empty());
    CHECK(!a.chat.send_all(std::string("nul\0byte", 8), err) && !err.empty());
    CHECK(!a.chat.send_all("del\x7f", err) && !err.empty());
    CHECK(!a.chat.send_private("hamna", "", err) && !err.empty());
    CHECK(!a.chat.send_private("hamna", "bad\nline", err) && !err.empty());
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    CHECK(b.count() == 0);                          // nothing went out

    // allowed: tab inside, spaces, punctuation, non-ASCII
    CHECK(a.chat.send_all("a\tb  c! \xC3\xA9", err));
    CHECK(wait_until([&] { return b.count() == 1; }, 2000));
    CHECK(b.msg(0).text == "a\tb  c! \xC3\xA9");
}

static void test_nobody_online() {
    CPeer a(11, "afaq");
    std::string err;
    CHECK(!a.chat.send_all("anyone?", err));
    CHECK(err.find("nobody") != std::string::npos);
    CHECK(!a.chat.send_private("hamna", "hi", err));
    CHECK(err.find("hamna") != std::string::npos);
}

static void test_full_queue_names_the_peer() {
    CPeer a(11, "afaq"), b(22, "hamna");
    sock_t dead_sock = INVALID_SOCK;
    udp_open(0, dead_sock);                         // reads nothing, never ACKs
    PeerEntry e;
    e.id = 44;
    e.name = "ghost";
    e.ip = LO;
    e.port = udp_local_port(dead_sock);
    e.last_seen_ms = now_ms();
    bool is_new = false;
    a.table.add(e, is_new);
    know(a, b);
    know(b, a);

    std::string err;
    // fill only ghost's queue: broadcasting thousands of messages could fill the live peer's too
    for (int i = 0; i < WINDOW_SIZE + SEND_QUEUE_LIMIT; i++) CHECK(a.chat.send_private("ghost", "x", err));

    const int N = 50;
    for (int i = 0; i < N; i++) {
        CHECK(!a.chat.send_all("m" + std::to_string(i), err));
        CHECK(err.find("ghost") != std::string::npos);
        CHECK(err.find("hamna") == std::string::npos);      // the live peer is not blamed
    }
    CHECK(wait_until([&] { return b.count() == (size_t)N; }, 20000));
    udp_close(dead_sock);
}

// ---------------------------------------------------------------- private chat

static void test_private_by_name_and_by_id() {
    CPeer a(11, "afaq"), b(22, "hamna"), c(33, "hamdan");
    introduce(a, b);
    introduce(a, c);
    introduce(b, c);
    std::string err;

    CHECK(a.chat.send_private("hamna", "psst", err));
    CHECK(a.chat.send_private("33", "by id", err));
    CHECK(wait_until([&] { return b.count() == 1 && c.count() == 1; }, 2000));
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    CHECK(b.count() == 1 && c.count() == 1);        // the third peer saw nothing of the other
    CHECK(b.msg(0).text == "psst" && b.msg(0).is_private && b.msg(0).from_id == 11);
    CHECK(c.msg(0).text == "by id" && c.msg(0).is_private);
}

static void test_private_errors() {
    CPeer a(11, "afaq"), s1(22, "sam"), s2(33, "sam"), h(44, "hamna");
    introduce(a, s1);
    introduce(a, s2);
    introduce(a, h);
    std::string err;

    CHECK(!a.chat.send_private("sam", "who?", err));          // two peers called sam
    CHECK(err.find("sam") != std::string::npos && err.find("22") != std::string::npos &&
          err.find("33") != std::string::npos);
    CHECK(a.chat.send_private("22", "you", err));             // the id settles it
    CHECK(wait_until([&] { return s1.count() == 1; }, 2000));
    CHECK(s2.count() == 0);

    CHECK(!a.chat.send_private("nobody", "x", err));
    CHECK(err.find("nobody") != std::string::npos);
    CHECK(!a.chat.send_private("Hamna", "x", err));           // names are case sensitive
    CHECK(!a.chat.send_private("55", "x", err));              // an id that is not online
    CHECK(!a.chat.send_private("0", "x", err));               // 0 means everyone, never a peer
    CHECK(!a.chat.send_private("4294967296", "x", err));      // does not fit in 32 bits
    CHECK(!a.chat.send_private("99999999999999999999", "x", err));
    CHECK(!a.chat.send_private("-22", "x", err));
    CHECK(!a.chat.send_private("22 ", "x", err));
    CHECK(!a.chat.send_private("11", "to myself", err));      // I am not in my own table
    CHECK(!a.chat.send_private("afaq", "to myself", err));
    CHECK(!a.chat.send_private("", "x", err));
    CHECK(a.chat.send_private("hamna", "ok", err));
}

static void test_private_beats_numeric_name_clash() {
    // names cannot be all digits in a real group (is_valid_peer_name), but if a table holds one
    // anyway, the name wins over the id
    CPeer a(11, "afaq"), x(22, "22"), y(33, "yasir");
    introduce(a, x);
    introduce(a, y);
    std::string err;
    CHECK(a.chat.send_private("22", "hi", err));
    CHECK(wait_until([&] { return x.count() == 1; }, 2000));
    CHECK(y.count() == 0);
}

// ---------------------------------------------------------------- receiving

static void test_handle_rules() {
    CPeer a(11, "afaq", false);
    PeerEntry e;
    e.id = 22;
    e.name = "hamna";
    e.ip = LO;
    e.port = 4000;
    e.last_seen_ms = now_ms();
    bool is_new = false;
    a.table.add(e, is_new);

    // other message types are not chat's
    Delivered d = chat_packet(22, 0, "hi");
    d.type = MSG_HEARTBEAT;
    CHECK(!a.chat.handle(d));
    d.type = MSG_FILE_ANNOUNCE;
    CHECK(!a.chat.handle(d));
    CHECK(a.count() == 0);

    // for everyone and for me are shown, for somebody else is not
    CHECK(a.chat.handle(chat_packet(22, 0, "to all")));
    CHECK(a.chat.handle(chat_packet(22, 11, "to me")));
    CHECK(a.chat.handle(chat_packet(22, 33, "to someone else")));
    CHECK(a.count() == 2);
    CHECK(a.msg(0).text == "to all" && !a.msg(0).is_private);
    CHECK(a.msg(1).text == "to me" && a.msg(1).is_private);

    // a sender that is not in the table, or sits at another address, is dropped
    CHECK(a.chat.handle(chat_packet(99, 0, "from a stranger")));
    CHECK(a.chat.handle(chat_packet(22, 0, "from the wrong port", 4001)));
    CHECK(a.count() == 2);

    // payloads that do not parse, empty text, trailing bytes
    Delivered bad = chat_packet(22, 0, "x");
    bad.payload.push_back(0);
    CHECK(a.chat.handle(bad));
    bad.payload.assign(3, 1);
    CHECK(a.chat.handle(bad));
    bad.payload.clear();
    CHECK(a.chat.handle(bad));
    CHECK(a.chat.handle(chat_packet(22, 0, "")));
    CHECK(a.count() == 2);

    // control characters from a remote peer never reach the screen
    CHECK(a.chat.handle(chat_packet(22, 0, "red\x1b[31m\nline")));
    CHECK(a.count() == 3);
    CHECK(a.msg(2).text == "red?[31m?line");

    // a message from a peer that is gone from the table is dropped from then on
    PeerEntry removed;
    a.table.remove(22, removed);
    CHECK(a.chat.handle(chat_packet(22, 0, "late")));
    CHECK(a.count() == 3);
}

static void test_handle_without_callback_is_safe() {
    CPeer a(11, "afaq", false);
    PeerEntry e;
    e.id = 22;
    e.name = "hamna";
    e.ip = LO;
    e.port = 4000;
    e.last_seen_ms = now_ms();
    bool is_new = false;
    a.table.add(e, is_new);
    Chat quiet(a.ch, a.table, 11);                  // no set_on_chat
    CHECK(quiet.handle(chat_packet(22, 0, "hello")));
}

static void test_reply_from_inside_the_callback() {
    // the callback runs on the receiver thread and may send, like a bot or the CLI echoing
    CPeer a(11, "afaq"), b(22, "hamna", false);     // not started yet: the callback is set first
    introduce(a, b);
    b.chat.set_on_chat([&b](const PeerEntry& from, const std::string& text, bool) {
        std::string err;
        if (text == "ping") b.chat.send_private(from.name, "pong", err);
    });
    b.ch.start();
    std::string err;
    CHECK(a.chat.send_all("ping", err));
    CHECK(wait_until([&] { return a.count() == 1; }, 2000));
    CHECK(a.msg(0).text == "pong" && a.msg(0).is_private && a.msg(0).from_name == "hamna");
}

static void test_dropped_peer_gets_no_more_chat() {
    CPeer a(11, "afaq"), b(22, "hamna");
    introduce(a, b);
    std::string err;
    CHECK(a.chat.send_all("first", err));
    CHECK(wait_until([&] { return b.count() == 1; }, 2000));
    PeerEntry removed;
    CHECK(a.table.remove(22, removed));
    CHECK(!a.chat.send_all("second", err));        // nobody else is online
    CHECK(!a.chat.send_private("hamna", "third", err));
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    CHECK(b.count() == 1);
}

// ---------------------------------------------------------------- with membership

struct FullPeer {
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
    std::mutex mu;
    std::vector<Got> got;

    static sock_t open_sock(sock_t& out) {
        udp_open(0, out);
        return out;
    }
    FullPeer(uint32_t id_, const std::string& name_)
        : id(id_), name(name_), sock(INVALID_SOCK), port(0),
          store(std::string(TMP) + "/" + name_), storage(id_, store), ch(open_sock(sock), id_),
          mem(ch, storage, table, id_, name_, udp_local_port(sock)), chat(ch, table, id_) {
        port = udp_local_port(sock);
        chat.set_on_chat([this](const PeerEntry& from, const std::string& text, bool priv) {
            std::lock_guard<std::mutex> lock(mu);
            Got g = {from.id, from.name, text, priv};
            got.push_back(g);
        });
        // the router of the app: membership first, then chat
        ch.set_on_message([this](const Delivered& d) {
            if (mem.handle(d)) return;
            chat.handle(d);
        });
        ch.set_on_unreachable([this](const std::string& ip, int p) { mem.handle_unreachable(ip, p); });
        ch.start();
    }
    ~FullPeer() {
        mem.stop();
        ch.stop();
        udp_close(sock);
    }
    size_t count() {
        std::lock_guard<std::mutex> lock(mu);
        return got.size();
    }
};

static void test_chat_with_membership() {
    FullPeer a(11, "afaq"), b(22, "hamna"), c(33, "hamdan");
    CHECK(b.mem.join(LO, a.port, 3000));
    CHECK(c.mem.join(LO, a.port, 3000));
    CHECK(wait_until([&] { return a.table.size() == 2 && b.table.size() == 2 && c.table.size() == 2; }, 3000));

    // C says something right after joining: A and B already have it in their tables
    std::string err;
    CHECK(c.chat.send_all("I am here", err));
    CHECK(wait_until([&] { return a.count() == 1 && b.count() == 1; }, 2000));

    CHECK(a.chat.send_private("hamdan", "welcome", err));
    CHECK(wait_until([&] { return c.count() == 1; }, 2000));
    CHECK(b.count() == 1);

    // B leaves: chat to it is refused with a clear error, the others still talk
    b.mem.leave();
    CHECK(wait_until([&] { return !a.table.has(22) && !c.table.has(22); }, 2000));
    CHECK(!a.chat.send_private("hamna", "gone?", err));
    CHECK(a.chat.send_all("two of us", err));
    CHECK(wait_until([&] { return c.count() == 2; }, 2000));
    CHECK(b.count() == 1);
}

int main() {
    std::filesystem::remove_all(TMP);
    net_init();

    test_send_all_reaches_everybody_once();
    test_limits_are_in_bytes();
    test_bad_text_is_refused_before_sending();
    test_nobody_online();
    test_private_by_name_and_by_id();
    test_private_errors();
    test_private_beats_numeric_name_clash();
    test_handle_rules();
    test_handle_without_callback_is_safe();
    test_reply_from_inside_the_callback();
    test_dropped_peer_gets_no_more_chat();
    test_full_queue_names_the_peer();
    test_order_and_no_duplicates_under_loss();
    test_chat_with_membership();

    std::filesystem::remove_all(TMP);
    net_cleanup();
    return test_result("test_chat");
}
