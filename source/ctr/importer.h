// On-console Ren'Py import: converts a Ren'Py game folder into a VNDS novel next to it
// ("<name> (VN3DS)"), with a progress screen. When the game has videos it asks once
// whether to convert them fully (slow), as key-frame stills (fast) or not at all.
#pragma once
#include <string>

#include "ui.h"

namespace importer {

// Output folder for a Ren'Py game folder.
std::string outputFor(const std::string& renpyPath);
// True when outputFor(path) holds a finished import.
bool isImported(const std::string& renpyPath);

// Runs the import with its own screens. Returns true when the novel is ready in
// outputFor(path); 'message' gets an error or a short summary.
bool run(ui::App& app, const std::string& renpyPath, const std::string& title, std::string& message);

}  // namespace importer
