#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <gyldan/engine/database.h>
#include <gyldan/shared/engine_recovery.h>
#include <gyldan/shared/replay_source.h>
#include <gyldan/shared/replacement.h>
#include <gyldan/shared/unit_files.h>
#include "support/heap_space.h"

namespace {
namespace b = gyldan::base;
namespace g = gyldan::generations;
namespace e = gyldan::engine;
namespace core = gyldan::core;
namespace s = gyldan::shared;
namespace c = gyldan::catalog;
namespace f = gyldan::files;
namespace j = gyldan::journal;
using Space = s::test_support::HeapSpace;

void require(bool value, const char *message) {
    if (!value) {
        throw std::runtime_error(message);
    }
}

const auto logical_id = b::Uuid::parse("00000000-0000-4000-8000-000000000901");

class HeapFactory {
  public:
    using Base = g::GenerationStore<Space>;
    using Storage = e::UnitStorage<Base>;

  private:
    struct Entry {
        Space space;
        std::shared_ptr<Base> store;
    };

    struct State {
        std::map<core::Uuid, Entry> units;
        bool private_build;

        explicit State(bool selected) : private_build(selected) {}
    };

    std::shared_ptr<State> state_;

  public:
    explicit HeapFactory(bool private_build = false)
        : state_(std::make_shared<State>(private_build)) {}

    Storage make(core::Uuid id) const {
        const auto found = state_->units.find(id);
        if (found != state_->units.end()) {
            return Storage(found->second.store);
        }
        auto space = state_->private_build ? Space::private_database(g::SegmentSize::smallest())
                                           : Space::database(g::SegmentSize::smallest());
        auto store = std::make_shared<Base>(space, g::HeapLock::Name{});
        state_->units.emplace(id, Entry{space, store});
        return Storage(std::move(store));
    }

    Space space(core::Uuid id) const {
        return state_->units.at(id).space;
    }
};

using Database = e::BasicDatabase<HeapFactory>;

struct Replacement {
    struct Candidate {
        HeapFactory factory{true};
        std::optional<Database> database;
    };

    HeapFactory old;
    std::vector<e::ChangeRecords> records;
    bool fail = false;

    void validate_source() const {
        require(!records.empty(), "empty logical input");
    }

    void make_source_durable() const {}

    void mark_old_rebuilding() {
        old.space(logical_id).mark_rebuilding();
    }

    Candidate begin_candidate() const {
        return {};
    }

    void replay(Candidate &candidate) const {
        Database fresh(logical_id, candidate.factory);
        Database::ReplayReceiver receiver(fresh);
        candidate.database = e::replay_changes(std::move(receiver), records);
        if (fail) {
            throw std::runtime_error("private rebuild cut");
        }
    }

    void validate_candidate(Candidate &candidate) const {
        require(candidate.factory.space(logical_id).availability() ==
                    gyldan::mapped::Availability::rebuilding,
                "private heap candidate became available during replay");
        auto session = candidate.database->open(b::CountingUuidSource{});
        require(session->get_handle("main").try_get_store("blob").has_value(),
                "heap replay lost final state");
    }

    auto prepare_activation(Candidate &candidate) const {
        return std::make_unique<Space>(candidate.factory.space(logical_id));
    }

    void make_candidate_durable(Candidate &) const {}

    void mark_old_replaced(Candidate &) {
        old.space(logical_id).mark_replaced();
    }

    void activate(Candidate &, std::unique_ptr<Space> activation) noexcept {
        activation->publish_ready();
    }

    void quarantine(Candidate &candidate) noexcept {
        if (candidate.database) {
            candidate.factory.space(logical_id).quarantine();
        }
    }

