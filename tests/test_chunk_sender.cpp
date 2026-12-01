#include <vector>

#include "check.h"
#include "common/constants.h"
#include "common/crc32.h"
#include "protocol/file_messages.h"
#include "transfer/chunk_assembler.h"
#include "transfer/chunk_sender.h"

static std::vector<uint8_t> make_chunk(uint32_t len) {
    std::vector<uint8_t> d(len);
    for (uint32_t i = 0; i < len; i++) d[i] = (uint8_t)(i * 13 + 5);
    return d;
}

static void test_full_chunk() {
    std::vector<uint8_t> chunk = make_chunk(CHUNK_SIZE);
    std::vector<std::vector<uint8_t>> pl;
    CHECK(make_chunk_payloads(9, 4, chunk.data(), chunk.size(), pl));
    CHECK(pl.size() == 16);

    uint32_t crc = crc32(chunk.data(), chunk.size());
    for (size_t k = 0; k < pl.size(); k++) {
        CHECK(pl[k].size() <= MAX_PAYLOAD);
        ChunkDataMsg m;
        CHECK(decode_chunk_data(pl[k].data(), pl[k].size(), m));
        CHECK(m.file_id == 9 && m.chunk_index == 4);
        CHECK(m.frag_no == k && m.frag_count == 16 && m.chunk_crc == crc);
        CHECK(m.data.size() == FRAGMENT_SIZE);
    }
}

static void test_short_chunks() {
    uint32_t sizes[] = {1, FRAGMENT_SIZE - 1, FRAGMENT_SIZE, FRAGMENT_SIZE + 1, 5000, CHUNK_SIZE - 1};
    for (uint32_t len : sizes) {
        std::vector<uint8_t> chunk = make_chunk(len);
        std::vector<std::vector<uint8_t>> pl;
        CHECK(make_chunk_payloads(1, 0, chunk.data(), len, pl));
        CHECK(pl.size() == (len + FRAGMENT_SIZE - 1) / FRAGMENT_SIZE);

        // what the sender cuts, the assembler puts back together
        ChunkAssembler a(len);
        for (const auto& p : pl) {
            ChunkDataMsg m;
            CHECK(decode_chunk_data(p.data(), p.size(), m));
            CHECK(a.add(m));
        }
        CHECK(a.crc_ok() && a.data() == chunk);
    }
}

static void test_rejects() {
    std::vector<uint8_t> chunk = make_chunk(CHUNK_SIZE + 1);
    std::vector<std::vector<uint8_t>> pl(3);   // must be cleared on failure too
    CHECK(!make_chunk_payloads(1, 0, chunk.data(), 0, pl) && pl.empty());
    pl.resize(3);
    CHECK(!make_chunk_payloads(1, 0, chunk.data(), chunk.size(), pl) && pl.empty());
    CHECK(!make_chunk_payloads(1, 0, nullptr, 100, pl) && pl.empty());
}

int main() {
    test_full_chunk();
    test_short_chunks();
    test_rejects();
    return test_result("test_chunk_sender");
}
