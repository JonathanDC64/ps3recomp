/*
 * ps3recomp -- patch files for the running program (include/ps3emu/ppu_patch.h, docs/PATCHES.md)
 *
 * Reads RPCS3's patch.yml (version 1.2) with a small reader for the part of YAML those files use: block maps and
 * sequences by indentation, flow sequences ("[ be32, 0x10000, 0x60000000 ]"), quoted and plain scalars (also over
 * several lines), comments, block scalars (skipped text), and anchors with aliases ("&name", "*name"; the "load"
 * type). Numbers, escapes and type names are read as RPCS3 reads them (yaml-cpp, and Utilities/bin_patch.cpp). Then
 * the patches for the running game are picked as RPCS3 picks them (its key, "Games", one patch per "Group"), and
 * each is checked write by write and applied whole, or left out with the reason in the log.
 */
#include "ps3emu/ppu_patch.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <locale>
#include <map>
#include <memory>
#include <numeric>
#include <sstream>
#include <string>
#include <vector>

namespace {

ppu_patch_guard_fn s_guard = nullptr;
char s_key[45] = "";
std::string s_title_id, s_app_ver;   /* ppu_patch_set_title */
/* The code patches the game's module was lifted and built with (PS3_PATCHES_BUILT: the file, a tab, the patch's
 * name): their code writes are already in the lifted code, so they are applied to memory too, not refused */
std::vector<std::string> s_built;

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
    std::vector<Range> spu;   /* SPU programs (their ELF images) inside the loaded segments: code too */
};

/* The size of the SPU program's ELF image at p (`avail` bytes there), as spu_elf_image_size measures one (its headers,
 * segments and sections); 0 when p holds none (a 32-bit big-endian ELF for the SPU, e_machine 23) */
uint64_t spu_image(const uint8_t* p, uint64_t avail)
{
    if (avail < 52 || memcmp(p, "\x7F" "ELF", 4) != 0 || p[4] != 1 || p[5] != 2 || be16(p + 18) != 23) return 0;
    const uint32_t phoff = be32(p + 28), shoff = be32(p + 32);
    const uint16_t phentsize = be16(p + 42), phnum = be16(p + 44), shentsize = be16(p + 46), shnum = be16(p + 48);
    uint64_t end = 52;
    if (phnum) end = std::max(end, (uint64_t)phoff + (uint64_t)phnum * phentsize);
    if (shnum) end = std::max(end, (uint64_t)shoff + (uint64_t)shnum * shentsize);
    for (uint16_t k = 0; phentsize >= 32 && k < phnum; k++) {
        const uint64_t at = (uint64_t)phoff + (uint64_t)k * phentsize;
        if (at + 32 > avail) break;
        end = std::max(end, (uint64_t)be32(p + at + 4) + be32(p + at + 16));
    }
    for (uint16_t k = 0; shentsize >= 40 && k < shnum; k++) {
        const uint64_t at = (uint64_t)shoff + (uint64_t)k * shentsize;
        if (at + 40 > avail) break;
        if (be32(p + at + 4) != 8 /* SHT_NOBITS */) end = std::max(end, (uint64_t)be32(p + at + 16) + be32(p + at + 20));
    }
    return std::min(end, avail);
}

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
        if (phoff > size) return false;   /* (so the sum below can't wrap) */
        const uint64_t at = phoff + (uint64_t)i * phentsize;
        if (at + 56 > size) return false;
        const uint8_t* ph = elf + at;
        sha.update(ph, 8);
        const uint32_t type = be32(ph), flags = be32(ph + 4);
        const uint64_t off = be64(ph + 8), vaddr = be64(ph + 16), filesz = be64(ph + 32), memsz = be64(ph + 40);
        if (type != 1 || !memsz) continue;
        /* (vaddr + memsz is written so that it can't wrap around in 64 bits) */
        if (off > size || filesz > size - off || vaddr > 0x100000000ull || memsz > 0x100000000ull - vaddr) return false;
        sha.update(ph + 16, 8);
        sha.update(ph + 40, 8);
        sha.update(elf + off, (size_t)filesz);
        prog.loaded.push_back(Range((uint32_t)vaddr, (uint32_t)(vaddr + memsz)));
        if (flags & 1) exec_segments.push_back(prog.loaded.back());
        /* The SPU programs the segment carries (in the read-only data of the code segment, on the PS3): they were
         * lifted from their bytes like the PPU code, and the SPU runtime finds each one's lift by those bytes */
        const uint8_t* seg = elf + off;
        const uint64_t n = std::min(filesz, memsz);
        for (uint64_t k = 0; k + 52 <= n;) {
            const void* hit = memchr(seg + k, 0x7F, (size_t)(n - k));
            if (!hit) break;
            k = (uint64_t)((const uint8_t*)hit - seg);
            const uint64_t image = spu_image(seg + k, n - k);
            if (image) {
                prog.spu.push_back(Range((uint32_t)(vaddr + k), (uint32_t)(vaddr + k + image)));
                k += image;
            } else {
                k++;
            }
        }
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
    uint64_t weight = 1;                               /* this node and all under it, an alias counted each time */
    int height = 1;                                    /* the levels under it and itself, those of an alias too */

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

