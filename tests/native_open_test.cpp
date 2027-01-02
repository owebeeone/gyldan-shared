#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <thread>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <sstream>
#include <tuple>
#include <gyldan/shared/native_open.h>
#include "support/native_read_fence.h"

namespace {
namespace s = gyldan::shared;
namespace f = gyldan::files;
namespace c = gyldan::catalog;
namespace b = gyldan::base;
namespace core = gyldan::core;
using Open = s::NativeOpen<>;
const auto database_uuid = b::Uuid::parse("00000000-0000-4000-8000-000000002101");
const auto root_uuid = b::Uuid::parse("00000000-0000-4000-8000-000000002102");

void require(bool value, const char *message) {
    if (!value) {
        throw std::runtime_error(message);
    }
}

template <class Action> void require_incomplete_assessment(Action &&action) {
    try {
        action();
    } catch (const core::StateError &error) {
        require(error.reason() == core::StateFault::migration_scan_incomplete,
                "assessment returned the wrong state reason");
        return;
    }
    throw std::runtime_error("assessment admitted a unit that needs ordinary admission");
}

const char *fixture_phase = "starting";

std::string inventory_difference(const std::vector<f::FileName> &before,
                                 const std::vector<f::FileName> &after) {
    auto added = after;
    std::vector<f::FileName> removed;
    for (const auto &name : before) {
        const auto found = std::ranges::find(added, name);
        if (found == added.end()) {
            removed.push_back(name);
        } else {
            added.erase(found);
        }
    }
    if (added.empty() && removed.empty()) {
        return {};
    }
    std::ostringstream result;
    result << "added=[";
    for (const auto &name : added) {
        result << name.native().generic_string() << ';';
    }
    result << "] removed=[";
    for (const auto &name : removed) {
        result << name.native().generic_string() << ';';
    }
    result << ']';
    return result.str();
}

void require_inventory(const std::vector<f::FileName> &before,
                       const std::vector<f::FileName> &after, std::string_view context) {
    if (const auto difference = inventory_difference(before, after); !difference.empty()) {
        throw std::runtime_error(std::string(context) + ": " + difference);
    }
}

struct ActivationState {
    std::vector<f::FileName> names;
    gyldan::mapped::RootIdentity identity;
    f::PhysicalFile physical;
    gyldan::mapped::RootHead head;
    gyldan::mapped::RootLineage lineage;
    s::WorkingAction action;
    s::WorkingNeed need;
    std::optional<gyldan::mapped::PhysicalRecoveryPhase> physical_recovery;
};

std::string activation_difference(const ActivationState &before, const ActivationState &after) {
    if (const auto names = inventory_difference(before.names, after.names); !names.empty()) {
        return names;
    }
    if (before.identity != after.identity) {
        return "prepared candidate database/unit/set/file identity changed";
    }
    return {};
}

void inventory_and_activation_checks_ignore_only_enumeration_order(
    const ActivationState &expected) {
    // Model a provider returning the same entries in reverse order on its
    // second enumeration. Files deliberately does not promise listing order.
    auto enumerate = [names = expected.names, count = 0]() mutable {
        auto result = names;
        if (count++ != 0) {
            std::ranges::reverse(result);
        }
        return result;
    };
    auto before = expected;
    auto after = expected;
    before.names = enumerate();
    after.names = enumerate();
    require(activation_difference(before, after).empty(),
            "directory order changed activation equivalence");
    require(!before.names.empty(), "activation inventory fixture was empty");
    auto changed = after;
    changed.names.pop_back();
    require(!activation_difference(before, changed).empty(),
            "removed entry escaped activation validation");
    changed = after;
    changed.names.push_back(changed.names.front());
    require(!activation_difference(before, changed).empty(),
            "added entry escaped activation validation");
    changed = after;
    changed.identity.set =
        c::WorkingSetId::from_uuid(b::Uuid::parse("00000000-0000-4000-8000-000000002110"));
    require(changed.identity != before.identity && !activation_difference(before, changed).empty(),
            "changed working-set identity escaped activation validation");
}

struct OpenProbe {
    std::optional<Open::Space> observed;
    bool fail_old_marked = false;
    bool require_unavailable = false;
    unsigned publications = 0;
};

struct OpenWatch {
    std::shared_ptr<OpenProbe> probe;

    void reached(s::Point point, s::UnitId) const {
        if (!probe) {
            return;
        }
        if ((point == s::Point::state_visible || point == s::Point::applying_change) &&
            probe->require_unavailable) {
            if (point == s::Point::state_visible) {
                ++probe->publications;
            }
            require(probe->observed &&
                        probe->observed->availability() == gyldan::mapped::Availability::rebuilding,
                    "catch-up exposed an intermediate model publication");
        }
        if (point == s::Point::old_files_marked && std::exchange(probe->fail_old_marked, false)) {
            throw std::runtime_error("interrupted before activation");
        }
    }
};

using WatchedOpen = s::NativeOpen<gyldan::mapped::MappedTraits<>, f::SystemProcess, OpenWatch>;

struct Fixture {
    std::filesystem::path path = std::filesystem::temp_directory_path() /
                                 ("shared-native-open-" + f::SystemUuidSource{}.next().text());
    f::DiskFolders folders;
    f::DiskFolders::folder folder = [&] {
        std::filesystem::create_directories(path);
        return folders.open(f::FolderPath::from_native(path));
    }();
    std::shared_ptr<const f::SystemProcess> process = std::make_shared<const f::SystemProcess>();

    auto context(s::Access access = s::Access::read_write) {
        return Open::Context{folder,
                             c::DatabaseId::from_uuid(database_uuid),
                             c::DatabaseStem::from_text("opening"),
                             c::UnitId::from_uuid(root_uuid),
                             process,
                             {},
                             {},
                             access,
                             {gyldan::generations::SegmentSize::smallest().bytes()},
                             {},
                             {}};
    }

    Fixture() {
        const auto supplied = context();
        Open::AuthorityType authority(folder, *process);
        auto lease = authority.unit(supplied.database, supplied.root);
        s::UnitFiles<Open::Space, f::DiskFolders::folder, f::SystemBoot, f::SystemUuidSource> files(
            folder, {}, {});
        static_cast<void>(files.create({supplied.stem, {supplied.database, supplied.root, {}}},
                                       lease.proof(), supplied.options));
    }

