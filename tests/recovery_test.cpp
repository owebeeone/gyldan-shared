#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>
#include <gyldan/files/memory.h>
#include <gyldan/journal/journal.h>
#include <gyldan/shared/recovery.h>
#include <gyldan/shared/replacement.h>
#include <gyldan/shared/replay_source.h>
#include <gyldan/shared/journal_adapter.h>
#include <gyldan/shared/unit_files.h>

namespace {
namespace b = gyldan::base;
namespace f = gyldan::files;
namespace c = gyldan::catalog;
namespace j = gyldan::journal;
namespace s = gyldan::shared;

void require(bool value, const char *message) {
    if (!value) {
        throw std::runtime_error(message);
    }
}

b::Uuid id(unsigned value) {
    b::Uuid::Bytes bytes{};
    bytes.back() = static_cast<std::uint8_t>(value);
    return b::Uuid::from_bytes(bytes);
}

j::TransactionId transaction(unsigned value) {
    return j::TransactionId::from_uuid(id(value));
}

struct Fixture {
    using Folder = f::MemoryFolders::folder;
    using File = Folder::file;
    using Lock = Folder::lock;
    using Traits = j::JournalTraits<File, Lock, f::FixedProcess, j::FileReopener<Folder>>;
    f::MemoryFolders folders;
    Folder folder = folders.make(f::FolderPath::from_native("shared-recovery"));
    f::FileName filename = f::FileName::from_native("history.jrnl");
    f::FixedProcess process = f::FixedProcess::identified_by(id(90));
    Lock lock{typename Lock::name_type{folder, f::FileName::from_native("writer.lock")}};
    std::unique_ptr<j::JournalWriter<Traits>> writer;
    std::optional<j::JournalPosition> beginning;
    std::vector<j::JournalPosition> ends;
    std::vector<j::TransactionId> ids;

    Fixture() {
        c::Catalog<c::CatalogTraits<Folder>> catalog(folder, j::kind_readers());
        const c::CommonHeader common{c::FileKind::journal(),
                                     gyldan::journal::format_version,
                                     c::CommonVersion::current(),
                                     c::DatabaseId::from_uuid(id(1)),
                                     c::FileId::from_uuid(id(10)),
                                     c::UnitId::from_uuid(id(1)),
                                     c::FileRole::root_journal,
                                     c::Coordinates::none(),
                                     {},
                                     {}};
        const c::NamingContext naming{c::DatabaseStem::from_text("history"),
                                      {common.database, common.unit, {}}};
        j::create_journal(catalog, naming, common, s::application_journal_header());
        writer = std::make_unique<j::JournalWriter<Traits>>(j::JournalWriter<Traits>::open(
            folder.open(filename), lock, process, j::FileReopener<Folder>{&folder, filename}));
        beginning = writer->position();
    }

    void commit(unsigned number, std::string_view value) {
        auto change = writer->begin(transaction(number));
        change.add(b::view_of(value));
        ends.push_back(change.commit(b::view_of(value)));
        ids.push_back(transaction(number));
    }

    s::RecoveryAnchor anchor(std::size_t index) const {
        return {index == 0 ? *beginning : ends.at(index - 1),
                index == 0 ? std::nullopt : std::optional(ids.at(index - 1)), ids.at(index)};
    }
};

// This source uses the real Journal reader, writer and Files barrier. Its
// boundary oracle is independently recorded at creation/commit; production
// ReplaySource delegates that proof to Journal's public saved-position verifier.
struct Source {
    Fixture &fixture;
    bool durable = false;
    bool fail_sync = false;
    bool grow_after_capture = false;
    unsigned captures = 0;
    unsigned barriers = 0;

    void prepare() {
        fixture.writer->prepare();
    }

    auto latest_transaction() const {
        return fixture.writer->last_commit();
    }

    bool latest_commit_follows(const j::JournalPosition &before,
                               std::optional<j::TransactionId> previous,
                               j::TransactionId own) const {
        const auto reader = j::JournalReader<Fixture::File>::open(
            fixture.folder.open(fixture.filename, {f::FileAccess::read_only}));
        return reader.latest_commit_follows(before, previous, own, fixture.writer->position());
    }

    auto beginning_position() const {
        return *fixture.beginning;
    }

