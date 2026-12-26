#include "importer.h"

#include <3ds.h>

#include <cstdio>
#include <vector>

#include "../core/renpy_convert.h"
#include "../core/util.h"
#include "../core/vfs.h"
#include "../core/video_transcode.h"
#include "config.h"

namespace importer {

static const char* PARTIAL = "import.partial";

static std::string parentOf(const std::string& p) {
    size_t s = p.find_last_of('/');
    return s == std::string::npos ? std::string() : p.substr(0, s);
}

std::string outputFor(const std::string& renpyPath) {
    std::string p = renpyPath;
    while (p.size() > 1 && p.back() == '/') p.pop_back();
    // next to the game, in the novels folder itself so the library lists it (a game found
    // one level deeper, e.g. novels/Archive/Game/, is converted into novels/Game (VN3DS))
    std::string parent = parentOf(p), out = p + " (VN3DS)";
    bool inRoot = false;
    for (auto& r : g_config.allNovelDirs())
        if (vn::normPath(r) == vn::normPath(parent)) inRoot = true;
    if (!inRoot && !parentOf(parent).empty()) out = vn::joinPath(parentOf(parent), vn::baseName(p) + " (VN3DS)");
    return out;
}

bool isImported(const std::string& renpyPath) {
    std::string out = outputFor(renpyPath);
    return vn::dirExists(out) && !vn::fileExists(vn::joinPath(out, PARTIAL)) &&
           vn::fileExists(vn::joinPath(out, "script/main.scr"));
}

namespace {

struct Progress {
    ui::App* app = nullptr;
    std::string title, stage, detail;
    float frac = 0;         // 0..1 of the current phase
    u64 start = 0, phaseStart = 0, lastDraw = 0;
    bool cancelled = false;
    bool showEta = false;
};

std::string clock(u64 ms) {
    char b[32];
    unsigned s = (unsigned)(ms / 1000);
    if (s >= 3600) snprintf(b, sizeof b, "%u:%02u:%02u", s / 3600, s / 60 % 60, s % 60);
    else snprintf(b, sizeof b, "%u:%02u", s / 60, s % 60);
    return b;
}

void draw(Progress& p) {
    ui::App& app = *p.app;
    C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
    gfx::collectGarbage();
    C2D_TargetClear(app.top, ui::BG);
    C2D_SceneBegin(app.top);
    ui::textCentered(app, "Ren'Py import", gfx::TOP_W / 2, 20, ui::ACCENT, 18);
    ui::textCentered(app, ui::ellipsize(app, p.title, 380), gfx::TOP_W / 2, 50, ui::TEXT, 16);
    ui::textCentered(app, p.stage, gfx::TOP_W / 2, 100, ui::TEXT, 14);
    ui::textCentered(app, ui::ellipsize(app, p.detail, 380), gfx::TOP_W / 2, 120, ui::TEXT_DIM, 12);
    float bw = 320, bx = (gfx::TOP_W - bw) / 2, by = 146;
    gfx::drawRect(bx, by, bw, 14, ui::PANEL);
    gfx::drawRect(bx, by, bw * std::min(1.0f, std::max(0.0f, p.frac)), 14, ui::ACCENT);
    u64 now = osGetTime();
    std::string t = "Elapsed " + clock(now - p.start);
    if (p.showEta && p.frac > 0.02f) t += "    left ~" + clock((u64)((now - p.phaseStart) * (1 - p.frac) / p.frac));
    ui::textCentered(app, t, gfx::TOP_W / 2, 168, ui::TEXT_DIM, 12);
    C2D_TargetClear(app.bottom, ui::BG);
    C2D_SceneBegin(app.bottom);
    ui::textCentered(app, "Converting once; the result is kept", gfx::BOT_W / 2, 80, ui::TEXT_DIM, 12);
    ui::textCentered(app, "on the SD card next to the game.", gfx::BOT_W / 2, 96, ui::TEXT_DIM, 12);
    ui::hint(app, "B: cancel");
    C3D_FrameEnd(0);
    p.lastDraw = now;
}

// Called often from the converters: polls B / HOME and redraws ~15 times a second.
bool tick(Progress& p) {
    if (!aptMainLoop()) {
        p.app->quit = true;
        p.cancelled = true;
    }
    hidScanInput();
    if (hidKeysDown() & KEY_B) p.cancelled = true;
    if (!p.cancelled && osGetTime() - p.lastDraw >= 66) draw(p);
    return !p.cancelled;
}

bool importProgress(void* user, const char* stage, int done, int total) {
    Progress& p = *(Progress*)user;
    p.stage = std::string("Converting: ") + stage;
    p.detail = total > 0 ? std::to_string(done) + " / " + std::to_string(total) : "";
    p.frac = total > 0 ? done / (float)total : 0;
    return tick(p);
}

struct VideoProgress {
    Progress* p;
    int index, count;
};

bool videoProgress(void* user, float f) {
    VideoProgress& v = *(VideoProgress*)user;
    v.p->frac = (v.index + f) / v.count;
    return tick(*v.p);
}

// Asks how to convert the videos. Returns VIDEO_FULL / VIDEO_STILLS / VIDEO_SKIP, or -1 on B.
int askVideoMode(ui::App& app, size_t count) {
    ui::Menu m;
    m.items = {"Full video (much slower)", "Still frames (fast)", "No video"};
    m.sel = 0;
    ui::Input in;
    while (aptMainLoop()) {
        hidScanInput();
        in.down = hidKeysDown();
        in.held = hidKeysHeld();
        touchPosition tp;
        hidTouchRead(&tp);
        in.touchDown = in.down & KEY_TOUCH;
        in.touchHeld = in.held & KEY_TOUCH;
        in.touchUp = hidKeysUp() & KEY_TOUCH;
        if (in.touchDown) in.lastX = tp.px, in.lastY = tp.py;
        in.tapped = in.touchUp;
        int r = m.update(in, 20, 40, gfx::BOT_W - 40, 40);
        if (r == 0) return vn::VIDEO_FULL;
        if (r == 1) return vn::VIDEO_STILLS;
        if (r == 2) return vn::VIDEO_SKIP;
        if (r == -2) return -1;
        C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
        gfx::collectGarbage();
        C2D_TargetClear(app.top, ui::BG);
        C2D_SceneBegin(app.top);
        ui::textCentered(app, "This game has " + std::to_string(count) + (count == 1 ? " video." : " videos."),
                         gfx::TOP_W / 2, 30, ui::TEXT, 16);
        float y = 70;
        for (auto& l : {"Full: the videos play as videos (24 fps). Converting", "takes a long time on the console: minutes",
                        "for every few seconds of HD video on an Old 3DS.", "",
                        "Still frames: a few pictures per video, with sound.", "Takes seconds.", "",
                        "No video: skipped (their sound still plays)."}) {
            ui::textCentered(app, l, gfx::TOP_W / 2, y, ui::TEXT_DIM, 12);
            y += 16;
        }
        C2D_TargetClear(app.bottom, ui::BG);
        C2D_SceneBegin(app.bottom);
        ui::textCentered(app, "Convert videos?", gfx::BOT_W / 2, 10, ui::TEXT, 14);
        m.draw(app, 20, 40, gfx::BOT_W - 40, 40);
        ui::hint(app, "A: choose   B: cancel import");
        C3D_FrameEnd(0);
    }
    app.quit = true;
    return -1;
}

}  // namespace

bool run(ui::App& app, const std::string& renpyPath, const std::string& title, std::string& message) {
    std::string out = outputFor(renpyPath);
    vn::makeDirs(out);
    vn::writeWholeFile(vn::joinPath(out, PARTIAL), "", 0);

    Progress p;
    p.app = &app;
    p.title = title;
    p.start = p.phaseStart = osGetTime();
    p.stage = "Reading the game…";
    draw(p);

    vn::RenpyImportOptions opt;
    opt.videos = true;
    vn::RenpyImportStats st;
    aptSetSleepAllowed(false);  // a long conversion should not stop when the lid closes
    bool ok = vn::importRenpy(renpyPath, out, st, opt, importProgress, &p);
    if (!ok) {
        aptSetSleepAllowed(true);
        message = p.cancelled ? "Import cancelled" : "Import failed: " + st.error;
        return false;
    }

    int videosOk = 0;
    if (!st.videos.empty()) {
        int mode = askVideoMode(app, st.videos.size());
        if (mode < 0) {
            aptSetSleepAllowed(true);
            message = "Import cancelled";
            return false;
        }
        p.phaseStart = osGetTime();
        p.showEta = true;
        for (size_t i = 0; i < st.videos.size(); i++) {
            std::string src = vn::joinPath(out, st.videos[i]);
            if (mode != vn::VIDEO_SKIP) {
                p.stage = std::string(mode == vn::VIDEO_FULL ? "Converting videos" : "Taking still frames") + " (" +
                          std::to_string(i + 1) + " / " + std::to_string(st.videos.size()) + ")";
                p.detail = vn::baseName(src);
                VideoProgress vp{&p, (int)i, (int)st.videos.size()};
                std::string err;
                if (vn::transcodeWebm(vn::FileStream::open(src), vn::stripExt(src), (vn::VideoMode)mode, 400, 240,
                                      videoProgress, &vp, err))
                    videosOk++;
                else if (p.cancelled) break;
                else vn::logf(vn::LOG_WARN, "video %s: %s", src.c_str(), err.c_str());
            }
            remove(src.c_str());
        }
        if (p.cancelled) {
            aptSetSleepAllowed(true);
            message = "Import cancelled";
            return false;
        }
    }
    aptSetSleepAllowed(true);
    remove(vn::joinPath(out, PARTIAL).c_str());
    message = "Imported: " + std::to_string(st.says) + " lines, " + std::to_string(st.images) + " images";
    if (!st.videos.empty()) message += ", " + std::to_string(videosOk) + "/" + std::to_string(st.videos.size()) + " videos";
    if (st.unsupported) message += " (" + std::to_string(st.unsupported) + " parts skipped, see renpy_import.txt)";
    vn::logf(vn::LOG_INFO, "%s -> %s: %s (%.0f s)", renpyPath.c_str(), out.c_str(), message.c_str(),
             (osGetTime() - p.start) / 1000.0);
    return true;
}

}  // namespace importer
