// SpaceCube config options. BSD-3-Clause. See Config.hpp.
// HOW: every option is registered once with a reader that copies its value into a fresh SOptions on read(); the
// snapshot is swapped in whole, so a reload never leaves half-old options. One line per option = its key,
// description and default (from SOptions). Only six options; every other SOptions value is fixed.
#include "Config.hpp"
#include "Common.hpp"
#include <hyprland/src/devices/IKeyboard.hpp>
#include <hyprland/src/config/ConfigValue.hpp>
#include <hyprland/src/macros.hpp>
#include <hyprland/src/managers/SeatManager.hpp>
#include <hyprland/src/managers/input/InputManager.hpp>
#include <hyprland/src/debug/log/Logger.hpp>
#include <xkbcommon/xkbcommon.h>
#include <hyprland/src/config/values/types/BoolValue.hpp>
#include <hyprland/src/config/values/types/StringValue.hpp>
#include <algorithm>
#include <cctype>
#include <functional>
#include <list>
#include <unordered_map>
#include <linux/input-event-codes.h>

using namespace SpaceCube;
using namespace ::Config::Values;
using SOptions = SpaceCube::Opts::SOptions;

namespace {
    // WHY one keymap per option read: every key name of face_keys and pass_keys that is not in the name table is
    // looked up on the same keymap (evdevOfXkbName); it was compiled again for each name. Now it is made on the first
    // name that needs it and dropped at the end of read() (a borrowed keyboard keymap is only used within that read).
    struct SNameKeymap {
        bool         made = false, own = false;
        xkb_context* ctx  = nullptr;
        xkb_keymap*  km   = nullptr;
    } g_nameKm;
    void dropNameKeymap() {
        if (g_nameKm.km && g_nameKm.own)
            xkb_keymap_unref(g_nameKm.km);
        if (g_nameKm.ctx)
            xkb_context_unref(g_nameKm.ctx);
        g_nameKm = {};
    }
    SOptions                                     g_opts;
    std::vector<std::function<void(SOptions&)>> g_readers;
    // the live raw values of the options, as one string; get() parses again only when it changed
    std::vector<std::function<void(std::string&)>> g_raws;
    std::string                                    g_rawSeen;
    bool                                           g_rawValid = false;
    std::string rawNow() {
        std::string s;
        for (auto& r : g_raws) {
            r(s);
            s.push_back('\x1f');
        }
        return s;
    }

    template <typename T, typename D, typename... A>
    SP<T> add(const char* key, const char* desc, D def, A&&... a) {
        // WHY static storage: Hyprland keeps the name pointer, not a copy (std::list: stable c_str())
        static std::list<std::string> names;
        names.emplace_back(std::string{"plugin:spacecube:"} + key);
        auto v = makeShared<T>(names.back().c_str(), desc, def, std::forward<A>(a)...);
        if (!HyprlandAPI::addConfigValueV2(PHANDLE, v))
            logErr("could not register option {}", key);
        return v;
    }
    // optB/S: register plugin:spacecube:<key> and append a reader that copies the live CValue into SOptions.
    void optB(const char* key, const char* desc, bool SOptions::*f) {
        auto v = add<CBoolValue>(key, desc, SOptions{}.*f);
        g_readers.push_back([v, f](SOptions& o) { o.*f = v->value(); });
        g_raws.push_back([v](std::string& s) { s.push_back(v->value() ? '1' : '0'); });
    }
    void optS(const char* key, const char* desc, std::string SOptions::*f) {
        auto v = add<CStringValue>(key, desc, ::Config::STRING{SOptions{}.*f});
        g_readers.push_back([v, f](SOptions& o) { o.*f = v->value(); });
        g_raws.push_back([v](std::string& s) { s += v->value(); });
    }
}