    void verify_boundary(const j::JournalPosition &position,
                         std::optional<j::TransactionId> previous) const {
        if (!previous) {
            if (position != *fixture.beginning) {
                throw s::RecoveryRefused(s::RecoveryFault::journal_mismatch, position);
            }
            return;
        }
        for (std::size_t index = 0; index != fixture.ends.size(); ++index) {
            if (fixture.ends[index] == position && fixture.ids[index] == *previous) {
                return;
            }
        }
        throw s::RecoveryRefused(s::RecoveryFault::journal_mismatch, position);
    }

    auto capture(std::optional<j::JournalPosition> before) {
        ++captures;
        auto file = fixture.folder.open(fixture.filename, {f::FileAccess::read_only});
        auto result = before ? j::JournalReader<Fixture::File>::open_from(std::move(file), *before)
                             : j::JournalReader<Fixture::File>::open(std::move(file));
        if (grow_after_capture) {
            grow_after_capture = false;
            fixture.commit(4, "four");
        }
        return result;
    }

    void make_durable() {
        ++barriers;
        if (fail_sync) {
            throw std::runtime_error("input sync failed");
        }
        fixture.folder.open(fixture.filename).sync();
        durable = true;
    }
};

enum class Fail { none, dependency_three, apply_three, publish_two, after_publish_two };

template <class SourceType> struct Receiver {
    struct Candidate {
        j::TransactionId transaction;
        s::RecoveryAnchor anchor;
        std::string next;
        bool visible = false;
    };

    SourceType &source;
    std::vector<std::string> values{};
    std::optional<s::RecoveryAnchor> latest{};
    Fail fail = Fail::none;
    unsigned aborts = 0;
    unsigned preflighted = 0;
    unsigned represented_checks = 0;

    void verify_initial() const {
        require(values.empty(), "nonempty receiver used initial replay");
    }

    void verify_current(const s::RecoveryAnchor &anchor) const {
        require(latest == anchor, "current root does not represent the source checkpoint");
    }

    void verify_represented(const j::CommittedTransaction &change) {
        ++represented_checks;
        require(latest && latest->own == change.id, "represented attempt mismatch");
    }

    void validate_dependencies(const j::CommittedTransaction &change) const {
        if (fail == Fail::dependency_three && change.id == transaction(3)) {
            throw s::RecoveryRefused(s::RecoveryFault::missing_dependencies, change.end);
        }
    }

    void preflight(const j::CommittedTransaction &) {
        ++preflighted;
    }

    Candidate prepare(const j::CommittedTransaction &change,
                      const s::RecoveryAnchor &anchor) const {
        require(source.durable, "candidate prepared before input durability");
        require(change.records.size() == 1 && change.records.front() == change.commit_body,
                "fixture record/body differ");
        return {change.id, anchor, {}, false};
    }

    void apply(Candidate &candidate, const j::CommittedTransaction &change) const {
        require(source.durable, "model applied before input durability");
        if (fail == Fail::apply_three && change.id == transaction(3)) {
            throw std::runtime_error("model refuses third change");
        }
        candidate.next.assign(change.records.front().begin(), change.records.front().end());
    }

    void publish(Candidate &candidate) {
        if (fail == Fail::publish_two && candidate.transaction == transaction(2)) {
            throw std::runtime_error("publication refused before visibility");
        }
        values.push_back(candidate.next);
        latest = candidate.anchor;
        candidate.visible = true;
        if (fail == Fail::after_publish_two && candidate.transaction == transaction(2)) {
            throw std::runtime_error("snapshot capture failed after visibility");
        }
    }

    bool published(const Candidate &candidate) const noexcept {
        return candidate.visible;
    }

    void abort(Candidate &candidate) noexcept {
        ++aborts;
        candidate.next.clear();
    }
};

template <class Native> struct TrackedReplaySource {
    Native native;
    bool durable = false;

    void prepare() {
        native.prepare();
    }

    void verify_boundary(const j::JournalPosition &position,
                         std::optional<j::TransactionId> previous) {
        native.verify_boundary(position, previous);
    }

    auto latest_transaction() {
        return native.latest_transaction();
    }

    bool latest_commit_follows(const j::JournalPosition &before,
                               std::optional<j::TransactionId> previous, j::TransactionId own) {
        return native.latest_commit_follows(before, previous, own);
    }

    auto beginning_position() {
        return native.beginning_position();
    }

    auto capture(std::optional<j::JournalPosition> before) {
        return native.capture(std::move(before));
    }

    void make_durable() {
        native.make_durable();
        durable = true;
    }
};

void actual_native_adapter_source_checks_saved_identity_and_recovers() {
    Fixture fixture;
    fixture.commit(1, "one");
    fixture.commit(2, "two");
    fixture.commit(3, "three");
    using Adapter = s::JournalAdapter<Fixture::Traits>;
    auto adapter =
        Adapter::open(fixture.folder.open(fixture.filename), fixture.lock, fixture.process,
                      j::FileReopener<Fixture::Folder>{&fixture.folder, fixture.filename}, id(1));
    auto reads = [&] { return fixture.folder.open(fixture.filename, {f::FileAccess::read_only}); };
    TrackedReplaySource source{s::ReplaySource(adapter, reads)};
    Receiver receiver{source, std::vector<std::string>{"one"}, std::optional(fixture.anchor(0))};
    auto wrong = fixture.anchor(0);
    wrong.before = fixture.ends.front();
    wrong.previous = transaction(99);
    bool refused = false;
    try {
        s::catch_up(source, wrong, receiver);
    } catch (const std::exception &) {
        refused = true;
    }
    require(refused && receiver.values == std::vector<std::string>{"one"},
            "native boundary proof accepted the wrong preceding identity");
    const auto result = s::catch_up(source, receiver.latest, receiver);
    require(source.durable && result.anchor == fixture.anchor(2) &&
                receiver.values == std::vector<std::string>{"one", "two", "three"},
            "actual native source failed recovery");
    require(source.beginning_position() == *fixture.beginning, "native initial position changed");
}

void complete_and_incremental_recovery_use_native_positions() {
    Fixture fixture;
    fixture.commit(1, "one");
    fixture.commit(2, "two");
    fixture.commit(3, "three");
    Source source{fixture};
    Receiver receiver{source, {"one"}, fixture.anchor(0)};
    const auto result = s::catch_up(source, receiver.latest, receiver);
    require(result.disposition == s::RecoveryDisposition::brought_up_to_date,
            "catch-up was not reported");
    require(result.applied == s::AppliedChanges::none().next().next(), "wrong applied count");
    require(receiver.values == std::vector<std::string>{"one", "two", "three"},
            "wrong recovered model");
    require(receiver.latest == fixture.anchor(2) && result.anchor == receiver.latest,
            "native anchor lost");
    require(source.barriers == 1 && receiver.represented_checks == 1, "wrong boundary ordering");
    const auto captures = source.captures;
    const auto unchanged = s::catch_up(source, receiver.latest, receiver);
    require(unchanged.disposition == s::RecoveryDisposition::as_found &&
                source.captures == captures,
            "healthy recovery replayed journal records");
    Source fresh_source{fixture};
    Receiver fresh{fresh_source};
    s::catch_up(fresh_source, std::nullopt, fresh);
    require(fresh.values == receiver.values && fresh.latest == receiver.latest,
            "full replay differs from catch-up");
}

void all_dependencies_and_input_sync_precede_mutation() {
    for (const auto failure : {Fail::dependency_three, Fail::none}) {
        Fixture fixture;
        fixture.commit(1, "one");
        fixture.commit(2, "two");
        fixture.commit(3, "three");
        Source source{fixture};
        source.fail_sync = failure == Fail::none;
        Receiver receiver{source, {"one"}, fixture.anchor(0), failure};
        bool refused = false;
        try {
            s::catch_up(source, receiver.latest, receiver);
        } catch (const std::exception &) {
            refused = true;
        }
        require(refused && receiver.values == std::vector<std::string>{"one"},
                "preflight failure mutated model");
        require(receiver.aborts == 0, "candidate existed before preflight/barrier");
    }
}

void mismatch_is_not_repaired_by_applying_some_other_history() {
    Fixture fixture;
    fixture.commit(1, "one");
    fixture.commit(2, "two");
    Source source{fixture};
    Receiver receiver{source, {"one"}, fixture.anchor(0)};
    auto wrong = *receiver.latest;
    wrong.own = transaction(99);
    bool refused = false;
    try {
        s::catch_up(source, wrong, receiver);
    } catch (const s::RecoveryRefused &failure) {
        refused = failure.fault() == s::RecoveryFault::journal_mismatch;
    }
    require(refused && receiver.values == std::vector<std::string>{"one"} && source.barriers == 0,
            "mismatched own transaction changed the unit");
    wrong = *receiver.latest;
    wrong.before = fixture.ends.front();
    wrong.previous = transaction(99);
    refused = false;
    try {
        s::catch_up(source, wrong, receiver);
    } catch (const s::RecoveryRefused &) {
        refused = true;
    }
    require(refused && source.barriers == 0, "prior identity mismatch was ignored");
}

void latest_identity_does_not_hide_an_intervening_commit() {
    Fixture fixture;
    fixture.commit(1, "one");
    fixture.commit(2, "two");
    fixture.commit(3, "three");
    Source source{fixture};
    auto skipped = fixture.anchor(1);
    skipped.own = transaction(3);
    Receiver receiver{source, {"one", "three"}, skipped};
    bool refused = false;
    try {
        static_cast<void>(s::catch_up(source, receiver.latest, receiver));
    } catch (const s::RecoveryRefused &failure) {
        refused = failure.fault() == s::RecoveryFault::journal_mismatch &&
                  failure.position() == skipped.before;
    }
    require(refused && receiver.latest == skipped &&
                receiver.values == std::vector<std::string>{"one", "three"} &&
                source.barriers == 0 && receiver.preflighted == 0 && receiver.aborts == 0,
            "matching tail identity hid an intervening commit or touched the working copy");
}

void failed_candidate_keeps_good_prefix_and_retries_idempotently() {
    Fixture fixture;
    fixture.commit(1, "one");
    fixture.commit(2, "two");
    fixture.commit(3, "three");
    Source source{fixture};
    Receiver receiver{source, {"one"}, fixture.anchor(0), Fail::apply_three};
    bool failed = false;
    try {
        s::catch_up(source, receiver.latest, receiver);
    } catch (const std::runtime_error &) {
        failed = true;
    }
    require(failed && receiver.values == std::vector<std::string>{"one", "two"} &&
                receiver.aborts == 1,
            "failed candidate damaged a committed prefix");
    receiver.fail = Fail::none;
    source.durable = false;
    const auto retry = s::catch_up(source, receiver.latest, receiver);
    require(retry.applied == s::AppliedChanges::none().next() &&
                receiver.values == std::vector<std::string>{"one", "two", "three"},
            "retry duplicated represented change");
}

void visible_publication_failure_never_rolls_back_its_candidate() {
    Fixture fixture;
    fixture.commit(1, "one");
    fixture.commit(2, "two");
    fixture.commit(3, "three");
    Source source{fixture};
    Receiver receiver{source, {"one"}, fixture.anchor(0), Fail::after_publish_two};
    bool known = false;
    try {
        s::catch_up(source, receiver.latest, receiver);
    } catch (const s::PublishedRecoveryFailure &failure) {
        known = failure.anchor() == fixture.anchor(1);
        try {
            std::rethrow_exception(failure.cause());
        } catch (const std::runtime_error &error) {
            known =
                known && std::string(error.what()).find("after visibility") != std::string::npos;
        }
    }
    require(known && receiver.aborts == 0 &&
                receiver.values == std::vector<std::string>{"one", "two"},
            "visible publication was treated as rollback");
}

void captured_reader_never_chases_a_later_append() {
    Fixture fixture;
    fixture.commit(1, "one");
    fixture.commit(2, "two");
    fixture.commit(3, "three");
    Source source{fixture};
    source.grow_after_capture = true;
    Receiver receiver{source, {"one"}, fixture.anchor(0)};
    s::catch_up(source, receiver.latest, receiver);
    require(receiver.values == std::vector<std::string>{"one", "two", "three"},
            "replay chased a growing EOF");
    source.durable = false;
    s::catch_up(source, receiver.latest, receiver);
    require(receiver.values == std::vector<std::string>{"one", "two", "three", "four"},
            "later captured suffix was lost");
}

enum class ReplacementFailure {
    none,
    source,
    source_sync,
    begin,
    replay,
    validate,
    prepare,
    candidate_sync,
    predecessor_sync
};

struct ReplacementWorld {
    struct Candidate {
        std::vector<std::string> payload;
        bool durable = false;
        bool quarantined = false;
    };

