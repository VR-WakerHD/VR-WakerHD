#!/usr/bin/env python3
"""The installer's Linux file picker (linux_file_picker.cpp) against a fake XDG Desktop Portal, each case on its own
private session bus (dbus-run-session): nothing of the desktop's own portal is used or changed.

  test_file_picker_portal.py BUILD/file_picker_test

Cases (the failures seen on Niri and SteamOS, made on any machine):
  immediate     the portal answers before OpenFile returns (SDL 3.4.18 lost this answer: its button did nothing);
                the URI has spaces and Unicode; the request's filters, both cases of each extension, the first folder
  delayed       the answer 1.5 s later (a person choosing)
  cancel        response 1: cancelled, and no other picker opened after it
  failed        response 2 (xdg-desktop-portal-gnome without Nautilus): the next picker, not a silent cancel
  no_portal     no portal service: the next picker
  folder        a folder: "directory" asked for, no filters
  reopen        three picks in a row in one process
  nothing       no portal, GTK not usable, no zenity or kdialog: a failure with every reason, never silence
Needs dbus-run-session and dbus-python with GLib (python-dbus, python-gobject).
"""
import json
import os
import shutil
import subprocess
import sys
import tempfile
import threading
import urllib.parse

PORTAL = "org.freedesktop.portal.Desktop"
PATH = "/org/freedesktop/portal/desktop"
CHOOSER = "org.freedesktop.portal.FileChooser"
REQUEST = "org.freedesktop.portal.Request"
CHOSEN_FILE = "/tmp/My Games/ゼルダ Wind Waker #1.wud"
CHOSEN_URI = "file:///tmp/My%20Games/%E3%82%BC%E3%83%AB%E3%83%80%20Wind%20Waker%20%231.wud"
ZENITY_FILE = "/tmp/chosen by zenity.wux"
BUS_CONFIG = """<!DOCTYPE busconfig PUBLIC "-//freedesktop//DTD D-Bus Bus Configuration 1.0//EN"
 "http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd">
<busconfig>
  <type>session</type>
  <listen>unix:tmpdir=/tmp</listen>
  <auth>EXTERNAL</auth>
  <policy context="default">
    <allow send_destination="*" eavesdrop="true"/>
    <allow eavesdrop="true"/>
    <allow own="*"/>
  </policy>
</busconfig>
"""


