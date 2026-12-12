// SpaceCube glue (Glue.hpp). BSD-3-Clause.
#include "Glue.hpp"
#include "Common.hpp"
#include "Hypr.hpp"
#include "Config.hpp"
#include "Cube.hpp"
#include "Input.hpp"
#include <format>
#include "Render.hpp"
#include <hyprland/src/event/EventBus.hpp>
#include <hyprland/src/output/Monitor.hpp>
#include <hyprland/src/workspace/HLWorkspace.hpp>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/desktop/state/FocusState.hpp>
#include <hyprland/src/desktop/state/WindowState.hpp>
#include <hyprland/src/desktop/rule/windowRule/WindowRuleApplicator.hpp>
#include <hyprland/src/state/MonitorState.hpp>
#include <hyprland/src/state/WorkspaceState.hpp>
#include <hyprland/src/state/WorkspaceQuery.hpp>
#include <hyprland/src/config/ConfigManager.hpp>
#include <hyprland/src/config/lua/ConfigManager.hpp>
#include <hyprland/src/config/lua/types/LuaConfigValue.hpp>
#include <hyprland/src/config/supplementary/propRefresher/PropRefresher.hpp>
#include <hyprland/src/config/shared/actions/ConfigActions.hpp>
#include <hyprland/src/managers/SessionLockManager.hpp>
#include <hyprland/src/managers/input/InputManager.hpp>
#include <hyprland/src/render/Renderer.hpp>
#include <hyprland/src/Compositor.hpp>
#include <hyprland/src/helpers/AnimatedVariable.hpp>
#include <lua.hpp>
#include <cctype>
#include <algorithm>
#include <cmath>
#include <ctime>
#include <map>
#include <memory>
#include <set>
#include <cstdlib>
#include "StateFile.hpp"

using namespace SpaceCube;

namespace {
    // ================= Hyprland's Lua config values, read and set like hl.get_config / hl.config do
    // WHY a private lua_State: ILuaConfigValue only reads / writes through a Lua stack (push / parse); Hyprland's own
    // state may be in the middle of a call when an engine opens (a Lua bind dispatching a switch), and pushing onto
    // it there is what corrupted the stack in an earlier try. A state of our own has nothing else on it.
    lua_State* g_L = nullptr;
    ::Config::Lua::CConfigManager* luaMgr() {
        return dynamic_cast<::Config::Lua::CConfigManager*>(::Config::mgr().get());
    }
    ::Config::Lua::ILuaConfigValue* configValue(std::string key) { // hlGetConfig: the key, then ':' -> '.'
        auto* mgr = luaMgr();
        if (!mgr || !g_L)
            return nullptr;
        auto it = mgr->m_configValues.find(key);
        if (it == mgr->m_configValues.end()) {
            std::ranges::replace(key, ':', '.');
            it = mgr->m_configValues.find(key);
        }
        return it == mgr->m_configValues.end() ? nullptr : it->second.get();
    }
    bool configBool(const std::string& key) {
        auto* v = configValue(key);
        if (!v)
            return false;
        v->push(g_L);
        const bool b = lua_isboolean(g_L, -1) ? lua_toboolean(g_L, -1) : (lua_isnumber(g_L, -1) && lua_tonumber(g_L, -1) == 1);
        lua_pop(g_L, 1);
        return b;
    }
    void setConfigBool(const std::string& key, bool b) { // hl.config's walk (LuaBindingsConfigRules hlConfig)
        auto* v   = configValue(key);
        auto* mgr = luaMgr();
        if (!v || !mgr)
            return;
        lua_pushboolean(g_L, b);
        const auto err = v->parse(g_L);
        lua_pop(g_L, 1);
        if (err.errorCode == ::Config::Lua::PARSE_ERROR_OK && mgr->isDynamicParse())
            ::Config::Supplementary::refresher()->scheduleRefresh(v->refreshBits());
    }

