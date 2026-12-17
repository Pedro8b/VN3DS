#include "renpy_archive.h"

#include <zlib.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace vn {

namespace {

// Serves `prefix` followed by the window of the archive.
class PrefixStream : public Stream {
public:
    PrefixStream(std::string prefix, std::unique_ptr<Stream> rest) : pre_(std::move(prefix)), rest_(std::move(rest)) {}
    size_t read(void* dst, size_t n) override {
        size_t done = 0;
        uint8_t* o = (uint8_t*)dst;
        if (pos_ < (int64_t)pre_.size()) {
            size_t k = std::min(n, pre_.size() - (size_t)pos_);
            memcpy(o, pre_.data() + pos_, k);
            done += k;
            pos_ += k;
        }
        if (done < n) {
            rest_->seek(pos_ - (int64_t)pre_.size(), SEEK_SET);
            size_t k = rest_->read(o + done, n - done);
            done += k;
            pos_ += k;
        }
        return done;
    }
    bool seek(int64_t off, int whence) override {
        int64_t np = whence == SEEK_SET ? off : whence == SEEK_CUR ? pos_ + off : size() + off;
        if (np < 0 || np > size()) return false;
        pos_ = np;
        return true;
    }
    int64_t tell() override { return pos_; }
    int64_t size() override { return (int64_t)pre_.size() + rest_->size(); }

private:
    std::string pre_;
    std::unique_ptr<Stream> rest_;
    int64_t pos_ = 0;
};

}  // namespace

bool zlibInflate(const uint8_t* src, size_t len, std::vector<uint8_t>& out) {
    out.clear();
    z_stream zs;
    memset(&zs, 0, sizeof zs);
    if (inflateInit(&zs) != Z_OK) return false;
    zs.next_in = (Bytef*)src;
    zs.avail_in = (uInt)len;
    size_t cap = len * 4 + 1024;
    out.resize(cap);
    int r;
    for (;;) {
        zs.next_out = out.data() + zs.total_out;
        zs.avail_out = (uInt)(out.size() - zs.total_out);
        r = inflate(&zs, Z_NO_FLUSH);
        if (r == Z_STREAM_END) break;
        if (r != Z_OK && r != Z_BUF_ERROR) break;
        if (zs.avail_out == 0) out.resize(out.size() * 2);
        else if (r == Z_BUF_ERROR) break;  // input exhausted before the end
    }
    out.resize(zs.total_out);
    inflateEnd(&zs);
    return r == Z_STREAM_END;
}

