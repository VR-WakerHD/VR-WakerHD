// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
// credit required, see LICENSE-VR.md.
// A shader's multiview variant: multiview_glsl.h.
#include "multiview_glsl.h"

#include <cctype>
#include <vector>

namespace gfxvk::vk::multiview {
namespace {

bool ident_char(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }

// the first occurrence of word (a whole identifier) at or after from; npos if none
size_t find_word(const std::string& s, const std::string& word, size_t from = 0) {
    for (size_t at = s.find(word, from); at != std::string::npos; at = s.find(word, at + 1)) {
        const bool before = at == 0 || !ident_char(s[at - 1]);
        const bool after = at + word.size() >= s.size() || !ident_char(s[at + word.size()]);
        if (before && after) return at;
    }
    return std::string::npos;
}

bool fail(std::string* why, const std::string& what) {
    if (why) *why = what;
    return false;
}

// the index of a view's half: `[gl_ViewIndex]` or, NonUniform, `[nonuniformEXT(gl_ViewIndex)]`
std::string view_subscript(ViewIndex m) { return m == ViewIndex::NonUniform ? "[nonuniformEXT(gl_ViewIndex)]" : "[gl_ViewIndex]"; }

// (Select) every read `name[E]` of an array in the code after `from` becomes `wwhd_name(E)`, a function choosing view 0's
// or view 1's element by gl_ViewIndex; any other use of the name (the whole array) fails. Brackets are matched in the
// source as it is, so reads nested in E are rewritten too
bool select_reads(std::string& s, const std::string& name, size_t from, std::string* why) {
    std::vector<std::pair<size_t, size_t>> reads;  // (the name's position, its closing bracket's)
    for (size_t at = find_word(s, name, from); at != std::string::npos; at = find_word(s, name, at + 1)) {
        size_t open = at + name.size();
        while (open < s.size() && (s[open] == ' ' || s[open] == '\t')) ++open;
        if (open >= s.size() || s[open] != '[') return fail(why, name + " used other than as an element (select)");
        int depth = 0;
        size_t close = open;
        for (; close < s.size(); ++close) {
            if (s[close] == '[') ++depth;
            else if (s[close] == ']' && --depth == 0) break;
        }
        if (close >= s.size()) return fail(why, "an unmatched bracket after " + name);
        reads.push_back({at, close});
    }
    // the closing brackets first (one character for one: every position found stays right), then each `name[` from the
    // last back (a replacement moves only what follows it, which is done)
    for (const auto& r : reads) s[r.second] = ')';
    for (auto it = reads.rbegin(); it != reads.rend(); ++it) {
        size_t open = it->first + name.size();
        while (s[open] != '[') ++open;
        s.replace(it->first, open + 1 - it->first, "wwhd_" + name + "(");
    }
    return true;
}
// (Select) the functions reading an array of `type`: `type wwhd_name(int i)` and its uint twin, from `a0` or `a1`
std::string select_functions(const std::string& type, const std::string& name, const std::string& a0, const std::string& a1) {
    std::string f;
    for (const char* it : {"int", "uint"})
        f += type + " wwhd_" + name + "(" + it + " i) { return gl_ViewIndex == 0 ? " + a0 + "[i] : " + a1 + "[i]; }\n";
    return f;
}
// the type in a member declaration `[uniform] <type> <name>[...]` whose name starts at nameStart: the identifier before
std::string member_type(const std::string& decl, size_t nameStart) {
    size_t end = nameStart;
    while (end > 0 && !ident_char(decl[end - 1])) --end;
    size_t start = end;
    while (start > 0 && ident_char(decl[start - 1])) --start;
    return decl.substr(start, end - start);
}

// a guest uniform buffer's block: `uniform uniformBlockVS<i> { vec4 uf_blockVS<i>[n]; };`
bool rewrite_block(std::string& s, const char* stage, uint32_t i, ViewIndex m, std::string* why) {
    const std::string block = std::string("uniformBlock") + stage + std::to_string(i);
    const std::string var = std::string("uf_block") + stage + std::to_string(i);
    const size_t decl = find_word(s, block);
    if (decl == std::string::npos) return fail(why, "no declaration of " + block);
    const size_t member = find_word(s, var, decl);
    const size_t close = s.find("};", decl);
    if (member == std::string::npos || close == std::string::npos || member > close)
        return fail(why, "unexpected layout of " + block);
    const std::string type = member_type(s.substr(decl, member - decl), member - decl);
    s.insert(member + var.size(), "_mv");
    const size_t closeNow = s.find("};", member);
    if (m == ViewIndex::Select) {
        if (type.empty()) return fail(why, "no type for " + var);
        const std::string tail = "} " + var + "_blk[2];\n" +
                                 select_functions(type, var, var + "_blk[0]." + var + "_mv", var + "_blk[1]." + var + "_mv");
        s.replace(closeNow, 2, tail);
        return select_reads(s, var, closeNow + tail.size(), why);
    }
    const std::string tail = "} " + var + "_blk[2];\n#define " + var + " " + var + "_blk" + view_subscript(m) + "." + var + "_mv\n";
    s.replace(closeNow, 2, tail);
    return true;
}

// the support block: `layout(...) uniform ufBlock { uniform <type> <name>[...]; ... };`, its members referred to by
// name in the code
bool rewrite_support_block(std::string& s, ViewIndex m, std::string* why) {
    const size_t decl = find_word(s, "ufBlock");
    if (decl == std::string::npos) return fail(why, "no support block");
    const size_t open = s.find('{', decl);
    const size_t close = open == std::string::npos ? std::string::npos : s.find("};", open);
    if (close == std::string::npos) return fail(why, "unexpected layout of the support block");
    std::string body = s.substr(open + 1, close - open - 1);
    std::vector<std::string> names, types;
    std::vector<bool> arrays;
    std::string renamed;
    size_t pos = 0;
    while (pos < body.size()) {
        size_t end = body.find(';', pos);
        if (end == std::string::npos) {
            renamed += body.substr(pos);
            break;
        }
        std::string decl1 = body.substr(pos, end - pos);
        // the member's name: the last identifier before an array size, if any
        size_t limit = decl1.find('[');
        if (limit == std::string::npos) limit = decl1.size();
        size_t nameEnd = limit;
        while (nameEnd > 0 && !ident_char(decl1[nameEnd - 1])) --nameEnd;
        size_t nameStart = nameEnd;
        while (nameStart > 0 && ident_char(decl1[nameStart - 1])) --nameStart;
        if (nameStart == nameEnd) return fail(why, "a support block member without a name");
        const std::string name = decl1.substr(nameStart, nameEnd - nameStart);
        names.push_back(name);
        types.push_back(member_type(decl1, nameStart));
        arrays.push_back(limit < decl1.size());
        decl1.insert(nameEnd, "_mv");
        renamed += decl1 + ";";
        pos = end + 1;
    }
    if (names.empty()) return fail(why, "an empty support block");
    std::string tail = "} ufBlock_mv[2];\n";
    if (m == ViewIndex::Select) {
        // (an array member: each read chooses the view; any other: a macro choosing the whole member)
        for (size_t k = 0; k < names.size(); ++k) {
            const std::string& n = names[k];
            if (arrays[k]) {
                if (types[k].empty()) return fail(why, "no type for " + n);
                tail += select_functions(types[k], n, "ufBlock_mv[0]." + n + "_mv", "ufBlock_mv[1]." + n + "_mv");
            } else {
                tail += "#define " + n + " (gl_ViewIndex == 0 ? ufBlock_mv[0]." + n + "_mv : ufBlock_mv[1]." + n + "_mv)\n";
            }
        }
        s.replace(open + 1, close - open + 1, renamed + tail);
        const size_t after = s.find("} ufBlock_mv[2];") + tail.size();
        for (size_t k = 0; k < names.size(); ++k)
            if (arrays[k] && !select_reads(s, names[k], after, why)) return false;
        return true;
    }
    for (const auto& n : names) tail += "#define " + n + " ufBlock_mv" + view_subscript(m) + "." + n + "_mv\n";
    s.replace(open + 1, close - open + 1, renamed + tail);
    return true;
}

// an eye-specific texture: `TEXTURE_LAYOUT(...) uniform sampler2D textureUnitPS<u>;`
bool rewrite_texture(std::string& s, const char* stage, uint32_t u, ViewIndex m, std::string* why) {
    const std::string name = std::string("textureUnit") + stage + std::to_string(u);
    const size_t at = s.find(" " + name + ";");
    if (at == std::string::npos) return fail(why, "no declaration of " + name);
    // (Select: a sampler can't be chosen by ?:, so the eye textures keep the view's index)
    s.replace(at + 1, name.size() + 1,
              name + "_mv[2];\n#define " + name + " " + name + "_mv" + view_subscript(m == ViewIndex::Select ? ViewIndex::Array : m));
    return true;
}

// whether some read `name[E]` after `from` has an E that is not a whole number (spaces and a u suffix allowed)
bool computed_read(const std::string& s, const std::string& name, size_t from) {
    for (size_t at = find_word(s, name, from); at != std::string::npos; at = find_word(s, name, at + 1)) {
        size_t open = at + name.size();
        while (open < s.size() && (s[open] == ' ' || s[open] == '\t')) ++open;
        if (open >= s.size() || s[open] != '[') continue;  // (its declaration, or a use as a whole)
        int depth = 0;
        size_t close = open;
        for (; close < s.size(); ++close) {
            if (s[close] == '[') ++depth;
            else if (s[close] == ']' && --depth == 0) break;
        }
        if (close >= s.size()) return true;  // (unreadable: treated as computed)
        bool digits = false, other = false;
        for (size_t k = open + 1; k < close; ++k) {
            const char ch = s[k];
            if (std::isdigit(static_cast<unsigned char>(ch))) digits = true;
            else if (ch == ' ' || ch == '\t' || ((ch == 'u' || ch == 'U') && digits)) continue;
            else other = true;
        }
        if (other || !digits) return true;
    }
    return false;
}

}  // namespace

bool reads_at_computed_index(const std::string& glsl, const Variant& v) {
    const char* stage = v.vertex ? "VS" : "PS";
    for (uint32_t i = 0; i < 32; ++i) {
        if (!(v.blocks >> i & 1)) continue;
        const std::string var = std::string("uf_block") + stage + std::to_string(i);
        const size_t decl = find_word(glsl, std::string("uniformBlock") + stage + std::to_string(i));
        const size_t close = decl == std::string::npos ? std::string::npos : glsl.find("};", decl);
        if (close == std::string::npos) return true;  // (not laid out as expected: treated as computed)
        if (computed_read(glsl, var, close)) return true;
    }
    if (v.supportBlock) {
        const size_t decl = find_word(glsl, "ufBlock");
        const size_t open = decl == std::string::npos ? std::string::npos : glsl.find('{', decl);
        const size_t close = open == std::string::npos ? std::string::npos : glsl.find("};", open);
        if (close == std::string::npos) return true;
        // its array members: `<type> <name>[n];`
        const std::string body = glsl.substr(open + 1, close - open - 1);
        size_t pos = 0;
        while (pos < body.size()) {
            const size_t end = body.find(';', pos);
            const std::string decl1 = body.substr(pos, (end == std::string::npos ? body.size() : end) - pos);
            pos = end == std::string::npos ? body.size() : end + 1;
            const size_t bracket = decl1.find('[');
            if (bracket == std::string::npos) continue;
            size_t nameEnd = bracket;
            while (nameEnd > 0 && !ident_char(decl1[nameEnd - 1])) --nameEnd;
            size_t nameStart = nameEnd;
            while (nameStart > 0 && ident_char(decl1[nameStart - 1])) --nameStart;
            if (nameStart < nameEnd && computed_read(glsl, decl1.substr(nameStart, nameEnd - nameStart), close)) return true;
        }
    }
    return false;
}

bool rewrite(const std::string& glsl, const Variant& v, std::string& out, std::string* why) {
    out = glsl;
    const char* stage = v.vertex ? "VS" : "PS";
    // the extension, after #version (an extension directive must precede the code)
    const size_t version = out.find("#version");
    size_t line = version == std::string::npos ? 0 : out.find('\n', version);
    line = line == std::string::npos ? out.size() : line + 1;
    if (version == std::string::npos) line = 0;
    out.insert(line, v.index == ViewIndex::NonUniform
                         ? "#extension GL_EXT_multiview : require\n#extension GL_EXT_nonuniform_qualifier : require\n"
                         : "#extension GL_EXT_multiview : require\n");
    for (uint32_t i = 0; i < 32; ++i)
        if ((v.blocks >> i & 1) && !rewrite_block(out, stage, i, v.index, why)) return false;
    if (v.supportBlock && !rewrite_support_block(out, v.index, why)) return false;
    for (uint32_t u = 0; u < 32; ++u)
        if ((v.textures >> u & 1) && !rewrite_texture(out, stage, u, v.index, why)) return false;
    return true;
}

}  // namespace gfxvk::vk::multiview
