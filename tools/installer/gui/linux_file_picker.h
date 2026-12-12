// The installer's file and folder picker on Linux (setup_gui.cpp choose_file / choose_folder; docs in
// tools/installer/README.md, "Choosing files on Linux").
//
// Why not SDL's: SDL 3.4.18's Linux dialog (src/dialog/unix) is a portal client that listens for the portal's Response
// only after OpenFile has returned (its own TODO), so an answer sent at once is lost and the callback never comes; it
// takes response 2 (the backend failed) for a cancel; and once a portal service is found it never tries anything else.
// On Niri with xdg-desktop-portal-gnome but no Nautilus, and on SteamOS's Gaming Mode (no FileChooser backend), the
// button did nothing (a tester, 2026-12-09).
//
// In order, each tried only when the one before is unavailable or failed (never after a choice or a cancel):
//   1. the XDG Desktop Portal (org.freedesktop.portal.FileChooser OpenFile) over the session bus: whichever backend the
//      desktop configured (GNOME, KDE, GTK, wlroots...), with the window's parent handle, filters, the first folder;
//      subscribed to its Response before the call, so no answer is missed; 0 chosen, 1 cancelled, 2 failed
//   2. GTK 3's own file chooser (not its portal one), in a helper process of this program (--pick-file-gtk), so GTK's
//      main loop never meets SDL's
//   3. zenity, 4. kdialog
// libdbus and GTK are loaded at run time (dlopen): nothing new to install, nothing linked. WWHD_FILE_PICKER (a comma
// list of portal, gtk, zenity, kdialog) chooses the order, for tests and for players whose portal misbehaves.
#pragma once
#include <functional>
#include <string>
#include <vector>

namespace linux_picker {

struct Filter {
    std::string name;
    std::vector<std::string> extensions;  // "wud": matched as *.wud and *.WUD; "*": everything
};
struct Request {
    std::string title;
    bool folder = false;
    bool multiple = false;      // several files (or folders) at once, where the picker can
    std::vector<Filter> filters;
    std::string initial_dir;    // where it opens ("": the picker's own choice)
    std::string parent_window;  // the portal's parent: "wayland:<export handle>", "x11:<hex id>" or ""
    std::string self_exe;       // this program, for the GTK helper ("": /proc/self/exe)
    std::function<bool()> abandoned;  // true once a newer request replaced this one: it stops waiting and closes
};
enum class Status { Ok, Cancelled, Unavailable, Failed };
struct Result {
    Status status = Status::Failed;
    std::string path;    // the chosen file or folder (Ok; with multiple, the first)
    std::vector<std::string> paths;  // every one chosen (Ok)
    std::string method;  // "portal", "gtk", "zenity", "kdialog"
    std::string error;   // why it was unavailable or failed (or, from pick, why every method did)
};
using Log = std::function<void(const std::string&)>;

const char* status_name(Status s);
// the session as the picker sees it (desktop, display server, bus, sandbox, Steam), for the log
std::string describe_environment();
// every method in order (WWHD_FILE_PICKER or the default), until one chooses or is cancelled. Blocking: call it from a
// worker thread
Result pick(const Request& r, const Log& log);
// one method alone
Result pick_portal(const Request& r, const Log& log);
Result pick_gtk(const Request& r, const Log& log);
Result pick_zenity(const Request& r, const Log& log);
Result pick_kdialog(const Request& r, const Log& log);
// the helper process: argv[1] "--pick-file-gtk", then folder=0|1, multiple=0|1, title=..., dir=..., filter=Name|ext;ext ...
// The paths on stdout, one a line; exit 0 chosen, 1 cancelled, 3 GTK not usable (no libgtk-3, no display), 4 failed
int gtk_helper_main(int argc, char** argv);

}  // namespace linux_picker
