// rpy2vnds: converts a Ren'Py game into a VNDS novel folder that VN3DS can play.
//   rpy2vnds [--video full|stills|none] <ren'py game folder> <output folder>
//   rpy2vnds --list <archive.rpa>          list the files in an archive
//   rpy2vnds --dump <script.rpyc> [n]      print the first n top-level statements
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "../../source/core/renpy_archive.h"
#include "../../source/core/renpy_convert.h"
#include "../../source/core/util.h"
#include "../../source/core/vfs.h"
#include "../../source/core/video_transcode.h"

using namespace vn;

static void dump(const py::Pickle& pk, int v, int depth, int maxDepth) {
    const py::Value& x = pk.at(v);
    std::string pad(depth * 2, ' ');
    switch (x.kind) {
        case py::NONE: printf("None"); return;
        case py::BOOL: printf(x.i ? "True" : "False"); return;
        case py::INT: printf("%lld", (long long)x.i); return;
        case py::FLOAT: printf("%g", x.f); return;
        case py::STR: printf("'%s'", x.s.substr(0, 120).c_str()); return;
        case py::BYTES: printf("b'%s'", x.s.substr(0, 60).c_str()); return;
        case py::CLASS: printf("<class %s>", x.s.c_str()); return;
        default: break;
    }
    if (depth >= maxDepth) {
        printf("...");
        return;
    }
    if (x.kind == py::OBJECT) {
        printf("%s(", pk.shortName(v).c_str());
        for (size_t i = 0; i < x.items.size(); i++) {
            if (i) printf(", ");
            dump(pk, x.items[i], depth + 1, maxDepth);
        }
        printf(")");
        if (x.state >= 0 && pk.kind(x.state) == py::DICT) {
            const auto& it = pk.at(x.state).items;
            printf(" {");
            for (size_t i = 0; i + 1 < it.size(); i += 2) {
                std::string k = pk.str(it[i]);
                if (k == "filename" || (k == "name" && pk.kind(it[i + 1]) == py::TUPLE) || k == "next" ||
                    k == "statement_start")
                    continue;
                printf("\n%s  %s: ", pad.c_str(), k.c_str());
                dump(pk, it[i + 1], depth + 1, maxDepth);
            }
            printf("}");
        } else if (x.state >= 0) {
            printf(" state=");
            dump(pk, x.state, depth + 1, maxDepth);
        }
        return;
    }
    const char* br = x.kind == py::TUPLE ? "()" : x.kind == py::LIST ? "[]" : "{}";
    printf("%c", br[0]);
    for (size_t i = 0; i < x.items.size(); i++) {
        if (i) printf(x.kind == py::DICT && (i & 1) ? ": " : ", ");
        if (x.kind != py::DICT || !(i & 1)) printf("\n%s  ", pad.c_str());
        dump(pk, x.items[i], depth + 1, maxDepth);
    }
    printf("%c", br[1]);
}

// ---- videos: transcoded with ffmpeg into what VN3DS plays (see source/core/video.h)

static std::string q(const std::string& s) {
#ifdef _WIN32
    return "\"" + s + "\"";
#else
    std::string o = "'";
    for (char c : s) o += c == '\'' ? std::string("'\\''") : std::string(1, c);
    return o + "'";
#endif
}

static std::string run(const std::string& cmd) {
    std::string out;
    FILE* p = popen(cmd.c_str(), "r");
    if (!p) return out;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, p)) > 0) out.append(buf, n);
    pclose(p);
    return out;
}

static bool haveFfmpeg() { return run("ffmpeg -version 2>&1").find("ffmpeg version") != std::string::npos; }

static const char* kFit = "scale=w=400:h=240:force_original_aspect_ratio=decrease:flags=area,"
                          "scale=trunc(iw/2)*2:trunc(ih/2)*2";

