#include "video.h"

#include <cstdlib>
#include <cstring>

#define PL_MPEG_IMPLEMENTATION
#define PLM_NO_STDIO
#include "../third_party/pl_mpeg/pl_mpeg.h"

#include "util.h"

namespace vn {

struct VideoDecoder::Impl {
    std::unique_ptr<Stream> s;
    plm_buffer_t* buf = nullptr;
    plm_video_t* vid = nullptr;
    plm_frame_t* frame = nullptr;
};

static void loadCallback(plm_buffer_t* b, void* user) {
    auto* p = (VideoDecoder::Impl*)user;
    uint8_t chunk[16384];
    size_t n = p->s ? p->s->read(chunk, sizeof chunk) : 0;
    if (n > 0) plm_buffer_write(b, chunk, n);
    else plm_buffer_signal_end(b);
}

VideoDecoder::VideoDecoder() : p_(new Impl) {}

VideoDecoder::~VideoDecoder() {
    if (p_->vid) plm_video_destroy(p_->vid);  // also destroys the buffer
    delete p_;
}

bool VideoDecoder::open(std::unique_ptr<Stream> s) {
    if (!s) return false;
    p_->s = std::move(s);
    p_->buf = plm_buffer_create_with_capacity(64 * 1024);
    plm_buffer_set_load_callback(p_->buf, loadCallback, p_);
    p_->vid = plm_video_create_with_buffer(p_->buf, 1);
    if (!plm_video_has_header(p_->vid)) return false;
    w_ = plm_video_get_width(p_->vid);
    h_ = plm_video_get_height(p_->vid);
    fps_ = plm_video_get_framerate(p_->vid);
    // our streams have no B-frames: return each picture as soon as it is decoded
    plm_video_set_no_delay(p_->vid, 1);
    return w_ > 0 && h_ > 0;
}

bool VideoDecoder::next() {
    if (!p_->vid) return false;
    p_->frame = plm_video_decode(p_->vid);
    if (!p_->frame) return false;
    if (p_->vid->picture_type != PLM_VIDEO_PICTURE_TYPE_INTRA) allIntra_ = false;
    decoded_++;
    time_ = p_->frame->time;
    return true;
}

double VideoDecoder::nextTime() const { return p_->vid ? p_->vid->time : 0; }

bool VideoDecoder::skip() {
    plm_video_t* v = p_->vid;
    if (!v || !canSkip()) return false;  // known to be all I-frames
    if (v->start_code != PLM_START_PICTURE) {
        v->start_code = plm_buffer_find_start_code(v->buffer, PLM_START_PICTURE);
        if (v->start_code == -1) return false;
    }
    // jump to the start of the following picture
    v->start_code = plm_buffer_find_start_code(v->buffer, PLM_START_PICTURE);
    v->frames_decoded++;
    v->time = (double)v->frames_decoded / v->framerate;
    return true;
}

void VideoDecoder::toRgba(uint8_t* dst, int stride) const {
    if (p_->frame) plm_frame_to_rgba(p_->frame, dst, stride);
}

static inline uint32_t morton(uint32_t x, uint32_t y, uint32_t texW) {
    return ((((y >> 3) * (texW >> 3) + (x >> 3)) << 6) +
            ((x & 1) | ((y & 1) << 1) | ((x & 2) << 1) | ((y & 2) << 2) | ((x & 4) << 2) | ((y & 4) << 3)));
}

static inline uint16_t rgb565(int yv, int r, int g, int b) {
    int y = ((yv - 16) * 76309) >> 16;
    int R = y + r, G = y - g, B = y + b;
    R = R < 0 ? 0 : R > 255 ? 255 : R;
    G = G < 0 ? 0 : G > 255 ? 255 : G;
    B = B < 0 ? 0 : B > 255 ? 255 : B;
    return (uint16_t)(((R >> 3) << 11) | ((G >> 2) << 5) | (B >> 3));
}

void VideoDecoder::toRgb565Tiled(uint16_t* dst, int texW) const {
    plm_frame_t* f = p_->frame;
    if (!f) return;
    int cols = (int)f->width >> 1, rows = (int)f->height >> 1;
    int yw = (int)f->y.width, cw = (int)f->cb.width;
    for (int row = 0; row < rows; row++) {
        const uint8_t* Y = f->y.data + row * 2 * yw;
        const uint8_t* Cb = f->cb.data + row * cw;
        const uint8_t* Cr = f->cr.data + row * cw;
        for (int col = 0; col < cols; col++) {
            int cr = Cr[col] - 128, cb = Cb[col] - 128;
            int r = (cr * 104597) >> 16, g = (cb * 25674 + cr * 53278) >> 16, b = (cb * 132201) >> 16;
            // a 2x2 block at even x, y is 4 consecutive texels in Morton order
            uint16_t* d = dst + morton((uint32_t)col * 2, (uint32_t)row * 2, (uint32_t)texW);
            d[0] = rgb565(Y[col * 2], r, g, b);
            d[1] = rgb565(Y[col * 2 + 1], r, g, b);
            d[2] = rgb565(Y[yw + col * 2], r, g, b);
            d[3] = rgb565(Y[yw + col * 2 + 1], r, g, b);
        }
    }
}

const uint8_t* VideoDecoder::plane(int i, int& stride) const {
    if (!p_->frame) return nullptr;
    const plm_plane_t& pl = i == 0 ? p_->frame->y : i == 1 ? p_->frame->cb : p_->frame->cr;
    stride = (int)pl.width;
    return pl.data;
}

std::vector<Still> parseStills(const std::string& text) {
    std::vector<Still> out;
    for (auto& l : split(text, '\n')) {
        std::string t = trim(l);
        if (t.empty() || t[0] == '#') continue;
        size_t sp = t.find(' ');
        if (sp == std::string::npos) continue;
        out.push_back(Still{atoi(t.c_str()), trim(t.substr(sp + 1))});
    }
    return out;
}

}  // namespace vn
