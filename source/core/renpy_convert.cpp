#include "renpy_convert.h"

#include <zlib.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <set>

#include "image.h"
#include "renpy_archive.h"
#include "renpy_pickle.h"
#include "renpy_rpy.h"
#include "util.h"
#include "vfs.h"

namespace vn {

namespace {

using py::Pickle;

const int kMaxCallDepth = 8;

// ---------------------------------------------------------------- small helpers

std::string strf(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    return buf;
}

bool isIdentStart(char c) { return std::isalpha((unsigned char)c) || c == '_'; }
bool isIdentChar(char c) { return std::isalnum((unsigned char)c) || c == '_'; }

bool isImageExt(const std::string& e) {
    return e == "png" || e == "jpg" || e == "jpeg" || e == "webp" || e == "bmp" || e == "gif" || e == "avif";
}
bool isAudioExt(const std::string& e) {
    return e == "ogg" || e == "opus" || e == "mp3" || e == "wav" || e == "flac" || e == "m4a" || e == "aac";
}

// Lower-case, '/'-separated, only [a-z0-9._/-]: safe as one VNDS script token.
std::string sanitizeName(const std::string& p) {
    std::string o;
    for (char c : toLower(normPath(p))) {
        if (std::isalnum((unsigned char)c) || c == '.' || c == '/' || c == '-' || c == '_') o.push_back(c);
        else o.push_back('_');
    }
    return o;
}

// Ren'Py variable name -> VNDS variable name.
std::string varName(const std::string& n) {
    std::string s = n;
    if (startsWith(s, "store.")) s = s.substr(6);
    if (startsWith(s, "persistent.")) s = "persistent_" + s.substr(11);
    for (auto& c : s)
        if (c == '.') c = '_';
    if (s == "selected" || startsWith(s, "__")) s = "rp" + s;
    return s;
}

// ---------------------------------------------------------------- expression tokens

struct Tok {
    enum T { END, NAME, NUM, STR, OP } t = END;
    std::string s;
};

std::vector<Tok> lex(const std::string& e) {
    std::vector<Tok> out;
    size_t i = 0;
    while (i < e.size()) {
        char c = e[i];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            i++;
            continue;
        }
        Tok t;
        if (isIdentStart(c)) {
            size_t j = i;
            while (j < e.size() && (isIdentChar(e[j]) || e[j] == '.')) j++;
            t.t = Tok::NAME;
            t.s = e.substr(i, j - i);
            // string prefixes: u"", r"", b""
            if (j < e.size() && (e[j] == '"' || e[j] == '\'') && t.s.size() <= 2 &&
                t.s.find_first_not_of("urbURB") == std::string::npos) {
                i = j;
                continue;
            }
            i = j;
        } else if (std::isdigit((unsigned char)c) || (c == '.' && i + 1 < e.size() && std::isdigit((unsigned char)e[i + 1]))) {
            size_t j = i;
            while (j < e.size() && (std::isalnum((unsigned char)e[j]) || e[j] == '.')) j++;
            t.t = Tok::NUM;
            t.s = e.substr(i, j - i);
            i = j;
        } else if (c == '"' || c == '\'') {
            bool triple = e.compare(i, 3, std::string(3, c)) == 0;
            size_t j = i + (triple ? 3 : 1);
            std::string v;
            while (j < e.size()) {
                if (e[j] == '\\' && j + 1 < e.size()) {
                    char n = e[j + 1];
                    v.push_back(n == 'n' ? '\n' : n == 't' ? '\t' : n);
                    j += 2;
                    continue;
                }
                if (triple ? e.compare(j, 3, std::string(3, c)) == 0 : e[j] == c) break;
                v.push_back(e[j++]);
            }
            j += triple ? 3 : 1;
            t.t = Tok::STR;
            t.s = v;
            i = std::min(j, e.size());
        } else {
            static const char* ops[] = {"==", "!=", ">=", "<=", "+=", "-=", "*=", "**", "//", "<", ">", "=", "+", "-",
                                        "*", "/", "%", "(", ")", "[", "]", "{", "}", ",", ":", ";"};
            t.t = Tok::OP;
            t.s = std::string(1, c);
            for (const char* op : ops) {
                size_t n = strlen(op);
                if (e.compare(i, n, op) == 0) {
                    t.s = op;
                    break;
                }
            }
            i += t.s.size();
        }
        out.push_back(t);
    }
    return out;
}

// First string literal in an expression ("" if none). Skips the _() translation marker.
bool firstString(const std::string& e, std::string& out) {
    for (auto& t : lex(e))
        if (t.t == Tok::STR) {
            out = t.s;
            return true;
        }
    return false;
}

// Text of a string-literal-only expression such as  "file.ogg"  or  _("Name").
bool literalString(const std::string& e, std::string& out) {
    auto t = lex(e);
    if (t.size() == 1 && t[0].t == Tok::STR) {
        out = t[0].s;
        return true;
    }
    if (t.size() == 4 && t[0].t == Tok::NAME && t[0].s == "_" && t[1].s == "(" && t[2].t == Tok::STR && t[3].s == ")") {
        out = t[2].s;
        return true;
    }
    return false;
}

// ---------------------------------------------------------------- game files

struct GameFile {
    std::string path;  // original case, relative to game/
    int arc = -1;      // archive index, or -1 for a loose file
    size_t entry = 0;
};

struct ImageDef {
    std::vector<std::string> name;  // ("sylvie", "green", "smile")
    std::string file;               // lower-case game path, or
    std::string color;              // "#rrggbb" for Solid / color images
    double zoom = 1.0;              // from Transform(..., zoom=) / ATL zoom
};

// ATL reduced to what a still picture needs: properties in order (the last value of
// each wins, i.e. where an animation ends) and child expressions (displayables or
// transforms). name "" = expression in value.
struct AtlInfo {
    std::vector<std::pair<std::string, std::string>> items;
    bool animated = false;
};

// Ren'Py placement: pos and anchor, each a fraction (float) or pixels (int).
struct Place {
    double xpos = 0.5, xanchor = 0.5, ypos = 1.0, yanchor = 1.0;
    bool xposPx = false, xanchorPx = false, yposPx = false, yanchorPx = false;
    double zoom = 1.0, xoff = 0, yoff = 0;
};

struct Sprite {
    std::string tag;
    std::string file;  // foreground-relative output path
    int x = 0, y = 0;
};

// A screen reduced to its buttons, for "call screen": each becomes a choice.
struct ScreenButton {
    std::string label, action;
};
struct ScreenDef {
    std::vector<ScreenButton> buttons;
    std::vector<std::string> uses;  // "use other_screen"
    bool approximate = false;       // loops / conditions were flattened
    std::vector<std::pair<std::string, std::string>> keys;  // key <expr> action <action>
    std::string timer, timerAction;                         // timer <seconds> action <action>
    std::vector<std::string> adds;                          // add <image expr>
    std::vector<std::string> python;                        // $ lines
};

struct PyLine {
    int indent;
    std::string text;
};

struct CondExpr {
    enum T { CMP, AND, OR, NOT, CONST, BAD } t = BAD;
    std::string a, op, b;
    int l = -1, r = -1;
    bool value = false;
};

class Converter {
public:
    Converter(RenpyImportStats& st, const RenpyImportOptions& opt, RenpyProgressFn fn, void* user)
        : st_(st), opt_(opt), progress_(fn), user_(user) {}
    bool run(const std::string& gamePath, const std::string& outDir);

private:
    // ---- input
    bool scanGame(const std::string& gameDir);
    void scanDir(const std::string& base, const std::string& rel);
    const GameFile* findFile(const std::string& path) const;
    std::unique_ptr<Stream> openFile(const GameFile& f) const;
    bool readFile(const GameFile& f, std::vector<uint8_t>& out) const;
    bool imageSize(const std::string& lowerPath, int& w, int& h);

    // ---- definitions pass
    void collectDefs(Pickle& pk, int node);
    void collectDefsDeep(Pickle& pk, int list, int depth);
    bool keyScreen(const std::string& name, const ScreenDef& d);
    void showDynamicImage(const std::string& expr);
    bool randomPick(const std::string& target, const std::vector<std::string>& values, const char* cmd);
    std::map<std::string, std::vector<std::string>> randomFuncs_;  // def f(): return random.choice([...])
    std::map<std::string, std::vector<std::string>> varValues_;    // possible string values of a variable
    bool collectLabels(Pickle& pk, int list, const std::string& scr);
    void defineImage(const std::vector<std::string>& name, const std::string& code);
    void definePython(const std::string& code, bool init);
    void defineVar(const std::string& store, const std::string& name, const std::string& expr);
    void autoImages();

    // ---- translation
    void translateFile(Pickle& pk, int stmts, const std::string& scr);
    void block(Pickle& pk, int list);
    void stmt(Pickle& pk, int node, int nextNode);
    void say(Pickle& pk, int node);
    void showScene(Pickle& pk, int node, bool scene);
    void hide(Pickle& pk, int node);
    void menu(Pickle& pk, int node);
    void ifStmt(Pickle& pk, int node);
    void whileStmt(Pickle& pk, int node);
    void userStatement(Pickle& pk, int node);
    void python(const std::string& code);
    bool pythonLine(const std::string& l);
    void pythonBlock(const std::vector<PyLine>& lines, int from, int to);
    bool assignment(const std::string& line);
    void jumpTo(const std::string& label);
    void callLabel(const std::string& label);

    // ---- visuals
    bool resolveImage(const std::vector<std::string>& name, const std::string& tag, const ImageDef*& out);
    std::string bgPath(const ImageDef& d);
    std::string fgPath(const ImageDef& d, double zoom);
    int slotFor(const std::string& tag);
    void flushVisuals(int fadeFrames);
    void forgetView();

    // ---- conditions
    int parseCond(const std::vector<Tok>& t, size_t& i, int level);
    int parseOperand(const std::vector<Tok>& t, size_t& i, std::string& out);
    int valueAtom(const std::vector<Tok>& t, size_t& i, std::string& out);
    int valueTerm(const std::vector<Tok>& t, size_t& i, std::string& out);
    int valueSum(const std::vector<Tok>& t, size_t& i, std::string& out);
    std::string multiply(const std::string& x, int k);
    std::vector<std::string> pre_;  // lines computing temporaries for the current expression
    int tmp_ = 0;
    bool seenUsed_ = false;  // renpy.seen_label() is used: labels record visits in globals
    bool compileCond(const std::string& expr, std::string& ifLine);
    void emitCond(int e, const std::string& flag);

    // ---- text / audio
    std::string convertText(const std::string& in);
    std::string audioPath(const std::string& expr);

    // ---- output
    void line(const std::string& s) {
        out_ += s;
        out_ += '\n';
        if (s.compare(0, 6, "label ") == 0) lastBeep_ = "?";  // paths meet: beep state unknown
    }
    // ---- voice beeps (Character(callback=...))
    std::string lastBeep_ = "?";
    int anyBeeps_ = -1;
    std::map<std::string, std::vector<PyLine>> funcBodies_;       // def name -> body lines
    std::map<std::string, std::vector<std::string>> strLists_;    // name = ["a", "b"]
    std::vector<std::string> beepsFor(const std::string& who);
    void beepLine(const std::string& who);
    void unsupported(const std::string& kind, const std::string& detail);
    std::string assetOut(int cat, const std::string& lowerPath, double zoom = 1.0);
    std::string colorImage(const std::string& color);
    bool copyAssets(const std::string& outDir);
    bool writeReport(const std::string& outDir);
    bool tick(const char* stage, int done, int total) {
        return !progress_ || progress_(user_, stage, done, total);
    }

    RenpyImportStats& st_;
    RenpyImportOptions opt_;
    RenpyProgressFn progress_;
    void* user_;

    std::string gameDir_;
    std::vector<std::unique_ptr<RpaArchive>> arcs_;
    std::map<std::string, GameFile> files_;  // key: lower-case path relative to game/
    std::map<std::string, std::pair<int, int>> sizes_;

    // definitions
    std::vector<ImageDef> images_;
    std::map<std::string, std::vector<size_t>> byTag_;
    struct Character {
        std::string name;   // display name ("" = narrator)
        std::string image;  // image tag for say attributes
        std::string cbFunc, cbArg;  // callback=f / callback=partial(f, "arg")
        bool beepsResolved = false;
        std::vector<std::string> beeps;
    };
    std::map<std::string, Character> chars_;
    std::map<std::string, std::string> audioNames_;  // audio.x -> game path
    std::vector<std::string> initLines_;             // setvar lines for main.scr
    std::map<std::string, std::string> labelFile_;   // label -> .scr
    std::string lastSceneTag_ = "bg";

    // per-file translation state
    std::string out_, scr_, srcFile_;
    int curLine_ = 0;
    int counter_ = 0;

    // view state (static knowledge of what is on screen)
    bool known_ = false;
    std::string bg_;
    std::vector<Sprite> sprites_;
    bool dirtyFull_ = false;
    std::vector<Sprite> pendingAdds_;
    std::map<std::string, std::vector<std::string>> attrs_;  // tag -> last attributes
    std::map<std::string, int> slots_;                       // tag -> runtime slot
    std::map<std::string, Place> spritePlace_;               // tag -> last placement
    std::map<std::string, AtlInfo> transforms_;              // user transforms by name
    std::map<std::string, ScreenDef> screens_;
    void screenFromNode(Pickle& pk, int n, ScreenDef& d, int depth);
    void screenFromText(const std::string& src, ScreenDef& d);
    bool callScreen(const std::string& name);
    bool screenAction(const std::string& action);
    void atlFromValue(Pickle& pk, int v, AtlInfo& out);
    void atlFromNode(Pickle& pk, int node, AtlInfo& out, int depth);
    void applyAtl(Place& p, const AtlInfo& a, int depth);
    void applyAt(Place& p, const std::string& expr, int depth);
    bool applyProp(Place& p, const std::string& name, const std::string& value);

    // output assets: (cat, game path) -> output relative path
    std::map<std::pair<int, std::string>, std::string> assets_;
    std::set<std::string> usedOut_;
    std::map<std::string, std::string> colors_;  // color -> background path

