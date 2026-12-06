#ifndef STORAGE_MANAGER_H
#define STORAGE_MANAGER_H

#include "protocol/control_messages.h"
#include "protocol/file_messages.h"
#include "storage/chunk_store.h"
#include "storage/placement.h"
#include "storage/replication.h"

#include <cstdint>
#include <map>
#include <mutex>
#include <vector>

// The storage side of one peer. It knows who holds which chunk and what this peer has to copy
// when a peer dies or joins. It does no networking: membership calls the on_* functions, and the
// CopyActions it returns are handed to the transfer code, which sends the chunks. The only thing
// it touches is this peer's own ChunkStore.
class StorageManager {
public:
    StorageManager(uint32_t self_id, ChunkStore& store);

    // --- membership events (called by membership) ---

    // Replace the live peer list (self included). Used at start and after discovery.
    void set_peers(const std::vector<uint32_t>& live_peers);

    // `id` is dead. Forget it, and return the copies THIS peer has to send so every chunk is back
    // to REPLICATION copies. Chunks nobody holds any more are listed in lost_chunks().
    std::vector<CopyAction> on_peer_dead(uint32_t id);

    // `id` joined. Add it to the peer list and return the copies THIS peer has to send to it.
    std::vector<CopyAction> on_peer_joined(uint32_t id);

    // After a restart: list the chunks saved on disk and record this peer as their holder.
    // Returns how many were found, damaged chunks (crc32 mismatch) are skipped. Call before sending HAVE_MAP.
    size_t load_from_disk();

    // --- files and chunks ---

    // FILE_ANNOUNCE received (or made by this peer). Needed to size HAVE_MAP bitmaps.
    void on_file_announce(const FileAnnounceMsg& m);

    // Every file this peer knows, sorted by file_id, with name, size, chunk_count and crc. Membership
    // sends these as FILE_ANNOUNCE to a peer that has just joined (after WELCOME).
    std::vector<FileAnnounceMsg> list_files() const;

    // First placement of a new file: holders[i] are the peers that get chunk i (choose_holders).
    // The map is updated, so the caller only has to send the chunks. False if too few peers.
    bool place_file(uint32_t file_id, std::vector<std::vector<uint32_t>>& holders);

    // A chunk arrived and its crc is already checked: save it on disk and record this peer as holder.
    bool store_chunk(uint32_t file_id, uint32_t index, const std::vector<uint8_t>& data);
    bool load_chunk(uint32_t file_id, uint32_t index, std::vector<uint8_t>& out) const;

    // Another peer says it holds a chunk (HAVE).
    void on_have(uint32_t peer_id, uint32_t file_id, uint32_t index);

    // HAVE_MAP of this peer for one file, to send after joining. False if the file is unknown.
    bool make_have_map(uint32_t file_id, HaveMapMsg& out) const;

    // HAVE_MAP received. False if the file is unknown or the bitmap size is wrong.
    bool on_have_map(const HaveMapMsg& m);

    // --- queries ---

    std::vector<uint32_t> holders(uint32_t file_id, uint32_t index) const;
    std::vector<ChunkId> lost_chunks() const;               // no live holder
    std::vector<ChunkId> under_replicated_chunks() const;   // fewer than REPLICATION live holders
    std::vector<uint32_t> peers() const;

private:
    std::vector<CopyAction> mine(const std::vector<CopyAction>& plan) const;

    uint32_t self_;
    ChunkStore& store_;
    ChunkMap map_;
    mutable std::mutex mtx_;
    std::vector<uint32_t> peers_;                    // sorted, live, self included
    std::map<uint32_t, FileAnnounceMsg> files_;      // file_id -> the FILE_ANNOUNCE it came with
};

#endif