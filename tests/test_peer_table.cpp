#include <atomic>
#include <string>
#include <thread>
#include <vector>

#include "check.h"
#include "membership/peer_table.h"

static PeerEntry make(uint32_t id, const std::string& name, int port, uint64_t seen = 0,
                      const std::string& ip = "127.0.0.1") {
    PeerEntry p;
    p.id = id;
    p.name = name;
    p.ip = ip;
    p.port = port;
    p.last_seen_ms = seen;
    return p;
}

static void test_add_and_find() {
    PeerTable t;
    bool is_new = false;
    CHECK(t.size() == 0 && t.list().empty() && t.ids().empty());

    CHECK(t.add(make(22, "afaq", 5002, 100), is_new) && is_new);
    CHECK(t.size() == 1 && t.has(22) && !t.has(33));

    PeerEntry e;
    CHECK(t.find(22, e));
    CHECK(e.id == 22 && e.name == "afaq" && e.ip == "127.0.0.1" && e.port == 5002 && e.last_seen_ms == 100);
    CHECK(!t.find(33, e));

    // same id from the same address is a refresh: new name, later last_seen
    CHECK(t.add(make(22, "afaq2", 5002, 500), is_new) && !is_new);
    CHECK(t.size() == 1);
    CHECK(t.find(22, e) && e.name == "afaq2" && e.last_seen_ms == 500);

    // an older last_seen never moves the clock back
    CHECK(t.add(make(22, "afaq2", 5002, 50), is_new) && !is_new);
    CHECK(t.find(22, e) && e.last_seen_ms == 500);
}

static void test_id_clash() {
    PeerTable t;
    bool is_new = false;
    CHECK(t.add(make(22, "afaq", 5002, 100), is_new));

    // same id from another port or another ip: refused, the old entry stays as it was
    is_new = true;
    CHECK(!t.add(make(22, "rehan", 6000, 900), is_new) && !is_new);
    CHECK(!t.add(make(22, "rehan", 5002, 900, "127.0.0.2"), is_new) && !is_new);

    PeerEntry e;
    CHECK(t.find(22, e) && e.name == "afaq" && e.port == 5002 && e.ip == "127.0.0.1" && e.last_seen_ms == 100);
    CHECK(t.size() == 1);
}

static void test_invalid_entries() {
    PeerTable t;
    bool is_new = true;
    CHECK(!t.add(make(0, "zero", 5000), is_new) && !is_new);
    CHECK(!t.add(make(1, "", 5000), is_new));
    CHECK(!t.add(make(1, "x", 5000, 0, ""), is_new));
    CHECK(!t.add(make(1, "x", 0), is_new));
    CHECK(!t.add(make(1, "x", -1), is_new));
    CHECK(!t.add(make(1, "x", 65536), is_new));
    CHECK(t.size() == 0);

    CHECK(t.add(make(1, "x", 1), is_new));
    CHECK(t.add(make(2, "y", 65535), is_new));
    CHECK(t.size() == 2);
}

static void test_remove() {
    PeerTable t;
    bool is_new = false;
    t.add(make(11, "hamna", 5001, 7), is_new);
    t.add(make(22, "afaq", 5002), is_new);

    PeerEntry gone;
    CHECK(t.remove(11, gone) && gone.id == 11 && gone.name == "hamna" && gone.last_seen_ms == 7);
    CHECK(!t.has(11) && t.size() == 1);

    PeerEntry again;
    CHECK(!t.remove(11, again) && again.id == 0);
    CHECK(!t.remove(99, again));
    CHECK(t.has(22));

    // after a remove the same id may come back from another address (restart on a new port)
    CHECK(t.add(make(11, "hamna", 5555), is_new) && is_new);
}

static void test_find_by_addr() {
    PeerTable t;
    bool is_new = false;
    t.add(make(22, "afaq", 5002), is_new);
    t.add(make(33, "hamdan", 5003), is_new);
    t.add(make(44, "rehan", 5003, 0, "192.168.1.9"), is_new);

    PeerEntry e;
    CHECK(t.find_by_addr("127.0.0.1", 5003, e) && e.id == 33);
    CHECK(t.find_by_addr("192.168.1.9", 5003, e) && e.id == 44);
    CHECK(!t.find_by_addr("127.0.0.1", 5004, e));
    CHECK(!t.find_by_addr("127.0.0.2", 5002, e));
    CHECK(!t.find_by_addr("", 0, e));
}