// MPEG-1 video (24 fps, I-frames only so a slow console can skip frames and keep up with
// the sound) + the audio track. Next to a video the
// sound is plain 16-bit WAV (decoding Opus while the video decodes makes it stutter on an
// Old 3DS); a sound-only clip keeps Opus / Vorbis, re-encoded to Vorbis otherwise.
static bool extractAudio(const std::string& src, const std::string& base, bool pcm) {
    std::string acodec = trim(run("ffprobe -v error -select_streams a:0 -show_entries stream=codec_name -of csv=p=0 " + q(src)));
    if (acodec.empty()) return false;
    if (pcm) run("ffmpeg -y -v error -i " + q(src) + " -vn -ac 2 -c:a pcm_s16le " + q(base + ".wav") + " 2>&1");
    else if (acodec == "opus") run("ffmpeg -y -v error -i " + q(src) + " -vn -c:a copy " + q(base + ".opus") + " 2>&1");
    else if (acodec == "vorbis") run("ffmpeg -y -v error -i " + q(src) + " -vn -c:a copy " + q(base + ".ogg") + " 2>&1");
    else run("ffmpeg -y -v error -i " + q(src) + " -vn -c:a libvorbis -q:a 3 " + q(base + ".ogg") + " 2>&1");
    return fileExists(base + ".wav") || fileExists(base + ".opus") || fileExists(base + ".ogg");
}

static bool hasVideo(const std::string& src) {
    return !trim(run("ffprobe -v error -select_streams v:0 -show_entries stream=codec_name -of csv=p=0 " + q(src))).empty();
}

static bool transcodeFull(const std::string& src, const std::string& base) {
    if (!hasVideo(src)) return extractAudio(src, base, false);  // sound only: VN3DS shows black
    std::string cmd = "ffmpeg -y -v error -i " + q(src) + " -an -vf \"" + kFit +
                      "\" -r 24 -c:v mpeg1video -g 1 -q:v 7 -f mpeg1video " + q(base + ".m1v") + " 2>&1";
    std::string err = run(cmd);
    if (!fileExists(base + ".m1v")) {
        fprintf(stderr, "ffmpeg failed for %s: %s\n", src.c_str(), err.c_str());
        return false;
    }
    extractAudio(src, base, true);
    return true;
}

// Key frames only, as JPEG pictures with their start times, plus the audio.
static bool transcodeStills(const std::string& src, const std::string& base) {
    if (!hasVideo(src)) return extractAudio(src, base, false);
    std::string times = run("ffprobe -v error -select_streams v:0 -show_entries packet=pts_time,flags -of csv=p=0 " + q(src));
    std::vector<int> ms;
    for (auto& l : split(times, '\n'))
        if (l.find(",K") != std::string::npos) ms.push_back((int)(atof(l.c_str()) * 1000));
    std::string stem = baseName(base);
    run("ffmpeg -y -v error -i " + q(src) + " -an -vf \"select='eq(pict_type,I)'," + kFit + "\" -vsync vfr -q:v 3 " +
        q(base + "_%03d.jpg") + " 2>&1");
    std::string list;
    for (size_t i = 0; i < ms.size(); i++) {
        char name[64];
        snprintf(name, sizeof name, "_%03d.jpg", (int)i + 1);
        if (!fileExists(base + name)) break;
        list += std::to_string(i == 0 ? 0 : ms[i]) + " " + stem + name + "\n";
    }
    if (list.empty()) return false;
    FILE* f = fopen((base + ".stills").c_str(), "wb");
    if (!f) return false;
    fwrite(list.data(), 1, list.size(), f);
    fclose(f);
    extractAudio(src, base, true);
    return true;
}

static bool progress(void*, const char* stage, int done, int total) {
    static std::string last;
    if (last != stage) {
        if (!last.empty()) fprintf(stderr, "\n");
        last = stage;
    }
    fprintf(stderr, "\r%-20s %d/%d", stage, done, total);
    return true;
}