def inner(case, exe, work):
    """inside dbus-run-session: the fake portal (unless the case has none), then the picker"""
    import dbus
    import dbus.service
    from dbus.mainloop.glib import DBusGMainLoop
    from gi.repository import GLib

    keep = []  # (the name and the objects live as long as the case: dropped, the name was released at once)
    installer_game = os.path.join(work, "My Games", "ゼルダ Wind Waker #1.wud")
    installer_uri = "file://" + urllib.parse.quote(installer_game)
    DBusGMainLoop(set_as_default=True)
    bus = dbus.SessionBus()
    loop = GLib.MainLoop()
    record = os.path.join(work, "openfile.json")

    class Request(dbus.service.Object):
        @dbus.service.signal(REQUEST, signature="ua{sv}")
        def Response(self, code, results):
            pass

        @dbus.service.method(REQUEST)
        def Close(self):
            pass

    class Portal(dbus.service.Object):
        @dbus.service.method("org.freedesktop.DBus.Properties", in_signature="ss", out_signature="v")
        def Get(self, iface, prop):
            if iface == CHOOSER and prop == "version":
                return dbus.UInt32(4)
            raise dbus.exceptions.DBusException("no such property", name="org.freedesktop.DBus.Error.UnknownProperty")

        @dbus.service.method(CHOOSER, in_signature="ssa{sv}", out_signature="o", sender_keyword="sender")
        def OpenFile(self, parent, title, options, sender):
            token = str(options.get("handle_token", "t"))
            path = "%s/request/%s/%s" % (PATH, sender[1:].replace(".", "_"), token)
            seen = {"title": str(title), "token": token, "path": path,
                    "directory": bool(options.get("directory", False)),
                    "multiple": bool(options.get("multiple", False)),
                    "filters": [[str(n), [str(g) for _, g in pats]] for n, pats in options.get("filters", [])],
                    "current_folder": bytes(options.get("current_folder", b"")).decode("utf-8", "replace")}
            with open(record, "a") as f:
                f.write(json.dumps(seen) + "\n")
            req = Request(bus, path)
            keep.append(req)
            uris = ["file:///tmp/a%20folder"] if seen["directory"] else [CHOSEN_URI]
            if seen["multiple"]:
                uris.append("file:///tmp/second%20%C3%A9.wux")
            code = {"cancel": 1, "failed": 2}.get(case, 0)
            delay = 1500 if case == "delayed" else 0
            if case == "installer":  # the window's own test: the first pick cancelled, the next answered 3 s later
                calls.append(path)
                code, delay = (1, 0) if len(calls) == 1 else (0, 3000)
                uris = [installer_uri]
            results = dbus.Dictionary({"uris": dbus.Array(uris, signature="s")} if code == 0 else {}, signature="sv")
            if delay:
                GLib.timeout_add(delay, lambda: (req.Response(dbus.UInt32(code), results), False)[1])
            else:  # before the method's reply: the race SDL lost
                req.Response(dbus.UInt32(code), results)
            return dbus.ObjectPath(path)

    calls = []
    if case not in ("no_portal", "nothing"):
        keep.append(dbus.service.BusName(PORTAL, bus, do_not_queue=True))
        keep.append(Portal(bus, PATH))

    out = {}

    def run():
        kind = {"folder": "folder", "multiple": "files"}.get(case, "file")
        args = [exe, "pick", kind, "/tmp/start here", "3" if case == "reopen" else "1"]
        env = dict(os.environ)
        if case == "installer":
            args = installer_args
            env["SDL_VIDEO_DRIVER"] = "offscreen"
        env.pop("DISPLAY", None)  # GTK not usable: the GTK step must report it and step aside
        env.pop("WAYLAND_DISPLAY", None)
        env["WWHD_FILE_PICKER"] = "portal,gtk,zenity,kdialog"
        if case != "installer":
            env["PATH"] = os.path.join(work, "bin") + ("" if case == "nothing" else ":" + os.path.join(work, "zbin"))
        try:
            p = subprocess.run(args, capture_output=True, text=True, env=env, timeout=120 if case == "installer" else 30)
            out["stdout"], out["stderr"], out["code"] = p.stdout, p.stderr, p.returncode
        except subprocess.TimeoutExpired as e:  # (the picker never answered: reported, not hung)
            so = e.stdout or ""
            out["stdout"] = so.decode("utf-8", "replace") if isinstance(so, bytes) else so
            out["stderr"], out["code"] = "TIMEOUT after 30 s", -1
        except Exception as e:  # noqa: BLE001
            out["stdout"], out["stderr"], out["code"] = "", "harness error: %r" % e, -1
        finally:
            GLib.idle_add(loop.quit)

    installer_args = []
    if case == "installer":
        os.makedirs(os.path.dirname(installer_game), exist_ok=True)
        open(installer_game, "wb").close()
        script = os.path.join(work, "script.json")
        with open(script, "w") as f:
            json.dump([{"screen": "welcome", "click": "Continue"},
                       {"screen": "source", "click": "Choose game file..."},  # cancelled by the portal
                       {"screen": "source"},
                       {"screen": "source", "click": "Choose game file..."},  # reopened: answered 3 s later
                       {"screen": "source", "source_chosen": True, "click": "Next"},
                       {"screen": "keys"}], f)
        installer_args = [exe, "--data-dir", os.path.join(work, "data"), "--automate", script]
    threading.Thread(target=run, daemon=True).start()
    loop.run()
    with open(os.path.join(work, "result.json"), "w") as f:
        json.dump(out, f)


def results_of(stdout):
    return [line[len("RESULT "):].split("|") for line in stdout.splitlines() if line.startswith("RESULT ")]


