// The installer's file and folder picker on Linux: see linux_file_picker.h.
#include "linux_file_picker.h"

#include "file_uri.h"

#include <SDL3/SDL.h>

#include <dlfcn.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <type_traits>
#include <vector>

namespace linux_picker {

const char* status_name(Status s) {
    switch (s) {
    case Status::Ok: return "chosen";
    case Status::Cancelled: return "cancelled";
    case Status::Unavailable: return "unavailable";
    case Status::Failed: return "failed";
    }
    return "?";
}

// a result with nothing chosen
static Result without_path(Status status, const std::string& method, const std::string& error) {
    Result r;
    r.status = status, r.method = method, r.error = error;
    return r;
}

static std::string env(const char* name) {
    const char* v = getenv(name);
    return v ? v : "";
}

std::string describe_environment() {
    auto shown = [](const char* name) {
        const char* v = getenv(name);
        return std::string(name) + "=" + (v ? (*v ? v : "(empty)") : "(unset)");
    };
    std::string s = shown("XDG_CURRENT_DESKTOP") + " " + shown("XDG_SESSION_DESKTOP") + " " + shown("DESKTOP_SESSION") +
                    " " + shown("XDG_SESSION_TYPE");
    s += std::string("; display: Wayland ") + (env("WAYLAND_DISPLAY").empty() ? "no" : "yes") + ", X11 " +
         (env("DISPLAY").empty() ? "no" : "yes");
    if (const char* d = SDL_GetCurrentVideoDriver()) s += std::string(", SDL video driver ") + d;
    s += std::string("; session bus ") + (env("DBUS_SESSION_BUS_ADDRESS").empty() ? "address unset (default socket)" : "address set");
    if (!env("FLATPAK_ID").empty()) s += "; Flatpak " + env("FLATPAK_ID");
    if (!env("APPIMAGE").empty()) s += "; AppImage";
    if (!env("GAMESCOPE_WAYLAND_DISPLAY").empty()) s += "; gamescope (SteamOS Gaming Mode?)";
    if (!env("SteamAppId").empty() || !env("SteamGameId").empty() || !env("STEAM_COMPAT_CLIENT_INSTALL_PATH").empty())
        s += "; started by Steam";
    if (!env("SteamDeck").empty()) s += "; SteamDeck=" + env("SteamDeck");
    if (!env("WWHD_FILE_PICKER").empty()) s += "; WWHD_FILE_PICKER=" + env("WWHD_FILE_PICKER");
    return s;
}

// ---- the portal, over libdbus loaded at run time (the same library SDL loads; no headers or link needed). The two
// structs are libdbus's public ABI (dbus-message.h, dbus-errors.h), stable since 1.0.

namespace {
struct DBusError {
    const char* name;
    const char* message;
    unsigned int dummy;  // (dummy1..dummy5: one-bit fields)
    void* padding1;
};
struct DBusMessageIter {
    void* dummy1;
    void* dummy2;
    uint32_t dummy3;
    int dummy4, dummy5, dummy6, dummy7, dummy8, dummy9, dummy10, dummy11;
    int pad1;
    void* pad2;
    void* pad3;
};
using dbool = uint32_t;
constexpr int kBusSession = 0;
constexpr int T_STRING = 's', T_UINT32 = 'u', T_BOOLEAN = 'b', T_ARRAY = 'a', T_VARIANT = 'v', T_BYTE = 'y',
              T_OBJECT_PATH = 'o', T_STRUCT = 'r', T_DICT_ENTRY = 'e', T_INVALID = 0;

struct DBus {
    void* lib = nullptr;
    void (*error_init)(DBusError*);
    dbool (*error_is_set)(const DBusError*);
    void (*error_free)(DBusError*);
    void* (*bus_get_private)(int, DBusError*);
    void (*connection_set_exit_on_disconnect)(void*, dbool);
    const char* (*bus_get_unique_name)(void*);
    void (*bus_add_match)(void*, const char*, DBusError*);
    void* (*message_new_method_call)(const char*, const char*, const char*, const char*);
    void (*message_iter_init_append)(void*, DBusMessageIter*);
    dbool (*message_iter_append_basic)(DBusMessageIter*, int, const void*);
    dbool (*message_iter_open_container)(DBusMessageIter*, int, const char*, DBusMessageIter*);
    dbool (*message_iter_close_container)(DBusMessageIter*, DBusMessageIter*);
    void* (*connection_send_with_reply_and_block)(void*, void*, int, DBusError*);
    dbool (*connection_send)(void*, void*, uint32_t*);
    void (*connection_flush)(void*);
    void (*message_unref)(void*);
    dbool (*message_iter_init)(void*, DBusMessageIter*);
    int (*message_iter_get_arg_type)(DBusMessageIter*);
    void (*message_iter_get_basic)(DBusMessageIter*, void*);
    dbool (*message_iter_next)(DBusMessageIter*);
    void (*message_iter_recurse)(DBusMessageIter*, DBusMessageIter*);
    dbool (*connection_read_write)(void*, int);
    void* (*connection_pop_message)(void*);
    dbool (*message_is_signal)(void*, const char*, const char*);
    const char* (*message_get_path)(void*);
    dbool (*connection_get_is_connected)(void*);
    void (*connection_close)(void*);
    void (*connection_unref)(void*);

