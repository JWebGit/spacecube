// SpaceCube: checks of the bounded file reader and the Omarchy block file read (src/StateFile.cpp). BSD-3-Clause.
//   build/statefile-test        (make test)
#include "../src/StateFile.hpp"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <filesystem>
#include <fstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

using namespace SpaceCube::StateFile;

static int g_fail = 0, g_checks = 0;
#define CHECK(c, ...)                                                                                     \
    do {                                                                                                  \
        g_checks++;                                                                                       \
        if (!(c)) {                                                                                       \
            g_fail++;                                                                                     \
            std::printf("FAIL %s:%d %s | %s\n", __FILE__, __LINE__, #c, std::format(__VA_ARGS__).c_str()); \
        }                                                                                                 \
    } while (0)

static void put(const std::string& p, const std::string& s) {
    std::ofstream(p, std::ios::binary) << s;
}

int main() {
    char tmpl[] = "/tmp/spacecube-statefile-XXXXXX";
    const char* d = mkdtemp(tmpl);
    if (!d) {
        std::printf("mkdtemp failed\n");
        return 1;
    }
    const std::string D = d, F = D + "/workspaces";
    std::map<std::string, int> b;
    SStamp                     none, st, st2;

    // normal Omarchy file: a plugged monitor and the unplugged fallback line
    put(F, "0\tHDMI-A-2\tExample Monitor 0001\n1\t\tFALLBACK\n");
    auto r = load(F, none, st, b);
    CHECK(r == EResult::OK, "valid {}", name(r));
    CHECK(b.size() == 1 && b["HDMI-A-2"] == 0, "valid map size {}", b.size());
    put(F, "0\tDP-1\tA\n2\tHDMI-A-1\tB\n");
    r = load(F, none, st, b);
    CHECK(r == EResult::OK && b["DP-1"] == 0 && b["HDMI-A-1"] == 20, "two monitors {}", name(r));
    // same file again: not read
    r = load(F, st, st2, b);
    CHECK(r == EResult::UNCHANGED && st2 == st, "unchanged {}", name(r));
    // bad lines are skipped, good ones kept (block > 4 digits, letters, missing tabs, empty connector)
    put(F, "12345\tX\ta\nab\tY\tb\n3\tZ\n4\t\tq\n5\tOK\tz");
    r = load(F, none, st, b);
    CHECK(r == EResult::OK && b.size() == 1 && b["OK"] == 50, "skips bad lines, size {}", b.size());
    // empty file: ok, no bases
    put(F, "");
    r = load(F, none, st, b);
    CHECK(r == EResult::OK && b.empty(), "empty {}", name(r));
    // missing file
    r = load(D + "/nope", none, st, b);
    CHECK(r == EResult::MISSING && b.empty(), "missing {}", name(r));
    // no read permission: NO_ACCESS, no stamp (tried again), no bases (root reads anything: skipped there)
    if (geteuid() != 0) {
        put(D + "/locked", "0\tDP-1\tA\n");
        chmod((D + "/locked").c_str(), 0000);
        SStamp s;
        r = load(D + "/locked", none, s, b);
        CHECK(r == EResult::NO_ACCESS && b.empty() && s == SStamp{}, "no access {}", name(r));
        chmod((D + "/locked").c_str(), 0644);
        r = load(D + "/locked", none, s, b);
        CHECK(r == EResult::OK && b.size() == 1, "access restored {}", name(r));
    }
    // a missing file leaves no stamp
    {
        SStamp s;
        load(D + "/nope", none, s, b);
        CHECK(s == SStamp{}, "missing: no stamp");
    }
    // a symlink to a valid file is refused (O_NOFOLLOW)
    put(D + "/real", "0\tDP-1\tA\n");
    CHECK(symlink((D + "/real").c_str(), (D + "/link").c_str()) == 0, "symlink created");
    r = load(D + "/link", none, st, b);
    CHECK(r == EResult::NOT_REGULAR && b.empty(), "symlink {}", name(r));
    // a directory
    mkdir((D + "/dir").c_str(), 0700);
    r = load(D + "/dir", none, st, b);
    CHECK(r == EResult::NOT_REGULAR && b.empty(), "directory {}", name(r));
    // a FIFO with no writer: refused at once, never blocks
    CHECK(mkfifo((D + "/fifo").c_str(), 0600) == 0, "fifo created");
    r = load(D + "/fifo", none, st, b);
    CHECK(r == EResult::NOT_REGULAR && b.empty(), "fifo {}", name(r));
    // exactly the byte limit: read; one byte more: refused
    {
        std::string s = "0\tDP-1\tA\n";
        s += std::string(kMaxBytes - s.size(), '#');
        put(F, s);
        r = load(F, none, st, b);
        CHECK(r == EResult::OK && b.size() == 1, "at byte limit {}", name(r));
        put(F, s + "#");
        r = load(F, none, st, b);
        CHECK(r == EResult::TOO_BIG && b.empty(), "over byte limit {}", name(r));
    }
    // entry limit: kMaxEntries kept, one more refuses the whole file (safe fallback: no bases)
    {
        std::string s;
        for (size_t i = 0; i < kMaxEntries; ++i)
            s += std::format("{}\tM{}\tx\n", i, i);
        put(F, s);
        r = load(F, none, st, b);
        CHECK(r == EResult::OK && b.size() == kMaxEntries, "at entry limit {} {}", name(r), b.size());
        put(F, s + std::format("{}\tM{}\tx\n", kMaxEntries, kMaxEntries));
        r = load(F, none, st, b);
        CHECK(r == EResult::TOO_MANY && b.empty(), "over entry limit {}", name(r));
    }
    // fallback after a refusal: a good file afterwards is read again
    put(F, "1\tDP-2\tA\n");
    r = load(F, none, st, b);
    CHECK(r == EResult::OK && b["DP-2"] == 10, "recovers {}", name(r));

    // the shared bounded reader (also used for the theme's colors.toml, with symlinks followed)
    {
        std::string out;
        SStamp      s;
        auto        rr = readBounded(D + "/link", kMaxBytes, true, out, s);
        CHECK(rr == EResult::OK && out == "0\tDP-1\tA\n" && !(s == SStamp{}), "follow: reads through a symlink {}", name(rr));
        rr = readBounded(D + "/link", kMaxBytes, false, out, s);
        CHECK(rr == EResult::NOT_REGULAR && out.empty(), "no follow: symlink refused {}", name(rr));
        // a FIFO with no writer: refused at once (O_NONBLOCK open, fstat), never waited on
        const auto t0 = std::chrono::steady_clock::now();
        rr            = readBounded(D + "/fifo", kMaxBytes, true, out, s);
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        CHECK(rr == EResult::NOT_REGULAR && out.empty() && ms < 500, "fifo refused {} in {} ms", name(rr), ms);
        // size limit with symlinks followed: exactly 64 KiB is read, one byte more is refused
        put(D + "/big", std::string(kMaxBytes, 'x'));
        rr = readBounded(D + "/big", kMaxBytes, true, out, s);
        CHECK(rr == EResult::OK && out.size() == kMaxBytes, "follow: 64 KiB read {} {}", name(rr), out.size());
        put(D + "/big", std::string(kMaxBytes + 1, 'x'));
        rr = readBounded(D + "/big", kMaxBytes, true, out, s);
        CHECK(rr == EResult::TOO_BIG && out.empty(), "follow: over 64 KiB refused {}", name(rr));
        // a read that fails (a regular file whose read gives EIO): READ_ERROR, no stamp, so it is tried again
        rr = readBounded("/proc/self/mem", kMaxBytes, true, out, s);
        CHECK(rr == EResult::READ_ERROR && out.empty() && s == SStamp{}, "read error: no stamp {}", name(rr));
    }
    // XDG directories: only an absolute value counts (XDG Base Directory spec)
    {
        const char* hm = std::getenv("HOME");
        const std::string fb = std::string{hm ? hm : ""} + "/.local/state";
        unsetenv("XDG_STATE_HOME");
        CHECK(xdgDir("XDG_STATE_HOME", "/.local/state") == fb, "xdg unset");
        setenv("XDG_STATE_HOME", "", 1);
        CHECK(xdgDir("XDG_STATE_HOME", "/.local/state") == fb, "xdg empty");
        setenv("XDG_STATE_HOME", "relative/dir", 1);
        CHECK(xdgDir("XDG_STATE_HOME", "/.local/state") == fb, "xdg relative ignored");
        setenv("XDG_STATE_HOME", "/abs/state", 1);
        CHECK(xdgDir("XDG_STATE_HOME", "/.local/state") == "/abs/state", "xdg absolute");
        unsetenv("XDG_STATE_HOME");
    }
    // no descriptor leaks: 2000 loads of every kind (the FIFO from above is still there, so its open is tested every time)
    for (int i = 0; i < 400; ++i) {
        SStamp s;
        load(F, none, s, b), load(D + "/fifo", none, s, b), load(D + "/link", none, s, b), load(D + "/dir", none, s, b), load(D + "/nope", none, s, b);
    }
    {
        const int fd = dup(0);
        CHECK(fd >= 0 && fd < 16, "fd after 2000 loads {}", fd);
        if (fd >= 0)
            close(fd);
    }
    unlink((D + "/fifo").c_str());
    std::error_code ec;
    std::filesystem::remove_all(D, ec);
    CHECK(!ec, "temp folder removed: {}", ec.message());
    std::printf("statefile-test: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
