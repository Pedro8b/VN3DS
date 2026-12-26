// Minimal WebM / Matroska demuxer: tracks and frames (SimpleBlock / BlockGroup, with
// Xiph / EBML / fixed lacing). Enough to transcode Ren'Py movies on the console.
#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "vfs.h"

namespace vn {

struct WebmTrack {
    int number = 0;
    int type = 0;  // 1 video, 2 audio
    std::string codec;  // "V_VP9", "V_VP8", "A_OPUS", "A_VORBIS"...
    std::vector<uint8_t> codecPrivate;
    int width = 0, height = 0;          // video
    double sampleRate = 0;              // audio
    int channels = 0;
    uint64_t codecDelay = 0, seekPreRoll = 0;  // ns (Opus)
};

struct WebmFrame {
    int track = 0;
    int64_t timeNs = 0;
    bool key = false;
    std::vector<uint8_t> data;
};

class WebmReader {
public:
    bool open(std::unique_ptr<Stream> s);  // reads up to the first cluster
    const std::vector<WebmTrack>& tracks() const { return tracks_; }
    const WebmTrack* track(int type) const;  // first track of that type
    double durationSec() const { return duration_; }
    // Next frame in file order. False at the end.
    bool next(WebmFrame& f);

private:
    bool readId(uint32_t& id);
    bool readSize(uint64_t& size, bool& unknown);
    uint64_t readUInt(uint64_t n);
    double readFloat(uint64_t n);
    std::string readString(uint64_t n);
    void parseTracks(int64_t end);
    void parseInfo(int64_t end);
    bool parseBlock(uint64_t size, bool simple, bool keyHint);

    std::unique_ptr<Stream> s_;
    std::vector<WebmTrack> tracks_;
    uint64_t timecodeScale_ = 1000000;
    double duration_ = 0;
    int64_t clusterTime_ = 0;
    int64_t segEnd_ = -1;
    std::vector<WebmFrame> pending_;  // laced frames of one block
    size_t pendingPos_ = 0;
};

}  // namespace vn
