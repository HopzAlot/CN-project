#include "membership/peer_table.h"

static bool valid_entry(const PeerEntry& p) {
    return p.id != 0 && !p.name.empty() && !p.ip.empty() && p.port >= 1 && p.port <= 65535;
}

bool PeerTable::add(const PeerEntry& p, bool& is_new) {
    is_new = false;
    if (!valid_entry(p)) return false;

    std::lock_guard<std::mutex> lock(mu_);
    auto it = peers_.find(p.id);
    if (it == peers_.end()) {
        peers_[p.id] = p;
        is_new = true;
        return true;
    }

    PeerEntry& old = it->second;
    // the same id from another address is a clash, not a rejoin
    if (old.ip != p.ip || old.port != p.port) return false;
    old.name = p.name;
    if (p.last_seen_ms > old.last_seen_ms) old.last_seen_ms = p.last_seen_ms;
    return true;
}

bool PeerTable::remove(uint32_t id, PeerEntry& removed) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = peers_.find(id);
    if (it == peers_.end()) return false;
    removed = it->second;
    peers_.erase(it);
    return true;
}

bool PeerTable::has(uint32_t id) const {
    std::lock_guard<std::mutex> lock(mu_);
    return peers_.count(id) != 0;
}

bool PeerTable::find(uint32_t id, PeerEntry& out) const {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = peers_.find(id);
    if (it == peers_.end()) return false;
    out = it->second;
    return true;
}

bool PeerTable::find_by_addr(const std::string& ip, int port, PeerEntry& out) const {
    std::lock_guard<std::mutex> lock(mu_);
    for (const auto& kv : peers_) {
        if (kv.second.ip == ip && kv.second.port == port) {
            out = kv.second;
            return true;
        }
    }
    return false;
}

std::vector<PeerEntry> PeerTable::find_by_name(const std::string& name) const {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<PeerEntry> found;
    for (const auto& kv : peers_)
        if (kv.second.name == name) found.push_back(kv.second);
    return found;
}

bool PeerTable::touch(uint32_t id, uint64_t now_ms) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = peers_.find(id);
    if (it == peers_.end()) return false;
    if (now_ms > it->second.last_seen_ms) it->second.last_seen_ms = now_ms;
    return true;
}

std::vector<PeerEntry> PeerTable::silent_peers(uint64_t now_ms, uint64_t timeout_ms) const {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<PeerEntry> silent;
    for (const auto& kv : peers_) {
        // a last_seen in the future (clock steps, tests) counts as heard just now
        uint64_t last = kv.second.last_seen_ms;
        uint64_t silence = now_ms > last ? now_ms - last : 0;
        if (silence >= timeout_ms) silent.push_back(kv.second);
    }
    return silent;
}

std::vector<PeerEntry> PeerTable::list() const {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<PeerEntry> all;
    for (const auto& kv : peers_) all.push_back(kv.second);
    return all;
}

std::vector<uint32_t> PeerTable::ids() const {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<uint32_t> all;
    for (const auto& kv : peers_) all.push_back(kv.first);
    return all;
}

size_t PeerTable::size() const {
    std::lock_guard<std::mutex> lock(mu_);
    return peers_.size();
}
