#include <chrono>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <thread>
#include <gyldan/shared/seal_executor.h>

namespace {
namespace s = gyldan::shared;
namespace f = gyldan::files;
namespace b = gyldan::base;
namespace c = gyldan::catalog;
namespace m = gyldan::mapped;
const auto first_unit = c::UnitId::from_uuid(b::Uuid::parse("00000000-0000-4000-8000-000000000001"));
const auto second_unit = c::UnitId::from_uuid(b::Uuid::parse("00000000-0000-4000-8000-000000000002"));
const auto fixture_database_id = c::DatabaseId::from_uuid(first_unit.uuid());

void require(bool value, const char *message) {
    if (!value) {
        throw std::runtime_error(message);
    }
}

template <class Predicate> void eventually(Predicate &&predicate, const char *message) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!predicate()) {
        if (std::chrono::steady_clock::now() >= until) {
            throw std::runtime_error(message);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

struct Job {
    std::atomic<bool> pending{true};
    std::atomic<bool> replaced{false};
    std::atomic<bool> ready{true};
    std::atomic<bool> fail_once{false};
    std::atomic<bool> pause{false};
    std::atomic<bool> failing{false};
    std::atomic<unsigned> visits{0};
    std::atomic<unsigned> completed{0};
};

struct Space {
    std::shared_ptr<Job> job = std::make_shared<Job>();

    m::Standing standing() const {
        return job->replaced ? m::Standing::replaced : m::Standing::current;
    }

    m::Availability availability() const {
        return job->ready ? m::Availability::ready : m::Availability::rebuilding;
    }

    m::Trust trust() const {
        return m::Trust::trusted;
    }

    m::SealResult seal_next() {
        ++job->visits;
        while (job->pause.load()) {
            std::this_thread::yield();
        }
        if (job->failing || job->fail_once.exchange(false)) {
            throw f::IoError(f::IoFault::sync_file, std::make_error_code(std::errc::io_error),
                             f::IoSubject::system(f::SystemResource::address_space));
        }
        if (job->pending.exchange(false)) {
            ++job->completed;
            return {m::SealProgress::completed, {}, {}};
        }
        return {m::SealProgress::idle, {}, {}};
    }
};

using Executor = s::SealExecutor<Space, f::MemoryFolder, f::FixedProcess>;

struct Fixture {
    f::MemoryFolders folders;
    f::MemoryFolder folder = folders.make(f::FolderPath::from_native("seal-executor"));
    std::shared_ptr<const f::FixedProcess> process = std::make_shared<const f::FixedProcess>(
        f::FixedProcess::identified_by(b::Uuid::parse("00000000-0000-4000-8000-000000000003")));
};

void tickets_gate_independent_publications() {
    Fixture fixture;
    Executor executor(fixture.folder, fixture_database_id, fixture.process);
    Space early, late;
    auto first_ticket = executor.admit(first_unit, early);
    auto second_ticket = executor.admit(second_unit, late);
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    require(early.job->visits == 0 && late.job->visits == 0,
            "staged unpublished work reached the worker");
    first_ticket->finished();
    eventually([&] { return early.job->completed == 1; }, "published first unit did not seal");
    require(late.job->visits == 0, "another unit's completion released staged work");
    second_ticket->finished();
    eventually([&] { return late.job->completed == 1; },
               "second publication lost its staged context");
    first_ticket->finished();
    require(executor.failures().empty(), "healthy sealing fabricated background errors");
}

void exclusion_replacement_and_faults_are_background_only() {
    Fixture fixture;
    Executor executor(fixture.folder, fixture_database_id, fixture.process);
    s::Authority<f::MemoryFolder, f::FixedProcess> authority(fixture.folder, *fixture.process);
    auto exclusion = authority.unit(fixture_database_id, first_unit, c::LockPurpose::seal_job);
    Space delayed;
    auto ticket = executor.admit(first_unit, delayed);
    ticket->finished();
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    require(delayed.job->visits == 0, "worker ignored replacement's seal-job exclusion");
    delayed.job->replaced = true;
    exclusion.release();
    Space retry;
    retry.job->fail_once = true;
    auto recoverable = executor.admit(second_unit, retry);
    recoverable->finished();
    eventually([&] { return retry.job->completed == 1; },
               "failed seal job was not retained for retry");
    require(delayed.job->visits == 0, "retired working set was sealed by an old job");
    const auto failures = executor.failures();
    require(failures.size() == 1 && failures.front().unit == second_unit &&
                failures.front().stage == s::SealingStage::body_or_seal,
            "background failure lost its independent unit/phase diagnostic");
    bool exact = false;
    try {
        std::rethrow_exception(failures.front().cause);
    } catch (const f::IoError &error) {
        exact = error.fault() == f::IoFault::sync_file;
    }
    require(exact, "background retry replaced the original Files failure");
}

void drain_releases_only_finished_target_work() {
    Fixture fixture;
    Executor executor(fixture.folder, fixture_database_id, fixture.process);
    Space running, queued, unrelated;
    running.job->pause = true;
    running.job->failing = true;
    auto active = executor.admit(first_unit, running);
    auto waiting = executor.admit(first_unit, queued);
    auto other = executor.admit(second_unit, unrelated);
    active->finished();
    active.reset();
    try {
        eventually([&] { return running.job->visits.load() != 0; }, "worker never started");
        executor.drain(first_unit);
        require(running.job.use_count() > 1, "dropped running space");
        require(queued.job.use_count() > 1, "dropped unresolved space");
    } catch (...) {
        running.job->pause = false;
        throw;
    }
    running.job->pause = false;
    waiting->finished();
    waiting.reset();
    other->finished();
    eventually([&] {
        return running.job.use_count() == 1 && queued.job.use_count() == 1 &&
               unrelated.job->completed == 1;
    }, "target drain blocked another unit or retained a permanent failure");
    require(running.job->visits == 1 && queued.job->visits == 0, "retired work dispatched");
    try {
        executor.admit(first_unit, queued);
    } catch (const s::DatabaseRefused &error) {
        require(error.reason() == s::Refusal::busy, "wrong drain diagnostic");
        return;
    }
    throw std::runtime_error("executor admitted new target work");
}

void every_idle_handoff_makes_progress_without_another_publication() {
    Fixture fixture;
    Executor executor(fixture.folder, fixture_database_id, fixture.process);
    // Complete each job across a fresh empty-queue handoff. No later
    // publication is allowed to rescue a lost completion notification.
    for (unsigned handoff = 0; handoff != 128; ++handoff) {
        Space job;
        auto ticket = executor.admit(first_unit, job);
        std::thread completion([ticket] {
            ticket->finished();
            ticket->finished();
        });
        completion.join();
        eventually([&] { return job.job->completed == 1; },
                   "idle worker lost its only completion notification");
        require(job.job->completed == 1, "duplicate completion ran a seal job twice");
    }
}
} // namespace

int main() {
    try {
        drain_releases_only_finished_target_work();
        tickets_gate_independent_publications();
        exclusion_replacement_and_faults_are_background_only();
        every_idle_handoff_makes_progress_without_another_publication();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