namespace SpaceCube::Opts {
    // WHAT: register every option once, then fill the first snapshot. Called only from PLUGIN_INIT.
    void registerAll() {
        using O = SOptions;
        // ONLY these six are options, registered in this order (most used first: mod, drag_buttons, face_keys, pass_keys,
        // exclude, wallpaper_live). Every other value the plugin uses is fixed in
        // SOptions / SMotionOpts at its default (no key, no parsing).
        optS("mod", "modifiers that open a closed cube with drag / face_key / wheel (e.g. ALT, SUPER+ALT): exactly these must be held, no others", &O::mod);
        optS("drag_buttons", "mouse buttons that are the cube's drag button, Hyprland bind style, comma list (default \"mouse:272\" = left; \"mouse:274\" middle, \"mouse:273\" right; e.g. \"mouse:272, mouse:274\"). Only these enter with mod (mod+drag, held button + mod), hold the open cube and drag it; other buttons do nothing in the cube", &O::drag_buttons);
        optS("face_keys", "keys that select a face (list: position = face, or KEY=N pairs; e.g. 1,2,3,4,5,6,7,8,9,0 or F5=5)", &O::face_keys);
        // WHY a config value and not a hardcoded Tab: the one let-through key lives in one place
        // (only cube navigation in an open cube, except Alt+Tab so the switcher opens); someone whose switcher is on
        // another key (Alt+`, Alt+Space) changes this value, not the code.
        optS("pass_keys", "shortcuts that still reach Hyprland's binds while the cube is open: comma list of combos in bindings.lua style, e.g. \"ALT + TAB, ALT + SHIFT + TAB\" (default ALT + TAB = the window switcher). A combo passes only with exactly its modifiers held, whatever mod is. Every other key and shortcut is blocked in an open cube", &O::pass_keys);
        optS("exclude", "apps whose window class matches this regex (Hyprland windowrule match:class syntax, RE2 full match, negative: allowed; empty = none) keep every mod entry themselves: over them a closed cube never opens from mod+drag, mod+face_key, mod+wheel or mod during a file drag; workspace changes from shortcuts / scripts still open it", &O::exclude);
        optB("wallpaper_live", "follow an animated wallpaper: redraw the backdrop (and cached faces over it) when a background or bottom layer commits, at most once per frame", &O::wallpaper_live);
        read();
    }

    void read() {
        g_rawSeen  = rawNow();
        g_rawValid = true;
        SOptions o;
        for (auto& r : g_readers)
            r(o);
        if (o.mod.empty())
            o.mod = "ALT";
        // one parse of `mod` into a bitmask; every entry compares bits (Input.cpp heldMods). Tokens are
        // split at "+", case and spaces ignored, so "ALT+SUPER", "SUPER + ALT" and "super+alt" are the same mod (before,
        // the drag entry compared strings and only the spelling "SUPER+ALT" worked). Nothing valid -> ALT (the default).
        {
            uint32_t    mask = 0;
            std::string part;
            auto        take = [&] {
                const auto b = part.find_first_not_of(" \t"), e = part.find_last_not_of(" \t");
                std::string t = b == std::string::npos ? "" : part.substr(b, e - b + 1);
                for (char& c : t)
                    c = (char)std::toupper((unsigned char)c);
                mask |= modBitOfName(t);
                part.clear();
            };
            for (char c : o.mod) {
                if (c == '+')
                    take();
                else
                    part.push_back(c);
            }
            take();
            o.mod_mask = mask ? mask : (uint32_t)::Input::HL_MODIFIER_ALT;
        }
        // drag_buttons -> evdev codes. Tokens split at "," / ";", spaces / quotes and case ignored, each must be
        // "mouse:<code>" as in Hyprland binds (the code = the evdev button code, e.g. 272 = BTN_LEFT). Invalid tokens are
        // skipped; nothing valid -> left, like `mod` falls back to ALT and face_keys to 1..0.
        {
            std::vector<uint32_t> btns;
            std::string           part;
            auto                  take = [&] {
                std::string t;
                for (char c : part)
                    if (c != ' ' && c != '\t' && c != '"' && c != '\'')
                        t.push_back((char)std::tolower((unsigned char)c));
                part.clear();
                if (t.rfind("mouse:", 0) != 0 || t.size() == 6 || t.find_first_not_of("0123456789", 6) != std::string::npos || t.size() > 12)
                    return;
                const uint32_t code = (uint32_t)std::stoul(t.substr(6));
                if (code && std::find(btns.begin(), btns.end(), code) == btns.end())
                    btns.push_back(code);
            };
            for (char c : o.drag_buttons) {
                if (c == ',' || c == ';')
                    take();
                else
                    part.push_back(c);
            }
            take();
            o.drag_btns = btns.empty() ? std::vector<uint32_t>{BTN_LEFT} : btns;
        }
        const std::string keys = o.face_keys; // parse after assigning so we write into g_opts
        g_opts = o; // WHY assign into the same object: the engines keep a reference to g_opts.motion
        applyFaceKeys(keys.empty() ? std::string{DEFAULT_FACE_KEYS} : keys);
        applyPassKeys(g_opts.pass_keys);
        dropNameKeymap();
    }

