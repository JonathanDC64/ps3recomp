/*
 * ps3recomp -- patch files for the running program (include/ps3emu/ppu_patch.h, docs/PATCHES.md)
 *
 * Reads RPCS3's patch.yml (version 1.2) with a small reader for the part of YAML those files use: block maps and
 * sequences by indentation, flow sequences ("[ be32, 0x10000, 0x60000000 ]"), quoted and plain scalars, comments,
 * block scalars (skipped text), and anchors with aliases ("&name", "*name"; the "load" type). Then each patch for
 * the running program is checked write by write and applied whole, or left out with the reason in the log.
 */
#include "ps3emu/ppu_patch.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace {

ppu_patch_guard_fn s_guard = nullptr;
char s_key[45] = "";

/* ---- the key: SHA-1, as RPCS3 hashes the program ------------------------ */

struct Sha1 {
    uint32_t h[5] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u};
    uint64_t len = 0;
    uint8_t buf[64] = {};
    size_t n = 0;

    static uint32_t rol(uint32_t x, int k) { return (x << k) | (x >> (32 - k)); }
    void block(const uint8_t* p)
    {
        uint32_t w[80];
        for (int i = 0; i < 16; i++)
            w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
        for (int i = 16; i < 80; i++) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; i++) {
            uint32_t f, k;
            if (i < 20) { f = (b & c) | (~b & d); k = 0x5A827999u; }
            else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1u; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDCu; }
            else { f = b ^ c ^ d; k = 0xCA62C1D6u; }
            const uint32_t t = rol(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rol(b, 30); b = a; a = t;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }
    void update(const uint8_t* p, size_t size)
    {
        len += size;
        while (size) {
            if (n == 0 && size >= 64) { block(p); p += 64; size -= 64; continue; }
            const size_t k = std::min(size, 64 - n);
            memcpy(buf + n, p, k);
            n += k; p += k; size -= k;
            if (n == 64) { block(buf); n = 0; }
        }
    }
    void finish(uint8_t out[20])
    {
        const uint64_t bits = len * 8;
        const uint8_t one = 0x80, zero = 0;
        update(&one, 1);
        while (n != 56) update(&zero, 1);
        uint8_t lb[8];
        for (int i = 0; i < 8; i++) lb[i] = (uint8_t)(bits >> (56 - 8 * i));
        update(lb, 8);
        for (int i = 0; i < 20; i++) out[i] = (uint8_t)(h[i / 4] >> (24 - 8 * (i % 4)));
    }
};

uint16_t be16(const uint8_t* p) { return (uint16_t)(p[0] << 8 | p[1]); }
uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
uint64_t be64(const uint8_t* p) { return (uint64_t)be32(p) << 32 | be32(p + 4); }

typedef std::pair<uint32_t, uint32_t> Range;   /* [first, end) */

/* What a patch may touch: the loaded segments, and the code in them (which it may not) */
struct Program {
    char key[45] = "";
    std::vector<Range> loaded;
    std::vector<Range> code;
};

