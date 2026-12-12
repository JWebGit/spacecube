// SpaceCube - a desktop-cube workspace switcher for Hyprland.
// BSD-3-Clause, (c) 2026 Jakob Widmann. Built on Hyprland's public plugin API and headers (BSD-3).
#pragma once

#include <hyprland/src/plugins/PluginAPI.hpp>
#include <hyprland/src/debug/log/Logger.hpp>
#include <format>
#include <string>

namespace SpaceCube {
    inline HANDLE      PHANDLE = nullptr;       // Hyprland plugin handle, set in PLUGIN_INIT; every HyprlandAPI call needs it
    inline const char* VERSION = "1.0.0";  // shown by hyprctl spacecube

    // Hyprland log lines tagged [spacecube]. log = DEBUG (tests, traces); logErr = ERR (load/hook failures).
    template <typename... A>
    void log(std::format_string<A...> f, A&&... a) {
        Log::logger->log(Log::DEBUG, "[spacecube] " + std::format(f, std::forward<A>(a)...));
    }
    template <typename... A>
    void logErr(std::format_string<A...> f, A&&... a) {
        Log::logger->log(Log::ERR, "[spacecube] " + std::format(f, std::forward<A>(a)...));
    }

    // Hook a Hyprland function by its exact mangled signature (Render.cpp, Input.cpp). WHY raw mangled names: Hyprland's
    // findFunctionsByName shifts the demangled names under some locales (LANG=en_US.UTF-8, PluginAPI.cpp:398-406),
    // so a demangled match found the wrong function or none. The mangled signature is exact and locale-free;
    // exactly one hit is required, else null (and an ERR line).
    inline CFunctionHook* hookMangled(const char* name, const char* mangled, void* dest) {
        CFunctionHook* h    = nullptr;
        int            hits = 0;
        for (auto& fn : HyprlandAPI::findFunctionsByName(PHANDLE, name)) {
            if (fn.signature != mangled)
                continue;
            hits++;
            if (!h)
                h = HyprlandAPI::createFunctionHook(PHANDLE, fn.address, dest);
        }
        if (hits != 1 || !h || !h->hook()) {
            if (h)
                HyprlandAPI::removeFunctionHook(PHANDLE, h);
            logErr("could not hook {} ({} matches)", mangled, hits);
            return nullptr;
        }
        return h;
    }
}