    const SOptions& get() {
        // WHY read on every get(), not only on config.reloaded:
        // hl.config({ plugin = { spacecube = { key = value } } }) writes the CValue immediately
        // (hyprctl getoption already shows it) but does not fire config.reloaded. A snapshot
        // filled only at load or on a full file reload then stays stale: a changed
        // value would not take effect until a full reload. read() only copies the
        // already-registered values. g_opts = o in read() assigns into the
        // existing object, so engines that hold a reference to g_opts.motion stay valid.
        // still read on every get() (the reason above holds), but parsed again only when one of the raw
        // option values changed: the common call (every key, click, frame) compares six short strings.
        if (!g_rawValid || rawNow() != g_rawSeen)
            read();
        return g_opts;
    }

    namespace {
        // s without the leading characters in `lead` and the trailing ones in `trail`
        std::string trimmed(const std::string& s, const char* lead, const char* trail) {
            const auto b = s.find_first_not_of(lead);
            const auto e = s.find_last_not_of(trail);
            // a token of only spaces and a closing delimiter ("{1,2,3, }") has no end left of its start; it is empty
            // (the unsigned length wrapped and gave "} ": a false "unknown key name" warning).
            return b == std::string::npos || e == std::string::npos || e < b ? std::string{} : s.substr(b, e - b + 1);
        }

        std::string upperCopy(std::string s) {
            for (char& c : s)
                c = (char)std::toupper((unsigned char)c);
            return s;
        }