bool read_program(const uint8_t* elf, size_t size, Program& prog)
{
    if (!elf || size < 64 || memcmp(elf, "\x7F" "ELF", 4) != 0 || elf[4] != 2 || elf[5] != 2) return false;
    const uint64_t phoff = be64(elf + 32), shoff = be64(elf + 40);
    const uint16_t phentsize = be16(elf + 54), phnum = be16(elf + 56);
    const uint16_t shentsize = be16(elf + 58), shnum = be16(elf + 60);
    if (phentsize < 56) return false;
    /* RPCS3's PPUModule.cpp ppu_load_exec: each program header's type and flags; for a LOAD segment with memory,
     * its address, its memory size and its bytes (all as stored: big-endian) */
    Sha1 sha;
    std::vector<Range> exec_segments;
    for (uint16_t i = 0; i < phnum; i++) {
        const uint64_t at = phoff + (uint64_t)i * phentsize;
        if (at + 56 > size) return false;
        const uint8_t* ph = elf + at;
        sha.update(ph, 8);
        const uint32_t type = be32(ph), flags = be32(ph + 4);
        const uint64_t off = be64(ph + 8), vaddr = be64(ph + 16), filesz = be64(ph + 32), memsz = be64(ph + 40);
        if (type != 1 || !memsz) continue;
        if (off > size || filesz > size - off || vaddr + memsz > 0x100000000ull) return false;
        sha.update(ph + 16, 8);
        sha.update(ph + 40, 8);
        sha.update(elf + off, (size_t)filesz);
        prog.loaded.push_back(Range((uint32_t)vaddr, (uint32_t)(vaddr + memsz)));
        if (flags & 1) exec_segments.push_back(prog.loaded.back());
    }
    uint8_t digest[20];
    sha.finish(digest);
    static const char hex[] = "0123456789abcdef";
    memcpy(prog.key, "PPU-", 4);
    for (int i = 0; i < 20; i++) {
        prog.key[4 + 2 * i] = hex[digest[i] >> 4];
        prog.key[5 + 2 * i] = hex[digest[i] & 15];
    }
    prog.key[44] = 0;
    /* The code: the executable sections (SHF_EXECINSTR); without section headers, the executable segments whole */
    if (shoff && shentsize >= 40)
        for (uint16_t i = 0; i < shnum; i++) {
            const uint64_t at = shoff + (uint64_t)i * shentsize;
            if (at + 40 > size) break;
            const uint8_t* sh = elf + at;
            const uint64_t flags = be64(sh + 8), addr = be64(sh + 16), sz = be64(sh + 32);
            if ((flags & 4) && sz && addr + sz <= 0x100000000ull)
                prog.code.push_back(Range((uint32_t)addr, (uint32_t)(addr + sz)));
        }
    if (prog.code.empty()) prog.code = exec_segments;
    return true;
}

/* ---- the YAML reader ------------------------------------------------------ */

struct Node;
typedef std::shared_ptr<Node> NodeP;

struct Node {
    enum Kind { Null, Scalar, Map, Seq } kind = Null;
    std::string text;                                  /* a scalar */
    std::vector<std::pair<std::string, NodeP>> map;    /* in the file's order */
    std::vector<NodeP> seq;
    int line = 0;

    const Node* at(const std::string& key) const
    {
        for (const auto& kv : map)
            if (kv.first == key) return kv.second.get();
        return nullptr;
    }
};

struct Line {
    int indent;
    std::string text;   /* without the indent, the comment and trailing blanks */
    int no;             /* 1-based */
};

std::string trim(const std::string& s)
{
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t')) a++;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r')) b--;
    return s.substr(a, b - a);
}

class Reader {
public:
    std::string error;
    int error_line = 0;

    NodeP read(const char* text, size_t len)
    {
        split(text, len);
        if (lines_.empty()) return std::make_shared<Node>();
        NodeP root = block(lines_[0].indent);
        if (error.empty() && i_ < lines_.size()) fail(lines_[i_].no, "this line's indentation doesn't fit the lines above");
        return error.empty() ? root : nullptr;
    }

private:
    std::vector<Line> lines_;
    size_t i_ = 0;
    std::map<std::string, NodeP> anchors_;

    void fail(int no, const std::string& why)
    {
        if (error.empty()) { error = why; error_line = no; }
    }
    NodeP make(Node::Kind kind, int no, const std::string& text = std::string())
    {
        NodeP n = std::make_shared<Node>();
        n->kind = kind;
        n->line = no;
        n->text = text;
        return n;
    }

    /* Lines, without comments ('#' at the start or after a blank, outside quotes) and blank lines */
    void split(const char* text, size_t len)
    {
        size_t p = 0;
        int no = 0;
        while (p < len) {
            size_t e = p;
            while (e < len && text[e] != '\n') e++;
            std::string raw(text + p, e - p);
            p = e + 1;
            no++;
            if (no == 1 && raw.size() >= 3 && (unsigned char)raw[0] == 0xEF && (unsigned char)raw[1] == 0xBB &&
                (unsigned char)raw[2] == 0xBF)
                raw.erase(0, 3);
            int indent = 0;
            while (indent < (int)raw.size() && raw[indent] == ' ') indent++;
            char quote = 0;
            size_t cut = raw.size();
            for (size_t k = (size_t)indent; k < raw.size(); k++) {
                const char c = raw[k];
                if (quote) {
                    if (c == '\\' && quote == '"') k++;
                    else if (c == quote) quote = 0;
                } else if (c == '"' || c == '\'') {
                    if (k == (size_t)indent || strchr(" [,:-", raw[k - 1])) quote = c;
                } else if (c == '#' && (k == (size_t)indent || raw[k - 1] == ' ' || raw[k - 1] == '\t')) {
                    cut = k;
                    break;
                }
            }
            const std::string t = trim(raw.substr((size_t)indent, cut - (size_t)indent));
            if (t.empty() || t == "---" || t == "...") continue;
            lines_.push_back(Line{indent, t, no});
        }
    }

