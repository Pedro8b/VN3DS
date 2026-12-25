#include "video_transcode.h"

#include <tremor/ivorbiscodec.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "../third_party/jo_mpeg/jo_mpeg_yuv.h"
#include "../third_party/libvpx/vpx/vp8dx.h"
#include "../third_party/libvpx/vpx/vpx_decoder.h"
#include "image.h"
#include "util.h"
#include "webm.h"

namespace vn {

// ---------------------------------------------------------------- Ogg Opus writer

static uint32_t g_crc[256];

static void crcInit() {
    if (g_crc[1]) return;
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t r = i << 24;
        for (int k = 0; k < 8; k++) r = (r & 0x80000000u) ? (r << 1) ^ 0x04C11DB7u : r << 1;
        g_crc[i] = r;
    }
}

struct OggWriter {
    FILE* f = nullptr;
    uint32_t serial = 0x56334453, seq = 0;
    void page(const uint8_t* data, size_t len, uint64_t granule, int flags) {
        // one packet per page (lacing values: 255s then the rest); packets < 64 KB
        std::vector<uint8_t> h(27);
        memcpy(h.data(), "OggS", 4);
        h[4] = 0;
        h[5] = (uint8_t)flags;
        for (int i = 0; i < 8; i++) h[6 + i] = (uint8_t)(granule >> (8 * i));
        for (int i = 0; i < 4; i++) h[14 + i] = (uint8_t)(serial >> (8 * i));
        for (int i = 0; i < 4; i++) h[18 + i] = (uint8_t)(seq >> (8 * i));
        seq++;
        size_t n = len;
        std::vector<uint8_t> lace;
        while (n >= 255) lace.push_back(255), n -= 255;
        lace.push_back((uint8_t)n);
        h[26] = (uint8_t)lace.size();
        h.insert(h.end(), lace.begin(), lace.end());
        uint32_t crc = 0;
        for (uint8_t b : h) crc = (crc << 8) ^ g_crc[((crc >> 24) & 0xFF) ^ b];
        for (size_t i = 0; i < len; i++) crc = (crc << 8) ^ g_crc[((crc >> 24) & 0xFF) ^ data[i]];
        for (int i = 0; i < 4; i++) h[22 + i] = (uint8_t)(crc >> (8 * i));
        fwrite(h.data(), 1, h.size(), f);
        fwrite(data, 1, len, f);
    }
};

// Samples (48 kHz) in an Opus packet, from its TOC byte (RFC 6716 3.1).
static int opusSamples(const uint8_t* d, size_t n) {
    if (n < 1) return 0;
    int c = d[0] >> 3;
    int per;  // samples per frame at 48 kHz
    if (c < 12) per = (int[]){480, 960, 1920, 2880}[c & 3];
    else if (c < 16) per = (c & 1) ? 960 : 480;
    else per = (int[]){120, 240, 480, 960}[c & 3];
    int code = d[0] & 3, frames = code == 0 ? 1 : code < 3 ? 2 : (n > 1 ? (d[1] & 0x3F) : 0);
    return per * frames;
}

// ---------------------------------------------------------------- WAV writer (Vorbis)

struct WavWriter {
    FILE* f = nullptr;
    uint32_t bytes = 0;
    int rate = 0, ch = 0;
    void begin(int r, int c) {
        rate = r, ch = c;
        uint8_t h[44] = {0};
        fwrite(h, 1, 44, f);
    }
    void end() {
        auto w32 = [&](uint32_t v) { for (int i = 0; i < 4; i++) fputc((v >> (8 * i)) & 0xFF, f); };
        auto w16 = [&](uint16_t v) { fputc(v & 0xFF, f), fputc(v >> 8, f); };
        fseek(f, 0, SEEK_SET);
        fwrite("RIFF", 1, 4, f), w32(36 + bytes), fwrite("WAVEfmt ", 1, 8, f), w32(16), w16(1), w16((uint16_t)ch);
        w32((uint32_t)rate), w32((uint32_t)rate * ch * 2), w16((uint16_t)(ch * 2)), w16(16);
        fwrite("data", 1, 4, f), w32(bytes);
    }
};

