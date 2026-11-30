#include "transfer/chunk_assembler.h"

#include <algorithm>

#include "common/constants.h"
#include "common/crc32.h"

ChunkAssembler::ChunkAssembler(uint32_t chunk_len) {
    if (chunk_len == 0 || chunk_len > (uint32_t)CHUNK_SIZE) return;
    len_ = chunk_len;
    frag_count_ = (chunk_len + FRAGMENT_SIZE - 1) / FRAGMENT_SIZE;
    got_.assign(frag_count_, false);
    buf_.assign(chunk_len, 0);
}

bool ChunkAssembler::add(const ChunkDataMsg& m) {
    if (len_ == 0 || (uint32_t)m.frag_count != frag_count_ || (uint32_t)m.frag_no >= frag_count_) return false;

    bool last = ((uint32_t)m.frag_no + 1 == frag_count_);
    uint32_t want = last ? len_ - (uint32_t)m.frag_no * FRAGMENT_SIZE : FRAGMENT_SIZE;
    if (m.data.size() != want) return false;

    // every fragment of a chunk carries the same crc, the first one seen sets it
    if (got_count_ > 0 && m.chunk_crc != chunk_crc_) return false;
    if (got_[m.frag_no]) return true;

    chunk_crc_ = m.chunk_crc;
    got_[m.frag_no] = true;
    got_count_++;
    std::copy(m.data.begin(), m.data.end(), buf_.begin() + (size_t)m.frag_no * FRAGMENT_SIZE);
    return true;
}

bool ChunkAssembler::complete() const {
    return len_ > 0 && got_count_ == frag_count_;
}

bool ChunkAssembler::crc_ok() const {
    return complete() && crc32(buf_.data(), buf_.size()) == chunk_crc_;
}
