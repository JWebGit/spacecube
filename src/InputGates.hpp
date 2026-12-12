// SpaceCube: two small input rules without Hyprland types, so unit/input-test.cpp checks them on their own. BSD-3-Clause.
#pragma once
#include <cstdint>
#include <utility>

namespace SpaceCube::Gates {
    // Touchpad gestures (3 / 4 finger swipes, pinches; one gate each) under an open cube. WHY the whole swipe and not only its begin: Hyprland 0.57.2's
    // CTrackpadGestures picks the gesture lazily in gestureUpdate (TrackpadGestures.cpp: the first update with more than
    // 5 px of motion starts a matching gesture), so a dropped begin alone still let the next updates start the menu /
    // fullscreen gesture, from the previous swipe's leftover delta. The rule: a gesture that BEGINS while the cube is
    // shown under the pointer is the cube's (nothing, as every other input there) from begin to end; a gesture that began
    // while the cube was closed keeps all its updates and its end, so it finishes cleanly even if it opened the cube.
    struct SGestureGate {
        bool swallowing = false;
        bool begin(bool blockNow) { // true: cancel this begin
            swallowing = blockNow;
            return swallowing;
        }
        bool update() const { // true: cancel this update
            return swallowing;
        }
        bool end() { // true: cancel this end; the next swipe starts fresh
            return std::exchange(swallowing, false);
        }
    };

    // Absolute pointers (VM / remote absolute pointers): the motion between two absolute positions of the SAME
    // device in the SAME input phase (capture state, open cubes, keyboard rule). The first event of a new device or a
    // new phase (a press, a release, a cube opening or landing) only sets the start, so it never makes a jump.
    struct SAbsTrack {
        bool        valid = false;
        double      x = 0, y = 0;
        const void* dev   = nullptr;
        uint64_t    phase = 0;
        std::pair<double, double> step(double nx, double ny, const void* d, uint64_t ph) {
            if (!valid || d != dev || ph != phase) {
                valid = true, dev = d, phase = ph, x = nx, y = ny;
                return {0.0, 0.0};
            }
            const std::pair<double, double> r{nx - x, ny - y};
            x = nx, y = ny;
            return r;
        }
        void reset() {
            valid = false;
        }
        // for an axis an event leaves out: the last position, or the fallback (the pointer) when there is none
        std::pair<double, double> lastOr(double fx, double fy) const {
            return valid ? std::pair<double, double>{x, y} : std::pair<double, double>{fx, fy};
        }
    };
}
