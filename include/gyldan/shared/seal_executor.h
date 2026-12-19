// Ordinary publication admits ownership before durability and releases only
// its own ticket after native cleanup. Disk sealing never runs on commit.
#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <thread>
#include <vector>
#include <gyldan/shared/authority.h>
#include <gyldan/shared/publication_work.h>
#include <gyldan/shared/sealing_failure.h>
#include <gyldan/shared/types.h>
#include <gyldan/mapped/types.h>

namespace gyldan::shared {
template <class Space, class Folder, files::ProcessSource Process = files::SystemProcess>
class SealExecutor {
    struct Diagnostics {
        log::Channel logger;
        std::mutex mutex;
        std::optional<SealingFailure> last;

        void record(UnitId unit, SealingStage stage, std::exception_ptr cause) noexcept {
            GYLDAN_LOG_ERROR(logger, "seal.failed", "handle", unit.uuid().text(), "stage", stage);
            try {
                std::lock_guard held(mutex);
                last.emplace(SealingFailure{unit, stage, std::move(cause)});
            } catch (...) { /* Background diagnostics cannot change a commit. */
            }
        }
    };
    struct State;

    struct Task final : PublicationWork {
        UnitId unit;
        Space space;
        std::weak_ptr<State> state;
        std::shared_ptr<Diagnostics> diagnostics;
        std::atomic<bool> complete{false};

        Task(UnitId owner, Space retained, std::shared_ptr<State> worker,
             std::shared_ptr<Diagnostics> errors)
            : unit(owner), space(std::move(retained)), state(std::move(worker)),
              diagnostics(std::move(errors)) {}

        void finished() noexcept override {
            try {
                if (const auto worker = state.lock(); worker && worker->same_process()) {
                    {
                        // The predicate and the transition to waiting share
                        // this mutex. An atomic flag alone can lose a notify
                        // between the worker's last check and its wait.
                        std::lock_guard held(worker->mutex);
                        complete.store(true, std::memory_order_release);
                    }
                    worker->wake.notify_one();
                }
            } catch (...) { /* Never acquire inherited mutexes to signal work. */
            }
        }
    };

    struct State {
        std::shared_ptr<const Process> process;
        files::ProcessIdentity born;
        Authority<Folder, Process> authority;
        DatabaseId database;
        log::Channel logger;
        std::mutex mutex;
        std::condition_variable wake;
        std::list<std::shared_ptr<Task>> tasks;
        std::map<UnitId, std::shared_ptr<Diagnostics>> diagnostics;
        std::set<UnitId> draining;
        bool stop = false;

        State(Folder folder, DatabaseId owner, std::shared_ptr<const Process> source)
            : process(std::move(source)), born(process->current()), authority(folder, *process),
              database(owner), logger(files::diagnostic_channel(folder, "shared")) {}

        bool same_process() const {
            return process->current() == born;
        }

        void check_process() const {
            if (!same_process()) {
                throw core::StateError(core::StateFault::forked_session);
            }
        }

        // Replacement holds this same seal-job authority before changing the
        // old working set. Workers never need a unit-writer/maintenance lock.
        bool run(Task &task) noexcept {
            try {
                check_process();
                GYLDAN_LOG_DEBUG(logger, "seal.started", "handle", task.unit.uuid().text());
                auto held = authority.unit(database, task.unit, catalog::LockPurpose::seal_job);
                if (task.space.standing() == mapped::Standing::replaced) {
                    return true;
                }
                if (task.space.availability() != mapped::Availability::ready) {
                    return false;
                }
                if (task.space.trust() != mapped::Trust::trusted) {
                    throw DatabaseRefused(Refusal::not_trusted, task.unit);
                }
                for (;;) {
                    const auto result = task.space.seal_next();
                    if (result.progress == mapped::SealProgress::idle) {
                        GYLDAN_LOG_DEBUG(logger, "seal.completed", "handle",
                                         task.unit.uuid().text());
                        return true;
                    }
                    if (result.progress == mapped::SealProgress::protection_failed) {
                        task.diagnostics->record(task.unit, SealingStage::file_protection,
                                                 result.protection_error);
                        return false;
                    }
                }
            } catch (const mapped::DatabaseRefused &error) {
                if (error.reason() == mapped::Refusal::publication_quarantined ||
                    error.reason() == mapped::Refusal::replaced) {
                    return true;
                }
                task.diagnostics->record(task.unit, SealingStage::body_or_seal,
                                         std::current_exception());
            } catch (const DatabaseRefused &error) {
                if (error.reason() != Refusal::busy) {
                    task.diagnostics->record(task.unit, SealingStage::body_or_seal,
                                             std::current_exception());
                }
            } catch (...) {
                task.diagnostics->record(task.unit, SealingStage::body_or_seal,
                                         std::current_exception());
            }
            return false;
        }

