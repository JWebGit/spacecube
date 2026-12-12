// SpaceCube: Omarchy's workspace block file, read safely. BSD-3-Clause.
// WHY its own file without Hyprland: the read runs on the compositor thread, so it must never block or grow without
// bound (Omarchy plugin marketplace review, HANCORE-linux): one open with O_NOFOLLOW | O_NONBLOCK, fstat on that same
// descriptor (no stat / open race), only a regular file, at most kMaxBytes read, at most kMaxEntries lines kept.
// Anything refused falls back to "no file" (base 0 on every monitor, as without Omarchy). No Hyprland types, so
// unit/statefile-test.cpp checks it on its own.
#pragma once
#include <map>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <ctime>

namespace SpaceCube::StateFile {
    // Omarchy 4.6 writes one short line per monitor (a few dozen bytes). 64 KiB and 64 entries are far above any real
    // setup and small enough that a bad file costs nothing.
    constexpr size_t kMaxBytes   = 64 * 1024;
    constexpr size_t kMaxEntries = 64;

    enum class EResult { OK, UNCHANGED, MISSING, NO_ACCESS, NOT_REGULAR, TOO_BIG, READ_ERROR, TOO_MANY };
    const char* name(EResult r);

    // what the last read saw; a file with the same identity, size and mtime is not read again
    struct SStamp {
        dev_t    dev   = 0;
        ino_t    ino   = 0;
        off_t    size  = -2; // -2: nothing read yet / no file
        timespec mtime{};
        bool     operator==(const SStamp& o) const {
            return dev == o.dev && ino == o.ino && size == o.size && mtime.tv_sec == o.mtime.tv_sec && mtime.tv_nsec == o.mtime.tv_nsec;
        }
    };

    // "block<TAB>connector<TAB>identity" lines -> connector -> block * 10. Lines that are not that are skipped (the block
    // number has at most 4 digits so * 10 cannot overflow). More than kMaxEntries kept lines: TOO_MANY, empty map.
    EResult parse(std::string_view text, std::map<std::string, int>& bases);

    // THE bounded reader for small text files read on the compositor thread (Omarchy's block file, the theme's
    // colors.toml): open(O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOCTTY, plus O_NOFOLLOW unless followSymlinks), fstat on
    // that descriptor, a regular file only, at most maxBytes (one byte more read tells a file that grew). A FIFO or
    // device is refused at once, never waited on. out is filled only on OK; now as for load() below. With last given,
    // a file whose stamp equals it is not read (UNCHANGED).
    EResult readBounded(const std::string& path, size_t maxBytes, bool followSymlinks, std::string& out, SStamp& now, const SStamp* last = nullptr);

    // $XDG_STATE_HOME as the XDG Base Directory spec says: used only when set, non-empty and absolute;
    // otherwise $HOME + fallback (e.g. "/.local/state").
    std::string xdgDir(const char* envName, const char* homeFallback);

    // The block file: readBounded(path, kMaxBytes, no symlinks), then parse, unless its stamp equals last. bases is filled only on OK and left
    // empty on every refusal (the safe fallback); now is the stamp to remember (also for a refused file, so the same bad
    // file is not read again on every switch). MISSING, NO_ACCESS, READ_ERROR and a symlink refused at open (NOT_REGULAR) leave now empty, so the next
    // check tries again (a transient I/O error does not stick at base 0 until the file's mtime changes).
    EResult load(const std::string& path, const SStamp& last, SStamp& now, std::map<std::string, int>& bases);
}
