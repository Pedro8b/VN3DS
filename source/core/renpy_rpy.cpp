#include "renpy_rpy.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "util.h"

namespace vn {

namespace {

using py::Pickle;

struct LLine {
    int indent = 0;
    std::string text;    // logical line, comments removed, continuation lines joined with '\n'
    int line = 0;        // first physical line (1-based)
    int lastLine = 0;    // last physical line
    int childEnd = 0;    // index after the last child line
};

bool identStart(char c) { return std::isalpha((unsigned char)c) || c == '_' || (unsigned char)c >= 0x80; }
bool identChar(char c) { return std::isalnum((unsigned char)c) || c == '_' || (unsigned char)c >= 0x80; }

// Splits the file into logical lines: brackets and strings may span physical lines.
void splitLines(const std::string& src, std::vector<LLine>& out, std::vector<std::string>& phys) {
    phys.clear();
    {
        size_t s = 0;
        for (size_t i = 0; i <= src.size(); i++)
            if (i == src.size() || src[i] == '\n') {
                std::string l = src.substr(s, i - s);
                if (!l.empty() && l.back() == '\r') l.pop_back();
                phys.push_back(l);
                s = i + 1;
            }
    }
    size_t i = 0;
    int lineNo = 1;
    while (i < src.size()) {
        // indentation of this logical line
        size_t ls = i;
        int indent = 0;
        while (i < src.size() && (src[i] == ' ' || src[i] == '\t')) {
            indent += src[i] == '\t' ? 8 - indent % 8 : 1;
            i++;
        }
        LLine L;
        L.indent = indent;
        L.line = lineNo;
        int depth = 0;
        char quote = 0;
        bool triple = false;
        std::string text;
        while (i < src.size()) {
            char c = src[i];
            if (quote) {
                text.push_back(c);
                if (c == '\\' && i + 1 < src.size()) {
                    text.push_back(src[i + 1]);
                    if (src[i + 1] == '\n') lineNo++;
                    i += 2;
                    continue;
                }
                if (c == '\n') lineNo++;
                if (c == quote) {
                    if (!triple) quote = 0;
                    else if (src.compare(i, 3, std::string(3, quote)) == 0) {
                        text += std::string(2, quote);
                        i += 2;
                        quote = 0;
                    }
                }
                i++;
                continue;
            }
            if (c == '"' || c == '\'' || c == '`') {
                quote = c;
                triple = src.compare(i, 3, std::string(3, c)) == 0;
                if (triple) {
                    text += std::string(3, c);
                    i += 3;
                    continue;
                }
                text.push_back(c);
                i++;
                continue;
            }
            if (c == '#') {
                while (i < src.size() && src[i] != '\n') i++;
                continue;
            }
            if (c == '\\' && i + 1 < src.size() && (src[i + 1] == '\n' || src[i + 1] == '\r')) {
                i++;
                if (src[i] == '\r') i++;
                if (i < src.size() && src[i] == '\n') i++;
                lineNo++;
                text.push_back(' ');
                continue;
            }
            if (c == '(' || c == '[' || c == '{') depth++;
            if ((c == ')' || c == ']' || c == '}') && depth > 0) depth--;
            if (c == '\r') {
                i++;
                continue;
            }
            if (c == '\n') {
                i++;
                lineNo++;
                if (depth == 0) break;
                text.push_back('\n');
                continue;
            }
            text.push_back(c);
            i++;
        }
        L.lastLine = lineNo - 1;
        std::string t = trim(text);
        (void)ls;
        if (t.empty()) continue;
        L.text = t;
        out.push_back(L);
    }
    // children: following lines with a deeper indent
    for (size_t k = 0; k < out.size(); k++) {
        size_t e = k + 1;
        while (e < out.size() && out[e].indent > out[k].indent) e++;
        out[k].childEnd = (int)e;
    }
}

// Ren'Py string processing: collapse whitespace, expand escapes.
std::string processString(const std::string& body, bool raw) {
    if (raw) return body;
    std::string s;
    bool ws = false;
    for (char c : body) {
        if (c == ' ' || c == '\n' || c == '\t') {
            if (!ws) s.push_back(' ');
            ws = true;
            continue;
        }
        ws = false;
        s.push_back(c);
    }
    std::string o;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] != '\\' || i + 1 >= s.size()) {
            o.push_back(s[i]);
            continue;
        }
        char c = s[++i];
        if (c == '{') o += "{{";
        else if (c == '[') o += "[[";
        else if (c == '%') o += "%";
        else if (c == 'n') o += "\n";
        else if (c == 'u') {
            size_t j = i + 1;
            while (j < s.size() && j < i + 5 && std::isxdigit((unsigned char)s[j])) j++;
            uint32_t cp = (uint32_t)strtoul(s.substr(i + 1, j - i - 1).c_str(), nullptr, 16);
            if (cp < 0x80) o.push_back((char)cp);
            else if (cp < 0x800) {
                o.push_back((char)(0xC0 | (cp >> 6)));
                o.push_back((char)(0x80 | (cp & 0x3F)));
            } else {
                o.push_back((char)(0xE0 | (cp >> 12)));
                o.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
                o.push_back((char)(0x80 | (cp & 0x3F)));
            }
            i = j - 1;
        } else o.push_back(c);
    }
    return o;
}

