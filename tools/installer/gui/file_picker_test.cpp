// The installer's Linux file picker without its window (tools/installer/gui/test_file_picker_portal.py runs it against
// a fake portal on a private session bus):
//   file_picker_test                       the file:// URI decoding checks
//   file_picker_test pick file|files|folder DIR [N]  N picks (default 1) (linux_picker::pick, WWHD_FILE_PICKER's order), printed as
//                                          "RESULT status|method|path|error" and the log lines before it
//   file_picker_test --pick-file-gtk ...   the GTK helper process (as the installer runs it)
#include "file_uri.h"
#include "linux_file_picker.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

static int failures = 0;
static void check(bool ok, const char* what) {
    if (!ok) ++failures, fprintf(stderr, "FAILED: %s\n", what);
}

static int uri_checks() {
    using file_uri::to_path;
    check(to_path("file:///home/deck/Games/game.wud") == "/home/deck/Games/game.wud", "plain path");
    check(to_path("file:///home/deck/My%20Games/Wind%20Waker.wud") == "/home/deck/My Games/Wind Waker.wud", "spaces");
    check(to_path("file:///tmp/%E3%82%BC%E3%83%AB%E3%83%80.wux") == "/tmp/\xE3\x82\xBC\xE3\x83\xAB\xE3\x83\x80.wux", "Unicode");
    check(to_path("file:///tmp/a%23b%25c%26d.wud") == "/tmp/a#b%c&d.wud", "special characters");
    check(to_path("file://localhost/tmp/x.wud") == "/tmp/x.wud", "localhost host");
    check(to_path("file://otherhost/tmp/x.wud").empty(), "a remote host refused");
    check(to_path("http://example.com/x.wud").empty(), "not a file URI");
    check(to_path("file:///tmp/bad%2").empty() && to_path("file:///tmp/bad%zz").empty(), "broken escapes refused");
    check(to_path("file:///tmp/nul%00x").empty(), "an escaped NUL refused");
    printf(failures ? "uri checks: %d failed\n" : "uri checks: all passed\n", failures);
    return failures ? 1 : 0;
}

int main(int argc, char** argv) {
    if (argc > 1 && !strcmp(argv[1], "--pick-file-gtk")) return linux_picker::gtk_helper_main(argc, argv);
    if (argc < 2) return uri_checks();
    if (!strcmp(argv[1], "pick") && argc >= 4) {
        linux_picker::Request r;
        r.folder = !strcmp(argv[2], "folder");
        r.multiple = !strcmp(argv[2], "files");  // ("files": several at once)
        r.title = "file_picker_test";
        r.initial_dir = argv[3];
        if (!r.folder) r.filters = {{"Wii U game (.wux, .wud, .wua)", {"wux", "wud", "wua"}}, {"All files", {"*"}}};
        const int times = argc >= 5 ? atoi(argv[4]) : 1;  // (reopening: several picks in one process)
        printf("ENV %s\n", linux_picker::describe_environment().c_str());
        for (int i = 0; i < times; ++i) {
            const linux_picker::Result res =
                linux_picker::pick(r, [](const std::string& l) { printf("LOG %s\n", l.c_str()), fflush(stdout); });
            printf("RESULT %s|%s|%s|%s\n", linux_picker::status_name(res.status), res.method.c_str(), res.path.c_str(),
                   res.error.c_str());
            for (const std::string& p : res.paths) printf("PATH %s\n", p.c_str());
            fflush(stdout);
        }
        return 0;
    }
    fprintf(stderr, "usage: file_picker_test [pick file|folder DIR]\n");
    return 2;
}