    // ================= pointer hide: hidden while the pointer is on a screen whose cube is shown
    // the pointer is hidden while the cube is shown; the cube never moves it (only hides / shows).
    // WHY per screen: cursor:invisible is one global switch in Hyprland 0.57.2 (one cursor image,
    // IHyprRenderer::m_cursorHidden), so hiding it from the first open to the last land also hid it on a screen
    // whose cube is closed - and "other screens stay free". There is only one pointer, so it is hidden exactly while it
    // is on a screen with an open cube: re-checked when a cube opens or closes and when the pointer moves while any
    // cube is open (Input hkUnified -> pointerMoved); with one screen nothing changes.
    std::set<std::string> g_hidden; // screens whose cube is open
    bool                  g_weHide         = false;
    bool                  g_savedInvisible = false;
    void setInvisible(bool b) {
        setConfigBool("cursor.invisible", b);
        // WHY at once: a runtime cursor:invisible takes effect at Hyprland's next key press or 500 ms cursor tick;
        // this is the call those paths make (what the cursorvis helper's apply() did)
        if (g_pHyprRenderer)
            g_pHyprRenderer->ensureCursorRenderingMode();
    }
    void syncPointer() {
        bool want = false;
        if (!g_hidden.empty() && g_pInputManager) {
            const auto pm = State::monitorState()->query().vec(g_pInputManager->getMouseCoordsInternal()).run();
            want          = pm && g_hidden.contains(pm->m_name);
        }
        if (want == g_weHide)
            return;
        g_weHide = want;
        if (want) {
            g_savedInvisible = configBool("cursor.invisible");
            setInvisible(true);
        } else if (configBool("cursor.invisible")) // give back only if the setting is still what we wrote (hidden);
            // someone else who changed it meanwhile (Omarchy's startup cursor shows the pointer after login) keeps their value
            setInvisible(g_savedInvisible);
    }
    void pointerOpened(const std::string& mon) { // always (no hide_pointer option; no pointer in the cube)
        g_hidden.insert(mon);
        syncPointer();
    }
    void pointerClosed(const std::string& mon) { // give back what we took
        g_hidden.erase(mon);
        syncPointer();
    }

    // ================= the engines and their host
    // WHY a std::map (by monitor name): the engine pointers stay valid while others are added (an engine's own switch
    // can create another monitor's engine through workspace.active), and the land order is stable
    std::map<std::string, std::unique_ptr<CEngine>> g_engines;

    std::vector<std::string> engineNames() { // WHY a copy: an engine call can add an engine (see above)
        std::vector<std::string> v;
        for (auto& [n, e] : g_engines)
            v.push_back(n);
        return v;
    }