// ---------------------------------------------------------------- picture scaling

// Area-average downscale of one 8-bit plane.
static void scalePlane(const uint8_t* src, int sw, int sh, int ss, uint8_t* dst, int dw, int dh) {
    std::vector<int> x0(dw + 1);
    for (int x = 0; x <= dw; x++) x0[x] = (int)((int64_t)x * sw / dw);
    for (int y = 0; y < dh; y++) {
        int ya = (int)((int64_t)y * sh / dh), yb = std::max(ya + 1, (int)((int64_t)(y + 1) * sh / dh));
        for (int x = 0; x < dw; x++) {
            int xa = x0[x], xb = std::max(xa + 1, x0[x + 1]);
            uint32_t sum = 0;
            for (int yy = ya; yy < yb; yy++) {
                const uint8_t* r = src + yy * ss;
                for (int xx = xa; xx < xb; xx++) sum += r[xx];
            }
            dst[y * dw + x] = (uint8_t)(sum / ((yb - ya) * (xb - xa)));
        }
    }
}

struct Yuv {
    int w = 0, h = 0;
    std::vector<uint8_t> y, u, v;
    void scaleFrom(const vpx_image_t* img, int dw, int dh) {
        w = dw, h = dh;
        int cw = (dw + 1) / 2, ch = (dh + 1) / 2;
        y.resize((size_t)dw * dh), u.resize((size_t)cw * ch), v.resize((size_t)cw * ch);
        int sw = (int)img->d_w, sh = (int)img->d_h;
        scalePlane(img->planes[0], sw, sh, img->stride[0], y.data(), dw, dh);
        scalePlane(img->planes[1], (sw + 1) / 2, (sh + 1) / 2, img->stride[1], u.data(), cw, ch);
        scalePlane(img->planes[2], (sw + 1) / 2, (sh + 1) / 2, img->stride[2], v.data(), cw, ch);
    }
    Image toRgba() const {
        Image im;
        im.w = w, im.h = h;
        im.rgba.resize((size_t)w * h * 4);
        int cw = (w + 1) / 2;
        for (int j = 0; j < h; j++)
            for (int i = 0; i < w; i++) {
                int Y = ((y[j * w + i] - 16) * 76309) >> 16;
                int cb = u[(j / 2) * cw + i / 2] - 128, cr = v[(j / 2) * cw + i / 2] - 128;
                int r = Y + ((cr * 104597) >> 16), g = Y - ((cb * 25674 + cr * 53278) >> 16), b = Y + ((cb * 132201) >> 16);
                uint8_t* p = &im.rgba[((size_t)j * w + i) * 4];
                p[0] = (uint8_t)std::min(255, std::max(0, r));
                p[1] = (uint8_t)std::min(255, std::max(0, g));
                p[2] = (uint8_t)std::min(255, std::max(0, b));
                p[3] = 255;
            }
        return im;
    }
};

static void fitSize(int sw, int sh, int maxW, int maxH, int& dw, int& dh) {
    double s = std::min(1.0, std::min(maxW / (double)sw, maxH / (double)sh));
    dw = std::max(16, (int)(sw * s) & ~1);
    dh = std::max(16, (int)(sh * s) & ~1);
}

// ---------------------------------------------------------------- main