    Database completed(Candidate &candidate) const noexcept {
        return *candidate.database;
    }
};

void ordinary_heap_binding_and_private_rebuild() {
    HeapFactory factory;
    Database database(logical_id, factory);
    e::CaptureJournal journal;
    auto session = database.open(b::CountingUuidSource{}, journal);
    auto root = session->get_handle("main");
    for (unsigned round = 0; round < 8; ++round) {
        root.start_transaction();
        root.set_store("blob", core::Key::none(),
                       core::Value::string(std::string(20000, static_cast<char>('a' + round))));
        root.commit();
    }
    const auto fixed = root.at(root.version());
    const auto expected = fixed.try_get_store("blob");
    auto space = factory.space(logical_id);
    require(space.trust() == gyldan::mapped::Trust::trusted, "heap source began untrusted");
    unsigned sealed = 0;
    while (space.seal_next()) {
        ++sealed;
    }
    require(sealed != 0 &&
                space.check_seal(g::SegmentNumber::first()) == gyldan::mapped::SealCheck::matches,
            "heap provider did not retain exact seal requests");
    auto body = space.view(g::SegmentNumber::first()).base();
    body[4096] ^= std::byte{1};
    require(space.check_seal(g::SegmentNumber::first()) == gyldan::mapped::SealCheck::differs,
            "heap body corruption did not invalidate its seal");
    body[4096] ^= std::byte{1};
    space.set_boot(gyldan::files::BootIdentity::from_bytes(b::view_of("another heap boot")));
    require(space.trust() == gyldan::mapped::Trust::not_trusted,
            "heap reboot trusted old working bytes");
    Replacement failed{factory, journal.snapshot(), true};
    bool stopped = false;
    try {
        static_cast<void>(s::replace_unit(failed));
    } catch (const std::runtime_error &) {
        stopped = true;
    }
    require(stopped && space.availability() == gyldan::mapped::Availability::rebuilding,
            "failed heap rebuild reactivated the old working copy");
    require(fixed.try_get_store("blob") == expected,
            "failed heap rebuild changed retained old payload");
    Replacement successful{factory, journal.snapshot(), false};
    auto rebuilt = s::replace_unit(successful);
    auto reopened = rebuilt.open(b::CountingUuidSource{});
    require(reopened->get_handle("main").try_get_store("blob") == expected,
            "heap replacement did not replay the same model");
    require(fixed.try_get_store("blob") == expected,
            "heap replacement rebound an old captured view");
    require(space.standing() == gyldan::mapped::Standing::replaced,
            "old heap incarnation was not retired");
}

void memory_journal_power_loss_and_recovery_barrier() {
    // Real Catalog and native Journal framing, with ordinary heap segments.
    // The crash oracle retains only durable journal bytes; no OS file or
    // mapping, decoded history vector or replacement model is involved.
    f::MemoryFolders folders;
    auto folder = folders.make(f::FolderPath::from_native("heap-source"));
    const auto unit = c::UnitId::from_uuid(logical_id);
    const auto database_id = c::DatabaseId::from_uuid(logical_id);
    const c::CommonHeader common{
        c::FileKind::journal(),
        gyldan::journal::format_version,
        c::CommonVersion::current(),
        database_id,
        c::FileId::from_uuid(b::Uuid::parse("00000000-0000-4000-8000-000000000902")),
        unit,
        c::FileRole::root_journal,
        c::Coordinates::none(),
        {},
        {}};
    c::Catalog<c::CatalogTraits<f::MemoryFolder>> catalog(folder, j::kind_readers());
    const auto made = j::create_journal(
        catalog, {c::DatabaseStem::from_text("heap"), {database_id, unit, {}}}, common,
        s::application_journal_header());
    require(made.outcome == f::Creation::created, "memory journal was not created durably");
    const auto filename = made.name;
    auto process = std::make_shared<const f::FixedProcess>(
        f::FixedProcess::identified_by(b::Uuid::parse("00000000-0000-4000-8000-000000000903")));
    using Authority = s::Authority<f::MemoryFolder, f::FixedProcess>;
    using Binding = s::JournalBinding<f::MemoryFolder, Authority::Proof, f::FixedProcess>;
    HeapFactory live_factory;
    std::optional<core::Value> expected;
    std::optional<core::Version> expected_version;
    {
        Authority authority(folder, *process);
        auto lease = authority.unit(database_id, unit);
        const Binding binding{folder, filename, lease.proof_handle(), process};
        s::JournalRouter router([binding](core::Uuid selected) {
            require(selected == logical_id, "heap journal routed another unit");
            return binding;
        });
        Database live(logical_id, live_factory);
        auto session = live.open(b::CountingUuidSource{}, std::move(router));
        auto root = session->get_handle("main");
        root.start_transaction();
        root.set_store("payload", core::Key::none(), core::Value::string("durable heap value"));
        root.commit();
        expected = root.try_get_store("payload");
        expected_version = root.version();
        root.start_transaction();
        root.set_store("payload", core::Key::none(), core::Value::string("abandoned"));
        root.rollback();
    }
    const auto image = folder.crash_state().materialize({});
    const auto original = folder.open(filename, {f::FileAccess::read_only});
    const auto durable = image.bytes(original.physical());
    auto restarted = folders.make(f::FolderPath::from_native("heap-restarted"));
    require(restarted.create(filename, [&](f::MemoryFile &file) { file.append(durable); }) ==
                f::Creation::created,
            "durable crash image did not restore the source journal");
    // Discovery still uses the actual Catalog and Journal kind readers.
    auto selected = s::Discovery(restarted).select(s::DatabaseSelector::by_id(database_id));
    require(selected.root_journal().header == common,
            "memory restart changed logical source identity");
    Authority authority(restarted, *process);
    auto lease = authority.unit(database_id, unit);
    using Reopen = j::FileReopener<f::MemoryFolder>;
    using NativeTraits = j::JournalTraits<f::MemoryFile, Authority::Proof, f::FixedProcess, Reopen>;
    using Adapter = s::JournalAdapter<NativeTraits>;
    const auto source = [&] {
        auto adapter = Adapter::open(restarted.open(filename), lease.held_lock(), *process,
                                     Reopen{&restarted, filename}, logical_id);
        return s::ReplaySource(std::move(adapter), [restarted, filename]() mutable {
            return restarted.open(filename, {f::FileAccess::read_only});
        });
    };
    HeapFactory candidate_factory(true);
    auto storage = candidate_factory.make(logical_id);
    using Receiver = s::EngineRecoveryReceiver<HeapFactory>;
    {
        auto input = source();
        Receiver receiver(Database(logical_id, candidate_factory), storage, storage.latest(), unit,
                          {input.beginning_position(), {}}, Database::ReplayMode::fresh);
        auto control = restarted.open(filename);
        control.faults().fail_on(f::IoFault::sync_file, f::FailureOrdinal::at(1),
                                 std::make_error_code(std::errc::io_error));
        bool stopped = false;
        try {
            static_cast<void>(s::catch_up(input, receiver.represented(), receiver));
        } catch (const f::IoError &error) {
            stopped = error.fault() == f::IoFault::sync_file;
        }
        require(stopped && storage.latest().empty(),
                "recovery applied a heap change before source durability");
        control.faults().heal();
    }
    auto input = source();
    Receiver receiver(Database(logical_id, candidate_factory), storage, storage.latest(), unit,
                      {input.beginning_position(), {}}, Database::ReplayMode::fresh);
    const auto recovered = s::catch_up(input, receiver.represented(), receiver);
    auto rebuilt = receiver.finish();
    candidate_factory.space(logical_id).publish_ready();
    auto session = rebuilt.open(b::CountingUuidSource{});
    auto root = session->get_handle("main");
    require(recovered.applied != s::AppliedChanges::none() && expected_version &&
                root.version() == *expected_version && root.try_get_store("payload") == expected,
            "durable memory journal rebuilt a different heap state");
    require(live_factory.space(logical_id).standing() == gyldan::mapped::Standing::current,
            "private heap replay modified the old space's lifecycle");
}
} // namespace

int main() {
    try {
        ordinary_heap_binding_and_private_rebuild();
        memory_journal_power_loss_and_recovery_barrier();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