/* Whether a quote at t[k] starts a quoted scalar: at the start of a value, as in YAML. That is the text's start
 * (`from`), after '[' or ',' (in a flow list), after ": " or "- ", or after an anchor ("&name "). Elsewhere it is
 * text, as in "Don't" or 'a 5" screen'. */
bool quote_starts(const std::string& t, size_t k, size_t from = 0)
{
    size_t p = k;
    while (p > from && (t[p - 1] == ' ' || t[p - 1] == '\t')) p--;
    if (p == from) return true;
    const char c = t[p - 1];
    if (c == '[' || c == ',') return true;
    if (p == k) return false;   /* (no blank before it) */
    if (c == ':') return true;
    if (c == '-' && (p - 1 == from || t[p - 2] == ' ' || t[p - 2] == '\t')) return true;
    size_t w = p;   /* the word before it: an anchor or a tag */
    while (w > from && t[w - 1] != ' ' && t[w - 1] != '\t') w--;
    return t[w] == '&' || t[w] == '!';
}

/* Past a quoted scalar's closing quote: k at its opening quote; npos when it isn't closed in t */
size_t past_quote(const std::string& t, size_t k)
{
    const char q = t[k++];
    while (k < t.size()) {
        const char c = t[k++];
        if (c == '\\' && q == '"') { k++; continue; }
        if (c == q) {
            if (q == '\'' && k < t.size() && t[k] == '\'') { k++; continue; }   /* '' in single quotes */
            return k;
        }
    }
    return std::string::npos;
}

void put_utf8(std::string& out, uint32_t c)
{
    if (c <= 0x7F) {
        out += (char)c;
    } else if (c <= 0x7FF) {
        out += (char)(0xC0 | (c >> 6));
        out += (char)(0x80 | (c & 0x3F));
    } else if (c <= 0xFFFF) {
        out += (char)(0xE0 | (c >> 12));
        out += (char)(0x80 | ((c >> 6) & 0x3F));
        out += (char)(0x80 | (c & 0x3F));
    } else {
        out += (char)(0xF0 | (c >> 18));
        out += (char)(0x80 | ((c >> 12) & 0x3F));
        out += (char)(0x80 | ((c >> 6) & 0x3F));
        out += (char)(0x80 | (c & 0x3F));
    }
}

/* How deep the lists and maps of a patch file may nest (an alias counts for the levels of what it names), and how
 * many nodes a file may come to once its aliases are counted in full (an alias is one node in the tree, but a reader
 * of the tree meets what it names each time): a file past either is not read. */
