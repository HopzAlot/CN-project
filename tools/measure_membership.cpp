// Membership and chat measurements for the report: join time, crash detection time and chat
// delivery under loss. Real peers on loopback in one process.
// Usage: measure_membership [runs]
#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "chat/chat.h"
#include "common/constants.h"
#include "common/socket_compat.h"
#include "membership/membership.h"
#include "storage/chunk_store.h"
#include "storage/storage_manager.h"

static const char* LO = "127.0.0.1";
static const char* TMP = "measure_membership_tmp";
static uint32_t next_seed = 1;

static std::string report;

// Collected and printed at the end, so the membership log lines do not break up the tables.
static void out(const char* fmt, ...) {
    char line[512];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(line, sizeof line, fmt, args);
    va_end(args);
    report += line;
}

static double now_us() {
    return (double)std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

static void sleep_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

static bool wait_until(const std::function<bool()>& cond, int timeout_ms) {
    double end = now_us() + timeout_ms * 1000.0;
    while (now_us() < end) {
        if (cond()) return true;
        sleep_ms(1);
    }
    return cond();
}

// One peer, wired the way PeerNode wires it (without the file parts).
struct Node {
    uint32_t id;
    sock_t sock = INVALID_SOCK;
    int port = 0;
    std::unique_ptr<ChunkStore> store;
    std::unique_ptr<StorageManager> storage;
    PeerTable table;
    std::unique_ptr<ReliableChannel> ch;
    std::unique_ptr<Membership> mem;
    std::unique_ptr<Chat> chat;
    std::mutex mu;
    std::map<std::string, std::vector<double>> got;   // text -> arrival times
    std::vector<std::string> order;                   // texts in arrival order
    bool up = false;

    Node(const std::string& name, int loss) : id(make_peer_id()) {
        if (!udp_open(0, sock)) {
            std::printf("cannot open a socket\n");
            std::exit(1);
        }
        port = udp_local_port(sock);
        store.reset(new ChunkStore(std::string(TMP) + "/" + std::to_string(id)));
        storage.reset(new StorageManager(id, *store));
        ch.reset(new ReliableChannel(sock, id));
        mem.reset(new Membership(*ch, *storage, table, id, name, port));
        chat.reset(new Chat(*ch, table, id));
        ch->set_loss_percent(loss, next_seed++);
        chat->set_on_chat([this](const PeerEntry&, const std::string& text, bool) {
            std::lock_guard<std::mutex> lock(mu);
            got[text].push_back(now_us());
            order.push_back(text);
        });
        ch->set_on_message([this](const Delivered& d) {
            if (!mem->handle(d)) chat->handle(d);
        });
        ch->set_on_unreachable([this](const std::string& ip, int p) { mem->handle_unreachable(ip, p); });
        ch->start();
        mem->start();
        up = true;
    }
    // shut down without LEAVE, like a killed process
    void crash() {
        if (!up) return;
        up = false;
        mem->stop();
        ch->stop();
        udp_close(sock);
    }
    ~Node() { crash(); }
};

typedef std::vector<std::unique_ptr<Node>> Group;

static bool full_mesh(const Group& g) {
    for (const auto& n : g)
        if (n->up && n->table.size() != g.size() - 1) return false;
    return true;
}

// The first peer starts the group, the others join through it, one after another.
static Group make_group(int size) {
    Group g;
    g.emplace_back(new Node("p0", 0));
    for (int i = 1; i < size; i++) {
        g.emplace_back(new Node("p" + std::to_string(i), 0));
        if (!g.back()->mem->join(LO, g[0]->port, JOIN_TIMEOUT_MS) || !wait_until([&] { return full_mesh(g); }, 5000)) {
            std::printf("could not build a group of %d\n", size);
            std::exit(1);
        }
    }
    return g;
}

struct Summary {
    double mean, median, p95, max;
};

static Summary summarise(std::vector<double> v) {
    Summary s = {0, 0, 0, 0};
    if (v.empty()) return s;
    std::sort(v.begin(), v.end());
    for (double x : v) s.mean += x;
    s.mean /= (double)v.size();
    s.median = v[v.size() / 2];
    s.p95 = v[(v.size() * 95) / 100 < v.size() ? (v.size() * 95) / 100 : v.size() - 1];
    s.max = v.back();
    return s;
}

// ---------------------------------------------------------------- join time

// Time for one new peer to join a group of `size` peers: until join() returns (it has the peer
// list) and until every peer has every other one in its table. Retries with a new id like the app.
static void measure_join(int size, int loss, int runs) {
    std::vector<double> welcomed, everyone;
    int failed = 0;
    for (int r = 0; r < runs; r++) {
        Group g = make_group(size);
        for (auto& n : g) n->ch->set_loss_percent(loss, next_seed++);
        double t0 = now_us();
        bool ok = false;
        for (int attempt = 0; attempt < JOIN_MAX_TRIES && !ok; attempt++) {
            if (attempt > 0) g.pop_back();
            g.emplace_back(new Node("new", loss));
            ok = g.back()->mem->join(LO, g[0]->port, JOIN_TIMEOUT_MS);
        }
        double t1 = now_us();
        if (!ok || !wait_until([&] { return full_mesh(g); }, 10000)) {
            failed++;
            continue;
        }
        welcomed.push_back((t1 - t0) / 1000.0);
        everyone.push_back((now_us() - t0) / 1000.0);
    }
    Summary a = summarise(welcomed), b = summarise(everyone);
    out("| %d | %d %% | %.1f | %.1f | %.1f | %.1f | %d of %d |\n", size, loss, a.median, a.max,
                b.median, b.max, failed, runs);
}

// ---------------------------------------------------------------- crash detection

enum Kind { CRASH_QUIET, CRASH_CHATTING, CLEAN_LEAVE };

// Time from killing one of 4 peers until all 3 others have dropped it.
static void measure_crash(Kind kind, int loss, int runs, std::mt19937& rng) {
    std::vector<double> times;
    int failed = 0;
    for (int r = 0; r < runs; r++) {
        Group g = make_group(4);
        for (auto& n : g) n->ch->set_loss_percent(loss, next_seed++);
        sleep_ms(1500 + (int)(rng() % 1000));   // kill at a random point between two heartbeats
        uint32_t victim = g[3]->id;
        double t0 = now_us();
        if (kind == CLEAN_LEAVE) g[3]->mem->leave();
        g[3]->crash();
        // chatting: the others have a packet waiting for the dead peer's ACK
        std::string err;
        if (kind == CRASH_CHATTING)
            for (int i = 0; i < 3; i++) g[i]->chat->send_all("still there?", err);
        bool gone = wait_until([&] {
            for (int i = 0; i < 3; i++)
                if (g[i]->table.has(victim)) return false;
            return true;
        }, 15000);
        if (gone) times.push_back((now_us() - t0) / 1000.0);
        else failed++;
    }
    Summary s = summarise(times);
    double min = times.empty() ? 0 : *std::min_element(times.begin(), times.end());
    const char* what = kind == CRASH_QUIET ? "crash, quiet group" : kind == CRASH_CHATTING ? "crash, chat in progress" : "quit (LEAVE)";
    out("| %s | %d %% | %.0f | %.0f | %.0f | %d of %d |\n", what, loss, min, s.median, s.max,
                failed, runs);
}

// ---------------------------------------------------------------- chat under loss

// One of 4 peers sends `messages` group messages, one every 100 ms, to the 3 others.
static void measure_chat(int loss, int runs, int messages) {
    std::vector<double> latency;
    int expected = 0, delivered = 0, duplicates = 0, out_of_order = 0;
    unsigned long long resends = 0;
    for (int r = 0; r < runs; r++) {
        Group g = make_group(4);
        sleep_ms(200);
        for (auto& n : g) n->ch->set_loss_percent(loss, next_seed++);
        unsigned long long before = g[0]->ch->stats().retransmissions;
        std::vector<double> sent(messages);
        std::string err;
        for (int i = 0; i < messages; i++) {
            sent[i] = now_us();
            g[0]->chat->send_all(std::to_string(i), err);
            sleep_ms(100);
        }
        wait_until([&] {
            for (int p = 1; p < 4; p++) {
                std::lock_guard<std::mutex> lock(g[p]->mu);
                if (g[p]->got.size() < (size_t)messages) return false;
            }
            return true;
        }, 15000);
        sleep_ms(500);   // a late duplicate would show up now
        resends += g[0]->ch->stats().retransmissions - before;
        for (int p = 1; p < 4; p++) {
            std::lock_guard<std::mutex> lock(g[p]->mu);
            expected += messages;
            int last = -1;
            for (const std::string& text : g[p]->order) {
                int i = std::atoi(text.c_str());
                if (i < last) out_of_order++;
                last = i;
            }
            for (const auto& kv : g[p]->got) {
                delivered++;
                duplicates += (int)kv.second.size() - 1;
                latency.push_back((kv.second[0] - sent[std::atoi(kv.first.c_str())]) / 1000.0);
            }
        }
    }
    Summary s = summarise(latency);
    out("| %d %% | %d of %d | %d | %d | %.1f | %.1f | %.1f | %.1f | %llu |\n", loss, delivered,
                expected, duplicates, out_of_order, s.median, s.mean, s.p95, s.max, resends);
}

int main(int argc, char** argv) {
    int runs = argc > 1 ? std::atoi(argv[1]) : 20;
    if (runs < 1) runs = 1;
    std::filesystem::remove_all(TMP);
    net_init();
    std::mt19937 rng(12345);

    out("\nJoin time (ms), %d runs per row\n", runs);
    out("| Group before | Loss | Peer list, median | max | Everyone knows everyone, median | max | Failed |\n|---|---|---|---|---|---|---|\n");
    for (int size : {1, 3, 7}) measure_join(size, 0, runs);
    for (int loss : {5, 10, 20}) measure_join(3, loss, runs);

    out("\nTime until all 3 others drop a peer (ms), %d runs per row\n", runs);
    out("| How it left | Loss | min | median | max | Not detected |\n|---|---|---|---|---|---|\n");
    for (int loss : {0, 20}) {
        measure_crash(CRASH_QUIET, loss, runs, rng);
        measure_crash(CRASH_CHATTING, loss, runs, rng);
        measure_crash(CLEAN_LEAVE, loss, runs, rng);
    }

    int chat_runs = runs < 5 ? runs : 5;
    out("\nChat, 1 sender to 3 receivers, 100 messages 100 ms apart, %d runs (latency in ms)\n", chat_runs);
    out("| Loss | Delivered | Duplicates | Out of order | median | mean | 95th | max | Resends by sender |\n|---|---|---|---|---|---|---|---|---|\n");
    for (int loss : {0, 5, 10, 20}) measure_chat(loss, chat_runs, 100);

    std::printf("%s", report.c_str());
    net_cleanup();
    std::filesystem::remove_all(TMP);
    return 0;
}