    static bool seq_item(const std::string& t) { return t == "-" || (t.size() >= 2 && t[0] == '-' && t[1] == ' '); }

    /* Where a "key: value" line's colon is (outside quotes and brackets, followed by a blank or the end), or npos */
    static size_t key_colon(const std::string& t)
    {
        char quote = 0;
        int depth = 0;
        for (size_t k = 0; k < t.size(); k++) {
            const char c = t[k];
            if (quote) {
                if (c == '\\' && quote == '"') k++;
                else if (c == quote) quote = 0;
            } else if ((c == '"' || c == '\'') && (k == 0 || strchr(" [,", t[k - 1]))) {
                quote = c;
            } else if (c == '[' || c == '{') {
                depth++;
            } else if (c == ']' || c == '}') {
                depth--;
            } else if (c == ':' && depth == 0 && (k + 1 == t.size() || t[k + 1] == ' ')) {
                return k;
            }
        }
        return std::string::npos;
    }

    /* A quoted scalar starting at s[p] ('"' or '\''), unescaped; p ends after the closing quote */
    std::string quoted(const std::string& s, size_t& p, int no)
    {
        const char q = s[p++];
        std::string out;
        while (p < s.size()) {
            const char c = s[p++];
            if (c == q) {
                if (q == '\'' && p < s.size() && s[p] == '\'') { out += '\''; p++; continue; }
                return out;
            }
            if (c == '\\' && q == '"' && p < s.size()) {
                const char e = s[p++];
                switch (e) {
                case 'n': out += '\n'; break;
                case 't': out += '\t'; break;
                case 'r': out += '\r'; break;
                case '0': out += '\0'; break;
                case 'x':
                    if (p + 2 <= s.size()) { out += (char)strtoul(s.substr(p, 2).c_str(), nullptr, 16); p += 2; }
                    break;
                default: out += e; break;   /* \" \\ \/ */
                }
                continue;
            }
            out += c;
        }
        fail(no, "a quote isn't closed");
        return out;
    }

    NodeP alias(const std::string& t, int no)
    {
        const auto it = anchors_.find(t.substr(1));
        if (it == anchors_.end()) {
            fail(no, "no anchor named " + t.substr(1) + " above this line");
            return make(Node::Null, no);
        }
        return it->second;
    }

    /* A flow sequence starting at s[p] ('[') */
    NodeP flow(const std::string& s, size_t& p, int no)
    {
        NodeP n = make(Node::Seq, no);
        p++;
        for (;;) {
            while (p < s.size() && s[p] == ' ') p++;
            if (p >= s.size()) { fail(no, "a '[' isn't closed"); return n; }
            if (s[p] == ']') { p++; return n; }
            NodeP item;
            if (s[p] == '[') {
                item = flow(s, p, no);
            } else if (s[p] == '"' || s[p] == '\'') {
                item = make(Node::Scalar, no, quoted(s, p, no));
            } else {
                size_t q = p;
                while (q < s.size() && s[q] != ',' && s[q] != ']') q++;
                const std::string t = trim(s.substr(p, q - p));
                p = q;
                item = !t.empty() && t[0] == '*' ? alias(t, no) : make(Node::Scalar, no, t);
            }
            n->seq.push_back(item);
            while (p < s.size() && s[p] == ' ') p++;
            if (p < s.size() && s[p] == ',') p++;
            else if (p < s.size() && s[p] != ']') { fail(no, "expected ',' or ']'"); return n; }
        }
    }

