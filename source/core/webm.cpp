#include "webm.h"

#include <cstring>

namespace vn {

enum : uint32_t {
    ID_EBML = 0x1A45DFA3, ID_SEGMENT = 0x18538067, ID_INFO = 0x1549A966, ID_TIMECODESCALE = 0x2AD7B1,
    ID_DURATION = 0x4489, ID_TRACKS = 0x1654AE6B, ID_TRACKENTRY = 0xAE, ID_TRACKNUMBER = 0xD7, ID_TRACKTYPE = 0x83,
    ID_CODECID = 0x86, ID_CODECPRIVATE = 0x63A2, ID_VIDEO = 0xE0, ID_PIXELWIDTH = 0xB0, ID_PIXELHEIGHT = 0xBA,
    ID_AUDIO = 0xE1, ID_SAMPLINGFREQ = 0xB5, ID_CHANNELS = 0x9F, ID_CODECDELAY = 0x56AA, ID_SEEKPREROLL = 0x56BB,
    ID_CLUSTER = 0x1F43B675, ID_TIMECODE = 0xE7, ID_SIMPLEBLOCK = 0xA3, ID_BLOCKGROUP = 0xA0, ID_BLOCK = 0xA1,
    ID_REFERENCEBLOCK = 0xFB
};

bool WebmReader::readId(uint32_t& id) {
    uint8_t b;
    if (s_->read(&b, 1) != 1) return false;
    int len = 1;
    while (len <= 4 && !(b & (0x80 >> (len - 1)))) len++;
    if (len > 4) return false;
    id = b;
    for (int i = 1; i < len; i++) {
        if (s_->read(&b, 1) != 1) return false;
        id = (id << 8) | b;
    }
    return true;
}

bool WebmReader::readSize(uint64_t& size, bool& unknown) {
    uint8_t b;
    if (s_->read(&b, 1) != 1) return false;
    int len = 1;
    while (len <= 8 && !(b & (0x80 >> (len - 1)))) len++;
    if (len > 8) return false;
    uint64_t v = b & (0xFF >> len);
    bool allOnes = v == (uint64_t)(0xFF >> len);
    for (int i = 1; i < len; i++) {
        if (s_->read(&b, 1) != 1) return false;
        v = (v << 8) | b;
        if (b != 0xFF) allOnes = false;
    }
    unknown = allOnes;
    size = v;
    return true;
}

uint64_t WebmReader::readUInt(uint64_t n) {
    uint64_t v = 0;
    for (uint64_t i = 0; i < n && i < 8; i++) {
        uint8_t b = 0;
        s_->read(&b, 1);
        v = (v << 8) | b;
    }
    if (n > 8) s_->seek((int64_t)(n - 8), SEEK_CUR);
    return v;
}

double WebmReader::readFloat(uint64_t n) {
    uint64_t v = readUInt(n);
    if (n == 4) {
        uint32_t u = (uint32_t)v;
        float f;
        memcpy(&f, &u, 4);
        return f;
    }
    double d;
    memcpy(&d, &v, 8);
    return d;
}

std::string WebmReader::readString(uint64_t n) {
    std::string s(n, '\0');
    if (n) s_->read(&s[0], n);
    size_t z = s.find('\0');
    if (z != std::string::npos) s.resize(z);
    return s;
}

void WebmReader::parseInfo(int64_t end) {
    double dur = 0;
    while (s_->tell() < end) {
        uint32_t id;
        uint64_t sz;
        bool unk;
        if (!readId(id) || !readSize(sz, unk)) return;
        int64_t next = s_->tell() + (int64_t)sz;
        if (id == ID_TIMECODESCALE) timecodeScale_ = readUInt(sz);
        else if (id == ID_DURATION) dur = readFloat(sz);
        s_->seek(next, SEEK_SET);
    }
    duration_ = dur * timecodeScale_ / 1e9;
}

void WebmReader::parseTracks(int64_t end) {
    while (s_->tell() < end) {
        uint32_t id;
        uint64_t sz;
        bool unk;
        if (!readId(id) || !readSize(sz, unk)) return;
        int64_t tend = s_->tell() + (int64_t)sz;
        if (id != ID_TRACKENTRY) {
            s_->seek(tend, SEEK_SET);
            continue;
        }
        WebmTrack t;
        while (s_->tell() < tend) {
            if (!readId(id) || !readSize(sz, unk)) return;
            int64_t next = s_->tell() + (int64_t)sz;
            switch (id) {
                case ID_TRACKNUMBER: t.number = (int)readUInt(sz); break;
                case ID_TRACKTYPE: t.type = (int)readUInt(sz); break;
                case ID_CODECID: t.codec = readString(sz); break;
                case ID_CODECPRIVATE:
                    t.codecPrivate.resize(sz);
                    if (sz) s_->read(t.codecPrivate.data(), sz);
                    break;
                case ID_CODECDELAY: t.codecDelay = readUInt(sz); break;
                case ID_SEEKPREROLL: t.seekPreRoll = readUInt(sz); break;
                case ID_VIDEO:
                case ID_AUDIO: {
                    while (s_->tell() < next) {
                        uint32_t id2;
                        uint64_t sz2;
                        if (!readId(id2) || !readSize(sz2, unk)) return;
                        int64_t n2 = s_->tell() + (int64_t)sz2;
                        if (id2 == ID_PIXELWIDTH) t.width = (int)readUInt(sz2);
                        else if (id2 == ID_PIXELHEIGHT) t.height = (int)readUInt(sz2);
                        else if (id2 == ID_SAMPLINGFREQ) t.sampleRate = readFloat(sz2);
                        else if (id2 == ID_CHANNELS) t.channels = (int)readUInt(sz2);
                        s_->seek(n2, SEEK_SET);
                    }
                    break;
                }
                default: break;
            }
            s_->seek(next, SEEK_SET);
        }
        tracks_.push_back(t);
    }
}

const WebmTrack* WebmReader::track(int type) const {
    for (auto& t : tracks_)
        if (t.type == type) return &t;
    return nullptr;
}

bool WebmReader::open(std::unique_ptr<Stream> s) {
    s_ = std::move(s);
    if (!s_) return false;
    uint32_t id;
    uint64_t sz;
    bool unk;
    if (!readId(id) || id != ID_EBML || !readSize(sz, unk)) return false;
    s_->seek((int64_t)sz, SEEK_CUR);
    if (!readId(id) || id != ID_SEGMENT || !readSize(sz, unk)) return false;
    segEnd_ = unk ? -1 : s_->tell() + (int64_t)sz;
    // header elements up to the first cluster
    for (;;) {
        int64_t at = s_->tell();
        if (!readId(id) || !readSize(sz, unk)) return false;
        if (id == ID_CLUSTER) {
            s_->seek(at, SEEK_SET);
            break;
        }
        int64_t end = s_->tell() + (int64_t)sz;
        if (id == ID_INFO) parseInfo(end);
        else if (id == ID_TRACKS) parseTracks(end);
        s_->seek(end, SEEK_SET);
    }
    return !tracks_.empty();
}

static bool readXiphOrEbmlSizes(const uint8_t* p, size_t n, size_t& pos, int count, int lacing,
                                std::vector<size_t>& sizes, size_t total) {
    sizes.clear();
    size_t used = 0;
    if (lacing == 1) {  // Xiph
        for (int i = 0; i < count - 1; i++) {
            size_t v = 0;
            uint8_t b;
            do {
                if (pos >= n) return false;
                b = p[pos++];
                v += b;
            } while (b == 255);
            sizes.push_back(v);
            used += v;
        }
    } else if (lacing == 3) {  // EBML
        int64_t prev = 0;
        for (int i = 0; i < count - 1; i++) {
            if (pos >= n) return false;
            uint8_t b = p[pos];
            int len = 1;
            while (len <= 8 && !(b & (0x80 >> (len - 1)))) len++;
            if (len > 8 || pos + len > n) return false;
            uint64_t v = b & (0xFF >> len);
            for (int k = 1; k < len; k++) v = (v << 8) | p[pos + k];
            pos += len;
            int64_t val;
            if (i == 0) val = (int64_t)v;
            else val = prev + ((int64_t)v - (((int64_t)1 << (7 * len - 1)) - 1));
            prev = val;
            if (val < 0) return false;
            sizes.push_back((size_t)val);
            used += (size_t)val;
        }
    }
    if (pos + used > total) return false;
    sizes.push_back(total - pos - used);
    return true;
}

bool WebmReader::parseBlock(uint64_t size, bool simple, bool keyHint) {
    std::vector<uint8_t> b(size);
    if (size && s_->read(b.data(), size) != size) return false;
    size_t pos = 0;
    if (b.empty()) return true;
    uint8_t c = b[0];
    int len = 1;
    while (len <= 8 && !(c & (0x80 >> (len - 1)))) len++;
    if (len > 8 || len + 3 > (int)b.size()) return true;
    uint64_t track = c & (0xFF >> len);
    for (int k = 1; k < len; k++) track = (track << 8) | b[k];
    pos = len;
    int16_t rel = (int16_t)((b[pos] << 8) | b[pos + 1]);
    uint8_t flags = b[pos + 2];
    pos += 3;
    bool key = simple ? (flags & 0x80) != 0 : keyHint;
    int lacing = (flags >> 1) & 3;
    int64_t t = (int64_t)((clusterTime_ + rel) * (int64_t)timecodeScale_);
    std::vector<size_t> sizes;
    if (lacing == 0) {
        sizes.push_back(b.size() - pos);
    } else {
        if (pos >= b.size()) return true;
        int count = b[pos++] + 1;
        if (lacing == 2) {
            size_t each = (b.size() - pos) / count;
            sizes.assign(count, each);
        } else if (!readXiphOrEbmlSizes(b.data(), b.size(), pos, count, lacing, sizes, b.size())) {
            return true;
        }
    }
    for (size_t sz : sizes) {
        if (pos + sz > b.size()) break;
        WebmFrame f;
        f.track = (int)track;
        f.timeNs = t;
        f.key = key;
        f.data.assign(b.begin() + pos, b.begin() + pos + sz);
        pos += sz;
        pending_.push_back(std::move(f));
    }
    return true;
}

bool WebmReader::next(WebmFrame& f) {
    for (;;) {
        if (pendingPos_ < pending_.size()) {
            f = std::move(pending_[pendingPos_++]);
            return true;
        }
        pending_.clear();
        pendingPos_ = 0;
        if (segEnd_ >= 0 && s_->tell() >= segEnd_) return false;
        uint32_t id;
        uint64_t sz;
        bool unk;
        if (!readId(id) || !readSize(sz, unk)) return false;
        if (id == ID_CLUSTER) continue;  // descend: its children follow
        if (id == ID_TIMECODE) {
            clusterTime_ = (int64_t)readUInt(sz);
        } else if (id == ID_SIMPLEBLOCK) {
            if (!parseBlock(sz, true, false)) return false;
        } else if (id == ID_BLOCKGROUP) {
            int64_t end = s_->tell() + (int64_t)sz;
            int64_t blockAt = -1;
            uint64_t blockSize = 0;
            bool hasRef = false;
            while (s_->tell() < end) {
                uint32_t id2;
                uint64_t sz2;
                if (!readId(id2) || !readSize(sz2, unk)) return false;
                if (id2 == ID_BLOCK) blockAt = s_->tell(), blockSize = sz2;
                if (id2 == ID_REFERENCEBLOCK) hasRef = true;
                s_->seek((int64_t)sz2, SEEK_CUR);
            }
            if (blockAt >= 0) {
                s_->seek(blockAt, SEEK_SET);
                if (!parseBlock(blockSize, false, !hasRef)) return false;
            }
            s_->seek(end, SEEK_SET);
        } else {
            if (unk) return false;
            s_->seek((int64_t)sz, SEEK_CUR);  // cues, tags, other level-1 elements
        }
    }
}

}  // namespace vn
