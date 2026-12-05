// Download time against the number of sources, and failover time when a source is killed.
// Usage: measure_download [file_mib] [repetitions]
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <thread>

#include "common/constants.h"
#include "common/crc32.h"
#include "common/socket_compat.h"
#include "common/time_util.h"
#include "node/peer_node.h"

static const char* TMP = "measure_download_tmp";
static const char* LO = "127.0.0.1";

static bool wait_until(const std::function<bool()>& cond, int timeout_ms) {
    uint64_t end = now_ms() + timeout_ms;
    while (now_ms() < end) {
        if (cond()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return cond();
}

static void sleep_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

struct Result {
    bool ok = false;
    uint64_t download_ms = 0;
    int sources_used = 0;
    int failovers = 0;
    int timeouts = 0;
    uint64_t after_kill_ms = 0;
};

static std::unique_ptr<PeerNode> make_node(const std::string& name) {
    std::unique_ptr<PeerNode> n(new PeerNode(name, 0, std::string(TMP) + "/" + name));
    std::string err;
    if (!n->start(err)) {
        std::fprintf(stderr, "start failed: %s\n", err.c_str());
        std::exit(1);
    }
    return n;
}

// sources peers hold the file, one more peer downloads it. kill_one: a source is killed at 25 %.
static Result run(int sources, const std::vector<uint8_t>& content, const std::string& src, bool kill_one) {
    size_t file_bytes = content.size();
    std::filesystem::remove_all(std::string(TMP) + "/nodes");
    Result r;
    std::vector<std::unique_ptr<PeerNode>> holders;
    for (int i = 0; i < sources; i++) holders.push_back(make_node("nodes/s" + std::to_string(i)));
    for (int i = 1; i < sources; i++) {
        std::string err;
        if (!holders[i]->join(LO, holders[0]->port(), err)) return r;
    }
    wait_until([&] {
        for (auto& h : holders)
            if (h->peers().size() != (size_t)sources - 1) return false;
        return true;
    }, 10000);
    sleep_ms(JOIN_SYNC_DELAY_MS + 1500);

    std::string err;
    if (!holders[0]->share(src, err)) {
        std::fprintf(stderr, "share failed: %s\n", err.c_str());
        return r;
    }
    uint32_t chunks = chunks_for_size(file_bytes);
    wait_until([&] {
        size_t n = 0;
        for (auto& h : holders) n += h->chunks_on_disk();
        return n >= (size_t)chunks * REPLICATION;
    }, 120000);

    std::unique_ptr<PeerNode> e = make_node("nodes/downloader");
    if (!e->join(LO, holders[0]->port(), err)) return r;
    if (!wait_until([&] { return e->files().size() == 1; }, 10000)) return r;
    uint32_t file_id = e->files()[0].file_id;
    wait_until([&] {
        for (uint32_t i = 0; i < chunks; i++)
            if (e->live_holders(file_id, i) == 0) return false;
        return true;
    }, 20000);

    // wait until the join sync has stopped, so it does not compete with the download
    size_t last = e->chunks_on_disk();
    int stable = 0;
    while (stable < 15) {
        sleep_ms(200);
        size_t now = e->chunks_on_disk();
        stable = (now == last) ? stable + 1 : 0;
        last = now;
    }

    uint64_t killed_at = 0;
    if (!e->download("data.bin", err, false)) {
        std::fprintf(stderr, "download failed to start: %s\n", err.c_str());
        return r;
    }
    if (kill_one) {
        wait_until([&] { return e->download_info().done >= chunks / 4; }, 60000);
        killed_at = now_ms();
        holders[sources - 1]->crash();
    }
    wait_until([&] {
        DownloadState st = e->download_info().state;
        return st == DL_DONE || st == DL_FAILED;
    }, 120000);

    DownloadStats s = e->download_stats();
    r.ok = e->download_info().state == DL_DONE;
    r.download_ms = s.end_ms - s.start_ms;
    for (const auto& c : s.chunks_from)
        if (c.second > 0) r.sources_used++;
    r.failovers = s.failovers;
    r.timeouts = s.timeouts;
    if (killed_at) r.after_kill_ms = s.end_ms - killed_at;
    if (r.ok) {
        std::vector<uint8_t> got;
        r.ok = wait_until([&] { return e->take_downloaded(got); }, 10000) && got == content;
    }
    e->crash();
    for (auto& h : holders) h->crash();
    return r;
}

int main(int argc, char** argv) {
    size_t mib = argc > 1 ? (size_t)std::atoi(argv[1]) : 8;
    int reps = argc > 2 ? std::atoi(argv[2]) : 3;
    net_init();
    std::filesystem::remove_all(TMP);
    std::filesystem::create_directories(TMP);

    std::string src = std::string(TMP) + "/data.bin";
    size_t bytes = mib * 1024 * 1024;
    std::vector<uint8_t> content(bytes);
    uint32_t x = 12345;
    for (size_t i = 0; i < bytes; i++) {
        x = x * 1664525u + 1013904223u;
        content[i] = (uint8_t)(x >> 24);
    }
    std::ofstream(src, std::ios::binary).write((const char*)content.data(), (std::streamsize)bytes);

    std::printf("file %zu MiB, %u chunks, %d repetitions, REPLICATION %d, loopback\n\n", mib,
                chunks_for_size(bytes), reps, REPLICATION);
    std::printf("download time against the number of sources\n");
    std::printf("sources  run  time_ms  MiB/s  sources_used  ok\n");
    for (int sources = 2; sources <= 5; sources++) {
        for (int k = 1; k <= reps; k++) {
            Result r = run(sources, content, src, false);
            std::printf("%7d  %3d  %7llu  %5.1f  %12d  %s\n", sources, k, (unsigned long long)r.download_ms,
                        r.download_ms ? mib * 1000.0 / r.download_ms : 0.0, r.sources_used, r.ok ? "yes" : "NO");
            std::fflush(stdout);
        }
    }

    std::printf("\nfailover: one of the sources is killed when 25 %% of the chunks are in\n");
    std::printf("sources  run  time_ms  after_kill_ms  failovers  timeouts  ok\n");
    for (int sources = 3; sources <= 5; sources++) {
        for (int k = 1; k <= reps; k++) {
            Result r = run(sources, content, src, true);
            std::printf("%7d  %3d  %7llu  %13llu  %9d  %8d  %s\n", sources, k, (unsigned long long)r.download_ms,
                        (unsigned long long)r.after_kill_ms, r.failovers, r.timeouts, r.ok ? "yes" : "NO");
            std::fflush(stdout);
        }
    }

    std::filesystem::remove_all(TMP);
    net_cleanup();
    return 0;
}