    static bool open_brackets(const std::string& s)
    {
        int depth = 0;
        char quote = 0;
        for (size_t k = 0; k < s.size(); k++) {
            const char c = s[k];
            if (quote) {
                if (c == '\\' && quote == '"') k++;
                else if (c == quote) quote = 0;
            } else if (c == '"' || c == '\'') quote = c;
            else if (c == '[') depth++;
            else if (c == ']') depth--;
        }
        return depth > 0;
    }

    /* A value on a line ("[ ... ]", "*name", a quoted or a plain scalar). A flow sequence may go on to more lines. */
    NodeP value(std::string t, int no)
    {
        if (t[0] == '[') {
            while (open_brackets(t) && i_ < lines_.size()) t += " " + lines_[i_++].text;
            size_t p = 0;
            NodeP n = flow(t, p, no);
            if (trim(t.substr(std::min(p, t.size()))).size()) fail(no, "text after a ']'");
            return n;
        }
        if (t[0] == '*') return alias(t, no);
        if (t[0] == '"' || t[0] == '\'') {
            size_t p = 0;
            return make(Node::Scalar, no, quoted(t, p, no));
        }
        return make(Node::Scalar, no, t);   /* (a flow map "{...}" stays text: no patch field uses one) */
    }

    /* A value after "key:" or "-": an anchor, a block scalar, more indented lines, or something on the line */
    NodeP after(std::string rest, int ind, int no, bool seq_parent)
    {
        std::string anchor;
        if (!rest.empty() && rest[0] == '&') {
            const size_t sp = rest.find(' ');
            anchor = rest.substr(1, sp == std::string::npos ? std::string::npos : sp - 1);
            rest = sp == std::string::npos ? std::string() : trim(rest.substr(sp));
        }
        NodeP v;
        if (rest.empty()) {
            if (i_ < lines_.size() && lines_[i_].indent > ind) v = block(lines_[i_].indent);
            else if (!seq_parent && i_ < lines_.size() && lines_[i_].indent == ind && seq_item(lines_[i_].text))
                v = seq(ind);   /* "key:" with its "- " items at the key's own indent */
            else v = make(Node::Null, no);
        } else if (rest[0] == '|' || rest[0] == '>') {
            std::string text;
            while (i_ < lines_.size() && lines_[i_].indent > ind) text += lines_[i_++].text + "\n";
            v = make(Node::Scalar, no, text);
        } else {
            v = value(rest, no);
        }
        if (!anchor.empty()) anchors_[anchor] = v;
        return v;
    }

    NodeP block(int ind)
    {
        if (seq_item(lines_[i_].text)) return seq(ind);
        if (key_colon(lines_[i_].text) != std::string::npos) return map(ind);
        /* a scalar on lines of its own (an anchored note, a quoted text over several lines): one value */
        const int no = lines_[i_].no;
        std::string t = lines_[i_++].text;
        while (i_ < lines_.size() && lines_[i_].indent >= ind && !seq_item(lines_[i_].text) &&
               (lines_[i_].indent > ind || key_colon(lines_[i_].text) == std::string::npos))
            t += " " + lines_[i_++].text;
        return value(t, no);
    }

    NodeP seq(int ind)
    {
        NodeP n = make(Node::Seq, lines_[i_].no);
        while (error.empty() && i_ < lines_.size() && lines_[i_].indent == ind && seq_item(lines_[i_].text)) {
            Line& L = lines_[i_];
            const std::string rest = trim(L.text.substr(1));
            if (!rest.empty() && !strchr("[\"'*&{|>", rest[0]) && key_colon(rest) != std::string::npos) {
                /* "- key: value": a map whose first entry is on the dash's line */
                const int col = ind + (int)(L.text.size() - rest.size());
                L.indent = col;
                L.text = rest;
                n->seq.push_back(map(col));
                continue;
            }
            i_++;
            n->seq.push_back(after(rest, ind, L.no, true));
        }
        return n;
    }

