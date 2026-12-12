// The Linux file picker (linux_file_picker.h) for SDL programs other than the installer: the VR launcher's Extract
// game tab and the game's own settings overlay (F1). The installer keeps its own glue (setup_gui.cpp linux_pick);
// this is the same pattern made shareable:
// - the pick runs on a detached worker thread (linux_picker::pick blocks), so the window keeps drawing while it is open
// - its answer goes into a Pending box that only the worker and its owner hold (shared_ptr): a pick still open when a
//   newer one starts, or when the program closes, is abandoned (its portal request closed) and writes nothing else
// - the owner polls take() once a frame on its own thread
// Why not SDL's own dialog there: see linux_file_picker.h (SDL 3.4.18 loses the portal's answer, takes a failure for a
// cancel and never falls back; on Niri and SteamOS the Browse buttons did nothing).
#pragma once
#include "linux_file_picker.h"

#include <SDL3/SDL.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>

namespace linux_picker {

struct Pending {
    std::mutex mu;
    bool done = false;
    Result result;
    std::atomic<bool> abandoned{false};
};

// SDL's filters ("wud;wux;wua", "*") as the picker's (lower case, each extension once)
void add_sdl_filters(Request& rq, const SDL_DialogFileFilter* filters, int count);
// the portal's parent window: Wayland's exported toplevel, else the X11 window ("" with no window)
void set_parent(Request& rq, SDL_Window* window);
// the pick begun on a worker thread; rq.abandoned is wired to the box (any one given is replaced). The log is called
// on the worker
std::shared_ptr<Pending> start(Request rq, Log log);
// a finished pick's result (false while it is still open, or when p is empty); the owner lets p go after it
bool take(const std::shared_ptr<Pending>& p, Result& out);
// a pick still open stops waiting (its portal dialog closed), and p is let go
void abandon(std::shared_ptr<Pending>& p);

}  // namespace linux_picker
