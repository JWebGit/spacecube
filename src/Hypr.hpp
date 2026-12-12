#pragma once
// Hyprland 0.57 workspace identity (workspace/AbstractWorkspace.hpp): an id is a variant of a number or "special".
// The cube only knows numbered workspaces (its faces), so these helpers give the number, or -1 for a special or a
// named workspace, plus find / create by number. One place, so a later Hyprland change touches only this file.
#include <hyprland/src/workspace/HLWorkspace.hpp>
#include <hyprland/src/state/WorkspaceState.hpp>
#include <hyprland/src/state/workspace/State.hpp>
#include <hyprland/src/state/workspace/Query.hpp>
#include <cstdint>
#include <string>

namespace SpaceCube::Hypr {
    inline int64_t wsNum(const PHLWORKSPACE& w) { // the workspace number, -1 for none (special / named / null)
        if (!w)
            return -1;
        const auto n = w->numberedID();
        return n ? (int64_t)*n : -1;
    }
    inline bool wsSpecial(const PHLWORKSPACE& w) {
        return w && w->type() == ::Workspace::eWorkspaceType::SPECIAL;
    }
    inline PHLWORKSPACE wsFind(int64_t id) {
        if (id < 1)
            return nullptr;
        return State::workspaceState()->query().numbered(::Workspace::SWorkspaceNumberedID((uint32_t)id)).run();
    }
    // a new numbered workspace on monitor M. WHY no ready() here: Hyprland calls it after the switch to the new
    // workspace (ConfigActions.cpp changeWorkspace / moveToWorkspace), so its events see it set up; callers do the same.
    inline PHLWORKSPACE wsCreate(int64_t id, PHLMONITOR M) {
        if (id < 1 || !M)
            return nullptr;
        return State::workspaceState()->createNumbered(::Workspace::SWorkspaceNumberedID((uint32_t)id), M, std::to_string(id));
    }
}