    NodeP map(int ind)
    {
        NodeP n = make(Node::Map, lines_[i_].no);
        while (error.empty() && i_ < lines_.size() && lines_[i_].indent == ind && !seq_item(lines_[i_].text)) {
            const Line L = lines_[i_];
            const size_t c = key_colon(L.text);
            if (c == std::string::npos) { fail(L.no, "expected 'key: value'"); return n; }
            std::string key = trim(L.text.substr(0, c));
            if (!key.empty() && (key[0] == '"' || key[0] == '\'')) {
                size_t p = 0;
                key = quoted(key, p, L.no);
            }
            i_++;
            n->map.emplace_back(key, after(trim(L.text.substr(c + 1)), ind, L.no, false));
        }
        return n;
    }
};

/* ---- patches ------------------------------------------------------------- */

struct Write {
    uint32_t addr;
    std::vector<uint8_t> bytes;
};

bool number(const std::string& t, uint64_t& v, bool& negative)
{
    std::string s = trim(t);
    negative = false;
    if (!s.empty() && (s[0] == '-' || s[0] == '+')) { negative = s[0] == '-'; s.erase(0, 1); }
    if (s.empty()) return false;
    int base = 10;
    if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) { base = 16; s.erase(0, 2); }
    char* end = nullptr;
    errno = 0;
    v = strtoull(s.c_str(), &end, base);
    return errno == 0 && end && *end == 0 && s[0] != '-' && s[0] != '+';
}

/* An integer for a field of `bytes` bytes: any value of the unsigned type, or a negative one of the signed */
bool integer(const std::string& t, int bytes, uint64_t& out)
{
    uint64_t v;
    bool neg;
    if (!number(t, v, neg)) return false;
    const uint64_t umax = bytes == 8 ? ~0ull : (1ull << (8 * bytes)) - 1;
    if (!neg) {
        if (v > umax) return false;
        out = v;
        return true;
    }
    if (v > (1ull << (8 * bytes - 1))) return false;
    out = (0 - v) & umax;
    return true;
}

std::string hex32(uint32_t v)
{
    char b[16];
    snprintf(b, sizeof b, "0x%08X", v);
    return b;
}

struct Builder {
    const Node* config = nullptr;   /* the patch's "Configurable Values" */
    std::vector<Write> writes;
    std::string why;                /* the first reason it can't be applied */

    void no(const std::string& w) { if (why.empty()) why = w; }

    /* A value field: a configurable value's name stands for its "Value" */
    std::string field(const Node* n) const
    {
        if (!n || n->kind != Node::Scalar) return std::string();
        if (config && config->kind == Node::Map)
            if (const Node* c = config->at(n->text))
                if (const Node* v = c->at("Value"); v && v->kind == Node::Scalar) return v->text;
        return n->text;
    }

    void put(uint32_t addr, uint64_t v, int bytes, bool big)
    {
        Write w{addr, std::vector<uint8_t>((size_t)bytes)};
        for (int k = 0; k < bytes; k++) w.bytes[(size_t)k] = (uint8_t)(v >> (8 * (big ? bytes - 1 - k : k)));
        writes.push_back(w);
    }