        void work() noexcept {
            try {
                check_process();
                std::unique_lock held(mutex);
                for (;;) {
                    wake.wait(held, [&] {
                        if (stop) {
                            return true;
                        }
                        for (const auto &task : tasks) {
                            if (task->complete.load(std::memory_order_acquire)) {
                                return true;
                            }
                        }
                        return false;
                    });
                    if (stop) {
                        return;
                    }
                    bool retry = false;
                    for (auto item = tasks.begin(); item != tasks.end();) {
                        if (!(*item)->complete.load(std::memory_order_acquire)) {
                            ++item;
                            continue;
                        }
                        auto task = *item;
                        bool done = draining.contains(task->unit);
                        if (!done) {
                            held.unlock();
                            done = run(*task);
                            held.lock();
                            done = done || draining.contains(task->unit);
                        }
                        if (stop) {
                            return;
                        }
                        if (done) {
                            item = tasks.erase(item);
                        } else {
                            retry = true;
                            ++item;
                        }
                    }
                    if (retry) {
                        wake.wait_for(held, std::chrono::milliseconds(100), [&] { return stop; });
                    }
                }
            } catch (...) { /* An executor failure never changes logical durability. */
            }
        }
    };

    struct Runner {
        std::shared_ptr<State> state;
        std::thread thread;

        explicit Runner(std::shared_ptr<State> supplied)
            : state(std::move(supplied)), thread([owned = state] { owned->work(); }) {}
    };

    std::unique_ptr<Runner> runner_;

  public:
    SealExecutor(Folder folder, DatabaseId database, std::shared_ptr<const Process> process) {
        if (!process) {
            throw core::StateError(core::StateFault::no_provider);
        }
        runner_ = std::make_unique<Runner>(
            std::make_shared<State>(std::move(folder), database, std::move(process)));
    }

    SealExecutor(const SealExecutor &) = delete;
    SealExecutor &operator=(const SealExecutor &) = delete;

    ~SealExecutor() {
        if (!runner_) {
            return;
        }
        try {
            if (!runner_->state->same_process()) {
                // Only this child's copied ownership is detached. Joining or
                // destroying an inherited std::thread can block or terminate.
                static_cast<void>(runner_.release());
                return;
            }
            {
                std::lock_guard held(runner_->state->mutex);
                runner_->state->stop = true;
            }
            runner_->state->wake.notify_one();
            runner_->thread.join();
        } catch (...) {
            static_cast<void>(runner_.release());
        }
    }

    // Called after fencing new writer admission. Only the worker erases
    // tasks. Unfinished publication tickets still own their space until
    // their journal outcome is settled and finished() signals completion.
    void drain(UnitId unit) {
        auto state = runner_->state;
        state->check_process();
        {
            std::lock_guard held(state->mutex);
            state->draining.insert(unit);
        }
        state->wake.notify_one();
    }

    std::shared_ptr<PublicationWork> admit(UnitId unit, Space space) {
        auto state = runner_->state;
        state->check_process();
        std::lock_guard held(state->mutex);
        if (state->draining.contains(unit)) {
            throw DatabaseRefused(Refusal::busy, unit);
        }
        auto found = state->diagnostics.find(unit);
        if (found == state->diagnostics.end()) {
            auto diagnostics = std::make_shared<Diagnostics>();
            diagnostics->logger = state->logger;
            found = state->diagnostics.emplace(unit, std::move(diagnostics)).first;
        }
        GYLDAN_LOG_DEBUG(state->logger, "seal.scheduled", "handle", unit.uuid().text());
        auto task = std::make_shared<Task>(unit, std::move(space), state, found->second);
        state->tasks.push_back(task);
        return task;
    }

    std::vector<SealingFailure> failures() const {
        auto state = runner_->state;
        state->check_process();
        std::lock_guard held(state->mutex);
        std::vector<SealingFailure> result;
        for (const auto &[unit, diagnostics] : state->diagnostics) {
            static_cast<void>(unit);
            std::lock_guard errors(diagnostics->mutex);
            if (diagnostics->last) {
                result.push_back(*diagnostics->last);
            }
        }
        return result;
    }
};
} // namespace gyldan::shared
