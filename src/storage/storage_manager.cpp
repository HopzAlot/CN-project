#include "storage/storage_manager.h"
#include "common/constants.h"

#include <algorithm>

StorageManager::StorageManager(uint32_t self_id, ChunkStore& store) : self_(self_id), store_(store) {
    peers_.push_back(self_);
}

std::vector<CopyAction> StorageManager::mine(const std::vector<CopyAction>& plan) const {
    return actions_from(plan, self_);
}

void StorageManager::set_peers(const std::vector<uint32_t>& live_peers) {
    std::lock_guard<std::mutex> lock(mtx_);
    peers_ = live_peers;
    peers_.push_back(self_);
    std::sort(peers_.begin(), peers_.end());
    peers_.erase(std::unique(peers_.begin(), peers_.end()), peers_.end());
}

std::vector<CopyAction> StorageManager::on_peer_dead(uint32_t id) {
    if (id == self_) return std::vector<CopyAction>();
    std::lock_guard<std::mutex> lock(mtx_);
    peers_.erase(std::remove(peers_.begin(), peers_.end(), id), peers_.end());
    map_.remove_peer(id);
    RereplicationPlan plan = plan_rereplication(map_, peers_);
    return mine(plan.copies);
}

std::vector<CopyAction> StorageManager::on_peer_joined(uint32_t id) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (!std::binary_search(peers_.begin(), peers_.end(), id)) {
        peers_.push_back(id);
        std::sort(peers_.begin(), peers_.end());
    }
    return mine(plan_join_sync(map_, peers_, id));
}

size_t StorageManager::load_from_disk() {
    std::vector<std::pair<uint32_t, uint32_t>> found = store_.list();
    size_t good = 0;
    std::vector<uint8_t> data;
    for (const auto& c : found) {
        if (!store_.load(c.first, c.second, data)) continue;   // damaged: do not claim to hold it
        map_.add_holder(c.first, c.second, self_);
        good++;
    }
    return good;
}

void StorageManager::on_file_announce(const FileAnnounceMsg& m) {
    std::lock_guard<std::mutex> lock(mtx_);
    files_[m.file_id] = m;
}

std::vector<FileAnnounceMsg> StorageManager::list_files() const {
    std::lock_guard<std::mutex> lock(mtx_);
    std::vector<FileAnnounceMsg> out;
    for (const auto& kv : files_) out.push_back(kv.second);     // std::map is sorted by file_id
    return out;
}

bool StorageManager::place_file(uint32_t file_id, std::vector<std::vector<uint32_t>>& holders) {
    std::lock_guard<std::mutex> lock(mtx_);
    auto it = files_.find(file_id);
    if (it == files_.end()) return false;
    std::vector<std::vector<uint32_t>> result;
    for (uint32_t i = 0; i < it->second.chunk_count; i++) {
        std::vector<uint32_t> h;
        if (!choose_holders(file_id, i, peers_, h)) return false;
        result.push_back(h);
    }
    for (uint32_t i = 0; i < result.size(); i++)
        for (uint32_t p : result[i]) map_.add_holder(file_id, i, p);
    holders = result;
    return true;
}

bool StorageManager::store_chunk(uint32_t file_id, uint32_t index, const std::vector<uint8_t>& data) {
    if (!store_.save(file_id, index, data)) return false;
    map_.add_holder(file_id, index, self_);
    return true;
}

bool StorageManager::load_chunk(uint32_t file_id, uint32_t index, std::vector<uint8_t>& out) const {
    return store_.load(file_id, index, out);
}

void StorageManager::on_have(uint32_t peer_id, uint32_t file_id, uint32_t index) {
    map_.add_holder(file_id, index, peer_id);
}

bool StorageManager::make_have_map(uint32_t file_id, HaveMapMsg& out) const {
    std::lock_guard<std::mutex> lock(mtx_);
    auto it = files_.find(file_id);
    if (it == files_.end()) return false;
    out.file_id = file_id;
    out.peer_id = self_;
    out.bitmap = map_.make_bitmap(file_id, self_, it->second.chunk_count);
    return true;
}

bool StorageManager::on_have_map(const HaveMapMsg& m) {
    std::lock_guard<std::mutex> lock(mtx_);
    auto it = files_.find(m.file_id);
    if (it == files_.end()) return false;
    if (m.bitmap.size() != have_map_bitmap_bytes(it->second.chunk_count)) return false;
    map_.apply_bitmap(m.file_id, m.peer_id, it->second.chunk_count, m.bitmap);
    return true;
}

std::vector<uint32_t> StorageManager::holders(uint32_t file_id, uint32_t index) const {
    return map_.holders(file_id, index);
}

std::vector<ChunkId> StorageManager::lost_chunks() const {
    std::lock_guard<std::mutex> lock(mtx_);
    return plan_rereplication(map_, peers_).lost;
}

std::vector<ChunkId> StorageManager::under_replicated_chunks() const {
    std::lock_guard<std::mutex> lock(mtx_);
    return under_replicated(map_, peers_);
}

std::vector<uint32_t> StorageManager::peers() const {
    std::lock_guard<std::mutex> lock(mtx_);
    return peers_;
}