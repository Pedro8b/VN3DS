// Video for VN3DS ("video name" script command). A clip lives in the novel's video/
// folder as one of:
//   name.m1v     MPEG-1 video elementary stream (pl_mpeg), with an audio file next to it
//                (name.opus / .ogg / .wav / .mp3 ...)
//   name.stills  slideshow: lines "<start ms> <picture file>", same audio file
// Frames are decoded on demand; the frontend paces them by the audio / wall clock.
#pragma once
#include <memory>
#include <string>
#include <vector>

#include "vfs.h"

namespace vn {

class VideoDecoder {
public:
    VideoDecoder();
    ~VideoDecoder();
    VideoDecoder(const VideoDecoder&) = delete;
    VideoDecoder& operator=(const VideoDecoder&) = delete;

    bool open(std::unique_ptr<Stream> s);  // reads the sequence header
    int width() const { return w_; }
    int height() const { return h_; }
    double fps() const { return fps_; }
    // Decodes the next frame. False at the end of the stream.
    bool next();
    double frameTime() const { return time_; }
    // Writes the current frame as RGBA (stride in bytes).
    void toRgba(uint8_t* dst, int stride) const;
    // Writes the current frame as RGB565 into a 3DS tiled (Morton order) texture of width
    // texW (power of two, >= width; height >= frame height).
    void toRgb565Tiled(uint16_t* dst, int texW) const;
    // Y, Cb, Cr planes of the current frame (chroma is half size); stride = plane width.
    const uint8_t* plane(int i, int& stride) const;

    struct Impl;

private:
    Impl* p_;
    int w_ = 0, h_ = 0;
    double fps_ = 0, time_ = 0;
};

struct Still {
    int ms;
    std::string file;
};
// Parses a .stills file.
std::vector<Still> parseStills(const std::string& text);

}  // namespace vn