    // report
    struct Issue {
        int count = 0;
        std::vector<std::string> examples;
    };
    std::map<std::string, Issue> issues_;
    std::vector<std::string> notes_;
    int w_ = 0, h_ = 0;
    double scale_ = 1.0;  // picture scale (game -> output)
    bool resize() const { return opt_.maxWidth > 0 && opt_.maxHeight > 0; }
    int sc(double v) const { return (int)lround(v * scale_); }
    bool convertImage(const GameFile& f, int cat, const std::string& dst, double zoom);
};

// ---------------------------------------------------------------- input

void Converter::scanDir(const std::string& base, const std::string& rel) {
    std::string dir = rel.empty() ? base : joinPath(base, rel);
    for (auto& d : listDir(dir, true, false)) {
        std::string l = toLower(d);
        if (rel.empty() && (l == "saves" || l == "cache" || l == "tl")) continue;
        scanDir(base, rel.empty() ? d : joinPath(rel, d));
    }
    for (auto& f : listDir(dir, false, true)) {
        std::string r = rel.empty() ? f : joinPath(rel, f);
        GameFile g;
        g.path = r;
        files_[toLower(r)] = g;  // loose files win over archives
    }
}

bool Converter::scanGame(const std::string& gameDir) {
    gameDir_ = gameDir;
    for (auto& f : listDir(gameDir, false, true)) {
        if (fileExt(f) != "rpa") continue;
        std::unique_ptr<RpaArchive> a(new RpaArchive());
        std::string err;
        if (!a->open(joinPath(gameDir, f), &err)) {
            notes_.push_back("archive skipped: " + err);
            continue;
        }
        int ai = (int)arcs_.size();
        for (size_t i = 0; i < a->entries().size(); i++) {
            std::string key = toLower(a->entries()[i].name);
            if (files_.count(key)) continue;
            GameFile g;
            g.path = a->entries()[i].name;
            g.arc = ai;
            g.entry = i;
            files_[key] = g;
        }
        arcs_.push_back(std::move(a));
    }
    // loose files override archive entries
    std::map<std::string, GameFile> arcFiles;
    arcFiles.swap(files_);
    scanDir(gameDir, "");
    for (auto& kv : arcFiles)
        if (!files_.count(kv.first)) files_.insert(kv);
    return !files_.empty();
}

const GameFile* Converter::findFile(const std::string& path) const {
    auto it = files_.find(toLower(normPath(path)));
    return it == files_.end() ? nullptr : &it->second;
}

std::unique_ptr<Stream> Converter::openFile(const GameFile& f) const {
    if (f.arc >= 0) return arcs_[f.arc]->openEntry(f.entry);
    auto s = FileStream::open(joinPath(gameDir_, f.path));
    return std::unique_ptr<Stream>(s.release());
}

bool Converter::readFile(const GameFile& f, std::vector<uint8_t>& out) const {
    auto s = openFile(f);
    return s && s->readAll(out);
}

// Reads only the header: PNG, JPEG, WebP.
bool Converter::imageSize(const std::string& lowerPath, int& w, int& h) {
    auto c = sizes_.find(lowerPath);
    if (c != sizes_.end()) {
        w = c->second.first;
        h = c->second.second;
        return w > 0;
    }
    w = h = 0;
    const GameFile* f = findFile(lowerPath);
    std::unique_ptr<Stream> s = f ? openFile(*f) : nullptr;
    if (s) {
        uint8_t b[32] = {0};
        size_t n = s->read(b, sizeof b);
        if (n >= 24 && memcmp(b, "\x89PNG", 4) == 0) {
            w = (b[16] << 24) | (b[17] << 16) | (b[18] << 8) | b[19];
            h = (b[20] << 24) | (b[21] << 16) | (b[22] << 8) | b[23];
        } else if (n >= 30 && memcmp(b, "RIFF", 4) == 0 && memcmp(b + 8, "WEBP", 4) == 0) {
            if (memcmp(b + 12, "VP8 ", 4) == 0) {
                w = (b[26] | (b[27] << 8)) & 0x3FFF;
                h = (b[28] | (b[29] << 8)) & 0x3FFF;
            } else if (memcmp(b + 12, "VP8L", 4) == 0) {
                uint32_t v = b[21] | (b[22] << 8) | (b[23] << 16) | ((uint32_t)b[24] << 24);
                w = (int)(v & 0x3FFF) + 1;
                h = (int)((v >> 14) & 0x3FFF) + 1;
            } else if (memcmp(b + 12, "VP8X", 4) == 0) {
                w = (b[24] | (b[25] << 8) | (b[26] << 16)) + 1;
                h = (b[27] | (b[28] << 8) | (b[29] << 16)) + 1;
            }
        } else if (n >= 4 && b[0] == 0xFF && b[1] == 0xD8) {
            int64_t pos = 2;
            for (int guard = 0; guard < 4096; guard++) {
                uint8_t m[9];
                s->seek(pos, SEEK_SET);
                if (s->read(m, 4) != 4 || m[0] != 0xFF) break;
                int marker = m[1];
                int len = (m[2] << 8) | m[3];
                if (marker >= 0xC0 && marker <= 0xCF && marker != 0xC4 && marker != 0xC8 && marker != 0xCC) {
                    if (s->read(m, 5) != 5) break;
                    h = (m[1] << 8) | m[2];
                    w = (m[3] << 8) | m[4];
                    break;
                }
                pos += 2 + len;
            }
        }
    }
    sizes_[lowerPath] = std::make_pair(w, h);
    return w > 0;
}

// ---------------------------------------------------------------- definitions

void Converter::defineImage(const std::vector<std::string>& name, const std::string& code) {
    if (name.empty()) return;
    ImageDef d;
    d.name = name;
    std::string s;
    auto t = lex(code);
    if (!firstString(code, s)) {
        unsupported("image (no file)", toLower(name[0]) + ": " + code.substr(0, 60));
        return;
    }
    if (!t.empty() && t[0].t == Tok::NAME && t[0].s != "Image" && t[0].s != "Solid" && t[0].s != "_" &&
        t[0].s != "Transform" && t[0].s != "im.FactorScale")
        unsupported("image (approximated)", code.substr(0, 60));
    for (size_t i = 0; i + 2 < t.size(); i++)
        if (t[i].t == Tok::NAME && t[i].s == "zoom" && t[i + 1].s == "=" && t[i + 2].t == Tok::NUM)
            d.zoom = atof(t[i + 2].s.c_str());
    if (!t.empty() && t[0].s == "im.FactorScale" && t.size() > 4 && t[3].s == "," && t[4].t == Tok::NUM)
        d.zoom = atof(t[4].s.c_str());
    if (s.size() >= 2 && s[0] == '#') {
        d.color = s;
    } else if (isImageExt(fileExt(s))) {
        if (findFile(s)) d.file = toLower(normPath(s));
        else if (findFile("images/" + s)) d.file = toLower(normPath("images/" + s));
        else {
            unsupported("image file missing", s);
            return;
        }
    } else {
        // alias of another image: image eileen = "eileen happy"
        std::vector<std::string> ref;
        for (auto& p : split(s, ' '))
            if (!p.empty()) ref.push_back(p);
        const ImageDef* r = nullptr;
        if (ref.empty() || !resolveImage(ref, ref[0], r)) {
            unsupported("image (unknown reference)", s);
            return;
        }
        d.file = r->file;
        d.color = r->color;
        d.zoom *= r->zoom;
    }
    // explicit definitions replace automatic ones with the same name
    for (auto& i : images_)
        if (i.name == name) {
            i = d;
            return;
        }
    byTag_[name[0]].push_back(images_.size());
    images_.push_back(d);
}

void Converter::autoImages() {
    for (auto& kv : files_) {
        const std::string& p = kv.first;
        if (!startsWith(p, "images/") || !isImageExt(fileExt(p))) continue;
        std::vector<std::string> name;
        for (auto& part : split(stripExt(baseName(p)), ' '))
            if (!part.empty()) name.push_back(part);
        if (name.empty()) continue;
        ImageDef d;
        d.name = name;
        d.file = p;
        byTag_[name[0]].push_back(images_.size());
        images_.push_back(d);
    }
}

void Converter::defineVar(const std::string& store, const std::string& name, const std::string& expr) {
    auto t = lex(expr);
    if (store == "store.config") {
        std::string s;
        if (name == "name" && firstString(expr, s)) st_.title = s;
        if (name == "screen_width" && t.size() == 1 && t[0].t == Tok::NUM) w_ = atoi(t[0].s.c_str());
        if (name == "screen_height" && t.size() == 1 && t[0].t == Tok::NUM) h_ = atoi(t[0].s.c_str());
        return;
    }
    if (store == "store.audio") {
        std::string s;
        if (literalString(expr, s)) audioNames_[toLower(name)] = s;
        return;
    }
    if (store != "store" && store != "store.persistent") return;
    if (store == "store" && t.size() >= 3 && t[0].s == "[") {
        std::vector<std::string> v;
        bool ok = true;
        for (size_t j = 1; j < t.size() && t[j].s != "]"; j++) {
            if (t[j].t == Tok::STR) v.push_back(t[j].s);
            else if (t[j].s != ",") ok = false;
        }
        if (ok && !v.empty()) strLists_[name] = v;
    }
    if (!t.empty() && t[0].t == Tok::NAME && (t[0].s == "Transform" || t[0].s == "Position") && store == "store") {
        AtlInfo a;  // define pos = Transform(xalign=.2, yalign=1.0)
        for (size_t i = 0; i + 2 < t.size(); i++)
            if (t[i].t == Tok::NAME && t[i + 1].s == "=" && (t[i + 2].t == Tok::NUM || t[i + 2].s == "-" || t[i + 2].s == "(")) {
                std::string v;
                size_t j = i + 2;
                int depth = 0;
                for (; j < t.size(); j++) {
                    if (t[j].s == "(") depth++;
                    if (t[j].s == ")") {
                        if (depth == 0) break;
                        depth--;
                    }
                    if (t[j].s == "," && depth == 0) break;
                    v += t[j].s;
                }
                a.items.push_back(std::make_pair(t[i].s, v));
            }
        transforms_[name] = a;
        return;
    }
    if (!t.empty() && t[0].t == Tok::NAME &&
        (t[0].s == "Character" || t[0].s == "ADVCharacter" || t[0].s == "NVLCharacter" || t[0].s == "DynamicCharacter")) {
        Character c;
        bool dynamic = t[0].s == "DynamicCharacter";
        // first positional argument, or name=
        int depth = 0;
        bool firstArg = true;
        for (size_t i = 1; i < t.size(); i++) {
            if (t[i].s == "(" || t[i].s == "[" || t[i].s == "{") depth++;
            else if (t[i].s == ")" || t[i].s == "]" || t[i].s == "}") depth--;
            else if (depth == 1 && t[i].s == ",") firstArg = false;
            if (depth != 1) continue;
            bool kw = t[i].t == Tok::NAME && i + 1 < t.size() && t[i + 1].s == "=";
            if (firstArg && i == 2) {
                if (t[i].t == Tok::STR) c.name = t[i].s;
                else if (t[i].s == "_" && i + 2 < t.size() && t[i + 2].t == Tok::STR) c.name = t[i + 2].s;
            }
            if (kw && (t[i].s == "name" || t[i].s == "who") && i + 2 < t.size() && t[i + 2].t == Tok::STR) c.name = t[i + 2].s;
            if (kw && t[i].s == "image" && i + 2 < t.size() && t[i + 2].t == Tok::STR) c.image = t[i + 2].s;
            if (kw && t[i].s == "callback" && i + 2 < t.size() && t[i + 2].t == Tok::NAME) {
                if ((t[i + 2].s == "partial" || t[i + 2].s == "functools.partial") && i + 4 < t.size() && t[i + 3].s == "(") {
                    c.cbFunc = t[i + 4].s;
                    if (i + 6 < t.size() && t[i + 5].s == "," && t[i + 6].t == Tok::STR) c.cbArg = t[i + 6].s;
                } else {
                    c.cbFunc = t[i + 2].s;
                }
            }
        }
        if (dynamic && !c.name.empty()) c.name = "[" + c.name + "]";
        chars_[name] = c;
        return;
    }
    std::string v = varName(store == "store.persistent" ? "persistent." + name : name);
    const char* cmd = store == "store.persistent" ? "gsetvar" : "setvar";
    if (t.size() == 1 && t[0].t == Tok::NUM && t[0].s.find('.') == std::string::npos)
        initLines_.push_back(strf("%s %s = %s", cmd, v.c_str(), t[0].s.c_str()));
    else if (t.size() == 2 && t[0].s == "-" && t[1].t == Tok::NUM)
        initLines_.push_back(strf("%s %s = -%s", cmd, v.c_str(), t[1].s.c_str()));
    else if (t.size() == 1 && t[0].t == Tok::NAME && (t[0].s == "True" || t[0].s == "False" || t[0].s == "None"))
        initLines_.push_back(strf("%s %s = %d", cmd, v.c_str(), t[0].s == "True" ? 1 : 0));
    else if (t.size() == 1 && t[0].t == Tok::STR && t[0].s.find('"') == std::string::npos)
        initLines_.push_back(strf("%s %s = \"%s\"", cmd, v.c_str(), t[0].s.c_str()));
}

void Converter::definePython(const std::string& code, bool init) {
    size_t g = code.find("gui.init(");
    if (g != std::string::npos) {
        auto t = lex(code.substr(g + 9, 40));
        if (t.size() >= 3 && t[0].t == Tok::NUM && t[2].t == Tok::NUM) {
            w_ = atoi(t[0].s.c_str());
            h_ = atoi(t[2].s.c_str());
        }
    }
    if (!init) return;
    // def f(): ... return random.choice(list) / list[random.randint(0, len(list)-1)]
    // with list a literal of strings: the function picks one of those values.
    std::vector<std::string> lines = split(code, '\n');
    int base = -1;
    for (auto& l : lines) {
        std::string s = trim(l);
        if (s.empty() || s[0] == '#') continue;
        int ind = (int)l.find_first_not_of(" \t");
        if (base < 0 || ind < base) base = ind;
    }
    std::string fn, bodyFn;
    std::map<std::string, std::vector<std::string>> lists;
    for (auto& l : lines) {
        std::string s = trim(l);
        if (s.empty() || s[0] == '#') continue;
        int ind = (int)l.find_first_not_of(" \t");
        auto t = lex(s);
        if (ind > base && !bodyFn.empty()) funcBodies_[bodyFn].push_back(PyLine{ind, s});
        if (ind == base) {
            bodyFn.clear();
            if (t.size() >= 3 && t[0].s == "def" && t[1].t == Tok::NAME) bodyFn = t[1].s, funcBodies_[bodyFn].clear();
            fn.clear();
            lists.clear();
            if (t.size() >= 4 && t[0].s == "def" && t[1].t == Tok::NAME && t[2].s == "(" && t[3].s == ")") fn = t[1].s;
        } else if (!fn.empty() && !t.empty()) {
            auto strList = [&](size_t from, std::vector<std::string>& out) {
                if (from >= t.size() || t[from].s != "[") return false;
                for (size_t j = from + 1; j < t.size() && t[j].s != "]"; j++) {
                    if (t[j].t == Tok::STR) out.push_back(t[j].s);
                    else if (t[j].s != ",") return false;
                }
                return !out.empty();
            };
            std::vector<std::string> vals;
            if (t.size() >= 3 && t[0].t == Tok::NAME && t[1].s == "=" && strList(2, vals)) lists[t[0].s] = vals;
            if (t.size() >= 2 && t[0].s == "return") {
                std::string body;
                for (size_t j = 1; j < t.size(); j++) body += t[j].s;
                vals.clear();
                for (auto& kv : lists) {
                    if (body == "random.choice(" + kv.first + ")" || body == "renpy.random.choice(" + kv.first + ")" ||
                        body == kv.first + "[random.randint(0,len(" + kv.first + ")-1)]" ||
                        body == kv.first + "[renpy.random.randint(0,len(" + kv.first + ")-1)]")
                        vals = kv.second;
                }
                if ((t[1].s == "random.choice" || t[1].s == "renpy.random.choice") && t.size() > 3) strList(3, vals);
                if (!vals.empty()) randomFuncs_[fn] = vals;
            }
        }
        if (ind != base) continue;  // bodies of def / class / if: not plain store variables
        if (t.size() >= 3 && t[0].t == Tok::NAME && t[1].s == "=") {
            std::string n = t[0].s;
            std::string store = "store";
            if (startsWith(n, "config.")) store = "store.config", n = n.substr(7);
            else if (startsWith(n, "persistent.")) store = "store.persistent", n = n.substr(11);
            else if (n.find('.') != std::string::npos) continue;
            defineVar(store, n, s.substr(s.find('=') + 1));
        }
    }
}

// Labels may also sit inside other blocks (if / menu / while / translate).
bool Converter::collectLabels(Pickle& pk, int list, const std::string& scr) {
    bool any = false;
    for (int n : pk.seq(list)) {
        std::string k = pk.shortName(n);
        if (k == "Label") {
            labelFile_[pk.str(pk.attr(n, "name"))] = scr;
            any = true;
            collectLabels(pk, pk.attr(n, "block"), scr);
        } else if (k == "If") {
            for (int e : pk.seq(pk.attr(n, "entries"))) any |= collectLabels(pk, pk.item(e, 1), scr);
        } else if (k == "Menu") {
            for (int it : pk.seq(pk.attr(n, "items"))) any |= collectLabels(pk, pk.item(it, 2), scr);
        } else if (k == "While" || k == "Translate") {
            any |= collectLabels(pk, pk.attr(n, "block"), scr);
        }
    }
    return any;
}

// Init statements (screen, image, define, transform...) may be written inside a label;
// Ren'Py still runs them at init time.
void Converter::collectDefsDeep(Pickle& pk, int list, int depth) {
    if (depth > 32) return;
    for (int n : pk.seq(list)) {
        std::string k = pk.shortName(n);
        if (depth == 0 || k == "Init") collectDefs(pk, n);
        if (k == "Label" || k == "While" || k == "Translate") {
            collectDefsDeep(pk, pk.attr(n, "block"), depth + 1);
        } else if (k == "If") {
            for (int e : pk.seq(pk.attr(n, "entries"))) collectDefsDeep(pk, pk.item(e, 1), depth + 1);
        } else if (k == "Menu") {
            for (int it : pk.seq(pk.attr(n, "items"))) collectDefsDeep(pk, pk.item(it, 2), depth + 1);
        }
    }
}

void Converter::collectDefs(Pickle& pk, int node) {
    std::string k = pk.shortName(node);
    curLine_ = (int)pk.integer(pk.attr(node, "linenumber"));
    if (k == "Init") {
        for (int n : pk.seq(pk.attr(node, "block"))) collectDefs(pk, n);
    } else if (k == "Define" || k == "Default") {
        std::string store = pk.str(pk.attr(node, "store"));
        if (store.empty()) store = "store";
        defineVar(store, pk.str(pk.attr(node, "varname")), pk.pyCode(pk.attr(node, "code")));
    } else if (k == "Image") {
        std::vector<std::string> name;
        for (int p : pk.seq(pk.attr(node, "imgname"))) name.push_back(pk.str(p));
        int code = pk.attr(node, "code");
        if (!pk.isNone(code) && code >= 0) {
            defineImage(name, pk.pyCode(code));
        } else {
            // image x: ATL. Use its first picture, scaled by its zoom.
            AtlInfo a;
            atlFromValue(pk, pk.attr(node, "atl"), a);
            std::string pic;
            Place pl;
            for (auto& it : a.items) {
                if (it.first.empty() && pic.empty() && !it.second.empty() && (it.second[0] == '"' || it.second[0] == '\''))
                    pic = it.second;
                else if (!it.first.empty()) applyProp(pl, it.first, it.second);
            }
            if (pic.empty()) {
                unsupported("image (ATL without a picture)", name.empty() ? "?" : name[0]);
            } else {
                if (a.animated) unsupported("image ATL animation (first frame used)", name.empty() ? "?" : name[0]);
                size_t before = images_.size();
                defineImage(name, pl.zoom != 1.0 ? pic.substr(0, pic.size()) + strf(", zoom=%g", pl.zoom) : pic);
                (void)before;
            }
        }
    } else if (k == "Screen") {
        int sl = pk.attr(node, "screen");
        ScreenDef d;
        std::string name;
        if (sl >= 0 && pk.kind(sl) == py::OBJECT) {
            name = pk.str(pk.attr(sl, "name"));
            screenFromNode(pk, sl, d, 0);
        } else {
            name = pk.str(pk.attr(node, "name"));
            screenFromText(pk.str(pk.attr(node, "source")), d);
        }
        if (!name.empty()) screens_[name] = d;
    } else if (k == "Transform") {
        AtlInfo a;
        atlFromValue(pk, pk.attr(node, "atl"), a);
        transforms_[pk.str(pk.attr(node, "varname"))] = a;
    } else if (k == "Python" || k == "EarlyPython") {
        definePython(pk.pyCode(pk.attr(node, "code")), true);
    }
}

// ---------------------------------------------------------------- report / assets

void Converter::unsupported(const std::string& kind, const std::string& detail) {
    Issue& is = issues_[kind];
    is.count++;
    st_.unsupported++;
    if (is.examples.size() < 8) {
        std::string d = detail;
        for (auto& c : d)
            if (c == '\n') c = ' ';
        if (d.size() > 100) d = d.substr(0, 100) + "...";
        is.examples.push_back(srcFile_.empty() ? d : strf("%s:%d: %s", srcFile_.c_str(), curLine_, d.c_str()));
    }
}

// cat: 0 = background, 1 = foreground, 2 = sound. Returns the path used in the script.
// A zoomed variant of a picture is a separate file (key "path\x01percent").
std::string Converter::assetOut(int cat, const std::string& lowerPath, double zoom) {
    int pct = (int)lround(zoom * 100);
    if (pct <= 0) pct = 100;
    std::string keyPath = pct == 100 ? lowerPath : lowerPath + "\x01" + std::to_string(pct);
    auto key = std::make_pair(cat, keyPath);
    auto it = assets_.find(key);
    if (it != assets_.end()) return it->second;
    std::string rel = sanitizeName(lowerPath);
    for (const char* pre : {"images/", "audio/", "video/", "movies/"})
        if (startsWith(rel, pre)) rel = rel.substr(strlen(pre));
    if (cat < 2 && (resize() || pct != 100) && isImageExt(fileExt(rel)) && fileExt(rel) != "avif")
        rel = stripExt(rel) + (pct != 100 ? "_z" + std::to_string(pct) : "") + (cat == 0 ? ".jpg" : ".png");
    std::string dir = cat == 0 ? "background/" : cat == 1 ? "foreground/" : cat == 2 ? "sound/" : "video/";
    std::string cand = rel;
    for (int n = 2; usedOut_.count(dir + cand); n++) cand = stripExt(rel) + "_" + std::to_string(n) + "." + fileExt(rel);
    usedOut_.insert(dir + cand);
    assets_[key] = cand;
    if (fileExt(rel) == "avif") unsupported("AVIF image (VN3DS cannot show it)", lowerPath);
    return cand;
}

static void put32(std::vector<uint8_t>& v, uint32_t x) {
    for (int i = 3; i >= 0; i--) v.push_back((uint8_t)(x >> (8 * i)));
}

static void pngChunk(std::vector<uint8_t>& png, const char* type, const std::vector<uint8_t>& data) {
    put32(png, (uint32_t)data.size());
    size_t start = png.size();
    png.insert(png.end(), type, type + 4);
    png.insert(png.end(), data.begin(), data.end());
    put32(png, (uint32_t)crc32(0, png.data() + start, (uInt)(png.size() - start)));
}

// A small solid-colour PNG for "scene black" and Solid("#...") images.
std::string Converter::colorImage(const std::string& colorIn) {
    std::string c = toLower(colorIn);
    auto it = colors_.find(c);
    if (it != colors_.end()) return it->second;
    std::string hex = c.substr(1);
    if (hex.size() == 3 || hex.size() == 4) {
        std::string x;
        for (size_t i = 0; i < 3; i++) x += std::string(2, hex[i]);
        hex = x;
    }
    if (hex.size() < 6) hex = "000000";
    hex = hex.substr(0, 6);
    std::string rel = "color_" + hex + ".png";
    colors_[c] = rel;
    return rel;
}

bool Converter::copyAssets(const std::string& outDir) {
    int total = (int)assets_.size() + (int)colors_.size(), done = 0;
    std::vector<uint8_t> buf(64 * 1024);
    for (auto& kv : assets_) {
        if (!tick("copying files", done++, total)) return false;
        const std::string dir = kv.first.first == 0 ? "background" : kv.first.first == 1 ? "foreground"
                              : kv.first.first == 2 ? "sound" : "video";
        std::string dst = joinPath(joinPath(outDir, dir), kv.second);
        std::string src = kv.first.second;
        double zoom = 1.0;
        size_t zsep = src.find('\x01');
        if (zsep != std::string::npos) {
            zoom = atoi(src.c_str() + zsep + 1) / 100.0;
            src.resize(zsep);
        }
        const GameFile* f = findFile(src);
        std::unique_ptr<Stream> s = f ? openFile(*f) : nullptr;
        if (!s) {
            unsupported("file missing", src);
            continue;
        }
        makeDirs(dirName(dst));
        std::string se = fileExt(src);
        if (kv.first.first < 2 && (resize() || zoom != 1.0) && isImageExt(se) && se != "avif") {
            s.reset();
            if (convertImage(*f, kv.first.first, dst, zoom)) {
                st_.images++;
                continue;
            }
            unsupported("image could not be decoded (copied as is)", src);
            s = openFile(*f);
        }
        FILE* o = fopen(dst.c_str(), "wb");
        if (!o) {
            st_.error = "cannot write " + dst;
            return false;
        }
        size_t n;
        while ((n = s->read(buf.data(), buf.size())) > 0) fwrite(buf.data(), 1, n, o);
        fclose(o);
        if (kv.first.first == 2) st_.sounds++;
        else if (kv.first.first == 3) st_.videos.push_back("video/" + kv.second);
        else st_.images++;
    }
    for (auto& kv : colors_) {
        tick("copying files", done++, total);
        std::string hex = kv.second.substr(6, 6);
        uint8_t rgb[3];
        for (int i = 0; i < 3; i++) rgb[i] = (uint8_t)strtoul(hex.substr(i * 2, 2).c_str(), nullptr, 16);
        const int W = 16, H = 16;
        std::vector<uint8_t> rawImg;
        for (int y = 0; y < H; y++) {
            rawImg.push_back(0);
            for (int x = 0; x < W; x++) rawImg.insert(rawImg.end(), rgb, rgb + 3);
        }
        uLongf zl = compressBound((uLong)rawImg.size());
        std::vector<uint8_t> z(zl);
        compress(z.data(), &zl, rawImg.data(), (uLong)rawImg.size());
        z.resize(zl);
        std::vector<uint8_t> png = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
        std::vector<uint8_t> ihdr;
        put32(ihdr, W);
        put32(ihdr, H);
        ihdr.insert(ihdr.end(), {8, 2, 0, 0, 0});
        pngChunk(png, "IHDR", ihdr);
        pngChunk(png, "IDAT", z);
        pngChunk(png, "IEND", {});
        std::string dst = joinPath(joinPath(outDir, "background"), kv.second);
        makeDirs(dirName(dst));
        writeWholeFile(dst, png.data(), png.size());
        st_.images++;
    }
    return true;
}

// Decodes, scales by scale_ and re-encodes one picture (JPEG for backgrounds, PNG for sprites).
bool Converter::convertImage(const GameFile& f, int cat, const std::string& dst, double zoom) {
    Image img;
    int dw = 0, dh = 0;
    {
        int ow = 0, oh = 0;
        imageSize(toLower(f.path), ow, oh);
        auto s = openFile(f);
        if (!s) return false;
        if (ow > 0 && oh > 0) {
            // big pictures are decoded at a reduced size straight away (memory on the 3DS)
            dw = std::max(1, sc(ow * zoom)), dh = std::max(1, sc(oh * zoom));
            if (!decodeImageMax(*s, dw, dh, img)) return false;
        } else {
            if (!decodeImage(*s, img)) return false;
            dw = std::max(1, sc(img.w * zoom)), dh = std::max(1, sc(img.h * zoom));
        }
    }
    if (dw != img.w || dh != img.h) img = scaleImage(img, dw, dh);
    std::vector<uint8_t> out;
    bool ok = cat == 0 ? encodeJpeg(img, opt_.jpegQuality, out) : encodePng(img, out);
    return ok && writeWholeFile(dst, out.data(), out.size());
}

bool Converter::writeReport(const std::string& outDir) {
    std::string r;
    r += "Ren'Py import report\n====================\n\n";
    r += strf("title: %s\nresolution: %dx%d (pictures scaled x%.3f)\nscripts read: %d, .scr written: %d\n", st_.title.c_str(), w_, h_, scale_,
              st_.scripts, st_.scrFiles);
    r += strf("labels: %d, lines of dialogue: %d, menus: %d, jumps: %d, calls: %d\n", st_.labels, st_.says, st_.menus,
              st_.jumps, st_.calls);
    r += strf("images copied: %d, sounds copied: %d\n\n", st_.images, st_.sounds);
    for (auto& n : notes_) r += "note: " + n + "\n";
    if (issues_.empty()) r += "Everything was converted.\n";
    else r += strf("Skipped or approximated: %d\n\n", st_.unsupported);
    for (auto& kv : issues_) {
        r += strf("[%s] x%d\n", kv.first.c_str(), kv.second.count);
        for (auto& e : kv.second.examples) r += "    " + e + "\n";
    }
    return writeWholeFile(joinPath(outDir, "renpy_import.txt"), r.data(), r.size());
}

// ---------------------------------------------------------------- text and audio

std::string Converter::convertText(const std::string& in) {
    std::string o;
    for (size_t i = 0; i < in.size(); i++) {
        char c = in[i];
        if (c == '{') {
            if (i + 1 < in.size() && in[i + 1] == '{') {
                o.push_back('{');
                i++;
                continue;
            }
            size_t e = in.find('}', i);
            if (e != std::string::npos) {  // text tag: dropped
                std::string tag = in.substr(i + 1, e - i - 1);
                if (tag == "p" || startsWith(tag, "p=")) o += "\\n";
                i = e;
                continue;
            }
        } else if (c == '[') {
            if (i + 1 < in.size() && in[i + 1] == '[') {
                o.push_back('[');
                i++;
                continue;
            }
            size_t e = in.find(']', i);
            if (e != std::string::npos) {
                std::string v = in.substr(i + 1, e - i - 1);
                size_t bang = v.find('!');
                if (bang != std::string::npos) v.resize(bang);
                bool simple = !v.empty() && isIdentStart(v[0]);
                for (char ch : v)
                    if (!isIdentChar(ch) && ch != '.') simple = false;
                if (simple) {
                    o += "{$" + varName(v) + "}";
                    i = e;
                    continue;
                }
                unsupported("text interpolation", in.substr(i, e - i + 1));
            }
        } else if (c == '\n') {
            o += "\\n";
            continue;
        } else if (c == '\r') {
            continue;
        } else if (c == '$') {
            o += "$$";
            continue;
        } else if (c == '\\') {
            o += "\\\\";
            continue;
        }
        o.push_back(c);
    }
    return o;
}

// File for a Ren'Py audio expression: "file.ogg", audio.name, name, ["a.ogg", ...].
std::string Converter::audioPath(const std::string& exprIn) {
    std::string expr = trim(exprIn);
    while (expr.size() >= 2 && expr.front() == '(' && expr.back() == ')') expr = trim(expr.substr(1, expr.size() - 2));
    auto t = lex(expr);
    std::string file;
    if (!t.empty() && t[0].t == Tok::STR) file = t[0].s;
    else if (t.size() >= 2 && t[0].s == "[" && t[1].t == Tok::STR) {
        file = t[1].s;
        if (t.size() > 3) unsupported("audio playlist (first file only)", expr);
    } else if (t.size() == 1 && t[0].t == Tok::NAME) {
        std::string n = toLower(t[0].s);
        if (startsWith(n, "audio.")) n = n.substr(6);
        auto it = audioNames_.find(n);
        if (it != audioNames_.end()) file = it->second;
    }
    if (file.empty()) {
        unsupported("audio expression", expr);
        return "";
    }
    // Ren'Py "<from 1 to 3>file.ogg" partial playback
    if (startsWith(file, "<")) {
        size_t e = file.find('>');
        if (e != std::string::npos) file = file.substr(e + 1);
    }
    for (const char* pre : {"", "audio/"}) {
        std::string p = std::string(pre) + file;
        if (findFile(p)) return assetOut(2, toLower(normPath(p)));
    }
    unsupported("audio file missing", file);
    return "";
}

// ---------------------------------------------------------------- ATL and placement

static bool isAtlProperty(const std::string& n) {
    static const char* props[] = {"pos", "xpos", "ypos", "anchor", "xanchor", "yanchor", "align", "xalign", "yalign",
                                  "xcenter", "ycenter", "xycenter", "zoom", "xzoom", "yzoom", "alpha", "offset",
                                  "xoffset", "yoffset", "rotate", "around", "alignaround", "angle", "radius", "crop",
                                  "size", "xysize", "xsize", "ysize", "corner1", "corner2", "subpixel", "delay",
                                  "events", "rotate_pad", "transform_anchor", "matrixcolor", "blur", "additive",
                                  "nearest", "fit", "zpos", "matrixtransform", "matrixanchor", "xtile", "ytile",
                                  "xpan", "ypan", "crop_relative", "mesh", "shader", "blend", "point_to", "orientation",
                                  "xrotate", "yrotate", "zrotate", "perspective", "gl_depth", "anchorangle",
                                  "anchorradius", "xanchoraround", "yanchoraround", "xaround", "yaround"};
    for (const char* p : props)
        if (n == p) return true;
    return false;
}

static const double kAtlMaxSeconds = 60.0;

// Rough ATL text reader for .rpy sources: property / value pairs and child expressions.
static void atlFromText(const std::string& raw, AtlInfo& out) {
    auto t = lex(raw);
    static const char* warpers[] = {"linear", "ease", "easein", "easeout", "pause", "time", "ease_quad", "ease_cubic",
                                    "ease_quart", "ease_quint", "ease_expo", "ease_circ", "ease_back", "ease_elastic",
                                    "ease_bounce", "easein_quad", "easeout_quad", "easein_cubic", "easeout_cubic",
                                    "easein_back", "easeout_back", "easein_elastic", "easeout_elastic",
                                    "easein_bounce", "easeout_bounce"};
    bool skipping = false;  // inside an endless-looking interpolation: keep the start state
    for (size_t i = 0; i < t.size(); i++) {
        const Tok& k = t[i];
        if (k.t == Tok::STR) {
            out.items.push_back(std::make_pair(std::string(), "\"" + k.s + "\""));
            continue;
        }
        if (k.t != Tok::NAME) continue;
        bool warp = false;
        for (const char* w : warpers)
            if (k.s == w) warp = true;
        if (warp) {
            out.animated = true;
            skipping = false;
            if (i + 1 < t.size() && t[i + 1].t == Tok::NUM) {
                i++;
                skipping = atof(t[i].s.c_str()) > kAtlMaxSeconds;
            }
            continue;
        }
        if (k.s == "warp") {
            out.animated = true;
            i += 2;
            continue;
        }
        if (k.s == "repeat" || k.s == "parallel" || k.s == "block" || k.s == "choice" || k.s == "on" ||
            k.s == "contains" || k.s == "function" || k.s == "event" || k.s == "knot" || k.s == "clockwise" ||
            k.s == "counterclockwise" || k.s == "circles" || k.s == "with" || k.s == "pass") {
            if (k.s == "repeat" || k.s == "on" || k.s == "function") out.animated = true;
            if ((k.s == "repeat" || k.s == "circles" || k.s == "choice") && i + 1 < t.size() && t[i + 1].t == Tok::NUM) i++;
            if ((k.s == "on" || k.s == "event" || k.s == "function" || k.s == "with") && i + 1 < t.size()) i++;
            continue;
        }
        if (isAtlProperty(k.s)) {
            std::string v;
            size_t j = i + 1;
            if (j < t.size() && t[j].s == "(") {
                int depth = 0;
                for (; j < t.size(); j++) {
                    v += t[j].s;
                    if (t[j].s == "(") depth++;
                    if (t[j].s == ")" && --depth == 0) break;
                }
            } else {
                if (j < t.size() && t[j].s == "-") v += t[j++].s;
                if (j < t.size()) v += t[j].s;
                // absolute(100)
                if (j + 1 < t.size() && t[j + 1].s == "(") {
                    int depth = 0;
                    for (j = j + 1; j < t.size(); j++) {
                        v += t[j].s;
                        if (t[j].s == "(") depth++;
                        if (t[j].s == ")" && --depth == 0) break;
                    }
                }
            }
            if (!skipping) out.items.push_back(std::make_pair(k.s, v));
            i = j;
            continue;
        }
        out.items.push_back(std::make_pair(std::string(), k.s));  // transform or image name
    }
}

// Compiled ATL (renpy.atl.Raw*) from a .rpyc.
void Converter::atlFromNode(Pickle& pk, int n, AtlInfo& out, int depth) {
    if (depth > 16 || pk.kind(n) != py::OBJECT) return;
    std::string k = pk.shortName(n);
    if (k == "RawBlock") {
        for (int st : pk.seq(pk.attr(n, "statements"))) atlFromNode(pk, st, out, depth + 1);
    } else if (k == "RawMultipurpose") {
        std::string dur = pk.str(pk.attr(n, "duration"));
        if (!pk.isNone(pk.attr(n, "warper")) || (!dur.empty() && dur != "0")) out.animated = true;
        // An interpolation lasting minutes or more (e.g. a never-ending slow scroll) is shown
        // in its start state, not its end state.
        bool endless = !pk.isNone(pk.attr(n, "warper")) && atof(dur.c_str()) > kAtlMaxSeconds;
        for (int e : pk.seq(pk.attr(n, "expressions")))
            out.items.push_back(std::make_pair(std::string(), trim(pk.str(pk.item(e, 0)))));
        if (!endless)
            for (int p : pk.seq(pk.attr(n, "properties")))
                out.items.push_back(std::make_pair(pk.str(pk.item(p, 0)), trim(pk.str(pk.item(p, 1)))));
    } else if (k == "RawParallel") {
        for (int b : pk.seq(pk.attr(n, "blocks"))) atlFromNode(pk, b, out, depth + 1);
    } else if (k == "RawChoice") {
        int c = pk.item(pk.attr(n, "choices"), 0);
        if (c >= 0) atlFromNode(pk, pk.item(c, 1), out, depth + 1);
    } else if (k == "RawChild") {
        for (int c : pk.seq(pk.attr(n, "children"))) atlFromNode(pk, c, out, depth + 1);
    } else if (k == "RawContainsExpr") {
        out.items.push_back(std::make_pair(std::string(), trim(pk.str(pk.attr(n, "expression")))));
    } else if (k == "RawOn") {
        out.animated = true;
        int h = pk.attr(n, "handlers");
        int b = pk.dictGet(h, "show");
        if (b < 0) b = pk.dictGet(h, "start");
        if (b >= 0) atlFromNode(pk, b, out, depth + 1);
    } else if (k == "RawRepeat" || k == "RawFunction" || k == "RawTime" || k == "RawEvent") {
        out.animated = true;
    }
}

void Converter::atlFromValue(Pickle& pk, int v, AtlInfo& out) {
    if (pk.kind(v) == py::STR) atlFromText(pk.str(v), out);
    else atlFromNode(pk, v, out, 0);
}

static bool parseNum(const std::string& in, double& v, bool& px) {
    std::string s = trim(in);
    if (startsWith(s, "absolute(") && !s.empty() && s.back() == ')') {
        s = s.substr(9, s.size() - 10);
        px = true;
    } else {
        px = s.find('.') == std::string::npos;
    }
    if (s.empty()) return false;
    char* end = nullptr;
    v = strtod(s.c_str(), &end);
    return end && *end == 0;
}

static bool parsePair(const std::string& in, std::string& a, std::string& b) {
    std::string s = trim(in);
    if (s.size() < 2 || s.front() != '(' || s.back() != ')') return false;
    s = s.substr(1, s.size() - 2);
    while (s.size() >= 2 && trim(s).front() == '(' && trim(s).back() == ')') s = trim(s).substr(1, trim(s).size() - 2);
    size_t c = s.find(',');
    if (c == std::string::npos) return false;
    a = s.substr(0, c);
    b = s.substr(c + 1);
    return true;
}

bool Converter::applyProp(Place& p, const std::string& n, const std::string& value) {
    double v;
    bool px;
    std::string a, b;
    if (n == "xpos" || n == "ypos" || n == "xanchor" || n == "yanchor" || n == "xalign" || n == "yalign" ||
        n == "xcenter" || n == "ycenter" || n == "zoom" || n == "xzoom" || n == "yzoom" || n == "xoffset" ||
        n == "yoffset") {
        if (!parseNum(value, v, px)) return false;
        if (n == "xpos") p.xpos = v, p.xposPx = px;
        else if (n == "ypos") p.ypos = v, p.yposPx = px;
        else if (n == "xanchor") p.xanchor = v, p.xanchorPx = px;
        else if (n == "yanchor") p.yanchor = v, p.yanchorPx = px;
        else if (n == "xalign") p.xpos = p.xanchor = v, p.xposPx = p.xanchorPx = false;
        else if (n == "yalign") p.ypos = p.yanchor = v, p.yposPx = p.yanchorPx = false;
        else if (n == "xcenter") p.xpos = v, p.xposPx = px, p.xanchor = 0.5, p.xanchorPx = false;
        else if (n == "ycenter") p.ypos = v, p.yposPx = px, p.yanchor = 0.5, p.yanchorPx = false;
        else if (n == "zoom" || n == "xzoom") p.zoom = std::fabs(v) > 0.01 ? std::fabs(v) : 1.0;
        else if (n == "xoffset") p.xoff = v;
        else if (n == "yoffset") p.yoff = v;
        return true;
    }
    if (n == "pos" || n == "anchor" || n == "align" || n == "offset" || n == "xycenter") {
        if (!parsePair(value, a, b)) return false;
        const char* xs = n == "pos" ? "xpos" : n == "anchor" ? "xanchor" : n == "align" ? "xalign" : n == "offset" ? "xoffset" : "xcenter";
        std::string ys = xs;
        ys[0] = 'y';
        return applyProp(p, xs, a) && applyProp(p, ys, b);
    }
    if (n == "alpha" || n == "yzoom" || n == "subpixel" || n == "nearest" || n == "events") return true;
    return false;
}

static bool builtinPlace(const std::string& n, Place& p) {
    double xp, xa, yp = 1.0, ya = 1.0;
    if (n == "left") xp = xa = 0;
    else if (n == "right") xp = xa = 1;
    else if (n == "center" || n == "default" || n == "reset") xp = xa = 0.5;
    else if (n == "truecenter") xp = xa = yp = ya = 0.5;
    else if (n == "topleft") xp = xa = yp = ya = 0;
    else if (n == "topright") xp = xa = 1, yp = ya = 0;
    else if (n == "top") xp = xa = 0.5, yp = ya = 0;
    else if (n == "offscreenleft") xp = 0, xa = 1;
    else if (n == "offscreenright") xp = 1, xa = 0;
    else return false;
    double zoom = p.zoom;
    p = Place();
    p.zoom = zoom;
    p.xpos = xp;
    p.xanchor = xa;
    p.ypos = yp;
    p.yanchor = ya;
    return true;
}

void Converter::applyAtl(Place& p, const AtlInfo& a, int depth) {
    for (auto& it : a.items) {
        if (it.first.empty()) {
            const std::string& e = it.second;
            if (!e.empty() && e[0] != '"' && e[0] != '\'') applyAt(p, e, depth + 1);
        } else if (!applyProp(p, it.first, it.second)) {
            unsupported("transform property (ignored)", it.first + " " + it.second);
        }
    }
    if (a.animated) unsupported("ATL animation (end position used)", "");
}

void Converter::applyAt(Place& p, const std::string& exprIn, int depth) {
    std::string e = trim(exprIn);
    if (depth > 8 || e.empty()) return;
    std::string name = e;
    size_t paren = e.find('(');
    if (paren != std::string::npos) name = trim(e.substr(0, paren));
    if (builtinPlace(name, p)) return;
    auto it = transforms_.find(name);
    if (it != transforms_.end()) {
        if (paren != std::string::npos) unsupported("transform arguments (ignored)", e);
        applyAtl(p, it->second, depth);
        return;
    }
    if ((name == "Transform" || name == "Position") && paren != std::string::npos) {
        auto t = lex(e.substr(paren + 1));
        for (size_t i = 0; i + 2 < t.size(); i++)
            if (t[i].t == Tok::NAME && t[i + 1].s == "=") {
                std::string v;
                for (size_t j = i + 2; j < t.size() && t[j].s != "," && t[j].s != ")"; j++) v += t[j].s;
                applyProp(p, t[i].s, v);
            }
        return;
    }
    unsupported("position transform (ignored)", e);
}

// ---------------------------------------------------------------- screens

// Text for an image button: alt text, or a readable form of its picture name.
static std::string buttonLabelFromImage(const std::string& expr) {
    std::string s;
    if (!firstString(expr, s)) s = expr;
    s = stripExt(baseName(s));
    for (auto& c : s)
        if (c == '_' || c == '%') c = ' ';
    // "map_park_%s" / "park idle" -> "park"
    for (const char* suf : {" idle", " hover", " insensitive", " selected", " s"})
        if (endsWith(s, suf)) s.resize(s.size() - strlen(suf));
    return trim(s);
}

void Converter::screenFromNode(Pickle& pk, int n, ScreenDef& d, int depth) {
    if (depth > 64 || pk.kind(n) != py::OBJECT) return;
    std::string k = pk.shortName(n);
    if (k == "SLDisplayable") {
        std::string nm = pk.str(pk.attr(n, "name"));
        if (nm == "textbutton" || nm == "imagebutton" || nm == "button" || nm == "hotspot" || nm == "hotbar") {
            ScreenButton b;
            std::string alt, image;
            for (int kv : pk.seq(pk.attr(n, "keyword"))) {
                std::string key = pk.str(pk.item(kv, 0)), val = trim(pk.str(pk.item(kv, 1)));
                if (key == "action" || key == "clicked") b.action = val;
                else if (key == "alt") alt = val;
                else if (key == "idle" || key == "auto" || key == "ground") image = val;
            }
            if (nm == "textbutton") {
                std::string t = pk.str(pk.item(pk.attr(n, "positional"), 0));
                literalString(t, b.label);  // computed labels (loops) are dropped below
            } else if (nm == "imagebutton" && image.empty()) {
                image = pk.str(pk.item(pk.attr(n, "positional"), 0));
            }
            if (b.label.empty() && !alt.empty() && !literalString(alt, b.label)) b.label = alt;
            if (b.label.empty() && nm == "button") {
                // first text child
                for (int c : pk.seq(pk.attr(n, "children")))
                    if (pk.str(pk.attr(c, "name")) == "text" && literalString(pk.str(pk.item(pk.attr(c, "positional"), 0)), b.label))
                        break;
            }
            if (b.label.empty() && !image.empty()) b.label = buttonLabelFromImage(image);
            if (!b.action.empty() && !b.label.empty()) d.buttons.push_back(b);
            else if (!b.action.empty()) d.approximate = true;
        }
        if (nm == "key" || nm == "timer" || nm == "add") {
            std::string a0 = trim(pk.str(pk.item(pk.attr(n, "positional"), 0))), act;
            for (int kv : pk.seq(pk.attr(n, "keyword")))
                if (pk.str(pk.item(kv, 0)) == "action") act = trim(pk.str(pk.item(kv, 1)));
            if (nm == "key" && !act.empty()) d.keys.push_back(std::make_pair(a0, act));
            if (nm == "timer" && !act.empty()) d.timer = a0, d.timerAction = act;
            if (nm == "add" && !a0.empty()) d.adds.push_back(a0);
        }
        for (int c : pk.seq(pk.attr(n, "children"))) screenFromNode(pk, c, d, depth + 1);
    } else if (k == "SLPython") {
        for (auto& l : split(pk.pyCode(pk.attr(n, "code")), '\n'))
            if (!trim(l).empty()) d.python.push_back(trim(l));
    } else if (k == "SLIf" || k == "SLShowIf") {
        d.approximate = true;
        for (int e : pk.seq(pk.attr(n, "entries"))) screenFromNode(pk, pk.item(e, 1), d, depth + 1);
    } else if (k == "SLFor") {
        d.approximate = true;
        screenFromNode(pk, pk.attr(n, "block"), d, depth + 1);
    } else if (k == "SLUse") {
        d.uses.push_back(pk.str(pk.attr(n, "target")));
    } else if (k == "SLScreen" || k == "SLBlock" || k == "SLDefault") {
        for (int c : pk.seq(pk.attr(n, "children"))) screenFromNode(pk, c, d, depth + 1);
    }
}

// Screen language source (.rpy): button lines and the "action" that belongs to them.
void Converter::screenFromText(const std::string& src, ScreenDef& d) {
    std::vector<std::pair<int, std::string>> L;
    for (auto& raw : split(src, '\n')) {
        std::string t = trim(raw);
        if (t.empty() || t[0] == '#') continue;
        L.push_back(std::make_pair((int)raw.find_first_not_of(" \t"), t));
    }
    for (size_t i = 0; i < L.size(); i++) {
        std::string t = L[i].second;
        if (!t.empty() && t.back() == ':') t.pop_back();
        auto tk = lex(t);
        if (tk.empty()) continue;
        const std::string& w = tk[0].s;
        if (w == "for" || w == "if" || w == "elif" || w == "else" || w == "showif") d.approximate = true;
        if (w == "use" && tk.size() >= 2) d.uses.push_back(tk[1].s);
        if (w == "$") d.python.push_back(trim(t.substr(1)));
        if (w == "key" || w == "timer" || w == "add") {
            std::string rest = trim(t.substr(w.size()));
            size_t ap = rest.find(" action ");
            std::string a0 = trim(ap == std::string::npos ? rest : rest.substr(0, ap));
            std::string act = ap == std::string::npos ? "" : trim(rest.substr(ap + 8));
            if (w == "key" && !act.empty()) d.keys.push_back(std::make_pair(a0, act));
            if (w == "timer" && !act.empty()) d.timer = a0, d.timerAction = act;
            if (w == "add" && !a0.empty()) d.adds.push_back(a0);
        }
        if (w != "textbutton" && w != "imagebutton" && w != "button" && w != "hotspot") continue;
        ScreenButton b;
        std::string image, alt;
        // properties on this line and on deeper lines
        std::string props = t.substr(w.size());
        for (size_t j = i + 1; j < L.size() && L[j].first > L[i].first; j++) props += " " + L[j].second;
        auto pt = lex(props);
        if (w == "textbutton" && !pt.empty()) {
            if (pt[0].t == Tok::STR) b.label = pt[0].s;
            else if (pt.size() >= 3 && pt[0].s == "_" && pt[2].t == Tok::STR) b.label = pt[2].s;
        }
        if (w == "imagebutton" && !pt.empty() && pt[0].t == Tok::STR) image = pt[0].s;
        // keyword values run until the next known keyword
        static const char* kws[] = {"action", "alt", "idle", "hover", "auto", "xpos", "ypos", "xalign", "yalign",
                                    "pos", "align", "style", "focus_mask", "sensitive", "hovered", "unhovered",
                                    "selected", "text_style", "xysize", "background", "at", "padding", "clicked",
                                    "insensitive", "selected_idle", "selected_hover", "keysym", "tooltip"};
        size_t p = 0;
        while (p < pt.size()) {
            std::string key = pt[p].t == Tok::NAME ? pt[p].s : "";
            bool known = false;
            for (const char* k2 : kws)
                if (key == k2) known = true;
            if (!known) {
                p++;
                continue;
            }
            size_t q = p + 1;
            int depth = 0;
            std::string val;
            for (; q < pt.size(); q++) {
                if (pt[q].s == "(" || pt[q].s == "[") depth++;
                if (pt[q].s == ")" || pt[q].s == "]") depth--;
                bool stop = false;
                if (depth == 0 && pt[q].t == Tok::NAME)
                    for (const char* k2 : kws)
                        if (pt[q].s == k2) stop = true;
                if (stop) break;
                val += pt[q].t == Tok::STR ? "\"" + pt[q].s + "\"" : pt[q].s;
            }
            if (key == "action" || key == "clicked") b.action = val;
            else if (key == "alt") alt = val;
            else if ((key == "idle" || key == "auto") && image.empty()) image = val;
            p = q;
        }
        if (b.label.empty() && !alt.empty()) literalString(alt, b.label);
        if (b.label.empty() && w == "button") {
            for (size_t j = i + 1; j < L.size() && L[j].first > L[i].first; j++) {
                auto ct = lex(L[j].second);
                if (ct.size() >= 2 && ct[0].s == "text" && ct[1].t == Tok::STR) {
                    b.label = ct[1].s;
                    break;
                }
            }
        }
        if (b.label.empty() && !image.empty()) b.label = buttonLabelFromImage(image);
        if (!b.action.empty() && !b.label.empty()) d.buttons.push_back(b);
        else if (!b.action.empty()) d.approximate = true;
    }
}

// One screen action (or a list of them). Returns false if nothing could be done.
bool Converter::screenAction(const std::string& actionIn) {
    std::string a = trim(actionIn);
    if (a.size() >= 2 && a.front() == '[' && a.back() == ']') {
        // split the list at top-level commas
        std::string inner = a.substr(1, a.size() - 2), cur;
        int depth = 0;
        bool any = false;
        bool inStr = false;
        char q = 0;
        for (char c : inner) {
            if (inStr) {
                cur.push_back(c);
                if (c == q) inStr = false;
                continue;
            }
            if (c == '"' || c == '\'') inStr = true, q = c;
            if (c == '(' || c == '[') depth++;
            if (c == ')' || c == ']') depth--;
            if (c == ',' && depth == 0) {
                any |= screenAction(cur);
                cur.clear();
                continue;
            }
            cur.push_back(c);
        }
        if (!trim(cur).empty()) any |= screenAction(cur);
        return any;
    }
    auto t = lex(a);
    if (t.empty()) return false;
    const std::string& f = t[0].s;
    std::string arg0 = t.size() >= 3 && t[2].t == Tok::STR ? t[2].s : "";
    if (f == "Jump" && !arg0.empty()) {
        jumpTo(arg0);
        return true;
    }
    if (f == "Call" && !arg0.empty()) {
        callLabel(arg0);
        return true;
    }
    if (f == "Return") {
        std::string v = "1";
        if (t.size() >= 3 && t[2].s != ")") {
            size_t i = 2;
            pre_.clear();
            std::string out;
            if (valueSum(t, i, out)) {
                for (auto& p : pre_) line(p);
                v = out;
            } else {
                unsupported("screen Return value", a);
            }
        }
        line("setvar _return = " + v);
        return true;
    }
    if ((f == "SetVariable" || f == "SetField" || f == "ToggleVariable") && t.size() >= 4) {
        size_t i = 2;
        std::string target;
        if (f == "SetField") {
            // SetField(persistent, "x", v)
            std::string obj = t[2].s;
            if (t.size() < 6 || t[4].t != Tok::STR) return false;
            target = obj + "." + t[4].s;
            i = 6;
        } else {
            if (t[2].t != Tok::STR) return false;
            target = t[2].s;
            i = 4;
        }
        if (f == "ToggleVariable") return assignment(target + " = not " + target);
        std::string rhs;
        int depth = 0;
        for (; i < t.size(); i++) {
            if (t[i].s == "(") depth++;
            if (t[i].s == ")") {
                if (depth == 0) break;
                depth--;
            }
            rhs += t[i].t == Tok::STR ? "\"" + t[i].s + "\"" : t[i].s;
            rhs += " ";
        }
        if (assignment(target + " = " + rhs)) return true;
        unsupported("screen action", a);
        return false;
    }
    if (f == "NullAction" || f == "Hide" || f == "Show" || f == "Notify" || f == "With" || f == "Play" || f == "Stop" ||
        f == "SetScreenVariable" || f == "ToggleScreenVariable" || f == "Preference" || f == "ShowMenu")
        return true;
    unsupported("screen action", a);
    return false;
}

static bool standardScreen(const std::string& n) {
    static const char* names[] = {"say", "input", "choice", "quick_menu", "navigation", "main_menu", "game_menu",
                                  "about", "help", "keyboard_help", "mouse_help", "gamepad_help", "save", "load",
                                  "file_slots", "preferences", "history", "confirm", "skip_indicator", "notify",
                                  "nvl", "nvl_dialogue", "bubble", "ctc", "yesno_prompt"};
    for (const char* x : names)
        if (n == x) return true;
    return false;
}

// call screen: the buttons become a VNDS choice, their actions run in the branches.
bool Converter::callScreen(const std::string& name) {
    auto it = screens_.find(name);
    if (it == screens_.end()) {
        unsupported("call screen (not found)", name);
        return false;
    }
    ScreenDef d = it->second;
    for (size_t u = 0; u < d.uses.size() && u < 16; u++) {
        auto o = screens_.find(d.uses[u]);
        if (o == screens_.end()) continue;
        d.buttons.insert(d.buttons.end(), o->second.buttons.begin(), o->second.buttons.end());
        d.uses.insert(d.uses.end(), o->second.uses.begin(), o->second.uses.end());
        d.approximate |= o->second.approximate;
    }
    if (d.buttons.empty() && (!d.keys.empty() || !d.timerAction.empty())) return keyScreen(name, d);
    if (d.buttons.empty()) {
        unsupported("call screen without buttons", name);
        return false;
    }
    if (d.approximate) unsupported("call screen (conditions / loops flattened)", name);
    flushVisuals(0);
    std::string c;
    for (auto& b : d.buttons) {
        std::string o = convertText(b.label);
        std::replace(o.begin(), o.end(), '|', '/');
        c += (c.empty() ? "" : "|") + o;
    }
    line("choice " + c);
    std::string mv = strf("__m%d", ++counter_);
    line("setvar " + mv + " = selected");
    for (size_t i = 0; i < d.buttons.size(); i++) {
        line(strf("if %s == %d", mv.c_str(), (int)i + 1));
        screenAction(d.buttons[i].action);
        line("fi");
    }
    forgetView();
    return true;
}

// A screen that waits for a key press with a timer (a quick time event). VNDS has neither, so the
// player picks the key in a choice: the right key runs the key action, a wrong one the timer action.
// Keys computed from a variable with known values (set by a random pick) offer all those values.
bool Converter::keyScreen(const std::string& name, const ScreenDef& d) {
    forgetView();
    dirtyFull_ = true;  // redraw from the runtime state, dropping the previous round's picture
    flushVisuals(0);
    for (auto& a : d.adds) showDynamicImage(a);
    if (d.keys.empty()) {  // timer alone: wait, then act
        double secs = atof(d.timer.c_str());
        if (secs > 0) line(strf("delay %d", (int)lround(secs * 60)));
        screenAction(d.timerAction);
        forgetView();
        return true;
    }
    unsupported("key + timer screen (QTE as a choice)", name);
    const std::string& keyExpr = d.keys[0].first;
    std::string lit, var;
    std::vector<std::string> options;  // shown text
    std::vector<std::string> values;   // value of var that makes the option right
    if (literalString(keyExpr, lit)) {
        if (startsWith(lit, "K_")) lit = lit.substr(2);
        for (auto& c : lit) c = (char)toupper((unsigned char)c);
        options = {lit};
    } else {
        // the key is a variable, maybe set in the screen from another one: LoweredKey = "K_"+CurrentKey.lower()
        std::vector<std::string> cands = {keyExpr};
        for (auto& pl : d.python) {
            auto t = lex(pl);
            if (t.size() >= 3 && t[0].s == keyExpr && t[1].s == "=")
                for (size_t j = 2; j < t.size(); j++)
                    if (t[j].t == Tok::NAME) {
                        std::string n = t[j].s;
                        size_t dot = n.find('.');
                        cands.push_back(dot == std::string::npos ? n : n.substr(0, dot));
                    }
        }
        for (auto& c : cands)
            if (varValues_.count(c) && var.empty()) var = c;
        if (var.empty()) {
            unsupported("key screen (key not known)", keyExpr);
            options = {"..."};
        } else {
            values = varValues_[var];
            for (auto& v : values) {
                std::string o = v;
                if (startsWith(o, "K_")) o = o.substr(2);
                for (auto& c : o) c = (char)toupper((unsigned char)c);
                options.push_back(o);
            }
        }
    }
    std::string c;
    for (auto& o : options) {
        std::string x = convertText(o);
        std::replace(x.begin(), x.end(), '|', '/');
        c += (c.empty() ? "" : "|") + x;
    }
    if (values.empty() && !d.timerAction.empty()) c += "|...";
    line("choice " + c);
    int id = ++counter_;
    std::string mv = strf("__m%d", id), hit = strf("__q%d", id);
    line("setvar " + mv + " = selected");
    line("setvar " + hit + " = 0");
    if (values.empty()) {
        line("if " + mv + " == 1");
        line("setvar " + hit + " = 1");
        screenAction(d.keys[0].second);
        line("fi");
    } else {
        for (size_t i = 0; i < values.size(); i++) {
            line(strf("if %s == %d", mv.c_str(), (int)i + 1));
            line(strf("if %s == \"%s\"", varName(var).c_str(), values[i].c_str()));
            line("setvar " + hit + " = 1");
            screenAction(d.keys[0].second);
            line("fi");
            line("fi");
        }
    }
    if (!d.timerAction.empty()) {
        line("if " + hit + " == 0");
        screenAction(d.timerAction);
        line("fi");
    }
    forgetView();
    return true;
}

// add <expr> in a screen: a literal picture, or "[var].png" / "..." + var with known values.
void Converter::showDynamicImage(const std::string& expr) {
    std::string lit;
    std::vector<std::pair<std::string, std::string>> pics;  // condition value, file
    std::string var;
    if (literalString(expr, lit)) {
        pics.push_back(std::make_pair("", lit));
    } else {
        // join string literals and [var] interpolations: "[CurrentKey]"+".png"
        auto t = lex(expr);
        std::string pattern;
        for (auto& k : t) {
            if (k.t == Tok::STR) pattern += k.s;
            else if (k.s != "+") return;
        }
        size_t a = pattern.find('['), b = pattern.find(']');
        if (a == std::string::npos || b == std::string::npos || b < a) return;
        var = pattern.substr(a + 1, b - a - 1);
        if (!varValues_.count(var)) return;
        for (auto& v : varValues_[var]) pics.push_back(std::make_pair(v, pattern.substr(0, a) + v + pattern.substr(b + 1)));
    }
    for (auto& p : pics) {
        std::string f = findFile(p.second) ? p.second : findFile("images/" + p.second) ? "images/" + p.second : "";
        if (f.empty()) continue;
        ImageDef id;
        id.file = toLower(normPath(f));
        std::string file = fgPath(id, 1.0);
        int iw = 0, ih = 0;
        imageSize(id.file, iw, ih);
        int x = sc((w_ - iw) / 2.0), y = sc((h_ - ih) / 2.0);
        if (!var.empty()) line(strf("if %s == \"%s\"", varName(var).c_str(), p.first.c_str()));
        line(strf("setimg %s %d %d", file.c_str(), x, y));
        if (!var.empty()) line("fi");
    }
}

// ---------------------------------------------------------------- visuals

bool Converter::resolveImage(const std::vector<std::string>& name, const std::string& tag, const ImageDef*& out) {
    out = nullptr;
    auto it = byTag_.find(tag);
    if (it == byTag_.end()) return false;
    std::vector<std::string> want, neg;
    for (size_t i = 1; i < name.size(); i++) {
        if (!name[i].empty() && name[i][0] == '-') neg.push_back(name[i].substr(1));
        else want.push_back(name[i]);
    }
    const std::vector<std::string>& prev = attrs_[tag];
    int best = -1, bestScore = -100000;
    for (size_t idx : it->second) {
        const ImageDef& d = images_[idx];
        std::vector<std::string> has(d.name.begin() + 1, d.name.end());
        if (has == want && neg.empty()) {
            out = &d;
            return true;
        }
        bool ok = true;
        for (auto& w : want)
            if (std::find(has.begin(), has.end(), w) == has.end()) ok = false;
        for (auto& n : neg)
            if (std::find(has.begin(), has.end(), n) != has.end()) ok = false;
        if (!ok) continue;
        int score = 0;
        for (auto& h : has) {
            if (std::find(want.begin(), want.end(), h) != want.end()) continue;
            score += std::find(prev.begin(), prev.end(), h) != prev.end() ? 2 : -1;
        }
        if (score > bestScore) {
            bestScore = score;
            best = (int)idx;
        }
    }
    if (best < 0) return false;
    out = &images_[best];
    return true;
}

std::string Converter::bgPath(const ImageDef& d) {
    if (!d.color.empty()) return colorImage(d.color);
    return assetOut(0, d.file);
}

std::string Converter::fgPath(const ImageDef& d, double zoom) {
    if (!d.color.empty()) {
        unsupported("solid colour sprite", d.color);
        return "";
    }
    return assetOut(1, d.file, zoom);
}

int Converter::slotFor(const std::string& tag) {
    auto it = slots_.find(tag);
    if (it != slots_.end()) return it->second;
    int s = (int)slots_.size() + 1;
    slots_[tag] = s;
    return s;
}

void Converter::forgetView() {
    known_ = false;
    sprites_.clear();
    pendingAdds_.clear();
    dirtyFull_ = false;
}

// Writes pending scene changes. Runtime variables (__bg, __iN/__xN/__yN/__vN) always
// hold the true state, so after a label (where several paths meet) the picture can be
// rebuilt from them; inside straight-line code the known state is written directly.
void Converter::flushVisuals(int fade) {
    bool full = dirtyFull_ || (fade > 0 && !pendingAdds_.empty());
    if (!full && pendingAdds_.empty()) return;
    if (full) {
        if (known_) {
            line(strf("bgload %s %d", bg_.c_str(), fade));
            for (auto& s : sprites_) line(strf("setimg %s %d %d", s.file.c_str(), s.x, s.y));
        } else {
            line(strf("bgload $__bg %d", fade));
            for (auto& kv : slots_) {
                int k = kv.second;
                line(strf("if __v%d == 1", k));
                line(strf("setimg $__i%d $__x%d $__y%d", k, k, k));
                line("fi");
            }
        }
    } else {
        for (auto& s : pendingAdds_) line(strf("setimg %s %d %d", s.file.c_str(), s.x, s.y));
    }
    dirtyFull_ = false;
    pendingAdds_.clear();
}

static int transitionFrames(const std::string& expr) {
    std::string e = trim(expr);
    if (e.empty() || e == "None") return 0;
    if (e == "fade") return 45;
    if (e == "dissolve") return 30;
    size_t p = e.find('(');
    if (p != std::string::npos) {
        double secs = atof(e.c_str() + p + 1);
        if (secs > 0) return std::max(1, std::min(240, (int)lround(secs * 60)));
    }
    return 30;
}

void Converter::showScene(Pickle& pk, int node, bool scene) {
    int imspec = pk.attr(node, "imspec");
    if (scene) {
        for (auto& kv : slots_) line(strf("setvar __v%d = 0", kv.second));
        sprites_.clear();
        pendingAdds_.clear();
        known_ = true;
        dirtyFull_ = true;
        if (pk.isNone(imspec) || imspec < 0) {  // "scene" alone: empty master layer
            bg_ = colorImage("#000000");
            line("setvar __bg = \"" + bg_ + "\"");
            return;
        }
    }
    size_t n = pk.len(imspec);
    std::vector<std::string> name;
    for (int p : pk.seq(pk.item(imspec, 0))) name.push_back(pk.str(p));
    std::string expression, tag;
    int atList = -1;
    if (n >= 6) {
        if (!pk.isNone(pk.item(imspec, 1))) expression = pk.str(pk.item(imspec, 1));
        if (!pk.isNone(pk.item(imspec, 2))) tag = pk.str(pk.item(imspec, 2));
        atList = pk.item(imspec, 3);
        std::string layer = pk.str(pk.item(imspec, 4));
        if (!layer.empty() && layer != "master") unsupported("layer", layer);
    } else if (n >= 2) {
        atList = pk.item(imspec, 1);
    }
    int atl = pk.attr(node, "atl");
    bool hasAtl = atl >= 0 && !pk.isNone(atl);
    const ImageDef* def = nullptr;
    ImageDef exprDef;
    if (!expression.empty()) {
        std::string s;
        if (literalString(expression, s) && (findFile(s) || findFile("images/" + s))) {
            exprDef.file = toLower(normPath(findFile(s) ? s : "images/" + s));
            exprDef.name = {tag.empty() ? exprDef.file : tag};
            def = &exprDef;
            if (tag.empty()) tag = exprDef.file;
        } else {
            unsupported("show expression", expression);
            return;
        }
    } else {
        if (name.empty()) return;
        std::string rest, lit;
        for (size_t i = 1; i < name.size(); i++) rest += (rest.empty() ? "" : " ") + name[i];
        // show text "...": centered text on screen; VNDS shows it as a line of narration
        if (name[0] == "text" && !scene && literalString(rest, lit)) {
            flushVisuals(0);
            std::string l = convertText(lit);
            if (!l.empty() && (l[0] == '~' || l[0] == '!' || l[0] == '@')) l = " " + l;
            beepLine("");
            line("text " + l);
            st_.says++;
            return;
        }
        // show image "file.png"
        if (name[0] == "image" && literalString(rest, lit) && (findFile(lit) || findFile("images/" + lit))) {
            exprDef.file = toLower(normPath(findFile(lit) ? lit : "images/" + lit));
            exprDef.name = {tag.empty() ? "image" : tag};
            def = &exprDef;
            if (tag.empty()) tag = "image";
        }
        if (tag.empty()) tag = name[0];
        if (def) {
        } else if (name.size() == 1 && name[0] == "black") {
            exprDef.color = "#000000";
            exprDef.name = name;
            def = &exprDef;
        } else if (!resolveImage(name, name[0], def)) {
            std::string full;
            for (auto& p : name) full += (full.empty() ? "" : " ") + p;
            unsupported("image not found", full);
            return;
        }
    }
    attrs_[tag] = std::vector<std::string>(def->name.begin() + (def->name.empty() ? 0 : 1), def->name.end());

    if (scene || tag == lastSceneTag_) {
        if (scene) lastSceneTag_ = tag;
        bg_ = bgPath(*def);
        line("setvar __bg = \"" + bg_ + "\"");
        dirtyFull_ = true;
        return;
    }
    // placement: kept from the last show of this tag unless an at list or ATL is given
    Place pl = spritePlace_.count(tag) ? spritePlace_[tag] : Place();
    if (pk.len(atList) > 0 || hasAtl) {
        pl = Place();
        for (int a : pk.seq(atList)) applyAt(pl, pk.str(a), 0);
        if (hasAtl) {
            AtlInfo info;
            atlFromValue(pk, atl, info);
            applyAtl(pl, info, 0);
        }
    }
    spritePlace_[tag] = pl;
    double zoom = def->zoom * pl.zoom;
    std::string file = fgPath(*def, zoom);
    if (file.empty()) return;
    int iw = 0, ih = 0;
    if (!def->file.empty() && !imageSize(def->file, iw, ih)) unsupported("image size unknown", def->file);
    double w = iw * zoom, h = ih * zoom;
    double x = (pl.xposPx ? pl.xpos : pl.xpos * w_) - (pl.xanchorPx ? pl.xanchor : pl.xanchor * w) + pl.xoff;
    double y = (pl.yposPx ? pl.ypos : pl.ypos * h_) - (pl.yanchorPx ? pl.yanchor : pl.yanchor * h) + pl.yoff;
    Sprite sp;
    sp.tag = tag;
    sp.file = file;
    sp.x = sc(x);
    sp.y = sc(y);
    int k = slotFor(tag);
    line(strf("setvar __i%d = \"%s\"", k, file.c_str()));
    line(strf("setvar __x%d = %d", k, sp.x));
    line(strf("setvar __y%d = %d", k, sp.y));
    line(strf("setvar __v%d = 1", k));
    bool replaced = false;
    for (auto& s : sprites_)
        if (s.tag == tag) {
            s = sp;
            replaced = true;
        }
    if (!replaced) sprites_.push_back(sp);
    if (!known_ || replaced) dirtyFull_ = true;
    else pendingAdds_.push_back(sp);
}

void Converter::hide(Pickle& pk, int node) {
    int imspec = pk.attr(node, "imspec");
    std::vector<std::string> name;
    for (int p : pk.seq(pk.item(imspec, 0))) name.push_back(pk.str(p));
    std::string tag;
    if (pk.len(imspec) >= 6 && !pk.isNone(pk.item(imspec, 2))) tag = pk.str(pk.item(imspec, 2));
    if (tag.empty() && !name.empty()) tag = name[0];
    if (tag.empty() || (tag == "text" && !slots_.count("text"))) return;
    if (tag == lastSceneTag_) {
        bg_ = colorImage("#000000");
        line("setvar __bg = \"" + bg_ + "\"");
        dirtyFull_ = true;
        return;
    }
    line(strf("setvar __v%d = 0", slotFor(tag)));
    for (size_t i = 0; i < sprites_.size(); i++)
        if (sprites_[i].tag == tag) sprites_.erase(sprites_.begin() + i--);
    for (size_t i = 0; i < pendingAdds_.size(); i++)
        if (pendingAdds_[i].tag == tag) pendingAdds_.erase(pendingAdds_.begin() + i--);
    dirtyFull_ = true;
}

// ---------------------------------------------------------------- conditions

int addCond(std::vector<CondExpr>& v, const CondExpr& c) {
    v.push_back(c);
    return (int)v.size() - 1;
}

static std::vector<CondExpr> gCond;  // scratch, reset per condition

// Value expressions for VNDS, which only has "setvar x =|+|- value". Sums and
// differences of variables and literals, multiplication by a small constant and
// renpy.random.randint() are computed into temporaries (__eN) by lines collected in
// pre_; the result is a single VNDS operand. Returns 0 on failure, 1 number, 2 string.
int Converter::valueAtom(const std::vector<Tok>& t, size_t& i, std::string& out) {
    if (i >= t.size()) return 0;
    const Tok& k = t[i];
    if (k.t == Tok::OP && k.s == "(") {
        i++;
        int r = valueSum(t, i, out);
        if (!r || i >= t.size() || t[i].s != ")") return 0;
        i++;
        return r;
    }
    if (k.t == Tok::OP && k.s == "-") {
        i++;
        std::string x;
        int r = valueAtom(t, i, x);
        if (r != 1) return 0;
        if (!x.empty() && std::isdigit((unsigned char)x[0])) {
            out = "-" + x;
            return 1;
        }
        std::string tmp = strf("__e%d", ++tmp_);
        pre_.push_back("setvar " + tmp + " = 0");
        pre_.push_back("setvar " + tmp + " - " + x);
        out = tmp;
        return 1;
    }
    if (k.t == Tok::NAME) {
        if (k.s == "True") out = "1";
        else if (k.s == "False" || k.s == "None") out = "0";
        else if ((k.s == "renpy.random.randint" || k.s == "random.randint") && i + 5 < t.size() && t[i + 1].s == "(" &&
                 t[i + 3].s == "," && t[i + 5].s == ")") {
            std::string lo, hi;
            size_t j = i + 2;
            if (valueAtom(t, j, lo) != 1) return 0;
            j = i + 4;
            if (valueAtom(t, j, hi) != 1) return 0;
            std::string tmp = strf("__e%d", ++tmp_);
            pre_.push_back("random " + tmp + " " + lo + " " + hi);
            out = tmp;
            i += 6;
            return 1;
        } else if (k.s == "renpy.seen_label" && i + 3 < t.size() && t[i + 1].s == "(" && t[i + 2].t == Tok::STR &&
                   t[i + 3].s == ")") {
            seenUsed_ = true;
            out = "__seen_" + t[i + 2].s;
            i += 4;
            return 1;
        } else out = varName(k.s);
        i++;
        if (i < t.size() && (t[i].s == "(" || t[i].s == "[")) return 0;  // other calls / indexing
        return 1;
    }
    if (k.t == Tok::NUM) {
        if (k.s.find('.') != std::string::npos || k.s.find_first_not_of("0123456789") != std::string::npos) return 0;
        out = k.s;
        i++;
        return 1;
    }
    if (k.t == Tok::STR) {
        if (k.s.find('"') != std::string::npos || k.s.find('\n') != std::string::npos) return 0;
        out = "\"" + k.s + "\"";
        i++;
        return 2;
    }
    return 0;
}

int Converter::valueTerm(const std::vector<Tok>& t, size_t& i, std::string& out) {
    // k * x  or  x * k  with a small constant k
    if (i + 1 < t.size() && t[i].t == Tok::NUM && t[i + 1].s == "*") {
        int k = atoi(t[i].s.c_str());
        i += 2;
        std::string x;
        if (valueAtom(t, i, x) != 1 || k < 0 || k > 32) return 0;
        out = multiply(x, k);
        return 1;
    }
    int r = valueAtom(t, i, out);
    while (r == 1 && i + 1 < t.size() && t[i].s == "*" && t[i + 1].t == Tok::NUM) {
        int k = atoi(t[i + 1].s.c_str());
        if (k < 0 || k > 32 || t[i + 1].s.find('.') != std::string::npos) return 0;
        i += 2;
        out = multiply(out, k);
    }
    if (i < t.size() && (t[i].s == "*" || t[i].s == "/" || t[i].s == "//" || t[i].s == "%" || t[i].s == "**")) return 0;
    return r;
}

std::string Converter::multiply(const std::string& x, int k) {
    std::string tmp = strf("__e%d", ++tmp_);
    pre_.push_back("setvar " + tmp + " = 0");
    for (int n = 0; n < k; n++) pre_.push_back("setvar " + tmp + " + " + x);
    return tmp;
}

int Converter::valueSum(const std::vector<Tok>& t, size_t& i, std::string& out) {
    int r = valueTerm(t, i, out);
    if (!r) return 0;
    if (i >= t.size() || (t[i].s != "+" && t[i].s != "-")) return r;
    std::string tmp = strf("__e%d", ++tmp_);
    pre_.push_back("setvar " + tmp + " = " + out);
    while (i < t.size() && (t[i].s == "+" || t[i].s == "-")) {
        char op = t[i].s[0];
        i++;
        std::string b;
        int rb = valueTerm(t, i, b);
        if (!rb) return 0;
        if (rb == 2) r = 2;
        if (op == '-' && r == 2) return 0;
        pre_.push_back("setvar " + tmp + " " + op + " " + b);
    }
    out = tmp;
    return r;
}

int Converter::parseOperand(const std::vector<Tok>& t, size_t& i, std::string& out) { return valueSum(t, i, out); }

// level 0 = or, 1 = and, 2 = not, 3 = comparison
int Converter::parseCond(const std::vector<Tok>& t, size_t& i, int level) {
    if (level == 0 || level == 1) {
        const char* kw = level == 0 ? "or" : "and";
        int l = parseCond(t, i, level + 1);
        if (l < 0) return -1;
        while (i < t.size() && t[i].t == Tok::NAME && t[i].s == kw) {
            i++;
            int r = parseCond(t, i, level + 1);
            if (r < 0) return -1;
            CondExpr c;
            c.t = level == 0 ? CondExpr::OR : CondExpr::AND;
            c.l = l;
            c.r = r;
            l = addCond(gCond, c);
        }
        return l;
    }
    if (level == 2) {
        if (i < t.size() && t[i].t == Tok::NAME && t[i].s == "not") {
            i++;
            int x = parseCond(t, i, 2);
            if (x < 0) return -1;
            CondExpr c;
            c.t = CondExpr::NOT;
            c.l = x;
            return addCond(gCond, c);
        }
        return parseCond(t, i, 3);
    }
    if (i < t.size() && t[i].s == "(") {
        i++;
        int x = parseCond(t, i, 0);
        if (x < 0 || i >= t.size() || t[i].s != ")") return -1;
        i++;
        return x;
    }
    CondExpr c;
    c.t = CondExpr::CMP;
    // renpy.random.random() < 0.3  ->  random 0..999 < 300
    if (i + 4 < t.size() && t[i].s == "renpy.random.random" && t[i + 1].s == "(" && t[i + 2].s == ")" &&
        (t[i + 3].s == "<" || t[i + 3].s == "<=" || t[i + 3].s == ">" || t[i + 3].s == ">=") && t[i + 4].t == Tok::NUM) {
        std::string tmp = strf("__e%d", ++tmp_);
        pre_.push_back("random " + tmp + " 0 999");
        c.a = tmp;
        c.op = t[i + 3].s;
        c.b = std::to_string((int)lround(atof(t[i + 4].s.c_str()) * 1000));
        i += 5;
        return addCond(gCond, c);
    }
    int ka = parseOperand(t, i, c.a);
    if (!ka) return -1;
    // x in [a, b] / x not in (a, b)
    bool notIn = i + 1 < t.size() && t[i].s == "not" && t[i + 1].s == "in";
    if (i < t.size() && (t[i].s == "in" || notIn)) {
        i += notIn ? 2 : 1;
        if (i >= t.size() || (t[i].s != "[" && t[i].s != "(")) return -1;
        std::string close = t[i].s == "[" ? "]" : ")";
        i++;
        int acc = -1;
        while (i < t.size() && t[i].s != close) {
            CondExpr e;
            e.t = CondExpr::CMP;
            e.a = c.a;
            e.op = notIn ? "!=" : "==";
            int kb = parseOperand(t, i, e.b);
            if (!kb) return -1;
            if (kb == 2 && ka != 2) std::swap(e.a, e.b);
            int idx = addCond(gCond, e);
            if (acc < 0) acc = idx;
            else {
                CondExpr j;
                j.t = notIn ? CondExpr::AND : CondExpr::OR;
                j.l = acc;
                j.r = idx;
                acc = addCond(gCond, j);
            }
            if (i < t.size() && t[i].s == ",") i++;
        }
        if (i >= t.size() || acc < 0) return -1;
        i++;
        return acc;
    }
    std::string op;
    if (i < t.size()) {
        const std::string& s = t[i].s;
        if (s == "==" || s == "!=" || s == "<" || s == ">" || s == "<=" || s == ">=") op = s;
        else if (t[i].t == Tok::NAME && s == "is") {
            op = "==";
            if (i + 1 < t.size() && t[i + 1].s == "not") {
                op = "!=";
                i++;
            }
        }
    }
    if (op.empty()) {
        if (c.a == "1" || c.a == "0") {
            c.t = CondExpr::CONST;
            c.value = c.a == "1";
            return addCond(gCond, c);
        }
        // truthiness: unset variables are 0 in VNDS
        c.op = "!=";
        c.b = "0";
        return addCond(gCond, c);
    }
    i++;
    c.op = op;
    int kb = parseOperand(t, i, c.b);
    if (!kb) return -1;
    if (ka == 2 && kb != 2) std::swap(c.a, c.b);  // VNDS needs a single token on the left
    if (ka == 2) {
        if (c.op == "<") c.op = ">";
        else if (c.op == ">") c.op = "<";
        else if (c.op == "<=") c.op = ">=";
        else if (c.op == ">=") c.op = "<=";
    }
    return addCond(gCond, c);
}

// Sets `flag` to 1 if the expression is true, else 0.
void Converter::emitCond(int e, const std::string& flag) {
    const CondExpr c = gCond[e];
    switch (c.t) {
        case CondExpr::CMP:
            line("setvar " + flag + " = 0");
            line("if " + c.a + " " + c.op + " " + c.b);
            line("setvar " + flag + " = 1");
            line("fi");
            break;
        case CondExpr::CONST:
            line(strf("setvar %s = %d", flag.c_str(), c.value ? 1 : 0));
            break;
        case CondExpr::AND:
        case CondExpr::OR:
            emitCond(c.l, flag);
            line("if " + flag + (c.t == CondExpr::AND ? " == 1" : " == 0"));
            emitCond(c.r, flag);
            line("fi");
            break;
        case CondExpr::NOT:
            emitCond(c.l, flag);
            line("setvar " + flag + " - 1");
            line("if " + flag + " == -1");
            line("setvar " + flag + " = 1");
            line("fi");
            break;
        default:
            line("setvar " + flag + " = 0");
    }
}

// Emits whatever is needed and returns the "if ..." line that opens the true branch.
bool Converter::compileCond(const std::string& expr, std::string& ifLine) {
    gCond.clear();
    pre_.clear();
    auto t = lex(expr);
    size_t i = 0;
    int e = parseCond(t, i, 0);
    if (e < 0 || i != t.size()) {
        unsupported("condition (treated as false)", expr);
        ifLine = "if 1 == 0";
        return false;
    }
    for (auto& l : pre_) line(l);
    pre_.clear();
    const CondExpr& c = gCond[e];
    if (c.t == CondExpr::CMP) {
        ifLine = "if " + c.a + " " + c.op + " " + c.b;
    } else if (c.t == CondExpr::CONST) {
        ifLine = c.value ? "if 1 == 1" : "if 1 == 0";
    } else if (c.t == CondExpr::NOT && gCond[c.l].t == CondExpr::CMP && gCond[c.l].op == "!=" && gCond[c.l].b == "0") {
        ifLine = "if " + gCond[c.l].a + " == 0";
    } else {
        emitCond(e, "__f");
        ifLine = "if __f == 1";
    }
    return true;
}

// ---------------------------------------------------------------- statements

void Converter::jumpTo(const std::string& label) {
    flushVisuals(0);
    auto it = labelFile_.find(label);
    if (it == labelFile_.end()) {
        unsupported("jump to unknown label (game ends)", label);
        line("jump main.scr __end");
        return;
    }
    st_.jumps++;
    if (it->second == scr_) line("goto " + label);
    else line("jump " + it->second + " " + label);
}

// VNDS has no call stack: return points live in __rfN / __rlN, __sp is the depth.
void Converter::callLabel(const std::string& label) {
    flushVisuals(0);
    auto it = labelFile_.find(label);
    if (it == labelFile_.end()) {
        unsupported("call of unknown label (skipped)", label);
        return;
    }
    st_.calls++;
    std::string ret = strf("__cr%d", ++counter_);
    line("setvar __sp + 1");
    for (int d = 1; d <= kMaxCallDepth; d++) {
        line(strf("if __sp == %d", d));
        line(strf("setvar __rf%d = \"%s\"", d, scr_.c_str()));
        line(strf("setvar __rl%d = \"%s\"", d, ret.c_str()));
        line("fi");
    }
    line("jump " + it->second + " " + label);
    line("label " + ret);
    forgetView();
}

// Sounds of a character's voice callback: the audio files (or lists of them) named in the
// callback's body, in the branch for its partial() argument when there is one.
std::vector<std::string> Converter::beepsFor(const std::string& who) {
    auto c = chars_.find(who);
    if (c == chars_.end() || c->second.cbFunc.empty()) return {};
    Character& ch = c->second;
    if (ch.beepsResolved) return ch.beeps;
    ch.beepsResolved = true;
    auto fb = funcBodies_.find(ch.cbFunc);
    if (fb == funcBodies_.end()) return {};
    const std::vector<PyLine>& B = fb->second;
    size_t from = 0, to = B.size();
    if (!ch.cbArg.empty()) {
        from = to;
        for (size_t i = 0; i < B.size() && from == B.size(); i++) {
            auto t = lex(B[i].text);
            if (t.empty() || (t[0].s != "if" && t[0].s != "elif")) continue;
            bool eq = false, arg = false;
            for (auto& k : t) {
                if (k.s == "==") eq = true;
                if (k.t == Tok::STR && k.s == ch.cbArg) arg = true;
            }
            if (eq && arg) {
                from = i + 1;
                to = from;
                while (to < B.size() && B[to].indent > B[i].indent) to++;
            }
        }
    }
    std::vector<std::string> files;
    for (size_t i = from; i < to && files.empty(); i++)
        for (auto& k : lex(B[i].text)) {
            if (k.t == Tok::STR && isAudioExt(fileExt(k.s))) files.push_back(k.s);
            if (k.t == Tok::NAME && strLists_.count(k.s))
                for (auto& f : strLists_[k.s])
                    if (isAudioExt(fileExt(f))) files.push_back(f);
        }
    for (auto& f : files) {
        std::string p = audioPath("\"" + f + "\"");
        if (!p.empty() && std::find(ch.beeps.begin(), ch.beeps.end(), p) == ch.beeps.end()) ch.beeps.push_back(p);
    }
    return ch.beeps;
}

// "beep" line before a line of dialogue when the speaker's voice changes.
void Converter::beepLine(const std::string& who) {
    if (anyBeeps_ < 0) {
        anyBeeps_ = 0;
        for (auto& kv : chars_)
            if (!beepsFor(kv.first).empty()) anyBeeps_ = 1;
    }
    if (!anyBeeps_) return;
    std::string want;
    for (auto& p : beepsFor(who)) want += (want.empty() ? "" : " ") + p;
    if (want.empty()) want = "~";
    if (want == lastBeep_) return;
    line("beep " + want);
    lastBeep_ = want;
}

void Converter::say(Pickle& pk, int node) {
    std::string who = pk.str(pk.attr(node, "who"));
    std::string what = pk.str(pk.attr(node, "what"));
    // say attributes:  e happy "Hello"  -> show the speaker's image with those attributes
    int attrs = pk.attr(node, "attributes");
    if (!who.empty() && pk.len(attrs) > 0) {
        auto c = chars_.find(who);
        if (c != chars_.end() && !c->second.image.empty()) {
            std::vector<std::string> name = {c->second.image};
            for (int a : pk.seq(attrs)) name.push_back(pk.str(a));
            const ImageDef* d = nullptr;
            bool visible = false;
            for (auto& s : sprites_)
                if (s.tag == name[0]) visible = true;
            if (resolveImage(name, name[0], d) && (visible || !known_)) {
                attrs_[name[0]] = std::vector<std::string>(d->name.begin() + 1, d->name.end());
                std::string file = fgPath(*d, d->zoom * (spritePlace_.count(name[0]) ? spritePlace_[name[0]].zoom : 1.0));
                int k = slotFor(name[0]);
                line(strf("setvar __i%d = \"%s\"", k, file.c_str()));
                for (auto& s : sprites_)
                    if (s.tag == name[0]) s.file = file;
                dirtyFull_ = true;
            }
        }
    }
    flushVisuals(0);
    std::string text = convertText(what);
    std::string speaker;
    if (!who.empty() && who != "narrator" && who != "extend") {
        auto c = chars_.find(who);
        if (c != chars_.end()) speaker = convertText(c->second.name);
        else if (who[0] == '"' || who[0] == '\'') {
            std::string s;
            if (literalString(who, s)) speaker = convertText(s);
        } else {
            speaker = who;  // unknown character object: show its variable name
            unsupported("unknown speaker", who);
        }
    }
    if (who == "extend") unsupported("extend (shown as a new line)", what);
    std::string l = speaker.empty() ? text : speaker + ": " + text;
    if (!l.empty() && (l[0] == '~' || l[0] == '!' || l[0] == '@')) l = " " + l;
    beepLine(who);
    line("text " + l);
    st_.says++;
}

void Converter::menu(Pickle& pk, int node) {
    flushVisuals(0);
    st_.menus++;
    int id = ++counter_;
    std::vector<std::string> opts;
    std::vector<int> blocks;
    std::string caption;
    if (!pk.isNone(pk.attr(node, "set")) && pk.attr(node, "set") >= 0) unsupported("menu set", "");
    for (int it : pk.seq(pk.attr(node, "items"))) {
        std::string label = pk.str(pk.item(it, 0));
        std::string cond = trim(pk.str(pk.item(it, 1)));
        int blk = pk.item(it, 2);
        if (pk.isNone(blk)) {
            caption = label;
            continue;
        }
        if (!cond.empty() && cond != "True") unsupported("menu choice condition (always shown)", cond);
        std::string o = convertText(label);
        std::replace(o.begin(), o.end(), '|', '/');
        opts.push_back(o);
        blocks.push_back(blk);
    }
    if (!caption.empty()) line("text @" + convertText(caption));
    std::string c;
    for (auto& o : opts) c += (c.empty() ? "" : "|") + o;
    line("choice " + c);
    std::string mv = strf("__m%d", id);
    line("setvar " + mv + " = selected");
    for (size_t i = 0; i < blocks.size(); i++) {
        line(strf("if %s == %d", mv.c_str(), (int)i + 1));
        forgetView();
        block(pk, blocks[i]);
        flushVisuals(0);
        line("fi");
    }
    forgetView();
}

void Converter::ifStmt(Pickle& pk, int node) {
    flushVisuals(0);
    std::string taken = strf("__c%d", ++counter_);
    int entries = pk.attr(node, "entries");
    size_t n = pk.len(entries);
    if (n > 1) line("setvar " + taken + " = 0");
    for (size_t i = 0; i < n; i++) {
        int e = pk.item(entries, i);
        std::string cond = trim(pk.pyCode(pk.item(e, 0)));
        int blk = pk.item(e, 1);
        if (i > 0) line("if " + taken + " == 0");
        std::string ifl;
        compileCond(cond, ifl);
        line(ifl);
        if (n > 1) line("setvar " + taken + " = 1");
        bool wasKnown = known_;
        std::string bg = bg_;
        std::vector<Sprite> sp = sprites_;
        block(pk, blk);
        flushVisuals(0);
        known_ = wasKnown;
        bg_ = bg;
        sprites_ = sp;
        line("fi");
        if (i > 0) line("fi");
    }
    forgetView();
}

void Converter::whileStmt(Pickle& pk, int node) {
    flushVisuals(0);
    std::string top = strf("__w%d", ++counter_);
    forgetView();
    line("label " + top);
    std::string ifl;
    compileCond(trim(pk.pyCode(pk.attr(node, "condition"))), ifl);
    line(ifl);
    block(pk, pk.attr(node, "block"));
    flushVisuals(0);
    line("goto " + top);
    line("fi");
    forgetView();
}

// target = one of values, at random.
bool Converter::randomPick(const std::string& target, const std::vector<std::string>& values, const char* cmd) {
    std::string v = varName(target), r = strf("__r%d", ++counter_);
    line(strf("random %s 1 %d", r.c_str(), (int)values.size()));
    for (size_t j = 0; j < values.size(); j++) {
        std::string x = values[j];
        if (x.find('"') != std::string::npos) return false;
        line(strf("if %s == %d", r.c_str(), (int)j + 1));
        line(strf("%s %s = \"%s\"", cmd, v.c_str(), x.c_str()));
        line("fi");
    }
    std::vector<std::string>& vv = varValues_[target];
    vv.clear();
    for (auto& x : values)
        if (std::find(vv.begin(), vv.end(), x) == vv.end()) vv.push_back(x);
    return true;
}

bool Converter::assignment(const std::string& l) {
    auto t = lex(l);
    if (t.size() < 3 || t[0].t != Tok::NAME) return false;
    std::string op = t[1].s;
    if (op != "=" && op != "+=" && op != "-=" && op != "*=") return false;
    bool global = startsWith(t[0].s, "persistent.");
    if (t[0].s.find('.') != std::string::npos && !global && !startsWith(t[0].s, "store.")) return false;
    std::string v = varName(t[0].s);
    const char* cmd = global ? "gsetvar" : "setvar";
    pre_.clear();
    gCond.clear();
    std::vector<Tok> rhs(t.begin() + 2, t.end());
    if (op == "=" && rhs.size() >= 4 && rhs[0].s == "renpy.call_screen" && rhs[2].t == Tok::STR) {
        callScreen(rhs[2].s);
        line(strf("%s %s = _return", cmd, v.c_str()));
        return true;
    }
    if (op == "=" && rhs.size() == 3 && rhs[0].t == Tok::NAME && rhs[1].s == "(" && rhs[2].s == ")" &&
        randomFuncs_.count(rhs[0].s))
        return randomPick(t[0].s, randomFuncs_[rhs[0].s], cmd);
    if (op == "=" && rhs.size() >= 4 && (rhs[0].s == "random.choice" || rhs[0].s == "renpy.random.choice") &&
        rhs[2].s == "[") {
        std::vector<std::string> vals;
        for (size_t j = 3; j < rhs.size() && rhs[j].s != "]"; j++) {
            if (rhs[j].t == Tok::STR) vals.push_back(rhs[j].s);
            else if (rhs[j].s != ",") return false;
        }
        if (!vals.empty()) return randomPick(t[0].s, vals, cmd);
    }
    if (op == "=" && rhs.size() == 1 && rhs[0].t == Tok::NAME && varValues_.count(rhs[0].s))
        varValues_[t[0].s] = varValues_[rhs[0].s];
    // name = renpy.input(...): no keyboard in VNDS scripts, use the default
    if (op == "=" && !rhs.empty() && rhs[0].s == "renpy.input") {
        std::string def = "Player";
        for (size_t i = 0; i + 2 < rhs.size(); i++)
            if (rhs[i].s == "default" && rhs[i + 1].s == "=" && rhs[i + 2].t == Tok::STR) def = rhs[i + 2].s;
        unsupported("renpy.input (default name used)", def);
        line(strf("%s %s = \"%s\"", cmd, v.c_str(), def.c_str()));
        return true;
    }
        if (op == "*=") {
        if (rhs.size() != 1 || rhs[0].t != Tok::NUM) return false;
        std::string x = multiply(v, atoi(rhs[0].s.c_str()));
        for (auto& p : pre_) line(p);
        line(strf("%s %s = %s", cmd, v.c_str(), x.c_str()));
        return true;
    }
    size_t i = 0;
    std::string val;
    int k = valueSum(rhs, i, val);
    if (k && i == rhs.size()) {
        for (auto& p : pre_) line(p);
        line(strf("%s %s %c %s", cmd, v.c_str(), op[0], val.c_str()));
        return true;
    }
    if (op != "=") return false;
    // boolean expression: x = a > 3 and not b
    pre_.clear();
    gCond.clear();
    i = 0;
    int e = parseCond(rhs, i, 0);
    if (e < 0 || i != rhs.size()) return false;
    for (auto& p : pre_) line(p);
    emitCond(e, "__f");
    line(strf("%s %s = __f", cmd, v.c_str()));
    return true;
}

// Python calls that only touch the interface: nothing to do in a VNDS script.
static bool ignorablePython(const std::string& f) {
    static const char* names[] = {"renpy.notify", "renpy.block_rollback", "renpy.fix_rollback", "renpy.save_persistent",
                                  "_window_hide", "_window_show", "renpy.choice_for_skipping", "renpy.checkpoint",
                                  "renpy.retain_after_load", "renpy.end_replay", "renpy.restart_interaction",
                                  "renpy.free_memory", "renpy.music.set_volume", "renpy.sound.set_volume",
                                  "renpy.music.set_pause", "renpy.hide_screen", "renpy.suspend_rollback",
                                  "renpy.force_autosave", "renpy.take_screenshot", "renpy.clear_game_runtime",
                                  "renpy.set_return_stack", "renpy.dynamic", "renpy.pop_call", "_dismiss_pause",
                                  "renpy.mark_label_seen", "renpy.mark_image_seen", "renpy.vibrate", "achievement.grant",
                                  "achievement.sync", "renpy.block_rollback", "renpy.rollback", "renpy.unlink_save",
                                  "renpy.save", "preferences.set_volume", "renpy.game.preferences"};
    for (const char* n : names)
        if (f == n || startsWith(f, std::string(n) + ".")) return true;
    return startsWith(f, "config.") || startsWith(f, "preferences.") || startsWith(f, "gui.") || startsWith(f, "style.") ||
           startsWith(f, "_preferences.") || startsWith(f, "quick_menu") || startsWith(f, "_skipping") ||
           startsWith(f, "_rollback") || startsWith(f, "_game_menu_screen");
}

bool Converter::pythonLine(const std::string& l) {
    if (assignment(l)) return true;
    auto t = lex(l);
    if (t.empty()) return true;
    const std::string& f = t[0].s;
    if (f == "pass" || f == "import" || f == "from" || f == "global" || f == "nonlocal") return true;
    if (ignorablePython(f)) return true;
    if (t.size() >= 2 && t[1].s == "=" && ignorablePython(f)) return true;
    if (f == "renpy.movie_cutscene") {
        std::string file;
        const GameFile* gf = nullptr;
        if (t.size() >= 3 && t[2].t == Tok::STR) {
            file = t[2].s;
            gf = findFile(file);
            if (!gf) gf = findFile("video/" + file), file = "video/" + file;
        }
        if (!opt_.videos || !gf) {
            unsupported(gf ? "video (skipped)" : "video file missing", l);
            return true;
        }
        flushVisuals(0);
        line("video " + stripExt(assetOut(3, toLower(normPath(file)))));
        return true;
    }
    if (t.size() >= 3 && f == "renpy.pause" && t[1].s == "(") {
        flushVisuals(0);
        if (t[2].t == Tok::NUM) line(strf("delay %d", (int)lround(atof(t[2].s.c_str()) * 60)));
        else line("text !");
        return true;
    }
    if (t.size() >= 3 && (f == "renpy.music.play" || f == "renpy.sound.play") && t[1].s == "(") {
        std::string args = l.substr(l.find('(') + 1);
        std::string p = audioPath(args.substr(0, args.find_first_of(",)")));
        if (!p.empty()) line(f == "renpy.music.play" ? "music " + p : "sound " + p + " 1");
        return true;
    }
    if (t.size() >= 2 && (f == "renpy.music.stop" || f == "renpy.sound.stop")) {
        line(f == "renpy.music.stop" ? "music ~" : "sound ~");
        return true;
    }
    if (t.size() >= 4 && (f == "renpy.jump" || f == "renpy.call") && t[1].s == "(" && t[2].t == Tok::STR) {
        if (f == "renpy.jump") jumpTo(t[2].s);
        else callLabel(t[2].s);
        return true;
    }
    if (t.size() >= 4 && f == "renpy.call_screen" && t[1].s == "(" && t[2].t == Tok::STR) {
        callScreen(t[2].s);
        return true;
    }
    if (t.size() >= 4 && (f == "renpy.show_screen" || f == "renpy.hide_screen")) return true;
    if (t.size() >= 3 && f == "renpy.with_statement" && t[1].s == "(") {
        flushVisuals(transitionFrames(l.substr(l.find('(') + 1, l.rfind(')') - l.find('(') - 1)));
        return true;
    }
    if (t.size() >= 3 && f == "renpy.say" && t[1].s == "(") {
        // renpy.say(who, "text")
        size_t c = 2;
        std::string who = t[c].t == Tok::NAME && t[c].s != "None" ? t[c].s : "";
        while (c < t.size() && t[c].s != ",") c++;
        if (c + 1 < t.size() && t[c + 1].t == Tok::STR) {
            flushVisuals(0);
            auto ch = chars_.find(who);
            std::string speaker = ch != chars_.end() ? convertText(ch->second.name) : "";
 std::string text = convertText(t[c + 1].s);
            beepLine(who);
            line("text " + (speaker.empty() ? text : speaker + ": " + text));
            st_.says++;
            return true;
        }
    }
    return false;
}

// A python block: assignments and known calls, with if / elif / else and while.
void Converter::python(const std::string& code) {
    std::vector<PyLine> lines;
    {
        // join bracket continuations
        std::string cur;
        int depth = 0, indent = 0;
        for (auto& raw : split(code, '\n')) {
            std::string r = raw;
            if (!r.empty() && r.back() == '\r') r.pop_back();
            if (depth == 0) {
                std::string tr = trim(r);
                if (tr.empty() || tr[0] == '#') continue;
                indent = (int)(r.find_first_not_of(" \t"));
                cur = tr;
            } else {
                cur += " " + trim(r);
            }
            for (char c : r) {
                if (c == '(' || c == '[' || c == '{') depth++;
                if (c == ')' || c == ']' || c == '}') depth--;
            }
            if (depth <= 0) {
                depth = 0;
                // "a = 1; b = 2"
                for (auto& part : split(cur, ';'))
                    if (!trim(part).empty()) lines.push_back(PyLine{indent, trim(part)});
            }
        }
    }
    pythonBlock(lines, 0, (int)lines.size());
}

void Converter::pythonBlock(const std::vector<PyLine>& L, int from, int to) {
    for (int i = from; i < to;) {
        const int ind = L[i].indent;
        int end = i + 1;
        while (end < to && L[end].indent > L[i].indent) end++;
        std::string tx = L[i].text;
        bool head = !tx.empty() && tx.back() == ':';
        if (head && (startsWith(tx, "if ") || startsWith(tx, "while "))) {
            bool isWhile = startsWith(tx, "while ");
            std::string cond = trim(tx.substr(isWhile ? 6 : 3, tx.size() - (isWhile ? 7 : 4)));
            if (isWhile) {
                std::string top = strf("__w%d", ++counter_);
                line("label " + top);
                std::string ifl;
                compileCond(cond, ifl);
                line(ifl);
                pythonBlock(L, i + 1, end);
                line("goto " + top);
                line("fi");
                i = end;
                continue;
            }
            // if / elif / else chain
            std::string taken = strf("__c%d", ++counter_);
            line("setvar " + taken + " = 0");
            int opened = 0;
            for (;;) {
                if (opened) line("if " + taken + " == 0");
                std::string ifl;
                compileCond(cond, ifl);
                line(ifl);
                line("setvar " + taken + " = 1");
                pythonBlock(L, i + 1, end);
                line("fi");
                if (opened) line("fi");
                opened++;
                i = end;
                if (i < to && L[i].indent == ind && (startsWith(L[i].text, "elif ") || startsWith(L[i].text, "else"))) {
                    std::string h = L[i].text;
                    end = i + 1;
                    while (end < to && L[end].indent > L[i].indent) end++;
                    if (startsWith(h, "else")) cond = "True";
                    else cond = trim(h.substr(5, h.size() - 6));
                    continue;
                }
                break;
            }
            continue;
        }
        if (head) {
            unsupported("python block", tx);
            i = end;
            continue;
        }
        if (!pythonLine(tx)) unsupported("python", tx);
        i = end;
    }
}

void Converter::userStatement(Pickle& pk, int node) {
    std::string l = trim(pk.str(pk.attr(node, "line")));
    auto t = lex(l);
    if (t.empty()) return;
    const std::string& w = t[0].s;
    if ((w == "play" || w == "queue") && t.size() >= 3) {
        std::string ch = t[1].s;
        // file expression ends where keyword options start
        size_t start = l.find(ch) + ch.size();
        std::string rest = l.substr(start);
        size_t cut = std::string::npos;
        for (const char* kw : {" fadein", " fadeout", " loop", " noloop", " if_changed", " volume", " channel"}) {
            size_t p = rest.find(kw);
            if (p != std::string::npos && p < cut) cut = p;
        }
        std::string expr = trim(rest.substr(0, cut));
        bool loop = rest.find(" loop") != std::string::npos && rest.find(" noloop") == std::string::npos;
        std::string p = audioPath(expr);
        if (p.empty()) return;
        if (w == "queue") unsupported("queue (played at once)", l);
        if (ch == "music") line("music " + p);
        else {
            if (ch != "sound" && ch != "audio" && ch != "voice") unsupported("audio channel (played as sound)", ch);
            line("sound " + p + (loop ? " -1" : " 1"));
        }
        return;
    }
    if (w == "voice" && t.size() >= 2) {
        if (t[1].s == "sustain") return;
        std::string p = audioPath(trim(l.substr(5)));
        if (!p.empty()) line("sound " + p + " 1");
        return;
    }
    if (w == "stop" && t.size() >= 2) {
        line(t[1].s == "music" ? "music ~" : "sound ~");
        return;
    }
    if (w == "pause") {
        flushVisuals(0);
        if (t.size() >= 2 && t[1].t == Tok::NUM) line(strf("delay %d", (int)lround(atof(t[1].s.c_str()) * 60)));
        else line("text !");
        return;
    }
    if (w == "window" || w == "nvl" || w == "rpy" || w == "translate") return;
    if ((w == "call" || w == "show" || w == "hide") && t.size() >= 3 && t[1].s == "screen") {
        std::string name = t[2].s;
        if (w == "call") {
            callScreen(name);
        } else if (w == "show" && !standardScreen(name)) {
            unsupported("show screen (overlay not shown)", name);
        }
        return;
    }
    unsupported("statement", l);
}

void Converter::stmt(Pickle& pk, int node, int nextNode) {
    std::string k = pk.shortName(node);
    curLine_ = (int)pk.integer(pk.attr(node, "linenumber"));
    if (k == "Say" || k == "TranslateSay") {
        say(pk, node);
    } else if (k == "Label") {
        flushVisuals(0);
        forgetView();
        std::string name = pk.str(pk.attr(node, "name"));
        line("label " + name);
        if (seenUsed_) line("gsetvar __seen_" + name + " = 1");
        st_.labels++;
        if (!pk.isNone(pk.attr(node, "parameters")) && pk.attr(node, "parameters") >= 0)
            unsupported("label parameters", name);
        block(pk, pk.attr(node, "block"));
    } else if (k == "Scene") {
        showScene(pk, node, true);
    } else if (k == "Show") {
        showScene(pk, node, false);
    } else if (k == "Hide") {
        hide(pk, node);
    } else if (k == "With") {
        std::string e = pk.str(pk.attr(node, "expr"));
        flushVisuals(transitionFrames(e));
    } else if (k == "Jump") {
        std::string target = pk.str(pk.attr(node, "target"));
        if (pk.truthy(pk.attr(node, "expression"))) {
            unsupported("jump expression", target);
            return;
        }
        if (!target.empty() && target[0] == '.') target = pk.str(pk.attr(node, "global_label")) + target;
        jumpTo(target);
    } else if (k == "Call") {
        std::string target = pk.str(pk.attr(node, "label"));
        if (pk.truthy(pk.attr(node, "expression"))) {
            unsupported("call expression", target);
            return;
        }
        if (!target.empty() && target[0] == '.') target = pk.str(pk.attr(node, "global_label")) + target;
        if (!pk.isNone(pk.attr(node, "arguments")) && pk.attr(node, "arguments") >= 0) unsupported("call arguments", target);
        callLabel(target);
    } else if (k == "Return") {
        flushVisuals(0);
        line("goto __return");
    } else if (k == "Menu") {
        menu(pk, node);
    } else if (k == "If") {
        ifStmt(pk, node);
    } else if (k == "While") {
        whileStmt(pk, node);
    } else if (k == "Python") {
        python(pk.pyCode(pk.attr(node, "code")));
    } else if (k == "UserStatement") {
        userStatement(pk, node);
    } else if (k == "Translate") {
        block(pk, pk.attr(node, "block"));
    } else if (k == "Pass" || k == "EndTranslate" || k == "Init" || k == "Image" || k == "Define" || k == "Default" ||
               k == "Transform" || k == "Screen" || k == "Style" || k == "EarlyPython" || k == "Testcase" ||
               k == "TranslateBlock" || k == "TranslateEarlyBlock" || k == "TranslateString" ||
               k == "TranslatePython" || k == "RPY") {
        // definitions are handled in the first pass / nothing to do at runtime
    } else {
        unsupported("statement " + k, "");
    }
    (void)nextNode;
}

void Converter::block(Pickle& pk, int list) {
    const std::vector<int>& v = pk.seq(list);
    for (size_t i = 0; i < v.size(); i++) stmt(pk, v[i], i + 1 < v.size() ? v[i + 1] : -1);
}

void Converter::translateFile(Pickle& pk, int stmts, const std::string& scr) {
    out_.clear();
    scr_ = scr;
    forgetView();
    line("# converted from Ren'Py: " + srcFile_);
    block(pk, stmts);
    flushVisuals(0);
    // falling off the end of a file returns (or ends the game)
    line("label __return");
    line("if __sp <= 0");
    line("jump main.scr __end");
    line("fi");
    for (int d = 1; d <= kMaxCallDepth; d++) {
        line(strf("if __sp == %d", d));
        line("setvar __sp - 1");
        line(strf("jump $__rf%d $__rl%d", d, d));
        line("fi");
    }
    line("jump main.scr __end");
}

// ---------------------------------------------------------------- driver

bool Converter::run(const std::string& gamePathIn, const std::string& outDir) {
    std::string gamePath = normPath(gamePathIn);
    while (gamePath.size() > 1 && gamePath.back() == '/') gamePath.pop_back();
    std::string gameDir = dirExists(joinPath(gamePath, "game")) ? joinPath(gamePath, "game") : gamePath;
    if (!scanGame(gameDir)) {
        st_.error = "no files in " + gameDir;
        return false;
    }
    // scripts outside renpy/ and tl/: compiled .rpyc, or the .rpy source when there is no .rpyc
    std::vector<std::string> scripts;
    for (auto& kv : files_) {
        const std::string& p = kv.first;
        if (startsWith(p, "renpy/") || startsWith(p, "tl/") || p.find("/tl/") != std::string::npos) continue;
        std::string e = fileExt(p);
        if (e == "rpyc" || (e == "rpy" && !files_.count(p + "c"))) scripts.push_back(p);
    }
    if (scripts.empty()) {
        st_.error = "no Ren'Py scripts (.rpyc / .rpy) found";
        return false;
    }
    autoImages();

    // pass 1: load every script, collect definitions and labels
    struct Loaded {
        std::string path, scr;
        std::unique_ptr<Pickle> pk;
        int stmts = -1;
    };
    std::vector<Loaded> loaded;
    std::set<std::string> scrNames;
    for (size_t i = 0; i < scripts.size(); i++) {
        if (!tick("reading scripts", (int)i, (int)scripts.size())) {
            st_.error = "cancelled";
            return false;
        }
        std::vector<uint8_t> data;
        const GameFile* f = findFile(scripts[i]);
        std::string err;
        std::unique_ptr<Pickle> pk(new Pickle());
        bool ok = f && readFile(*f, data);
        if (ok && fileExt(scripts[i]) == "rpy") {
            ok = parseRpy(std::string(data.begin(), data.end()), *pk, &err);
        } else if (ok && !loadRpyc(data, *pk, &err)) {
            // unreadable .rpyc (obfuscated or damaged): fall back to the source if there is one
            const GameFile* src = findFile(stripExt(scripts[i]) + ".rpy");
            std::vector<uint8_t> text;
            ok = src && readFile(*src, text) && parseRpy(std::string(text.begin(), text.end()), *pk, &err);
            if (ok) notes_.push_back(scripts[i] + " unreadable (" + err + "), used the .rpy source");
        }
        if (!ok) {
            notes_.push_back("cannot read " + scripts[i] + ": " + err);
            continue;
        }
        st_.scripts++;
        int stmts = pk->item(pk->root(), 1);
        Loaded L;
        L.path = f->path;
        L.stmts = stmts;
        std::string scr = sanitizeName(stripExt(f->path));
        std::replace(scr.begin(), scr.end(), '/', '_');
        if (scr == "main") scr = "rp_main";
        while (scrNames.count(scr + ".scr")) scr += "_";
        L.scr = scr + ".scr";
        srcFile_ = f->path;
        collectDefsDeep(*pk, stmts, 0);
        for (size_t v = 0; v < pk->size() && !seenUsed_; v++)
            if (pk->at((int)v).kind == py::STR && pk->at((int)v).s.find("seen_label(") != std::string::npos) seenUsed_ = true;
        if (!collectLabels(*pk, stmts, L.scr)) continue;  // definitions only (options, gui, screens)
        scrNames.insert(L.scr);
        L.pk = std::move(pk);
        loaded.push_back(std::move(L));
    }
    if (!labelFile_.count("start")) {
        st_.error = "label 'start' not found";
        return false;
    }
    if (w_ <= 0 || h_ <= 0) {
        w_ = 1280;
        h_ = 720;
        notes_.push_back("resolution not found, assuming 1280x720");
    }
    st_.width = w_;
    st_.height = h_;
    if (resize()) scale_ = std::min(1.0, std::min((double)opt_.maxWidth / w_, (double)opt_.maxHeight / h_));
    if (st_.title.empty()) st_.title = baseName(gamePath);

    // pass 2: translate
    std::string scriptDir = joinPath(outDir, "script");
    makeDirs(scriptDir);
    for (size_t i = 0; i < loaded.size(); i++) {
        if (!tick("converting scripts", (int)i, (int)loaded.size())) {
            st_.error = "cancelled";
            return false;
        }
        srcFile_ = loaded[i].path;
        translateFile(*loaded[i].pk, loaded[i].stmts, loaded[i].scr);
        if (!writeWholeFile(joinPath(scriptDir, loaded[i].scr), out_.data(), out_.size())) {
            st_.error = "cannot write " + loaded[i].scr;
            return false;
        }
        st_.scrFiles++;
        loaded[i].pk.reset();
    }
    srcFile_.clear();
    std::string mainScr = "# Ren'Py import: entry point\nsetvar __sp = 0\nsetvar __bg = \"" + colorImage("#000000") + "\"\n";
    for (auto& l : initLines_) mainScr += l + "\n";
    mainScr += "jump " + labelFile_["start"] + " start\nlabel __end\n";
    writeWholeFile(joinPath(scriptDir, "main.scr"), mainScr.data(), mainScr.size());

    if (!copyAssets(outDir)) {
        if (st_.error.empty()) st_.error = "cancelled";
        return false;
    }
    std::string info = "title=" + st_.title + "\n";
    writeWholeFile(joinPath(outDir, "info.txt"), info.data(), info.size());
    std::string img = strf("width=%d\nheight=%d\n", std::max(1, sc(w_)), std::max(1, sc(h_)));
    writeWholeFile(joinPath(outDir, "img.ini"), img.data(), img.size());
    writeReport(outDir);
    tick("done", 1, 1);
    return true;
}

}  // namespace

bool importRenpy(const std::string& gamePath, const std::string& outDir, RenpyImportStats& stats,
                 const RenpyImportOptions& options, RenpyProgressFn progress, void* user) {
    stats = RenpyImportStats();
    Converter c(stats, options, progress, user);
    bool ok = c.run(gamePath, outDir);
    if (!ok && stats.error.empty()) stats.error = "import failed";
    return ok;
}

bool looksLikeRenpy(const std::string& path) {
    std::string g = dirExists(joinPath(path, "game")) ? joinPath(path, "game") : path;
    for (auto& f : listDir(g, false, true)) {
        std::string e = fileExt(f);
        if (e == "rpa" || e == "rpyc" || e == "rpy") return true;
    }
    return false;
}

}  // namespace vn