constexpr int kMaxDepth = 64;
constexpr uint64_t kMaxNodes = 1000000;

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
    int depth_ = 0;

    struct Deeper {
        int& d;
        explicit Deeper(int& x) : d(x) { d++; }
        ~Deeper() { d--; }
    };

    /* n's weight, once its items are in; the file fails when it comes to too many nodes */
    void weigh(Node& n)
    {
        uint64_t w = 1;
        int h = 0;
        for (const auto& kv : n.map) { w += kv.second->weight; h = std::max(h, kv.second->height); }
        for (const NodeP& s : n.seq) { w += s->weight; h = std::max(h, s->height); }
        n.height = h + 1;
        if (n.height > kMaxDepth) fail(n.line, "this nests too deep");
        if (w > kMaxNodes) {
            w = kMaxNodes + 1;
            fail(n.line, "this has more than " + std::to_string(kMaxNodes) + " entries once its aliases are counted");
        }
        n.weight = w;
    }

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
    /* A plain scalar: YAML's null ("~", "null") is no value, as yaml-cpp reads it */
    NodeP plain(const std::string& t, int no)
    {
        if (t == "~" || t == "null" || t == "Null" || t == "NULL") return make(Node::Null, no);
        return make(Node::Scalar, no, t);
    }

    /* Lines, without comments ('#' at the start or after a blank, outside quotes) and blank lines. A quoted scalar
     * open at the end of a line goes on in the next (its '#' is text there too). */
    void split(const char* text, size_t len)
    {
        size_t p = 0;
        int no = 0;
        char quote = 0;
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
            const bool in_quote = quote != 0;
            size_t cut = raw.size();
            for (size_t k = (size_t)indent; k < raw.size(); k++) {
                const char c = raw[k];
                if (quote) {
                    if (c == '\\' && quote == '"') k++;
                    else if (c == quote && quote == '\'' && k + 1 < raw.size() && raw[k + 1] == '\'') k++;
                    else if (c == quote) quote = 0;
                } else if (c == '"' || c == '\'') {
                    if (quote_starts(raw, k, (size_t)indent)) quote = c;
                } else if (c == '#' && (k == (size_t)indent || raw[k - 1] == ' ' || raw[k - 1] == '\t')) {
                    cut = k;
                    break;
                }
            }
            const std::string t = trim(raw.substr((size_t)indent, cut - (size_t)indent));
            if (t.empty() || (!in_quote && (t == "---" || t == "..."))) continue;
            lines_.push_back(Line{indent, t, no});
        }
    }

    static bool seq_item(const std::string& t) { return t == "-" || (t.size() >= 2 && t[0] == '-' && t[1] == ' '); }

    /* Where a "key: value" line's colon is (outside quotes and brackets, followed by a blank or the end), or npos */
    static size_t key_colon(const std::string& t)
    {
        int depth = 0;
        for (size_t k = 0; k < t.size(); k++) {
            const char c = t[k];
            if ((c == '"' || c == '\'') && quote_starts(t, k)) {
                const size_t past = past_quote(t, k);
                if (past == std::string::npos) return std::string::npos;
                k = past - 1;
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

    /* Whether a value's text goes on in the next line: a quote or a '[' still open */
    static bool unfinished(const std::string& t)
    {
        int depth = 0;
        for (size_t k = 0; k < t.size(); k++) {
            const char c = t[k];
            if ((c == '"' || c == '\'') && quote_starts(t, k)) {
                const size_t past = past_quote(t, k);
                if (past == std::string::npos) return true;
                k = past - 1;
            } else if (c == '[') {
                depth++;
            } else if (c == ']') {
                depth--;
            }
        }
        return depth > 0;
    }

    /* A quoted scalar starting at s[p] ('"' or '\''), unescaped as yaml-cpp does; p ends after the closing quote */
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
                int digits = 0;
                switch (e) {
                case '0': out += '\0'; break;
                case 'a': out += '\a'; break;
                case 'b': out += '\b'; break;
                case 't': case '\t': out += '\t'; break;
                case 'n': out += '\n'; break;
                case 'v': out += '\v'; break;
                case 'f': out += '\f'; break;
                case 'r': out += '\r'; break;
                case 'e': out += '\x1B'; break;
                case ' ': case '"': case '\'': case '\\': case '/': out += e; break;
                case 'N': out += '\x85'; break;   /* (one byte each, as yaml-cpp writes them) */
                case '_': out += '\xA0'; break;
                case 'L': out += "\xE2\x80\xA8"; break;
                case 'P': out += "\xE2\x80\xA9"; break;
                case 'x': digits = 2; break;
                case 'u': digits = 4; break;
                case 'U': digits = 8; break;
                default:
                    fail(no, std::string("an unknown escape '\\") + e + "' in a quoted text");
                    return out;
                }
                if (digits) {   /* a code point, written as UTF-8 */
                    uint32_t v = 0;
                    for (int k = 0; k < digits; k++, p++) {
                        if (p >= s.size() || !isxdigit((unsigned char)s[p])) {
                            fail(no, std::string("the escape '\\") + e + "' needs " + std::to_string(digits) +
                                         " hex digits");
                            return out;
                        }
                        const char h = s[p];
                        v = v * 16 + (uint32_t)(h <= '9' ? h - '0' : (h | 0x20) - 'a' + 10);
                    }
                    if ((v >= 0xD800 && v <= 0xDFFF) || v > 0x10FFFF) {
                        fail(no, "an escape names no Unicode character");
                        return out;
                    }
                    put_utf8(out, v);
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
        if (depth_ >= kMaxDepth) { fail(no, "lists nest too deep"); return n; }
        const Deeper deeper(depth_);
        p++;
        for (;;) {
            while (p < s.size() && s[p] == ' ') p++;
            if (p >= s.size()) { fail(no, "a '[' isn't closed"); return n; }
            if (s[p] == ']') { p++; weigh(*n); return n; }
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
                item = !t.empty() && t[0] == '*' ? alias(t, no) : plain(t, no);
            }
            n->seq.push_back(item);
            while (p < s.size() && s[p] == ' ') p++;
            if (p < s.size() && s[p] == ',') p++;
            else if (p < s.size() && s[p] != ']') { fail(no, "expected ',' or ']'"); return n; }
        }
    }

    /* A value starting on a line ("[ ... ]", "*name", a quoted or a plain scalar) with the lines that go on with it:
     * any lines while a '[' or a quote is open; for a plain scalar, the lines indented past `ind`, its parent's */
    NodeP value(std::string t, int no, int ind)
    {
        if (t[0] == '*') return alias(t, no);
        if (t[0] == '[' || t[0] == '"' || t[0] == '\'') {
            while (unfinished(t) && i_ < lines_.size()) t += " " + lines_[i_++].text;
            size_t p = 0;
            NodeP n = t[0] == '[' ? flow(t, p, no) : make(Node::Scalar, no, quoted(t, p, no));
            if (trim(t.substr(std::min(p, t.size()))).size())
                fail(no, t[0] == '[' ? "text after a ']'" : "text after a quoted value");
            return n;
        }
        while (i_ < lines_.size() && lines_[i_].indent > ind) {
            if (key_colon(lines_[i_].text) != std::string::npos) {   /* (YAML: a plain text has no "key: ") */
                fail(lines_[i_].no, "this line's indentation doesn't fit the lines above");
                break;
            }
            t += " " + lines_[i_++].text;
        }
        return plain(t, no);   /* (a flow map "{...}" stays text: no patch field uses one) */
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
            v = value(rest, no, ind);
        }
        if (!anchor.empty()) anchors_[anchor] = v;
        return v;
    }

    NodeP block(int ind)
    {
        if (seq_item(lines_[i_].text)) return seq(ind);
        if (key_colon(lines_[i_].text) != std::string::npos) return map(ind);
        /* a scalar on lines of its own (an anchored note, a quoted text over several lines): one value, with the
         * lines at its indent or past it */
        const int no = lines_[i_].no;
        const std::string t = lines_[i_++].text;
        return value(t, no, ind - 1);
    }

    NodeP seq(int ind)
    {
        NodeP n = make(Node::Seq, lines_[i_].no);
        if (depth_ >= kMaxDepth) { fail(n->line, "this nests too deep"); return n; }
        const Deeper deeper(depth_);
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
        weigh(*n);
        return n;
    }

    NodeP map(int ind)
    {
        NodeP n = make(Node::Map, lines_[i_].no);
        if (depth_ >= kMaxDepth) { fail(n->line, "this nests too deep"); return n; }
        const Deeper deeper(depth_);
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
        weigh(*n);
        return n;
    }
};