    bool load(std::string& why) {
        lib = dlopen("libdbus-1.so.3", RTLD_NOW | RTLD_LOCAL);
        if (!lib) {
            why = std::string("libdbus-1.so.3 could not be loaded (") + (dlerror() ? dlerror() : "?") + ")";
            return false;
        }
        bool ok = true;
        auto sym = [&](auto& fn, const char* name) {
            fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(dlsym(lib, name));
            if (!fn) ok = false, why = std::string("libdbus has no ") + name;
        };
        sym(error_init, "dbus_error_init");
        sym(error_is_set, "dbus_error_is_set");
        sym(error_free, "dbus_error_free");
        sym(bus_get_private, "dbus_bus_get_private");
        sym(connection_set_exit_on_disconnect, "dbus_connection_set_exit_on_disconnect");
        sym(bus_get_unique_name, "dbus_bus_get_unique_name");
        sym(bus_add_match, "dbus_bus_add_match");
        sym(message_new_method_call, "dbus_message_new_method_call");
        sym(message_iter_init_append, "dbus_message_iter_init_append");
        sym(message_iter_append_basic, "dbus_message_iter_append_basic");
        sym(message_iter_open_container, "dbus_message_iter_open_container");
        sym(message_iter_close_container, "dbus_message_iter_close_container");
        sym(connection_send_with_reply_and_block, "dbus_connection_send_with_reply_and_block");
        sym(connection_send, "dbus_connection_send");
        sym(connection_flush, "dbus_connection_flush");
        sym(message_unref, "dbus_message_unref");
        sym(message_iter_init, "dbus_message_iter_init");
        sym(message_iter_get_arg_type, "dbus_message_iter_get_arg_type");
        sym(message_iter_get_basic, "dbus_message_iter_get_basic");
        sym(message_iter_next, "dbus_message_iter_next");
        sym(message_iter_recurse, "dbus_message_iter_recurse");
        sym(connection_read_write, "dbus_connection_read_write");
        sym(connection_pop_message, "dbus_connection_pop_message");
        sym(message_is_signal, "dbus_message_is_signal");
        sym(message_get_path, "dbus_message_get_path");
        sym(connection_get_is_connected, "dbus_connection_get_is_connected");
        sym(connection_close, "dbus_connection_close");
        sym(connection_unref, "dbus_connection_unref");
        return ok;
    }
};

const char* const kPortal = "org.freedesktop.portal.Desktop";
const char* const kPortalPath = "/org/freedesktop/portal/desktop";
const char* const kFileChooser = "org.freedesktop.portal.FileChooser";
const char* const kRequest = "org.freedesktop.portal.Request";

// a{sv} entries
void add_string(DBus& d, DBusMessageIter* dict, const char* key, const std::string& value) {
    DBusMessageIter e, v;
    const char* s = value.c_str();
    d.message_iter_open_container(dict, T_DICT_ENTRY, nullptr, &e);
    d.message_iter_append_basic(&e, T_STRING, &key);
    d.message_iter_open_container(&e, T_VARIANT, "s", &v);
    d.message_iter_append_basic(&v, T_STRING, &s);
    d.message_iter_close_container(&e, &v);
    d.message_iter_close_container(dict, &e);
}
void add_bool(DBus& d, DBusMessageIter* dict, const char* key, bool value) {
    DBusMessageIter e, v;
    const dbool b = value ? 1 : 0;
    d.message_iter_open_container(dict, T_DICT_ENTRY, nullptr, &e);
    d.message_iter_append_basic(&e, T_STRING, &key);
    d.message_iter_open_container(&e, T_VARIANT, "b", &v);
    d.message_iter_append_basic(&v, T_BOOLEAN, &b);
    d.message_iter_close_container(&e, &v);
    d.message_iter_close_container(dict, &e);
}
void add_bytes(DBus& d, DBusMessageIter* dict, const char* key, const std::string& value) {  // "ay", NUL-terminated
    DBusMessageIter e, v, a;
    d.message_iter_open_container(dict, T_DICT_ENTRY, nullptr, &e);
    d.message_iter_append_basic(&e, T_STRING, &key);
    d.message_iter_open_container(&e, T_VARIANT, "ay", &v);
    d.message_iter_open_container(&v, T_ARRAY, "y", &a);
    for (size_t i = 0; i <= value.size(); ++i) {
        const unsigned char c = i < value.size() ? (unsigned char)value[i] : 0;
        d.message_iter_append_basic(&a, T_BYTE, &c);
    }
    d.message_iter_close_container(&v, &a);
    d.message_iter_close_container(&e, &v);
    d.message_iter_close_container(dict, &e);
}
// the glob patterns of a filter: both cases of each extension (portal backends match case-sensitively)
std::vector<std::string> patterns(const Filter& f) {
    std::vector<std::string> out;
    for (const std::string& x : f.extensions) {
        if (x == "*") {
            out.push_back("*");
            continue;
        }
        std::string lo = x, up = x;
        for (char& c : lo) c = char(tolower((unsigned char)c));
        for (char& c : up) c = char(toupper((unsigned char)c));
        out.push_back("*." + lo);
        if (up != lo) out.push_back("*." + up);
    }
    return out;
}
void append_filter(DBus& d, DBusMessageIter* into, const Filter& f) {  // (sa(us))
    DBusMessageIter s, a, p;
    const char* name = f.name.c_str();
    d.message_iter_open_container(into, T_STRUCT, nullptr, &s);
    d.message_iter_append_basic(&s, T_STRING, &name);
    d.message_iter_open_container(&s, T_ARRAY, "(us)", &a);
    for (const std::string& g : patterns(f)) {
        const uint32_t kind = 0;  // a glob
        const char* glob = g.c_str();
        d.message_iter_open_container(&a, T_STRUCT, nullptr, &p);
        d.message_iter_append_basic(&p, T_UINT32, &kind);
        d.message_iter_append_basic(&p, T_STRING, &glob);
        d.message_iter_close_container(&a, &p);
    }
    d.message_iter_close_container(&s, &a);
    d.message_iter_close_container(into, &s);
}
void add_filters(DBus& d, DBusMessageIter* dict, const std::vector<Filter>& filters) {
    DBusMessageIter e, v, a;
    const char* key = "filters";
    d.message_iter_open_container(dict, T_DICT_ENTRY, nullptr, &e);
    d.message_iter_append_basic(&e, T_STRING, &key);
    d.message_iter_open_container(&e, T_VARIANT, "a(sa(us))", &v);
    d.message_iter_open_container(&v, T_ARRAY, "(sa(us))", &a);
    for (const Filter& f : filters) append_filter(d, &a, f);
    d.message_iter_close_container(&v, &a);
    d.message_iter_close_container(&e, &v);
    d.message_iter_close_container(dict, &e);
    // the first filter selected
    key = "current_filter";
    d.message_iter_open_container(dict, T_DICT_ENTRY, nullptr, &e);
    d.message_iter_append_basic(&e, T_STRING, &key);
    d.message_iter_open_container(&e, T_VARIANT, "(sa(us))", &v);
    append_filter(d, &v, filters[0]);
    d.message_iter_close_container(&e, &v);
    d.message_iter_close_container(dict, &e);
}

std::string err_text(const DBusError& e) {
    return std::string(e.name ? e.name : "?") + ": " + (e.message ? e.message : "?");
}

struct Connection {
    DBus& d;
    void* c = nullptr;
    explicit Connection(DBus& dbus) : d(dbus) {}
    ~Connection() {
        if (c) d.connection_close(c), d.connection_unref(c);
    }
};

// the FileChooser interface's version (Properties.Get), or 0 with why: no portal service, no FileChooser backend
uint32_t chooser_version(DBus& d, void* conn, std::string& why) {
    void* m = d.message_new_method_call(kPortal, kPortalPath, "org.freedesktop.DBus.Properties", "Get");
    DBusMessageIter it;
    const char *iface = kFileChooser, *prop = "version";
    d.message_iter_init_append(m, &it);
    d.message_iter_append_basic(&it, T_STRING, &iface);
    d.message_iter_append_basic(&it, T_STRING, &prop);
    DBusError e;
    d.error_init(&e);
    void* reply = d.connection_send_with_reply_and_block(conn, m, 5000, &e);
    d.message_unref(m);
    if (d.error_is_set(&e)) {
        why = err_text(e);
        d.error_free(&e);
        return 0;
    }
    uint32_t version = 0;
    DBusMessageIter r, v;
    if (reply && d.message_iter_init(reply, &r) && d.message_iter_get_arg_type(&r) == T_VARIANT) {
        d.message_iter_recurse(&r, &v);
        if (d.message_iter_get_arg_type(&v) == T_UINT32) d.message_iter_get_basic(&v, &version);
    }
    if (reply) d.message_unref(reply);
    if (!version) why = "the FileChooser interface answered without a version";
    return version;
}

// Request.Close on a request we no longer wait for (a newer one replaced it): its dialog goes away
void close_request(DBus& d, void* conn, const std::string& handle) {
    void* m = d.message_new_method_call(kPortal, handle.c_str(), kRequest, "Close");
    if (!m) return;
    d.connection_send(conn, m, nullptr);
    d.connection_flush(conn);
    d.message_unref(m);
}

// the Response's results: every one of "uris"
std::vector<std::string> all_uris(DBus& d, DBusMessageIter* results) {
    std::vector<std::string> out;
    DBusMessageIter dict = *results, entry, value, uris;
    while (d.message_iter_get_arg_type(&dict) == T_DICT_ENTRY) {
        d.message_iter_recurse(&dict, &entry);
        const char* key = nullptr;
        if (d.message_iter_get_arg_type(&entry) == T_STRING) d.message_iter_get_basic(&entry, &key);
        if (key && !strcmp(key, "uris") && d.message_iter_next(&entry) && d.message_iter_get_arg_type(&entry) == T_VARIANT) {
            d.message_iter_recurse(&entry, &value);
            if (d.message_iter_get_arg_type(&value) != T_ARRAY) return out;
            d.message_iter_recurse(&value, &uris);
            while (d.message_iter_get_arg_type(&uris) == T_STRING) {
                const char* uri = nullptr;
                d.message_iter_get_basic(&uris, &uri);
                if (uri) out.push_back(uri);
                if (!d.message_iter_next(&uris)) break;
            }
            return out;
        }
        d.message_iter_next(&dict);
    }
    return out;
}
}  // namespace

Result pick_portal(const Request& r, const Log& log) {
    Result out;
    out.method = "portal";
    static DBus d;
    static std::string loadWhy;
    static const bool loaded = d.load(loadWhy);
    if (!loaded) {
        out.status = Status::Unavailable, out.error = loadWhy;
        return out;
    }
    Connection conn(d);
    DBusError e;
    d.error_init(&e);
    conn.c = d.bus_get_private(kBusSession, &e);
    if (!conn.c || d.error_is_set(&e)) {
        out.status = Status::Unavailable, out.error = "no session bus (" + err_text(e) + ")";
        d.error_free(&e);
        return out;
    }
    d.connection_set_exit_on_disconnect(conn.c, 0);
    std::string why;
    const uint32_t version = chooser_version(d, conn.c, why);
    if (!version) {
        out.status = Status::Unavailable, out.error = "no FileChooser portal (" + why + ")";
        return out;
    }
    if (r.folder && version < 3) {  // ("directory" came with version 3)
        out.status = Status::Unavailable;
        out.error = "the FileChooser portal is version " + std::to_string(version) + ", too old to choose folders (3)";
        return out;
    }
    // the request's object path, known before the call (the portal makes it from our bus name and the token), so its
    // Response is listened for before it can be sent
    static std::atomic<unsigned> counter{0};
    const std::string token = "wwhd" + std::to_string(getpid()) + "_" + std::to_string(++counter);
    std::string sender = d.bus_get_unique_name(conn.c) ? d.bus_get_unique_name(conn.c) : "";
    if (!sender.empty() && sender[0] == ':') sender.erase(0, 1);
    for (char& c : sender)
        if (c == '.') c = '_';
    std::string handle = std::string(kPortalPath) + "/request/" + sender + "/" + token;
    auto listen = [&](const std::string& path) {
        const std::string match = "type='signal',sender='" + std::string(kPortal) + "',interface='" + kRequest +
                                  "',member='Response',path='" + path + "'";
        DBusError me;
        d.error_init(&me);
        d.bus_add_match(conn.c, match.c_str(), &me);
        if (d.error_is_set(&me)) {
            why = err_text(me);
            d.error_free(&me);
            return false;
        }
        return true;
    };
    if (!listen(handle)) {
        out.status = Status::Failed, out.error = "could not listen for the portal's answer (" + why + ")";
        return out;
    }
    void* m = d.message_new_method_call(kPortal, kPortalPath, kFileChooser, "OpenFile");
    DBusMessageIter args, opts;
    const char* parent = r.parent_window.c_str();
    const std::string title = r.title.empty() ? (r.folder ? "Choose a folder" : "Choose a file") : r.title;
    const char* t = title.c_str();
    d.message_iter_init_append(m, &args);
    d.message_iter_append_basic(&args, T_STRING, &parent);
    d.message_iter_append_basic(&args, T_STRING, &t);
    d.message_iter_open_container(&args, T_ARRAY, "{sv}", &opts);
    add_string(d, &opts, "handle_token", token);
    add_bool(d, &opts, "modal", !r.parent_window.empty());
    add_bool(d, &opts, "multiple", r.multiple);
    if (r.folder) add_bool(d, &opts, "directory", true);  // (FileChooser version 3 and later)
    if (!r.folder && !r.filters.empty()) add_filters(d, &opts, r.filters);
    if (!r.initial_dir.empty()) add_bytes(d, &opts, "current_folder", r.initial_dir);
    d.message_iter_close_container(&args, &opts);
    log("portal: FileChooser version " + std::to_string(version) + ", OpenFile (" + (r.folder ? "a folder" : "a file") +
        ", parent " + (r.parent_window.empty() ? "none" : r.parent_window.substr(0, r.parent_window.find(':'))) +
        (r.initial_dir.empty() ? "" : ", opening in " + r.initial_dir) + ")");
    d.error_init(&e);
    void* reply = d.connection_send_with_reply_and_block(conn.c, m, 30000, &e);
    d.message_unref(m);
    if (d.error_is_set(&e)) {
        out.status = Status::Failed, out.error = "OpenFile was refused (" + err_text(e) + ")";
        d.error_free(&e);
        return out;
    }
    DBusMessageIter ri;
    if (reply && d.message_iter_init(reply, &ri) && d.message_iter_get_arg_type(&ri) == T_OBJECT_PATH) {
        const char* p = nullptr;
        d.message_iter_get_basic(&ri, &p);
        if (p && handle != p) {  // (portals older than the handle_token convention: listen there too)
            log(std::string("portal: the request is at ") + p + ", not the expected path; listening there");
            handle = p;
            listen(handle);
        }
    }
    if (reply) d.message_unref(reply);
    // the answer: the user's choice, a cancel, or the backend's failure, whenever it comes
    while (true) {
        if (r.abandoned && r.abandoned()) {
            close_request(d, conn.c, handle);
            out.status = Status::Cancelled, out.error = "replaced by a newer request";
            return out;
        }
        if (!d.connection_read_write(conn.c, 200) || !d.connection_get_is_connected(conn.c)) {
            out.status = Status::Failed, out.error = "the session bus closed before the portal answered";
            return out;
        }
        while (void* msg = d.connection_pop_message(conn.c)) {
            const char* path = d.message_get_path(msg);
            if (!d.message_is_signal(msg, kRequest, "Response") || !path || handle != path) {
                d.message_unref(msg);
                continue;
            }
            DBusMessageIter it, results;
            uint32_t code = 2;
            std::vector<std::string> uris;
            if (d.message_iter_init(msg, &it) && d.message_iter_get_arg_type(&it) == T_UINT32) {
                d.message_iter_get_basic(&it, &code);
                if (d.message_iter_next(&it) && d.message_iter_get_arg_type(&it) == T_ARRAY) {
                    d.message_iter_recurse(&it, &results);
                    uris = all_uris(d, &results);
                }
            }
            d.message_unref(msg);
            log("portal: response " + std::to_string(code) +
                (code == 0 ? " (chosen)" : code == 1 ? " (cancelled)" : " (the backend failed)") +
                (uris.empty() ? "" : ", URI " + uris[0] + (uris.size() > 1 ? " and " + std::to_string(uris.size() - 1) + " more" : "")));
            if (code == 1) {
                out.status = Status::Cancelled;
                return out;
            }
            if (code != 0) {
                out.status = Status::Failed;
                out.error = "the portal's file chooser failed (response " + std::to_string(code) +
                            "; on Niri with the GNOME portal this is a missing Nautilus)";
                return out;
            }
            for (const std::string& u : uris) {
                const std::string p = file_uri::to_path(u);
                if (p.empty()) {
                    out.status = Status::Failed, out.error = "the portal answered with a URI that is no local file ('" + u + "')";
                    return out;
                }
                out.paths.push_back(p);
            }
            if (out.paths.empty()) {
                out.status = Status::Failed, out.error = "the portal answered 'chosen' with no URI";
                return out;
            }
            out.path = out.paths[0];
            out.status = Status::Ok;
            return out;
        }
    }
}

// ---- helper processes

static std::string find_in_path(const std::string& name) {
    const std::string path = env("PATH").empty() ? "/usr/local/bin:/usr/bin:/bin" : env("PATH");
    size_t start = 0;
    while (start <= path.size()) {
        const size_t end = path.find(':', start);
        std::string dir = path.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (!dir.empty()) {
            const std::string full = dir + "/" + name;
            if (access(full.c_str(), X_OK) == 0) return full;
        }
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return "";
}

// runs args to its end: its stdout and exit code; false when it could not start
static bool run(const std::vector<std::string>& args, std::string& out, int& code, std::string& why) {
    std::vector<const char*> argv;
    for (const auto& a : args) argv.push_back(a.c_str());
    argv.push_back(nullptr);
    SDL_Process* p = SDL_CreateProcess(argv.data(), true);
    if (!p) {
        why = SDL_GetError();
        return false;
    }
    size_t n = 0;
    code = -1;
    void* data = SDL_ReadProcess(p, &n, &code);
    out.assign(data ? static_cast<const char*>(data) : "", data ? n : 0);
    SDL_free(data);
    SDL_DestroyProcess(p);
    return true;
}

// the absolute paths among a helper's output lines (a toolkit's warnings, should any reach stdout, are not paths)
static std::vector<std::string> path_lines(const std::string& out) {
    std::vector<std::string> v;
    size_t a = 0;
    while (a < out.size()) {
        size_t b = out.find('\n', a);
        if (b == std::string::npos) b = out.size();
        std::string l = out.substr(a, b - a);
        while (!l.empty() && l.back() == '\r') l.pop_back();
        if (!l.empty() && l[0] == '/') v.push_back(l);
        a = b + 1;
    }
    return v;
}

static Result from_exit(const char* method, bool started, const std::string& out, int code, const std::string& why) {
    Result r;
    r.method = method;
    if (!started) {
        r.status = Status::Unavailable, r.error = "could not start (" + why + ")";
    } else if (code == 0 && !path_lines(out).empty()) {
        r.status = Status::Ok, r.paths = path_lines(out), r.path = r.paths[0];
    } else if (code == 1 || code == 0) {
        r.status = Status::Cancelled;
    } else if (code == 127) {
        r.status = Status::Unavailable, r.error = "not found";
    } else {
        r.status = Status::Failed, r.error = "it ended with exit code " + std::to_string(code);
    }
    return r;
}

Result pick_gtk(const Request& r, const Log& log) {
    std::string self = r.self_exe;
    if (self.empty()) {
        char buf[4096];
        const ssize_t n = readlink("/proc/self/exe", buf, sizeof buf - 1);
        if (n > 0) buf[n] = 0, self = buf;
    }
    if (self.empty()) return without_path(Status::Unavailable, "gtk", "this program's own path is unknown");
    std::vector<std::string> args = {self, "--pick-file-gtk", std::string("folder=") + (r.folder ? "1" : "0"),
                                     std::string("multiple=") + (r.multiple ? "1" : "0"), "title=" + r.title,
                                     "dir=" + r.initial_dir};
    for (const Filter& f : r.filters) {
        std::string list;
        for (const std::string& x : f.extensions) list += (list.empty() ? "" : ";") + x;
        args.push_back("filter=" + f.name + "|" + list);
    }
    log("gtk: GTK 3's file chooser in a helper process");
    std::string out, why;
    int code = -1;
    const bool started = run(args, out, code, why);
    Result res = from_exit("gtk", started, out, code, why);
    if (started && code == 3) res.status = Status::Unavailable, res.error = "GTK 3 is not usable here (no libgtk-3, or no display)";
    return res;
}

Result pick_zenity(const Request& r, const Log& log) {
    const std::string exe = find_in_path("zenity");
    if (exe.empty()) return without_path(Status::Unavailable, "zenity", "not installed");
    std::vector<std::string> args = {exe, "--file-selection", "--title=" + r.title};
    if (r.folder) args.push_back("--directory");
    if (r.multiple) args.push_back("--multiple"), args.push_back("--separator=\n");
    if (!r.initial_dir.empty()) args.push_back("--filename=" + r.initial_dir + "/");
    if (!r.folder)
        for (const Filter& f : r.filters) {
            std::string globs;
            for (const std::string& g : patterns(f)) globs += (globs.empty() ? "" : " ") + g;
            args.push_back("--file-filter=" + f.name + " | " + globs);
        }
    log("zenity: " + exe);
    std::string out, why;
    int code = -1;
    const bool started = run(args, out, code, why);
    return from_exit("zenity", started, out, code, why);
}

Result pick_kdialog(const Request& r, const Log& log) {
    const std::string exe = find_in_path("kdialog");
    if (exe.empty()) return without_path(Status::Unavailable, "kdialog", "not installed");
    const std::string dir = r.initial_dir.empty() ? env("HOME") : r.initial_dir;
    std::vector<std::string> args = {exe, "--title", r.title};
    if (r.multiple && !r.folder) args.push_back("--multiple"), args.push_back("--separate-output");
    if (r.folder) {
        args.push_back("--getexistingdirectory");
        args.push_back(dir);
    } else {
        args.push_back("--getopenfilename");
        args.push_back(dir);
        std::string spec;  // "*.wud *.WUD|Name" lines
        for (const Filter& f : r.filters) {
            std::string globs;
            for (const std::string& g : patterns(f)) globs += (globs.empty() ? "" : " ") + g;
            spec += (spec.empty() ? "" : "\n") + globs + "|" + f.name;
        }
        if (!spec.empty()) args.push_back(spec);
    }
    log("kdialog: " + exe);
    std::string out, why;
    int code = -1;
    const bool started = run(args, out, code, why);
    return from_exit("kdialog", started, out, code, why);
}

Result pick(const Request& r, const Log& log) {
    std::vector<std::string> order;
    std::string spec = env("WWHD_FILE_PICKER");
    if (spec.empty()) spec = "portal,gtk,zenity,kdialog";
    size_t start = 0;
    while (start <= spec.size()) {
        const size_t end = spec.find(',', start);
        std::string m = spec.substr(start, end == std::string::npos ? std::string::npos : end - start);
        while (!m.empty() && m.back() == ' ') m.pop_back();
        while (!m.empty() && m.front() == ' ') m.erase(0, 1);
        if (!m.empty()) order.push_back(m);
        if (end == std::string::npos) break;
        start = end + 1;
    }
    std::string reasons;
    for (const std::string& m : order) {
        if (r.abandoned && r.abandoned()) return without_path(Status::Cancelled, m, "replaced by a newer request");
        Result res;
        if (m == "portal") res = pick_portal(r, log);
        else if (m == "gtk") res = pick_gtk(r, log);
        else if (m == "zenity") res = pick_zenity(r, log);
        else if (m == "kdialog") res = pick_kdialog(r, log);
        else {
            log("unknown picker '" + m + "' in WWHD_FILE_PICKER (portal, gtk, zenity, kdialog)");
            continue;
        }
        log(m + ": " + status_name(res.status) + (res.error.empty() ? "" : " (" + res.error + ")") +
            (res.path.empty() ? "" : ": " + res.path));
        if (res.status == Status::Ok || res.status == Status::Cancelled) return res;
        reasons += (reasons.empty() ? "" : "; ") + m + ": " + res.error;
        if (res.status == Status::Failed) log("falling back after " + m);
    }
    return without_path(Status::Failed, "", reasons.empty() ? "no file picker is configured" : reasons);
}

// ---- the GTK helper process (--pick-file-gtk): GTK 3's own chooser widget, not GtkFileChooserNative (that would be
// the portal again). Loaded at run time; GTK's types are opaque here

int gtk_helper_main(int argc, char** argv) {
    bool folder = false, multiple = false;
    std::string title, dir;
    std::vector<Filter> filters;
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        if (a.rfind("folder=", 0) == 0) folder = a.substr(7) == "1";
        else if (a.rfind("multiple=", 0) == 0) multiple = a.substr(9) == "1";
        else if (a.rfind("title=", 0) == 0) title = a.substr(6);
        else if (a.rfind("dir=", 0) == 0) dir = a.substr(4);
        else if (a.rfind("filter=", 0) == 0) {
            const std::string f = a.substr(7);
            const size_t bar = f.find('|');
            Filter flt;
            flt.name = f.substr(0, bar);
            std::string list = bar == std::string::npos ? "" : f.substr(bar + 1);
            size_t s = 0;
            while (s <= list.size()) {
                const size_t e = list.find(';', s);
                std::string x = list.substr(s, e == std::string::npos ? std::string::npos : e - s);
                if (!x.empty()) flt.extensions.push_back(x);
                if (e == std::string::npos) break;
                s = e + 1;
            }
            filters.push_back(flt);
        }
    }
    void* gtk = dlopen("libgtk-3.so.0", RTLD_NOW | RTLD_LOCAL);
    if (!gtk) {
        fprintf(stderr, "file picker (GTK): libgtk-3.so.0 could not be loaded: %s\n", dlerror() ? dlerror() : "?");
        return 3;
    }
    using gboolean = int;
    auto init_check = reinterpret_cast<gboolean (*)(int*, char***)>(dlsym(gtk, "gtk_init_check"));
    auto dialog_new = reinterpret_cast<void* (*)(const char*, void*, int, const char*, ...)>(dlsym(gtk, "gtk_file_chooser_dialog_new"));
    auto filter_new = reinterpret_cast<void* (*)()>(dlsym(gtk, "gtk_file_filter_new"));
    auto filter_set_name = reinterpret_cast<void (*)(void*, const char*)>(dlsym(gtk, "gtk_file_filter_set_name"));
    auto filter_add_pattern = reinterpret_cast<void (*)(void*, const char*)>(dlsym(gtk, "gtk_file_filter_add_pattern"));
    auto add_filter = reinterpret_cast<void (*)(void*, void*)>(dlsym(gtk, "gtk_file_chooser_add_filter"));
    auto set_folder = reinterpret_cast<gboolean (*)(void*, const char*)>(dlsym(gtk, "gtk_file_chooser_set_current_folder"));
    auto set_local = reinterpret_cast<void (*)(void*, gboolean)>(dlsym(gtk, "gtk_file_chooser_set_local_only"));
    auto dialog_run = reinterpret_cast<int (*)(void*)>(dlsym(gtk, "gtk_dialog_run"));
    auto get_filenames = reinterpret_cast<void* (*)(void*)>(dlsym(gtk, "gtk_file_chooser_get_filenames"));
    auto set_multiple = reinterpret_cast<void (*)(void*, gboolean)>(dlsym(gtk, "gtk_file_chooser_set_select_multiple"));
    auto slist_free = reinterpret_cast<void (*)(void*)>(dlsym(gtk, "g_slist_free"));
    auto destroy = reinterpret_cast<void (*)(void*)>(dlsym(gtk, "gtk_widget_destroy"));
    auto events_pending = reinterpret_cast<gboolean (*)()>(dlsym(gtk, "gtk_events_pending"));
    auto main_iteration = reinterpret_cast<gboolean (*)()>(dlsym(gtk, "gtk_main_iteration"));
    auto g_free = reinterpret_cast<void (*)(void*)>(dlsym(gtk, "g_free"));
    if (!init_check || !dialog_new || !filter_new || !filter_set_name || !filter_add_pattern || !add_filter || !set_folder ||
        !set_local || !dialog_run || !get_filenames || !set_multiple || !slist_free || !destroy || !events_pending || !main_iteration || !g_free) {
        fprintf(stderr, "file picker (GTK): libgtk-3 lacks a function this helper uses\n");
        return 3;
    }
    if (!init_check(nullptr, nullptr)) {
        fprintf(stderr, "file picker (GTK): gtk_init_check failed (no display reachable)\n");
        return 3;
    }
    constexpr int kOpen = 0, kSelectFolder = 2, kAccept = -3, kCancel = -6;
    void* dlg = dialog_new(title.empty() ? (folder ? "Choose a folder" : "Choose a file") : title.c_str(), nullptr,
                           folder ? kSelectFolder : kOpen, "_Cancel", kCancel, folder ? "_Select" : "_Open", kAccept,
                           static_cast<const char*>(nullptr));
    if (!dlg) return 4;
    set_local(dlg, 1);
    if (multiple) set_multiple(dlg, 1);
    if (!folder)
        for (const Filter& f : filters) {
            void* gf = filter_new();
            filter_set_name(gf, f.name.c_str());
            for (const std::string& g : patterns(f)) filter_add_pattern(gf, g.c_str());
            add_filter(dlg, gf);
        }
    if (!dir.empty()) set_folder(dlg, dir.c_str());
    const int response = dialog_run(dlg);
    std::vector<std::string> chosen;
    if (response == kAccept) {
        struct GSList { void* data; GSList* next; };  // (GLib's public list node)
        GSList* list = static_cast<GSList*>(get_filenames(dlg));
        for (GSList* n = list; n; n = n->next)
            if (n->data) chosen.push_back(static_cast<const char*>(n->data)), g_free(n->data);
        if (list) slist_free(list);
    }
    destroy(dlg);
    while (events_pending()) main_iteration();  // (the dialog's window closed before this process ends)
    if (chosen.empty()) return 1;
    for (const std::string& c : chosen) printf("%s\n", c.c_str());
    fflush(stdout);
    return 0;
}

}  // namespace linux_picker
