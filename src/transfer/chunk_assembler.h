#ifndef CHUNK_ASSEMBLER_H
#define CHUNK_ASSEMBLER_H

#include <cstdint>
#include <vector>

#include "protocol/file_messages.h"

// Collects the fragments of one chunk (CHUNK_DATA or CHUNK_STORE) and checks its crc32.
// The caller routes fragments by file_id and chunk_index, one assembler per chunk in flight.
class ChunkAssembler {
public:
    // chunk_len is the size of this chunk from FILE_ANNOUNCE, 1 to CHUNK_SIZE.
    explicit ChunkAssembler(uint32_t chunk_len);

    // false if the fragment does not fit this chunk. A fragment seen before is ignored.
    bool add(const ChunkDataMsg& m);

    bool complete() const;
    // true once complete and the crc32 of the data matches the one in the fragments
    bool crc_ok() const;

    uint32_t received() const { return got_count_; }
    const std::vector<uint8_t>& data() const { return buf_; }

private:
    uint32_t len_ = 0;
    uint32_t frag_count_ = 0;
    uint32_t got_count_ = 0;
    uint32_t chunk_crc_ = 0;
    std::vector<bool> got_;
    std::vector<uint8_t> buf_;
};

#endif