/* ---- numbers, as yaml-cpp reads them for RPCS3 -------------------------- */

/* An integer: a sign, then 0x and hex digits, 0 and octal digits ("010" is 8), or decimal ones (a stream with no
 * base set, as yaml-cpp reads one) */
bool number(const std::string& t, uint64_t& v, bool& negative)
{
    std::string s = trim(t);
    negative = false;
    if (!s.empty() && (s[0] == '-' || s[0] == '+')) { negative = s[0] == '-'; s.erase(0, 1); }
    if (s.empty()) return false;
    int base = 10;
    if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) { base = 16; s.erase(0, 2); }
    else if (s.size() > 1 && s[0] == '0') base = 8;
    if (!isxdigit((unsigned char)s[0])) return false;   /* (strtoull would take blanks and a second sign) */
    char* end = nullptr;
    errno = 0;
    v = strtoull(s.c_str(), &end, base);
    return errno == 0 && end && *end == 0;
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

/* A float: decimal ("1.5", "-2", "1e-3"), or YAML's ".inf", "-.inf" and ".nan"; not hex. Too big for its type: no. */
bool real(const std::string& t, bool f32, double& out)
{
    const std::string s = trim(t);
    size_t i = 0;
    const bool neg = !s.empty() && s[0] == '-';
    if (!s.empty() && (s[0] == '-' || s[0] == '+')) i++;
    const std::string rest = s.substr(i);
    if (rest == ".inf" || rest == ".Inf" || rest == ".INF") {
        out = neg ? -HUGE_VAL : HUGE_VAL;
        return true;
    }
    if (i == 0 && (rest == ".nan" || rest == ".NaN" || rest == ".NAN")) {
        out = std::nan("");
        return true;
    }
    size_t digits = 0;
    while (i < s.size() && isdigit((unsigned char)s[i])) { i++; digits++; }
    if (i < s.size() && s[i] == '.')
        for (i++; i < s.size() && isdigit((unsigned char)s[i]); i++) digits++;
    if (!digits) return false;
    if (i < s.size() && (s[i] == 'e' || s[i] == 'E')) {
        i++;
        if (i < s.size() && (s[i] == '+' || s[i] == '-')) i++;
        size_t e = 0;
        while (i < s.size() && isdigit((unsigned char)s[i])) { i++; e++; }
        if (!e) return false;
    }
    if (i != s.size()) return false;
    std::istringstream in(s);
    in.imbue(std::locale::classic());   /* ('.' whatever the program's locale) */
    double d = 0;
    in >> d;
    if (in.fail() || std::isinf(d) || (f32 && std::fabs(d) > FLT_MAX)) return false;
    out = d;
    return true;
}

