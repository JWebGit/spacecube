// SpaceCube: checks of the swipe gate and the absolute pointer track (src/InputGates.hpp). BSD-3-Clause.
//   build/input-test        (make test)
#include "../src/InputGates.hpp"
#include <cstdio>
#include <format>

using namespace SpaceCube::Gates;
static int g_fail = 0, g_checks = 0;
#define CHECK(c, ...)                                                                                     \
    do {                                                                                                  \
        g_checks++;                                                                                       \
        if (!(c)) {                                                                                       \
            g_fail++;                                                                                     \
            std::printf("FAIL %s:%d %s | %s\n", __FILE__, __LINE__, #c, std::format(__VA_ARGS__).c_str()); \
        }                                                                                                 \
    } while (0)

int main() {
    { // swipe begun under an open cube: begin, every update and the end are the cube's
        SGestureGate g;
        CHECK(g.begin(true), "begin cancelled");
        CHECK(g.update() && g.update(), "updates cancelled");
        CHECK(g.end(), "end cancelled");
        CHECK(!g.swallowing, "next swipe fresh");
    }
    { // swipe begun with the cube closed passes whole, also if the cube opens meanwhile
        SGestureGate g;
        CHECK(!g.begin(false), "begin passes");
        CHECK(!g.update(), "update passes");
        CHECK(!g.end(), "end passes");
    }
    { // a cancelled swipe does not leak into the next one
        SGestureGate g;
        g.begin(true), g.update(), g.end();
        CHECK(!g.begin(false) && !g.update() && !g.end(), "no leak");
    }
    { // end without begin (plugin loaded mid-swipe): passes
        SGestureGate g;
        CHECK(!g.end(), "lone end passes");
    }
    int dev1 = 0, dev2 = 0;
    { // first event: no jump; then plain deltas
        SAbsTrack t;
        auto [a, b] = t.step(1000, 500, &dev1, 1);
        CHECK(a == 0 && b == 0, "first {} {}", a, b);
        auto [c, d] = t.step(1010, 495, &dev1, 1);
        CHECK(c == 10 && d == -5, "delta {} {}", c, d);
        auto [e, f] = t.step(1010, 495, &dev1, 1);
        CHECK(e == 0 && f == 0, "still {} {}", e, f);
    }
    { // a new phase (press / release / open / land) restarts without a jump
        SAbsTrack t;
        t.step(0, 0, &dev1, 1);
        auto [a, b] = t.step(1900, 1000, &dev1, 2);
        CHECK(a == 0 && b == 0, "phase change {} {}", a, b);
        auto [c, d] = t.step(1890, 1000, &dev1, 2);
        CHECK(c == -10 && d == 0, "after phase {} {}", c, d);
    }
    { // another device restarts without a jump
        SAbsTrack t;
        t.step(0, 0, &dev1, 1);
        auto [a, b] = t.step(500, 500, &dev2, 1);
        CHECK(a == 0 && b == 0, "device change {} {}", a, b);
    }
    { // reset
        SAbsTrack t;
        t.step(0, 0, &dev1, 1);
        t.reset();
        auto [a, b] = t.step(300, 300, &dev1, 1);
        CHECK(a == 0 && b == 0, "reset {} {}", a, b);
    }
    { // pinch: the same gate pattern, its own instance; a swipe and a pinch do not share state
        SGestureGate swipe, pinch;
        CHECK(pinch.begin(true) && pinch.update(), "pinch begun in the cube: cancelled");
        CHECK(!swipe.begin(false) && !swipe.update() && !swipe.end(), "swipe unaffected");
        CHECK(pinch.end() && !pinch.swallowing, "pinch end cancelled, fresh after");
        CHECK(!pinch.begin(false) && !pinch.update() && !pinch.end(), "pinch begun closed passes whole");
    }
    { // an axis left out uses the last position, never a stale one after reset
        SAbsTrack t;
        auto [a, b] = t.lastOr(7, 8);
        CHECK(a == 7 && b == 8, "no track: fallback {} {}", a, b);
        t.step(100, 200, &dev1, 1);
        auto [c, d] = t.lastOr(7, 8);
        CHECK(c == 100 && d == 200, "track: last {} {}", c, d);
        t.reset();
        auto [e, f] = t.lastOr(7, 8);
        CHECK(e == 7 && f == 8, "after reset: fallback {} {}", e, f);
    }
    std::printf("input-test: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