    struct Activation {
        Activation() = default;
        Activation(Activation &&) = default;
        Activation(const Activation &) = delete;
    };

    const std::shared_ptr<const std::vector<std::string>> old_pin =
        std::make_shared<const std::vector<std::string>>(std::initializer_list<std::string>{"old"});
    std::vector<std::string> journal{"one", "two", "three"};
    ReplacementFailure failure = ReplacementFailure::none;
    bool unavailable = false;
    bool source_durable = false;
    bool old_replaced = false;
    bool new_active = false;
    unsigned quarantines = 0;

    void fail(ReplacementFailure point) const {
        if (failure == point) {
            throw std::runtime_error("replacement cut");
        }
    }

    void validate_source() const {
        fail(ReplacementFailure::source);
    }

    void make_source_durable() {
        fail(ReplacementFailure::source_sync);
        source_durable = true;
    }

    void mark_old_rebuilding() {
        require(source_durable, "replacement started before source sync");
        unavailable = true;
    }

    Candidate begin_candidate() const {
        fail(ReplacementFailure::begin);
        return {};
    }

    void replay(Candidate &candidate) const {
        require(unavailable && source_durable && !new_active,
                "candidate exposed during reconstruction");
        candidate.payload.push_back(journal.front());
        fail(ReplacementFailure::replay);
        candidate.payload = journal;
    }