        // Key names (face_keys and pass_keys are written in Hyprland bindings.lua style): any other xkb key name (DELETE, LEFT, MINUS, EQUAL, KP_ADD, PRINT, ...)
        // is the key whose UNSHIFTED symbol has that name (xkb_keysym_from_name, case-insensitive; level 0 of the first
        // layout on the keyboard's keymap: the seat keyboard, else any keyboard, else xkb's default keymap). That is how
        // Hyprland matches a bind's key by default: KeybindManager.cpp:369 takes the event's keysym from its translation
        // state, which has no modifiers (m_xkbTranslationState; m_xkbSymState only with resolve_binds_by_sym), and
        // compares it with the bind's name (:711-724). WHY not a longer table: a table only knows what someone thought of,
        // and an unknown name was dropped silently. The names in the table above keep their keys as before. Read when the option
        // is read (load, config reload: a changed kb_layout is a config change), as Hyprland rebuilds its bind keymap then; a layout
        // toggle (Alt+Alt) changes nothing, for Hyprland's binds neither. 0 = not found (the caller warns in Hyprland's log).
        // Only the documented key names: a name that only sits on a Shift level (PLUS on a US keyboard is
        // Shift+=) is NOT found, as a Hyprland bind "ALT + PLUS" never fires there: use the unshifted name (EQUAL). Its
        // warning is the plain "unknown key name" line, with no extra hint text. Before any keyboard exists
        // (Hyprland starting with the plugin already listed) the name is resolved on xkb's default keymap (XKB_DEFAULT_* or
        // "us"); a later option read (a config reload) resolves it again on the real keyboard.
        // Modifiers: a face key works with any modifiers held (Alt+3 = Alt+Shift+3); a
        // pass_keys combo passes only with exactly its listed modifiers.
        uint32_t evdevOfXkbName(const std::string& name) {
            xkb_keysym_t sym = xkb_keysym_from_name(name.c_str(), XKB_KEYSYM_NO_FLAGS);
            if (sym == XKB_KEY_NoSymbol)
                sym = xkb_keysym_from_name(name.c_str(), XKB_KEYSYM_CASE_INSENSITIVE);
            if (sym == XKB_KEY_NoSymbol)
                return 0;
            if (!g_nameKm.made) {
                xkb_keymap*  km  = nullptr;
                xkb_context* ctx = nullptr;
                // Exactly like Hyprland's binds: Hyprland matches a bind's key name
                // against the keysym of the FIRST layout of input:kb_layout (+ rules, model, variant, options), unshifted, from a
                // keymap built from the config (KeybindManager.cpp:289-333 updateXKBTranslationState, :369 the event's keysym; Omarchy
                // default/hypr/input.lua:20-22 says the same), not the active layout. The same keymap here, layout 0, level 0.
                // With kb_file set (Hyprland reads that file) the seat keyboard's keymap below is used.
                {
                    static auto PFILE = CConfigValue<std::string>("input:kb_file");
                    static auto PRULES = CConfigValue<std::string>("input:kb_rules"), PMODEL = CConfigValue<std::string>("input:kb_model");
                    static auto PLAYOUT = CConfigValue<std::string>("input:kb_layout"), PVARIANT = CConfigValue<std::string>("input:kb_variant");
                    static auto POPTIONS = CConfigValue<std::string>("input:kb_options");
                    auto        v        = [](const std::string& s) { return s == STRVAL_EMPTY ? std::string{} : s; };
                    if (v(*PFILE).empty()) {
                        const std::string r = v(*PRULES), m = v(*PMODEL), l = v(*PLAYOUT), va = v(*PVARIANT), o = v(*POPTIONS);
                        xkb_rule_names    names = {.rules = r.c_str(), .model = m.c_str(), .layout = l.c_str(), .variant = va.c_str(), .options = o.c_str()};
                        ctx                     = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
                        km                      = ctx ? xkb_keymap_new_from_names(ctx, &names, XKB_KEYMAP_COMPILE_NO_FLAGS) : nullptr;
                    }
                }
                bool ownKm = km != nullptr;
                if (!km && g_pSeatManager)
                    if (const auto kb = g_pSeatManager->m_keyboard.lock())
                        km = kb->m_xkbKeymap;
                if (!km && g_pInputManager)
                    for (auto const& kb : g_pInputManager->m_keyboards)
                        if (kb && kb->m_xkbKeymap) {
                            km = kb->m_xkbKeymap;
                            break;
                        }
                if (!km) {
                    if (!ctx)
                        ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
                    km    = ctx ? xkb_keymap_new_from_names(ctx, nullptr, XKB_KEYMAP_COMPILE_NO_FLAGS) : nullptr;
                    ownKm = km != nullptr;
                }
                g_nameKm = {.made = true, .own = ownKm, .ctx = ctx, .km = km};
            }
            xkb_keymap* const km = g_nameKm.km;
            uint32_t found = 0;
            if (km) {
                const xkb_keysym_t want = xkb_keysym_to_lower(sym);
                for (xkb_keycode_t kc = xkb_keymap_min_keycode(km); kc <= xkb_keymap_max_keycode(km) && !found; ++kc) {
                    const xkb_keysym_t* syms = nullptr;
                    const int           n    = xkb_keymap_key_get_syms_by_level(km, kc, 0, 0, &syms);
                    for (int i = 0; i < n && !found; ++i)
                        if (xkb_keysym_to_lower(syms[i]) == want && kc >= 8)
                            found = kc - 8;
                }
            }
            return found;
        }

