#include "linux_pick_async.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <thread>

namespace linux_picker {

void add_sdl_filters(Request& rq, const SDL_DialogFileFilter* filters, int count) {
    for (int i = 0; filters && i < count; ++i) {
        Filter f;
        f.name = filters[i].name ? filters[i].name : "";
        const std::string pat = filters[i].pattern ? filters[i].pattern : "";
        size_t a = 0;
        while (a <= pat.size()) {
            const size_t b = pat.find(';', a);
            std::string x = pat.substr(a, b == std::string::npos ? std::string::npos : b - a);
            for (char& c : x) c = char(std::tolower((unsigned char)c));
            if (!x.empty() && std::find(f.extensions.begin(), f.extensions.end(), x) == f.extensions.end())
                f.extensions.push_back(x);
            if (b == std::string::npos) break;
            a = b + 1;
        }
        rq.filters.push_back(f);
    }
}

void set_parent(Request& rq, SDL_Window* window) {
    rq.parent_window.clear();
    const SDL_PropertiesID wp = window ? SDL_GetWindowProperties(window) : 0;
    if (!wp) return;
    if (const char* h = SDL_GetStringProperty(wp, SDL_PROP_WINDOW_WAYLAND_XDG_TOPLEVEL_EXPORT_HANDLE_STRING, nullptr)) {
        rq.parent_window = std::string("wayland:") + h;
    } else if (const Sint64 xid = SDL_GetNumberProperty(wp, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0)) {
        char b[32];
        std::snprintf(b, sizeof b, "x11:%llx", (unsigned long long)xid);
        rq.parent_window = b;
    }
}

std::shared_ptr<Pending> start(Request rq, Log log) {
    auto box = std::make_shared<Pending>();
    rq.abandoned = [box] { return box->abandoned.load(); };
    std::thread([rq, box, log] {
        const Result r = pick(rq, log ? log : Log([](const std::string&) {}));
        std::lock_guard<std::mutex> lk(box->mu);
        box->result = r;
        box->done = true;
    }).detach();
    return box;
}

bool take(const std::shared_ptr<Pending>& p, Result& out) {
    if (!p) return false;
    std::lock_guard<std::mutex> lk(p->mu);
    if (!p->done) return false;
    out = p->result;
    return true;
}

void abandon(std::shared_ptr<Pending>& p) {
    if (p) p->abandoned = true;
    p.reset();
}

}  // namespace linux_picker