bool transcodeWebm(std::unique_ptr<Stream> in, const std::string& outBase, VideoMode mode, int maxW, int maxH,
                   TranscodeProgressFn progress, void* user, std::string& err) {
    WebmReader r;
    if (!r.open(std::move(in))) {
        err = "not a WebM file";
        return false;
    }
    const WebmTrack* vt = r.track(1);
    const WebmTrack* at = r.track(2);
    if (vt && vt->codec != "V_VP9" && vt->codec != "V_VP8") {
        err = "video codec " + vt->codec + " not supported";
        vt = nullptr;
    }
    if (at && at->codec != "A_OPUS" && at->codec != "A_VORBIS") at = nullptr;
    if (!vt && !at) {
        if (err.empty()) err = "no usable track";
        return false;
    }
    double dur = r.durationSec();

    // audio output
    crcInit();
    OggWriter ogg;
    WavWriter wav;
    uint64_t granule = 0;
    vorbis_info vi;
    vorbis_comment vc;
    vorbis_dsp_state vd;
    vorbis_block vb;
    bool vorbisOk = false;
    if (at && at->codec == "A_OPUS" && at->codecPrivate.size() >= 19) {
        ogg.f = fopen((outBase + ".opus").c_str(), "wb");
        if (ogg.f) {
            ogg.page(at->codecPrivate.data(), at->codecPrivate.size(), 0, 2);
            static const uint8_t tags[] = {'O', 'p', 'u', 's', 'T', 'a', 'g', 's', 5, 0, 0, 0, 'V', 'N', '3', 'D', 'S', 0, 0, 0, 0};
            ogg.page(tags, sizeof tags, 0, 0);
        }
    } else if (at && at->codec == "A_VORBIS" && at->codecPrivate.size() > 3) {
        // CodecPrivate: Xiph-laced identification, comment and setup headers
        const std::vector<uint8_t>& cp = at->codecPrivate;
        size_t pos = 1;
        size_t sz[3] = {0, 0, 0};
        for (int i = 0; i < 2; i++) {
            while (pos < cp.size() && cp[pos] == 255) sz[i] += 255, pos++;
            if (pos < cp.size()) sz[i] += cp[pos++];
        }
        sz[2] = cp.size() >= pos + sz[0] + sz[1] ? cp.size() - pos - sz[0] - sz[1] : 0;
        vorbis_info_init(&vi);
        vorbis_comment_init(&vc);
        bool ok = sz[2] > 0;
        for (int i = 0; i < 3 && ok; i++) {
            ogg_packet op;
            memset(&op, 0, sizeof op);
            op.packet = (unsigned char*)&cp[pos];
            op.bytes = (long)sz[i];
            op.b_o_s = i == 0;
            op.packetno = i;
            ok = vorbis_synthesis_headerin(&vi, &vc, &op) == 0;
            pos += sz[i];
        }
        if (ok && vorbis_synthesis_init(&vd, &vi) == 0) {
            vorbis_block_init(&vd, &vb);
            wav.f = fopen((outBase + ".wav").c_str(), "wb");
            if (wav.f) {
                wav.begin((int)vi.rate, std::min(2, vi.channels));
                vorbisOk = true;
            }
        }
    }

    // video
    vpx_codec_ctx_t codec;
    bool codecOk = false;
    FILE* m1v = nullptr;
    std::string stills;
    int stillN = 0, outFrames = 0;
    const int fps = 24;
    int dw = 0, dh = 0;
    Yuv cur;
    if (vt) {
        vpx_codec_dec_cfg_t cfg;
        memset(&cfg, 0, sizeof cfg);
        cfg.threads = 1;
        codecOk = vpx_codec_dec_init(&codec, vt->codec == "V_VP8" ? vpx_codec_vp8_dx() : vpx_codec_vp9_dx(), &cfg, 0) ==
                  VPX_CODEC_OK;
        // The picture is scaled down a lot afterwards, so the deblocking filter is not worth
        // its time (a large part of VP9 decoding).
        if (codecOk && vt->codec == "V_VP9") vpx_codec_control(&codec, VP9_SET_SKIP_LOOP_FILTER, 1);
        if (codecOk && mode == VIDEO_FULL) {
            m1v = fopen((outBase + ".m1v").c_str(), "wb");
            if (!m1v) err = "cannot write " + outBase + ".m1v";
        }
    }

    bool cancelled = false;
    WebmFrame f;
    float lastProg = -1;
    while (r.next(f)) {
        double t = f.timeNs / 1e9;
        if (progress && dur > 0) {
            float p = (float)std::min(1.0, t / dur);
            if (p - lastProg >= 0.01f || p >= 1.0f) {
                lastProg = p;
                if (!progress(user, p)) {
                    cancelled = true;
                    break;
                }
            }
        }
        if (at && f.track == at->number) {
            if (ogg.f) {
                granule += (uint64_t)opusSamples(f.data.data(), f.data.size());
                ogg.page(f.data.data(), f.data.size(), granule, 0);
            } else if (vorbisOk) {
                ogg_packet op;
                memset(&op, 0, sizeof op);
                op.packet = f.data.data();
                op.bytes = (long)f.data.size();
                if (vorbis_synthesis(&vb, &op) == 0) vorbis_synthesis_blockin(&vd, &vb);
                ogg_int32_t** pcm;
                int n;
                std::vector<int16_t> out;
                while ((n = vorbis_synthesis_pcmout(&vd, &pcm)) > 0) {
                    out.resize((size_t)n * wav.ch);
                    for (int i = 0; i < n; i++)
                        for (int c = 0; c < wav.ch; c++) {
                            int v = pcm[c][i] >> 9;
                            out[(size_t)i * wav.ch + c] = (int16_t)std::max(-32768, std::min(32767, v));
                        }
                    fwrite(out.data(), 2, out.size(), wav.f);
                    wav.bytes += (uint32_t)(out.size() * 2);
                    vorbis_synthesis_read(&vd, n);
                }
            }
            continue;
        }
        if (!vt || !codecOk || f.track != vt->number) continue;
        if (mode == VIDEO_STILLS && !f.key) continue;  // only key frames decode on their own
        if (vpx_codec_decode(&codec, f.data.data(), (unsigned)f.data.size(), nullptr, 0) != VPX_CODEC_OK) continue;
        vpx_codec_iter_t it = nullptr;
        vpx_image_t* img;
        while ((img = vpx_codec_get_frame(&codec, &it)) != nullptr) {
            if (img->fmt != VPX_IMG_FMT_I420 && img->fmt != VPX_IMG_FMT_YV12) continue;
            if (!dw) fitSize((int)img->d_w, (int)img->d_h, maxW, maxH, dw, dh);
            if (mode == VIDEO_STILLS) {
                cur.scaleFrom(img, dw, dh);
                std::vector<uint8_t> jpg;
                char name[32];
                snprintf(name, sizeof name, "_%03d.jpg", ++stillN);
                if (encodeJpeg(cur.toRgba(), 85, jpg)) {
                    FILE* o = fopen((outBase + name).c_str(), "wb");
                    if (o) {
                        fwrite(jpg.data(), 1, jpg.size(), o);
                        fclose(o);
                        stills += std::to_string(stillN == 1 ? 0 : (int)(t * 1000)) + " " + baseName(outBase) + name + "\n";
                    }
                }
            } else if (m1v) {
                // emit the output frames (24 fps) this source frame covers
                bool scaled = false;
                while (outFrames <= (int)(t * fps + 0.5)) {
                    if (!scaled) cur.scaleFrom(img, dw, dh), scaled = true;
                    jo_write_mpeg_yuv(m1v, cur.y.data(), dw, cur.u.data(), cur.v.data(), (dw + 1) / 2, dw, dh, fps);
                    outFrames++;
                }
            }
        }
    }
    // the last frame stays up to the end of the clip
    if (m1v && dw && !cancelled)
        while (outFrames < (int)(dur * fps)) {
            jo_write_mpeg_yuv(m1v, cur.y.data(), dw, cur.u.data(), cur.v.data(), (dw + 1) / 2, dw, dh, fps);
            outFrames++;
        }
    if (m1v) {
        fwrite("\x00\x00\x01\xb7", 4, 1, m1v);  // sequence end
        fclose(m1v);
    }
    if (codecOk) vpx_codec_destroy(&codec);
    if (ogg.f) fclose(ogg.f);
    if (vorbisOk) {
        wav.end();
        fclose(wav.f);
        vorbis_block_clear(&vb);
        vorbis_dsp_clear(&vd);
    }
    if (at && at->codec == "A_VORBIS") {
        vorbis_comment_clear(&vc);
        vorbis_info_clear(&vi);
    }
    if (mode == VIDEO_STILLS && !stills.empty()) {
        FILE* o = fopen((outBase + ".stills").c_str(), "wb");
        if (o) {
            fwrite(stills.data(), 1, stills.size(), o);
            fclose(o);
        }
    }
    if (cancelled) {
        err = "cancelled";
        return false;
    }
    return true;
}

}  // namespace vn
