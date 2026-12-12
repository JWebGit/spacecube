// SpaceCube lifecycle + status text. BSD-3-Clause.
#pragma once
#include <string>
namespace SpaceCube::Status {
    bool        init(); // drawing hooks + monitor listeners; false: the rendering hook is missing (nothing installed)
    void        setInert(const std::string& why); // shown first in the status text
    void        exit();
    std::string text(bool json); // hyprctl spacecube [j]: the version, and INERT with the reason
}