    ~Fixture() {
        try {
            const auto resolved = std::filesystem::weakly_canonical(path);
            const auto temporary =
                std::filesystem::weakly_canonical(std::filesystem::temp_directory_path());
            if (resolved.parent_path() != temporary ||
                !resolved.filename().string().starts_with("shared-native-open-")) {
                return;
            }
            for (const auto &name : folder.entries()) {
                folder.remove(name);
            }
            std::filesystem::remove_all(resolved);
        } catch (...) { /* Preserve the test result. */
        }
    }
};

ActivationState activation_state(Fixture &fixture) {
    auto inspection =
        s::UnitCatalog(fixture.folder, c::DatabaseId::from_uuid(database_uuid), f::SystemBoot{})
            .inspect(c::UnitId::from_uuid(root_uuid));
    const auto &selected = inspection.selected();
    const auto candidate = inspection.selection.lookup(selected.identity().file);
    require(candidate.state == c::LookupState::found && candidate.metadata,
            "activation candidate physical control was missing");
    return {fixture.folder.entries(),
            selected.identity(),
            candidate.metadata->physical,
            selected.head(),
            selected.lineage(),
            inspection.choice.action,
            inspection.choice.need,
            selected.physical_recovery() ? std::optional(selected.physical_recovery()->phase)
                                         : std::nullopt};
}

template <class Factory> auto router(const Factory &factory) {
    return s::JournalRouter([factory](core::Uuid unit) { return factory.journal_binding(unit); },
                            s::SessionJournalSink{factory.control()});
}

void empty_bootstrap_reopen_readonly_and_busy_publication() {
    Fixture fixture;
    fixture_phase = "empty open";
    auto opened = Open::open(fixture.context());
    require(opened.opened == s::Opened::as_found,
            "empty prepared database was not admitted as found");
    auto session = opened.engine.open(b::CountingUuidSource{}, router(opened.factory));
    fixture_phase = "ordinary bootstrap";
    auto root = session->get_handle("main");
    require(root.uuid() == root_uuid &&
                root.version().layers().front().change == core::ChangeNumber::first(),
            "first get_handle did not perform ordinary root/bootstrap publication");
    root.start_transaction();
    root.set_store("payload", core::Key::none(), core::Value::string("native"));
    root.commit();
    fixture_phase = "readonly open";
    auto readonly = Open::open(fixture.context(s::Access::read_only));
    auto reader = readonly.engine.open(b::CountingUuidSource{});
    require(reader->get_handle("main").try_get_store("payload", core::Key::none()) ==
                core::Value::string("native"),
            "read-only controller did not return the trusted publication");
    fixture_phase = "busy open";
    Open::AuthorityType authority(fixture.folder, *fixture.process);
    auto held =
        authority.unit(c::DatabaseId::from_uuid(database_uuid), c::UnitId::from_uuid(root_uuid));
    auto busy = Open::open(fixture.context());
    require(busy.opened == s::Opened::as_published,
            "busy trusted unit did not return its last publication");
    auto observing = busy.engine.open(b::CountingUuidSource{}, router(busy.factory));
    require(observing->get_handle("main").try_get_store("payload", core::Key::none()) ==
                core::Value::string("native"),
            "busy open exposed different data");
}

void journals_alone_rebuild_without_changing_logical_history() {
    Fixture fixture;
    fixture_phase = "source bootstrap";
    auto source = Open::open(fixture.context());
    auto session = source.engine.open(b::CountingUuidSource{}, router(source.factory));
    auto root = session->get_handle("main");
    root.start_transaction();
    root.set_store("payload", core::Key::none(), core::Value::string("replayed"));
    root.commit();
    const auto expected = root.version();
    auto selected = s::Discovery(fixture.folder).select();
    const auto journal = selected.root_journal();
    const auto before =
        fixture.folder.open(journal.name, {f::FileAccess::read_only})
            .read(b::ByteOffset::zero(),
                  fixture.folder.open(journal.name, {f::FileAccess::read_only}).length());
    source.resources->retire();
    const auto ordinary_reader = Open::open(fixture.context(s::Access::read_only));
    require(ordinary_reader.opened == s::Opened::as_published, "expected a read-only client");
    fixture_phase = "remove derived working files";
    for (const auto &item : selected.database().files()) {
        if (item.header.role == c::FileRole::unit_root ||
            item.header.role == c::FileRole::unit_segment) {
            fixture.folder.remove(item.name);
        }
    }
    fixture_phase = "apply configured pending records limit during rebuild";
    auto constrained = fixture.context();
    constrained.options.journal_pending_limits.record_bytes = 0;
    bool refused = false;
    try {
        static_cast<void>(Open::open(std::move(constrained)));
    } catch (const gyldan::journal::JournalLimit &error) {
        refused = error.fault() == gyldan::journal::LimitFault::pending_records;
    }
    require(refused, "journal-only rebuild ignored its pending record limit");
    fixture_phase = "rebuild from journals";
    auto rebuilt = Open::open(fixture.context());
    require(rebuilt.opened == s::Opened::rebuilt, "journal-only opening did not report rebuild");
    auto replayed = rebuilt.engine.open(b::CountingUuidSource{}, router(rebuilt.factory));
    const auto recovered = replayed->get_handle("main");
    require(recovered.uuid() == root_uuid && recovered.version() == expected &&
                recovered.try_get_store("payload", core::Key::none()) ==
                    core::Value::string("replayed"),
            "journal-only rebuild changed logical identity/version/value");
    const auto current = s::Discovery(fixture.folder).select().root_journal();
    auto file = fixture.folder.open(current.name, {f::FileAccess::read_only});
    require(file.read(b::ByteOffset::zero(), file.length()) == before,
            "rebuild rewrote logical journal history");
}

void incompatible_working_header_rebuilds_exclusively(c::FileRole incompatible_role) {
    Fixture fixture;
    const auto supplied = fixture.context();
    std::optional<core::Version> committed;
    {
        auto source = Open::open(supplied);
        auto session = source.engine.open(b::CountingUuidSource{}, router(source.factory));
        auto root = session->get_handle("main");
        root.start_transaction();
        root.set_store("payload", core::Key::none(), core::Value::string("format replay"));
        root.commit();
        committed = root.version();
    }
    fixture_phase = "install incompatible derived header";
    auto reader = std::optional(Open::open(fixture.context(s::Access::read_only)));
    const auto selection = s::Discovery(fixture.folder).select();
    const auto &entries = selection.database().files();
    const auto entry = std::ranges::find_if(entries, [&](const auto &file) {
        return file.header.role == incompatible_role;
    });
    require(entry != entries.end(), "fixture has no requested derived file");
    auto previous = entry->header;
    previous.version.major = c::MajorVersion::of(3);
    const auto journal = selection.root_journal();
    const auto read_journal = [&] {
        auto file = fixture.folder.open(journal.name, {f::FileAccess::read_only});
        return file.read(b::ByteOffset::zero(), file.length());
    };
    const auto before_journal = read_journal();
    const auto incompatible = [&] {
        auto file = fixture.folder.open(entry->name, {f::FileAccess::read_only});
        const auto kind = file.read(entry->layout.kind.from, entry->layout.kind.count);
        c::KindRegistry previous_registry;
        previous_registry.add({previous.kind, previous.version.major, entry->layout.kind.count,
                               entry->layout.kind.count, {previous.role}});
        const auto bytes = c::encode_header(previous, kind, previous_registry).bytes;
        const auto length = file.length();
        const auto replacement = fixture.folder.replace(entry->name, entry->physical,
                                                        [&](auto &draft) {
            draft.allocate(length);
            draft.write_at(b::ByteOffset::zero(), bytes);
        });
        require(replacement.outcome == f::Replacement::replaced,
                "could not install incompatible derived header");
        return bytes;
    }();
    const auto before_files = fixture.folder.entries();
    fixture_phase = "refuse incompatible working copy read-only";
    try {
        static_cast<void>(Open::open(fixture.context(s::Access::read_only)));
        throw std::runtime_error("read-only open admitted incompatible working files");
    } catch (const s::DatabaseRefused &error) {
        require(error.reason() == s::Refusal::unsupported_format, "wrong read-only refusal");
    }

    const auto require_busy_unchanged = [&] {
        try {
            static_cast<void>(Open::open(supplied));
            throw std::runtime_error("rebuilt while another client held open authority");
        } catch (const s::DatabaseRefused &error) {
            require(error.reason() == s::Refusal::busy, "wrong busy rebuild refusal");
        }
        require_inventory(before_files, fixture.folder.entries(), "busy format recovery");
        require(read_journal() == before_journal, "busy recovery wrote to the journal");
        auto file = fixture.folder.open(entry->name, {f::FileAccess::read_only});
        require(file.read(b::ByteOffset::zero(), b::ByteCount::bytes(incompatible.size())) ==
                    incompatible,
                "busy recovery changed the incompatible file");
    };
    fixture_phase = "refuse incompatible rebuild with an open read-only client";
    require_busy_unchanged();
    reader.reset();
    fixture_phase = "refuse incompatible rebuild with an open writable client";
    {
        Open::AuthorityType authority(fixture.folder, *fixture.process);
        auto other_client = authority.open(supplied.database);
        require_busy_unchanged();
    }

    fixture_phase = "rebuild incompatible working copy from journal";
    auto rebuilt = Open::open(supplied);
    require(rebuilt.opened == s::Opened::rebuilt, "format recovery did not report a rebuild");
    auto replayed = rebuilt.engine.open(b::CountingUuidSource{}, router(rebuilt.factory));
    const auto root = replayed->get_handle("main");
    require(root.uuid() == root_uuid && root.version() == *committed &&
                root.try_get_store("payload", core::Key::none()) ==
                    core::Value::string("format replay"),
            "format recovery changed committed identity, history, or value");
    require(read_journal() == before_journal, "format recovery changed the journal");
    const auto after = fixture.folder.entries();
    require(std::ranges::find(after, entry->name) == after.end(),
            "incompatible derived file survived successful activation");
    const auto reopened = Open::open(supplied);
    require(reopened.opened == s::Opened::as_found, "healthy reopen rebuilt again");
}

auto journal_info(Fixture &fixture) {
    return s::Discovery(fixture.folder).select().root_journal();
}

void damaged_model_anchor_rebuilds_same_boot_from_valid_journal() {
    namespace g = gyldan::generations;
    namespace m = gyldan::mapped;
    using Space = Open::Space;
    constexpr auto checked = g::Checking::checked;

    Fixture fixture;
    const auto supplied = fixture.context();
    fixture_phase = "seed same-boot anchor recovery";
    const auto [historical, expected] = [&] {
        auto found = Open::open(supplied);
        auto session = found.engine.open(b::CountingUuidSource{}, router(found.factory));
        auto root = session->get_handle("main");
        root.start_transaction();
        root.set_store("payload", core::Key::none(), core::Value::string("previous"));
        root.commit();
        auto before = root.version();
        root.start_transaction();
        root.set_store("payload", core::Key::none(), core::Value::string("committed"));
        root.commit();
        return std::pair{std::move(before), root.version()};
    }();

    const auto read_journal = [&] {
        auto file = fixture.folder.open(journal_info(fixture).name, {f::FileAccess::read_only});
        return file.read(b::ByteOffset::zero(), file.length());
    };
    const auto journal_before = read_journal();
    auto inspected = s::UnitCatalog(fixture.folder, supplied.database, f::SystemBoot{})
                         .inspect(supplied.root);
    const auto &selected = inspected.selected();
    require(inspected.choice.action == s::WorkingAction::use_current &&
                selected.boot_trust(supplied.boot.current()) == m::Trust::trusted,
            "fixture did not start with a same-boot current working set");

    fixture_phase = "damage the current descriptor's model anchor reference";
    const auto [segment, offset, descriptor] = [&] {
        auto space = Space::open(fixture.folder, selected.unit_spec(
            {supplied.stem, {supplied.database, supplied.root, selected.common().parents}}));
        const auto head = g::Snapshot<Space, checked>::latest(space);
        const auto location = head.descriptor();
        auto changed = *location;
        auto roots = changed.roots<Space, checked>(space.context_handle());
        const auto slot = g::RootSlot::at(0);
        const auto anchor = roots.at(slot);
        require(anchor && space.view(location.segment()).sealing() == g::Sealing::unsealed,
                "fixture had no unsealed descriptor with a model anchor");
        // Keep the original segment, but point well past the file's mapped bytes.
        roots.set(slot, g::SegmentPtr<std::byte, Space, checked>::at(
                            space, anchor.segment(), b::ByteOffset::at(std::uint64_t{1} << 40)));
        changed.initialize(head.generation(),
                           changed.previous<Space, checked>(space.context_handle()),
                           head.allocation_mark(), roots);
        return std::tuple{location.segment(), location.offset(), changed};
    }();
    const auto &files = inspected.selection.database().files();
    const auto target = std::ranges::find_if(files, [&](const auto &known) {
        const auto &header = known.header;
        return header.unit == supplied.root &&
               header.coordinates.working_set() == selected.identity().set &&
               header.coordinates.segment_number().value_or(c::SegmentNumber::of(0)) ==
                   c::SegmentNumber::of(b::NumberAccess::raw(segment));
    });
    require(target != files.end(), "fixture could not locate the descriptor file");
    {
        auto file = fixture.folder.open(target->name);
        require(file.physical() == target->physical, "descriptor file identity changed");
        file.write_at(offset, b::ByteView(reinterpret_cast<const std::uint8_t *>(&descriptor),
                                         sizeof(descriptor)));
        file.sync();
    }

    const auto damaged_files = fixture.folder.entries();
    const auto expect_refusal = [&](Open::Context context) {
        try {
            static_cast<void>(Open::open(std::move(context)));
            throw std::runtime_error("published open accepted a damaged model anchor");
        } catch (const s::DatabaseRefused &error) {
            require(error.reason() == s::Refusal::not_trusted,
                    "damaged model anchor received the wrong refusal");
        }
        require_inventory(damaged_files, fixture.folder.entries(), "damaged anchor refusal");
        require(read_journal() == journal_before, "damaged anchor refusal rewrote the journal");
    };
    fixture_phase = "refuse damaged model anchor read-only";
    expect_refusal(fixture.context(s::Access::read_only));
    fixture_phase = "refuse damaged model anchor with a writer present";
    {
        Open::AuthorityType authority(fixture.folder, *fixture.process);
        auto held = authority.unit(supplied.database, supplied.root);
        expect_refusal(supplied);
    }

    fixture_phase = "rebuild same-boot working set after a damaged model anchor";
    auto rebuilt = Open::open(supplied);
    require(rebuilt.opened == s::Opened::rebuilt, "damaged anchor was admitted as found");
    auto session = rebuilt.engine.open(b::CountingUuidSource{}, router(rebuilt.factory));
    const auto recovered = session->get_handle("main");
    require(recovered.uuid() == root_uuid && recovered.version() == expected &&
                recovered.try_get_store("payload") == core::Value::string("committed") &&
                recovered.at(historical).try_get_store("payload") == core::Value::string("previous"),
            "anchor recovery changed the committed identity, version, or values");
    require(read_journal() == journal_before, "anchor recovery rewrote the valid journal");
}

void normal_lifecycle_recovery() {
    namespace j = gyldan::journal;
    namespace d = s::detail;
    fixture_phase = "create normal nested publications";
    Fixture fixture;
    auto context = fixture.context();
    const auto leaf = [&] {
        auto source = Open::open(context);
        auto session = source.engine.open(f::SystemUuidSource{}, router(source.factory));
        auto root = session->get_handle("main");
        fixture_phase = "normal birth";
        auto child = root.create_handle(core::HandleMode::overlay);
        fixture_phase = "normal nested birth";
        auto nested = child.create_handle(core::HandleMode::cow);
        require(source.factory.structural_journal().inspect().pending().empty(),
                "live publication left an unsettled attempt");
        return nested.uuid();
    }();
    const auto operation = f::SystemUuidSource{}.next();
    {
        auto stale = Open::open(fixture.context(s::Access::read_only));
        auto prior = stale.engine.open(f::SystemUuidSource{});
        auto cached = prior->get_handle("main").children().at(0);
        require(cached.children().at(0).uuid() == leaf, "missing initial branch");
        fixture_phase = "persist a retirement with stale derived state";
        {
            using Reopen = j::FileReopener<f::DiskFolders::folder>;
            using Writer = j::JournalWriter<
                j::JournalTraits<f::DiskFolders::folder::file, Open::Proof, f::SystemProcess, Reopen>>;
            Open::AuthorityType authority(fixture.folder, *fixture.process);
            auto lease = authority.unit(context.database, context.root);
            const auto info = journal_info(fixture);
            auto writer = Writer::open(fixture.folder.open(info.name), lease.held_lock(), *fixture.process,
                                       Reopen{&fixture.folder, info.name});
            auto tx = writer.begin(j::TransactionId::from_uuid(f::SystemUuidSource{}.next()));
            tx.commit(d::StructuralIndex::deletion(leaf, operation, {}));
        }
        require(cached.children().empty(), "cached negative survived a new marker");
        try {
            static_cast<void>(cached.child_by_id(leaf));
            throw std::runtime_error("cached lookup bypassed retirement");
        } catch (const s::DatabaseRefused &error) {
            require(error.reason() == s::Refusal::handle_deleted, "cached lookup refusal");
        }
    }
    for (const auto mode : {s::Access::read_only, s::Access::read_write}) {
        fixture_phase = "reopen a marked nested child";
        auto result = Open::open(fixture.context(mode));
        auto session = result.engine.open(f::SystemUuidSource{}, router(result.factory));
        auto root = session->get_handle("main");
        auto branch = root.children().at(0);
        require(branch.children().empty(), "marked child visible");
        try {
            static_cast<void>(result.factory.open(leaf));
            throw std::runtime_error("opened retired leaf");
        } catch (const s::DatabaseRefused &error) {
            require(error.reason() == s::Refusal::handle_deleted, "wrong retirement refusal");
        }
        require(result.factory.structural_journal().inspect().deletions().at(leaf).operation == operation,
                "lost retirement identity");
    }
    fixture_phase = "rebuild survivor from journals alone";
    const auto selected = s::Discovery(fixture.folder).select();
    for (const auto &item : selected.database().files()) {
        if (item.header.role == c::FileRole::unit_root ||
            item.header.role == c::FileRole::unit_segment) {
            fixture.folder.remove(item.name);
        }
    }
    auto result = Open::open(context);
    auto session = result.engine.open(f::SystemUuidSource{}, router(result.factory));
    auto branch = session->get_handle("main").children().at(0);
    require(branch.children().empty(), "cold replay revived retired child");
    static_cast<void>(branch.create_handle(core::HandleMode::overlay));
    require(branch.children().size() == 1, "survivor birth failed");
}

void append_unpublished(Fixture &fixture, const core::Version &base, bool invalid = false,
                        bool torn_suffix = true) {
    namespace j = gyldan::journal;
    using Reopen = j::FileReopener<f::DiskFolders::folder>;
    using Writer = j::JournalWriter<
        j::JournalTraits<f::DiskFolders::folder::file, Open::Proof, f::SystemProcess, Reopen>>;
    Open::AuthorityType authority(fixture.folder, *fixture.process);
    auto lease =
        authority.unit(c::DatabaseId::from_uuid(database_uuid), c::UnitId::from_uuid(root_uuid));
    auto proof = lease.proof_handle();
    const auto info = journal_info(fixture);
    auto writer = Writer::open(fixture.folder.open(info.name), *proof, *fixture.process,
                               Reopen{&fixture.folder, info.name});
    const auto identity = b::Uuid::parse(invalid ? "00000000-0000-4000-8000-000000002104"
                                                 : "00000000-0000-4000-8000-000000002103");
    auto tx = writer.begin(j::TransactionId::from_uuid(identity));
    if (invalid) {
        tx.add(b::view_of("invalid logical Core record"));
    } else {
        tx.add(core::encode(core::Records::begin(root_uuid, base)));
        tx.add(core::encode(core::Records::set_store("payload", core::Key::none(),
                                                     core::Value::string("journal tail"))));
    }
    const auto prior = base.layers().front().change;
    const auto body = core::Commits::make(
        prior.next(), prior, {{core::OperationNumber::first(), core::ReplayEffect::effective}}, {});
    tx.commit(body.encoded());
    if (invalid && torn_suffix) {
        auto file = fixture.folder.open(info.name);
        file.append(b::view_of("torn suffix"));
        file.sync();
    }
}

void rollback_only_tail_does_not_require_seal_exclusion(bool sealed_prefix) {
    fixture_phase = "prepare rollback with externally excluded sealing";
    Fixture fixture;
    Open::AuthorityType authority(fixture.folder, *fixture.process);
    auto sealing = authority.unit(c::DatabaseId::from_uuid(database_uuid),
                                  c::UnitId::from_uuid(root_uuid), c::LockPurpose::seal_job);
    auto opened = Open::open(fixture.context());
    auto session = opened.engine.open(b::CountingUuidSource{}, router(opened.factory));
    auto root = session->get_handle("main");
    root.start_transaction();
    const auto definition = root.create_instance(
        core::builtins::property_id, "payload",
        {{"property_type", core::Key::none(), core::Value::string("bytes")}});
    const auto kind = root.create_instance(core::builtins::concept_id, "Binary");
    root.set(kind, "properties", core::Key::text("payload"), core::Value::reference(definition));
    const auto record = root.create_instance(kind, "");
    root.set(record, "payload", core::Key::none(), core::Value::bytes({0, 255, 128}));
    root.commit();
    if (sealed_prefix) {
        fixture_phase = "prepare physically sealed rollback prefix";
        for (unsigned round = 0; round != 4; ++round) {
            root.start_transaction();
            root.set_store("filler", core::Key::none(),
                           core::Value::string(std::string(20000, static_cast<char>('a' + round))));
            root.commit();
        }
        // Seal jobs are queued on the publishing Space, not a fresh mapping.
        auto sealer = opened.factory.open(root_uuid).begin();
        auto &space = sealer->space();
        for (;;) {
            const auto result = space.seal_next();
            require(result.progress != gyldan::mapped::SealProgress::protection_failed,
                    "rollback fixture could not protect its sealed prefix");
            if (result.progress == gyldan::mapped::SealProgress::idle) {
                break;
            }
        }
        require(!space.certificates().empty(), "rollback fixture had no physically sealed prefix");
        sealer->abort();
    }
    const auto before = root.version();
    root.start_transaction();
    bool refused = false;
    try {
        const auto capacity = b::NumberAccess::raw(
            gyldan::generations::SegmentSize::smallest().bytes());
        root.set(record, "payload", core::Key::none(),
                 core::Value::bytes(b::Bytes(static_cast<std::size_t>(capacity))));
        static_cast<void>(root.commit());
    } catch (const core::ValueError &error) {
        require(error.reason() == core::ValueFault::value_too_large,
                "oversized rollback fixture returned the wrong refusal");
        refused = true;
    }
    require(refused, "oversized rollback fixture admitted the bytes value");
    require(!root.transaction_info(), "refused commit retained its transaction");
    require(root.version() == before, "rollback changed the published capture");

    fixture_phase = "admit an abort-only tail while sealing is excluded";
    root.start_transaction();
    root.set(record, "payload", core::Key::none(), core::Value::bytes({}));
    root.commit();
    require(root.get(record, "payload") == core::Value::bytes({}),
            "post-rollback writer did not publish its value");

    fixture_phase = "preserve seal exclusion and torn abort-only input";
    auto journal = fixture.folder.open(journal_info(fixture).name);
    const auto clean_length = journal.length();
    journal.append(b::view_of("torn suffix"));
    const auto torn_length = journal.length();
    bool torn_busy = false;
    try {
        static_cast<void>(Open::open(fixture.context()));
    } catch (const s::DatabaseRefused &error) {
        require(error.reason() == s::Refusal::busy,
                "torn abort-only tail returned the wrong seal exclusion refusal");
        torn_busy = true;
    }
    require(torn_busy && journal.length() == torn_length,
            "torn abort-only input bypassed seal exclusion or was repaired before admission");
    journal.truncate(clean_length);

    fixture_phase = "preserve seal exclusion for actual committed catch-up";
    append_unpublished(fixture, root.version());
    bool busy = false;
    try {
        static_cast<void>(Open::open(fixture.context()));
    } catch (const s::DatabaseRefused &error) {
        require(error.reason() == s::Refusal::busy,
                "committed catch-up returned the wrong seal exclusion refusal");
        busy = true;
    }
    require(busy, "committed catch-up bypassed an external seal-job lease");
}

void durable_unpublished_tail_catches_up_and_preflight_precedes_repair() {
    Fixture fixture;
    auto original = Open::open(fixture.context());
    auto session = original.engine.open(b::CountingUuidSource{}, router(original.factory));
    auto root = session->get_handle("main");
    root.start_transaction();
    root.set_store("payload", core::Key::none(), core::Value::string("old publication"));
    root.commit();
    fixture_phase = "append durable unpublished tail";
    append_unpublished(fixture, root.version());
    require_incomplete_assessment(
        [&] { static_cast<void>(original.factory.open_for_migration_assessment(root.uuid())); });
    require(root.try_get_store("payload") == core::Value::string("old publication"),
            "assessment recovered an unpublished journal tail");
    auto readonly = Open::open(fixture.context(s::Access::read_only));
    auto old_view = readonly.engine.open(b::CountingUuidSource{});
    require(old_view->get_handle("main").try_get_store("payload") ==
                core::Value::string("old publication"),
            "read-only open replayed a durable unpublished transaction");
    fixture_phase = "native catch-up";
    auto caught_up = Open::open(fixture.context());
    require(caught_up.opened == s::Opened::brought_up_to_date,
            "unpublished tail was not caught up");
    auto current = caught_up.engine.open(b::CountingUuidSource{}, router(caught_up.factory));
    auto current_root = current->get_handle("main");
    require(current_root.try_get_store("payload") == core::Value::string("journal tail"),
            "catch-up lost journal facts");
    fixture_phase = "invalid source preflight";
    append_unpublished(fixture, current_root.version(), true);
    const auto info = journal_info(fixture);
    auto file = fixture.folder.open(info.name, {f::FileAccess::read_only});
    const auto before = file.read(b::ByteOffset::zero(), file.length());
    const auto names = fixture.folder.entries();
    bool refused = false;
    try {
        static_cast<void>(Open::open(fixture.context()));
    } catch (const s::DatabaseRefused &error) {
        refused = error.reason() == s::Refusal::journal_invalid;
    }
    require(refused, "invalid complete logical record was not refused");
    auto after = fixture.folder.open(info.name, {f::FileAccess::read_only});
    require(after.read(b::ByteOffset::zero(), after.length()) == before,
            "Journal.prepare repaired a tail before logical preflight refusal");
    require_inventory(names, fixture.folder.entries(),
                      "invalid logical source created replacement files");
    auto still_readonly = Open::open(fixture.context(s::Access::read_only));
    auto surviving = still_readonly.engine.open(b::CountingUuidSource{});
    require(surviving->get_handle("main").try_get_store("payload") ==
                core::Value::string("journal tail"),
            "invalid future source spoiled trusted published read-only state");
}

// Corrupt the first byte of the provider's body using Catalog's public
// boundary. This deliberately knows neither Journal's slot size nor its codec.
void tear_checkpoint(Fixture &fixture) {
    const auto info = journal_info(fixture);
    auto file = fixture.folder.open(info.name);
    auto byte = file.read(info.layout.body, b::ByteCount::bytes(1));
    require(byte.size() == 1, "checkpoint fault target was missing");
    byte.front() ^= 1;
    file.write_at(info.layout.body, byte);
    file.sync();
}

auto committed_source(Fixture &fixture) {
    using File = f::DiskFolders::folder::file;
    auto reader = gyldan::journal::JournalReader<File>::open(
        fixture.folder.open(journal_info(fixture).name, {f::FileAccess::read_only}));
    std::vector<gyldan::journal::CommittedTransaction> result;
    const auto ended =
        reader.for_each_committed([&](const auto &transaction) { result.push_back(transaction); });
    require(ended.end == gyldan::journal::JournalEnd::clean,
            "fixture source was not a complete native stream");
    return result;
}

void checkpoint_repair_requires_clean_complete_logical_preflight() {
    Fixture fixture;
    auto original = Open::open(fixture.context());
    auto session = original.engine.open(b::CountingUuidSource{}, router(original.factory));
    auto root = session->get_handle("main");
    root.start_transaction();
    root.set_store("payload", core::Key::none(), core::Value::string("checkpoint old"));
    root.commit();
    append_unpublished(fixture, root.version());
    const auto expected = committed_source(fixture);
    tear_checkpoint(fixture);
    fixture_phase = "repair clean torn checkpoint";
    auto repaired = Open::open(fixture.context());
    require(repaired.opened == s::Opened::brought_up_to_date,
            "clean checkpoint repair did not catch up its logical tail");
    auto current = repaired.engine.open(b::CountingUuidSource{}, router(repaired.factory));
    auto current_root = current->get_handle("main");
    require(current_root.try_get_store("payload") == core::Value::string("journal tail"),
            "checkpoint repair lost committed model facts");
    const auto actual = committed_source(fixture);
    require(actual.size() == expected.size(),
            "checkpoint repair changed committed transaction count");
    for (std::size_t index = 0; index < expected.size(); ++index) {
        require(actual[index].id == expected[index].id &&
                    actual[index].end == expected[index].end &&
                    actual[index].records == expected[index].records &&
                    actual[index].commit_body == expected[index].commit_body,
                "checkpoint repair rewrote native coordinates or logical payloads");
    }
    using File = f::DiskFolders::folder::file;
    auto trusted = gyldan::journal::JournalReader<File>::open(
        fixture.folder.open(journal_info(fixture).name, {f::FileAccess::read_only}));
    require(trusted.protection() == gyldan::journal::Protection::trusted,
            "checkpoint owner did not restore trusted publication slots");

    fixture_phase = "refuse invalid logical record before checkpoint repair";
    append_unpublished(fixture, current_root.version(), true, false);
    tear_checkpoint(fixture);
    const auto info = journal_info(fixture);
    auto damaged = fixture.folder.open(info.name, {f::FileAccess::read_only});
    const auto before = damaged.read(b::ByteOffset::zero(), damaged.length());
    const auto names = fixture.folder.entries();
    bool refused = false;
    try {
        static_cast<void>(Open::open(fixture.context()));
    } catch (const s::DatabaseRefused &error) {
        refused = error.reason() == s::Refusal::journal_invalid;
    }
    require(refused, "invalid logical source was repaired before refusal");
    auto after = fixture.folder.open(info.name, {f::FileAccess::read_only});
    require(after.read(b::ByteOffset::zero(), after.length()) == before,
            "logical checkpoint-repair refusal changed folder contents");
    require_inventory(names, fixture.folder.entries(),
                      "logical checkpoint-repair refusal changed folder contents");
}

void torn_data_with_untrusted_checkpoint_is_not_destructively_repaired() {
    Fixture fixture;
    auto original = Open::open(fixture.context());
    auto session = original.engine.open(b::CountingUuidSource{}, router(original.factory));
    auto root = session->get_handle("main");
    root.start_transaction();
    root.set_store("payload", core::Key::none(), core::Value::string("survives torn source"));
    root.commit();
    const auto info = journal_info(fixture);
    auto file = fixture.folder.open(info.name);
    file.append(b::view_of("interrupted native frame"));
    file.sync();
    tear_checkpoint(fixture);
    const auto before = file.read(b::ByteOffset::zero(), file.length());
    const auto names = fixture.folder.entries();
    fixture_phase = "refuse torn native data under untrusted checkpoint";
    bool refused = false;
    try {
        static_cast<void>(Open::open(fixture.context()));
    } catch (const gyldan::journal::JournalDamaged &) {
        refused = true;
    }
    require(refused, "untrusted checkpoint admitted destructive torn-data repair");
    require(file.read(b::ByteOffset::zero(), file.length()) == before,
            "torn native source refusal changed its bytes or names");
    require_inventory(names, fixture.folder.entries(),
                      "torn native source refusal changed its bytes or names");
    auto readonly = Open::open(fixture.context(s::Access::read_only));
    auto published = readonly.engine.open(b::CountingUuidSource{});
    require(published->get_handle("main").try_get_store("payload") ==
                core::Value::string("survives torn source"),
            "torn journal checkpoint spoiled a trusted read-only working copy");
}

void selected_child_rebuild_preserves_parent_and_unrelated_units() {
    Fixture fixture;
    fixture_phase = "create child source";
    auto source = Open::open(fixture.context());
    auto session = source.engine.open(b::CountingUuidSource{}, router(source.factory));
    auto root = session->get_handle("main");
    auto child = root.create_handle(core::HandleMode::overlay);
    child.start_transaction();
    child.set_store("child-value", core::Key::none(), core::Value::string("child replay"));
    child.commit();
    const auto child_version = child.version();
    const auto parent_version = root.version();
    source.resources->retire();
    fixture_phase = "assess an unseen healthy child without admitting it for writes";
    {
        const auto context = fixture.context();
        Open::AuthorityType authority(fixture.folder, *fixture.process);
        auto held = authority.unit(context.database, c::UnitId::from_uuid(child.uuid()));
        auto observer = Open::open(context);
        const auto assessed = observer.factory.open_for_migration_assessment(child.uuid());
        const auto metadata = gyldan::engine::UnitMetadata<Open::Storage>::require(assessed.latest());
        require(metadata.definition.id == child.uuid() &&
                    metadata.change == child_version.layers().front().change,
                "assessment missed the child's exact committed view");
        require(observer.factory.opened().size() == 1,
                "assessment installed the child in the ordinary admission registry");
        core::MigrationCallbackScope callback;
        require(!observer.factory.open(root.uuid()).latest().empty(),
                "callback refused a read through admitted storage");
        const auto read = observer.factory.open(child.uuid());
        require(gyldan::engine::UnitMetadata<Open::Storage>::require(read.latest()).change ==
                    child_version.layers().front().change,
                "callback refused a healthy unseen child with an independent writer lease");
    }
    const auto inventory = s::Discovery(fixture.folder).select();
    const auto child_unit = c::UnitId::from_uuid(child.uuid());
    for (const auto &file : inventory.database().files_of(child_unit)) {
        if (file.header.role == c::FileRole::unit_root ||
            file.header.role == c::FileRole::unit_segment) {
            fixture.folder.remove(file.name);
        }
    }
    fixture_phase = "reopen healthy parent";
    auto opened = Open::open(fixture.context());
    require(opened.opened == s::Opened::as_found,
            "missing child cache forced parent reconstruction");
    auto current = opened.engine.open(b::CountingUuidSource{}, router(opened.factory));
    require(current->get_handle("main").version() == parent_version,
            "child loss changed parent publication");
    fixture_phase = "refuse an unseen child requiring recovery during assessment";
    const auto names = fixture.folder.entries();
    auto journal = fixture.folder.open(inventory.journal_chain(child_unit).front().journal.name,
                                       {f::FileAccess::read_only});
    const auto journal_before = journal.read(b::ByteOffset::zero(), journal.length());
    require_incomplete_assessment(
        [&] { static_cast<void>(opened.factory.open_for_migration_assessment(child.uuid())); });
    {
        core::MigrationCallbackScope callback;
        require_incomplete_assessment(
            [&] { static_cast<void>(opened.factory.open(child.uuid())); });
    }
    require(opened.factory.opened().size() == 1,
            "callback installed an unseen child requiring ordinary recovery");
    require_inventory(names, fixture.folder.entries(), "assessment changed working files");
    require(journal.read(b::ByteOffset::zero(), journal.length()) == journal_before,
            "assessment changed the child journal");
    fixture_phase = "selected child reconstruction";
    const auto repaired = current->get_handle("main").children().front();
    require(repaired.uuid() == child.uuid() && repaired.version() == child_version &&
                repaired.try_get_store("child-value") == core::Value::string("child replay"),
            "selected child did not recover its own journal over its recorded birth view");
    require(current->get_handle("main").version() == parent_version,
            "child rebuild republished parent logical state");
}

void overlay_name_collision_rebuilds_from_its_journal(bool rename) {
    Fixture fixture;
    fixture_phase = "commit overlay writes with colliding concept names";
    auto source = Open::open(fixture.context());
    auto session = source.engine.open(b::CountingUuidSource{}, router(source.factory));
    auto root = session->get_handle("main");
    auto child = root.create_handle(core::HandleMode::overlay);
    child.start_transaction();
    const auto child_concept = child.create_instance(core::builtins::concept_id, "Reused");
    child.commit();
    root.start_transaction();
    const auto root_concept = root.create_instance(core::builtins::concept_id, "Reused");
    root.commit();
    child.start_transaction();
    child.set_store("payload", core::Key::none(), core::Value::string("replayed"));
    child.commit();
    if (rename) {
        child.start_transaction();
        child.set(child_concept, "name", core::Key::none(), core::Value::string("Renamed"));
        child.commit();
    }

    const auto child_id = child.uuid();
    const auto version = child.version();
    source.resources->retire();
    const auto inventory = s::Discovery(fixture.folder).select();
    for (const auto &file : inventory.database().files_of(c::UnitId::from_uuid(child_id))) {
        if (file.header.role == c::FileRole::unit_root ||
            file.header.role == c::FileRole::unit_segment) {
            fixture.folder.remove(file.name);
        }
    }

    fixture_phase = "rebuild overlay from its journal";
    auto opened = Open::open(fixture.context());
    auto current = opened.engine.open(b::CountingUuidSource{}, router(opened.factory));
    const auto recovered = current->get_handle("main").children().front();
    require(recovered.uuid() == child_id && recovered.version() == version &&
                recovered.try_get_store("payload") == core::Value::string("replayed"),
            "child rebuild lost its committed write or version");
    require(recovered.find_concept("Reused") == (rename ? root_concept : child_concept) &&
                recovered.try_find_concept("Renamed") ==
                    (rename ? std::optional(child_concept) : std::nullopt),
            "child rebuild changed concept name resolution");
}

struct NativeSealedSeed {
    core::Version expected;
    core::Version parent;
    gyldan::mapped::RootIdentity root;
    f::PhysicalFile physical;
    f::PhysicalFile journal;
    b::ByteOffset first;
    b::ByteOffset last;
    std::vector<gyldan::mapped::SegmentCertificate> certificates;
    std::vector<std::pair<f::PhysicalFile, b::Bytes>> retained;
};

void changed_boot_retains_sealed_files_and_installs_live_physical_control(
    bool damage = false, bool truncated = false, bool child = false, bool bounded = false,
    unsigned damaged_members = 1, bool interrupted = false) {
    Fixture fixture;
    const auto seed = [&] {
        fixture_phase = "seed native sealed-prefix journal";
        auto original = Open::open(fixture.context());
        auto session = original.engine.open(b::CountingUuidSource{}, router(original.factory));
        auto journal = fixture.folder.open(journal_info(fixture).name, {f::FileAccess::read_only});
        const auto first = b::ByteOffset::at(b::NumberAccess::raw(journal.length()));
        auto parent = session->get_handle("main");
        const auto last = b::ByteOffset::at(b::NumberAccess::raw(journal.length()));
        auto root = child ? parent.create_handle(core::HandleMode::overlay) : parent;
        for (unsigned round = 0; round != 4; ++round) {
            root.start_transaction();
            root.set_store("payload", core::Key::none(),
                           core::Value::string(std::string(20000, static_cast<char>('a' + round))));
            root.commit();
        }
        auto native = original.factory.open(root.uuid()).native();
        auto space =
            Open::Space::open(fixture.folder, native.spec(), gyldan::mapped::Access::reader);
        const auto expected = root.version();
        const auto end =
            gyldan::generations::Snapshot<Open::Space>::latest(space).allocation_mark().segment();
        std::vector<gyldan::mapped::SegmentCertificate> certificates;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (std::chrono::steady_clock::now() < deadline) {
            certificates = space.certificates();
            if (certificates.size() + 1 >= b::NumberAccess::raw(end)) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        require(!certificates.empty() && certificates.size() + 1 >= b::NumberAccess::raw(end),
                "native sealing did not finish before simulated restart");
        auto selection = s::Discovery(fixture.folder).select();
        const auto old_root = selection.lookup(space.root_identity().file);
        require(old_root.state == c::LookupState::found, "native source root was missing");
        std::vector<std::pair<f::PhysicalFile, b::Bytes>> retained;
        for (const auto &certificate : certificates) {
            const auto known = selection.lookup(certificate.common.file);
            require(known.state == c::LookupState::found, "sealed source member was missing");
            auto file = fixture.folder.open(known.metadata->name, {f::FileAccess::read_only});
            retained.emplace_back(file.physical(), file.read(b::ByteOffset::zero(), file.length()));
        }
        original.resources->retire();
        return NativeSealedSeed{expected,
                                parent.version(),
                                space.root_identity(),
                                old_root.metadata->physical,
                                journal.physical(),
                                first,
                                last,
                                std::move(certificates),
                                std::move(retained)};
    }();
    if (damage) {
        require(seed.certificates.size() >= damaged_members,
                "repair fixture has too few sealed targets");
        for (unsigned index = 0; index < damaged_members; ++index) {
            const auto selected =
                s::Discovery(fixture.folder).select().lookup(seed.certificates[index].common.file);
            require(selected.state == c::LookupState::found, "sealed repair target was missing");
            std::filesystem::permissions(fixture.path / selected.metadata->name.native(),
                                         std::filesystem::perms::owner_write,
                                         std::filesystem::perm_options::add);
            auto file = fixture.folder.open(selected.metadata->name);
            if (truncated) {
                file.truncate(
                    b::ByteCount::bytes(b::NumberAccess::raw(selected.metadata->layout.body) + 8));
            } else {
                file.write_at(b::ByteOffset::at(8192), b::view_of("corrupted persistent contents"));
            }
            file.sync();
            file.make_read_only();
        }
    }
    const auto plain = fixture.context();
    const f::FixedBoot changed(
        f::BootIdentity::from_bytes(b::view_of("another native recovery boot")));
    const auto exercise = [&]<class Driver>(typename Driver::Context context) {
        fixture_phase = "restart at newest sealed publication";
        auto recovered = Driver::open(context);
        require(recovered.opened == s::Opened::rebuilt,
                "changed boot did not report sealed-prefix reconstruction");
        auto current = recovered.engine.open(b::CountingUuidSource{}, router(recovered.factory));
        auto current_parent = current->get_handle("main");
        auto current_root = child ? current_parent.children().front() : current_parent;
        require(!child || current_parent.version() == seed.parent,
                "child reconstruction republished its parent");
        require(current_root.version() == seed.expected &&
                    current_root.try_get_store("payload") ==
                        core::Value::string(std::string(20000, 'd')),
                "sealed-prefix reconstruction changed logical state");
        auto after = s::Discovery(fixture.folder).select();
        const auto new_root = after.lookup(seed.root.file);
        require(
            new_root.state == c::LookupState::found && new_root.metadata->physical != seed.physical,
            "sealed-prefix recovery did not replace its physical control at the same logical identity");
        for (std::size_t index = 0; index < seed.certificates.size(); ++index) {
            const auto found = after.lookup(seed.certificates[index].common.file);
            require(found.state == c::LookupState::found,
                    "retained seal changed logical file identity");
            auto file = fixture.folder.open(found.metadata->name, {f::FileAccess::read_only});
            const bool same_physical = file.physical() == seed.retained[index].first;
            require(
                same_physical == !(damage && index < damaged_members) &&
                    file.read(b::ByteOffset::zero(), file.length()) == seed.retained[index].second,
                "repair changed healthy sealed members or failed to recreate the exact target bytes");
        }
        fixture_phase = "fresh live writes after recovered control installation";
        auto following = Driver::open(context);
        auto reader = following.engine.open(b::CountingUuidSource{}, router(following.factory));
        current_root.start_transaction();
        current_root.set_store("after-recovery", core::Key::none(),
                               core::Value::string("canonical"));
        current_root.commit();
        auto reading_parent = reader->get_handle("main");
        auto reading_root = child ? reading_parent.children().front() : reading_parent;
        require(reading_root.try_get_store("after-recovery") == core::Value::string("canonical"),
                "post-recovery writer remained attached to an unlinked private control");
        if (child) {
            current_parent.start_transaction();
            current_parent.set_store("parent-after-child", core::Key::none(),
                                     core::Value::string("parent still current"));
            current_parent.commit();
            require(reading_parent.try_get_store("parent-after-child") ==
                        core::Value::string("parent still current"),
                    "child replacement made an unrelated root capture stale");
        }
    };
    if (bounded) {
        require(!child && !damage,
                "bounded checkpoint fixture must start from healthy sealed root");
        tear_checkpoint(fixture);
        auto fence = std::make_shared<native_fence::State>();
        fence->journal = seed.journal;
        fence->first = seed.first;
        fence->last = seed.last;
        using Traits = gyldan::mapped::MappedTraits<native_fence::Folder, native_fence::Mapping,
                                                    f::Reservation, f::FixedBoot>;
        // Main lifecycle discovery is independent of the sealed model cut.
        // Keep the original read prohibition throughout actual replay/repair.
        struct Watch {
            std::shared_ptr<native_fence::State> state;
            void reached(s::Point point, c::UnitId) {
                if (point == s::Point::lifecycle_scan_started) {
                    state->lifecycle = true;
                } else if (point == s::Point::lifecycle_scan_finished) {
                    state->lifecycle = false;
                }
            }
        };
        using Driver = s::NativeOpen<Traits, f::SystemProcess, Watch>;
        typename Driver::Context context{native_fence::Folder(plain.folder, fence),
                                         plain.database,
                                         plain.stem,
                                         plain.root,
                                         plain.process,
                                         changed,
                                         {},
                                         plain.access,
                                         plain.options,
                                         Watch{fence},
                                         {}};
        context.options.transaction_memory_bytes = b::ByteCount::zero();
        exercise.template operator()<Driver>(context);
        require(fence->scratch_files.load() > 0,
                "zero threshold did not page the native replay directory");
        require(!fence->lifecycle && fence->lifecycle_reads > 0,
                "missing independent lifecycle scan");
        require(fence->blocked.load(std::memory_order_relaxed) == 0,
                "sealed restart or slot repair read a pre-cut record frame");
    } else {
        using Traits = gyldan::mapped::MappedTraits<f::DiskFolders::folder, f::Mapping,
                                                    f::Reservation, f::FixedBoot>;
        using Driver = s::NativeOpen<Traits>;
        typename Driver::Context context{
            plain.folder, plain.database, plain.stem, plain.root, plain.process, changed, {},
            plain.access, plain.options,  {},         {}};
        if (interrupted) {
            auto probe = std::make_shared<OpenProbe>();
            probe->fail_old_marked = true;
            const auto prior = s::Discovery(fixture.folder).select().lookup(seed.root.file);
            require(prior.state == c::LookupState::found, "sealed recovery control was missing");
            auto prior_file = fixture.folder.open(prior.metadata->name, {f::FileAccess::read_only});
            const auto prior_snapshot = gyldan::mapped::inspect_root(prior_file, *prior.metadata);
            const auto spec = prior_snapshot.unit_spec(
                {plain.stem, {plain.database, plain.root, prior_snapshot.common().parents}});
            probe->observed =
                Open::Space::open(fixture.folder, spec, gyldan::mapped::Access::reader);
            probe->require_unavailable = true;
            using Interrupted = s::NativeOpen<Traits, f::SystemProcess, OpenWatch>;
            typename Interrupted::Context watched{
                plain.folder,  plain.database,   plain.stem, plain.root,
                plain.process, changed,          {},         plain.access,
                plain.options, OpenWatch{probe}, {}};
            fixture_phase = "interrupt sealed physical-control installation";
            bool stopped = false;
            try {
                static_cast<void>(Interrupted::open(watched));
            } catch (const std::runtime_error &error) {
                stopped = std::string_view(error.what()) == "interrupted before activation";
            }
            require(stopped && probe->publications != 0,
                    "sealed recovery did not reach the durable retirement boundary");
            const auto selected = s::Discovery(fixture.folder).select().lookup(seed.root.file);
            require(selected.state == c::LookupState::found,
                    "interrupted recovery lost its logical root");
            auto file = fixture.folder.open(selected.metadata->name, {f::FileAccess::read_only});
            const auto snapshot = gyldan::mapped::inspect_root(file, *selected.metadata);
            require(snapshot.physical_recovery() &&
                        snapshot.physical_recovery()->phase ==
                            gyldan::mapped::PhysicalRecoveryPhase::retiring &&
                        snapshot.availability() == gyldan::mapped::Availability::rebuilding,
                    "interrupted recovery did not retain typed unavailable retirement evidence");
        }
        exercise.template operator()<Driver>(context);
    }
}

void catchup_visibility_and_durable_activation_restart() {
    Fixture fixture;
    auto original = Open::open(fixture.context());
    auto session = original.engine.open(b::CountingUuidSource{}, router(original.factory));
    auto root = session->get_handle("main");
    root.start_transaction();
    root.set_store("payload", core::Key::none(), core::Value::string("before"));
    root.commit();
    auto native = original.factory.open(root_uuid).native();
    const auto initial_space =
        Open::Space::open(fixture.folder, native.spec(), gyldan::mapped::Access::reader);
    const auto initial_lineage = initial_space.snapshot().lineage();
    append_unpublished(fixture, root.version());
    auto probe = std::make_shared<OpenProbe>();
    probe->observed = initial_space;
    probe->require_unavailable = true;
    auto plain = fixture.context();
    WatchedOpen::Context watched{plain.folder,  plain.database,   plain.stem,  plain.root,
                                 plain.process, plain.boot,       plain.uuids, plain.access,
                                 plain.options, OpenWatch{probe}, {}};
    fixture_phase = "check catch-up visibility";
    auto current = WatchedOpen::open(watched);
    require(probe->publications != 0 &&
                initial_space.availability() == gyldan::mapped::Availability::ready,
            "catch-up did not hide publications and finally restore ready");
    require(initial_space.snapshot().lineage() == initial_lineage,
            "in-place catch-up changed activation lineage");
    original.resources->retire();
    current.resources->retire();
    probe->require_unavailable = false;
    probe->fail_old_marked = true;
    auto control = Open::Space::open(fixture.folder, native.spec(), gyldan::mapped::Access::writer);
    control.mark_rebuilding();
    fixture_phase = "interrupt final replacement activation";
    bool interrupted = false;
    try {
        static_cast<void>(WatchedOpen::open(watched));
    } catch (const std::runtime_error &error) {
        interrupted = std::string_view(error.what()) == "interrupted before activation";
    }
    require(interrupted, "rebuild did not reach the injected durable activation boundary");
    const auto prepared = activation_state(fixture);
    const auto predecessor =
        s::Discovery(fixture.folder).select().lookup(initial_space.root_identity().file);
    require(predecessor.state == c::LookupState::found,
            "interrupted replacement deleted its validated predecessor before activation");
    inventory_and_activation_checks_ignore_only_enumeration_order(prepared);
    fixture_phase = "resume durable activation";
    auto resumed = Open::open(fixture.context());
    require(resumed.opened == s::Opened::rebuilt, "durable candidate activation was not resumed");
    const auto activated = activation_state(fixture);
    // old_files_marked is shared by ordinary working-set activation and sealed
    // physical-control recovery. The latter legitimately replaces a physical
    // control while preserving its logical identity; record which path ran.
    std::cout << "activation-restart set=" << prepared.identity.set.uuid().text()
              << " file=" << prepared.identity.file.uuid().text()
              << " action=" << static_cast<int>(prepared.action) << "->"
              << static_cast<int>(activated.action) << " need=" << static_cast<int>(prepared.need)
              << "->" << static_cast<int>(activated.need) << " physical-phase="
              << (prepared.physical_recovery ? static_cast<int>(*prepared.physical_recovery) : -1)
              << "->"
              << (activated.physical_recovery ? static_cast<int>(*activated.physical_recovery) : -1)
              << " physical-changed=" << (prepared.physical != activated.physical)
              << " head-changed=" << (prepared.head != activated.head)
              << " lineage-changed=" << (prepared.lineage != activated.lineage) << '\n';
    if (const auto difference = activation_difference(prepared, activated); !difference.empty()) {
        throw std::runtime_error("activation restart changed its prepared working set: " +
                                 difference);
    }
    auto replayed = resumed.engine.open(b::CountingUuidSource{}, router(resumed.factory));
    require(replayed->get_handle("main").try_get_store("payload") ==
                core::Value::string("journal tail"),
            "resumed durable candidate lost its final journal facts");
}
} // namespace

int main() {
    try {
        normal_lifecycle_recovery();
        empty_bootstrap_reopen_readonly_and_busy_publication();
        journals_alone_rebuild_without_changing_logical_history();
        damaged_model_anchor_rebuilds_same_boot_from_valid_journal();
        incompatible_working_header_rebuilds_exclusively(c::FileRole::unit_root);
        incompatible_working_header_rebuilds_exclusively(c::FileRole::unit_segment);
        rollback_only_tail_does_not_require_seal_exclusion(false);
        rollback_only_tail_does_not_require_seal_exclusion(true);
        durable_unpublished_tail_catches_up_and_preflight_precedes_repair();
        checkpoint_repair_requires_clean_complete_logical_preflight();
        torn_data_with_untrusted_checkpoint_is_not_destructively_repaired();
        selected_child_rebuild_preserves_parent_and_unrelated_units();
        overlay_name_collision_rebuilds_from_its_journal(false);
        overlay_name_collision_rebuilds_from_its_journal(true);
        changed_boot_retains_sealed_files_and_installs_live_physical_control();
        changed_boot_retains_sealed_files_and_installs_live_physical_control(true);
        changed_boot_retains_sealed_files_and_installs_live_physical_control(true, true);
        changed_boot_retains_sealed_files_and_installs_live_physical_control(false, false, true);
        changed_boot_retains_sealed_files_and_installs_live_physical_control(true, false, true);
        changed_boot_retains_sealed_files_and_installs_live_physical_control(true, true, true);
        changed_boot_retains_sealed_files_and_installs_live_physical_control(true, false, false,
                                                                             false, 2);
        changed_boot_retains_sealed_files_and_installs_live_physical_control(false, false, false,
                                                                             true);
        changed_boot_retains_sealed_files_and_installs_live_physical_control(false, false, false,
                                                                             false, 1, true);
        catchup_visibility_and_durable_activation_restart();
    } catch (const std::exception &error) {
        std::cerr << fixture_phase << ": " << error.what() << '\n';
        return 1;
    }
}
