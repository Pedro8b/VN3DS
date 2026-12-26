// Image decoding (PNG, JPEG, BMP, GIF, TGA, PSD via stb_image; WebP via libwebp) and high quality
// rescaling to the 3DS screen resolution.
#pragma once
#include <cstdint>
#include <vector>

#include "vfs.h"

namespace vn {

struct Image {
    int w = 0, h = 0;
    std::vector<uint8_t> rgba;  // w*h*4, straight alpha
    bool hasAlpha = false;
};

bool decodeImage(Stream& s, Image& out);
// Like decodeImage, but a picture much larger than maxW x maxH may come back smaller (by a
// whole factor, still at least maxW x maxH): big non-interlaced PNGs are decoded row by row
// and averaged on the fly, so a 4K background needs a few MB instead of ~100 MB.
bool decodeImageMax(Stream& s, int maxW, int maxH, Image& out);
// Reads only the header. Returns false if the format is unknown.
bool imageInfo(Stream& s, int& w, int& h);
// Area-average downscale / bilinear upscale, alpha-weighted (no dark halos).
Image scaleImage(const Image& src, int dw, int dh);
// Encodes to PNG (keeps alpha) or JPEG (quality 1..100, alpha dropped).
bool encodePng(const Image& img, std::vector<uint8_t>& out);
bool encodeJpeg(const Image& img, int quality, std::vector<uint8_t>& out);

}  // namespace vn
