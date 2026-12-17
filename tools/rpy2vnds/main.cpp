// rpy2vnds: converts a Ren'Py game into a VNDS novel folder that VN3DS can play.
//   rpy2vnds <ren'py game folder> <output folder>
//   rpy2vnds --list <archive.rpa>          list the files in an archive
//   rpy2vnds --dump <script.rpyc> [n]      print the first n top-level statements
#include <cstdio>
#include <cstring>

#include "../../source/core/renpy_archive.h"
#include "../../source/core/renpy_convert.h"
#include "../../source/core/util.h"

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
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--full-size")) opt.maxWidth = opt.maxHeight = 0;
        else if (!strcmp(argv[i], "--size") && i + 1 < argc && sscanf(argv[i + 1], "%dx%d", &opt.maxWidth, &opt.maxHeight) == 2) i++;
        else pos.push_back(argv[i]);
    }
    if (pos.size() != 2) {
        fprintf(stderr, "usage: rpy2vnds [--size WxH | --full-size] <renpy game folder> <output folder>\n"
                        "       (pictures are scaled to fit 400x240 by default)\n"
                        "       rpy2vnds --list <archive.rpa>\n"
                        "       rpy2vnds --dump <script.rpyc> [n]\n");
        return 2;
    }
    RenpyImportStats st;
    bool ok = importRenpy(pos[0], pos[1], st, opt, progress, nullptr);
    fprintf(stderr, "\n");
    if (!ok) {
        fprintf(stderr, "error: %s\n", st.error.c_str());
        return 1;
    }
    printf("'%s' %dx%d: %d scripts -> %d .scr, %d labels, %d lines, %d menus, %d images, %d sounds, %d skipped\n",
           st.title.c_str(), st.width, st.height, st.scripts, st.scrFiles, st.labels, st.says, st.menus, st.images,
           st.sounds, st.unsupported);
    printf("details: %s/renpy_import.txt\n", pos[1]);
    return 0;
}