    void entry(const Node* e, uint64_t modifier, int depth)
    {
        if (!e || e->kind != Node::Seq || e->seq.size() < 2 || e->seq[0]->kind != Node::Scalar) {
            no("an entry (line " + std::to_string(e ? e->line : 0) + ") isn't [ type, address, value ]");
            return;
        }
        const std::string type = e->seq[0]->text;
        const Node* addr_node = e->seq[1].get();
        const Node* value_node = e->seq.size() > 2 ? e->seq[2].get() : nullptr;
        if (type == "load") {
            uint64_t mod = 0;
            bool neg;
            if (value_node && !number(field(value_node), mod, neg)) { no("a load's offset isn't a number"); return; }
            if (addr_node->kind != Node::Seq) { no("a load names no anchor of entries"); return; }
            if (depth > 16) { no("loads nest too deep"); return; }
            for (const NodeP& sub : addr_node->seq) entry(sub.get(), modifier + mod, depth + 1);
            return;
        }
        static const char* const kNeedCode[] = {"alloc", "code_alloc", "jump", "jump_link", "jump_func", "bp_exec"};
        for (const char* t : kNeedCode)
            if (type == t) {
                no("it uses '" + type + "', which adds code: the program would need lifting again");
                return;
            }
        if (type == "move_file" || type == "hide_file") {
            no("it uses '" + type + "': a mod puts its files in place of the game's instead");
            return;
        }
        uint64_t a;
        bool neg;
        if (addr_node->kind != Node::Scalar || !number(addr_node->text, a, neg) || neg || a + modifier > 0xFFFFFFFFull) {
            no("an address (line " + std::to_string(e->line) + ") isn't one");
            return;
        }
        const uint32_t addr = (uint32_t)(a + modifier);
        const std::string v = field(value_node);
        int bytes = 0;
        bool big = true;
        if (type == "byte") bytes = 1;
        else if (type == "be16" || type == "le16") bytes = 2;
        else if (type == "be32" || type == "le32" || type == "bd32") bytes = 4;
        else if (type == "be64" || type == "le64" || type == "bd64") bytes = 8;
        if (bytes) {
            big = type[0] == 'b';
            uint64_t x;
            if (!integer(v, bytes, x)) { no("a value (line " + std::to_string(e->line) + ") doesn't fit " + type); return; }
            put(addr, x, bytes, big);
            return;
        }
        if (type == "bef32" || type == "lef32" || type == "bef64" || type == "lef64") {
            char* end = nullptr;
            const std::string s = trim(v);
            const double d = strtod(s.c_str(), &end);
            if (s.empty() || !end || *end) { no("a value (line " + std::to_string(e->line) + ") isn't a number"); return; }
            uint64_t x;
            if (type[3] == '3') {
                const float f = (float)d;
                uint32_t u;
                memcpy(&u, &f, 4);
                x = u;
                bytes = 4;
            } else {
                memcpy(&x, &d, 8);
                bytes = 8;
            }
            put(addr, x, bytes, type[0] == 'b');
            return;
        }
        if (type == "utf8" || type == "c_utf8") {
            Write w{addr, std::vector<uint8_t>(v.begin(), v.end())};
            if (type == "c_utf8") w.bytes.push_back(0);
            if (!w.bytes.empty()) writes.push_back(w);
            return;
        }
        no("it uses '" + type + "', which this reader doesn't know");
    }
};

bool inside(const std::vector<Range>& ranges, uint32_t a, uint64_t end)
{
    for (const Range& r : ranges)
        if (a >= r.first && end <= r.second) return true;
    return false;
}

const Range* overlap(const std::vector<Range>& ranges, uint32_t a, uint64_t end)
{
    for (const Range& r : ranges)
        if (a < r.second && end > r.first) return &r;
    return nullptr;
}

/* Why the writes can't be made ("" when they can) */
std::string check(const Program& prog, const std::vector<Write>& writes)
{
    for (const Write& w : writes) {
        const uint64_t end = (uint64_t)w.addr + w.bytes.size();
        if (overlap(prog.code, w.addr, end))
            return "it changes the program's code at " + hex32(w.addr) +
                   ", and the code was lifted from the original: the program would need lifting again";
        if (!inside(prog.loaded, w.addr, end)) return "it writes at " + hex32(w.addr) + ", outside the program";
        if (s_guard) {
            char why[256] = "";
            if (s_guard(w.addr, (uint32_t)w.bytes.size(), why, sizeof why))
                return why[0] ? std::string(why) : "the title refuses a write at " + hex32(w.addr);
        }
    }
    return std::string();
}

bool block_for(const std::string& key, const char* prog_key)
{
    const size_t n = strlen(prog_key);
    return key == prog_key || (key.size() > n + 1 && key.compare(key.size() - n, n, prog_key) == 0 &&
                               key[key.size() - n - 1] == '-');
}

