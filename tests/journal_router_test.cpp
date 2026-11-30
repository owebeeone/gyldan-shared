#include <iostream>
#include <stdexcept>
#include <gyldan/shared/journal_router.h>
#include <gyldan/shared/unit_files.h>

namespace {
namespace b = gyldan::base;
namespace c = gyldan::catalog;
namespace f = gyldan::files;
namespace j = gyldan::journal;
namespace e = gyldan::engine;
namespace s = gyldan::shared;
namespace core = gyldan::core;
const auto fixture_unit = b::Uuid::parse("00000000-0000-4000-8000-000000000011");
const auto fixture_file = b::Uuid::parse("00000000-0000-4000-8000-000000000012");
const auto fixture_process = b::Uuid::parse("00000000-0000-4000-8000-000000000013");
const auto first_attempt = b::Uuid::parse("00000000-0000-4000-8000-000000000014");
const auto next_attempt = b::Uuid::parse("00000000-0000-4000-8000-000000000015");
using Authority = s::Authority<f::MemoryFolder, f::FixedProcess>;
using Binding = s::JournalBinding<f::MemoryFolder, Authority::Proof, f::FixedProcess>;

void require(bool condition, const char *message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

struct Fixture {
    f::MemoryFolders folders;
    f::MemoryFolder folder = folders.make(f::FolderPath::from_native("shared-router"));
    f::FileName filename = f::FileName::from_native("router.jrnl");
    std::shared_ptr<const f::FixedProcess> process =
        std::make_shared<const f::FixedProcess>(f::FixedProcess::identified_by(fixture_process));
    Authority authority{folder, *process};

    Fixture() {
        c::Catalog<c::CatalogTraits<f::MemoryFolder>> catalog(folder, j::kind_readers());
        c::CommonHeader common{c::FileKind::journal(),
                               gyldan::journal::format_version,
                               c::CommonVersion::current(),
                               c::DatabaseId::from_uuid(fixture_unit),
                               c::FileId::from_uuid(fixture_file),
                               c::UnitId::from_uuid(fixture_unit),
                               c::FileRole::root_journal,
                               c::Coordinates::none(),
                               {},
                               {}};
        const c::NamingContext naming{c::DatabaseStem::from_text("router"),
                                      {common.database, common.unit, {}}};
        require(j::create_journal(catalog, naming, common, s::application_journal_header()).outcome == f::Creation::created,
                "journal creation failed");
    }

    auto lease() {
        return authority.unit(c::DatabaseId::from_uuid(fixture_unit),
                              c::UnitId::from_uuid(fixture_unit));
    }

    Binding binding(const Authority::Lease &lease) {
        return {folder, filename, lease.proof_handle(), process};
    }

    static auto body() {
        return core::Commits::make(std::nullopt, core::ChangeNumber::before_first(), {}, {});
    }
};

struct Watch {
    std::shared_ptr<bool> durable = std::make_shared<bool>(false);
    bool fail = false;

    void reached(s::Point point, c::UnitId id) const {
        require(point == s::Point::record_durable && id == c::UnitId::from_uuid(fixture_unit),
                "unexpected router event");
        *durable = true;
        if (fail) {
            throw std::runtime_error("stop after durable journal commit");
        }
    }
};

void borrowed_authority_owns_attempt_and_reacquires_fresh_writer() {
    Fixture fixture;
    auto lease = fixture.lease();
    auto owned = fixture.binding(lease);
    auto lookup = [owned](core::Uuid handle) {
        require(handle == fixture_unit, "router lookup nominated another unit");
        return owned;
    };
    Watch watch;
    s::JournalRouter router(lookup, s::IgnoreJournalFault{}, watch,
                            j::WriterOptions{b::ByteCount::bytes(1)});
    static_assert(e::ChangeJournal<decltype(router)>);
    auto attempt = router.begin(fixture_unit, first_attempt);
    auto moved_lease = std::move(lease);
    attempt.add(core::Records::root(fixture_unit, "main"));
    require(!*watch.durable, "durable hook fired on add");
    require(attempt.make_durable(Fixture::body()).durability == e::Durability::confirmed &&
                *watch.durable,
            "native writer/proof lifetime did not survive lease movement");
    const auto prior = attempt.adapter().position();
    moved_lease.release();
    bool released = false;
    try {
        router.begin(fixture_unit, next_attempt);
    } catch (const s::AuthorityRefused &) {
        released = true;
    }
    require(released, "released proof was cached as live writer authority");
    auto fresh_lease = fixture.lease();
    const auto fresh_binding = fixture.binding(fresh_lease);
    s::JournalRouter fresh([fresh_binding](core::Uuid) { return fresh_binding; });
    auto retry = fresh.begin(fixture_unit, next_attempt);
    require(retry.before() == prior &&
                retry.previous_transaction() == j::TransactionId::from_uuid(first_attempt),
            "fresh writer did not reopen the true native journal checkpoint");
    retry.rollback();
}

void failure_stales_shared_session_and_postdurable_hook_stays_confirmed() {
    Fixture fixture;
    auto lease = fixture.lease();
    const auto binding = fixture.binding(lease);
    auto control = std::make_shared<s::SessionControl<f::FixedProcess>>(s::Access::read_write,
                                                                        fixture.process);
    const s::SessionJournalSink sink{control};
    Watch stop;
    stop.fail = true;
    s::JournalRouter router([binding](core::Uuid) { return binding; }, sink, stop);
    auto attempt = router.begin(fixture_unit, first_attempt);
    attempt.add(core::Records::root(fixture_unit, "main"));
    bool confirmed = false;
    try {
        attempt.make_durable(Fixture::body());
    } catch (const e::JournalError &error) {
        confirmed = error.result().durability == e::Durability::confirmed &&
                    static_cast<bool>(error.result().cause);
    }
    require(confirmed && control->phase() == s::SessionPhase::stale_after_io_failure,
            "post-durability observer failure became an ordinary noncommit");
    auto reader = j::JournalReader<f::MemoryFile>::open(
        fixture.folder.open(fixture.filename, {f::FileAccess::read_only}));
    reader.for_each_committed([](const auto &) {});
    require(reader.outcome_of(j::TransactionId::from_uuid(first_attempt)) == j::Outcome::committed,
            "confirmed durable transaction was lost after observer failure");
}

void opening_failure_retains_native_cause_without_staling_session() {
    Fixture fixture;
    auto lease = fixture.lease();
    const auto binding = fixture.binding(lease);
    auto control = std::make_shared<s::SessionControl<f::FixedProcess>>(s::Access::read_write,
                                                                        fixture.process);
    const s::SessionJournalSink sink{control};
    s::JournalRouter router([binding](core::Uuid) { return binding; }, sink);
    fixture.folder.faults().fail_on(f::IoFault::open_file, f::FailureOrdinal::at(1),
                                    std::make_error_code(std::errc::io_error));
    bool rejected = false;
    try {
        router.begin(fixture_unit, first_attempt);
    } catch (const e::JournalError &error) {
        require(error.phase() == e::JournalPhase::staging &&
                    error.result().durability == e::Durability::refused &&
                    error.result().failure == e::JournalFailure::io,
                "opening failure lost definite precommit phase");
        try {
            std::rethrow_exception(error.result().cause);
        } catch (const f::IoError &native) {
            rejected = native.fault() == f::IoFault::open_file;
        }
    }
    require(rejected && control->phase() == s::SessionPhase::healthy,
            "known precommit opening failure lost its cause or stopped the whole session");
}

void staging_failure_releases_old_authority_and_resumes_same_router() {
    Fixture fixture;
    auto lease = fixture.lease();
    auto binding = fixture.binding(lease);
    auto control = std::make_shared<s::SessionControl<f::FixedProcess>>(s::Access::read_write,
                                                                        fixture.process);
    s::JournalRouter router([&](core::Uuid) { return binding; }, s::SessionJournalSink{control},
                            s::NoWatch{}, j::WriterOptions{b::ByteCount::bytes(1)});
    auto attempt = router.begin(fixture_unit, first_attempt);
    fixture.folder.open(fixture.filename)
        .faults()
        .fail_after_bytes(f::IoFault::append, f::FailureOrdinal::at(1), b::ByteCount::bytes(3),
                          std::make_error_code(std::errc::io_error));
    bool failed = false;
    try {
        attempt.add(core::Records::root(fixture_unit, "main"));
    } catch (const e::JournalError &error) {
        failed = error.phase() == e::JournalPhase::staging;
    }
    require(failed && control->phase() == s::SessionPhase::healthy,
            "staging append shut down the opened session");
    attempt.rollback();
    lease.release();
    auto next_lease = fixture.lease();
    binding = fixture.binding(next_lease);
    auto repairing_file = fixture.folder.open(fixture.filename);
    repairing_file.faults().fail_on(f::IoFault::sync_file, f::FailureOrdinal::at(1),
                                    std::make_error_code(std::errc::io_error));
    bool repair_failed = false;
    try {
        router.recover_after_staging_failure(fixture_unit, first_attempt);
    } catch (const e::JournalError &error) {
        require(error.phase() == e::JournalPhase::staging &&
                    error.result().durability == e::Durability::refused,
                "staging repair failure lost its precommit phase");
        try {
            std::rethrow_exception(error.result().cause);
        } catch (const f::IoError &native) {
            repair_failed = native.fault() == f::IoFault::sync_file;
        }
    }
    require(repair_failed && control->phase() == s::SessionPhase::healthy,
            "failed staging repair discarded its exact cause or stopped the opened session");
    repairing_file.heal();
    router.recover_after_staging_failure(fixture_unit, first_attempt);
    auto next = router.begin(fixture_unit, next_attempt);
    next.add(core::Records::root(fixture_unit, "main"));
    require(next.make_durable(Fixture::body()).durability == e::Durability::confirmed &&
                control->phase() == s::SessionPhase::healthy,
            "same router failed to commit after definite staging failure");
}
} // namespace

int main() {
    try {
        borrowed_authority_owns_attempt_and_reacquires_fresh_writer();
        failure_stales_shared_session_and_postdurable_hook_stays_confirmed();
        opening_failure_retains_native_cause_without_staling_session();
        staging_failure_releases_old_authority_and_resumes_same_router();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