// Scanner over one logical line.
struct Sc {
    const std::string& s;
    size_t p = 0;
    explicit Sc(const std::string& str) : s(str) {}
    void ws() {
        while (p < s.size() && (s[p] == ' ' || s[p] == '\t' || s[p] == '\n')) p++;
    }
    bool eol() {
        ws();
        return p >= s.size();
    }
    bool atColonEnd() {
        ws();
        return p + 1 == s.size() && s[p] == ':';
    }
    bool kw(const char* k) {
        ws();
        size_t n = strlen(k);
        if (s.compare(p, n, k) != 0) return false;
        if (p + n < s.size() && identChar(s[p + n])) return false;
        p += n;
        return true;
    }
    bool ch(char c) {
        ws();
        if (p < s.size() && s[p] == c) {
            p++;
            return true;
        }
        return false;
    }
    bool name(std::string& out) {  // identifier, dots allowed
        ws();
        if (p >= s.size() || !(identStart(s[p]) || s[p] == '.')) return false;
        size_t q = p;
        while (q < s.size() && (identChar(s[q]) || s[q] == '.')) q++;
        out = s.substr(p, q - p);
        p = q;
        return true;
    }
    bool imageWord(std::string& out) {  // image name component: [-\w]+
        ws();
        size_t q = p;
        while (q < s.size() && (identChar(s[q]) || s[q] == '-')) q++;
        if (q == p) return false;
        out = s.substr(p, q - p);
        p = q;
        return true;
    }
    // A string literal (optionally r-prefixed). triple: set when it was triple-quoted.
    bool str(std::string& out, bool* triple = nullptr) {
        ws();
        size_t q = p;
        bool raw = false;
        if (q < s.size() && (s[q] == 'r' || s[q] == 'u' || s[q] == 'R' || s[q] == 'U')) {
            raw = s[q] == 'r' || s[q] == 'R';
            q++;
        }
        if (q >= s.size() || (s[q] != '"' && s[q] != '\'' && s[q] != '`')) return false;
        char quote = s[q];
        bool tri = s.compare(q, 3, std::string(3, quote)) == 0;
        size_t b = q + (tri ? 3 : 1), e = b;
        while (e < s.size()) {
            if (s[e] == '\\') {
                e += 2;
                continue;
            }
            if (tri ? s.compare(e, 3, std::string(3, quote)) == 0 : s[e] == quote) break;
            e++;
        }
        if (e >= s.size()) return false;
        std::string body = s.substr(b, e - b);
        if (tri) {
            out = body;  // caller splits monologue paragraphs
        } else {
            out = processString(body, raw);
        }
        if (triple) *triple = tri;
        p = e + (tri ? 3 : 1);
        return true;
    }
    // Python expression up to a top-level stop word, a trailing ':' or the end.
    std::string expr(const std::vector<const char*>& stops) {
        ws();
        size_t q = p;
        int depth = 0;
        while (q < s.size()) {
            char c = s[q];
            if (c == '"' || c == '\'') {
                char quote = c;
                q++;
                while (q < s.size() && s[q] != quote) q += s[q] == '\\' ? 2 : 1;
                q++;
                continue;
            }
            if (c == '(' || c == '[' || c == '{') depth++;
            else if (c == ')' || c == ']' || c == '}') depth--;
            else if (depth == 0) {
                if (c == ':' && q + 1 == s.size()) break;
                if (c == ',' && std::find_if(stops.begin(), stops.end(), [](const char* k) { return !strcmp(k, ","); }) != stops.end())
                    break;
                if ((c == ' ' || c == '\t') && q + 1 < s.size()) {
                    size_t w = q + 1;
                    while (w < s.size() && (s[w] == ' ' || s[w] == '\t')) w++;
                    bool stop = false;
                    for (const char* k : stops) {
                        size_t n = strlen(k);
                        if (n > 1 && s.compare(w, n, k) == 0 && (w + n >= s.size() || !identChar(s[w + n]))) stop = true;
                    }
                    if (stop) break;
                }
            }
            q++;
        }
        std::string e = trim(s.substr(p, q - p));
        p = q;
        return e;
    }
    std::string rest() {
        ws();
        std::string r = s.substr(std::min(p, s.size()));
        p = s.size();
        if (!r.empty() && r.back() == ':') r.pop_back();
        return trim(r);
    }
};