def main():
    if len(sys.argv) > 1 and sys.argv[1] == "--inner":
        inner(sys.argv[2], sys.argv[3], sys.argv[4])
        return 0
    exe = os.path.abspath(sys.argv[1])
    # --installer SETUP RELEASE_DIR: also the real installer window (offscreen), its setup files from RELEASE_DIR
    setup_exe = release = None
    if "--installer" in sys.argv:
        i = sys.argv.index("--installer")
        setup_exe, release = os.path.abspath(sys.argv[i + 1]), os.path.abspath(sys.argv[i + 2])
        os.environ["WWHD_SETUP_PKG"] = release + "/"
    if not shutil.which("dbus-run-session"):
        print("SKIP: no dbus-run-session")
        return 0
    fails = 0
    cases = ["immediate", "delayed", "cancel", "failed", "no_portal", "folder", "multiple", "reopen", "nothing"]
    if setup_exe:
        cases.append("installer")
    for case in cases:
        with tempfile.TemporaryDirectory() as work:
            os.makedirs(os.path.join(work, "bin"))
            zbin = os.path.join(work, "zbin")
            os.makedirs(zbin)
            with open(os.path.join(zbin, "zenity"), "w") as f:  # a stand-in zenity: records it ran, "chooses"
                f.write("#!/bin/sh\necho \"$@\" > \"%s/zenity.args\"\necho '%s'\n" % (work, ZENITY_FILE))
            os.chmod(os.path.join(zbin, "zenity"), 0o755)
            for tool in ("sh", "echo"):  # (the stand-in's own needs on the bare PATH)
                os.symlink(shutil.which(tool), os.path.join(work, "bin", tool))
            # a bus with no service directories: nothing is started on it by activation (the desktop's real portal
            # would take the fake's place, and could open a real dialog)
            conf = os.path.join(work, "bus.conf")
            with open(conf, "w") as f:
                f.write(BUS_CONFIG)
            subprocess.run(["dbus-run-session", "--config-file=" + conf, "--", sys.executable, os.path.abspath(__file__), "--inner", case,
                            setup_exe if case == "installer" else exe, work],
                           timeout=60, check=False)
            res = json.load(open(os.path.join(work, "result.json")))
            got = results_of(res.get("stdout", ""))
            rec = [json.loads(l) for l in open(os.path.join(work, "openfile.json"))] if os.path.exists(
                os.path.join(work, "openfile.json")) else []
            zenity_ran = os.path.exists(os.path.join(work, "zenity.args"))
            problems = []

            def expect(cond, what):
                if not cond:
                    problems.append(what)

            first = got[0] if got else ["(none)", "", "", ""]
            if case in ("immediate", "delayed"):
                expect(first[:3] == ["chosen", "portal", CHOSEN_FILE], "the portal's choice, decoded")
                expect(rec and rec[0]["path"].endswith("/" + rec[0]["token"]), "the request at the expected path")
                flt = rec[0]["filters"] if rec else []
                expect(flt and "*.wud" in flt[0][1] and "*.WUD" in flt[0][1], "both cases of each extension")
                expect(rec and rec[0]["current_folder"] == "/tmp/start here\0", "the first folder")
                expect(not zenity_ran, "nothing else opened")
            elif case == "cancel":
                expect(first[:2] == ["cancelled", "portal"], "a cancel")
                expect(not zenity_ran, "no other picker after a cancel")
            elif case in ("failed", "no_portal"):
                expect(first[:3] == ["chosen", "zenity", ZENITY_FILE], "the fallback's choice")
                expect(zenity_ran, "zenity was run")
                expect("gtk: unavailable" in res.get("stdout", ""), "GTK reported unusable, then passed over")
                if case == "failed":
                    expect("response 2" in res.get("stdout", ""), "response 2 logged as a failure")
            elif case == "folder":
                expect(first[:3] == ["chosen", "portal", "/tmp/a folder"], "the folder")
                expect(rec and rec[0]["directory"] and not rec[0]["filters"], "directory asked, no filters")
            elif case == "multiple":
                paths = [l[5:] for l in res.get("stdout", "").splitlines() if l.startswith("PATH ")]
                expect(first[:2] == ["chosen", "portal"] and paths == [CHOSEN_FILE, "/tmp/second é.wux"], "both files")
                expect(rec and rec[0]["multiple"], "multiple asked for")
            elif case == "installer":
                log = res.get("stdout", "") + res.get("stderr", "")
                chosen = [l for l in log.splitlines() if "automation: the game was chosen after" in l]
                expect(res.get("code") == 0, "the window's script ran to its end (the keys page reached)")
                expect(len(rec) == 2, "two picks: the cancelled one, then the reopened one")
                expect("response 1 (cancelled)" in log and "response 0 (chosen)" in log, "the cancel, then the choice")
                expect(chosen and "ゼルダ Wind Waker #1.wud" in chosen[0], "the Unicode path with spaces given to the window")
                frames = int(chosen[0].split("after ")[1].split(" ")[0]) if chosen else 0
                expect(frames >= 10, "the window kept drawing while the picker was open (%d frames)" % frames)
                first = ["chosen" if chosen else "none", "window", chosen[0].split(": ", 1)[-1] if chosen else "", ""]
            elif case == "reopen":
                expect(len(got) == 3 and all(g[:3] == ["chosen", "portal", CHOSEN_FILE] for g in got), "three picks")
                expect(len({r["token"] for r in rec}) == 3, "a new request each time")
            elif case == "nothing":
                expect(first[0] == "failed" and "portal:" in first[3] and "zenity: not installed" in first[3]
                       and "kdialog: not installed" in first[3], "a failure naming every reason")
            status = "ok" if not problems else "FAILED: " + "; ".join(problems)
            print("%-10s %s   -> %s" % (case, status, "|".join(first)))
            if problems:
                fails += 1
                print(res.get("stdout", ""), res.get("stderr", ""))
    print("portal cases: %s" % ("all passed" if not fails else "%d failed" % fails))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