        // Evdev code for a key name ("1", "F5", "KP0", "TAB", ...). 0 = unknown.
        uint32_t evdevOfName(std::string name) {
            name = upperCopy(std::move(name));
            while (!name.empty() && (name.front() == '"' || name.front() == '\''))
                name.erase(name.begin());
            while (!name.empty() && (name.back() == '"' || name.back() == '\''))
                name.pop_back();
            if (name.empty())
                return 0;
            static const std::unordered_map<std::string, uint32_t> named = {
                {"0", KEY_0}, {"1", KEY_1}, {"2", KEY_2}, {"3", KEY_3}, {"4", KEY_4},
                {"5", KEY_5}, {"6", KEY_6}, {"7", KEY_7}, {"8", KEY_8}, {"9", KEY_9},
                {"KP0", KEY_KP0}, {"KP1", KEY_KP1}, {"KP2", KEY_KP2}, {"KP3", KEY_KP3}, {"KP4", KEY_KP4},
                {"KP5", KEY_KP5}, {"KP6", KEY_KP6}, {"KP7", KEY_KP7}, {"KP8", KEY_KP8}, {"KP9", KEY_KP9},
                {"F1", KEY_F1}, {"F2", KEY_F2}, {"F3", KEY_F3}, {"F4", KEY_F4}, {"F5", KEY_F5},
                {"F6", KEY_F6}, {"F7", KEY_F7}, {"F8", KEY_F8}, {"F9", KEY_F9}, {"F10", KEY_F10},
                {"F11", KEY_F11}, {"F12", KEY_F12}, {"F13", KEY_F13}, {"F14", KEY_F14}, {"F15", KEY_F15},
                {"F16", KEY_F16}, {"F17", KEY_F17}, {"F18", KEY_F18}, {"F19", KEY_F19}, {"F20", KEY_F20},
                {"F21", KEY_F21}, {"F22", KEY_F22}, {"F23", KEY_F23}, {"F24", KEY_F24},
                {"ESC", KEY_ESC}, {"TAB", KEY_TAB}, {"SPACE", KEY_SPACE}, {"ENTER", KEY_ENTER},
                {"RETURN", KEY_ENTER}, {"BACKSPACE", KEY_BACKSPACE},
            };
            if (auto it = named.find(name); it != named.end())
                return it->second;
            // Letters and GRAVE are no longer a US table (on
            // QWERTZ "Z" was the key labelled Y); like every other name they are the key that carries that symbol on the
            // first layout of input:kb_layout (evdevOfXkbName), as Hyprland's binds resolve them.
            return evdevOfXkbName(name);
        }
    }

    // Modifier names shared by `mod` and pass_keys (Hyprland's bindings.lua names). 0 = not a modifier name.
    uint32_t modBitOfName(const std::string& t) {
        if (t == "SUPER" || t == "WIN" || t == "LOGO" || t == "MOD4" || t == "META") return (uint32_t)::Input::HL_MODIFIER_META;
        if (t == "ALT" || t == "MOD1") return (uint32_t)::Input::HL_MODIFIER_ALT;
        if (t == "CTRL" || t == "CONTROL") return (uint32_t)::Input::HL_MODIFIER_CTRL;
        if (t == "SHIFT") return (uint32_t)::Input::HL_MODIFIER_SHIFT;
        return 0;
    }