std::string hex32(uint32_t v)
{
    char b[16];
    snprintf(b, sizeof b, "0x%08X", v);
    return b;
}

/* ---- patches ------------------------------------------------------------- */

struct Write {
    uint32_t addr;
    std::vector<uint8_t> bytes;
};

struct Builder {
    const Node* config = nullptr;   /* the patch's "Configurable Values" */
    std::vector<Write> writes;
    std::string why;                /* the first reason it can't be applied */

    void no(const std::string& w) { if (why.empty()) why = w; }

    /* A number field: a configurable value's name stands for its "Value" */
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

    /* An entry. `modifier`: the offset of the load it is in (RPCS3: the innermost load's own, not added up). */
    void entry(const Node* e, uint64_t modifier, int depth)
    {
        if (!e || e->kind != Node::Seq || e->seq.size() < 2 || e->seq[0]->kind != Node::Scalar) {
            no("an entry (line " + std::to_string(e ? e->line : 0) + ") isn't [ type, address, value ]");
            return;
        }
        const std::string type = e->seq[0]->text;
        const std::string line = " (line " + std::to_string(e->line) + ")";
        const Node* addr_node = e->seq[1].get();
        const Node* value_node = e->seq.size() > 2 ? e->seq[2].get() : nullptr;
        if (type == "load") {
            uint64_t mod = 0;
            bool neg = false;
            if (value_node && (value_node->kind != Node::Scalar || !number(value_node->text, mod, neg) ||
                               mod > 0xFFFFFFFFull)) {
                no("a load's offset" + line + " isn't a number");
                return;
            }
            if (neg && mod) { no("a load's offset" + line + " is negative, which RPCS3 reads as 0"); return; }
            if (addr_node->kind != Node::Seq) { no("a load" + line + " names no anchor of entries"); return; }
            if (depth > 16) { no("loads nest too deep"); return; }
            for (const NodeP& sub : addr_node->seq) entry(sub.get(), mod, depth + 1);
            return;
        }
        /* RPCS3's names for its types (fmt_class_string<patch_type>); its C++ names aren't read as types */
        static const char* const kAddsCode[] = {"alloc", "calloc", "jump", "jumpl", "jumpf"};
        for (const char* t : kAddsCode)
            if (type == t) {
                no("it uses '" + type + "', which adds code: the program would need lifting again");
                return;
            }
        if (type == "bpex") { no("it uses 'bpex', a breakpoint for RPCS3's debugger, which this version hasn't"); return; }
        if (type == "move_file" || type == "hide_file") {
            no("it uses '" + type + "': a mod puts its files in place of the game's instead");
            return;
        }
        static const char* const kCppNames[][2] = {
            {"code_alloc", "calloc"}, {"jump_link", "jumpl"}, {"jump_func", "jumpf"}, {"bp_exec", "bpex"}, {"c_utf8", "cutf8"}};
        for (const auto& n : kCppNames)
            if (type == n[0]) {
                no("it uses '" + type + "', which isn't a type in RPCS3's format (RPCS3 writes '" + n[1] + "')");
                return;
            }
        int bytes = 0;
        if (type == "byte") bytes = 1;
        else if (type == "be16" || type == "le16") bytes = 2;
        else if (type == "be32" || type == "le32" || type == "bd32") bytes = 4;
        else if (type == "be64" || type == "le64" || type == "bd64") bytes = 8;
        const bool is_float = type == "bef32" || type == "lef32" || type == "bef64" || type == "lef64";
        const bool is_text = type == "utf8" || type == "cutf8";
        if (!bytes && !is_float && !is_text) { no("it uses '" + type + "', which this reader doesn't know"); return; }
        if (!value_node || value_node->kind != Node::Scalar) { no("an entry" + line + " has no value"); return; }
        /* An address: hex with "0x", as RPCS3 wants for these types (patch_type_uses_hex_offset) */
        uint64_t a;
        bool neg;
        if (addr_node->kind != Node::Scalar || addr_node->text.compare(0, 2, "0x") != 0 ||
            !number(addr_node->text, a, neg) || a + modifier > 0xFFFFFFFFull) {
            no("an address" + line + " isn't one (hex, starting with 0x)");
            return;
        }
        const uint32_t addr = (uint32_t)(a + modifier);
        if (bytes) {
            uint64_t x;
            if (!integer(field(value_node), bytes, x)) { no("a value" + line + " doesn't fit " + type); return; }
            put(addr, x, bytes, type[0] == 'b');
            return;
        }
        if (is_float) {
            const bool f32 = type[3] == '3';
            double d;
            if (!real(field(value_node), f32, d)) { no("a value" + line + " isn't a decimal number that fits " + type); return; }
            uint64_t x;
            if (f32) {
                const float f = (float)d;
                uint32_t u;
                memcpy(&u, &f, 4);
                x = u;
            } else {
                memcpy(&x, &d, 8);
            }
            put(addr, x, f32 ? 4 : 8, type[0] == 'b');
            return;
        }
        /* utf8, cutf8: the text as it is (a configurable value's name is text here, as in RPCS3) */
        const std::string& v = value_node->text;
        Write w{addr, std::vector<uint8_t>(v.begin(), v.end())};
        if (type == "cutf8") w.bytes.push_back(0);
        if (!w.bytes.empty()) writes.push_back(w);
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
std::string check(const Program& prog, const std::vector<Write>& writes, bool built = false)
{
    for (const Write& w : writes) {
        const uint64_t end = (uint64_t)w.addr + w.bytes.size();
        if (!built && overlap(prog.code, w.addr, end))
            return "it changes the program's code at " + hex32(w.addr) +
                   ", and the code was lifted from the original: the program would need lifting again";
        if (const Range* r = overlap(prog.spu, w.addr, end))
            return "it changes the SPU program at " + hex32(r->first) + " (at " + hex32(w.addr) +
                   "), and the SPU programs were lifted from the original: the program would need lifting again";
        if (!inside(prog.loaded, w.addr, end)) return "it writes at " + hex32(w.addr) + ", outside the program";
        if (s_guard) {
            char why[256] = "";
            if (s_guard(w.addr, (uint32_t)w.bytes.size(), why, sizeof why))
                return why[0] ? std::string(why) : "the title refuses a write at " + hex32(w.addr);
        }
    }
    return std::string();
}

/* Which of RPCS3's keys a block is under: 0 the program's ("PPU-..."), 1 the running title's ("<title ID>-PPU-...",
 * which RPCS3 applies after the first), -1 neither */
int key_rank(const std::string& key, const char* prog_key)
{
    if (key == prog_key) return 0;
    if (!s_title_id.empty() && key == s_title_id + "-" + prog_key) return 1;
    return -1;
}

const char* the_game()
{
    static std::string s;
    s = s_title_id.empty() ? std::string("a game whose title ID isn't known") : s_title_id + " " + s_app_ver;
    return s.c_str();
}

/* How a patch's "Games" fit the running game, in RPCS3's order of priority (patch_engine::apply): 3 its title ID and
 * version, 2 its title ID and "All" versions, 1 "All" titles at its version, 0 "All" and "All"; -1 none, and why.
 * As RPCS3 reads them: "All" is a title ID only under the title "All", which has no other. */
int fits(const Node* p, std::string& why)
{
    const Node* games = p->at("Games");
    if (!games || games->kind != Node::Map) {
        why = games ? "its 'Games' isn't a list of titles"
                    : "it names no game ('Games'), and RPCS3 applies a patch only to the games it names";
        return -1;
    }
    int best = -1;
    std::string wants;
    bool all_misplaced = false;
    for (const auto& game : games->map) {
        if (game.second->kind != Node::Map) continue;
        const bool all_titles = game.first == "All";
        for (const auto& serial : game.second->map) {
            if (all_titles != (serial.first == "All")) { all_misplaced = true; continue; }
            if (serial.second->kind != Node::Seq) continue;
            std::string versions;
            for (const NodeP& v : serial.second->seq) {
                if (v->kind != Node::Scalar) continue;
                versions += (versions.empty() ? "" : ",") + v->text;
                if (!all_titles && serial.first != s_title_id) continue;
                if (!s_app_ver.empty() && v->text == s_app_ver) best = std::max(best, all_titles ? 1 : 3);
                else if (v->text == "All") best = std::max(best, all_titles ? 0 : 2);
            }
            if (std::count(wants.begin(), wants.end(), ';') < 3)
                wants += (wants.empty() ? "" : "; ") + serial.first + " " + versions;
        }
    }
    if (best < 0 && wants.empty() && all_misplaced)
        why = "its 'Games' has 'All' as a title ID under a title, or a title ID under 'All', which RPCS3 doesn't read";
    else if (best < 0)
        why = "it is for " + (wants.empty() ? std::string("no game") : wants) + ", and this is " + the_game();
    return best;
}

/* A patch file, read */
struct File {
    std::string name;   /* for the log */
    NodeP root;
};

/* A patch for the running game, before its checks */
struct Pick {
    std::string desc;
    const Node* patch;
    size_t file, order;
    int key, fit;          /* key_rank, fits */
    std::string group;
    std::string why;       /* not applied, for its group */
};

/* Reads a patch file's text; null (and the reason in the log) when it can't */
NodeP read_file(const char* text, size_t len, const char* name)
{
    Reader reader;
    NodeP root = reader.read(text, len);
    if (!root) {
        fprintf(stderr, "[patch] %s: not read: line %d: %s\n", name, reader.error_line, reader.error.c_str());
        return nullptr;
    }
    if (root->kind != Node::Map) {
        fprintf(stderr, "[patch] %s: not read: it isn't a patch file (no 'key:' lines at the top)\n", name);
        return nullptr;
    }
    if (const Node* v = root->at("Version"); v && v->kind == Node::Scalar && v->text != "1.2")
        fprintf(stderr, "[patch] %s: written for version %s of the format, read as 1.2\n", name, v->text.c_str());
    return root;
}

/* The files' patches for the running game, applied: the files in their order, so where two write the same bytes the
 * later file's stays. Within a file, RPCS3's order: the program's key, then the title's; for each, the patches for
 * "All" games first and those for this game last. A Group has one patch: the later file's, and in a file the one
 * RPCS3 prefers (for this game rather than "All"), else the first. */
int apply_files(const std::vector<File>& files, const Program& prog, uint8_t* mem)
{
    std::vector<Pick> picks;
    for (size_t f = 0; f < files.size(); f++) {
        const char* name = files[f].name.c_str();
        int found = 0;
        std::vector<std::string> others;
        for (const auto& block : files[f].root->map) {
            if (block.first == "Version" || block.first == "Anchors") continue;
            const int key = key_rank(block.first, prog.key);
            if (key < 0) {
                if (others.size() < 3) others.push_back(block.first);
                continue;
            }
            if (block.second->kind != Node::Map) continue;
            for (const auto& patch : block.second->map) {
                found++;
                const Node* p = patch.second.get();
                std::string why;
                const int fit = p->kind == Node::Map ? fits(p, why) : -1;
                if (p->kind != Node::Map) why = "it isn't a patch (no 'Patch:' list)";
                if (fit < 0) {
                    fprintf(stderr, "[patch] %s: \"%s\" not applied: %s\n", name, patch.first.c_str(), why.c_str());
                    continue;
                }
                const Node* g = p->at("Group");
                picks.push_back(Pick{patch.first, p, f, picks.size(), key, fit,
                                     g && g->kind == Node::Scalar ? g->text : std::string(), std::string()});
            }
        }
        if (!found) {
            std::string list;
            for (const std::string& o : others) list += (list.empty() ? "" : ", ") + o;
            fprintf(stderr, "[patch] %s: nothing for this program (%s)%s%s\n", name, prog.key,
                    list.empty() ? "" : "; it has patches for ", list.c_str());
        }
    }
    std::vector<size_t> by(picks.size());
    std::iota(by.begin(), by.end(), (size_t)0);
    /* Groups: claimed the later file first, then by key, the best fit, the file's order */
    std::sort(by.begin(), by.end(), [&](size_t a, size_t b) {
        const Pick &x = picks[a], &y = picks[b];
        if (x.file != y.file) return x.file > y.file;
        if (x.key != y.key) return x.key < y.key;
        if (x.fit != y.fit) return x.fit > y.fit;
        return x.order < y.order;
    });
    std::map<std::string, size_t> owner;
    for (size_t i : by) {
        Pick& p = picks[i];
        if (p.group.empty()) continue;
        const auto it = owner.emplace(p.group, i).first;
        if (it->second == i) continue;
        const Pick& w = picks[it->second];
        p.why = "it is in the group \"" + p.group + "\", which applies one patch: \"" + w.desc + "\"" +
                (w.file != p.file ? " (" + files[w.file].name + ")" : std::string());
    }
    /* Applied: the files in order, then by key, the patches for "All" first, the file's order */
    std::sort(by.begin(), by.end(), [&](size_t a, size_t b) {
        const Pick &x = picks[a], &y = picks[b];
        if (x.file != y.file) return x.file < y.file;
        if (x.key != y.key) return x.key < y.key;
        if (x.fit != y.fit) return x.fit < y.fit;
        return x.order < y.order;
    });
    int applied = 0;
    for (size_t i : by) {
        const Pick& pk = picks[i];
        const char* name = files[pk.file].name.c_str();
        std::string why = pk.why;
        Builder b;
        if (why.empty()) {
            const Node* list = pk.patch->at("Patch");
            b.config = pk.patch->at("Configurable Values");
            if (!list || list->kind != Node::Seq) b.no("it has no 'Patch:' list");
            else
                for (const NodeP& e : list->seq) b.entry(e.get(), 0, 0);
            why = b.why;
        }
        const bool built = std::find(s_built.begin(), s_built.end(), files[pk.file].name + "\t" + pk.desc) !=
                           s_built.end();
        if (why.empty()) why = check(prog, b.writes, built);
        if (!why.empty()) {
            fprintf(stderr, "[patch] %s: \"%s\" not applied: %s\n", name, pk.desc.c_str(), why.c_str());
            continue;
        }
        size_t bytes = 0;
        for (const Write& w : b.writes) {
            memcpy(mem + w.addr, w.bytes.data(), w.bytes.size());
            bytes += w.bytes.size();
        }
        fprintf(stderr, "[patch] %s: \"%s\" applied (%zu writes, %zu bytes)%s\n", name, pk.desc.c_str(),
                b.writes.size(), bytes, built ? ", its code built into the game's module" : "");
        applied++;
    }
    return applied;
}

}  // namespace

extern "C" void ppu_patch_set_guard(ppu_patch_guard_fn fn) { s_guard = fn; }

extern "C" void ppu_patch_set_title(const char* title_id, const char* app_version)
{
    s_title_id = title_id ? title_id : "";
    s_app_ver = app_version ? app_version : "";
}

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
    std::vector<File> files(1);
    files[0].name = name;
    files[0].root = read_file(text, len, name);
    if (!files[0].root) return -1;
    return apply_files(files, prog, mem);
}