static void test_find_by_name() {
    PeerTable t;
    bool is_new = false;
    t.add(make(5, "ali", 5005), is_new);
    t.add(make(3, "ali", 5003), is_new);
    t.add(make(7, "sara", 5007), is_new);
    t.add(make(9, "Ali", 5009), is_new);

    std::vector<PeerEntry> a = t.find_by_name("ali");
    CHECK(a.size() == 2 && a[0].id == 3 && a[1].id == 5);   // sorted by id
    CHECK(t.find_by_name("Ali").size() == 1);               // exact, case counts
    CHECK(t.find_by_name("sara").size() == 1);
    CHECK(t.find_by_name("al").empty());                    // not a prefix search
    CHECK(t.find_by_name("").empty());
    CHECK(t.find_by_name("nobody").empty());
}

static void test_touch() {
    PeerTable t;
    bool is_new = false;
    t.add(make(22, "afaq", 5002, 100), is_new);

    CHECK(!t.touch(99, 500));
    CHECK(t.touch(22, 900));
    PeerEntry e;
    CHECK(t.find(22, e) && e.last_seen_ms == 900);
    CHECK(t.touch(22, 400));   // known peer, but an older time changes nothing
    CHECK(t.find(22, e) && e.last_seen_ms == 900);
}

static void test_silent_peers() {
    PeerTable t;
    bool is_new = false;
    CHECK(t.silent_peers(1000, 5000).empty());

    t.add(make(1, "a", 5001, 1000), is_new);
    t.add(make(2, "b", 5002, 2000), is_new);
    t.add(make(3, "c", 5003, 5500), is_new);

    // exactly the timeout counts as silent, one millisecond less does not
    std::vector<PeerEntry> s = t.silent_peers(6000, 5000);
    CHECK(s.size() == 1 && s[0].id == 1);
    CHECK(t.silent_peers(5999, 5000).empty());

    s = t.silent_peers(7000, 5000);
    CHECK(s.size() == 2 && s[0].id == 1 && s[1].id == 2);

    // a heartbeat in time saves the peer
    t.touch(1, 6500);
    s = t.silent_peers(7000, 5000);
    CHECK(s.size() == 1 && s[0].id == 2);

    // last_seen in the future is not silent, and nothing is removed by asking
    t.add(make(4, "d", 5004, 9000), is_new);
    s = t.silent_peers(7000, 5000);
    CHECK(s.size() == 1 && s[0].id == 2);
    CHECK(t.size() == 4);
}

static void test_list_and_ids_are_sorted() {
    PeerTable t;
    bool is_new = false;
    t.add(make(30, "c", 5030), is_new);
    t.add(make(10, "a", 5010), is_new);
    t.add(make(20, "b", 5020), is_new);

    std::vector<PeerEntry> all = t.list();
    CHECK(all.size() == 3 && all[0].id == 10 && all[1].id == 20 && all[2].id == 30);
    std::vector<uint32_t> ids = t.ids();
    CHECK(ids.size() == 3 && ids[0] == 10 && ids[1] == 20 && ids[2] == 30);

    // list() is a copy, changing the table later does not change it
    PeerEntry gone;
    t.remove(10, gone);
    CHECK(all.size() == 3 && t.size() == 2);
}

// The receiver thread, the timer thread and the CLI all use the table at once.
// File level on purpose: MSVC refuses a local const used in a lambda without capturing it.
static const int THREADS = 4;
static const int PER_THREAD = 200;

static void test_threads() {
    PeerTable t;
    std::atomic<int> errors(0);

    std::vector<std::thread> workers;
    for (int w = 0; w < THREADS; w++) {
        workers.push_back(std::thread([&t, &errors, w]() {
            for (int i = 0; i < PER_THREAD; i++) {
                uint32_t id = (uint32_t)(w * 1000 + i + 1);
                bool is_new = false;
                if (!t.add(make(id, "p", 5000 + w, (uint64_t)i), is_new) || !is_new) errors++;
                t.touch(id, (uint64_t)i + 10);
                t.list();
                t.silent_peers(1000, 5);
                PeerEntry e;
                if (!t.find(id, e)) errors++;
                PeerEntry removed;
                if (i % 2 == 1 && !t.remove(id, removed)) errors++;
            }
        }));
    }
    for (std::thread& th : workers) th.join();

    CHECK(errors == 0);
    CHECK(t.size() == (size_t)(THREADS * PER_THREAD / 2));
}

int main() {
    test_add_and_find();
    test_id_clash();
    test_invalid_entries();
    test_remove();
    test_find_by_addr();
    test_find_by_name();
    test_touch();
    test_silent_peers();
    test_list_and_ids_are_sorted();
    test_threads();
    return test_result("test_peer_table");
}
