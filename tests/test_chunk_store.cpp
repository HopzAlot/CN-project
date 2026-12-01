#include <filesystem>
#include <fstream>

#include "check.h"
#include "common/constants.h"
#include "storage/chunk_store.h"

int main() {
    std::filesystem::remove_all("test_store_tmp");

    std::vector<uint8_t> data(CHUNK_SIZE);
    for (size_t i = 0; i < data.size(); i++) data[i] = static_cast<uint8_t>(i * 7);

    ChunkStore store("test_store_tmp");
    CHECK(!store.has(7, 3));
    CHECK(store.save(7, 3, data));
    CHECK(store.has(7, 3));
    CHECK(!store.has(7, 4));

    // a new object on the same folder stands for a restart
    ChunkStore again("test_store_tmp");
    std::vector<uint8_t> back;
    CHECK(again.load(7, 3, back));
    CHECK(back == data);

    std::vector<uint8_t> none;
    CHECK(!again.load(7, 4, none));

    // list: everything saved shows up sorted, stray files and folders are ignored
    CHECK(again.save(7, 10, data));
    CHECK(again.save(2, 0, data));
    {
        std::ofstream(std::string("test_store_tmp/7/notes.txt")) << "x";
        std::filesystem::create_directories("test_store_tmp/abc");
        std::ofstream(std::string("test_store_tmp/abc/1.chk")) << "x";
    }
    std::vector<std::pair<uint32_t, uint32_t>> all = again.list();
    CHECK(all.size() == 3);
    CHECK(all.size() == 3 && all[0] == std::make_pair(2u, 0u) && all[1] == std::make_pair(7u, 3u) &&
          all[2] == std::make_pair(7u, 10u));
    CHECK(ChunkStore("test_store_no_such_dir").list().empty());

    std::filesystem::remove_all("test_store_tmp");
    return test_result("chunk_store");
}