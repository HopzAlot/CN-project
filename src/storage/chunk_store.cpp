#include "storage/chunk_store.h"

#include <filesystem>
#include <fstream>
#include <algorithm>
#include <iterator>

#include "common/crc32.h"

namespace fs = std::filesystem;

static std::string chunk_path(const std::string& root, uint32_t file_id, uint32_t index) {
    return root + "/" + std::to_string(file_id) + "/" + std::to_string(index) + ".chk";
}

ChunkStore::ChunkStore(const std::string& root_dir) : root_dir_(root_dir) {}

bool ChunkStore::save(uint32_t file_id, uint32_t index, const std::vector<uint8_t>& data) {
    std::error_code ec;
    fs::create_directories(root_dir_ + "/" + std::to_string(file_id), ec);
    if (ec) return false;

    std::ofstream out(chunk_path(root_dir_, file_id, index), std::ios::binary);
    if (!out) return false;
    out.write(reinterpret_cast<const char*>(data.data()),
              static_cast<std::streamsize>(data.size()));
    // the crc32 of the data follows it, big endian, so load can notice a damaged file
    uint32_t crc = crc32(data.data(), data.size());
    for (int shift = 24; shift >= 0; shift -= 8) out.put(static_cast<char>((crc >> shift) & 0xFF));
    return static_cast<bool>(out);
}

bool ChunkStore::load(uint32_t file_id, uint32_t index, std::vector<uint8_t>& out) const {
    std::ifstream in(chunk_path(root_dir_, file_id, index), std::ios::binary);
    if (!in) return false;
    std::vector<uint8_t> raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (raw.size() <= 4) return false;
    size_t n = raw.size() - 4;
    uint32_t stored = 0;
    for (size_t i = 0; i < 4; i++) stored = (stored << 8) | raw[n + i];
    if (crc32(raw.data(), n) != stored) return false;
    raw.resize(n);
    out.swap(raw);
    return true;
}

bool ChunkStore::has(uint32_t file_id, uint32_t index) const {
    std::error_code ec;
    return fs::is_regular_file(chunk_path(root_dir_, file_id, index), ec);
}
// "123" or "7.chk" -> number; false for anything else (stray files are ignored)
static bool parse_number(const std::string& text, const std::string& suffix, uint32_t& out) {
    if (text.size() <= suffix.size()) return false;
    if (text.compare(text.size() - suffix.size(), suffix.size(), suffix) != 0) return false;
    std::string digits = text.substr(0, text.size() - suffix.size());
    if (digits.empty() || digits.size() > 10) return false;
    uint64_t v = 0;
    for (char c : digits) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + static_cast<uint64_t>(c - '0');
    }
    if (v > 0xFFFFFFFFull) return false;
    out = static_cast<uint32_t>(v);
    return true;
}

std::vector<std::pair<uint32_t, uint32_t>> ChunkStore::list() const {
    std::vector<std::pair<uint32_t, uint32_t>> out;
    std::error_code ec;
    if (!fs::is_directory(root_dir_, ec)) return out;
    for (const auto& dir : fs::directory_iterator(root_dir_, ec)) {
        uint32_t file_id = 0;
        if (!dir.is_directory(ec) || !parse_number(dir.path().filename().string(), "", file_id)) continue;
        for (const auto& f : fs::directory_iterator(dir.path(), ec)) {
            uint32_t index = 0;
            if (f.is_regular_file(ec) && parse_number(f.path().filename().string(), ".chk", index))
                out.push_back(std::make_pair(file_id, index));
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}