// SpaceCube lifecycle + status text (Status.hpp). BSD-3-Clause.
#include "Status.hpp"
#include "Common.hpp"
#include "Config.hpp"
#include "Cube.hpp"
#include "Glue.hpp"
#include "Render.hpp"
#include <hyprland/src/event/EventBus.hpp>
#include <hyprland/src/output/Monitor.hpp>
#include <format>

using namespace SpaceCube;

namespace {
    std::string         g_inert;
    CHyprSignalListener g_lMonRemoved, g_lMonDestroy;

    void onMonitorGone(PHLMONITOR m) {
        // WHY both events: removed comes when the output is unplugged, destroyMon when the object dies; either
        // may be the only one (headless outputs). WHY free the face cache too: else the GL textures of a removed monitor
        // would stay for ever.
        // WHY this order in one listener: the engine lands first (its rest
        // write would create a cube for the monitor), then the cube and its face cache go
        Glue::forget(m);
        removeCube(m);
        Draw::forgetMonitor(m);
    }
}

namespace SpaceCube::Status {
    // Hook drawing first. Then watch monitors vanish.
    bool init() {
        if (!Draw::init()) {
            logErr("rendering hook missing: the cube will not be drawn");
            Draw::exit();
            return false;
        }
        g_lMonRemoved = Event::bus()->m_events.monitor.removed.listen([](PHLMONITOR m) { onMonitorGone(m); });
        g_lMonDestroy = Event::bus()->m_events.monitor.destroyMon.listen([](PHLMONITOR m) { onMonitorGone(m); });
        return true;
    }

    // a required hook was missing. The plugin stays loaded so hyprctl spacecube can say why; the cube is off.
    void setInert(const std::string& why) {
        g_inert = why;
        logErr("inert: {}", why);
    }

    void exit() {
        g_lMonRemoved.reset();
        g_lMonDestroy.reset();
        Draw::exit();
        // WHY no landing on unload: with the hooks gone Hyprland draws normally at once
        cubes().clear();
    }


    // hyprctl spacecube: the version, and why the cube is off if a required hook was missing.
    std::string text(bool json) {
        if (!g_inert.empty())
            return json ? std::format(R"({{"version":"{}","inert":"{}"}})", VERSION, g_inert) : std::format("spacecube {} INERT: {} - cube off.\n", VERSION, g_inert);
        return json ? std::format(R"({{"version":"{}"}})", VERSION) : std::format("spacecube {}\n", VERSION);
    }
}
