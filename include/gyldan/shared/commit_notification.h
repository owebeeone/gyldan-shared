#pragma once
#include <gyldan/base/uuid.h>

#if defined(__APPLE__)
#include <iterator>
#include <notify.h>
#include <string>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <unistd.h>
#endif

namespace gyldan::shared::detail {
#if defined(__APPLE__)
// Like FSEvents, libnotify uses dispatch and must not run after fork
// before exec. P_EXEC also covers a library first loaded in the child.
inline bool can_notify() noexcept {
    static const pid_t owner = []() noexcept -> pid_t {
        const auto pid = ::getpid();
        int query[] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, pid};
        struct kinfo_proc process{};
        auto size = sizeof(process);
        if (::sysctl(query, std::size(query), &process, &size, nullptr, 0) != 0 ||
            size != sizeof(process) || (process.kp_proc.p_flag & P_EXEC) == 0) {
            return -1;
        }
        return pid;
    }();
    return owner == ::getpid();
}

// Darwin notifications are coalescing hints. No path, data, or version is
// transmitted. Readers must verify the version in their own catalog.
inline std::string commit_channel(const base::Uuid &unit) {
    return "org.gyldan.shared.commit." + unit.text();
}

inline void notify_commit(const base::Uuid &unit) noexcept {
    try {
        if (can_notify()) {
            static_cast<void>(::notify_post(commit_channel(unit).c_str()));
        }
    } catch (...) {
        // Even allocation failure must not turn a visible commit into an
        // error. Readers retain their periodic reconciliation.
    }
}
#else
inline void notify_commit(const base::Uuid &) noexcept {}
#endif
} // namespace gyldan::shared::detail