    void validate_candidate(const Candidate &candidate) const {
        fail(ReplacementFailure::validate);
        require(candidate.payload == journal, "incomplete reconstruction");
    }

    Activation prepare_activation(const Candidate &) const {
        fail(ReplacementFailure::prepare);
        return {};
    }

    void make_candidate_durable(Candidate &candidate) const {
        fail(ReplacementFailure::candidate_sync);
        candidate.durable = true;
    }

    void mark_old_replaced(const Candidate &candidate) {
        require(candidate.durable, "predecessor replaced before candidate was durable");
        fail(ReplacementFailure::predecessor_sync);
        old_replaced = true;
    }

    void activate(Candidate &, Activation &&) noexcept {
        new_active = true;
        unavailable = false;
    }

    s::ReplacementOutcome completed(Candidate &) const noexcept {
        return s::ReplacementOutcome::activated;
    }

    void quarantine(Candidate &candidate) noexcept {
        candidate.quarantined = true;
        ++quarantines;
    }
};

void replacement_crash_cuts_never_expose_an_intermediate_state() {
    for (const auto point :
         {ReplacementFailure::source, ReplacementFailure::source_sync, ReplacementFailure::begin,
          ReplacementFailure::replay, ReplacementFailure::validate, ReplacementFailure::prepare,
          ReplacementFailure::candidate_sync, ReplacementFailure::predecessor_sync}) {
        ReplacementWorld world;
        world.failure = point;
        bool stopped = false;
        try {
            s::replace_unit(world);
        } catch (const std::runtime_error &) {
            stopped = true;
        }
        require(stopped && !world.new_active && !world.old_replaced,
                "failed replacement became active");
        require(*world.old_pin == std::vector<std::string>{"old"}, "retained old snapshot changed");
        const bool early =
            point == ReplacementFailure::source || point == ReplacementFailure::source_sync;
        require(world.unavailable != early, "availability transition was lost or premature");
    }
    ReplacementWorld world;
    require(s::replace_unit(world) == s::ReplacementOutcome::activated,
            "replacement did not complete");
    require(world.new_active && world.old_replaced && !world.unavailable && world.quarantines == 0,
            "replacement activation is inconsistent");
    require(*world.old_pin == std::vector<std::string>{"old"}, "activation rebound old pin");
}
} // namespace

int main() {
    try {
        complete_and_incremental_recovery_use_native_positions();
        all_dependencies_and_input_sync_precede_mutation();
        mismatch_is_not_repaired_by_applying_some_other_history();
        latest_identity_does_not_hide_an_intervening_commit();
        failed_candidate_keeps_good_prefix_and_retries_idempotently();
        visible_publication_failure_never_rolls_back_its_candidate();
        captured_reader_never_chases_a_later_append();
        actual_native_adapter_source_checks_saved_identity_and_recovers();
        replacement_crash_cuts_never_expose_an_intermediate_state();
    } catch (const std::exception &failure) {
        std::cerr << failure.what() << '\n';
        return 1;
    }
}
