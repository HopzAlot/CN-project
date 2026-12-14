#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "check.h"
#include "common/constants.h"
#include "common/socket_compat.h"
#include "common/time_util.h"
#include "node/peer_node.h"

static const char* TMP = "test_peer_node_tmp";
static const char* LO = "127.0.0.1";

static bool wait_until(const std::function<bool()>& cond, int timeout_ms) {
    uint64_t end = now_ms() + timeout_ms;
    while (now_ms() < end) {
        if (cond()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return cond();
}

static std::unique_ptr<PeerNode> make_node(const std::string& name, Chat::ShowFn on_chat = Chat::ShowFn(),
                                           PeerNode::NoticeFn on_notice = PeerNode::NoticeFn()) {
    std::unique_ptr<PeerNode> n(new PeerNode(name, 0, std::string(TMP) + "/" + name));
    n->set_on_chat(on_chat);
    n->set_on_notice(on_notice);
    std::string err;
    CHECK(n->start(err));
    return n;
}

static std::vector<uint8_t> make_content(size_t size) {
    std::vector<uint8_t> c(size);
    for (size_t i = 0; i < size; i++) c[i] = (uint8_t)(i * 29 + i / 811);
    return c;
}

static size_t copies(const std::vector<PeerNode*>& nodes) {
    size_t n = 0;
    for (PeerNode* p : nodes) n += p->chunks_on_disk();
    return n;
}

static void test_group() {
    std::filesystem::remove_all(TMP);
    const uint32_t CHUNKS = 24;
    std::vector<uint8_t> content = make_content((size_t)CHUNKS * CHUNK_SIZE - 3000);
    std::string src = std::string(TMP) + "/data.bin";
    std::filesystem::create_directories(TMP);
    std::ofstream(src, std::ios::binary).write((const char*)content.data(), (std::streamsize)content.size());

    std::atomic<int> chats(0);
    Chat::ShowFn count = [&](const PeerEntry&, const std::string&, bool) { chats++; };
    std::unique_ptr<PeerNode> a = make_node("a"), b = make_node("b", count), c = make_node("c", count),
                              d = make_node("d", count);

    std::string err;
    for (PeerNode* n : {b.get(), c.get(), d.get()}) CHECK(n->join(LO, a->port(), err));
    std::vector<PeerNode*> four = {a.get(), b.get(), c.get(), d.get()};
    CHECK(wait_until([&] {
        for (PeerNode* n : four)
            if (n->peers().size() != 3) return false;
        return true;
    }, 8000));
    std::this_thread::sleep_for(std::chrono::milliseconds(JOIN_SYNC_DELAY_MS + 1500));

    CHECK(a->chat_all("hello", err));
    CHECK(a->share(src, err));
    CHECK(!a->share(src, err));
    CHECK(wait_until([&] { return copies(four) >= (size_t)CHUNKS * REPLICATION; }, 30000));
    CHECK(wait_until([&] {
        for (PeerNode* n : four)
            if (n->files().size() != 1) return false;
        return true;
    }, 5000));
    CHECK(wait_until([&] { return chats == 3; }, 5000));

    // a late joiner learns the file, then downloads it while a holder crashes
    std::atomic<int> done_notes(0);
    std::unique_ptr<PeerNode> e = make_node("e", Chat::ShowFn(), [&](const std::string& t) {
        std::printf("e: %s\n", t.c_str());
        if (t.find("downloaded") == 0) done_notes++;
    });
    CHECK(e->join(LO, a->port(), err));
    CHECK(wait_until([&] { return e->files().size() == 1 && e->peers().size() == 4; }, 8000));
    CHECK(!e->download("nothing.bin", err));
    CHECK(wait_until([&] {
        for (uint32_t i = 0; i < CHUNKS; i++)
            if (e->live_holders(e->files()[0].file_id, i) == 0) return false;
        return true;
    }, 10000));

    CHECK(e->download("data.bin", err));
    CHECK(!e->download("data.bin", err));
    CHECK(wait_until([&] { return e->download_info().done >= 3; }, 20000));
    b->crash();
    CHECK(wait_until([&] {
        DownloadState st = e->download_info().state;
        return st == DL_DONE || st == DL_FAILED;
    }, 60000));
    if (e->download_info().state == DL_FAILED) std::printf("failed: %s\n", e->download_info().reason.c_str());
    CHECK(e->download_info().state == DL_DONE);
    CHECK(wait_until([&] { return done_notes == 1; }, 5000));
    std::vector<uint8_t> got;
    CHECK(e->take_downloaded(got));
    CHECK(got == content);

    std::ifstream in(std::string(TMP) + "/e/downloads/data.bin", std::ios::binary);
    std::vector<uint8_t> disk((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK(disk == content);

    for (PeerNode* n : {a.get(), c.get(), d.get(), e.get()}) n->stop();
}

// one holder has every chunk damaged on its disk: it answers CHUNK_ERR at once and the other
// holder serves the chunk, so the download does not wait for a chunk timeout
static void test_damaged_chunk_on_holder() {
    std::filesystem::remove_all(TMP);
    const uint32_t CHUNKS = 12;
    std::vector<uint8_t> content = make_content((size_t)CHUNKS * CHUNK_SIZE - 100);
    std::string src = std::string(TMP) + "/data.bin";
    std::filesystem::create_directories(TMP);
    std::ofstream(src, std::ios::binary).write((const char*)content.data(), (std::streamsize)content.size());

    std::unique_ptr<PeerNode> a = make_node("a"), b = make_node("b"), c = make_node("c");
    std::string err;
    CHECK(b->join(LO, a->port(), err));
    CHECK(c->join(LO, a->port(), err));
    std::vector<PeerNode*> three = {a.get(), b.get(), c.get()};
    CHECK(wait_until([&] {
        for (PeerNode* n : three)
            if (n->peers().size() != 2) return false;
        return true;
    }, 8000));
    std::this_thread::sleep_for(std::chrono::milliseconds(JOIN_SYNC_DELAY_MS + 1500));
    CHECK(a->share(src, err));
    CHECK(wait_until([&] { return copies(three) >= (size_t)CHUNKS * REPLICATION; }, 30000));

    int damaged = 0;
    for (const auto& f : std::filesystem::recursive_directory_iterator(std::string(TMP) + "/b")) {
        if (f.path().extension() != ".chk") continue;
        std::fstream file(f.path(), std::ios::in | std::ios::out | std::ios::binary);
        char ch = 0;
        file.get(ch);
        file.seekp(0);
        file.put((char)(ch ^ 0x01));
        damaged++;
    }
    CHECK(damaged > 0);

    // a holds some chunks itself, the others are on b and c and b's copies are bad
    uint64_t start = now_ms();
    CHECK(a->download("data.bin", err));
    CHECK(wait_until([&] {
        DownloadState st = a->download_info().state;
        return st == DL_DONE || st == DL_FAILED;
    }, 30000));
    uint64_t took = now_ms() - start;
    if (a->download_info().state == DL_FAILED) std::printf("failed: %s\n", a->download_info().reason.c_str());
    CHECK(a->download_info().state == DL_DONE);
    CHECK(took < CHUNK_TIMEOUT_MS);
    std::vector<uint8_t> got;
    CHECK(wait_until([&] { return a->take_downloaded(got); }, 5000));   // the pump thread hands it over
    CHECK(got == content);
    std::printf("download with %d damaged chunks on b: %llu ms\n", damaged, (unsigned long long)took);

    for (PeerNode* n : three) n->stop();
}

static void test_join_fails() {
    std::unique_ptr<PeerNode> n = make_node("lonely");
    std::string err;
    CHECK(!n->join(LO, 9, err));
    CHECK(!err.empty());
    n->stop();
}

static void test_bad_input() {
    PeerNode bad("123", 0, std::string(TMP) + "/bad");
    std::string err;
    CHECK(!bad.start(err) && !err.empty());

    std::unique_ptr<PeerNode> n = make_node("solo");
    CHECK(!n->share(std::string(TMP) + "/missing.bin", err));
    CHECK(!n->download("x", err));
    CHECK(!n->chat_all("hi", err));
    n->stop();
}

// notices one peer printed, safe to read from the test thread
struct Notes {
    std::mutex mu;
    std::vector<std::string> lines;
    PeerNode::NoticeFn fn() {
        return [this](const std::string& t) {
            std::lock_guard<std::mutex> lock(mu);
            lines.push_back(t);
        };
    }
    bool has(const std::string& part) {
        std::lock_guard<std::mutex> lock(mu);
        for (const std::string& l : lines)
            if (l.find(part) != std::string::npos) return true;
        return false;
    }
};

static size_t lost_chunks(PeerNode& p, uint32_t file_id, uint32_t chunks) {
    size_t n = 0;
    for (uint32_t i = 0; i < chunks; i++)
        if (p.live_holders(file_id, i) == 0) n++;
    return n;
}

// Two holders crash together, so some chunks have no copy: every peer reports the file incomplete.
// One of them restarts with its folder and rejoins: every peer, the one it joins through included,
// learns the chunks are back.
static void test_lost_chunks_and_rejoin() {
    std::filesystem::remove_all(TMP);
    const uint32_t CHUNKS = 24;
    std::vector<uint8_t> content = make_content((size_t)CHUNKS * CHUNK_SIZE);
    std::string src = std::string(TMP) + "/data.bin";
    std::filesystem::create_directories(TMP);
    std::ofstream(src, std::ios::binary).write((const char*)content.data(), (std::streamsize)content.size());

    std::map<std::string, Notes> notes;
    std::map<std::string, std::unique_ptr<PeerNode>> n;
    for (const char* name : {"a", "b", "c", "d"}) n[name] = make_node(name, Chat::ShowFn(), notes[name].fn());
    std::string err;
    for (const char* name : {"b", "c", "d"}) CHECK(n[name]->join(LO, n["a"]->port(), err));
    std::this_thread::sleep_for(std::chrono::milliseconds(JOIN_SYNC_DELAY_MS + 1500));
    CHECK(n["a"]->share(src, err));
    CHECK(wait_until([&] { return notes["a"].has("data.bin shared: all 24 chunks"); }, 30000));
    CHECK(n["a"]->upload_pending() == 0);
    uint32_t file_id = n["a"]->files()[0].file_id;

    // placement is round robin over the sorted ids: two neighbours share some chunks and nobody else has them
    std::vector<std::pair<uint32_t, std::string>> ring;
    for (auto& kv : n) ring.push_back(std::make_pair(kv.second->id(), kv.first));
    std::sort(ring.begin(), ring.end());
    std::string x, y;
    for (size_t i = 0; i < ring.size() && x.empty(); i++) {
        const std::string& p = ring[i].second;
        const std::string& q = ring[(i + 1) % ring.size()].second;
        if (p != "a" && q != "a") {
            x = p;
            y = q;
        }
    }
    std::string other;
    for (const char* name : {"b", "c", "d"})
        if (name != x && name != y) other = name;
    n[x]->crash();
    n[y]->crash();
    n[x].reset();
    n[y].reset();

    CHECK(wait_until([&] { return notes[other].has("data.bin is incomplete"); }, 12000));
    CHECK(wait_until([&] { return notes["a"].has("data.bin is incomplete"); }, 2000));
    CHECK(lost_chunks(*n["a"], file_id, CHUNKS) > 0);
    // lost after the file was complete: download says so instead of "try again"
    CHECK(!n[other]->download("data.bin", err));
    CHECK(err.find("data.bin is incomplete: " + std::to_string(lost_chunks(*n[other], file_id, CHUNKS)) +
                   " of 24 chunks have no copy (their holders left)") != std::string::npos);

    // x comes back with its chunks on disk
    n[x] = make_node(x, Chat::ShowFn(), notes[x + "2"].fn());
    CHECK(n[x]->join(LO, n["a"]->port(), err));
    CHECK(wait_until([&] {
        return lost_chunks(*n["a"], file_id, CHUNKS) == 0 && lost_chunks(*n[other], file_id, CHUNKS) == 0;
    }, 8000));
    CHECK(wait_until([&] { return notes["a"].has("data.bin is complete again"); }, 3000));

    for (auto& kv : n)
        if (kv.second) kv.second->stop();
}

// A holder leaves while the share is still being sent. The sharer is told, quit can see the upload
// is not finished, and the chunks the holder never stored are sent to other peers, so in the end
// every chunk has REPLICATION copies again. b_stores_first > 0: b leaves only after it stored that
// many chunks, whose other holder may not have them yet (they must be sent again too).
static void test_holder_leaves_during_share(size_t b_stores_first) {
    std::filesystem::remove_all(TMP);
    const uint32_t CHUNKS = 64;
    std::vector<uint8_t> content = make_content((size_t)CHUNKS * CHUNK_SIZE);
    std::string src = std::string(TMP) + "/big.bin";
    std::filesystem::create_directories(TMP);
    std::ofstream(src, std::ios::binary).write((const char*)content.data(), (std::streamsize)content.size());

    Notes notes;
    std::unique_ptr<PeerNode> a = make_node("a", Chat::ShowFn(), notes.fn()), b = make_node("b"), c = make_node("c"),
                              d = make_node("d");
    std::string err;
    for (PeerNode* n : {b.get(), c.get(), d.get()}) CHECK(n->join(LO, a->port(), err));
    std::this_thread::sleep_for(std::chrono::milliseconds(JOIN_SYNC_DELAY_MS + 1500));
    a->set_loss_percent(20);    // slow the upload down so b surely leaves in the middle
    CHECK(a->share(src, err));
    CHECK(a->upload_pending() > 0);
    if (b_stores_first > 0) CHECK(wait_until([&] { return b->chunks_on_disk() >= b_stores_first; }, 20000));
    b->stop();
    CHECK(wait_until([&] { return notes.has("big.bin: b left"); }, 12000));
    CHECK(a->upload_pending() > 0);     // c and d are still receiving
    a->set_loss_percent(0);
    CHECK(wait_until([&] { return notes.has("big.bin shared: all 64 chunks"); }, 30000));
    CHECK(a->upload_pending() == 0);

    // every chunk has 2 copies among the peers still here (counted on disk, not from a map)
    std::vector<PeerNode*> three = {a.get(), c.get(), d.get()};
    uint32_t file_id = a->files()[0].file_id;
    CHECK(wait_until([&] {
        for (uint32_t i = 0; i < CHUNKS; i++)
            if (c->live_holders(file_id, i) < (size_t)REPLICATION) return false;
        return true;
    }, 10000));
    CHECK(copies(three) >= (size_t)CHUNKS * REPLICATION);
    {
        std::lock_guard<std::mutex> lock(notes.mu);
        for (const std::string& l : notes.lines)
            if (l.find("big.bin") != std::string::npos) std::printf("a: %s\n", l.c_str());
    }
    for (PeerNode* n : three) n->stop();
}

// The sharer quits right after `share`, so the chunks still in its queue reach nobody. It starts
// again with the same folder and shares the same file: only the lost chunks are sent, under the
// old file id, and every peer can download the whole file. Also the errors around it.
static void test_resume_share_after_quit() {
    std::filesystem::remove_all(TMP);
    const uint32_t CHUNKS = 300;
    std::vector<uint8_t> content = make_content((size_t)CHUNKS * CHUNK_SIZE - 777);
    std::string src = std::string(TMP) + "/big.bin";
    std::string other_src = std::string(TMP) + "/other/big.bin";
    std::filesystem::create_directories(std::string(TMP) + "/other");
    std::ofstream(src, std::ios::binary).write((const char*)content.data(), (std::streamsize)content.size());
    std::vector<uint8_t> changed = content;
    changed[5] ^= 1;
    std::ofstream(other_src, std::ios::binary).write((const char*)changed.data(), (std::streamsize)changed.size());

    std::map<std::string, Notes> notes;
    std::map<std::string, std::unique_ptr<PeerNode>> n;
    for (const char* name : {"a", "b", "c", "d"}) n[name] = make_node(name, Chat::ShowFn(), notes[name].fn());
    std::string err;
    for (const char* name : {"b", "c", "d"}) CHECK(n[name]->join(LO, n["a"]->port(), err));
    std::this_thread::sleep_for(std::chrono::milliseconds(JOIN_SYNC_DELAY_MS + 1500));

    CHECK(n["a"]->share(src, err));
    CHECK(!n["a"]->share(src, err));                     // its own upload is still running
    CHECK(err.find("still being shared") != std::string::npos);
    CHECK(wait_until([&] { return n["b"]->files().size() == 1; }, 3000));
    CHECK(!n["b"]->download("big.bin", err));            // chunks still on the way, not lost
    CHECK(err.find("not known yet") != std::string::npos);
    uint32_t file_id = n["a"]->files()[0].file_id;
    CHECK(n["a"]->upload_pending() > 0);
    CHECK(lost_chunks(*n["a"], file_id, CHUNKS) > 0);   // the sharer counts only confirmed copies
    n["a"]->stop();                                      // quit at once: the queue is lost
    n["a"].reset();

    // the others settle (re-replication of a's own chunks), some chunks stay without a copy
    CHECK(wait_until([&] { return notes["b"].has("big.bin is incomplete"); }, 15000));
    size_t lost = lost_chunks(*n["b"], file_id, CHUNKS);
    CHECK(lost > 0);
    CHECK(!n["b"]->download("big.bin", err));
    CHECK(err.find("big.bin is incomplete: " + std::to_string(lost) + " of 300 chunks have no copy (their holders left)") != std::string::npos);

    n["a"] = make_node("a", Chat::ShowFn(), notes["a2"].fn());
    CHECK(n["a"]->join(LO, n["b"]->port(), err));
    CHECK(!n["a"]->share(src, err));                     // maps of the others not in yet
    CHECK(err.find("joined just now") != std::string::npos);
    CHECK(!n["a"]->download("big.bin", err));
    CHECK(err.find("not known yet") != std::string::npos);   // lost chunks, but too early to call them lost
    std::this_thread::sleep_for(std::chrono::milliseconds(3200));
    CHECK(!n["a"]->share(other_src, err));               // same name, other content
    CHECK(err.find("different content") != std::string::npos);
    // a's own chunks on disk count again, so fewer may be missing than before it came back
    size_t still = lost_chunks(*n["a"], file_id, CHUNKS);
    CHECK(still > 0 && still <= lost);
    CHECK(n["a"]->share(src, err));
    CHECK(notes["a2"].has("resuming big.bin: " + std::to_string(still) + " of 300 chunks had no copy"));
    CHECK(wait_until([&] { return notes["a2"].has("big.bin shared: all 300 chunks"); }, 30000));

    std::vector<PeerNode*> all = {n["a"].get(), n["b"].get(), n["c"].get(), n["d"].get()};
    for (PeerNode* p : all) {
        CHECK(p->files().size() == 1);
        CHECK(p->files()[0].file_id == file_id);         // no second copy of the file under a new id
        CHECK(wait_until([&] { return lost_chunks(*p, file_id, CHUNKS) == 0; }, 5000));
    }
    CHECK(wait_until([&] { return notes["b"].has("big.bin is complete again"); }, 3000));
    CHECK(!n["a"]->share(src, err));
    CHECK(err.find("already shared and complete") != std::string::npos);

    CHECK(n["c"]->download("big.bin", err, false));
    CHECK(wait_until([&] {
        DownloadState st = n["c"]->download_info().state;
        return st == DL_DONE || st == DL_FAILED;
    }, 60000));
    if (n["c"]->download_info().state == DL_FAILED) std::printf("failed: %s\n", n["c"]->download_info().reason.c_str());
    CHECK(n["c"]->download_info().state == DL_DONE);
    CHECK(wait_until([&] { return notes["c"].has("downloaded big.bin"); }, 5000));
    std::vector<uint8_t> got;
    CHECK(n["c"]->take_downloaded(got));
    CHECK(got == content);

    for (auto& kv : n)
        if (kv.second) kv.second->stop();
}

// A peer that joins later gets the earlier group messages from the peer it joined through, in
// order and once. Private messages are not kept.
static void test_chat_history() {
    std::filesystem::remove_all(TMP);
    std::unique_ptr<PeerNode> a = make_node("a"), b = make_node("b");
    std::string err;
    CHECK(b->join(LO, a->port(), err));
    CHECK(wait_until([&] { return a->peers().size() == 1; }, 5000));
    CHECK(a->chat_all("one", err));
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    CHECK(b->chat_all("two", err));
    CHECK(b->chat_private("a", "secret", err));
    std::this_thread::sleep_for(std::chrono::milliseconds(500));

    std::mutex mu;
    std::vector<std::string> old;
    std::unique_ptr<PeerNode> c(new PeerNode("c", 0, std::string(TMP) + "/c"));
    c->set_on_history([&](const std::string& name, const std::string& text) {
        std::lock_guard<std::mutex> lock(mu);
        old.push_back(name + ": " + text);
    });
    CHECK(c->start(err));
    CHECK(c->join(LO, a->port(), err));
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    {
        std::lock_guard<std::mutex> lock(mu);
        CHECK(old == (std::vector<std::string>{"a: one", "b: two"}));
    }
    for (PeerNode* n : {a.get(), b.get(), c.get()}) n->stop();
}

int main() {
    net_init();
    test_bad_input();
    test_join_fails();
    test_group();
    test_damaged_chunk_on_holder();
    test_chat_history();
    test_lost_chunks_and_rejoin();
    test_holder_leaves_during_share(0);
    test_holder_leaves_during_share(4);
    test_resume_share_after_quit();
    std::filesystem::remove_all(TMP);
    net_cleanup();
    return test_result("test_peer_node");
}