    struct SHost : IHost {
        double now() override { // CLOCK_MONOTONIC in ms
            timespec t;
            clock_gettime(CLOCK_MONOTONIC, &t);
            return t.tv_sec * 1000.0 + t.tv_nsec / 1e6;
        }
        double refreshHz(const std::string& mon) override {
            auto M = Glue::monByName(mon);
            return M ? (double)M->m_refreshRate : 60;
        }
        // the engine works in this monitor's faces (Glue::faceOf / wsOf), Hyprland in workspace ids
        int activeWs(const std::string& mon) override {
            auto M = Glue::monByName(mon);
            return M && M->m_activeWorkspace ? Glue::faceOf(mon, Hypr::wsNum(M->m_activeWorkspace)) : -1;
        }
        bool wsOnOtherMonitor(const std::string& mon, int ws) override {
            auto W = Hypr::wsFind(Glue::wsOf(mon, ws));
            if (!W)
                return false;
            auto m = W->m_monitor.lock();
            return m && m->m_name != mon;
        }
        // Goes through Input so a switch the engine itself asked for is tagged "own".
        // the result goes back to the engine: a refused switch leaves the cube on the face really shown
        bool switchTo(const std::string& mon, int ws) override {
            return SpaceCube::Input::switchTo(mon, (int)Glue::wsOf(mon, ws));
        }
        void finishSlides(const std::string& mon) override {
            auto M = Glue::monByName(mon);
            if (!M)
                return;
            for (auto const& w : State::workspaceState()->workspaces()) {
                auto ws = w.lock();
                if (!ws || ws->m_monitor != M || Hypr::wsSpecial(ws))
                    continue;
                ws->m_renderOffset->warp();
                ws->m_alpha->warp();
            }
        }
        void write(const std::string& mon, double pos, double tilt, double zoom, int ring, double nf) override {
            // all five fields; CCube::set clamps the ring to 2..64
            auto M = Glue::monByName(mon);
            if (!M)
                return;
            auto* c = cubeFor(M, true);
            c->set(pos, tilt, zoom, ring, nf);
        }
        void opened(const std::string& mon, int, int) override {
            // which workspaces the faces show (drawing never reads the file). taken
            // ONCE per open, so one open never mixes two numberings. a renumber
            // while the cube is open (idChanged) does NOT land it (syncKnown leaves an active engine alone).
            // Omarchy renumbers in move_to_monitor (that move lands every cube, moveToMonitor below) AND in its reconcile
            // without a move (monitor-workspaces.lua place() and merge() call adopt() on a workspace where it is, after a
            // monitor change or a config reload); a cube open then keeps the numbering it opened with until it lands.
            Glue::basesStale(); // the block file is checked at every open too
            if (auto M = Glue::monByName(mon)) { // the guests' faces too
                auto* c     = cubeFor(M, true);
                c->m_base   = Glue::wsBase(mon);
                c->m_limit  = Glue::faceLimit(mon);
                c->m_guests = Glue::liveGuests(mon);
                // from here until the cube lands, every reader
                // (ring size, faceOf, wsOf, canGo, the picture, the page number) uses THIS list, so a guest that vanishes while
                // the cube is open keeps its face and nothing shifts under the hand.
                c->m_guestsFrozen = true;
            }
            SpaceCube::Input::setOpen(mon, true);
            pointerOpened(mon);
        }
        void closed(const std::string& mon, int) override {
            if (auto M = Glue::monByName(mon)) // the frozen guest list ends with the open cube
                if (auto* c = cubeFor(M, false))
                    c->m_guestsFrozen = false;
            SpaceCube::Input::setOpen(mon, false);
            pointerClosed(mon);
        }
        int ringSize(const std::string& mon, int a, int b) override {
            return Glue::ringSize(mon, a, b);
        }
        bool buttonsDown(const std::string& mon) override { // a drag button still down (only drag_buttons hold, was "any button", stale)
            return SpaceCube::Input::buttonsDown(mon);
        }
        std::vector<std::pair<int, int>> heldFaceKeys(const std::string& mon) override { // every face key down holds
            return SpaceCube::Input::heldFaceKeys(mon);
        }
        bool locked() override { // session lock: the engine must not open a cube in front of the lock screen
            return SpaceCube::Input::locked();
        }
        double pitch() override {
            return Opts::get().pitch;
        }
        void more(const std::string& mon) override {
            if (auto M = Glue::monByName(mon))
                Draw::more(M);
        }
    } g_host;

    void createAll() {
        for (auto const& m : State::monitorState()->monitors())
            if (Glue::liveMon(m))
                Glue::engine(m->m_name, true);
    }
    // a freshly plugged screen gets its engine
    // once the event loop is idle, after Hyprland and Omarchy's monitor-workspaces.lua placed its first workspace (ws 2 -> 21):
    // that placement is setup, not a workspace switch, so it must not spin a cube. WHY an idle source: an event, no timer.
    wl_event_source*         g_idleAdd = nullptr;
    std::vector<std::string> g_added;

    CHyprSignalListener g_lActive, g_lMoveMon, g_lMonAdded, g_lMonRemoved, g_lLock, g_lWsCreated;

    // "any workspace change turns the cube"; events: Omarchy renumbers
    // a workspace that moved to another monitor (monitor-workspaces.lua adopt -> hl.dsp.workspace.change_id). Hyprland
    // reports that only on the workspace itself (CWorkspace::m_events.idChanged, emitted after the new id is set), not on
    // the bus. Each workspace's idChanged re-reads where every closed cube stands (syncKnown), so the next change turns
    // from the right face. WHY not on workspace.active: that ran after the engine had already used the old id.
    std::vector<std::pair<PHLWORKSPACEREF, CHyprSignalListener>> g_lIds;
    void watchId(const PHLWORKSPACE& ws) {
        std::erase_if(g_lIds, [](auto& p) { return p.first.expired(); });
        if (ws)
            g_lIds.emplace_back(ws, ws->m_events.idChanged.listen([] {
                Glue::basesStale(); // Omarchy renumbers after it rewrote its block file
                for (auto& [n, e] : g_engines)
                    e->syncKnown();
            }));
    }
}

