#ifndef CHUNK_SENDER_H
#define CHUNK_SENDER_H

#include <cstddef>
#include <cstdint>
#include <vector>

// Cuts one chunk into FRAGMENT_SIZE pieces and encodes them as CHUNK_DATA / CHUNK_STORE payloads
// (the layout is the same, the caller picks the message type). Used by the holder that answers a
// CHUNK_REQUEST and by whoever copies a chunk to another peer. len is 1 to CHUNK_SIZE.
// payloads is cleared first, false leaves it empty.
bool make_chunk_payloads(uint32_t file_id, uint32_t chunk_index, const uint8_t* chunk, size_t len,
                         std::vector<std::vector<uint8_t>>& payloads);

#endif
