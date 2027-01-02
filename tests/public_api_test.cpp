#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <thread>
#include <gyldan/shared/shared.h>
#include <gyldan/shared/stream_scratch.h>

namespace {
namespace s = gyldan::shared;
namespace c = gyldan::catalog;
namespace e = gyldan::engine;
namespace f = gyldan::files;
namespace j = gyldan::journal;
namespace m = gyldan::mapped;
namespace b = gyldan::base;
namespace core = gyldan::core;
using Factory = s::NativeFactory<>;
const char *fixture_phase = "starting";

void require(bool accepted, const char *message) {
    if (!accepted) {
        throw std::runtime_error(message);
    }
}

template <class Call> void refused(s::Refusal wanted, Call &&call) {
    try {
        call();
    } catch (const s::DatabaseRefused &error) {
        require(error.reason() == wanted, "wrong public named refusal");
        return;
    }
    throw std::runtime_error("expected public named refusal");
}

struct Place {
    std::filesystem::path parent = std::filesystem::temp_directory_path();
    std::filesystem::path path = parent / ("shared-api-" + s::SystemUuidSource{}.next().text());

    Place() {
        // Native fixture setup, explicitly not a qualification of SHR-19's
        // durable recursive-directory creation guarantee on Windows.
        std::filesystem::create_directories(path / ".gyldan");
    }

    ~Place() {
        if (path.parent_path() == parent && path.filename().string().starts_with("shared-api-")) {
            std::error_code error;
            std::filesystem::remove_all(path, error);
        }
    }
};

struct Fixture {
    Place place;
    f::DiskFolders folders;
    f::DiskFolders::folder folder =
        folders.open(f::FolderPath::from_native(place.path / ".gyldan"));
    core::Uuid database = s::SystemUuidSource{}.next();
    core::Uuid root_id = s::SystemUuidSource{}.next();
    core::Uuid kind, item;
    std::optional<core::Uuid> child;

    explicit Fixture(bool make_child = false, bool with_open_lock = true) {
        fixture_phase = "seeding native files";
        // A writable session holds the database-open lock, which makes the
        // lock file that a later read-only session opens.
        const auto writable_session =
            with_open_lock
                ? std::optional(s::Authority(folder).open(c::DatabaseId::from_uuid(database)))
                : std::nullopt;
        auto process = std::make_shared<const f::SystemProcess>();
        Factory::Context context{
            .folder = folder,
            .database = c::DatabaseId::from_uuid(database),
            .stem = c::DatabaseStem::from_text("native"),
            .process = process,
            .boot = {},
            .uuids = {},
            .session = std::make_shared<s::SessionControl<>>(s::Access::read_write, process)};
        context.options.segment_size = gyldan::generations::SegmentSize::smallest().bytes();
        context.root_unit = c::UnitId::from_uuid(root_id);
        Factory factory(std::move(context));
        e::BasicDatabase<Factory> engine(database, factory);
        auto router =
            s::JournalRouter([factory](core::Uuid unit) { return factory.journal_binding(unit); },
                             s::SessionJournalSink{factory.control()});
        auto session = engine.open(s::SystemUuidSource{}, std::move(router));
        auto root = session->get_handle("main");
        require(root.uuid() == root_id && root.database_uuid() == database,
                "native seed collapsed database and root identities");
        root.start_transaction();
        const auto property = root.create_instance(
            core::builtins::property_id, "payload",
            {{"property_type", core::Key::none(), core::Value::string("unknown")},
             {"required", core::Key::none(), core::Value::boolean(false)}});
        kind = root.create_instance(core::builtins::concept_id, "Thing");
        root.set(kind, "properties", core::Key::text("payload"), core::Value::reference(property));
        item = root.create_instance(kind, "");
        root.set(item, "payload", core::Key::none(), core::Value::string("first"));
        root.commit();
        root.start_transaction();
        root.set(item, "payload", core::Key::none(), core::Value::string("second"));
        root.commit();
        if (make_child) {
            child = root.create_handle(core::HandleMode::overlay).uuid();
        }
    }

    auto selection(s::Access access = s::Access::read_only) {
        return s::Discovery(folder).select(
            s::DatabaseSelector::by_id(c::DatabaseId::from_uuid(database)), access);
    }

    c::KnownFile root_journal() {
        return selection().root_journal();
    }