int main(int argc, char** argv) {
    if (argc >= 3 && !strcmp(argv[1], "--list")) {
        RpaArchive a;
        std::string err;
        if (!a.open(argv[2], &err)) {
            fprintf(stderr, "%s\n", err.c_str());
            return 1;
        }
        for (auto& e : a.entries())
            printf("%10llu  %s%s\n", (unsigned long long)e.length, e.name.c_str(), e.prefix.empty() ? "" : " (prefix)");
        return 0;
    }
    if (argc >= 3 && !strcmp(argv[1], "--dump")) {
        std::vector<uint8_t> d;
        if (!readWholeFile(argv[2], d)) return 1;
        py::Pickle pk;
        std::string err;
        int slot = -1;
        if (!loadRpyc(d, pk, &err, &slot)) {
            fprintf(stderr, "%s\n", err.c_str());
            return 1;
        }
        int n = argc > 3 ? atoi(argv[3]) : 1000000;
        int stmts = pk.item(pk.root(), 1);
        printf("slot %d, %zu values, %zu statements\n", slot, pk.size(), pk.len(stmts));
        for (int i = 0; i < n && i < (int)pk.len(stmts); i++) {
            dump(pk, pk.item(stmts, i), 0, 12);
            printf("\n");
        }
        return 0;
    }
    RenpyImportOptions opt;
    std::vector<char*> pos;
    std::string videoMode = "full";
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--full-size")) opt.maxWidth = opt.maxHeight = 0;
        else if (!strcmp(argv[i], "--video") && i + 1 < argc) videoMode = argv[++i];
        else if (!strcmp(argv[i], "--size") && i + 1 < argc && sscanf(argv[i + 1], "%dx%d", &opt.maxWidth, &opt.maxHeight) == 2) i++;
        else pos.push_back(argv[i]);
    }
    if (pos.size() != 2) {
        fprintf(stderr, "usage: rpy2vnds [--size WxH | --full-size] [--video full|stills|none|native|native-stills]\n"
                        "                <renpy game folder> <output folder>\n"
                        "       (pictures are scaled to fit 400x240 by default; videos need ffmpeg,\n"
                        "        except native: the built-in WebM converter that also runs on the 3DS)\n"
                        "       rpy2vnds --list <archive.rpa>\n"
                        "       rpy2vnds --dump <script.rpyc> [n]\n");
        return 2;
    }
    bool native = videoMode == "native" || videoMode == "native-stills";
    if (videoMode != "none" && !native && !haveFfmpeg()) {
        fprintf(stderr, "note: ffmpeg not found, videos are skipped\n");
        videoMode = "none";
    }
    opt.videos = videoMode != "none";
    RenpyImportStats st;
    bool ok = importRenpy(pos[0], pos[1], st, opt, progress, nullptr);
    fprintf(stderr, "\n");
    if (!ok) {
        fprintf(stderr, "error: %s\n", st.error.c_str());
        return 1;
    }
    int videosOk = 0;
    for (size_t i = 0; i < st.videos.size(); i++) {
        progress(nullptr, "videos", (int)i, (int)st.videos.size());
        std::string src = joinPath(pos[1], st.videos[i]);
        std::string base = stripExt(src);
        bool ok;
        if (native) {
            std::string err;
            ok = transcodeWebm(FileStream::open(src), base, videoMode == "native" ? VIDEO_FULL : VIDEO_STILLS, 400, 240,
                               nullptr, nullptr, err);
            if (!ok) fprintf(stderr, "%s: %s\n", src.c_str(), err.c_str());
        } else {
            ok = videoMode == "stills" ? transcodeStills(src, base) : transcodeFull(src, base);
        }
        if (ok) videosOk++;
        remove(src.c_str());
    }
    if (!st.videos.empty()) fprintf(stderr, "\n%d of %zu videos converted (%s)\n", videosOk, st.videos.size(), videoMode.c_str());
    printf("'%s' %dx%d: %d scripts -> %d .scr, %d labels, %d lines, %d menus, %d images, %d sounds, %d skipped\n",
           st.title.c_str(), st.width, st.height, st.scripts, st.scrFiles, st.labels, st.says, st.menus, st.images,
           st.sounds, st.unsupported);
    printf("details: %s/renpy_import.txt\n", pos[1]);
    return 0;
}
