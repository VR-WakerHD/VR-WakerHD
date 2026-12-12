// A path as typed, pasted or dropped onto a window (the VR launcher's Extract game tab; any platform): spaces and line
// ends around it, quotes round it, a file:// URL (what file managers copy, file_uri.h), a leading ~ for the home
// folder. The installer has the same rules in setup_gui.cpp clean_path.
#pragma once
#include "file_uri.h"

#include <cstdlib>
#include <string>

namespace path_text {

inline std::string clean(std::string p) {
    auto blank = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    while (!p.empty() && blank(p.back())) p.pop_back();
    size_t i = 0;
    while (i < p.size() && blank(p[i])) ++i;
    p.erase(0, i);
    if (p.size() >= 2 && (p.front() == '"' || p.front() == '\'') && p.back() == p.front()) p = p.substr(1, p.size() - 2);
    if (p.rfind("file://", 0) == 0) {
        std::string local = file_uri::to_path(p);
#if defined(_WIN32)
        if (local.size() > 2 && local[0] == '/' && local[2] == ':') local.erase(0, 1);  // file:///C:/...
#endif
        if (!local.empty()) p = local;
    }
    if (p == "~" || p.rfind("~/", 0) == 0) {
#if defined(_WIN32)
        const char* home = std::getenv("USERPROFILE");
#else
        const char* home = std::getenv("HOME");
#endif
        if (home && *home) p = std::string(home) + p.substr(1);
    }
    return p;
}

}  // namespace path_text
