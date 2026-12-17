// Minimal Python pickle reader (binary protocols 0-5) for Ren'Py .rpyc / .rpa files.
// Nothing is executed: classes become named placeholders and their state is kept as
// data, so the Ren'Py AST can be walked as a plain tree. Values live in an arena and
// refer to each other by index, which keeps the cyclic graphs pickle allows cheap.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace vn {
namespace py {

enum Kind : uint8_t { NONE, BOOL, INT, FLOAT, STR, BYTES, TUPLE, LIST, DICT, SET, CLASS, OBJECT };

struct Value {
    Kind kind = NONE;
    int64_t i = 0;              // BOOL / INT
    double f = 0;               // FLOAT
    std::string s;              // STR / BYTES / CLASS ("module.name")
    std::vector<int> items;     // TUPLE / LIST / SET, DICT as k,v,k,v; OBJECT: constructor args
    int cls = -1;               // OBJECT: CLASS value
    int state = -1;             // OBJECT: state given to BUILD (slots states merged into one DICT)
};

class Pickle {
public:
    // Parses a pickle. On failure returns false and error() says why.
    bool load(const uint8_t* data, size_t len);
    const std::string& error() const { return err_; }
    int root() const { return root_; }

    const Value& at(int v) const { return vals_[v]; }
    size_t size() const { return vals_.size(); }

    // ---- convenience accessors (all safe on -1 / wrong kinds)
    Kind kind(int v) const { return v < 0 ? NONE : vals_[v].kind; }
    bool isNone(int v) const { return kind(v) == NONE; }
    // Class name of an OBJECT ("renpy.ast.Say"), "" otherwise.
    const std::string& className(int v) const;
    // Short class name ("Say").
    std::string shortName(int v) const;
    // Attribute of an OBJECT (from its BUILD state), -1 if missing.
    int attr(int obj, const char* name) const;
    // Dict lookup by string key.
    int dictGet(int dict, const char* key) const;
    // Text of a STR/BYTES, or of a str subclass such as renpy.ast.PyExpr.
    std::string str(int v) const;
    bool truthy(int v) const;
    int64_t integer(int v) const;
    // Elements of a TUPLE / LIST / SET (empty otherwise).
    const std::vector<int>& seq(int v) const;
    size_t len(int v) const { return seq(v).size(); }
    int item(int v, size_t idx) const;
    // Source of a renpy.ast.PyCode (or a PyExpr / plain string).
    std::string pyCode(int v) const;

    // ---- building values by hand (used by the .rpy parser to produce the same tree)
    void clear();
    int mkNone() { return add(NONE); }
    int mkBool(bool b);
    int mkInt(int64_t i);
    int mkStr(const std::string& s);
    int mkSeq(Kind k, const std::vector<int>& items);  // TUPLE / LIST
    int mkObject(const std::string& cls);              // OBJECT with an empty DICT state
    void setAttr(int obj, const char* name, int v);    // adds or replaces
    void append(int list, int v);
    void setRoot(int v) { root_ = v; }

private:
    int add(Kind k);
    int newStr(Kind k, const uint8_t* p, size_t n);
    bool fail(const char* msg);
    int makeObject(int cls, int args, bool reduce);
    void build(int obj, int state);

    std::vector<Value> vals_;
    std::vector<int> memo_;
    std::string err_;
    int root_ = -1;
    std::vector<int> empty_;
};

}  // namespace py
}  // namespace vn