extern "C" void ppu_patch_set_built(const char* lines)
{
    s_built.clear();
    const std::string all(lines ? lines : "");
    size_t at = 0;
    while (at < all.size()) {
        size_t nl = all.find('\n', at);
        if (nl == std::string::npos) nl = all.size();
        std::string line = all.substr(at, nl - at);
        at = nl + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.find('\t') != std::string::npos) s_built.push_back(line);
    }
}

extern "C" int ppu_patch_load(const uint8_t* elf, size_t size, uint8_t* mem)
{
    const char* names = getenv("PS3_PATCHES");
    if (!names || !*names) return 0;
    if (const char* built = getenv("PS3_PATCHES_BUILT"); built && *built) {
        std::string text;
        if (FILE* f = fopen(built, "rb")) {
            char buf[4096];
            size_t n;
            while ((n = fread(buf, 1, sizeof buf, f)) > 0) text.append(buf, n);
            fclose(f);
        } else {
            fprintf(stderr, "[patch] %s (PS3_PATCHES_BUILT): cannot open, so no code patch applies\n", built);
        }
        ppu_patch_set_built(text.c_str());
        fprintf(stderr, "[patch] the game's module was built with %zu code patch(es) (PS3_PATCHES_BUILT)\n",
                s_built.size());
    }
    Program prog;
    if (!read_program(elf, size, prog)) {
        fprintf(stderr, "[patch] the program isn't an ELF this reader knows: no patches\n");
        return 0;
    }
    memcpy(s_key, prog.key, sizeof s_key);
    fprintf(stderr, "[patch] the program is %s, the game %s\n", prog.key, the_game());
    std::vector<File> files;
    const std::string all(names);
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
        File file;
        file.name = path;
        file.root = read_file(text.data(), text.size(), path.c_str());
        if (file.root) files.push_back(file);
    }
    const int applied = apply_files(files, prog, mem);
    fprintf(stderr, "[patch] %d patch(es) applied to %s\n", applied, prog.key);
    return applied;
}