class Parser {
public:
    Parser(Pickle& pk, const std::vector<LLine>& lines, const std::vector<std::string>& phys)
        : pk_(pk), L_(lines), phys_(phys) {}

    int block(int from, int to) {
        int list = pk_.mkSeq(py::LIST, {});
        int lastIf = -1;
        for (int i = from; i < to;) {
            const LLine& l = L_[i];
            int childFrom = i + 1, childTo = l.childEnd;
            Sc sc(l.text);
            // elif / else attach to the previous if
            if (lastIf >= 0 && (sc.kw("elif") || (sc.p = 0, sc.kw("else")))) {
                bool isElse = l.text.compare(0, 4, "else") == 0;
                std::string cond = isElse ? "True" : sc.expr({});
                int entry = pk_.mkSeq(py::TUPLE, {pk_.mkStr(cond), block(childFrom, childTo)});
                pk_.append(pk_.attr(lastIf, "entries"), entry);
                if (isElse) lastIf = -1;
                i = childTo;
                continue;
            }
            sc.p = 0;
            lastIf = -1;
            std::vector<int> nodes = stmt(i, childFrom, childTo);
            for (int n : nodes) {
                pk_.append(list, n);
                if (pk_.shortName(n) == "If") lastIf = n;
            }
            i = childTo;
        }
        return list;
    }

private:
    int node(const char* cls, int line) {
        int n = pk_.mkObject(std::string("renpy.ast.") + cls);
        pk_.setAttr(n, "linenumber", pk_.mkInt(line));
        return n;
    }

    // Raw source of the child lines (python blocks, ATL), dedented.
    std::string raw(int from, int to) {
        if (from >= to) return "";
        int a = L_[from].line - 1, b = L_[to - 1].lastLine;
        int minIndent = 1 << 30;
        for (int k = a; k < b && k < (int)phys_.size(); k++) {
            const std::string& p = phys_[k];
            size_t f = p.find_first_not_of(" \t");
            if (f == std::string::npos) continue;
            minIndent = std::min(minIndent, (int)f);
        }
        std::string out;
        for (int k = a; k < b && k < (int)phys_.size(); k++) {
            const std::string& p = phys_[k];
            out += (int)p.size() > minIndent ? p.substr(minIndent) : "";
            out += '\n';
        }
        return out;
    }

    int userStatement(const LLine& l) {
        int n = node("UserStatement", l.line);
        pk_.setAttr(n, "line", pk_.mkStr(l.text));
        return n;
    }

