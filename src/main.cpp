// SpaceCube - a desktop-cube workspace switcher for Hyprland. BSD-3-Clause, (c) 2026 Jakob Widmann.
#include "Common.hpp"
#include "Config.hpp"
#include "Glue.hpp"
#include "Input.hpp"
#include "PageNumber.hpp"
#include "Render.hpp"
#include "Status.hpp"
#include <hyprland/src/event/EventBus.hpp>
#include <hyprland/src/version.h>
#include <hyprland/src/plugins/PluginSystem.hpp>
#include <stdexcept>

using namespace SpaceCube;

namespace {
    CHyprSignalListener g_lReloaded, g_lPreReload;
    SP<IPC::Socket1::SCommand> g_ctl;
    bool                g_running = false; // set while this copy is initialised
}

// Hyprland refuses the plugin if this string does not match the running compositor's API.
APICALL EXPORT std::string PLUGIN_API_VERSION() {
    return HYPRLAND_API_VERSION;
}

APICALL EXPORT PLUGIN_DESCRIPTION_INFO PLUGIN_INIT(HANDLE handle) {
    // loading the same file again while it runs hands us the same handle and the same globals: re-running
    // init would clobber the live hooks (and crash on the next frame), so refuse before touching anything
    if (g_running)
        throw std::runtime_error("[spacecube] this file is already loaded");
    PHANDLE = handle;

    // refuse to run inside a Hyprland we were not built against (ABI of internal classes differs)
    const std::string HASH = __hyprland_api_get_hash(), CLIENT = __hyprland_api_get_client_hash();
    if (HASH != CLIENT) {
        HyprlandAPI::addNotification(PHANDLE, "[spacecube] built for a different Hyprland version - not loaded. Rebuild with hyprpm.", CHyprColor{1.0, 0.3, 0.3, 1.0},
                                     8000);
        throw std::runtime_error("[spacecube] version mismatch");
    }

    // WHY refuse a second copy (another spacecube-N.so): it would fight the first over hooks and events,
    // and the later unload of one could leave Hyprland with dangling handlers.
    for (auto* p : g_pPluginSystem->getAllPlugins()) {
        if (!p || p->m_handle == handle || p->m_name != "spacecube")
            continue;
        const std::string why = "already loaded (" + p->m_path + ") - unload it first.";
        HyprlandAPI::addNotification(PHANDLE, "[spacecube] " + why, CHyprColor{1.0, 0.3, 0.3, 1.0}, 8000);
        throw std::runtime_error("[spacecube] " + why);
    }

    Opts::registerAll(); // also reads the first snapshot
    // every hook or none. The drawing hooks first, then the eleven input hooks (Input.cpp HOOKS); if any is missing the plugin
    // stays inert (no cube; Alt+number / Alt+wheel do nothing: those binds are removed), says why in `hyprctl spacecube` and in a notification.
    std::string why;
    if (!Draw::openGL())
        why = "Hyprland is not using its OpenGL renderer";
    else if (!Status::init())
        why = "a rendering hook is missing";
    else if (!SpaceCube::Input::init()) {
        why = "an input hook is missing";
        Status::exit();
    }
    if (!why.empty()) {
        Status::setInert(why);
        HyprlandAPI::addNotification(PHANDLE, "[spacecube] " + why + " (Hyprland changed or another plugin hooked it) - cube off.", CHyprColor{1.0, 0.3, 0.3, 1.0},
                                     8000);
    } else {
        Glue::init();
        PageNumber::init();
    }

    // reload: every cube lands before Hyprland re-reads the config, and the engines start fresh after it. Order after: options, then who reads them.
    g_lPreReload = Event::bus()->m_events.config.preReload.listen([] {
        if (!SpaceCube::Input::ready())
            return;
        Glue::landAll();
        SpaceCube::Input::resetDrag();
    });
    g_lReloaded = Event::bus()->m_events.config.reloaded.listen([] {
        Opts::read();
        if (SpaceCube::Input::ready()) {
            Glue::reloaded();
            PageNumber::themeChanged(); // the theme colour, read on reload, no timer
        }
    });

    g_ctl = HyprlandAPI::registerHyprCtlCommand(PHANDLE, IPC::Socket1::SCommand{"spacecube", IPC::Socket1::COMMAND_MATCH_EXACT, [](const IPC::Socket1::SRequest& r) { return IPC::Socket1::SResponse{Status::text(r.format == IPC::Socket1::FORMAT_JSON)}; }});

    log("loaded {} (Hyprland {})", VERSION, HyprlandAPI::getHyprlandVersion(PHANDLE).tag);
    g_running = true;
    return {"spacecube", "Desktop cube: turns with every workspace switch; Alt+drag, Alt+number or Alt+wheel to spin", "Jakob Widmann", VERSION};
}

APICALL EXPORT void PLUGIN_EXIT() {
    g_lPreReload.reset();
    g_lReloaded.reset();
    if (SpaceCube::Input::ready()) {
        // WHY land first: the gate, the hidden pointer and the held-back focus are given back while the hooks still
        // run; then the input side goes, then what it called
        Glue::landAll();
        SpaceCube::Input::exit();
        PageNumber::exit();
        Glue::exit();
        Status::exit(); // unhooks drawing, frees GL
    }
    if (g_ctl)
        HyprlandAPI::unregisterHyprCtlCommand(PHANDLE, g_ctl);
    g_ctl = nullptr;
    log("unloaded");
    g_running = false;
}
