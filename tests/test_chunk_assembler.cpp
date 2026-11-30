#include <algorithm>
#include <vector>

#include "check.h"
#include "common/constants.h"
#include "common/crc32.h"
#include "transfer/chunk_assembler.h"

static std::vector<uint8_t> make_chunk(uint32_t len) {
    std::vector<uint8_t> d(len);
    for (uint32_t i = 0; i < len; i++) d[i] = (uint8_t)(i * 7 + 3);
    return d;
}

// fragment frag_no of chunk, as the sender would cut it
static ChunkDataMsg make_frag(const std::vector<uint8_t>& chunk, uint16_t frag_no) {
    ChunkDataMsg m;
    m.file_id = 1;
    m.chunk_index = 0;
    m.frag_no = frag_no;
    m.frag_count = (uint16_t)((chunk.size() + FRAGMENT_SIZE - 1) / FRAGMENT_SIZE);
    m.chunk_crc = crc32(chunk.data(), chunk.size());
    size_t from = (size_t)frag_no * FRAGMENT_SIZE;
    size_t to = std::min(chunk.size(), from + FRAGMENT_SIZE);
    m.data.assign(chunk.begin() + from, chunk.begin() + to);
    return m;
}

static void test_in_order() {
    std::vector<uint8_t> chunk = make_chunk(CHUNK_SIZE);
    ChunkAssembler a(CHUNK_SIZE);
    for (uint16_t i = 0; i < 16; i++) {
        CHECK(!a.complete());
        CHECK(a.add(make_frag(chunk, i)));
    }
    CHECK(a.complete() && a.crc_ok() && a.received() == 16);
    CHECK(a.data() == chunk);
}

static void test_any_order() {
    std::vector<uint8_t> chunk = make_chunk(CHUNK_SIZE);
    ChunkAssembler a(CHUNK_SIZE);
    for (int i = 15; i >= 0; i -= 2) CHECK(a.add(make_frag(chunk, (uint16_t)i)));
    for (int i = 0; i < 16; i += 2) CHECK(a.add(make_frag(chunk, (uint16_t)i)));
    CHECK(a.complete() && a.crc_ok() && a.data() == chunk);
}

static void test_short_chunks() {
    uint32_t sizes[] = {1, FRAGMENT_SIZE - 1, FRAGMENT_SIZE, FRAGMENT_SIZE + 1, 5000};
    for (uint32_t len : sizes) {
        std::vector<uint8_t> chunk = make_chunk(len);
        ChunkAssembler a(len);
        uint16_t frags = (uint16_t)((len + FRAGMENT_SIZE - 1) / FRAGMENT_SIZE);
        for (uint16_t i = 0; i < frags; i++) CHECK(a.add(make_frag(chunk, i)));
        CHECK(a.crc_ok() && a.data() == chunk);
    }
}

static void test_duplicates() {
    std::vector<uint8_t> chunk = make_chunk(3 * FRAGMENT_SIZE);
    ChunkAssembler a(3 * FRAGMENT_SIZE);
    CHECK(a.add(make_frag(chunk, 1)));
    CHECK(a.add(make_frag(chunk, 1)));
    CHECK(a.received() == 1 && !a.complete());
    CHECK(a.add(make_frag(chunk, 0)));
    CHECK(a.add(make_frag(chunk, 2)));
    CHECK(a.add(make_frag(chunk, 2)));
    CHECK(a.received() == 3 && a.crc_ok());
}

static void test_bad_crc() {
    std::vector<uint8_t> chunk = make_chunk(2 * FRAGMENT_SIZE);
    ChunkAssembler a(2 * FRAGMENT_SIZE);
    CHECK(a.add(make_frag(chunk, 0)));
    ChunkDataMsg f = make_frag(chunk, 1);
    f.data[10] ^= 0x55;   // data damaged, crc field still the sender's
    CHECK(a.add(f));
    CHECK(a.complete() && !a.crc_ok());
}

static void test_bad_shape() {
    std::vector<uint8_t> chunk = make_chunk(3 * FRAGMENT_SIZE);
    ChunkAssembler a(3 * FRAGMENT_SIZE);

    ChunkDataMsg f = make_frag(chunk, 0);
    f.frag_count = 4;
    CHECK(!a.add(f));
    f = make_frag(chunk, 3);
    CHECK(!a.add(f));
    f = make_frag(chunk, 0);
    f.data.pop_back();
    CHECK(!a.add(f));
    f = make_frag(chunk, 1);
    f.data.push_back(0);
    CHECK(!a.add(f));
    CHECK(a.received() == 0);

    CHECK(a.add(make_frag(chunk, 0)));
    f = make_frag(chunk, 1);
    f.chunk_crc ^= 1;   // crc differs from the first fragment
    CHECK(!a.add(f));
    CHECK(a.received() == 1);
}

static void test_bad_length() {
    std::vector<uint8_t> chunk = make_chunk(FRAGMENT_SIZE);
    ChunkAssembler zero(0);
    CHECK(!zero.add(make_frag(chunk, 0)) && !zero.complete() && !zero.crc_ok());
    ChunkAssembler big(CHUNK_SIZE + 1);
    CHECK(!big.add(make_frag(chunk, 0)) && !big.complete());
}

int main() {
    test_in_order();
    test_any_order();
    test_short_chunks();
    test_duplicates();
    test_bad_crc();
    test_bad_shape();
    test_bad_length();
    return test_result("test_chunk_assembler");
}
