// Ren'Py containers: .rpa archives (RPA-2.0 / 3.0 / 3.2) and compiled .rpyc scripts.
#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "renpy_pickle.h"
#include "vfs.h"

namespace vn {

class RpaArchive {
public:
    struct Entry {
        std::string name;    // as stored, '/'-separated
        uint64_t offset = 0, length = 0;
        std::string prefix;  // bytes stored in the index in front of the data (rare)
    };
    // Reads the index. On failure returns false and fills *err.
    bool open(const std::string& path, std::string* err);
    const std::vector<Entry>& entries() const { return entries_; }
    const std::string& path() const { return path_; }
    std::unique_ptr<Stream> openEntry(size_t idx) const;

private:
    std::string path_;
    std::vector<Entry> entries_;
};

// zlib (with header) inflate of a whole buffer.
bool zlibInflate(const uint8_t* src, size_t len, std::vector<uint8_t>& out);

// Decodes a .rpyc file into a pickle whose root is (data, [statements]).
// Prefers slot 1 (the AST before translation blocks are inserted); falls back to slot 2.
// usedSlot (optional) receives the slot that was read (0 = legacy single-blob file).
bool loadRpyc(const std::vector<uint8_t>& file, py::Pickle& out, std::string* err, int* usedSlot = nullptr);

}  // namespace vn