namespace SpaceCube::Glue {
    PHLMONITOR monByName(const std::string& n) { // Hyprland monitor by name, or null
        for (auto const& m : State::monitorState()->monitors())
            if (m && m->m_name == n)
                return m;
        return nullptr;
    }

    // Private Lua state (see above), one engine per monitor, then the events that drive them and the frame beat.
    void init() {
        g_L = luaL_newstate();
        createAll();
        g_lActive = Event::bus()->m_events.workspace.active.listen([](PHLWORKSPACE ws) {
            if (!ws || Hypr::wsSpecial(ws))
                return;
            auto M = ws->m_monitor.lock();
            if (!Glue::liveMon(M)) // a vanishing / disabled screen or the fallback gets no cube
                return;
            const bool own = SpaceCube::Input::own();
            basesStale(); // Omarchy's block file may have changed (refreshBases)
            // the ONE place a carried window follows a workspace change, whatever caused it (bind, script,
            // IPC, focusing a window elsewhere; also during a Super / title-bar drag). Before the engine hears of it, as
            // hkChangeWs did. Was in hkChangeWs: paths that change the workspace without it were missed.
            SpaceCube::Input::workspaceShown(ws);
            if (auto* e = engine(M->m_name, false)) // not yet for a screen still being set up (g_idleAdd)
                e->workspaceActive(faceOf(M->m_name, Hypr::wsNum(ws)), own);
            // A real workspace change that we did not produce (mouse rotation sets own):
            // catch window.move / CMonitor::changeWorkspace and every other follow source,
            // not only Config::Actions::changeWorkspace.
            if (!own)
                SpaceCube::Input::releaseHandAfterExternalWs(M->m_name);
        });
        g_lMoveMon = Event::bus()->m_events.workspace.moveToMonitor.listen([](PHLWORKSPACE, PHLMONITOR) {
            basesStale();
            for (auto& n : engineNames())
                if (auto* e = engine(n, false))
                    e->land();
            for (auto& [n, e] : g_engines)
                e->syncKnown();
        });
        g_lMonAdded = Event::bus()->m_events.monitor.added.listen([](PHLMONITOR m) {
            basesStale();
            if (!m || !g_pCompositor || !g_pCompositor->m_wlEventLoop)
                return;
            g_added.push_back(m->m_name);
            if (!g_idleAdd)
                g_idleAdd = wl_event_loop_add_idle(g_pCompositor->m_wlEventLoop, [](void*) {
                    g_idleAdd = nullptr; // libwayland frees an idle source after it ran
                    for (auto& n : std::exchange(g_added, {}))
                        if (liveMon(monByName(n)))
                            engine(n, true);
                }, nullptr);
        });
        g_lMonRemoved = Event::bus()->m_events.monitor.removed.listen([](PHLMONITOR) { basesStale(); });
        for (auto const& w : State::workspaceState()->workspaces()) // renumbering (see watchId)
            watchId(w.lock());
        g_lWsCreated = Event::bus()->m_events.workspace.createdEarly.listen([](PHLWORKSPACEREF w) { watchId(w.lock()); });
        // the session lock lands every open cube before the lock screen shows
        g_lLock = g_pSessionLockManager->m_events.lock.listen([] { landAll(); });
    }

    void exit() {
        for (auto* l : {&g_lActive, &g_lMoveMon, &g_lMonAdded, &g_lMonRemoved, &g_lLock, &g_lWsCreated})
            l->reset();
        g_lIds.clear();
        if (g_idleAdd)
            wl_event_source_remove(g_idleAdd), g_idleAdd = nullptr;
        g_added.clear();
        g_engines.clear();
        g_hidden.clear();
        g_weHide = false;
        if (g_L)
            lua_close(g_L);
        g_L = nullptr;
    }

