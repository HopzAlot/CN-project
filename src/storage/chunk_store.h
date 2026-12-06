#ifndef CHUNK_STORE_H
#define CHUNK_STORE_H

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

// Keeps chunks of shared files on disk, one file per chunk. Each file is the chunk followed by
// its crc32 (4 bytes, big endian), so load() refuses a chunk that was damaged on disk.
class ChunkStore {
public:
    // root_dir is this peer's folder, e.g. "peer_data/afaq"
    explicit ChunkStore(const std::string& root_dir);

    bool save(uint32_t file_id, uint32_t index, const std::vector<uint8_t>& data);
    // False if the chunk is missing or damaged (too short, or the crc32 does not match). out is
    // left untouched then.
    bool load(uint32_t file_id, uint32_t index, std::vector<uint8_t>& out) const;
    // Only checks that the file exists, load() is what checks it.
    bool has(uint32_t file_id, uint32_t index) const;

    // Every (file_id, index) saved on disk, sorted, damaged ones included. Used after a restart to find out what this peer holds.
    std::vector<std::pair<uint32_t, uint32_t>> list() const;

private:
    std::string root_dir_;
};

#endif