// Ren'Py -> VNDS importer. Reads a Ren'Py game (loose files and .rpa archives,
// compiled .rpyc scripts) and writes a VNDS novel folder that the normal engine plays:
//   out/script/*.scr  out/background/  out/foreground/  out/sound/
//   out/info.txt  out/img.ini  out/renpy_import.txt (what could not be converted)
// The same code runs in the PC tool (tools/rpy2vnds) and, later, on the 3DS itself.
#pragma once
#include <string>
#include <vector>

namespace vn {

struct RenpyImportStats {
    int scripts = 0;        // .rpyc files read
    int scrFiles = 0;       // .scr files written
    int labels = 0, says = 0, menus = 0, jumps = 0, calls = 0;
    int images = 0, sounds = 0;       // asset files copied
    std::vector<std::string> videos;  // out/video/ files copied as is (to be transcoded, see below)
    int unsupported = 0;              // statements that were skipped or approximated
    int width = 0, height = 0;        // game resolution
    std::string title;
    std::string error;                // set when the import failed
};

struct RenpyImportOptions {
    // Scale every picture so the game fits this size (the 3DS top screen by default).
    // Smaller files load much faster on the console. 0 = keep the original size.
    int maxWidth = 400, maxHeight = 240;
    int jpegQuality = 90;  // backgrounds are stored as JPEG, sprites as PNG
    // Videos (renpy.movie_cutscene): false = skipped. true = the script gets "video name"
    // and the source file is copied to out/video/ unchanged; the caller then transcodes
    // it to name.m1v + audio or name.stills (VN3DS cannot play webm), see video.h.
    bool videos = false;
};

// Progress: stage name, done, total. Return false to cancel.
typedef bool (*RenpyProgressFn)(void* user, const char* stage, int done, int total);

// gamePath: the Ren'Py game folder (the one holding game/) or game/ itself.
bool importRenpy(const std::string& gamePath, const std::string& outDir, RenpyImportStats& stats,
                 const RenpyImportOptions& options = RenpyImportOptions(), RenpyProgressFn progress = nullptr,
                 void* user = nullptr);

// True if the folder looks like a Ren'Py game (game/ with .rpa / .rpyc / .rpy files).
bool looksLikeRenpy(const std::string& path);

}  // namespace vn
