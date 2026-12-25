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

// ---------------------------------------------------------------- big PNGs, row by row

namespace {

uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

int paeth(int a, int b, int c) {
    int p = a + b - c, pa = abs(p - a), pb = abs(p - b), pc = abs(p - c);
    return pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
}

// Non-interlaced PNG, any colour type, 8 or 16 bits (16 is reduced to 8; 1/2/4-bit
// palette/grey too). Each output pixel averages a factor x factor block.
bool decodePngScaled(Stream& s, int factor, Image& out) {
    uint8_t sig[8];
    if (!s.seek(0, SEEK_SET) || s.read(sig, 8) != 8 || memcmp(sig, "\x89PNG\r\n\x1a\n", 8) != 0) return false;
    uint32_t w = 0, h = 0;
    int depth = 0, ctype = 0, interlace = 0;
    uint8_t pal[256][4];
    for (int i = 0; i < 256; i++) pal[i][0] = pal[i][1] = pal[i][2] = 0, pal[i][3] = 255;
    int trnsGrey = -1, trnsR = -1, trnsG = -1, trnsB = -1;
    z_stream zs;
    memset(&zs, 0, sizeof zs);
    if (inflateInit(&zs) != Z_OK) return false;
    std::vector<uint8_t> chunk, cur, prev;
    size_t rowBytes = 0, filled = 0;
    int bpp = 1, channels = 1;
    uint32_t y = 0, ow = 0, oh = 0;
    std::vector<uint32_t> acc;  // ow * 4 sums (premultiplied colour + alpha)
    std::vector<uint16_t> cnt;
    bool ok = false, ended = false;
    auto emitRow = [&](uint32_t oy) {
        for (uint32_t x = 0; x < ow; x++) {
            uint32_t* a = &acc[x * 4];
            uint8_t* d = &out.rgba[((size_t)oy * ow + x) * 4];
            uint32_t n = cnt[x] ? cnt[x] : 1;
            d[3] = (uint8_t)(a[3] / n);
            if (a[3]) for (int c = 0; c < 3; c++) d[c] = (uint8_t)std::min<uint32_t>(255, a[c] / a[3]);
            else d[0] = d[1] = d[2] = 0;
            if (d[3] != 255) out.hasAlpha = true;
        }
        std::fill(acc.begin(), acc.end(), 0);
        std::fill(cnt.begin(), cnt.end(), 0);
    };
    auto pixel = [&](const uint8_t* row, uint32_t x, uint8_t* px) {
        int bytes = depth == 16 ? 2 : 1;
        auto sample = [&](int c) -> int { return row[(x * channels + c) * bytes]; };
        if (depth < 8) {
            int per = 8 / depth, v = (row[x / per] >> ((per - 1 - x % per) * depth)) & ((1 << depth) - 1);
            if (ctype == 3) memcpy(px, pal[v], 4);
            else {
                int g = v * 255 / ((1 << depth) - 1);
                px[0] = px[1] = px[2] = (uint8_t)g;
                px[3] = v == trnsGrey ? 0 : 255;
            }
            return;
        }
        switch (ctype) {
            case 0: px[0] = px[1] = px[2] = (uint8_t)sample(0); px[3] = sample(0) == trnsGrey ? 0 : 255; break;
            case 2:
                px[0] = (uint8_t)sample(0), px[1] = (uint8_t)sample(1), px[2] = (uint8_t)sample(2);
                px[3] = (sample(0) == trnsR && sample(1) == trnsG && sample(2) == trnsB) ? 0 : 255;
                break;
            case 3: memcpy(px, pal[row[x]], 4); break;
            case 4: px[0] = px[1] = px[2] = (uint8_t)sample(0); px[3] = (uint8_t)sample(1); break;
            default: px[0] = (uint8_t)sample(0), px[1] = (uint8_t)sample(1), px[2] = (uint8_t)sample(2), px[3] = (uint8_t)sample(3);
        }
    };
    auto finishRow = [&]() {
        // unfilter cur[1..] using prev
        uint8_t f = cur[0];
        uint8_t* r = &cur[1];
        const uint8_t* p = &prev[1];
        size_t n = rowBytes - 1;
        for (size_t i = 0; i < n; i++) {
            int a = i >= (size_t)bpp ? r[i - bpp] : 0, b = p[i], c = i >= (size_t)bpp ? p[i - bpp] : 0;
            switch (f) {
                case 1: r[i] = (uint8_t)(r[i] + a); break;
                case 2: r[i] = (uint8_t)(r[i] + b); break;
                case 3: r[i] = (uint8_t)(r[i] + ((a + b) >> 1)); break;
                case 4: r[i] = (uint8_t)(r[i] + paeth(a, b, c)); break;
            }
        }
        uint32_t oy = y / factor;
        if (oy < oh) {
            uint8_t px[4];
            for (uint32_t x = 0; x < w; x++) {
                uint32_t ox = x / factor;
                if (ox >= ow) break;
                pixel(r, x, px);
                uint32_t* a = &acc[ox * 4];
                a[0] += px[0] * px[3], a[1] += px[1] * px[3], a[2] += px[2] * px[3], a[3] += px[3];
                cnt[ox]++;
            }
            if (y % factor == (uint32_t)factor - 1) emitRow(oy);
        }
        std::swap(cur, prev);
        filled = 0;
        y++;
    };
    for (;;) {
        uint8_t hdr[8];
        if (s.read(hdr, 8) != 8) break;
        uint32_t len = be32(hdr);
        if (len > (1u << 30)) break;
        chunk.resize(len + 4);
        if (s.read(chunk.data(), len + 4) != len + 4) break;
        if (!memcmp(hdr + 4, "IHDR", 4) && len >= 13) {
            w = be32(&chunk[0]), h = be32(&chunk[4]);
            depth = chunk[8], ctype = chunk[9], interlace = chunk[12];
            if (interlace || !w || !h || factor < 1) break;
            channels = ctype == 2 ? 3 : ctype == 4 ? 2 : ctype == 6 ? 4 : 1;
            int bits = depth * channels;
            bpp = std::max(1, bits / 8);
            rowBytes = 1 + ((size_t)w * bits + 7) / 8;
            cur.assign(rowBytes, 0), prev.assign(rowBytes, 0);
            ow = std::max<uint32_t>(1, w / factor), oh = std::max<uint32_t>(1, h / factor);
            out.w = (int)ow, out.h = (int)oh, out.hasAlpha = false;
            out.rgba.assign((size_t)ow * oh * 4, 0);
            acc.assign(ow * 4, 0), cnt.assign(ow, 0);
        } else if (!memcmp(hdr + 4, "PLTE", 4)) {
            for (uint32_t i = 0; i < len / 3 && i < 256; i++) pal[i][0] = chunk[i * 3], pal[i][1] = chunk[i * 3 + 1], pal[i][2] = chunk[i * 3 + 2];
        } else if (!memcmp(hdr + 4, "tRNS", 4)) {
            if (ctype == 3) for (uint32_t i = 0; i < len && i < 256; i++) pal[i][3] = chunk[i];
            else if (ctype == 0 && len >= 2) trnsGrey = depth == 16 ? chunk[0] : chunk[1];
            else if (ctype == 2 && len >= 6) {
                int o = depth == 16 ? 0 : 1;
                trnsR = chunk[o], trnsG = chunk[2 + o], trnsB = chunk[4 + o];
            }
        } else if (!memcmp(hdr + 4, "IDAT", 4) && rowBytes) {
            zs.next_in = chunk.data();
            zs.avail_in = len;
            while (zs.avail_in > 0 && y < h) {
                zs.next_out = &cur[filled];
                zs.avail_out = (uInt)(rowBytes - filled);
                int r = inflate(&zs, Z_NO_FLUSH);
                filled = rowBytes - zs.avail_out;
                if (filled == rowBytes) finishRow();
                if (r == Z_STREAM_END) { ended = true; break; }
                if (r != Z_OK && r != Z_BUF_ERROR) { y = 0xFFFFFFFF; break; }
                if (r == Z_BUF_ERROR && zs.avail_in == 0) break;
            }
            if (y == 0xFFFFFFFF) break;
        } else if (!memcmp(hdr + 4, "IEND", 4)) {
            break;
        }
        if (y >= h && h) {
            ok = true;
            break;
        }
    }
    (void)ended;
    inflateEnd(&zs);
    if (ok && h % factor && h / factor < oh) emitRow(h / factor);
    return ok;
}

}  // namespace

bool decodeImageMax(Stream& s, int maxW, int maxH, Image& out) {
    uint8_t b[33] = {0};
    if (s.seek(0, SEEK_SET) && s.read(b, sizeof b) == sizeof b && memcmp(b, "\x89PNG", 4) == 0 && b[28] == 0 &&
        maxW > 0 && maxH > 0) {
        int w = (int)be32(b + 16), h = (int)be32(b + 20);
        int factor = std::min(w / maxW, h / maxH);
        if (factor >= 2 && (int64_t)w * h > 2000000) {
            if (decodePngScaled(s, factor, out)) return true;
            logf(LOG_WARN, "big PNG %dx%d: row decoder failed, trying the normal one", w, h);
        }
    }
    s.seek(0, SEEK_SET);
    return decodeImage(s, out);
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
