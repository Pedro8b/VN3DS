#include "image.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_STDIO
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#define STBI_NO_PIC
#define STBI_NO_PNM
#include "../third_party/stb_image.h"
#include "../third_party/libwebp/src/webp/decode.h"

#include <zlib.h>

// PNG compression through zlib: smaller files than stb's own deflate.
static unsigned char* vnZlibCompress(unsigned char* data, int len, int* outLen, int quality) {
    uLongf n = compressBound((uLong)len);
    unsigned char* buf = (unsigned char*)malloc(n);
    if (!buf || compress2(buf, &n, data, (uLong)len, quality > 9 ? 9 : 6) != Z_OK) {
        free(buf);
        return nullptr;
    }
    *outLen = (int)n;
    return buf;
}
#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STBI_WRITE_NO_STDIO
#define STBIW_ZLIB_COMPRESS vnZlibCompress
#include "../third_party/stb_image_write.h"

namespace vn {

static int stbRead(void* u, char* data, int size) { return (int)((Stream*)u)->read(data, (size_t)size); }
static void stbSkip(void* u, int n) { ((Stream*)u)->seek(n, SEEK_CUR); }
static int stbEof(void* u) {
    Stream* s = (Stream*)u;
    return s->tell() >= s->size();
}

static bool isWebp(Stream& s) {
    uint8_t h[12];
    int64_t pos = s.tell();
    size_t n = s.read(h, sizeof h);
    s.seek(pos, SEEK_SET);
    return n == 12 && memcmp(h, "RIFF", 4) == 0 && memcmp(h + 8, "WEBP", 4) == 0;
}

static bool decodeWebp(Stream& s, Image& out) {
    std::vector<uint8_t> buf;
    const uint8_t* mem = s.data();
    size_t len = (size_t)s.size();
    if (!mem) {
        if (!s.readAll(buf)) return false;
        mem = buf.data();
        len = buf.size();
    }
    WebPBitstreamFeatures f;
    if (WebPGetFeatures(mem, len, &f) != VP8_STATUS_OK) {
        logf(LOG_WARN, "webp: bad header");
        return false;
    }
    out.w = f.width;
    out.h = f.height;
    out.rgba.resize((size_t)f.width * f.height * 4);
    if (!WebPDecodeRGBAInto(mem, len, out.rgba.data(), out.rgba.size(), f.width * 4)) {
        logf(LOG_WARN, "webp: decode failed");
        out.rgba.clear();
        return false;
    }
    out.hasAlpha = false;
    if (f.has_alpha) {
        for (size_t i = 3; i < out.rgba.size(); i += 4)
            if (out.rgba[i] != 255) {
                out.hasAlpha = true;
                break;
            }
    }
    return true;
}

bool decodeImage(Stream& s, Image& out) {
    if (isWebp(s)) return decodeWebp(s, out);
    stbi_io_callbacks cb = {stbRead, stbSkip, stbEof};
    int w, h, comp;
    stbi_uc* px;
    if (const uint8_t* mem = s.data()) {
        px = stbi_load_from_memory(mem, (int)s.size(), &w, &h, &comp, 4);
    } else {
        px = stbi_load_from_callbacks(&cb, &s, &w, &h, &comp, 4);
    }
    if (!px) {
        logf(LOG_WARN, "image decode failed: %s", stbi_failure_reason());
        return false;
    }
    out.w = w;
    out.h = h;
    out.rgba.assign(px, px + (size_t)w * h * 4);
    stbi_image_free(px);
    out.hasAlpha = false;
    if (comp == 2 || comp == 4) {
        for (size_t i = 3; i < out.rgba.size(); i += 4)
            if (out.rgba[i] != 255) {
                out.hasAlpha = true;
                break;
            }
    }
    return true;
}

bool imageInfo(Stream& s, int& w, int& h) {
    if (isWebp(s)) {
        uint8_t head[64];
        int64_t pos = s.tell();
        size_t n = s.read(head, sizeof head);
        s.seek(pos, SEEK_SET);
        return WebPGetInfo(head, n, &w, &h) != 0;
    }
    stbi_io_callbacks cb = {stbRead, stbSkip, stbEof};
    int comp;
    int64_t pos = s.tell();
    bool ok = stbi_info_from_callbacks(&cb, &s, &w, &h, &comp) != 0;
    s.seek(pos, SEEK_SET);
    return ok;
}

namespace {
struct Tap {
    int src;
    float w;
};
// For each destination index: list of source taps. Box filter when shrinking,
// tent (bilinear) when enlarging.
std::vector<std::vector<Tap>> makeTaps(int srcN, int dstN) {
    std::vector<std::vector<Tap>> taps(dstN);
    double scale = (double)srcN / dstN;
    for (int d = 0; d < dstN; d++) {
        auto& t = taps[d];
        if (scale > 1.0) {
            double a = d * scale, b = (d + 1) * scale;
            int i0 = (int)std::floor(a), i1 = std::min(srcN, (int)std::ceil(b));
            float sum = 0;
            for (int i = i0; i < i1; i++) {
                float w = (float)(std::min<double>(b, i + 1) - std::max<double>(a, i));
                if (w > 0) {
                    t.push_back({i, w});
                    sum += w;
                }
            }
            for (auto& x : t) x.w /= sum;
        } else {
            double c = (d + 0.5) * scale - 0.5;
            int i0 = (int)std::floor(c);
            float f = (float)(c - i0);
            int a = std::max(0, std::min(srcN - 1, i0));
            int b = std::max(0, std::min(srcN - 1, i0 + 1));
            if (a == b) t.push_back({a, 1.0f});
            else {
                t.push_back({a, 1.0f - f});
                t.push_back({b, f});
            }
        }
    }
    return taps;
}
}  // namespace

Image scaleImage(const Image& src, int dw, int dh) {
    Image out;
    if (dw <= 0 || dh <= 0 || src.w <= 0 || src.h <= 0) return out;
    out.w = dw;
    out.h = dh;
    out.hasAlpha = src.hasAlpha;
    if (dw == src.w && dh == src.h) {
        out.rgba = src.rgba;
        return out;
    }
    auto tx = makeTaps(src.w, dw);
    auto ty = makeTaps(src.h, dh);
    // Horizontal pass into premultiplied float rows.
    std::vector<float> tmp((size_t)dw * src.h * 4);
    for (int y = 0; y < src.h; y++) {
        const uint8_t* row = &src.rgba[(size_t)y * src.w * 4];
        float* o = &tmp[(size_t)y * dw * 4];
        for (int x = 0; x < dw; x++) {
            float r = 0, g = 0, b = 0, a = 0;
            for (const Tap& t : tx[x]) {
                const uint8_t* p = row + t.src * 4;
                float wa = t.w * p[3];
                r += p[0] * wa;
                g += p[1] * wa;
                b += p[2] * wa;
                a += wa;
            }
            o[x * 4 + 0] = r;
            o[x * 4 + 1] = g;
            o[x * 4 + 2] = b;
            o[x * 4 + 3] = a;
        }
    }
    out.rgba.resize((size_t)dw * dh * 4);
    for (int y = 0; y < dh; y++) {
        uint8_t* o = &out.rgba[(size_t)y * dw * 4];
        for (int x = 0; x < dw; x++) {
            float r = 0, g = 0, b = 0, a = 0;
            for (const Tap& t : ty[y]) {
                const float* p = &tmp[((size_t)t.src * dw + x) * 4];
                r += p[0] * t.w;
                g += p[1] * t.w;
                b += p[2] * t.w;
                a += p[3] * t.w;
            }
            if (a > 0.5f) {
                float inv = 1.0f / a;
                o[x * 4 + 0] = (uint8_t)std::min(255.0f, r * inv + 0.5f);
                o[x * 4 + 1] = (uint8_t)std::min(255.0f, g * inv + 0.5f);
                o[x * 4 + 2] = (uint8_t)std::min(255.0f, b * inv + 0.5f);
                o[x * 4 + 3] = (uint8_t)std::min(255.0f, a + 0.5f);
            } else {
                o[x * 4 + 0] = o[x * 4 + 1] = o[x * 4 + 2] = o[x * 4 + 3] = 0;
            }
        }
    }
    return out;
}

static void appendBytes(void* ctx, void* data, int size) {
    std::vector<uint8_t>* v = (std::vector<uint8_t>*)ctx;
    v->insert(v->end(), (uint8_t*)data, (uint8_t*)data + size);
}

bool encodePng(const Image& img, std::vector<uint8_t>& out) {
    out.clear();
    if (img.w <= 0 || img.h <= 0) return false;
    if (img.hasAlpha) return stbi_write_png_to_func(appendBytes, &out, img.w, img.h, 4, img.rgba.data(), img.w * 4) != 0;
    std::vector<uint8_t> rgb((size_t)img.w * img.h * 3);
    for (size_t i = 0, n = (size_t)img.w * img.h; i < n; i++) memcpy(&rgb[i * 3], &img.rgba[i * 4], 3);
    return stbi_write_png_to_func(appendBytes, &out, img.w, img.h, 3, rgb.data(), img.w * 3) != 0;
}

bool encodeJpeg(const Image& img, int quality, std::vector<uint8_t>& out) {
    out.clear();
    if (img.w <= 0 || img.h <= 0) return false;
    return stbi_write_jpg_to_func(appendBytes, &out, img.w, img.h, 4, img.rgba.data(), quality) != 0;
}

}  // namespace vn
