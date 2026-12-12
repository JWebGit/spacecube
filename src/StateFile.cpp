// SpaceCube: Omarchy's workspace block file, read safely (StateFile.hpp). BSD-3-Clause.
#include "StateFile.hpp"
#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace SpaceCube::StateFile {
    namespace {
        struct ScopedFd { // closes on every way out, also when the buffer allocation throws
            int fd = -1;
            ~ScopedFd() {
                if (fd >= 0)
                    ::close(fd);
            }
        };
    }

    const char* name(EResult r) {
        switch (r) {
            case EResult::OK: return "ok";
            case EResult::UNCHANGED: return "unchanged";
            case EResult::MISSING: return "missing";
            case EResult::NO_ACCESS: return "no access";
            case EResult::NOT_REGULAR: return "not a regular file";
            case EResult::TOO_BIG: return "too big";
            case EResult::READ_ERROR: return "read error";
            case EResult::TOO_MANY: return "too many entries";
        }
        return "?";
    }

    EResult parse(std::string_view text, std::map<std::string, int>& bases) {
        bases.clear();
        size_t pos = 0;
        while (pos < text.size()) {
            size_t end = text.find('\n', pos);
            if (end == std::string_view::npos)
                end = text.size();
            const std::string_view line = text.substr(pos, end - pos);
            pos                         = end + 1;
            const auto t1 = line.find('\t'), t2 = t1 == std::string_view::npos ? t1 : line.find('\t', t1 + 1);
            if (t1 == 0 || t2 == std::string_view::npos || t2 == t1 + 1 || line.find_first_not_of("0123456789") != t1 || t1 > 4)
                continue;
            int block = 0;
            for (size_t i = 0; i < t1; ++i)
                block = block * 10 + (line[i] - '0');
            bases[std::string{line.substr(t1 + 1, t2 - t1 - 1)}] = block * 10; // monitor-workspaces.lua SLOTS
            if (bases.size() > kMaxEntries) {
                bases.clear();
                return EResult::TOO_MANY;
            }
        }
        return EResult::OK;
    }

    EResult readBounded(const std::string& path, size_t maxBytes, bool followSymlinks, std::string& out, SStamp& now, const SStamp* last) {
        out.clear();
        now = {};
        // O_NONBLOCK: a FIFO or device never blocks the open or the read; O_NOFOLLOW (unless asked): a symlink is ELOOP
        ScopedFd f{::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOCTTY | (followSymlinks ? 0 : O_NOFOLLOW))};
        if (f.fd < 0) {
            switch (errno) {
                case ENOENT:
                case ENOTDIR: return EResult::MISSING;
                case EACCES:
                case EPERM: return EResult::NO_ACCESS;
                case ELOOP: return EResult::NOT_REGULAR;
                default: return EResult::READ_ERROR; // e.g. EMFILE, EIO: transient, no stamp, tried again next time
            }
        }
        struct stat st{};
        if (fstat(f.fd, &st) != 0)
            return EResult::READ_ERROR;
        const SStamp seen{st.st_dev, st.st_ino, st.st_size, st.st_mtim};
        if (!S_ISREG(st.st_mode)) {
            now = seen;
            return EResult::NOT_REGULAR;
        }
        if (st.st_size < 0 || (size_t)st.st_size > maxBytes) {
            now = seen;
            return EResult::TOO_BIG;
        }
        if (last && seen == *last) {
            now = seen;
            return EResult::UNCHANGED;
        }
        std::string buf(maxBytes + 1, '\0');
        size_t      got = 0;
        while (got < buf.size()) {
            const ssize_t n = ::read(f.fd, buf.data() + got, buf.size() - got);
            if (n == 0)
                break;
            if (n < 0) {
                if (errno == EINTR)
                    continue;
                return EResult::READ_ERROR; // EAGAIN included: never wait on the compositor thread; no stamp, retried
            }
            got += (size_t)n;
        }
        now = seen;
        if (got > maxBytes)
            return EResult::TOO_BIG;
        buf.resize(got);
        out = std::move(buf);
        return EResult::OK;
    }

    std::string xdgDir(const char* envName, const char* homeFallback) {
        const char* v = std::getenv(envName);
        if (v && v[0] == '/')
            return v;
        const char* hm = std::getenv("HOME");
        return std::string{hm ? hm : ""} + homeFallback;
    }

    EResult load(const std::string& path, const SStamp& last, SStamp& now, std::map<std::string, int>& bases) {
        bases.clear();
        std::string text;
        const auto  r = readBounded(path, kMaxBytes, false, text, now, &last);
        return r == EResult::OK ? parse(text, bases) : r;
    }
}
