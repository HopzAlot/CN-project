#ifndef PEER_TABLE_H
#define PEER_TABLE_H

#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <vector>

// One other peer of the group, as this peer knows it.
struct PeerEntry {
    uint32_t id = 0;
    std::string name;
    std::string ip;              // dotted text like "127.0.0.1", what the transport wants
    int port = 0;
    uint64_t last_seen_ms = 0;   // now_ms() of the last packet from this peer
};

// The peers this peer thinks are alive. It does not contain the peer itself.
// Every function takes the mutex, so the receiver thread, the timer thread and the CLI can
// all use it. Time is passed in, so tests do not have to sleep.
class PeerTable {
public:
    // Adds a peer. is_new is true when the id was not in the table yet. If the id is already
    // there from the same ip:port, name and last_seen are refreshed. Returns false and changes
    // nothing when: id is 0, name or ip is empty, port is not 1..65535, or the id is already
    // there from a different ip:port (id clash).
    bool add(const PeerEntry& p, bool& is_new);

    // Removes the peer and hands back its entry. False if the id is not in the table.
    bool remove(uint32_t id, PeerEntry& removed);

    bool has(uint32_t id) const;
    bool find(uint32_t id, PeerEntry& out) const;
    bool find_by_addr(const std::string& ip, int port, PeerEntry& out) const;

    // Every peer with exactly this name. Names are not unique, so the answer can be 0, 1 or more.
    std::vector<PeerEntry> find_by_name(const std::string& name) const;

    // A packet from this peer arrived at now_ms. False if the id is not in the table.
    bool touch(uint32_t id, uint64_t now_ms);

    // Peers not heard from for timeout_ms or more. Does not remove them.
    std::vector<PeerEntry> silent_peers(uint64_t now_ms, uint64_t timeout_ms) const;

    std::vector<PeerEntry> list() const;   // sorted by id
    std::vector<uint32_t> ids() const;     // sorted
    size_t size() const;

private:
    mutable std::mutex mu_;
    std::map<uint32_t, PeerEntry> peers_;
};

#endif
