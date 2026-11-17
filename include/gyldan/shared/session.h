// Session health is separate from unit readiness and retained snapshot ownership.
#pragma once
#include <atomic>
#include <memory>
#include <gyldan/core/cursor.h>
#include <gyldan/files/files.h>
#include <gyldan/shared/types.h>

namespace gyldan::shared {
enum class SessionPhase { healthy, stale_after_io_failure, replaced, closed };
enum class ViewUse { current, retained };

template <files::ProcessSource Process = files::SystemProcess>
class SessionControl : public std::enable_shared_from_this<SessionControl<Process>> {
    std::shared_ptr<const Process> process_;
    files::ProcessIdentity born_;
    Access access_;
    std::atomic<SessionPhase> phase_{SessionPhase::healthy};

    static files::ProcessIdentity identity(const std::shared_ptr<const Process> &process) {
        if (!process) {
            throw core::StateError(core::StateFault::no_provider);
        }
        return process->current();
    }

    void require_process() const {
        if (process_->current() != born_) {
            throw core::StateError(core::StateFault::forked_session);
        }
    }

    class ReadGuard final : public core::ViewGuard {
        std::shared_ptr<const SessionControl> owner_;
        ViewUse use_;

      public:
        ReadGuard(std::shared_ptr<const SessionControl> owner, ViewUse use)
            : owner_(std::move(owner)), use_(use) {}

        void check() const override {
            owner_->check_read(use_);
        }
    };

  public:
    explicit SessionControl(
        Access access, std::shared_ptr<const Process> process = std::make_shared<const Process>())
        : process_(std::move(process)), born_(identity(process_)), access_(access) {}

    SessionControl(const SessionControl &) = delete;
    SessionControl &operator=(const SessionControl &) = delete;

    SessionPhase phase() const {
        require_process();
        return phase_.load(std::memory_order_acquire);
    }

    Access access() const {
        require_process();
        return access_;
    }

    void check_read(ViewUse use = ViewUse::current) const {
        require_process();
        switch (phase_.load(std::memory_order_acquire)) {
        case SessionPhase::healthy: {
            return;
        }
        case SessionPhase::stale_after_io_failure: {
            if (use == ViewUse::retained) {
                return;
            }
            throw core::StateError(core::StateFault::stale_after_io_failure);
        }
        case SessionPhase::replaced: {
            if (use == ViewUse::retained) {
                return;
            }
            throw DatabaseRefused(Refusal::files_replaced);
        }
        case SessionPhase::closed: {
            throw core::StateError(core::StateFault::closed_handle);
        }
        }
    }

    void check_new_handle() const {
        check_read();
    }

    void check_write() const {
        check_read();
        if (access_ == Access::read_only) {
            throw core::StateError(core::StateFault::read_only);
        }
    }

    // Failure cleanup owns writer/open-lease release. This transition performs
    // no I/O or allocation and never reactivates an already closed session.
    void mark_stale() noexcept {
        auto expected = SessionPhase::healthy;
        phase_.compare_exchange_strong(expected, SessionPhase::stale_after_io_failure,
                                       std::memory_order_acq_rel);
    }

    void mark_replaced() {
        require_process();
        auto expected = SessionPhase::healthy;
        phase_.compare_exchange_strong(expected, SessionPhase::replaced, std::memory_order_acq_rel);
    }

    void close() {
        require_process();
        phase_.store(SessionPhase::closed, std::memory_order_release);
    }

    std::shared_ptr<const core::ViewGuard> guard(ViewUse use = ViewUse::retained) const {
        require_process();
        return std::make_shared<const ReadGuard>(this->shared_from_this(), use);
    }
};
} // namespace gyldan::shared
