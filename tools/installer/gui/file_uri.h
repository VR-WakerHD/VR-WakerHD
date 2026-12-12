// A local file:// URI to a path (the portal's answers, file managers' copied paths, dropped files): percent escapes
// decoded byte for byte (UTF-8 names, spaces, '#', '%'), "file:///path" and "file://localhost/path" accepted. Pure:
// file_picker_test checks it.
#pragma once
#include <string>

namespace file_uri {

inline int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// "" when it is not a local file:// URI, or an escape is broken or decodes to a NUL
inline std::string to_path(const std::string& uri) {
    static const std::string scheme = "file://";
    if (uri.size() < scheme.size() || uri.compare(0, scheme.size(), scheme) != 0) return "";
    std::string rest = uri.substr(scheme.size());
    if (rest.rfind("localhost/", 0) == 0) rest.erase(0, 9);  // file://localhost/path
    if (rest.empty() || rest[0] != '/') return "";              // file://otherhost/path: not on this machine
    std::string out;
    out.reserve(rest.size());
    for (size_t i = 0; i < rest.size(); ++i) {
        if (rest[i] != '%') {
            out += rest[i];
            continue;
        }
        if (i + 2 >= rest.size()) return "";
        const int hi = hex_digit(rest[i + 1]), lo = hex_digit(rest[i + 2]);
        if (hi < 0 || lo < 0) return "";
        const char c = char(hi * 16 + lo);
        if (c == '\0') return "";
        out += c;
        i += 2;
    }
    return out;
}

}  // namespace file_uri