int apply(const char* text, size_t len, const char* name, const Program& prog, uint8_t* mem)
{
    Reader reader;
    const NodeP root = reader.read(text, len);
    if (!root) {
        fprintf(stderr, "[patch] %s: not read: line %d: %s\n", name, reader.error_line, reader.error.c_str());
        return -1;
    }
    if (root->kind != Node::Map) {
        fprintf(stderr, "[patch] %s: not read: it isn't a patch file (no 'key:' lines at the top)\n", name);
        return -1;
    }
    if (const Node* v = root->at("Version"); v && v->kind == Node::Scalar && v->text != "1.2")
        fprintf(stderr, "[patch] %s: written for version %s of the format, read as 1.2\n", name, v->text.c_str());
    int applied = 0, found = 0;
    std::vector<std::string> others;
    for (const auto& block : root->map) {
        if (block.first == "Version" || block.first == "Anchors") continue;
        if (!block_for(block.first, prog.key)) {
            if (others.size() < 3) others.push_back(block.first);
            continue;
        }
        if (block.second->kind != Node::Map) continue;
        for (const auto& patch : block.second->map) {
            found++;
            const Node* p = patch.second.get();
            const Node* list = p->kind == Node::Map ? p->at("Patch") : nullptr;
            Builder b;
            b.config = p->kind == Node::Map ? p->at("Configurable Values") : nullptr;
            if (!list || list->kind != Node::Seq) b.no("it has no 'Patch:' list");
            else
                for (const NodeP& e : list->seq) b.entry(e.get(), 0, 0);
            std::string why = b.why;
            if (why.empty()) why = check(prog, b.writes);
            if (!why.empty()) {
                fprintf(stderr, "[patch] %s: \"%s\" not applied: %s\n", name, patch.first.c_str(), why.c_str());
                continue;
            }
            size_t bytes = 0;
            for (const Write& w : b.writes) {
                memcpy(mem + w.addr, w.bytes.data(), w.bytes.size());
                bytes += w.bytes.size();
            }
            fprintf(stderr, "[patch] %s: \"%s\" applied (%zu writes, %zu bytes)\n", name, patch.first.c_str(),
                    b.writes.size(), bytes);
            applied++;
        }
    }
    if (!found) {
        std::string list;
        for (const std::string& o : others) list += (list.empty() ? "" : ", ") + o;
        fprintf(stderr, "[patch] %s: nothing for this program (%s)%s%s\n", name, prog.key,
                list.empty() ? "" : "; it has patches for ", list.c_str());
    }
    return applied;
}

}  // namespace

extern "C" void ppu_patch_set_guard(ppu_patch_guard_fn fn) { s_guard = fn; }

extern "C" const char* ppu_patch_key(void) { return s_key; }

extern "C" int ppu_patch_elf_key(const uint8_t* elf, size_t size, char key[45])
{
    Program prog;
    if (!read_program(elf, size, prog)) return 0;
    memcpy(key, prog.key, sizeof prog.key);
    return 1;
}

extern "C" int ppu_patch_apply_text(const char* text, size_t len, const char* name, const uint8_t* elf, size_t size,
                                    uint8_t* mem)
{
    Program prog;
    if (!read_program(elf, size, prog)) {
        fprintf(stderr, "[patch] %s: the program isn't an ELF this reader knows\n", name);
        return -1;
    }
    return apply(text, len, name, prog, mem);
}

extern "C" int ppu_patch_load(const uint8_t* elf, size_t size, uint8_t* mem)
{
    const char* files = getenv("PS3_PATCHES");
    if (!files || !*files) return 0;
    Program prog;
    if (!read_program(elf, size, prog)) {
        fprintf(stderr, "[patch] the program isn't an ELF this reader knows: no patches\n");
        return 0;
    }
    memcpy(s_key, prog.key, sizeof s_key);
    int applied = 0;
    const std::string all(files);
    size_t at = 0;
    while (at <= all.size()) {
        size_t bar = all.find('|', at);
        if (bar == std::string::npos) bar = all.size();
        const std::string path = all.substr(at, bar - at);
        at = bar + 1;
        if (path.empty()) continue;
        FILE* f = fopen(path.c_str(), "rb");
        if (!f) {
            fprintf(stderr, "[patch] %s: cannot open\n", path.c_str());
            continue;
        }
        std::string text;
        char buf[65536];
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, f)) > 0) text.append(buf, n);
        fclose(f);
        const int a = apply(text.data(), text.size(), path.c_str(), prog, mem);
        if (a > 0) applied += a;
    }
    fprintf(stderr, "[patch] %d patch(es) applied to %s\n", applied, prog.key);
    return applied;
}