    // imspec: (name, expression, tag, at_list, layer, zorder, behind)
    int imspec(Sc& sc, std::string& with, bool allowEmpty) {
        std::vector<int> name;
        int expression = pk_.mkNone(), tag = pk_.mkNone(), layer = pk_.mkNone(), zorder = pk_.mkNone();
        std::vector<int> at, behind;
        static const std::vector<const char*> stops = {"as", "at", "onlayer", "zorder", "behind", "with"};
        if (sc.kw("expression")) {
            expression = pk_.mkStr(sc.expr(stops));
        } else {
            std::string w;
            for (;;) {
                size_t save = sc.p;
                bool stop = false;
                for (const char* k : stops)
                    if (sc.kw(k)) stop = true;
                sc.p = save;
                if (stop || sc.atColonEnd()) break;
                if (!sc.imageWord(w)) {
                    // show text "Hello": a string component, kept quoted as in a compiled script
                    std::string lit;
                    sc.ws();
                    size_t at0 = sc.p;
                    if (name.empty() || !sc.str(lit)) break;
                    w = sc.s.substr(at0, sc.p - at0);
                }
                name.push_back(pk_.mkStr(w));
            }
        }
        for (;;) {
            if (sc.kw("as")) {
                std::string t;
                sc.name(t);
                tag = pk_.mkStr(t);
            } else if (sc.kw("at")) {
                std::string e = sc.expr({"as", "onlayer", "zorder", "behind", "with"});
                for (auto& part : split(e, ','))
                    if (!trim(part).empty()) at.push_back(pk_.mkStr(trim(part)));
            } else if (sc.kw("onlayer")) {
                std::string t;
                sc.name(t);
                layer = pk_.mkStr(t);
            } else if (sc.kw("zorder")) {
                zorder = pk_.mkStr(sc.expr(stops));
            } else if (sc.kw("behind")) {
                std::string e = sc.expr({"as", "at", "onlayer", "zorder", "with"});
                for (auto& part : split(e, ','))
                    if (!trim(part).empty()) behind.push_back(pk_.mkStr(trim(part)));
            } else if (sc.kw("with")) {
                with = sc.expr(stops);
            } else {
                break;
            }
        }
        if (name.empty() && pk_.isNone(expression) && !allowEmpty) return -1;
        if (name.empty() && pk_.isNone(expression)) return pk_.mkNone();
        return pk_.mkSeq(py::TUPLE, {pk_.mkSeq(py::TUPLE, name), expression, tag, pk_.mkSeq(py::LIST, at), layer,
                                     zorder, pk_.mkSeq(py::LIST, behind)});
    }

    int withNode(int line, const std::string& e) {
        int n = node("With", line);
        pk_.setAttr(n, "expr", pk_.mkStr(e));
        pk_.setAttr(n, "paired", pk_.mkNone());
        return n;
    }

    // who [attrs] "what" [with x] / "what"
    bool say(const LLine& l, std::vector<int>& out) {
        Sc sc(l.text);
        std::string who, what;
        int attrs = pk_.mkNone();
        bool triple = false;
        if (!sc.str(what, &triple)) {
            sc.p = 0;
            if (!sc.name(who)) return false;
            std::vector<int> at;
            std::string w;
            for (;;) {
                size_t save = sc.p;
                if (sc.str(what, &triple)) break;
                sc.p = save;
                if (sc.ch('@')) continue;
                if (!sc.imageWord(w)) return false;
                at.push_back(pk_.mkStr(w));
            }
            if (!at.empty()) attrs = pk_.mkSeq(py::TUPLE, at);
        } else {
            // "Name" "text": a string speaker
            size_t save = sc.p;
            std::string second;
            bool t2 = false;
            if (sc.str(second, &t2)) {
                who = "\"" + what + "\"";
                what = second;
                triple = t2;
            } else {
                sc.p = save;
            }
        }
        std::string with;
        if (sc.kw("with")) with = sc.expr({});
        std::vector<std::string> parts;
        if (triple) {  // monologue mode: one say per paragraph
            std::string body = what;
            size_t s = 0;
            for (;;) {
                size_t e = body.find("\n\n", s);
                std::string para = trim(body.substr(s, e == std::string::npos ? std::string::npos : e - s));
                if (!para.empty()) parts.push_back(processString(para, false));
                if (e == std::string::npos) break;
                s = e + 2;
            }
        } else {
            parts.push_back(what);
        }
        for (auto& p : parts) {
            int n = node("Say", l.line);
            pk_.setAttr(n, "who", who.empty() ? pk_.mkNone() : pk_.mkStr(who));
            pk_.setAttr(n, "what", pk_.mkStr(p));
            pk_.setAttr(n, "attributes", attrs);
            pk_.setAttr(n, "with_", with.empty() ? pk_.mkNone() : pk_.mkStr(with));
            out.push_back(n);
        }
        if (!with.empty()) out.push_back(withNode(l.line, with));
        return true;
    }