    core::Uuid numbered_attempt(core::ChangeNumber number) {
        const auto info = root_journal();
        auto reader = j::JournalReader<f::DiskFolders::folder::file>::open(
            folder.open(info.name, {f::FileAccess::read_only}));
        std::optional<core::Uuid> result;
        const auto ended =
            reader.for_each_committed([&](const j::CommittedTransaction &transaction) {
                const auto body = core::CommitBody::decode(transaction.commit_body);
                if (body.wire().change &&
                    core::RecordFields::change(*body.wire().change) == number) {
                    result = transaction.id.uuid();
                }
            });
        require(ended.end == j::JournalEnd::clean && result.has_value(),
                "native journal oracle did not find numbered commit");
        return *result;
    }

    core::Uuid root_lifecycle_attempt() {
        const auto info = root_journal();
        auto reader = j::JournalReader<f::DiskFolders::folder::file>::open(
            folder.open(info.name, {f::FileAccess::read_only}));
        std::optional<core::Uuid> result;
        reader.for_each_committed([&](const j::CommittedTransaction &transaction) {
            if (transaction.records.empty()) {
                return;
            }
            const auto record = core::Record::decode(transaction.records.front());
            if (record.wire().kind == core::RecordKind::Root) {
                result = transaction.id.uuid();
            }
        });
        require(result.has_value(), "native root lifecycle absent");
        return *result;
    }

