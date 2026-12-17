#include "renpy_pickle.h"

#include <cstdlib>
#include <cstring>

namespace vn {
namespace py {

static const std::string kEmpty;

int Pickle::add(Kind k) {
    vals_.emplace_back();
    vals_.back().kind = k;
    return (int)vals_.size() - 1;
}

int Pickle::newStr(Kind k, const uint8_t* p, size_t n) {
    int v = add(k);
    vals_[v].s.assign((const char*)p, n);
    return v;
}

bool Pickle::fail(const char* msg) {
    if (err_.empty()) err_ = msg;
    return false;
}

static bool endsWith(const std::string& s, const char* suf) {
    size_t n = strlen(suf);
    return s.size() >= n && s.compare(s.size() - n, n, suf) == 0;
}

static void appendUtf8(std::string& o, uint32_t cp) {
    if (cp < 0x80) o.push_back((char)cp);
    else if (cp < 0x800) {
        o.push_back((char)(0xC0 | (cp >> 6)));
        o.push_back((char)(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        o.push_back((char)(0xE0 | (cp >> 12)));
        o.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        o.push_back((char)(0x80 | (cp & 0x3F)));
    } else {
        o.push_back((char)(0xF0 | (cp >> 18)));
        o.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
        o.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        o.push_back((char)(0x80 | (cp & 0x3F)));
    }
}

// Containers that Ren'Py pickles as classes (RevertableList, defaultdict...) become
// plain LIST / DICT / SET values so the rest of the code needs no special cases.
int Pickle::makeObject(int cls, int args, bool reduce) {
    const std::string cn = vals_[cls].s;
    std::vector<int> a = kind(args) == TUPLE ? vals_[args].items : std::vector<int>();
    Kind as = NONE;
    if (cn == "__builtin__.list" || cn == "builtins.list" || endsWith(cn, "List") || cn == "collections.deque") as = LIST;
    else if (cn == "__builtin__.dict" || cn == "builtins.dict" || cn == "collections.defaultdict" ||
             cn == "collections.OrderedDict" || endsWith(cn, "Dict"))
        as = DICT;
    else if (cn == "__builtin__.set" || cn == "builtins.set" || cn == "__builtin__.frozenset" ||
             cn == "builtins.frozenset" || endsWith(cn, "Set"))
        as = SET;
    if (as != NONE) {
        int v = add(as);
        // defaultdict(list) has a factory as first argument, not contents.
        if (!a.empty() && cn != "collections.defaultdict") {
            Kind k0 = kind(a[0]);
            if ((as == DICT && k0 == DICT) || (as != DICT && (k0 == LIST || k0 == TUPLE || k0 == SET)))
                vals_[v].items = vals_[a[0]].items;
        }
        return v;
    }
    if (reduce && (cn == "copy_reg._reconstructor" || cn == "copyreg._reconstructor") && a.size() >= 1 &&
        kind(a[0]) == CLASS) {
        int v = add(OBJECT);
        vals_[v].cls = a[0];
        if (a.size() >= 3 && (kind(a[2]) == STR || kind(a[2]) == BYTES)) vals_[v].items.push_back(a[2]);
        return v;
    }
    int v = add(OBJECT);
    vals_[v].cls = cls;
    vals_[v].items = a;
    return v;
}

void Pickle::build(int obj, int state) {
    Value& o = vals_[obj];
    if (o.kind == DICT && kind(state) == DICT) {
        std::vector<int> add = vals_[state].items;
        vals_[obj].items.insert(vals_[obj].items.end(), add.begin(), add.end());
        return;
    }
    if (o.kind != OBJECT) return;
    // (dict or None, slots dict) -> one dict
    if (kind(state) == TUPLE && vals_[state].items.size() == 2) {
        int d = vals_[state].items[0], sl = vals_[state].items[1];
        if ((kind(d) == DICT || kind(d) == NONE) && (kind(sl) == DICT || kind(sl) == NONE)) {
            int m = add(DICT);
            if (kind(d) == DICT) vals_[m].items = vals_[d].items;
            if (kind(sl) == DICT) {
                const std::vector<int>& si = vals_[sl].items;
                vals_[m].items.insert(vals_[m].items.end(), si.begin(), si.end());
            }
            state = m;
        }
    }
    int prev = vals_[obj].state;
    if (prev >= 0 && kind(prev) == DICT && kind(state) == DICT) {
        int m = add(DICT);
        vals_[m].items = vals_[prev].items;
        const std::vector<int>& si = vals_[state].items;
        vals_[m].items.insert(vals_[m].items.end(), si.begin(), si.end());
        state = m;
    }
    vals_[obj].state = state;
}

bool Pickle::load(const uint8_t* d, size_t len) {
    vals_.clear();
    memo_.clear();
    err_.clear();
    root_ = -1;
    vals_.reserve(len / 4 + 16);
    std::vector<int> stack;
    std::vector<size_t> marks;
    size_t p = 0;
    auto need = [&](size_t n) { return p + n <= len; };
    auto u32 = [&](size_t at) {
        return (uint32_t)d[at] | ((uint32_t)d[at + 1] << 8) | ((uint32_t)d[at + 2] << 16) | ((uint32_t)d[at + 3] << 24);
    };
    auto u64 = [&](size_t at) { return (uint64_t)u32(at) | ((uint64_t)u32(at + 4) << 32); };
    auto pop = [&]() -> int {
        if (stack.empty()) return -1;
        int v = stack.back();
        stack.pop_back();
        return v;
    };
    auto popMark = [&](std::vector<int>& out) -> bool {
        if (marks.empty()) return false;
        size_t m = marks.back();
        marks.pop_back();
        if (m > stack.size()) return false;
        out.assign(stack.begin() + m, stack.end());
        stack.resize(m);
        return true;
    };
    auto readLine = [&](std::string& out) -> bool {
        size_t e = p;
        while (e < len && d[e] != '\n') e++;
        if (e >= len) return false;
        out.assign((const char*)d + p, e - p);
        p = e + 1;
        return true;
    };
    auto putMemo = [&](size_t idx) {
        if (stack.empty()) return;
        if (memo_.size() <= idx) memo_.resize(idx + 1, -1);
        memo_[idx] = stack.back();
    };
    auto getMemo = [&](size_t idx) -> bool {
        if (idx >= memo_.size() || memo_[idx] < 0) return fail("pickle: bad memo reference");
        stack.push_back(memo_[idx]);
        return true;
    };
    auto mkInt = [&](int64_t v) {
        int x = add(INT);
        vals_[x].i = v;
        stack.push_back(x);
    };
    std::vector<int> tmp;
    std::string line, line2;

    while (p < len) {
        uint8_t op = d[p++];
        switch (op) {
            case 0x80:  // PROTO
                if (!need(1)) return fail("pickle: truncated");
                p += 1;
                break;
            case 0x95:  // FRAME
                if (!need(8)) return fail("pickle: truncated");
                p += 8;
                break;
            case '.':  // STOP
                root_ = pop();
                if (root_ < 0) return fail("pickle: empty stack at STOP");
                return true;
            case '(':
                marks.push_back(stack.size());
                break;
            case ')':
                stack.push_back(add(TUPLE));
                break;
            case 0x85:
            case 0x86:
            case 0x87: {
                size_t n = op - 0x84;
                if (stack.size() < n) return fail("pickle: stack underflow");
                int t = add(TUPLE);
                vals_[t].items.assign(stack.end() - n, stack.end());
                stack.resize(stack.size() - n);
                stack.push_back(t);
                break;
            }
            case 't':
            case 'l':
            case 'd': {
                if (!popMark(tmp)) return fail("pickle: missing mark");
                int t = add(op == 't' ? TUPLE : op == 'l' ? LIST : DICT);
                vals_[t].items = tmp;
                stack.push_back(t);
                break;
            }
            case 0x91: {  // FROZENSET
                if (!popMark(tmp)) return fail("pickle: missing mark");
                int t = add(SET);
                vals_[t].items = tmp;
                stack.push_back(t);
                break;
            }
            case ']':
                stack.push_back(add(LIST));
                break;
            case '}':
                stack.push_back(add(DICT));
                break;
            case 0x8f:
                stack.push_back(add(SET));
                break;
            case 'a': {
                int v = pop();
                if (stack.empty() || v < 0) return fail("pickle: stack underflow");
                vals_[stack.back()].items.push_back(v);
                break;
            }
            case 'e':
            case 0x90: {  // APPENDS / ADDITEMS
                if (!popMark(tmp) || stack.empty()) return fail("pickle: missing mark");
                std::vector<int>& it = vals_[stack.back()].items;
                it.insert(it.end(), tmp.begin(), tmp.end());
                break;
            }
            case 's': {
                int v = pop(), k = pop();
                if (stack.empty() || k < 0) return fail("pickle: stack underflow");
                vals_[stack.back()].items.push_back(k);
                vals_[stack.back()].items.push_back(v);
                break;
            }
            case 'u': {
                if (!popMark(tmp) || stack.empty()) return fail("pickle: missing mark");
                std::vector<int>& it = vals_[stack.back()].items;
                it.insert(it.end(), tmp.begin(), tmp.end());
                break;
            }
            case 'N':
                stack.push_back(add(NONE));
                break;
            case 0x88:
            case 0x89: {
                int b = add(BOOL);
                vals_[b].i = op == 0x88;
                stack.push_back(b);
                break;
            }
            case 'J':
                if (!need(4)) return fail("pickle: truncated");
                mkInt((int32_t)u32(p));
                p += 4;
                break;
            case 'K':
                if (!need(1)) return fail("pickle: truncated");
                mkInt(d[p++]);
                break;
            case 'M':
                if (!need(2)) return fail("pickle: truncated");
                mkInt(d[p] | (d[p + 1] << 8));
                p += 2;
                break;
            case 0x8a:
            case 0x8b: {  // LONG1 / LONG4
                size_t n;
                if (op == 0x8a) {
                    if (!need(1)) return fail("pickle: truncated");
                    n = d[p++];
                } else {
                    if (!need(4)) return fail("pickle: truncated");
                    n = u32(p);
                    p += 4;
                }
                if (!need(n)) return fail("pickle: truncated");
                int64_t v = 0;
                for (size_t k = 0; k < n && k < 8; k++) v |= (int64_t)d[p + k] << (8 * k);
                if (n > 0 && n < 8 && (d[p + n - 1] & 0x80)) v -= (int64_t)1 << (8 * n);
                p += n;
                mkInt(v);
                break;
            }
            case 'I':
            case 'L':
                if (!readLine(line)) return fail("pickle: truncated");
                if (line == "01" || line == "00") {
                    int b = add(BOOL);
                    vals_[b].i = line == "01";
                    stack.push_back(b);
                } else {
                    mkInt(strtoll(line.c_str(), nullptr, 10));
                }
                break;
            case 'G': {
                if (!need(8)) return fail("pickle: truncated");
                uint64_t bits = 0;
                for (int k = 0; k < 8; k++) bits = (bits << 8) | d[p + k];
                p += 8;
                double f;
                memcpy(&f, &bits, 8);
                int x = add(FLOAT);
                vals_[x].f = f;
                stack.push_back(x);
                break;
            }
            case 'F': {
                if (!readLine(line)) return fail("pickle: truncated");
                int x = add(FLOAT);
                vals_[x].f = strtod(line.c_str(), nullptr);
                stack.push_back(x);
                break;
            }
            case 'X':
            case 'T':
            case 'B':
            case 0x8c:
            case 'U':
            case 'C':
            case 0x8d:
            case 0x8e:
            case 0x96: {
                size_t n;
                if (op == 0x8c || op == 'U' || op == 'C') {
                    if (!need(1)) return fail("pickle: truncated");
                    n = d[p++];
                } else if (op == 0x8d || op == 0x8e || op == 0x96) {
                    if (!need(8)) return fail("pickle: truncated");
                    n = (size_t)u64(p);
                    p += 8;
                } else {
                    if (!need(4)) return fail("pickle: truncated");
                    n = u32(p);
                    p += 4;
                }
                if (!need(n)) return fail("pickle: truncated");
                bool bytes = op == 'B' || op == 'C' || op == 0x8e || op == 0x96;
                stack.push_back(newStr(bytes ? BYTES : STR, d + p, n));
                p += n;
                break;
            }
            case 'V': {  // raw-unicode-escape
                if (!readLine(line)) return fail("pickle: truncated");
                std::string o;
                for (size_t k = 0; k < line.size(); k++) {
                    if (line[k] == '\\' && k + 5 < line.size() + 0 && line[k + 1] == 'u') {
                        appendUtf8(o, (uint32_t)strtoul(line.substr(k + 2, 4).c_str(), nullptr, 16));
                        k += 5;
                    } else {
                        appendUtf8(o, (uint8_t)line[k]);
                    }
                }
                int x = add(STR);
                vals_[x].s = o;
                stack.push_back(x);
                break;
            }
            case 'S': {  // repr() of a py2 str
                if (!readLine(line)) return fail("pickle: truncated");
                if (line.size() >= 2) line = line.substr(1, line.size() - 2);
                std::string o;
                for (size_t k = 0; k < line.size(); k++) {
                    char c = line[k];
                    if (c == '\\' && k + 1 < line.size()) {
                        char n = line[++k];
                        if (n == 'n') o.push_back('\n');
                        else if (n == 't') o.push_back('\t');
                        else if (n == 'x' && k + 2 < line.size()) {
                            o.push_back((char)strtoul(line.substr(k + 1, 2).c_str(), nullptr, 16));
                            k += 2;
                        } else o.push_back(n);
                    } else o.push_back(c);
                }
                int x = add(STR);
                vals_[x].s = o;
                stack.push_back(x);
                break;
            }
            case 'c':
            case 'i': {  // GLOBAL / INST
                if (!readLine(line) || !readLine(line2)) return fail("pickle: truncated");
                int c = add(CLASS);
                vals_[c].s = line + "." + line2;
                if (op == 'c') {
                    stack.push_back(c);
                } else {
                    if (!popMark(tmp)) return fail("pickle: missing mark");
                    int t = add(TUPLE);
                    vals_[t].items = tmp;
                    stack.push_back(makeObject(c, t, false));
                }
                break;
            }
            case 0x93: {  // STACK_GLOBAL
                int name = pop(), mod = pop();
                if (name < 0 || mod < 0) return fail("pickle: stack underflow");
                int c = add(CLASS);
                vals_[c].s = vals_[mod].s + "." + vals_[name].s;
                stack.push_back(c);
                break;
            }
            case 'o': {  // OBJ
                if (!popMark(tmp) || tmp.empty()) return fail("pickle: bad OBJ");
                int c = tmp[0];
                int t = add(TUPLE);
                vals_[t].items.assign(tmp.begin() + 1, tmp.end());
                stack.push_back(makeObject(c, t, false));
                break;
            }
            case 0x81:    // NEWOBJ
            case 'R': {   // REDUCE
                int args = pop(), c = pop();
                if (c < 0) return fail("pickle: stack underflow");
                if (kind(c) != CLASS) {  // calling something odd: keep a placeholder
                    stack.push_back(add(NONE));
                    break;
                }
                stack.push_back(makeObject(c, args, op == 'R'));
                break;
            }
            case 0x92: {  // NEWOBJ_EX
                pop();    // kwargs
                int args = pop(), c = pop();
                if (c < 0 || kind(c) != CLASS) return fail("pickle: bad NEWOBJ_EX");
                stack.push_back(makeObject(c, args, false));
                break;
            }
            case 'b': {  // BUILD
                int st = pop();
                if (stack.empty() || st < 0) return fail("pickle: stack underflow");
                build(stack.back(), st);
                break;
            }
            case 'q':
                if (!need(1)) return fail("pickle: truncated");
                putMemo(d[p++]);
                break;
            case 'r':
                if (!need(4)) return fail("pickle: truncated");
                putMemo(u32(p));
                p += 4;
                break;
            case 0x94:
                putMemo(memo_.size());
                break;
            case 'p':
                if (!readLine(line)) return fail("pickle: truncated");
                putMemo((size_t)atol(line.c_str()));
                break;
            case 'h':
                if (!need(1)) return fail("pickle: truncated");
                if (!getMemo(d[p++])) return false;
                break;
            case 'j':
                if (!need(4)) return fail("pickle: truncated");
                if (!getMemo(u32(p))) return false;
                p += 4;
                break;
            case 'g':
                if (!readLine(line)) return fail("pickle: truncated");
                if (!getMemo((size_t)atol(line.c_str()))) return false;
                break;
            case '0':
                pop();
                break;
            case '1':
                if (!popMark(tmp)) return fail("pickle: missing mark");
                break;
            case '2':
                if (stack.empty()) return fail("pickle: stack underflow");
                stack.push_back(stack.back());
                break;
            case 'P':
                if (!readLine(line)) return fail("pickle: truncated");
                stack.push_back(add(NONE));
                break;
            case 'Q':
                pop();
                stack.push_back(add(NONE));
                break;
            case 0x82:
            case 0x83:
            case 0x84: {
                size_t n = op == 0x82 ? 1 : op == 0x83 ? 2 : 4;
                if (!need(n)) return fail("pickle: truncated");
                p += n;
                stack.push_back(add(NONE));
                break;
            }
            default: {
                char buf[48];
                snprintf(buf, sizeof buf, "pickle: unknown opcode 0x%02x", op);
                return fail(buf);
            }
        }
        if (!err_.empty()) return false;
    }
    return fail("pickle: no STOP");
}

const std::string& Pickle::className(int v) const {
    if (kind(v) != OBJECT || vals_[v].cls < 0) return kEmpty;
    return vals_[vals_[v].cls].s;
}

std::string Pickle::shortName(int v) const {
    const std::string& c = className(v);
    size_t dot = c.rfind('.');
    return dot == std::string::npos ? c : c.substr(dot + 1);
}

int Pickle::dictGet(int dict, const char* key) const {
    if (kind(dict) != DICT) return -1;
    const std::vector<int>& it = vals_[dict].items;
    for (size_t k = 0; k + 1 < it.size(); k += 2) {
        const Value& kv = vals_[it[k]];
        if ((kv.kind == STR || kv.kind == BYTES) && kv.s == key) return it[k + 1];
    }
    return -1;
}

int Pickle::attr(int obj, const char* name) const {
    if (kind(obj) != OBJECT) return -1;
    return dictGet(vals_[obj].state, name);
}

std::string Pickle::str(int v) const {
    Kind k = kind(v);
    if (k == STR || k == BYTES) return vals_[v].s;
    if (k == OBJECT && !vals_[v].items.empty()) {
        int a = vals_[v].items[0];
        if (kind(a) == STR || kind(a) == BYTES) return vals_[a].s;
    }
    if (k == INT) return std::to_string(vals_[v].i);
    return "";
}

bool Pickle::truthy(int v) const {
    switch (kind(v)) {
        case NONE: return false;
        case BOOL:
        case INT: return vals_[v].i != 0;
        case FLOAT: return vals_[v].f != 0;
        case STR:
        case BYTES: return !vals_[v].s.empty();
        case TUPLE:
        case LIST:
        case SET:
        case DICT: return !vals_[v].items.empty();
        default: return true;
    }
}

int64_t Pickle::integer(int v) const {
    Kind k = kind(v);
    if (k == INT || k == BOOL) return vals_[v].i;
    if (k == FLOAT) return (int64_t)vals_[v].f;
    return 0;
}

const std::vector<int>& Pickle::seq(int v) const {
    Kind k = kind(v);
    if (k == TUPLE || k == LIST || k == SET) return vals_[v].items;
    return empty_;
}

int Pickle::item(int v, size_t idx) const {
    const std::vector<int>& s = seq(v);
    return idx < s.size() ? s[idx] : -1;
}

std::string Pickle::pyCode(int v) const {
    if (kind(v) == OBJECT && shortName(v) == "PyCode") {
        int st = vals_[v].state;
        // Ren'Py 6.99+: state = (version, source, location, mode[, py])
        if (kind(st) == TUPLE && vals_[st].items.size() >= 2) return str(vals_[st].items[1]);
        int src = attr(v, "source");
        if (src >= 0) return str(src);
        return "";
    }
    return str(v);
}

void Pickle::clear() {
    vals_.clear();
    memo_.clear();
    err_.clear();
    root_ = -1;
}

int Pickle::mkBool(bool b) {
    int v = add(BOOL);
    vals_[v].i = b;
    return v;
}

int Pickle::mkInt(int64_t i) {
    int v = add(INT);
    vals_[v].i = i;
    return v;
}

int Pickle::mkStr(const std::string& s) {
    int v = add(STR);
    vals_[v].s = s;
    return v;
}

int Pickle::mkSeq(Kind k, const std::vector<int>& items) {
    int v = add(k);
    vals_[v].items = items;
    return v;
}

int Pickle::mkObject(const std::string& cls) {
    int c = add(CLASS);
    vals_[c].s = cls;
    int st = add(DICT);
    int o = add(OBJECT);
    vals_[o].cls = c;
    vals_[o].state = st;
    return o;
}

void Pickle::setAttr(int obj, const char* name, int v) {
    if (kind(obj) != OBJECT) return;
    int st = vals_[obj].state;
    std::vector<int>& it = vals_[st].items;
    for (size_t k = 0; k + 1 < it.size(); k += 2)
        if (vals_[it[k]].s == name) {
            it[k + 1] = v;
            return;
        }
    int key = mkStr(name);
    vals_[st].items.push_back(key);
    vals_[st].items.push_back(v);
}

void Pickle::append(int list, int v) {
    if (list >= 0) vals_[list].items.push_back(v);
}

}  // namespace py
}  // namespace vn