    void reloaded() {
        // WHY fresh engines: a reload starts the engines from the monitors' active workspaces, as at load. preReload landed
        // them all (main.cpp), so nothing open is lost; Hyprland reset cursor:invisible to the config's value.
        // A cube the config itself opened between preReload and here (a Lua line that switches the workspace) lands first:
        // dropping its engine unlanded left the input gate on and the pointer hidden.
        landAll();
        g_engines.clear();
        g_hidden.clear();
        g_weHide = false; // Hyprland reset cursor:invisible to the config's value
        // Omarchy's reload reconcile may rewrite its block file. marked BEFORE
        // createAll (its engines read the base at once, CEngine: activeWs: they see the file as it is now) and AFTER it
        // (that read must not use up the mark before Omarchy wrote the file: the next use reads it again, refreshBases)
        basesStale();
        createAll();
        basesStale();
    }

    CEngine* engine(const std::string& mon, bool create) {
        auto it = g_engines.find(mon);
        if (it != g_engines.end())
            return it->second.get();
        if (!create)
            return nullptr;
        return g_engines.emplace(mon, std::make_unique<CEngine>(mon, g_host, Opts::get().motion)).first->second.get();
    }

    bool liveMon(const PHLMONITOR& m) {
        return m && m->m_enabled && !m->m_isUnsafeFallback;
    }
    CEngine* focused() {
        auto M = Desktop::focusState()->monitor();
        return liveMon(M) ? engine(M->m_name, true) : nullptr; // no cube on the fallback
    }

    void keyReleased(int key) {
        for (auto& n : engineNames())
            if (auto* e = engine(n, false))
                e->keyReleased(key);
    }

    void buttonReleased() { // engines held by a button, not in a drag
        for (auto& n : engineNames())
            if (auto* e = engine(n, false); e && e->heldButton() && e->mode() != CEngine::DRAG)
                e->buttonReleased();
    }

    void releaseHolds() {
        for (auto& n : engineNames())
            if (auto* e = engine(n, false))
                e->releaseHolds();
    }
    void noteHold(int key, int ws) {
        if (auto* e = focused())
            e->noteHold(key, ws);
    }
    // the held number retakes the cube that holds it.
    // not the focused one (a program may have moved the focus to the other screen meanwhile). A cube holding no number does nothing.
    void retakeHeld() {
        for (auto& n : engineNames())
            if (auto* e = engine(n, false); e && e->active())
                e->retakeHeld();
    }
    bool heldByOther(const std::string& mon, int key) {
        for (auto& [n, e] : g_engines)
            if (n != mon && e->active() && (key ? e->holdsKey(key) : e->heldButton()))
                return true;
        return false;
    }

    void forget(PHLMONITOR m) {
        if (!m)
            return;
        auto it = g_engines.find(m->m_name);
        if (it == g_engines.end())
            return;
        it->second->land();
        g_engines.erase(m->m_name);
        SpaceCube::Input::monitorGone(m->m_name); // its drag ends and the pointer is free; after the erase, so the gone engine gets no drag end.
    }

    void landAll() {
        // every engine writes its rest and closes (gate, blur, refocus, pointer), then Input drops the open set and
        // catches up the held-back focus. The engines land here at once, so the pointer shows at once on lock.
        for (auto& n : engineNames())
            if (auto* e = engine(n, false))
                e->land();
        SpaceCube::Input::landed();
    }

    void frameStart(const std::string& mon) { // Render.cpp onPre calls it while this monitor's cube state moves
        auto it = g_engines.find(mon);
        if (it != g_engines.end())
            it->second->frame();
    }