    core::Uuid abort_attempt() {
        const auto info = root_journal();
        auto lease = s::Authority(folder).unit(c::DatabaseId::from_uuid(database),
                                               c::UnitId::from_uuid(root_id));
        f::SystemProcess process;
        using Reopen = j::FileReopener<f::DiskFolders::folder>;
        using Traits = j::JournalTraits<f::DiskFolders::folder::file, Factory::Proof,
                                        f::SystemProcess, Reopen>;
        auto writer =
            j::JournalWriter<Traits>::open(folder.open(info.name), lease.held_lock(), process,
                                           Reopen{&folder, info.name}, {b::ByteCount::bytes(1)});
        const auto attempt = s::SystemUuidSource{}.next();
        auto transaction = writer.begin(j::TransactionId::from_uuid(attempt));
        transaction.add(core::encode(core::Records::close(root_id)));
        transaction.rollback();
        return attempt;
    }
};

const auto third_change = core::ChangeNumber::first().next().next();

auto matching(std::string value) {
    return core::Conditions::leaf("payload",
                                  core::Conditions::equals(core::Value::string(std::move(value))));
}

void read_only_public_model_query_history_and_native_outcomes() {
    Fixture fixture;
    const auto numbered = fixture.numbered_attempt(third_change);
    const auto lifecycle = fixture.root_lifecycle_attempt();
    const auto aborted = fixture.abort_attempt();
    fixture_phase = "public readonly open";
    auto opened = s::open(fixture.place.path, s::Access::read_only, {s::ByteCount::bytes(1)});
    require(opened.database == c::DatabaseId::from_uuid(fixture.database) &&
                opened.opened == s::Opened::as_published,
            "public read-only identity/disposition wrong");
    auto root = opened.storage->get_handle("main");
    require(root.get(fixture.item, "payload") == core::Value::string("second") &&
                root.version().layers().front().change == third_change,
            "read-only public Engine value/version wrong");
    auto query = root.find(fixture.kind, matching("second"));
    const auto row = query.next();
    require(row && row->instance_uuid() == fixture.item && row->concept_uuid() == fixture.kind &&
                !query.next(),
            "public typed query result wrong");
    auto history = root.property_history({fixture.item, "payload", core::Key::none()});
    require(history.current() && history.current()->source.change == third_change &&
                history.current()->state.get("payload") == core::Value::string("second"),
            "public history did not start at newest item state");
    require(history.previous() &&
                history.current()->source.change == core::ChangeNumber::first().next() &&
                history.current()->state.get("payload") == core::Value::string("first"),
            "public history did not reconstruct the earlier instance value");
    require(!history.previous() && history.next() &&
                history.current()->source.change == third_change,
            "history boundaries lost their captured position");
    require(opened.storage->transaction_outcome(fixture.root_id, numbered) ==
                core::TransactionOutcome::committed(third_change),
            "native numbered outcome not exposed publicly");
    require(opened.storage->transaction_outcome(fixture.root_id, lifecycle) ==
                core::TransactionOutcome::committed(),
            "native lifecycle outcome gained a number");
    require(opened.storage->transaction_outcome(fixture.root_id, aborted) ==
                core::TransactionOutcome::not_committed(),
            "native abort was not resolved by explicit readonly lookup");
    require(opened.storage->transaction_outcome(fixture.root_id, s::SystemUuidSource{}.next())
                    .status() == core::TransactionStatus::unknown,
            "absence fabricated noncommit");
    bool readonly = false;
    try {
        root.start_transaction();
    } catch (const core::StateError &error) {
        readonly = error.reason() == core::StateFault::read_only;
    }
    require(readonly, "public readonly open granted writer capability");
    const auto listed = s::list(fixture.place.path);
    require(listed.size() == 1 && listed.front().database == opened.database &&
                listed.front().stem == s::DatabaseStem::from_text("native"),
            "public inventory missing native database");
}

void read_only_open_needs_the_lock_file_a_writable_session_makes() {
    Fixture fixture(false, false);
    fixture_phase = "public readonly open without the open-lock file";
    const auto before = fixture.folder.entries();
    refused(s::Refusal::not_trusted,
            [&] { static_cast<void>(s::open(fixture.place.path, s::Access::read_only)); });
    require(fixture.folder.entries() == before, "refused readonly open changed the folder");
    fixture_phase = "public readonly open after a writable open";
    static_cast<void>(s::open(fixture.place.path));
    auto opened = s::open(fixture.place.path, s::Access::read_only);
    require(opened.storage->get_handle("main").get(fixture.item, "payload") ==
                core::Value::string("second"),
            "readonly open after a writable session read the wrong value");
}

void session_scratch_limits() {
    Fixture fixture;
    using Count = s::ByteCount;
    s::Options options;
    options.transaction_memory_bytes = Count::bytes(1001);
    auto first = s::open(fixture.place.path, s::Access::read_write, options);
    options.transaction_memory_bytes = Count::zero();
    auto second = s::open(fixture.place.path, s::Access::read_only, options);
    auto defaults = s::open(fixture.place.path);
    require(defaults.storage->transaction_memory_bytes() == Count::mebibytes(64),
            "custom scratch threshold leaked into another open");
    auto limits = [](const auto &session) {
        return session.storage->transaction_scratch_limits(Count::mebibytes(16), Count::bytes(512));
    };
    require(limits(second).memory.is_zero(), "read-only session ignored zero threshold");
    auto scratch = s::stream::private_scratch(fixture.folder, limits(first));
    const b::Bytes row(1001, 7);
    auto saved = scratch.append(row);
    require(scratch.allocated_memory() == Count::bytes(1001), "wrong session scratch tail");
    scratch.append(row);
    require(saved.read(b::ByteOffset::zero(), Count::bytes(1)) == b::Bytes{7},
            "old range unavailable after spill");
}

void public_pending_journal_limits_apply_to_outcomes_and_writes() {
    Fixture fixture;
    const auto attempt = fixture.numbered_attempt(third_change);
    {
        fixture_phase = "public pending transaction limit";
        s::Options options;
        options.journal_pending_limits.transactions = 0;
        auto opened = s::open(fixture.place.path, s::Access::read_only, options);
        bool refused = false;
        try {
            static_cast<void>(opened.storage->transaction_outcome(fixture.root_id, attempt));
        } catch (const j::JournalLimit &error) {
            refused = error.fault() == j::LimitFault::pending_transactions;
        }
        require(refused, "public outcome lookup ignored its pending transaction limit");
    }

    fixture_phase = "public pending record limit";
    s::Options options;
    options.journal_pending_limits.record_bytes = 4 * 1024;
    auto opened = s::open(fixture.place.path, s::Access::read_write, options);
    auto root = opened.storage->get_handle("main");
    root.start_transaction();
    bool refused = false;
    try {
        root.set(fixture.item, "payload", core::Key::none(),
                 core::Value::string(std::string(8 * 1024, 'x')));
    } catch (const j::JournalLimit &error) {
        refused = error.fault() == j::LimitFault::pending_records;
    }
    require(refused, "public writer ignored its pending record limit");
    root.set(fixture.item, "payload", core::Key::none(), core::Value::string("smaller"));
    root.commit();
    require(root.get(fixture.item, "payload") == core::Value::string("smaller"),
            "pending record refusal prevented a smaller write in the same transaction");
}

void independent_open_writers_live_refresh_and_fixed_snapshots() {
    Fixture fixture;
    fixture_phase = "two public native opens";
    auto first = s::open(fixture.place.path);
    auto second = s::open(fixture.place.path, c::DatabaseId::from_uuid(fixture.database));
    auto third = s::open(fixture.place.path, c::DatabaseId::from_uuid(fixture.database));
    auto writer = first.storage->get_handle("main"), reader = second.storage->get_handle("main");
    auto version_reader = third.storage->get_handle("main");
    auto fixed = reader.fixed();
    auto query = reader.find(fixture.kind, matching("second"));
    writer.start_transaction();
    writer.set(fixture.item, "payload", core::Key::none(), core::Value::string("third"));
    bool busy = false;
    try {
        reader.start_transaction();
    } catch (const core::WriterBusy &) {
        busy = true;
    }
    require(busy, "two independently opened public writers entered the same unit");
    fixture_phase = "busy public open as published";
    auto published = s::open(fixture.place.path);
    require(published.opened == s::Opened::as_published &&
                published.storage->get_handle("main").get(fixture.item, "payload") ==
                    core::Value::string("second"),
            "busy open did not return ready published snapshot");
    const auto change = writer.commit();
    const auto version = writer.version();
    fixture_phase = "public historical lookup before any scalar refresh";
    require(reader.at(change).get(fixture.item, "payload") == core::Value::string("third") &&
                version_reader.at(version).get(fixture.item, "payload") ==
                    core::Value::string("third"),
            "historical lookup missed an independent writer's published change");
    fixture_phase = "public live reader refresh";
    require(reader.get(fixture.item, "payload") == core::Value::string("third"),
            "independent live reader did not refresh native publication");
    require(fixed.get(fixture.item, "payload") == core::Value::string("second") &&
                fixed.version().layers().front().change == third_change,
            "native publication changed captured fixed snapshot");
    const auto captured_row = query.next();
    require(captured_row && captured_row->instance_uuid() == fixture.item && !query.next(),
            "captured public query followed a later publication");
    reader.start_transaction();
    reader.set(fixture.item, "payload", core::Key::none(), core::Value::string("discarded"));
    reader.rollback();
    require(writer.get(fixture.item, "payload") == core::Value::string("third"),
            "independent rollback changed visible native root");
}

void catalog_root_journal_aliases_keep_named_access_policy() {
    Fixture fixture;
    const auto root = fixture.root_journal();
    const auto alias_stem = c::DatabaseStem::from_text("alias");
    const auto generated = c::name_of(alias_stem, root.header);
    const auto alias = c::FileAccess<f::DiskFolders::folder>::name_from_ascii(generated.text());
    std::filesystem::create_hard_link(fixture.place.path / ".gyldan" / root.name.native(),
                                      fixture.place.path / ".gyldan" / alias.native());
    fixture_phase = "public readonly root alias";
    auto named = s::open(fixture.place.path, s::DatabaseSelector::by_root_journal(alias),
                         s::Access::read_only);
    require(named.storage->get_handle("main").get(fixture.item, "payload") ==
                core::Value::string("second"),
            "readonly alias failed to use actual mapped member naming");
    auto stem =
        s::open(fixture.place.path, s::DatabaseSelector::by_stem(alias_stem), s::Access::read_only);
    require(stem.database == named.database &&
                stem.storage->get_handle("main").uuid() == fixture.root_id,
            "Catalog-derived alias stem selection failed");
    const auto listed = s::list(fixture.place.path);
    require(listed.size() == 1 && !listed.front().problems.empty(),
            "public listing erased alias diagnostics");
    refused(s::Refusal::second_name, [&] {
        static_cast<void>(s::open(fixture.place.path, s::DatabaseSelector::by_root_journal(alias)));
    });
}

void renamed_mapped_members_and_missing_unrelated_child_journal() {
    Fixture fixture(true);
    auto selected = fixture.selection();
    const auto child = selected.database().journals(c::UnitId::from_uuid(*fixture.child));
    require(child.size() == 1, "seed child journal missing");
    fixture.folder.remove(child.front().name);
    unsigned renamed = 0;
    for (const auto &file : selected.database().files_of(c::UnitId::from_uuid(fixture.root_id))) {
        if (file.header.role != c::FileRole::unit_root &&
            file.header.role != c::FileRole::unit_segment) {
            continue;
        }
        const auto replacement = "renamed-member-" + std::to_string(++renamed) + ".bin";
        std::filesystem::rename(fixture.place.path / ".gyldan" / file.name.native(),
                                fixture.place.path / ".gyldan" / replacement);
    }
    require(renamed >= 2, "native rename fixture did not include root and segment");
    fixture_phase = "public renamed members with missing unrelated child";
    auto opened = s::open(fixture.place.path, s::Access::read_only);
    require(opened.storage->get_handle("main").get(fixture.item, "payload") ==
                core::Value::string("second"),
            "parent read required unrelated child journal or derived mapped filenames");
    auto writable = s::open(fixture.place.path);
    auto root = writable.storage->get_handle("main");
    root.start_transaction();
    root.set(fixture.item, "payload", core::Key::none(), core::Value::string("renamed"));
    root.commit();
    require(root.get(fixture.item, "payload") == core::Value::string("renamed"),
            "renamed mapped files could not publish a native update");
}

void copied_folder_has_independent_runtime_and_outcome_evidence() {
    Fixture fixture;
    Place copied;
    for (const auto &entry : std::filesystem::directory_iterator(fixture.place.path / ".gyldan")) {
        if (entry.is_regular_file()) {
            std::filesystem::copy_file(entry.path(),
                                       copied.path / ".gyldan" / entry.path().filename());
        }
    }
    fixture_phase = "copied native database isolation";
    auto original = s::open(fixture.place.path), clone = s::open(copied.path, s::Access::read_only);
    auto first = original.storage->get_handle("main"), second = clone.storage->get_handle("main");
    require(original.database == clone.database && first.uuid() == second.uuid() &&
                first.database() != second.database() && !(first == second),
            "copied persisted UUIDs collapsed runtime database identity");
    first.start_transaction();
    first.set(fixture.item, "payload", core::Key::none(), core::Value::string("original only"));
    const auto committed = first.commit();
    const auto attempt = fixture.numbered_attempt(committed);
    require(original.storage->transaction_outcome(fixture.root_id, attempt) ==
                    core::TransactionOutcome::committed(committed) &&
                clone.storage->transaction_outcome(fixture.root_id, attempt).status() ==
                    core::TransactionStatus::unknown,
            "copied location resolved another folder's newer attempt");
    require(second.get(fixture.item, "payload") == core::Value::string("second"),
            "copied native contents followed original publication");
}

void ordinary_commits_complete_seals_on_the_background_executor() {
    Fixture fixture;
    fixture_phase = "ordinary native background sealing";
    auto opened = s::open(fixture.place.path);
    auto root = opened.storage->get_handle("main");
    const auto before =
        fixture.selection().database().segments(c::UnitId::from_uuid(fixture.root_id));
    for (unsigned round = 0; round < 4; ++round) {
        root.start_transaction();
        root.set_store("blob", core::Key::none(),
                       core::Value::string(std::string(20000, static_cast<char>('a' + round))));
        root.commit();
    }
    const auto admission =
        s::UnitCatalog(fixture.folder, c::DatabaseId::from_uuid(fixture.database), f::SystemBoot{})
            .current(c::UnitId::from_uuid(fixture.root_id));
    auto space = m::SegmentFiles<>::open(fixture.folder, admission.spec, m::Access::reader,
                                         f::SystemBoot{}, f::SystemUuidSource{});
    const auto after =
        fixture.selection().database().segments(c::UnitId::from_uuid(fixture.root_id));
    require(after.size() > before.size(),
            "background seal fixture did not roll into another segment");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    bool completed = false;
    while (!completed && std::chrono::steady_clock::now() < deadline) {
        for (const auto &segment : after) {
            const auto coordinate = segment.header.coordinates.segment_number();
            if (!coordinate) {
                continue;
            }
            const auto raw = b::NumberAccess::raw(*coordinate);
            require(raw <= std::numeric_limits<std::uint16_t>::max(),
                    "Catalog admitted an invalid segment coordinate");
            const auto number = m::SegmentNumber::at(static_cast<std::uint16_t>(raw));
            if (space.sealed_by(number) && space.check_seal(number) == m::SealCheck::matches) {
                completed = true;
            }
        }
        if (!completed) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    require(completed, "ordinary public commits lost their exact background seal jobs");
    for (const auto &error : opened.storage->sealing_failures()) {
        if (error.stage == s::SealingStage::body_or_seal) {
            std::rethrow_exception(error.cause);
        }
    }
    require(root.try_get_store("blob") == core::Value::string(std::string(20000, 'd')),
            "background sealing changed the acknowledged model value");
}

struct FailedMapping {
    f::Mapping mapping;
    inline static bool fail_next = false;

    static constexpr auto unit() noexcept {
        return f::Mapping::unit();
    }

    static FailedMapping map(f::DiskFolders::folder::file &file, b::Alignment alignment,
                             f::MappingAccess access,
                             f::AddressLimit limit = f::AddressLimit::none()) {
        if (std::exchange(fail_next, false)) {
            throw f::IoError(f::IoFault::map, std::make_error_code(std::errc::not_enough_memory),
                             f::IoSubject::system(f::SystemResource::address_space));
        }
        return {f::Mapping::map(file, alignment, access, limit)};
    }

    auto base() const noexcept {
        return mapping.base();
    }

    auto length() const noexcept {
        return mapping.length();
    }

    auto access() const noexcept {
        return mapping.access();
    }

    void make_read_only() {
        mapping.make_read_only();
    }

    auto make_durable(b::ByteOffset at, b::ByteCount count) {
        return mapping.make_durable(at, count);
    }
};

struct FailedMapTraits : s::DiskTraits {
    using mapped_traits =
        m::MappedTraits<folders::folder, FailedMapping, f::Reservation, boot, uuid_source>;
    using space = m::SegmentFiles<mapped_traits>;
};

void public_native_mapping_io_failure_keeps_original_fault() {
    Fixture fixture;
    fixture_phase = "public native mapping I/O failure";
    FailedMapping::fail_next = true;
    bool io = false;
    try {
        static_cast<void>(s::Database<FailedMapTraits>::open(
            fixture.folders, f::FolderPath::from_native(fixture.place.path), s::Access::read_only));
    } catch (const s::IoError &error) {
        io = error.fault() == f::IoFault::map && error.code() == std::errc::not_enough_memory &&
             error.subject().system() == f::SystemResource::address_space;
    }
    require(io && !FailedMapping::fail_next,
            "public native open reclassified provider I/O as a format/refusal outcome");
}
template <class Action> void expect_refusal(s::Refusal reason, Action action) {
    try {
        action();
    } catch (const s::DatabaseRefused &error) {
        require(error.reason() == reason, "wrong deletion refusal");
        return;
    }
    throw std::runtime_error("missing deletion refusal");
}

void deletion_fences_and_drains() {
    fixture_phase = "prepare deleted child and independent reader";
    Place place;
    auto opened = s::create(place.path, c::DatabaseStem::from_text("deletion"));
    auto root = opened.storage->get_handle("main");
    auto child = std::optional(root.create_handle(core::HandleMode::overlay));
    const auto id = child->uuid();
    auto reader = s::open(place.path, s::Access::read_only);
    const auto links = reader.storage->handle_relationships();
    require(links.size() == 2 && links.front().id == root.uuid() && links.front().parents.empty() &&
                links.back().id == id && links.back().parents == std::vector{root.uuid()},
            "missing parent relationship");
    require(reader.storage->opened().size() == 1, "listing admitted a leaf");
    auto cached = std::optional(reader.storage->get_handle("main").child_by_id(id));
    auto cursor = std::optional(cached->instances_of(core::builtins::concept_id));
    auto snapshot = std::optional(cached->snapshot());
    const auto version = cached->version();
    expect_refusal(s::Refusal::main_handle, [&] { opened.storage->delete_handle(root.uuid()); });
    try {
        reader.storage->delete_handle(id);
        throw std::runtime_error("read-only deletion succeeded");
    } catch (const core::StateError &error) {
        require(error.reason() == core::StateFault::read_only, "wrong read-only refusal");
    }
    auto rival = s::open(place.path);
    child->start_transaction();
    child->set_store("value", core::Key::none(), core::Value::string("admitted"));
    fixture_phase = "mark with outstanding writer";
    auto result = opened.storage->delete_handle(id);
    require(reader.storage->handle_relationships().size() == 1, "deleted leaf still listed");
    require(result.state == s::HandleState::waiting &&
                reader.storage->pending_deletions().at(id) == result.operation,
            "marker lost or released a live lease");
    fixture_phase = "fence cached and fixed references";
    expect_refusal(s::Refusal::handle_deleted, [&] { static_cast<void>(cached->version()); });
    expect_refusal(s::Refusal::handle_deleted, [&] { static_cast<void>(snapshot->version()); });
    expect_refusal(s::Refusal::handle_deleted, [&] { static_cast<void>(cached->at(version)); });
    expect_refusal(s::Refusal::handle_deleted, [&] { static_cast<void>(child->snapshot()); });
    expect_refusal(s::Refusal::handle_deleted, [&] { static_cast<void>(root.child_by_id(id)); });
    require(root.children().empty(), "marked child visible");
    fixture_phase = "finish admitted writer and continue on Main";
    child->commit();
    expect_refusal(s::Refusal::handle_deleted, [&] { child->start_transaction(); });
    expect_refusal(s::Refusal::busy, [&] { rival.storage->get_handle("main").close(); });
    root.start_transaction();
    root.set_store("ok", core::Key::none(), core::Value::boolean(true));
    root.commit();
    child.reset();
    cached.reset();
    fixture_phase = "retain snapshot until last release";
    require(opened.storage->delete_handle(id).state == s::HandleState::waiting, "snapshot lease disappeared");
    snapshot.reset();
    require(cursor->next().has_value(), "admitted inherited cursor could not finish");
    require(opened.storage->delete_handle(id).state == s::HandleState::waiting, "cursor lease disappeared");
    cursor.reset();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    do {
        auto retry = opened.storage->delete_handle(id);
        require(retry.operation == result.operation, "second deletion operation");
        if (retry.state == s::HandleState::deleted) {
            require(reader.storage->opened().size() == 1, "idle reader kept the target");
            require(reader.storage->handle_state(id) == s::HandleState::deleted &&
                        reader.storage->pending_deletions().empty(),
                    "another session cannot see the finished deletion");
            root.close();
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    } while (std::chrono::steady_clock::now() < deadline);
    throw std::runtime_error("idle owners did not drain");
}

void deletion_after_close_and_dependencies() {
    fixture_phase = "dormant descendant blocks deletion";
    Place place;
    auto opened = s::create(place.path, c::DatabaseStem::from_text("dependencies"));
    auto root = opened.storage->get_handle("main");
    auto branch = root.create_handle(core::HandleMode::overlay);
    auto leaf = branch.create_handle(core::HandleMode::cow);
    auto rival = s::open(place.path);
    try {
        rival.storage->delete_handle(branch.uuid());
        throw std::runtime_error("deleted a handle with a child");
    } catch (const s::HandleHasChildren &error) {
        require(error.children() == std::vector{leaf.uuid()}, "refusal named the wrong children");
    }
    fixture_phase = "closed Main refuses before marking";
    root.close();
    try {
        rival.storage->delete_handle(leaf.uuid());
        throw std::runtime_error("closed Main accepted deletion");
    } catch (const core::StateError &error) {
        require(error.reason() == core::StateFault::closed_handle, "wrong close refusal");
    }
    require(rival.storage->pending_deletions().empty(), "refusal fenced a live child");
}
} // namespace

int main() {
    struct Case {
        const char *name;
        void (*run)();
    };

    const Case cases[]{
        {"deletion admission and drain", deletion_fences_and_drains},
        {"close and dependencies", deletion_after_close_and_dependencies},
        {"readonly model/history/outcomes",
         read_only_public_model_query_history_and_native_outcomes},
        {"readonly open needs the open-lock file",
         read_only_open_needs_the_lock_file_a_writable_session_makes},
        {"session scratch limits", session_scratch_limits},
        {"public journal pending limits", public_pending_journal_limits_apply_to_outcomes_and_writes},
        {"writer exclusion/live snapshots",
         independent_open_writers_live_refresh_and_fixed_snapshots},
        {"readonly alias policy", catalog_root_journal_aliases_keep_named_access_policy},
        {"renames/missing unrelated child",
         renamed_mapped_members_and_missing_unrelated_child_journal},
        {"copied database isolation", copied_folder_has_independent_runtime_and_outcome_evidence},
        {"ordinary background seals", ordinary_commits_complete_seals_on_the_background_executor},
        {"native I/O boundary", public_native_mapping_io_failure_keeps_original_fault}};
    unsigned failures = 0;
    for (const auto &check : cases) {
        try {
            check.run();
        } catch (const std::exception &error) {
            ++failures;
            std::cerr << check.name << " at " << fixture_phase << ": " << error.what() << '\n';
        }
    }
    return failures == 0 ? 0 : 1;
}