    int menu(const LLine& l, int from, int to, std::vector<int>& before) {
        int n = node("Menu", l.line);
        int items = pk_.mkSeq(py::LIST, {});
        int set = pk_.mkNone();
        for (int i = from; i < to;) {
            const LLine& c = L_[i];
            int cf = i + 1, ct = c.childEnd;
            Sc sc(c.text);
            std::string text;
            if (sc.kw("set")) {
                set = pk_.mkStr(sc.rest());
            } else if (sc.str(text)) {
                // "choice" [(args)] [if cond]:
                sc.ws();
                if (sc.p < sc.s.size() && sc.s[sc.p] == '(') sc.expr({"if"});
                std::string cond = "True";
                if (sc.kw("if")) cond = sc.expr({});
                bool hasBlock = !c.text.empty() && c.text.back() == ':';
                int blk = hasBlock ? block(cf, ct) : pk_.mkNone();
                pk_.append(items, pk_.mkSeq(py::TUPLE, {pk_.mkStr(text), pk_.mkStr(cond), blk}));
            } else {
                // a say inside a menu is shown as its caption
                // a say inside a menu is shown together with it: say first, then the choice
                std::vector<int> says;
                if (say(c, says)) before.insert(before.end(), says.begin(), says.end());
            }
            i = ct;
        }
        pk_.setAttr(n, "items", items);
        pk_.setAttr(n, "set", set);
        return n;
    }

    // define / default: [priority] [store.]name (=|+=|...) expr
    int defineNode(const char* cls, const LLine& l, Sc& sc) {
        sc.ws();
        if (sc.p < sc.s.size() && (sc.s[sc.p] == '-' || std::isdigit((unsigned char)sc.s[sc.p]))) {
            while (sc.p < sc.s.size() && sc.s[sc.p] != ' ') sc.p++;
        }
        std::string full;
        if (!sc.name(full)) return userStatement(l);
        sc.ws();
        std::string op = "=";
        if (sc.s.compare(sc.p, 2, "+=") == 0 || sc.s.compare(sc.p, 2, "|=") == 0) {
            op = sc.s.substr(sc.p, 2);
            sc.p += 2;
        } else if (!sc.ch('=')) {
            return userStatement(l);
        }
        std::string store = "store", var = full;
        size_t dot = full.rfind('.');
        if (dot != std::string::npos) {
            store = full.substr(0, dot);
            if (!startsWith(store, "store")) store = "store." + store;
            var = full.substr(dot + 1);
        }
        int n = node(cls, l.line);
        pk_.setAttr(n, "varname", pk_.mkStr(var));
        pk_.setAttr(n, "store", pk_.mkStr(store));
        pk_.setAttr(n, "operator", pk_.mkStr(op));
        pk_.setAttr(n, "code", pk_.mkStr(sc.rest()));
        return n;
    }

    int python(int line, const std::string& code, bool early) {
        int n = node(early ? "EarlyPython" : "Python", line);
        pk_.setAttr(n, "code", pk_.mkStr(code));
        return n;
    }

