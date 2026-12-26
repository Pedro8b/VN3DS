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
    // Time of the frame that next() would return.
    double nextTime() const;
    // Skips the next frame without decoding it, so a slow console keeps pace with the sound.
    // Only possible while every picture so far was an I-frame (the VN3DS converters write
    // I-frames only); false otherwise or at the end.
    bool skip();
    bool canSkip() const { return allIntra_ && decoded_ >= 2; }
    int decodedCount() const { return decoded_; }
    // Index of the frame next() would return.
    int nextIndex() const { return (int)(nextTime() * fps_ + 0.5); }
    // Another decoder of the same file found it is all I-frames.
    void assumeIntra() { decoded_ = 2; }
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
    bool allIntra_ = true;
    int decoded_ = 0;
};

struct Still {
    int ms;
    std::string file;
};
// Parses a .stills file.
std::vector<Still> parseStills(const std::string& text);

}  // namespace vn
