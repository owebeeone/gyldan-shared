#include <array>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>
#include <gyldan/shared/journal_adapter.h>
#include <gyldan/shared/replay_source.h>
#include <gyldan/shared/unit_files.h>

namespace {
namespace b = gyldan::base;
namespace c = gyldan::catalog;
namespace f = gyldan::files;
namespace j = gyldan::journal;
namespace e = gyldan::engine;
namespace s = gyldan::shared;
namespace core = gyldan::core;

void require(bool condition, const char *message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

inline const auto fixture_unit = b::Uuid::parse("00000000-0000-4000-8000-000000000001");
inline const auto first_id = b::Uuid::parse("00000000-0000-4000-8000-000000000002");
inline const auto second_id = b::Uuid::parse("00000000-0000-4000-8000-000000000003");
inline const auto file_id = b::Uuid::parse("00000000-0000-4000-8000-000000000004");
inline const auto process_id = b::Uuid::parse("00000000-0000-4000-8000-000000000005");

struct Observed {
    std::optional<s::JournalFault> fault;
    bool stale = false;
};

struct Sink {
    std::shared_ptr<Observed> observed = std::make_shared<Observed>();

    void operator()(const s::JournalFault &fault) const noexcept {
        observed->fault = fault;
        observed->stale = observed->stale || fault.stale;
    }
};

struct ReadFile {
    f::MemoryFolder *folder;
    f::FileName name;

    f::MemoryFile operator()() const {
        return folder->open(name, {f::FileAccess::read_only});
    }
};

struct Fixture {
    using File = f::MemoryFile;
    using Folder = f::MemoryFolder;
    using Lock = f::MemoryLock;
    using Reopen = j::FileReopener<Folder>;
    using Traits = j::JournalTraits<File, Lock, f::FixedProcess, Reopen>;
    using Adapter = s::JournalAdapter<Traits, Sink>;
    static_assert(e::ChangeJournal<Adapter>);
    f::MemoryFolders folders;
    Folder folder = folders.make(f::FolderPath::from_native("shared-journal-adapter"));
    f::FileName filename = f::FileName::from_native("bridge.jrnl");
    f::FixedProcess process = f::FixedProcess::identified_by(process_id);
    Lock held{typename Lock::name_type{
        folder,
        f::FileName::from_native(std::string(c::lock_file_of(c::DatabaseId::from_uuid(fixture_unit),
                                                             c::UnitId::from_uuid(fixture_unit))
                                                 .text()))}};
    Sink sink;

    Fixture() {
        c::Catalog<c::CatalogTraits<Folder>> catalog(folder, j::kind_readers());
        c::CommonHeader common{c::FileKind::journal(),
                               gyldan::journal::format_version,
                               c::CommonVersion::current(),
                               c::DatabaseId::from_uuid(fixture_unit),
                               c::FileId::from_uuid(file_id),
                               c::UnitId::from_uuid(fixture_unit),
                               c::FileRole::root_journal,
                               c::Coordinates::none(),
                               {},
                               {}};
        const c::NamingContext naming{c::DatabaseStem::from_text("bridge"),
                                      {common.database, common.unit, {}}};
        require(j::create_journal(catalog, naming, common, s::application_journal_header()).outcome == f::Creation::created,
                "journal was not created");
    }

    Adapter adapter(b::ByteCount buffer = b::ByteCount::bytes(1)) {
        return Adapter::open(folder.open(filename), held, process, Reopen{&folder, filename},
                             fixture_unit, {buffer}, sink);
    }

    auto reader() {
        return j::JournalReader<File>::open(folder.open(filename, {f::FileAccess::read_only}));
    }

    auto body() const {
        return core::Commits::make(std::nullopt, core::ChangeNumber::before_first(), {}, {});
    }

    auto read_file() {
        return folder.open(filename, {f::FileAccess::read_only});
    }
};

void round_trip_and_saved_boundary() {
    Fixture fixture;
    auto adapter = fixture.adapter();
    auto attempt = adapter.begin(fixture_unit, first_id);
    const auto before = attempt.before();
    const auto published = s::JournalPublication::decode(attempt.publication_bytes());
    require(published.before == before && !published.previous,
            "opaque publication mark changed native beginning");
    require(!attempt.previous_transaction(), "initial journal invented a previous transaction");
    auto original_reader = fixture.reader();
    original_reader.verify_position(before, std::nullopt);
    require(before == original_reader.beginning_position(), "initial native mark was fabricated");
    const auto length = fixture.read_file().length();
    const auto root = core::Records::root(fixture_unit, "main");
    attempt.add(root);
    require(fixture.read_file().length() > length,
            "record was retained in an adapter buffer instead of streamed");
    require(attempt.make_durable(fixture.body()).durability == e::Durability::confirmed,
            "commit did not confirm");
    require(adapter.last_commit() == j::TransactionId::from_uuid(first_id),
            "latest native commit identity was lost");
    auto scan = fixture.reader();
    scan.verify_position(adapter.position(), j::TransactionId::from_uuid(first_id));
    bool rejected = false;
    try {
        scan.verify_position(adapter.position(), j::TransactionId::from_uuid(second_id));
    } catch (const j::JournalDamaged &) {
        rejected = true;
    }
    require(rejected, "saved position accepted another preceding transaction identity");
    rejected = false;
    try {
        original_reader.verify_position(adapter.position(), j::TransactionId::from_uuid(first_id));
    } catch (const j::InvalidPosition &) {
        rejected = true;
    }
    require(rejected, "old captured reader followed a later file end");
    std::vector<j::CommittedTransaction> committed;
    require(scan.for_each_committed([&](auto transaction) {
                    committed.push_back(std::move(transaction));
                }).end == j::JournalEnd::clean,
            "native round-trip was not clean");
    require(committed.size() == 1 && committed.front().records.size() == 1 &&
                committed.front().records.front() == root.encoded(),
            "Core owning record bytes changed across native adapter");
    auto next = adapter.begin(fixture_unit, second_id);
    require(next.before() == adapter.position() &&
                next.previous_transaction() == j::TransactionId::from_uuid(first_id),
            "next attempt did not retain the true native before mark and previous identity");
    next.add(core::Records::close(fixture_unit));
    next.rollback();
    auto aborted = fixture.reader();
    aborted.for_each_committed([](const auto &) {});
    require(aborted.outcome_of(j::TransactionId::from_uuid(second_id)) == j::Outcome::aborted,
            "rollback did not issue actual native abort");
    s::ReplaySource source(adapter, ReadFile{&fixture.folder, fixture.filename});
    source.prepare();
    source.verify_boundary(before, std::nullopt);
    source.make_durable();
    require(source.latest_transaction() == j::TransactionId::from_uuid(first_id),
            "replay source changed latest commit");
    require(source.beginning_position() == before, "replay source manufactured first position");
}

void staging_failure_is_known_noncommit_and_retains_cause() {
    Fixture fixture;
    auto adapter = fixture.adapter();
    auto attempt = adapter.begin(fixture_unit, first_id);
    auto file = fixture.folder.open(fixture.filename);
    const auto acknowledged = file.durable_bytes();
    file.faults().fail_after_bytes(f::IoFault::append, f::FailureOrdinal::at(1),
                                   b::ByteCount::bytes(3),
                                   std::make_error_code(std::errc::no_space_on_device));
    bool rejected = false;
    try {
        attempt.add(core::Records::root(fixture_unit, "main"));
    } catch (const e::JournalError &failure) {
        rejected = true;
        require(failure.phase() == e::JournalPhase::staging &&
                    failure.result().failure == e::JournalFailure::io,
                "staging failure lost Engine phase/cause");
        try {
            std::rethrow_exception(failure.result().cause);
        } catch (const f::IoError &error) {
            require(error.fault() == f::IoFault::append, "staging failure changed native fault");
        }
    }
    require(rejected && !fixture.sink.observed->stale &&
                adapter.health() == j::WriterHealth::stopped,
            "known staging failure stopped the whole session or left its native writer healthy");
    const auto fault = *adapter.last_failure();
    require(fault.phase == s::JournalPhase::staging &&
                fault.outcome.durability == e::Durability::refused,
            "record append failure acquired an unknown or committed outcome");
    try {
        std::rethrow_exception(fault.primary_error);
    } catch (const f::IoError &error) {
        require(error.fault() == f::IoFault::append, "original provider exception was lost");
    }
    attempt.rollback();
    file.heal();
    require(fixture.read_file().durable_bytes() == acknowledged,
            "failed streamed record changed acknowledged durable prefix");
    auto scan = fixture.reader();
    const auto ended = scan.for_each_committed(
        [](const auto &) { throw std::runtime_error("failed record committed"); });
    require(ended.end == j::JournalEnd::torn, "partial append was not diagnosed as torn");
    auto resumed = adapter.recover_after_staging_failure(
        first_id, fixture.held, fixture.process, Fixture::Reopen{&fixture.folder, fixture.filename},
        {b::ByteCount::bytes(1)});
    auto next = resumed.begin(fixture_unit, second_id);
    next.add(core::Records::root(fixture_unit, "main"));
    require(next.make_durable(fixture.body()).durability == e::Durability::confirmed &&
                adapter.health() == j::WriterHealth::stopped && !fixture.sink.observed->stale,
            "same-session recovery reused a stopped writer or failed to commit the next attempt");
}

void prepare_failure_is_typed_before_engine_attempt_exists() {
    Fixture fixture;
    auto file = fixture.folder.open(fixture.filename);
    file.append(b::view_of("incomplete-tail"));
    auto adapter = fixture.adapter();
    file.faults().fail_on(f::IoFault::length, f::FailureOrdinal::at(1),
                          std::make_error_code(std::errc::io_error));
    bool rejected = false;
    try {
        adapter.begin(fixture_unit, first_id);
    } catch (const e::JournalError &error) {
        require(error.phase() == e::JournalPhase::staging &&
                    error.result().durability == e::Durability::refused,
                "native prepare failure escaped Engine journal phase");
        try {
            std::rethrow_exception(error.result().cause);
        } catch (const f::IoError &native) {
            rejected = native.fault() == f::IoFault::length;
        }
    }
    require(rejected && !fixture.sink.observed->stale &&
                adapter.health() == j::WriterHealth::stopped,
            "known precommit prepare failure lost native cause or stopped the whole session");
}

void uncertain_commit_keeps_native_stage_and_cleanup() {
    Fixture fixture;
    auto adapter = fixture.adapter();
    auto seed = adapter.begin(fixture_unit, first_id);
    seed.add(core::Records::root(fixture_unit, "main"));
    seed.make_durable(fixture.body());
    const auto acknowledged = adapter.position();
    auto attempt = adapter.begin(fixture_unit, second_id);
    attempt.add(core::Records::close(fixture_unit));
    auto file = fixture.folder.open(fixture.filename);
    file.faults().fail_on(f::IoFault::sync_file, f::FailureOrdinal::at(1),
                          std::make_error_code(std::errc::io_error));
    const auto result = attempt.make_durable(fixture.body());
    require(result.durability == e::Durability::unknown && result.failure == e::JournalFailure::io,
            "failed native commit barrier was reported as definite refusal");
    const auto &fault = *adapter.last_failure();
    require(fault.phase == s::JournalPhase::committing &&
                fault.commit_stage == j::CommitStage::data_sync &&
                fault.cleanup == j::Cleanup::completed && fault.stale,
            "commit stage, successful cleanup or stale transition was lost");
    bool original = false;
    try {
        std::rethrow_exception(fault.error);
    } catch (const j::CommitOutcomeUnknown &error) {
        original = true;
        require(error.stage() == j::CommitStage::data_sync, "native unknown wrapper was changed");
    }
    require(original, "native unknown error was not retained");
    file.heal();
    auto scan = fixture.reader();
    scan.verify_position(acknowledged, j::TransactionId::from_uuid(first_id));
    std::vector<j::TransactionId> ids;
    scan.for_each_committed([&](const auto &transaction) { ids.push_back(transaction.id); });
    require(ids == std::vector<j::TransactionId>{j::TransactionId::from_uuid(first_id)},
            "failed sync lost acknowledged commit or invented a new one");
}

void partial_streamed_batch_can_never_commit() {
    Fixture fixture;
    auto adapter = fixture.adapter();
    auto attempt = adapter.begin(fixture_unit, first_id);
    auto file = fixture.folder.open(fixture.filename);
    file.faults().fail_after_bytes(f::IoFault::append, f::FailureOrdinal::at(2),
                                   b::ByteCount::bytes(3),
                                   std::make_error_code(std::errc::io_error));
    const std::array<core::Record, 2> records{core::Records::root(fixture_unit, "main"),
                                              core::Records::close(fixture_unit)};
    bool failed = false;
    try {
        attempt.add_batch(records);
    } catch (const e::JournalError &error) {
        failed = true;
        require(error.phase() == e::JournalPhase::staging &&
                    error.result().durability == e::Durability::refused,
                "partial streamed batch was not a definite noncommit");
    }
    require(failed && adapter.health() == j::WriterHealth::stopped,
            "partial streamed batch remained committable");
    bool refused = false;
    try {
        attempt.make_durable(fixture.body());
    } catch (const s::JournalAdapterStateError &error) {
        refused = error.reason() == s::JournalMisuse::attempt_failed;
    }
    require(refused, "failed streamed batch later obtained a commit");
    attempt.rollback();
    file.heal();
    auto reader = fixture.reader();
    const auto ended = reader.for_each_committed(
        [](const auto &) { throw std::runtime_error("partial batch became committed"); });
    require(ended.end == j::JournalEnd::torn, "partial batch tail was not bounded as torn");
}

void replay_budget_refusal_keeps_an_attempt_at_its_accepted_prefix() {
    Fixture fixture;
    auto adapter = fixture.adapter(b::ByteCount::kibibytes(64));
    auto attempt = adapter.begin(fixture_unit, first_id);
    const auto initial = core::Records::root(fixture_unit, "main");
    attempt.add(initial);
    const auto before = fixture.read_file().length();

    const auto limit = b::NumberAccess::raw(core::DecodeLimits{}.string_bytes);
    const auto large = core::Value::string(std::string(static_cast<std::size_t>(limit + 1), 'x'));
    const std::array batch{
        core::Records::close(fixture_unit),
        core::Records::set({fixture_unit, "text", core::Key::none()}, large),
    };
    bool refused = false;
    try {
        attempt.add_batch(batch);
    } catch (const core::ValueError &error) {
        refused = error.reason() == core::ValueFault::value_too_large;
    }
    require(refused && fixture.read_file().length() == before &&
                adapter.health() == j::WriterHealth::healthy,
            "a replay-incompatible record changed a healthy attempt");

    // Creation UUIDs still enter the general tree. Exercise the commit
    // guard independently of the record guard and direct decision reader.
    {
        std::vector<b::Uuid> creations;
        for (std::uint32_t i = 1; i <= 500000; ++i) {
            auto bytes = fixture_unit.bytes();
            bytes[13] = static_cast<std::uint8_t>(i >> 16);
            bytes[14] = static_cast<std::uint8_t>(i >> 8);
            bytes[15] = static_cast<std::uint8_t>(i);
            creations.push_back(b::Uuid::from_bytes(bytes));
        }
        const auto oversized = core::Commits::make(
            core::ChangeNumber::first(), core::ChangeNumber::before_first(),
            {{core::OperationNumber::first(), core::ReplayEffect::effective}}, creations);
        refused = false;
        try {
            attempt.make_durable(oversized);
        } catch (const core::ValueError &error) {
            refused = error.reason() == core::ValueFault::value_too_large;
        }
        require(refused && fixture.read_file().length() == before && !adapter.last_commit() &&
                    adapter.health() == j::WriterHealth::healthy,
                "a replay-incompatible commit changed a healthy attempt");
    }

    require(attempt.make_durable(fixture.body()).durability == e::Durability::confirmed,
            "default replay budget refusal stopped a healthy attempt");
    auto scan = fixture.reader();
    std::size_t commits = 0;
    scan.for_each_committed([&](const auto &committed) {
        ++commits;
        require(committed.records == std::vector<b::Bytes>{initial.encoded()},
                "a rejected batch changed the accepted records");
        static_cast<void>(core::decode_record(committed.records.front()));
        static_cast<void>(core::decode_commit(committed.commit_body));
    });
    require(commits == 1, "expected exactly one default-decodable commit");

    auto wide = adapter.begin(fixture_unit, second_id);
    const auto zero = core::ChangeNumber::before_first();
    wide.add(core::Records::begin(fixture_unit, core::Version::compose({fixture_unit, zero})));
    constexpr std::size_t count = 1024 * 129;
    const auto record = core::Records::set_store("hot", core::Key::none(),
                                                  core::Value::string("value"));
    const std::vector<core::Record> block(1024, record);
    std::vector<core::ReplayDecision> decisions;
    auto operation = core::OperationNumber::first();
    for (std::size_t i = 0; i < count; ++i) {
        if (i % block.size() == 0) {
            wide.add_batch(block);
        }
        decisions.push_back({operation, i + 1 == count ? core::ReplayEffect::effective
                                                       : core::ReplayEffect::dropped});
        operation = operation.next();
    }
    const auto body = core::Commits::make(core::ChangeNumber::first(), zero, decisions, {});
    require(wide.make_durable(body).durability == e::Durability::confirmed,
            "wide commit was rejected");
    auto reopened = fixture.reader();
    unsigned matches = 0;
    const auto ended = reopened.for_each_committed([&](const auto &committed) {
        if (committed.id == j::TransactionId::from_uuid(second_id)) {
            ++matches;
            const auto decoded = core::decode_commit(committed.commit_body);
            require(committed.records.size() == count + 1 && decoded.encoded() == body.encoded() &&
                        decoded.wire().decisions.size() == count &&
                        decoded.wire().decisions.back().effective,
                    "default reader could not replay the full decision table");
        }
    });
    require(ended.end == j::JournalEnd::clean && matches == 1, "missing or duplicate wide commit");
}

void native_batch_size_refusal_keeps_earlier_records_and_writes_nothing() {
    Fixture fixture;
    auto writer = j::JournalWriter<Fixture::Traits>::open(
        fixture.folder.open(fixture.filename), fixture.held, fixture.process,
        Fixture::Reopen{&fixture.folder, fixture.filename}, {b::ByteCount::bytes(1)});
    auto transaction = writer.begin(j::TransactionId::from_uuid(first_id));
    transaction.add(b::view_of("earlier"));
    const auto before = fixture.read_file().length();
    const b::Bytes oversize(static_cast<std::size_t>(b::NumberAccess::raw(j::largest_payload())));
    const std::array<b::ByteView, 2> batch{b::view_of("must-not-be-added"), oversize};
    bool refused = false;
    try {
        transaction.add_batch(batch);
    } catch (const j::TooLarge &) {
        refused = true;
    }
    require(refused && writer.health() == j::WriterHealth::healthy &&
                fixture.read_file().length() == before,
            "batch preflight partially changed a healthy native attempt");
    transaction.commit();
    auto scan = fixture.reader();
    scan.for_each_committed([&](const auto &committed) {
        require(committed.records ==
                    std::vector<b::Bytes>{b::Bytes{'e', 'a', 'r', 'l', 'i', 'e', 'r'}},
                "refused batch records leaked into later commit");
    });
}
} // namespace

int main() {
    try {
        round_trip_and_saved_boundary();
        staging_failure_is_known_noncommit_and_retains_cause();
        prepare_failure_is_typed_before_engine_attempt_exists();
        uncertain_commit_keeps_native_stage_and_cleanup();
        partial_streamed_batch_can_never_commit();
        replay_budget_refusal_keeps_an_attempt_at_its_accepted_prefix();
        native_batch_size_refusal_keeps_earlier_records_and_writes_nothing();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