    // pass_keys = full combos, "ALT + TAB, ALT + SHIFT + TAB" (Hyprland bindings.lua style; "+" joins
    // the parts of one combo, "," / ";" separate combos; the plus key itself is named PLUS / KP_ADD there, so a bare "+"
    // never means that key). Modifier names: SUPER / WIN / LOGO / MOD4, ALT / MOD1, CTRL / CONTROL, SHIFT. Exactly one
    // non-modifier key per combo; an unknown key name skips that combo; "" = none. WHY combos and not keys + the cube's
    // mod: a shortcut that passes is named as the user binds it (Super+Space with mod = ALT works), and Alt+Tab stays the
    // default without depending on mod.
    void applyPassKeys(const std::string& spec) {
        std::vector<SOptions::PassCombo> v;
        uint32_t                     all = 0;
        std::string                  cur;
        auto flush = [&] {
            uint32_t mods = 0, key = 0;
            bool     bad = false, any = false;
            std::string part;
            auto take = [&] {
                const std::string t = upperCopy(trimmed(part, " \t\r\n{\"'", " \t\r\n}\"'"));
                part.clear();
                if (t.empty())
                    return;
                any = true;
                if (const uint32_t bit = modBitOfName(t)) mods |= bit;
                else if (const uint32_t ev = evdevOfName(t); ev && !key) key = ev;
                else {
                    bad = true; // say so in Hyprland's log
                    const std::string what = ev ? "a second key" : "unknown key name", combo = trimmed(cur, " \t\r\n{\"'", " \t\r\n}\"'");
                    Log::logger->log(Log::WARN, std::format("[spacecube] pass_keys: {} \"{}\" in \"{}\": that combo is ignored", what, t, combo));
                }
            };
            for (char c : cur) {
                if (c == '+') take();
                else part.push_back(c);
            }
            take();
            cur.clear();
            if (any && key && !bad) {
                v.push_back({key, mods});
                all |= mods;
            }
        };
        for (char c : spec) {
            if (c == ',' || c == ';')
                flush();
            else
                cur.push_back(c);
        }
        flush();
        g_opts.pass_combos = std::move(v);
        g_opts.pass_mods   = all;
    }

    void applyFaceKeys(const std::string& spec) {
        std::vector<std::pair<uint32_t, int>> map;
        int nextFace = 1;
        std::string cur;
        auto flush = [&](const std::string& raw) {
            const std::string tok = trimmed(raw, " \t\r\n{", " \t\r\n}"); // (a Lua table's braces too)
            if (tok.empty())
                return;
            std::string key, faceStr;
            if (auto eq = tok.find('='); eq != std::string::npos) {
                key     = tok.substr(0, eq);
                faceStr = tok.substr(eq + 1);
            } else {
                key     = tok;
                faceStr = std::to_string(nextFace++); // (an unknown key still takes its position)
            }
            key = trimmed(key, " \t", " \t");
            if (key.empty())
                return;
            const uint32_t ev = evdevOfName(key);
            int            face = 0;
            try {
                face = std::stoi(faceStr);
            } catch (...) { return; }
            if (!ev) // say so in Hyprland's log
                Log::logger->log(Log::WARN, std::format("[spacecube] face_keys: unknown key name \"{}\": ignored", key));
            if (!ev || face < 1 || face > kMaxFaces)
                return;
            map.emplace_back(ev, face);
        };
        for (char c : spec) {
            if (c == ',' || c == ';') {
                flush(cur);
                cur.clear();
            } else
                cur.push_back(c);
        }
        flush(cur);
        if (map.empty()) {
            // broken value: fall back to 1..0
            applyFaceKeys(DEFAULT_FACE_KEYS);
            return;
        }
        // only the keys listed in face_keys select faces (1..0 when unset), no automatic keypad
        // twins; KP0..KP9 can be listed by name like any other key.
        g_opts.face_keys     = spec;
        g_opts.face_key_map  = std::move(map);
    }

    // several keys may point to one face; a key given twice: the FIRST entry wins, silently
    // (the first match in face_key_map, which keeps the order of face_keys)
    int faceOfEvdev(uint32_t evdev) {
        for (auto [ev, face] : g_opts.face_key_map) {
            if (ev == evdev)
                return face;
        }
        return 0;
    }
}