bool RpaArchive::open(const std::string& path, std::string* err) {
    path_ = path;
    entries_.clear();
    auto f = FileStream::open(path);
    if (!f) {
        if (err) *err = "cannot open " + path;
        return false;
    }
    char hdr[128] = {0};
    size_t n = f->read(hdr, sizeof hdr - 1);
    std::string line(hdr, n);
    size_t nl = line.find('\n');
    if (nl != std::string::npos) line.resize(nl);
    std::vector<std::string> parts;
    for (auto& p : split(line, ' '))
        if (!p.empty()) parts.push_back(p);
    if (parts.size() < 2) {
        if (err) *err = "not an RPA archive: " + path;
        return false;
    }
    uint64_t offset = strtoull(parts[1].c_str(), nullptr, 16);
    uint64_t key = 0;
    if (parts[0] == "RPA-3.0") {
        for (size_t i = 2; i < parts.size(); i++) key ^= strtoull(parts[i].c_str(), nullptr, 16);
    } else if (parts[0] == "RPA-3.2") {
        for (size_t i = 3; i < parts.size(); i++) key ^= strtoull(parts[i].c_str(), nullptr, 16);
    } else if (parts[0] != "RPA-2.0") {
        if (err) *err = "unsupported archive header '" + parts[0] + "' (modified Ren'Py?): " + path;
        return false;
    }
    int64_t total = f->size();
    if ((int64_t)offset <= 0 || (int64_t)offset >= total) {
        if (err) *err = "bad index offset in " + path;
        return false;
    }
    std::vector<uint8_t> z((size_t)(total - (int64_t)offset)), raw;
    f->seek((int64_t)offset, SEEK_SET);
    if (f->read(z.data(), z.size()) != z.size() || !zlibInflate(z.data(), z.size(), raw)) {
        if (err) *err = "cannot inflate the index of " + path;
        return false;
    }
    z.clear();
    z.shrink_to_fit();
    py::Pickle pk;
    if (!pk.load(raw.data(), raw.size())) {
        if (err) *err = pk.error() + " (index of " + path + ")";
        return false;
    }
    int root = pk.root();
    if (pk.kind(root) != py::DICT) {
        if (err) *err = "unexpected index in " + path;
        return false;
    }
    const std::vector<int>& kv = pk.at(root).items;
    for (size_t i = 0; i + 1 < kv.size(); i += 2) {
        // value: [(offset, length[, prefix])] - only the first chunk matters in practice
        int chunk = pk.item(kv[i + 1], 0);
        if (chunk < 0) continue;
        Entry e;
        e.name = normPath(pk.str(kv[i]));
        e.offset = (uint64_t)pk.integer(pk.item(chunk, 0)) ^ key;
        e.length = (uint64_t)pk.integer(pk.item(chunk, 1)) ^ key;
        if (pk.len(chunk) >= 3) e.prefix = pk.str(pk.item(chunk, 2));
        if ((int64_t)(e.offset + e.length) > total) continue;
        entries_.push_back(std::move(e));
    }
    return true;
}

std::unique_ptr<Stream> RpaArchive::openEntry(size_t idx) const {
    if (idx >= entries_.size()) return nullptr;
    const Entry& e = entries_[idx];
    auto s = FileStream::open(path_, (int64_t)e.offset, (int64_t)e.length);
    if (!s) return nullptr;
    if (e.prefix.empty()) return std::unique_ptr<Stream>(s.release());
    return std::unique_ptr<Stream>(new PrefixStream(e.prefix, std::unique_ptr<Stream>(s.release())));
}

bool loadRpyc(const std::vector<uint8_t>& file, py::Pickle& out, std::string* err, int* usedSlot) {
    static const char kHdr[] = "RENPY RPC2";
    const size_t hl = sizeof kHdr - 1;
    std::vector<uint8_t> raw;
    int slotUsed = -1;
    if (file.size() >= hl && memcmp(file.data(), kHdr, hl) == 0) {
        auto rd = [&](size_t at) {
            return (uint32_t)file[at] | ((uint32_t)file[at + 1] << 8) | ((uint32_t)file[at + 2] << 16) |
                   ((uint32_t)file[at + 3] << 24);
        };
        uint32_t start[3] = {0, 0, 0}, length[3] = {0, 0, 0};
        for (size_t pos = hl; pos + 12 <= file.size() && pos < 1024; pos += 12) {
            uint32_t slot = rd(pos);
            if (slot == 0) break;
            if (slot < 3) {
                start[slot] = rd(pos + 4);
                length[slot] = rd(pos + 8);
            }
        }
        for (int slot : {1, 2}) {
            if (!length[slot] || (uint64_t)start[slot] + length[slot] > file.size()) continue;
            if (zlibInflate(file.data() + start[slot], length[slot], raw)) {
                slotUsed = slot;
                break;
            }
        }
        if (slotUsed < 0) {
            if (err) *err = "rpyc: no readable slot";
            return false;
        }
    } else {
        if (!zlibInflate(file.data(), file.size(), raw)) {
            if (err) *err = "rpyc: not a compiled Ren'Py script";
            return false;
        }
        slotUsed = 0;
    }
    if (!out.load(raw.data(), raw.size())) {
        if (err) *err = out.error();
        return false;
    }
    if (usedSlot) *usedSlot = slotUsed;
    return true;
}

}  // namespace vn
