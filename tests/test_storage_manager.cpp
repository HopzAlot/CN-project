// Several StorageManagers in one process stand in for several peers. "Sending" a chunk is a
// load on the source and a store on the target, and every store is told to all others like a HAVE.
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>

#include "check.h"
#include "common/constants.h"
#include "storage/storage_manager.h"

struct Net {
    std::map<uint32_t, std::unique_ptr<ChunkStore>> stores;
    std::map<uint32_t, std::unique_ptr<StorageManager>> peers;
    std::vector<uint32_t> alive;

    void add(uint32_t id) {
        stores[id].reset(new ChunkStore("test_sm_tmp/p" + std::to_string(id)));
        peers[id].reset(new StorageManager(id, *stores[id]));
        alive.push_back(id);
    }
    void announce(const FileAnnounceMsg& m) {
        for (uint32_t id : alive) peers[id]->on_file_announce(m);
    }
    void set_all_peers() {
        for (uint32_t id : alive) peers[id]->set_peers(alive);
    }
    // peer `to` stores the chunk and tells everybody (HAVE)
    void deliver(uint32_t file, uint32_t idx, uint32_t to, const std::vector<uint8_t>& data) {
        CHECK(peers[to]->store_chunk(file, idx, data));
        for (uint32_t id : alive) if (id != to) peers[id]->on_have(to, file, idx);
    }
    void run(const std::vector<CopyAction>& plan) {
        for (const CopyAction& a : plan) {
            std::vector<uint8_t> data;
            CHECK(peers[a.from]->load_chunk(a.file_id, a.index, data));
            deliver(a.file_id, a.index, a.to, data);
        }
    }
    void kill(uint32_t dead) {
        alive.erase(std::find(alive.begin(), alive.end(), dead));
        std::vector<CopyAction> all;
        for (uint32_t id : alive) {
            std::vector<CopyAction> a = peers[id]->on_peer_dead(dead);
            all.insert(all.end(), a.begin(), a.end());
        }
        run(all);
    }
    void join(uint32_t id) {
        add(id);
        std::vector<CopyAction> all;
        for (uint32_t other : alive) {
            if (other == id) continue;
            std::vector<CopyAction> a = peers[other]->on_peer_joined(id);
            all.insert(all.end(), a.begin(), a.end());
        }
        // the new peer learns the other peers
        peers[id]->set_peers(alive);
        run(all);
    }
};

static std::vector<uint8_t> chunk_data(uint32_t idx) {
    std::vector<uint8_t> d(100 + idx);
    for (size_t i = 0; i < d.size(); i++) d[i] = static_cast<uint8_t>(idx * 31 + i);
    return d;
}