    std::vector<int> stmt(int i, int cf, int ct) {
        const LLine& l = L_[i];
        Sc sc(l.text);
        std::vector<int> out;
        if (sc.ch('$')) {
            out.push_back(python(l.line, sc.rest(), false));
            return out;
        }
        sc.p = 0;
        std::string w;
        size_t save = sc.p;
        sc.name(w);
        if (w == "label") {
            std::string name;
            sc.name(name);
            if (!name.empty() && name[0] == '.') name = curLabel_ + name;
            else curLabel_ = name;
            int n = node("Label", l.line);
            pk_.setAttr(n, "name", pk_.mkStr(name));
            sc.ws();
            int params = pk_.mkNone();
            if (sc.p < sc.s.size() && sc.s[sc.p] == '(') params = pk_.mkStr(sc.expr({"hide"}));
            pk_.setAttr(n, "parameters", params);
            pk_.setAttr(n, "block", block(cf, ct));
            out.push_back(n);
        } else if (w == "jump" || w == "call") {
            bool expression = sc.kw("expression");
            std::string target = expression ? sc.expr({"pass", "from"}) : "";
            if (!expression) sc.name(target);
            int n = node(w == "jump" ? "Jump" : "Call", l.line);
            pk_.setAttr(n, w == "jump" ? "target" : "label", pk_.mkStr(target));
            pk_.setAttr(n, "expression", pk_.mkBool(expression));
            pk_.setAttr(n, "global_label", pk_.mkStr(curLabel_));
            if (w == "call") {
                sc.ws();
                bool args = sc.p < sc.s.size() && sc.s[sc.p] == '(';
                pk_.setAttr(n, "arguments", args ? pk_.mkStr(sc.expr({"from"})) : pk_.mkNone());
                if (target == "screen") {  // call screen x: not a label
                    out.push_back(userStatement(l));
                    return out;
                }
            }
            out.push_back(n);
        } else if (w == "return") {
            int n = node("Return", l.line);
            std::string e = sc.rest();
            pk_.setAttr(n, "expression", e.empty() ? pk_.mkNone() : pk_.mkStr(e));
            out.push_back(n);
        } else if (w == "pass") {
            out.push_back(node("Pass", l.line));
        } else if (w == "menu") {
            std::string name;
            sc.name(name);
            std::vector<int> nodes;
            int m = menu(l, cf, ct, nodes);
            nodes.push_back(m);
            if (!name.empty()) {  // menu name: defines a label
                int lab = node("Label", l.line);
                pk_.setAttr(lab, "name", pk_.mkStr(name));
                pk_.setAttr(lab, "parameters", pk_.mkNone());
                pk_.setAttr(lab, "block", pk_.mkSeq(py::LIST, nodes));
                out.push_back(lab);
            } else {
                out.insert(out.end(), nodes.begin(), nodes.end());
            }
        } else if (w == "if") {
            int n = node("If", l.line);
            int entry = pk_.mkSeq(py::TUPLE, {pk_.mkStr(sc.expr({})), block(cf, ct)});
            pk_.setAttr(n, "entries", pk_.mkSeq(py::LIST, {entry}));
            out.push_back(n);
        } else if (w == "while") {
            int n = node("While", l.line);
            pk_.setAttr(n, "condition", pk_.mkStr(sc.expr({})));
            pk_.setAttr(n, "block", block(cf, ct));
            out.push_back(n);
        } else if (w == "scene" || w == "show" || w == "hide") {
            size_t s2 = sc.p;
            if (sc.kw("screen") || sc.kw("layer")) {
                out.push_back(userStatement(l));
                return out;
            }
            sc.p = s2;
            std::string with;
            int spec = imspec(sc, with, w == "scene");
            if (spec < 0) {
                out.push_back(userStatement(l));
                return out;
            }
            int n = node(w == "scene" ? "Scene" : w == "show" ? "Show" : "Hide", l.line);
            pk_.setAttr(n, "imspec", spec);
            bool atl = !l.text.empty() && l.text.back() == ':' && cf < ct;
            pk_.setAttr(n, "atl", atl ? pk_.mkStr(raw(cf, ct)) : pk_.mkNone());
            out.push_back(n);
            if (!with.empty()) out.push_back(withNode(l.line, with));
        } else if (w == "with") {
            out.push_back(withNode(l.line, sc.rest()));
        } else if (w == "define" || w == "default") {
            int d = defineNode(w == "define" ? "Define" : "Default", l, sc);
            if (pk_.shortName(d) == "UserStatement") out.push_back(d);
            else {
                int init = node("Init", l.line);
                pk_.setAttr(init, "block", pk_.mkSeq(py::LIST, {d}));
                out.push_back(init);
            }
        } else if (w == "image") {
            std::vector<int> name;
            std::string part;
            for (;;) {
                size_t s3 = sc.p;
                if (sc.ch('=') || sc.atColonEnd()) {
                    sc.p = s3;
                    break;
                }
                sc.p = s3;
                if (!sc.imageWord(part)) break;
                name.push_back(pk_.mkStr(part));
            }
            int n = node("Image", l.line);
            pk_.setAttr(n, "imgname", pk_.mkSeq(py::TUPLE, name));
            if (sc.ch('=')) {
                pk_.setAttr(n, "code", pk_.mkStr(sc.rest()));
                pk_.setAttr(n, "atl", pk_.mkNone());
            } else {
                pk_.setAttr(n, "code", pk_.mkNone());
                pk_.setAttr(n, "atl", pk_.mkStr(raw(cf, ct)));
            }
            int init = node("Init", l.line);
            pk_.setAttr(init, "block", pk_.mkSeq(py::LIST, {n}));
            out.push_back(init);
        } else if (w == "init") {
            sc.ws();
            if (sc.kw("offset")) return out;
            if (sc.p < sc.s.size() && (sc.s[sc.p] == '-' || sc.s[sc.p] == '+' || std::isdigit((unsigned char)sc.s[sc.p])))
                while (sc.p < sc.s.size() && sc.s[sc.p] != ' ' && sc.s[sc.p] != ':') sc.p++;
            int init = node("Init", l.line);
            if (sc.kw("python")) {
                bool early = sc.kw("early");
                pk_.setAttr(init, "block", pk_.mkSeq(py::LIST, {python(l.line, raw(cf, ct), early)}));
            } else if (sc.kw("label")) {  // init label: rare
                pk_.setAttr(init, "block", pk_.mkSeq(py::LIST, {}));
            } else {
                // init: block of statements, or "init define ..." style one-liners
                if (sc.atColonEnd()) pk_.setAttr(init, "block", block(cf, ct));
                else {
                    LLine sub = l;
                    sub.text = sc.rest();
                    std::vector<LLine> one = {sub};
                    Parser p(pk_, one, phys_);
                    one[0].childEnd = 1;
                    pk_.setAttr(init, "block", p.block(0, 1));
                }
            }
            out.push_back(init);
        } else if (w == "python") {
            bool early = sc.kw("early");
            out.push_back(python(l.line, raw(cf, ct), early));
        } else if (w == "screen" || w == "transform" || w == "style" || w == "translate" || w == "testcase" ||
                   w == "layeredimage" || w == "camera" || w == "rpy" || w == "emscripten") {
            const char* cls = w == "screen" ? "Screen" : w == "transform" ? "Transform" : w == "style" ? "Style"
                            : w == "translate" ? "TranslateBlock" : w == "testcase" ? "Testcase" : "Pass";
            if (w == "layeredimage" || w == "camera") {
                out.push_back(userStatement(l));
                return out;
            }
            int n = node(cls, l.line);
            if (w == "screen") {
                std::string name;
                sc.name(name);
                pk_.setAttr(n, "name", pk_.mkStr(name));
                pk_.setAttr(n, "source", pk_.mkStr(raw(cf, ct)));
                int init = node("Init", l.line);
                pk_.setAttr(init, "block", pk_.mkSeq(py::LIST, {n}));
                n = init;
            }
            if (w == "transform") {
                std::string name;
                sc.name(name);
                pk_.setAttr(n, "varname", pk_.mkStr(name));
                pk_.setAttr(n, "atl", pk_.mkStr(raw(cf, ct)));
                int init = node("Init", l.line);
                pk_.setAttr(init, "block", pk_.mkSeq(py::LIST, {n}));
                n = init;
            }
            out.push_back(n);
        } else if (w == "play" || w == "queue" || w == "stop" || w == "voice" || w == "pause" || w == "window" ||
                   w == "nvl") {
            out.push_back(userStatement(l));
        } else {
            sc.p = save;
            if (!say(l, out)) out.push_back(userStatement(l));
        }
        return out;
    }

    Pickle& pk_;
    const std::vector<LLine>& L_;
    const std::vector<std::string>& phys_;
    std::string curLabel_;
};

}  // namespace

bool parseRpy(const std::string& textIn, py::Pickle& out, std::string* err) {
    std::string text = textIn;
    if (text.size() >= 3 && (uint8_t)text[0] == 0xEF && (uint8_t)text[1] == 0xBB && (uint8_t)text[2] == 0xBF) text.erase(0, 3);
    std::vector<LLine> lines;
    std::vector<std::string> phys;
    splitLines(text, lines, phys);
    out.clear();
    Parser p(out, lines, phys);
    int stmts = p.block(0, (int)lines.size());
    int data = out.mkSeq(py::DICT, {});
    out.setRoot(out.mkSeq(py::TUPLE, {data, stmts}));
    (void)err;
    return true;
}

}  // namespace vn