    int ringSize(const std::string& mon, int a, int b) {
        // always dynamic, up to this monitor's ceiling (below): the highest workspace
        // with windows on this monitor (minimized ones count), at least min_faces (4), always the source and the target,
        // plus one spare face when 1..N are all in use. face_keys do not set the ceiling.
        // the ceiling is this monitor's faceLimit (Omarchy's 10 slots, on every monitor, also with only one), so a
        // full block has no spare face.
        // guests come after the block, so with a guest the ring shows the whole block.
        const auto& O     = Opts::get();
        const int   faces = faceLimit(mon);
        // a, b and the result are this monitor's faces; a workspace id counts as face id - base
        const int base   = wsBase(mon);
        auto      inRing = [&](long id) { return id > base && id <= base + faces; }; // a block face (guests: below)
        int  hi     = std::max({a, b, O.min_faces});
        std::set<long> used;
        for (auto const& w : State::workspaceState()->workspaces()) {
            auto ws = w.lock();
            if (!ws) // hl.get_workspaces skips inert ones
                continue;
            if (Hypr::wsSpecial(ws))
                continue; // occupancy of a face comes from the omarchy-minimized-from-N tag, not a special name
            if (inRing(Hypr::wsNum(ws)) && ws->getWindowCount() > 0) {
                used.insert(Hypr::wsNum(ws) - base);
                auto m = ws->m_monitor.lock();
                if (m && m->m_name == mon)
                    hi = std::max<long>(hi, Hypr::wsNum(ws) - base);
            }
        }
        // A minimized window tagged omarchy-minimized-from-N still occupies face N.
        static const std::string kMinTag = "omarchy-minimized-from-";
        for (auto const& w : Desktop::windowState()->windows()) {
            if (!w || !w->mapped() || !w->m_ruleApplicator)
                continue;
            for (auto const& tag : w->m_ruleApplicator->m_tagKeeper.getTags()) {
                if (!tag.starts_with(kMinTag) || tag.size() <= kMinTag.size())
                    continue;
                bool ok = true;
                long id = 0;
                for (size_t i = kMinTag.size(); i < tag.size(); ++i) {
                    const unsigned char c = (unsigned char)tag[i];
                    if (!std::isdigit(c) || i - kMinTag.size() > 8) { // at most 9 digits, so `id` cannot overflow
                        ok = false;
                        break;
                    }
                    id = id * 10 + (tag[i] - '0');
                }
                if (!ok || !inRing(id))
                    continue;
                used.insert(id - base);
                hi = std::max<long>(hi, id - base);
            }
        }
        bool full = true; // the spare face
        for (int id = 1; id <= hi && full; ++id)
            full = used.contains(id);
        if (full)
            hi++;
        const auto g = guests(mon);
        return g.empty() ? std::min(hi, faces) : faces + (int)g.size();
    }

    // The rule for a relative +-1 step (a wheel notch, vertical or horizontal): the real
    // workspace switches at once to the ring neighbour in the step direction (wrapping on the faces the open cube
    // shows, else the ring rule), and the engine turns one face on from its current target (CEngine::relPlan /
    // switchTarget; never refused, the target stays within one round ahead; the opposite way interrupts).
    // Returns false if not on the ring.
    static bool relativeStep(int d) {
        // the wheel always acts on the screen under the pointer (open or closed). Focus it first so
        // Hyprland's changeWorkspace does not warp the pointer away.
        auto M = State::monitorState()->query().vec(g_pInputManager->getMouseCoordsInternal()).run();
        if (!M)
            M = Desktop::focusState()->monitor();
        if (!liveMon(M) || !M->m_activeWorkspace || d == 0)
            return false;
        if (Desktop::focusState()->monitor() != M)
            Desktop::focusState()->rawMonitorFocus(M);
        const int cur = faceOf(M->m_name, Hypr::wsNum(M->m_activeWorkspace)); // this monitor's face
        if (cur < 1 || cur > kMaxFaces)
            return false;
        auto*      e    = engine(M->m_name, true);
        const bool live = e && e->active();
        // WHY ringSize when closed: one ring rule for the whole plugin, so a step lands
        // on a face the cube shows
        const int t = live ? e->ring() : ringSize(M->m_name, cur, cur);
        if (t < 1 || cur > t)
            return false;
        int to = (int)luaMod(cur - 1 + d, t) + 1;
        if (live) { // the open cube decides where the step goes (relPlan: never refused; the opposite way interrupts)
            const int p = e->relPlan(d > 0 ? 1 : -1);
            if (p > 0)
                to = p;
        }
        const int dir = d > 0 ? 1 : -1;
        // skip any face (block or frozen guest > 10) whose workspace currently sits on another screen,
        // so scrolling never focuses the other screen or warps the pointer there.
        for (int i = 0; i < t && g_host.wsOnOtherMonitor(M->m_name, to); ++i)
            to = (int)luaMod(to - 1 + dir, t) + 1;
        if (g_host.wsOnOtherMonitor(M->m_name, to))
            return false;
        if (e)
            e->relStep(dir, to);
        // the workspace object of THIS monitor (made here if it does not exist yet), as SpaceCube::Input::switchTo does: the
        // string form would make a new workspace on the focused monitor
        auto ws = Hypr::wsFind(wsOf(M->m_name, to));
        if (!ws)
            ws = Hypr::wsCreate(wsOf(M->m_name, to), M);
        if (ws) {
            (void)::Config::Actions::changeWorkspace(ws);
            ws->ready(); // after the switch, as Hyprland's own changeWorkspace does
        }
        if (e)
            e->clearRelStep(); // the switch above was synchronous; never leak onto a later absolute switch
        return true;
    }