int main() {
    std::filesystem::remove_all("test_sm_tmp");
    Net net;
    for (uint32_t id = 1; id <= 4; id++) net.add(id);
    net.set_all_peers();

    FileAnnounceMsg f;
    f.file_id = 7;
    f.name = "x.bin";
    f.chunk_count = 8;
    f.size = 8 * CHUNK_SIZE;
    net.announce(f);

    // list_files returns what was announced, sorted by file_id
    CHECK(net.peers[2]->list_files().size() == 1);
    {
        FileAnnounceMsg g;
        g.file_id = 3;
        g.name = "a.txt";
        g.size = 5;
        g.chunk_count = 1;
        g.file_crc = 0xABCD;
        net.peers[2]->on_file_announce(g);
        std::vector<FileAnnounceMsg> l = net.peers[2]->list_files();
        CHECK(l.size() == 2);
        CHECK(l.size() == 2 && l[0].file_id == 3 && l[0].name == "a.txt" && l[0].size == 5 &&
              l[0].chunk_count == 1 && l[0].file_crc == 0xABCDu);
        CHECK(l.size() == 2 && l[1].file_id == 7 && l[1].name == "x.bin" && l[1].chunk_count == 8);
    }
    CHECK(net.peers[3]->list_files().size() == 1);              // announce was not sent to peer 3

    // peer 1 uploads: place, then send every chunk to its holders
    std::vector<std::vector<uint32_t>> holders;
    CHECK(net.peers[1]->place_file(7, holders));
    CHECK(holders.size() == 8);
    for (uint32_t i = 0; i < 8; i++) {
        CHECK(holders[i].size() == REPLICATION);
        for (uint32_t h : holders[i]) net.deliver(7, i, h, chunk_data(i));
    }
    CHECK(net.peers[2]->under_replicated_chunks().empty());

    // HAVE_MAP round trip: a fresh peer learns what peer 3 holds
    HaveMapMsg hm;
    CHECK(net.peers[3]->make_have_map(7, hm));
    CHECK(hm.peer_id == 3 && hm.bitmap.size() == 1);
    CHECK(!net.peers[3]->make_have_map(99, hm));                // unknown file
    HaveMapMsg bad = hm;
    bad.bitmap.push_back(0);
    CHECK(!net.peers[1]->on_have_map(bad));                     // wrong bitmap size
    CHECK(net.peers[1]->on_have_map(hm));

    // peer 2 crashes: everything is back to 2 copies on live peers, and the data is intact
    net.kill(2);
    for (uint32_t id : net.alive) {
        CHECK(net.peers[id]->under_replicated_chunks().empty());
        CHECK(net.peers[id]->lost_chunks().empty());
    }
    for (uint32_t i = 0; i < 8; i++) {
        std::vector<uint32_t> h = net.peers[1]->holders(7, i);
        size_t live = 0;
        for (uint32_t p : h) {
            if (p == 2) continue;
            live++;
            std::vector<uint8_t> d;
            CHECK(net.peers[p]->load_chunk(7, i, d));
            CHECK(d == chunk_data(i));
        }
        CHECK(live >= REPLICATION);
    }

    // peer 5 joins and gets a share of the chunks
    net.join(5);
    size_t got = 0;
    for (uint32_t i = 0; i < 8; i++) {
        std::vector<uint8_t> d;
        if (net.peers[5]->load_chunk(7, i, d)) { got++; CHECK(d == chunk_data(i)); }
    }
    CHECK(got >= 2 && got <= 5);

    // two more peers die one after another: still no data lost
    net.kill(3);
    net.kill(4);
    for (uint32_t id : net.alive) CHECK(net.peers[id]->lost_chunks().empty());

    // a dead peer's id is ignored when it is self
    CHECK(net.peers[1]->on_peer_dead(1).empty());

    // last other peer dies: peer 1 is alone, every chunk is down to one copy but none is lost
    net.kill(5);
    CHECK(net.peers[1]->under_replicated_chunks().size() == 8);  // one live peer, REPLICATION is 2
    CHECK(net.peers[1]->lost_chunks().empty());                  // every kill left at least one copy

    // restart: a new manager on the same folder learns what the old one held
    {
        std::vector<uint32_t> held;
        for (uint32_t i = 0; i < 8; i++) if (net.stores[1]->has(7, i)) held.push_back(i);
        CHECK(!held.empty());
        StorageManager again(1, *net.stores[1]);
        CHECK(again.load_from_disk() == held.size());
        for (uint32_t i : held) {
            std::vector<uint32_t> h = again.holders(7, i);
            CHECK(h.size() == 1 && h[0] == 1);
        }
    }

    // a chunk damaged on disk is not claimed after a restart
    {
        std::vector<uint32_t> held;
        for (uint32_t i = 0; i < 8; i++) if (net.stores[1]->has(7, i)) held.push_back(i);
        CHECK(held.size() >= 2);
        {
            std::fstream f("test_sm_tmp/p1/7/" + std::to_string(held[0]) + ".chk",
                           std::ios::in | std::ios::out | std::ios::binary);
            char c = 0;
            f.seekg(10);
            f.get(c);
            f.seekp(10);
            f.put((char)(c ^ 0x40));
        }
        StorageManager again(1, *net.stores[1]);
        CHECK(again.load_from_disk() == held.size() - 1);
        CHECK(again.holders(7, held[0]).empty());
        CHECK(again.holders(7, held[1]).size() == 1);
    }

    std::filesystem::remove_all("test_sm_tmp");
    return test_result("test_storage_manager");
}