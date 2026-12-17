// Parser for Ren'Py source scripts (.rpy). It builds the same tree that a compiled
// .rpyc unpickles to (renpy.ast.Say, Label, Menu... with the same attribute names), so
// the converter handles both the same way. Only the statements the converter uses are
// parsed in detail; screens, transforms, styles and the like are kept as opaque nodes.
#pragma once
#include <string>

#include "renpy_pickle.h"

namespace vn {

// Parses `text` (UTF-8). The pickle root becomes (data dict, [statements]).
// Lines that cannot be parsed become renpy.ast.UserStatement nodes holding the line,
// which the converter then reports.
bool parseRpy(const std::string& text, py::Pickle& out, std::string* err);

}  // namespace vn