    // Omarchy's block file, read again only when it changed (never while drawing: Render uses
    // CCube::m_base). Lines "block<TAB>connector<TAB>identity"; the connector is empty for a monitor that is not plugged
    // in. No file / no line for a monitor: base 0 (one monitor: faces 1..10, a workspace above that is a guest).
    // Events, not timers. The file is checked
    // (one open + fstat; read only if its identity, size or mtime changed) on the next use after an event that can change the blocks:
    // a monitor added / removed, a workspace moved to another monitor, a workspace renumbered (idChanged, Omarchy's
    // adopt), and every workspace change (workspace.active, before the engine maps it). WHY workspace.active too:
    // Omarchy rewrites the file from its own monitor listener, which may run after ours; the next switch then sees it.
    namespace {
        std::map<std::string, int> g_bases;
        bool                       g_basesStale = true;
        StateFile::SStamp          g_basesStamp;
        StateFile::EResult         g_basesLast = StateFile::EResult::OK;
        void refreshBases() {
            if (!g_basesStale)
                return;
            g_basesStale    = false;
            const auto path = StateFile::xdgDir("XDG_STATE_HOME", "/.local/state") + "/omarchy/monitors/workspaces"; // Omarchy 4.6 path (XDG spec: absolute only)
            // one open + fstat on the same descriptor, a regular file of at most 64 KiB and 64 entries (StateFile.hpp,
            // Omarchy marketplace review); anything refused counts as "no file" (base 0), the safe fallback
            StateFile::SStamp          now;
            std::map<std::string, int> bases;
            const auto                 r = StateFile::load(path, g_basesStamp, now, bases);
            if (r == StateFile::EResult::UNCHANGED)
                return;
            g_basesStamp = now;
            g_bases      = std::move(bases);
            if (r != g_basesLast && r != StateFile::EResult::OK && r != StateFile::EResult::MISSING) // once per new refusal
                logErr("{} refused ({}), using base 0", path, StateFile::name(r));
            g_basesLast = r;
        }
    }
    void basesStale() { // see refreshBases
        g_basesStale = true;
    }
    int wsBase(const std::string& mon) {
        refreshBases();
        auto it = g_bases.find(mon);
        return it == g_bases.end() ? 0 : it->second;
    }
    // The ONE limit of this monitor's block, used by faceOf, ringSize and the face keys (Input canGo), so nothing on
    // monitor 1 reaches monitor 2's block: Omarchy's 10 slots (monitor-workspaces.lua SLOTS) on every monitor, also
    // with only one (faceLimit below).
    static constexpr int kSlots = 10;
    static bool severalMonitors() {
        return State::monitorState()->monitors().size() > 1;
    }
    // As close to Omarchy as possible, and the same rule on every screen: Omarchy's 10 slots on EVERY monitor, also when only one is connected
    // (Omarchy's keys reach slots 1..10 on each monitor; a workspace above that is a guest, see guests()). Replaces the
    // one-monitor ceiling of 64.
    int faceLimit(const std::string&) {
        return kSlots;
    }
    // "Yes, Alt+3 should pull it back like Super+3": a face n of this monitor's block whose workspace is on
    // another monitor. A face key there runs Omarchy's own Super+n (omarchyFocus), which brings it back (reclaim).
    bool onOtherMonitor(const std::string& mon, int n) {
        if (!severalMonitors() || n < 1 || n > kSlots)
            return false;
        const auto ws = Hypr::wsFind(wsOf(mon, n));
        return ws && ws->m_monitor && ws->m_monitor->m_name != mon;
    }
    // WHY Omarchy's function and not our own move: Super+n is o.workspaces.focus(n) (monitor-workspaces.lua): reclaim moves
    // the workspace to this monitor and settles the monitor it left (puts it back on one of its own workspaces), then
    // focuses it. Running that same function keeps Alt+n and Super+n identical, with no copy of Omarchy's block rules here.
    bool omarchyFocus(int n) {
        auto* mgr = luaMgr();
        if (!mgr)
            return false;
        // o.workspaces.focus(n) returns the bind's function (that is what tiling.lua binds to Super+n): call it
        if (const auto err = mgr->eval(std::format("o.workspaces.focus({})()", n))) {
            Log::logger->log(Log::ERR, std::format("[spacecube] o.workspaces.focus({}): {}", n, *err));
            return false;
        }
        return true;
    }
    // a workspace moved to another screen gets an extra face on that screen's cube and the face moves back
    // with it: the workspaces on this monitor outside its block, in id order. Hyprland's own
    // move keeps the number; Omarchy's move_to_monitor renumbers into the block when a slot is free (then it is a block
    // face anyway) and leaves a guest only when all ten are taken. Read from Hyprland on every use, so moving it back
    // takes the face with it. On every monitor, also with only one (below).
    std::vector<long> liveGuests(const std::string& mon) {
        std::vector<long> out;
        // same rule on every screen, also with only one monitor.
        const int b = wsBase(mon);
        for (auto const& w : State::workspaceState()->workspaces()) {
            auto ws = w.lock();
            if (!ws || Hypr::wsSpecial(ws) || Hypr::wsNum(ws) < 1 || (Hypr::wsNum(ws) > b && Hypr::wsNum(ws) <= b + kSlots))
                continue;
            if (auto m = ws->m_monitor.lock(); m && m->m_name == mon)
                out.push_back(Hypr::wsNum(ws));
        }
        std::sort(out.begin(), out.end());
        if ((int)out.size() > kMaxFaces - kSlots)
            out.resize(kMaxFaces - kSlots);
        return out;
    }
    std::vector<long> guests(const std::string& mon) {
        // an open cube answers with the list it took when it opened (Glue opened()); closed: Hyprland's now
        if (auto M = monByName(mon))
            if (auto* c = cubeFor(M, false); c && c->m_guestsFrozen)
                return c->m_guests;
        return liveGuests(mon);
    }
    int faceOf(const std::string& mon, long id) {
        const int b = wsBase(mon), lim = faceLimit(mon);
        if (id > b && id <= b + lim)
            return (int)(id - b);
        const auto g = guests(mon);
        if (auto it = std::find(g.begin(), g.end(), id); it != g.end())
            return lim + 1 + (int)(it - g.begin());
        return kMaxFaces + (int)std::clamp<long>(id, 1, 1000000); // off the ring (> kMaxFaces); the clamp keeps it an int
    }
    long wsOf(const std::string& mon, int face) {
        const int lim = faceLimit(mon);
        if (face > lim) { // match CCube::wsOf: past the guest list is no workspace (0), never the next block
            const auto g = guests(mon);
            return face - lim <= (int)g.size() ? g[face - lim - 1] : 0;
        }
        return (long)wsBase(mon) + face;
    }

    void pointerMoved() { // Input hkUnified, only while a cube is open: the pointer may have crossed to another screen
        syncPointer();
    }

    void wheel(int d) { // Alt+wheel notch: a relative step; nothing outside the ring
        (void)relativeStep(d > 0 ? 1 : d < 0 ? -1 : 0);
    }

}
