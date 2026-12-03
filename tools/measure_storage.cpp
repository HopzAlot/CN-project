// Storage measurements for the report. No network, only the planners from src/storage.
//   1. storage per peer for N peers and replication R (placement rule of choose_holders)
//   2. what re-replication does when one peer dies, and when two die one after the other
//   3. what join sync gives a new peer
// usage: measure_storage [KiB of the file = 1024]
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <vector>

#include "common/constants.h"
#include "storage/placement.h"
#include "storage/replication.h"

// same rule as choose_holders, with R as a parameter (choose_holders itself is fixed to REPLICATION)
static std::vector<uint32_t> holders_r(uint32_t file_id, uint32_t index, const std::vector<uint32_t>& ids, size_t r) {
    std::vector<uint32_t> out;
    size_t start = (static_cast<size_t>(file_id) + index) % ids.size();
    for (size_t k = 0; k < r && k < ids.size(); k++) out.push_back(ids[(start + k) % ids.size()]);
    return out;
}

static std::vector<uint32_t> make_ids(size_t n) {
    std::vector<uint32_t> ids;
    for (size_t i = 0; i < n; i++) ids.push_back(static_cast<uint32_t>(i + 1));
    return ids;
}

static void place_all(ChunkMap& map, uint32_t file, uint32_t chunks, const std::vector<uint32_t>& ids) {
    for (uint32_t i = 0; i < chunks; i++) {
        std::vector<uint32_t> h;
        choose_holders(file, i, ids, h);
        for (uint32_t p : h) map.add_holder(file, i, p);
    }
}

// chunks per live peer, from the map
static std::map<uint32_t, size_t> load(const ChunkMap& map, const std::vector<uint32_t>& live) {
    std::map<uint32_t, size_t> per;
    for (uint32_t p : live) per[p] = 0;
    for (const ChunkId& c : map.all_chunks())
        for (uint32_t p : map.holders(c.first, c.second))
            if (per.count(p)) per[p]++;
    return per;
}

static void range(const std::map<uint32_t, size_t>& per, size_t& mn, size_t& mx) {
    mn = static_cast<size_t>(-1); mx = 0;
    for (std::map<uint32_t, size_t>::const_iterator it = per.begin(); it != per.end(); ++it) {
        mn = std::min(mn, it->second); mx = std::max(mx, it->second);
    }
}

static void apply(ChunkMap& map, const RereplicationPlan& plan) {
    for (size_t i = 0; i < plan.copies.size(); i++) map.add_holder(plan.copies[i].file_id, plan.copies[i].index, plan.copies[i].to);
}

int main(int argc, char** argv) {
    size_t kib = argc > 1 ? static_cast<size_t>(std::atoi(argv[1])) : 1024;
    size_t bytes = kib * 1024;
    uint32_t chunks = static_cast<uint32_t>((bytes + CHUNK_SIZE - 1) / CHUNK_SIZE);
    std::printf("file %zu KiB, chunk %d bytes, %u chunks, REPLICATION %d\n\n", kib, (int)CHUNK_SIZE, chunks, (int)REPLICATION);

    // ---- 1. storage per peer ----
    std::printf("1. Storage per peer (KiB), most loaded peer; whole file = %zu KiB\n", kib);
    std::printf("%3s %10s %10s %10s\n", "N", "R=1", "R=2", "R=3");
    for (size_t n = 3; n <= 8; n++) {
        std::printf("%3zu", n);
        for (size_t r = 1; r <= 3; r++) {
            std::vector<uint32_t> ids = make_ids(n);
            std::vector<size_t> per(n, 0);
            for (uint32_t i = 0; i < chunks; i++)
                for (uint32_t p : holders_r(3, i, ids, r)) per[p - 1]++;
            size_t mx = *std::max_element(per.begin(), per.end());
            std::printf(" %10.1f", mx * CHUNK_SIZE / 1024.0);
        }
        std::printf("\n");
    }
    std::printf("   (ideal = file * R / N)\n\n");

    // ---- 2. peer death ----
    std::printf("2. Peer death with R=2 (first peer dies, then a second one)\n");
    std::printf("%3s %10s %8s %8s %10s %12s\n", "N", "dead peer", "copies", "lost", "chunks/peer", "under-repl.");
    for (size_t n = 4; n <= 8; n++) {
        std::vector<uint32_t> live = make_ids(n);
        ChunkMap map;
        place_all(map, 3, chunks, live);
        for (int round = 0; round < 2; round++) {
            uint32_t dead = live[0];
            live.erase(live.begin());
            map.remove_peer(dead);
            RereplicationPlan plan = plan_rereplication(map, live);
            apply(map, plan);
            size_t mn, mx;
            range(load(map, live), mn, mx);
            std::printf("%3zu %10u %8zu %8zu %5zu..%-4zu %12zu\n", n, dead, plan.copies.size(), plan.lost.size(),
                        mn, mx, under_replicated(map, live).size());
        }
    }
    std::printf("   Two deaths in a row leave nothing lost, because the copies are restored in between.\n");
    std::printf("   Two peers dying at the same moment can lose chunks that sat on exactly those two:\n");
    for (size_t n = 4; n <= 8; n += 2) {
        std::vector<uint32_t> live = make_ids(n);
        ChunkMap map;
        place_all(map, 3, chunks, live);
        map.remove_peer(1); map.remove_peer(2);
        live.erase(live.begin(), live.begin() + 2);
        RereplicationPlan plan = plan_rereplication(map, live);
        std::printf("   N=%zu: peers 1 and 2 die together -> %zu of %u chunks lost\n", n, plan.lost.size(), chunks);
    }
    std::printf("\n");

    // ---- 3. join sync ----
    std::printf("3. Join sync: a new peer joins N peers\n");
    std::printf("%3s %8s %12s %12s\n", "N", "copies", "share", "senders");
    for (size_t n = 3; n <= 7; n++) {
        std::vector<uint32_t> peers = make_ids(n);
        ChunkMap map;
        place_all(map, 3, chunks, peers);
        uint32_t fresh = static_cast<uint32_t>(n + 1);
        peers.push_back(fresh);
        std::vector<CopyAction> plan = plan_join_sync(map, peers, fresh);
        std::map<uint32_t, size_t> senders;
        for (size_t i = 0; i < plan.size(); i++) senders[plan[i].from]++;
        std::printf("%3zu %8zu %11.1f%% %12zu\n", n, plan.size(), 100.0 * plan.size() / chunks, senders.size());
    }
    return 0;
}
