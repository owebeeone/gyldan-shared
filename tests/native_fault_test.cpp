#include <exception>
#include <filesystem>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
#include <gyldan/shared/shared.h>

namespace {
namespace b = gyldan::base;
namespace c = gyldan::catalog;
namespace core = gyldan::core;
namespace e = gyldan::engine;
namespace f = gyldan::files;
namespace s = gyldan::shared;
using Factory = s::NativeFactory<>;
const char *fixture_phase = "starting";

void require(bool condition, const char *message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

template <class Call> void stale(Call &&call) {
    try {
        call();
    } catch (const core::StateError &error) {
        require(error.reason() == core::StateFault::stale_after_io_failure,
                "wrong stale-session refusal");
        return;
    }
    throw std::runtime_error("stale session accepted a new write capability");
}

// Every child read checks Main for a delete marker, including fixed views.
// Losing Main therefore refuses the read with Main's exact identity.
template <class Call> void lifecycle_refused(s::Refusal expected, c::UnitId main, Call &&call) {
    try {
        call();
    } catch (const s::DatabaseRefused &error) {
        require(error.reason() == expected && error.unit() == main,
                "child read reported the wrong Main journal refusal");
        return;
    }
    throw std::runtime_error("child read skipped the lost Main journal");
}

struct Place {
    std::filesystem::path parent = std::filesystem::temp_directory_path();
    std::filesystem::path path = parent / ("shared-fault-" + s::SystemUuidSource{}.next().text());

    Place() {
        // Existing native directories are fixture scaffolding, not evidence
        // for SHR-19's durable recursive-directory creation on Windows.
        std::filesystem::create_directories(path / ".gyldan");
    }

    ~Place() {
        if (path.parent_path() == parent && path.filename().string().starts_with("shared-fault-")) {
            std::error_code error;
            std::filesystem::remove_all(path, error);
        }
    }
};

struct StopState {
    bool armed = false;
    std::optional<c::UnitId> stopped;
};

class StopAfterDurable : public std::runtime_error {
    std::shared_ptr<StopState> state_;

  public:
    explicit StopAfterDurable(std::shared_ptr<StopState> state)
        : std::runtime_error("injected stop after confirmed native journal commit"),
          state_(std::move(state)) {}

    const auto &token() const noexcept {
        return state_;
    }
};

struct Watch {
    std::shared_ptr<StopState> state = std::make_shared<StopState>();

    void reached(s::Point point, c::UnitId unit) const {
        if (point == s::Point::record_durable && state->armed) {
            state->armed = false;
            state->stopped = unit;
            throw StopAfterDurable(state);
        }
    }
};

struct FaultTraits : s::DiskTraits {
    using watch = Watch;
};

enum class OpenLeaseFailure { upgrade, upgrade_and_reacquisition, downgrade };

struct FaultOperations : f::detail::NativeOperations {
    struct WriteOpens {
        std::size_t inventories = 0;
        std::size_t journal = 0;
        std::size_t mapped = 0;
    };

    struct ReopenFault {
        std::filesystem::path name;
        std::filesystem::path scan_marker;
        std::function<file_handle(const folder_handle &, const std::filesystem::path &,
                                  f::OpenOptions)>
            open;
        bool triggered = false;
        bool retried = false;
        std::size_t scans = 0;
    };

    struct OpenLeaseFault {
        std::filesystem::path name;
        OpenLeaseFailure failure;
        bool rejected_upgrade = false;
        bool rejected_reacquisition = false;
        bool rejected_downgrade = false;
    };

    inline static bool fail_append = false;
    inline static thread_local std::optional<WriteOpens> write_opens;
    inline static thread_local ReopenFault *reopen_fault = nullptr;
    inline static thread_local OpenLeaseFault *open_lease_fault = nullptr;

    static std::vector<std::filesystem::path> entries(const folder_handle &folder) {
        if (write_opens) {
            ++write_opens->inventories;
        }
        return f::detail::NativeOperations::entries(folder);
    }

    static file_handle open_file(const folder_handle &folder, const std::filesystem::path &name,
                                 f::OpenOptions options) {
        if (write_opens && options.access == f::FileAccess::read_write) {
            const auto extension = name.extension();
            if (extension == ".jrnl") {
                ++write_opens->journal;
            } else if (extension == ".gyldan") {
                ++write_opens->mapped;
            }
        }
        if (reopen_fault && reopen_fault->name == name &&
            options.access == f::FileAccess::read_write) {
            if (!reopen_fault->triggered) {
                reopen_fault->triggered = true;
                return reopen_fault->open(folder, name, options);
            }
            reopen_fault->retried = true;
        }
        if (reopen_fault && reopen_fault->triggered && !reopen_fault->retried &&
            reopen_fault->scan_marker == name && options.access == f::FileAccess::read_only) {
            ++reopen_fault->scans;
        }
        return f::detail::NativeOperations::open_file(folder, name, options);
    }

    static b::ByteCount write(const file_handle &file, b::ByteOffset at, b::ByteView bytes,
                              f::IoFault fault) {
        if (fault == f::IoFault::append && std::exchange(fail_append, false)) {
            const auto prefix = bytes.first(std::min<std::size_t>(bytes.size(), 3));
            static_cast<void>(f::detail::NativeOperations::write(file, at, prefix, fault));
            throw f::IoError(f::IoFault::append,
                             std::make_error_code(std::errc::no_space_on_device),
                             f::IoSubject::system(f::SystemResource::address_space));
        }
        return f::detail::NativeOperations::write(file, at, bytes, fault);
    }

    static lock_handle lock(const folder_handle &folder, const std::filesystem::path &name,
                            f::LockOptions options) {
        auto *fault = open_lease_fault;
        if (fault && name == fault->name && options.offset == b::ByteOffset::zero() &&
            fault->failure != OpenLeaseFailure::downgrade) {
            if (options.hold == f::LockHold::alone) {
                fault->rejected_upgrade = true;
                throw f::LockBusy(f::detail::NativeOperations::subject(folder, name));
            }
            if (fault->rejected_upgrade &&
                fault->failure == OpenLeaseFailure::upgrade_and_reacquisition) {
                fault->rejected_reacquisition = true;
                throw f::IoError(f::IoFault::acquire_lock,
                                 std::make_error_code(std::errc::io_error),
                                 f::detail::NativeOperations::subject(folder, name));
            }
        }
        return f::detail::NativeOperations::lock(folder, name, options);
    }

    static f::DowngradeReport share(const lock_handle &owner) {
        auto *fault = open_lease_fault;
        if (fault && fault->failure == OpenLeaseFailure::downgrade) {
            fault->rejected_downgrade = true;
            throw f::IoError(f::IoFault::downgrade_lock,
                             std::make_error_code(std::errc::resource_unavailable_try_again),
                             f::IoSubject::file(fault->name));
        }
        return f::detail::NativeOperations::share(owner);
    }
};

struct FaultIoTraits : s::DiskTraits {
    using folders = f::BasicFolders<FaultOperations>;
    using mapped_traits =
        gyldan::mapped::MappedTraits<folders::folder, f::BasicMapping<FaultOperations>,
                                     f::Reservation, boot, uuid_source>;
    using space = gyldan::mapped::SegmentFiles<mapped_traits>;
};

struct Fixture {
    Place place;
    f::DiskFolders folders;
    f::DiskFolders::folder folder =
        folders.open(f::FolderPath::from_native(place.path / ".gyldan"));
    core::Uuid database = s::SystemUuidSource{}.next();
    core::Uuid kind, item, child;

    explicit Fixture(core::HandleMode child_mode = core::HandleMode::overlay) {
        fixture_phase = "native seed";
        auto process = std::make_shared<const f::SystemProcess>();
        Factory::Context context{
            .folder = folder,
            .database = c::DatabaseId::from_uuid(database),
            .stem = c::DatabaseStem::from_text("fault"),
            .process = process,
            .boot = {},
            .uuids = {},
            .session = std::make_shared<s::SessionControl<>>(s::Access::read_write, process),
            .options = {gyldan::generations::SegmentSize::smallest().bytes()}};
        // Ordinary open requires the seeded birth to be registered in Main.
        context.structural_publication = true;
        context.settle_publication = true;
        context.check_access = [](core::Uuid) {};
        Factory factory(std::move(context));
        e::BasicDatabase<Factory> engine(database, factory);
        auto router =
            s::JournalRouter([factory](core::Uuid unit) { return factory.journal_binding(unit); },
                             s::SessionJournalSink{factory.control()});
        auto storage = engine.open(s::SystemUuidSource{}, std::move(router));
        auto root = storage->get_handle("main");
        root.start_transaction();
        kind = root.create_instance(core::builtins::concept_id, "Thing");
        for (const auto &name : {"payload", "untouched"}) {
            const auto property = root.create_instance(
                core::builtins::property_id, name,
                {{"property_type", core::Key::none(), core::Value::string("unknown")},
                 {"required", core::Key::none(), core::Value::boolean(false)}});
            root.set(kind, "properties", core::Key::text(name), core::Value::reference(property));
        }
        item = root.create_instance(kind, "");
        root.set(item, "payload", core::Key::none(), core::Value::string("base"));
        root.set(item, "untouched", core::Key::none(),
                 core::Value::string("uncached base property"));
        root.commit();
        child = root.create_handle(child_mode).uuid();
    }
};

void consecutive_commits_reuse_writable_files_until_rollback(bool overlay) {
    Fixture fixture;
    FaultIoTraits::folders folders;
    auto opened =
        s::Database<FaultIoTraits>::open(folders, f::FolderPath::from_native(fixture.place.path));
    auto main = opened.storage->get_handle("main");
    auto target = overlay ? main.children().front() : main;
    const auto begin = [&] {
        FaultOperations::write_opens.emplace();
        target.start_transaction();
        const auto opens = *FaultOperations::write_opens;
        FaultOperations::write_opens.reset();
        return opens;
    };
    const auto put = [&](const char *value) {
        target.set(fixture.item, "payload", core::Key::none(), core::Value::string(value));
    };

    fixture_phase = "ordinary commit retains the opened writable files";
    const auto cold = begin();
    put("first");
    target.commit();
    const auto snapshot = target.fixed();
    if (overlay) {
        main.start_transaction();
        main.set(fixture.item, "untouched", core::Key::none(), core::Value::string("new parent"));
        main.commit();
    }
    const auto warm = begin();
    if (overlay) {
        require(target.get(fixture.item, "untouched") == core::Value::string("new parent") &&
                    snapshot.get(fixture.item, "untouched") ==
                        core::Value::string("uncached base property"),
                "reusing an overlay writer pinned the parent view or changed a fixed read");
    }
    require(cold.inventories > 0 && warm.inventories == 0,
            "consecutive writer scanned the catalog directory");
    require(cold.mapped > 0 && warm.mapped == 0, "consecutive writer reopened the mapped working set");
    require(cold.journal > 0 && warm.journal == 0, "consecutive writer reopened the writable journal");
    put("second");
    target.commit();

    fixture_phase = "rollback discards pending values and retained writable files";
    static_cast<void>(begin());
    put("rolled back");
    target.rollback();
    const auto after_rollback = begin();
    require(after_rollback.inventories > 0 && after_rollback.mapped > 0 &&
                after_rollback.journal > 0,
            "rollback did not restore ordinary writer admission");
    require(target.get(fixture.item, "payload") == core::Value::string("second"),
            "a writer after rollback observed an abandoned value");
    put("third");
    target.commit();

    fixture_phase = "durable value from consecutive commits survives reopen";
    auto reopened = s::open(fixture.place.path, s::Access::read_only);
    auto base = reopened.storage->get_handle("main");
    auto persisted = overlay ? base.children().front() : base;
    require(persisted.get(fixture.item, "payload") == core::Value::string("third"),
            "consecutive commits lost the latest value on reopen");
}

void rotating_overlays_drop_old_writer_and_observe_foreign_commit() {
    Fixture fixture;
    FaultIoTraits::folders folders;
    auto opened =
        s::Database<FaultIoTraits>::open(folders, f::FolderPath::from_native(fixture.place.path));
    auto root = opened.storage->get_handle("main");
    auto first = root.children().front();
    auto second = root.create_handle(core::HandleMode::overlay);
    const auto write = [&](auto &target, const char *value) {
        target.start_transaction();
        target.set(fixture.item, "payload", core::Key::none(), core::Value::string(value));
        target.commit();
    };
    fixture_phase = "rotating overlays release earlier writable mappings";
    write(first, "one");
    write(second, "two");
    FaultOperations::write_opens.emplace();
    first.start_transaction();
    const auto opens = *FaultOperations::write_opens;
    FaultOperations::write_opens.reset();
    require(opens.mapped && opens.journal, "previous overlay kept its idle writer");
    first.rollback();
    write(first, "three");
    auto fixed = first.fixed();
    fixture_phase = "a foreign overlay commit invalidates the retained publication";
    {
        auto other = s::open(fixture.place.path);
        auto children = other.storage->get_handle("main").children();
        for (auto &child : children) {
            if (child.uuid() == first.uuid()) {
                write(child, "foreign");
            }
        }
    }
    FaultOperations::write_opens.emplace();
    first.start_transaction();
    const auto refreshed = *FaultOperations::write_opens;
    FaultOperations::write_opens.reset();
    require(refreshed.inventories && refreshed.mapped && refreshed.journal &&
                first.get(fixture.item, "payload") == core::Value::string("foreign") &&
                fixed.get(fixture.item, "payload") == core::Value::string("three"),
            "a stale overlay writer skipped admission or lost snapshot isolation");
    first.rollback();
}

void rebuild_open_lease_failure_retires_only_after_authority_is_lost(OpenLeaseFailure failure) {
    Fixture fixture;
    FaultIoTraits::folders folders;
    auto opened =
        s::Database<FaultIoTraits>::open(folders, f::FolderPath::from_native(fixture.place.path));
    auto root = opened.storage->get_handle("main");
    auto writer = root.children().front();
    const auto database = c::DatabaseId::from_uuid(fixture.database);
    const auto missing = [&] {
        auto seed = s::open(fixture.place.path);
        auto child = seed.storage->get_handle("main").create_handle(core::HandleMode::overlay);
        child.start_transaction();
        child.set_store("replay", core::Key::none(), core::Value::boolean(true));
        child.commit();
        return c::UnitId::from_uuid(child.uuid());
    }();
    const auto inventory =
        s::Discovery(fixture.folder).select(s::DatabaseSelector::by_id(database));
    for (const auto &file : inventory.database().files_of(missing)) {
        if (file.header.role == c::FileRole::unit_root ||
            file.header.role == c::FileRole::unit_segment) {
            fixture.folder.remove(file.name);
        }
    }

    writer.start_transaction();
    writer.set_store("pending", core::Key::none(), core::Value::boolean(true));
    auto fixed = root.fixed();
    fixture_phase = "lazy rebuild loses or restores its database open lease";
    FaultOperations::OpenLeaseFault fault{c::open_lock_file_of(database).text(), failure};
    FaultOperations::open_lease_fault = &fault;
    std::exception_ptr refused;
    try {
        static_cast<void>(root.children());
    } catch (...) {
        refused = std::current_exception();
    }
    FaultOperations::open_lease_fault = nullptr;
    require(static_cast<bool>(refused), "injected rebuild lease failure did not refuse");

    bool primary_preserved = false;
    try {
        std::rethrow_exception(refused);
    } catch (const s::DatabaseRefused &error) {
        primary_preserved = failure != OpenLeaseFailure::downgrade &&
                            error.reason() == s::Refusal::busy && !error.unit();
    } catch (const s::NativePublicationFailure &error) {
        try {
            std::rethrow_exception(error.cause());
        } catch (const f::IoError &cause) {
            primary_preserved = failure == OpenLeaseFailure::downgrade &&
                                cause.fault() == f::IoFault::downgrade_lock;
        }
    }
    require(primary_preserved, "lease loss masked the original rebuild refusal");
    require(fault.rejected_upgrade == (failure != OpenLeaseFailure::downgrade) &&
                fault.rejected_reacquisition ==
                    (failure == OpenLeaseFailure::upgrade_and_reacquisition) &&
                fault.rejected_downgrade == (failure == OpenLeaseFailure::downgrade),
            "rebuild did not reach the expected open lease transitions");

    if (failure == OpenLeaseFailure::upgrade) {
        require(writer.in_transaction() == core::InTransaction::open,
                "an unsuccessful upgrade retired a restored session");
        writer.commit();
        return;
    }

    stale([&] { writer.commit(); });
    stale([&] { static_cast<void>(opened.storage->get_handle("main")); });
    require(writer.in_transaction() == core::InTransaction::none &&
                writer.try_get_store("pending") == core::Value::boolean(true) &&
                root.get(fixture.item, "payload") == core::Value::string("base") &&
                fixed.get(fixture.item, "untouched") ==
                    core::Value::string("uncached base property"),
            "lost open authority left a writer active or discarded retained reads");

    s::Authority authority(fixture.folder);
    auto exclusive = authority.open(database, f::LockHold::alone);
    auto writing = authority.unit(database, c::UnitId::from_uuid(writer.uuid()));
    require(exclusive.proof().hold() == f::LockHold::alone &&
                writing.proof().hold() == f::LockHold::alone,
            "retirement retained database open or unrelated writer authority");
}

void confirmed_commit_failure_retires_writing_and_keeps_retained_reads() {
    Fixture fixture;
    Watch watch;
    s::Sources<FaultTraits> sources{};
    sources.watch = watch;
    fixture_phase = "public native open";
    auto opened = s::Database<FaultTraits>::open(fixture.folders,
                                                 f::FolderPath::from_native(fixture.place.path),
                                                 s::Access::read_write, {}, std::move(sources));
    fixture_phase = "opening existing root and child handles";
    auto root = opened.storage->get_handle("main");
    auto child = root.children().front();
    auto fixed = root.fixed();
    const auto before = root.version().layers().front().change;
    fixture_phase = "root native transaction";
    root.start_transaction();
    root.set(fixture.item, "payload", core::Key::none(), core::Value::string("durable new value"));
    const auto created = root.create_instance(fixture.kind, "");
    root.set(created, "payload", core::Key::none(),
             core::Value::string("created in failed return"));
    fixture_phase = "child first transaction while parent writer is held";
    child.start_transaction();
    child.set(fixture.item, "payload", core::Key::none(),
              core::Value::string("other unit pending"));
    watch.state->armed = true;
    fixture_phase = "confirmed commit fault";
    bool exact = false;
    try {
        root.commit();
    } catch (const e::JournalError &error) {
        require(error.phase() == e::JournalPhase::commit &&
                    error.result().durability == e::Durability::confirmed &&
                    error.result().failure == e::JournalFailure::ordinary &&
                    !error.result().cleanup,
                "post-durable failure changed native commit phase or outcome");
        try {
            std::rethrow_exception(error.result().cause);
        } catch (const StopAfterDurable &cause) {
            exact = cause.token() == watch.state;
        }
    }
    require(exact && watch.state->stopped == c::UnitId::from_uuid(root.uuid()),
            "confirmed failure did not preserve the exact observer cause");

    fixture_phase = "stale write and handle guards";
    stale([&] { root.start_transaction(); });
    stale([&] {
        root.set(fixture.item, "payload", core::Key::none(), core::Value::string("forbidden"));
    });
    stale([&] { root.create_instance(fixture.kind, ""); });
    stale([&] { root.commit(); });
    stale([&] { child.start_transaction(); });
    stale([&] { child.commit(); });
    stale([&] { root.create_handle(core::HandleMode::overlay); });
    stale([&] { static_cast<void>(opened.storage->get_handle("main")); });
    stale([&] { static_cast<void>(root.children()); });
    require(root.get(fixture.item, "payload") == core::Value::string("durable new value") &&
                root.get(created, "payload") == core::Value::string("created in failed return") &&
                root.concept_of(created) == fixture.kind,
            "commit failure discarded required retained pending model state");
    // This property was not read through these handles before the failure.
    require(
        root.get(fixture.item, "untouched") == core::Value::string("uncached base property") &&
            fixed.get(fixture.item, "payload") == core::Value::string("base") &&
            child.get(fixture.item, "payload") == core::Value::string("other unit pending"),
        "stale read policy depends on a prior value cache or lost another unit's retained view");

    fixture_phase = "all native authorities released while retained readers survive";
    {
        s::Authority authority(fixture.folder);
        auto opening =
            authority.open(c::DatabaseId::from_uuid(fixture.database), f::LockHold::alone);
        auto writing = authority.unit(c::DatabaseId::from_uuid(fixture.database),
                                      c::UnitId::from_uuid(root.uuid()));
        auto child_writing = authority.unit(c::DatabaseId::from_uuid(fixture.database),
                                            c::UnitId::from_uuid(fixture.child));
        require(opening.proof().hold() == f::LockHold::alone &&
                    writing.proof().hold() == f::LockHold::alone &&
                    child_writing.proof().hold() == f::LockHold::alone,
                "failed session retained native writer/open authority");
    }
    fixture_phase = "fresh public native recovery";
    auto fresh = s::open(fixture.place.path);
    auto recovered = fresh.storage->get_handle("main");
    require(
        recovered.version().layers().front().change == before.next() &&
            recovered.get(fixture.item, "payload") == core::Value::string("durable new value") &&
            recovered.get(created, "payload") == core::Value::string("created in failed return"),
        "fresh native open did not recover the confirmed durable transaction");
    auto recovered_child = recovered.children().front();
    require(recovered_child.get(fixture.item, "payload") ==
                core::Value::string("durable new value"),
            "failed session's other unit pending write escaped into native recovery");
    recovered.start_transaction();
    recovered.set(fixture.item, "payload", core::Key::none(),
                  core::Value::string("fresh writer works"));
    recovered.commit();
    stale([&] { root.start_transaction(); });
    stale([&] { static_cast<void>(opened.storage->get_handle("main")); });
    require(root.get(fixture.item, "payload") == core::Value::string("durable new value") &&
                root.get(fixture.item, "untouched") ==
                    core::Value::string("uncached base property") &&
                fixed.get(fixture.item, "payload") == core::Value::string("base"),
            "fresh open revived or retargeted the old session's retained views");
}

enum class JournalOwner { root, child };

void admitted_journal_loss_retires_writing_and_keeps_retained_reads(JournalOwner owner,
                                                                    s::Refusal expected) {
    Fixture fixture;
    fixture_phase = "native admission before journal loss";
    auto opened = s::open(fixture.place.path);
    auto root = opened.storage->get_handle("main");
    auto child = root.children().front();
    auto &target = owner == JournalOwner::root ? root : child;
    auto &writer = owner == JournalOwner::root ? child : root;
    if (owner == JournalOwner::child) {
        target.start_transaction();
        target.set_store("warm", core::Key::none(), core::Value::boolean(true));
        target.commit();
    }
    auto fixed = target.fixed();
    const auto database = c::DatabaseId::from_uuid(fixture.database);
    const auto journal_unit = c::UnitId::from_uuid(target.uuid());
    const auto inventory =
        s::Discovery(fixture.folder).select(s::DatabaseSelector::by_id(database));
    const auto journal = inventory.journal_chain(journal_unit).front().journal;
    const auto original = fixture.place.path / ".gyldan" / journal.name.native();
    const auto saved = fixture.place.path / "original-journal";

    writer.start_transaction();
    writer.set(fixture.item, "payload", core::Key::none(), core::Value::string("pending value"));
    fixture_phase = "remove the admitted journal from the database directory";
    std::filesystem::rename(original, saved);
    std::optional<f::DiskFile> replacement;
    b::Bytes bytes;
    if (expected == s::Refusal::files_replaced) {
        std::filesystem::copy_file(saved, original);
        replacement.emplace(fixture.folder.open(journal.name, {f::FileAccess::read_only}));
        require(replacement->physical() != journal.physical, "journal copy reused file identity");
        bytes = replacement->read(b::ByteOffset::zero(), replacement->length());
    }

    fixture_phase = "write admission detects the journal loss";
    bool refused = false;
    try {
        target.start_transaction();
    } catch (const s::DatabaseRefused &error) {
        refused = error.reason() == expected && error.unit() == journal_unit;
    }
    require(refused, "write admission did not preserve the journal loss refusal");
    stale([&] { writer.commit(); });
    stale([&] { target.start_transaction(); });
    stale([&] { static_cast<void>(opened.storage->get_handle("main")); });
    stale([&] { static_cast<void>(target.fixed()); });
    if (owner == JournalOwner::root) {
        lifecycle_refused(expected, journal_unit,
                          [&] { static_cast<void>(writer.get(fixture.item, "payload")); });
    } else {
        require(writer.get(fixture.item, "payload") == core::Value::string("pending value"),
                "retirement lost retained Main reads");
    }
    require(writer.in_transaction() == core::InTransaction::none &&
                target.get(fixture.item, "payload") == core::Value::string("base") &&
                fixed.get(fixture.item, "untouched") ==
                    core::Value::string("uncached base property"),
            "retirement lost retained reads or left another unit's writer active");
    if (replacement) {
        require(replacement->read(b::ByteOffset::zero(), replacement->length()) == bytes,
                "the refused session wrote to the replacement journal");
    }

    fixture_phase = "session releases open and both writer locks after journal loss";
    s::Authority authority(fixture.folder);
    auto exclusive = authority.open(database, f::LockHold::alone);
    auto writing = authority.unit(database, c::UnitId::from_uuid(root.uuid()));
    auto child_writing = authority.unit(database, c::UnitId::from_uuid(child.uuid()));
    require(exclusive.proof().hold() == f::LockHold::alone &&
                writing.proof().hold() == f::LockHold::alone &&
                child_writing.proof().hold() == f::LockHold::alone,
            "the refused session retained native write authority");
}

std::filesystem::path displace_unadmitted_child_journal(const Fixture &fixture,
                                                        const std::filesystem::path &saved) {
    const auto inventory =
        s::Discovery(fixture.folder)
            .select(s::DatabaseSelector::by_id(c::DatabaseId::from_uuid(fixture.database)));
    const auto journals = inventory.database().journals(c::UnitId::from_uuid(fixture.child));
    require(journals.size() == 1, "expected exactly one unadmitted child journal");
    const auto original = fixture.place.path / ".gyldan" / journals.front().name.native();
    std::filesystem::rename(original, saved);
    return original;
}

void missing_unadmitted_journal_leaves_session_writable() {
    Fixture fixture;
    fixture_phase = "open root without admitting its child";
    auto opened = s::open(fixture.place.path);
    auto root = opened.storage->get_handle("main");
    const auto child_id = c::UnitId::from_uuid(fixture.child);
    static_cast<void>(
        displace_unadmitted_child_journal(fixture, fixture.place.path / "unadmitted-journal"));

    fixture_phase = "missing child before admission leaves the root writable";
    bool refused = false;
    try {
        static_cast<void>(root.children());
    } catch (const s::DatabaseRefused &error) {
        refused = error.reason() == s::Refusal::journal_missing && error.unit() == child_id;
    }
    require(refused, "missing unadmitted journal did not give the expected refusal");
    root.start_transaction();
    root.set_store("still-writable", core::Key::none(), core::Value::boolean(true));
    root.commit();
    require(root.try_get_store("still-writable") == core::Value::boolean(true),
            "failure admitting a new handle retired an established session");
}

void missing_cow_journal_does_not_block_new_concept() {
    Fixture fixture(core::HandleMode::cow);
    fixture_phase = "open only the parent of a retained COW child";
    auto opened = s::open(fixture.place.path);
    auto root = opened.storage->get_handle("main");
    const auto root_id = c::UnitId::from_uuid(root.uuid());
    const auto initial = opened.storage->opened();
    require(initial.size() == 1 && initial.front().unit == root_id,
            "the fixture admitted a unit other than the parent");
    const auto saved = fixture.place.path / "unadmitted-journal";
    const auto original = displace_unadmitted_child_journal(fixture, saved);

    fixture_phase = "commit an empty concept with the unadmitted COW journal displaced";
    root.start_transaction();
    const auto empty_concept = root.create_instance(core::builtins::concept_id, "Empty");
    root.commit();
    const auto final = opened.storage->opened();
    require(final.size() == 1 && final.front().unit == root_id &&
                !std::filesystem::exists(original) && std::filesystem::exists(saved),
            "the parent commit admitted or repaired the retained COW child");

    auto reopened = s::open(fixture.place.path, s::Access::read_only);
    require(reopened.storage->get_handle("main").try_find_concept("Empty") == empty_concept,
            "the committed empty concept was not visible after reopen");
}

enum class JournalChange {
    replaced_before_catchup,
    replaced_before_healthy_admission,
    replaced_on_dependency_reopen,
    lost_on_dependency_reopen,
    replaced_during_rescan,
    available_on_rescan,
    lost_on_target_reopen,
};

void journal_change_during_admission(JournalChange change) {
    namespace j = gyldan::journal;
    using Reopen = j::FileReopener<f::DiskFolder>;
    using Writer =
        j::JournalWriter<j::JournalTraits<f::DiskFile, Factory::Proof, f::SystemProcess, Reopen>>;
    Fixture fixture;
    FaultIoTraits::folders folders;
    fixture_phase = "publish a child checkpoint before the admission test";
    auto opened =
        s::Database<FaultIoTraits>::open(folders, f::FolderPath::from_native(fixture.place.path));
    auto root = opened.storage->get_handle("main");
    auto child = root.children().front();
    child.start_transaction();
    child.set_store("child", core::Key::none(), core::Value::string("published"));
    child.commit();
    auto fixed = child.fixed();
    if (change == JournalChange::lost_on_target_reopen) {
        // This fault targets a cold read-write reopen. Rollback releases the
        // cached journal. Warm journal loss is covered by the retirement test.
        child.start_transaction();
        child.rollback();
    }
    auto other = root.create_handle(core::HandleMode::overlay);

    const auto database = c::DatabaseId::from_uuid(fixture.database);
    const auto root_id = c::UnitId::from_uuid(root.uuid());
    const auto child_id = c::UnitId::from_uuid(child.uuid());
    const auto other_id = c::UnitId::from_uuid(other.uuid());
    const auto inventory =
        s::Discovery(fixture.folder).select(s::DatabaseSelector::by_id(database));
    const auto child_journal = inventory.journal_chain(child_id).front().journal;
    const auto root_journal = inventory.root_journal();
    const auto other_journal = inventory.journal_chain(other_id).front().journal;
    s::Authority authority(fixture.folder);
    if (change != JournalChange::replaced_before_healthy_admission &&
        change != JournalChange::lost_on_target_reopen) {
        fixture_phase = "append an unpublished child change under its writer lease";
        f::SystemProcess process;
        auto lease = authority.unit(database, child_id);
        auto writer = Writer::open(fixture.folder.open(child_journal.name), lease.held_lock(),
                                   process, Reopen{&fixture.folder, child_journal.name});
        const auto base = child.version();
        const auto prior = base.layers().front().change;
        auto edit = writer.begin(j::TransactionId::from_uuid(s::SystemUuidSource{}.next()));
        edit.add(core::encode(core::Records::begin(child.uuid(), base)));
        edit.add(core::encode(core::Records::set_store("child", core::Key::none(),
                                                       core::Value::string("unpublished"))));
        const auto commit = core::Commits::make(
            prior.next(), prior, {{core::OperationNumber::first(), core::ReplayEffect::effective}},
            {});
        edit.commit(commit.encoded());
    }

    auto &retained_writer =
        change == JournalChange::replaced_before_healthy_admission ? root : other;
    retained_writer.start_transaction();
    retained_writer.set_store("pending", core::Key::none(), core::Value::boolean(true));

    const auto &affected =
        change == JournalChange::lost_on_target_reopen ? child_journal : root_journal;
    const auto name = affected.name.native();
    const auto directory = fixture.place.path / ".gyldan";
    const auto original = directory / name;
    const auto saved = fixture.place.path / name;
    const auto replace_original = [&] {
        std::filesystem::rename(original, saved);
        std::filesystem::copy_file(saved, original);
    };
    const auto initial = fixture.folder.open(affected.name, {f::FileAccess::read_only});
    const auto bytes = initial.read(b::ByteOffset::zero(), initial.length());
    const auto before_scan = change == JournalChange::replaced_before_catchup ||
                             change == JournalChange::replaced_before_healthy_admission;
    if (before_scan) {
        replace_original();
    } else if (change == JournalChange::replaced_on_dependency_reopen) {
        std::filesystem::copy_file(original, saved);
    }

    const auto parent_folder = f::detail::NativeOperations::open_folder({}, fixture.place.path);
    FaultOperations::ReopenFault fault{
        name, other_journal.name.native(),
        [&](const auto &folder, const auto &filename, f::OpenOptions options) {
            if (change == JournalChange::replaced_on_dependency_reopen) {
                return f::detail::NativeOperations::open_file(parent_folder, filename, options);
            }
            if (change == JournalChange::replaced_during_rescan) {
                replace_original();
            } else if (change != JournalChange::available_on_rescan) {
                std::filesystem::rename(original, saved);
            }
            throw f::NotFound(f::detail::NativeOperations::subject(folder, filename));
        }};
    if (!before_scan) {
        FaultOperations::reopen_fault = &fault;
    }

    fixture_phase = "admit a child after its own journal or an ancestor journal changed";
    std::optional<s::DatabaseRefused> refused;
    try {
        child.start_transaction();
    } catch (const s::DatabaseRefused &error) {
        refused = error;
    }
    FaultOperations::reopen_fault = nullptr;
    require(fault.triggered != before_scan, "the expected journal reopen fault did not trigger");
    const auto missing = change == JournalChange::lost_on_dependency_reopen ||
                         change == JournalChange::lost_on_target_reopen;
    if (missing || change == JournalChange::replaced_during_rescan ||
        change == JournalChange::available_on_rescan) {
        // Only the Catalog scan reads this sibling journal's headers.
        if (fault.scans != 1) {
            throw std::runtime_error("journal loss did not trigger exactly one fresh scan (case " +
                                     std::to_string(static_cast<int>(change)) + ", observed " +
                                     std::to_string(fault.scans) + ")");
        }
    }
    if (change == JournalChange::available_on_rescan) {
        require(!refused && child.try_get_store("child") == core::Value::string("unpublished"),
                "catch-up did not retry the observed journal after transient absence");
        child.rollback();
        retained_writer.rollback();
        return;
    }

    require(refused &&
                refused->reason() ==
                    (missing ? s::Refusal::journal_missing : s::Refusal::files_replaced) &&
                refused->unit() == affected.header.unit && refused->file() == affected.header.file,
            "admission did not report the affected journal's identity and refusal");
    stale([&] { retained_writer.commit(); });
    stale([&] { root.start_transaction(); });
    stale([&] { child.start_transaction(); });
    stale([&] { static_cast<void>(opened.storage->get_handle("main")); });
    require(retained_writer.in_transaction() == core::InTransaction::none,
            "retirement left another unit's writer active");
    const auto main_lost = change != JournalChange::lost_on_target_reopen &&
                           change != JournalChange::replaced_on_dependency_reopen;
    const auto retained = [&](const core::Handle &handle, auto name, const core::Value &value) {
        if (main_lost && handle.uuid() != root.uuid()) {
            lifecycle_refused(refused->reason(), root_id,
                              [&] { static_cast<void>(handle.try_get_store(name)); });
        } else {
            require(handle.try_get_store(name) == value, "retirement changed a retained view");
        }
    };
    retained(fixed, "child", core::Value::string("published"));
    retained(retained_writer, "pending", core::Value::boolean(true));
    if (!missing) {
        const auto &replacement_directory =
            change == JournalChange::replaced_on_dependency_reopen ? fixture.place.path : directory;
        auto replacement_folder =
            fixture.folders.open(f::FolderPath::from_native(replacement_directory));
        const auto replacement = replacement_folder.open(affected.name, {f::FileAccess::read_only});
        require(replacement.physical() != affected.physical &&
                    replacement.read(b::ByteOffset::zero(), replacement.length()) == bytes,
                "the refused session wrote to the replacement journal");
    }
    auto exclusive = authority.open(database, f::LockHold::alone);
    auto root_writing = authority.unit(database, root_id);
    auto child_writing = authority.unit(database, child_id);
    auto other_writing = authority.unit(database, other_id);
    require(exclusive.proof().hold() == f::LockHold::alone &&
                root_writing.proof().hold() == f::LockHold::alone &&
                child_writing.proof().hold() == f::LockHold::alone &&
                other_writing.proof().hold() == f::LockHold::alone,
            "admission rejection retained native write authority");
}

void definite_native_staging_failure_rolls_back_locally_and_retries_same_session() {
    Fixture fixture;
    {
        FaultIoTraits::folders folders;
        fixture_phase = "public staging-fault native open";
        auto opened = s::Database<FaultIoTraits>::open(
            folders, f::FolderPath::from_native(fixture.place.path));
        auto root = opened.storage->get_handle("main");
        auto child = root.children().front();
        root.start_transaction();
        const auto newborn = root.create_instance(fixture.kind, "");
        // Emit one complete records chunk first. The next append fails partway,
        // so recovery must finalize a real abandoned assembly, not just cut three
        // bytes that never formed a frame.
        root.set(fixture.item, "payload", core::Key::none(),
                 core::Value::string(std::string(80U << 10, 'x')));
        FaultOperations::fail_append = true;
        bool exact = false;
        fixture_phase = "actual partial native record append";
        try {
            root.set(fixture.item, "payload", core::Key::none(),
                     core::Value::string(std::string(80U << 10, 'y')));
        } catch (const e::JournalError &error) {
            require(error.phase() == e::JournalPhase::staging &&
                        error.result().failure == e::JournalFailure::io &&
                        error.result().durability == e::Durability::refused,
                    "staging append lost its definite noncommit phase");
            try {
                std::rethrow_exception(error.result().cause);
            } catch (const f::IoError &cause) {
                exact = cause.fault() == f::IoFault::append &&
                        cause.code() == std::errc::no_space_on_device;
            }
        }
        require(exact && !FaultOperations::fail_append &&
                    root.in_transaction() == core::InTransaction::open,
                "partial native staging failure did not retain the explicit failed marker");
        require(root.get(fixture.item, "payload") == core::Value::string("base") &&
                    root.get(fixture.item, "untouched") ==
                        core::Value::string("uncached base property"),
                "known noncommit staging failure did not return reads to the pinned base");
        bool gone = false;
        try {
            root.concept_of(newborn);
        } catch (const core::KeyError &error) {
            gone = error.reason() == core::KeyFault::unknown_instance;
        }
        require(gone, "new instance from a failed staging transaction remained visible");
        fixture_phase = "other unit remains writable";
        child.start_transaction();
        child.set(fixture.item, "payload", core::Key::none(),
                  core::Value::string("child remains healthy"));
        child.commit();
        fixture_phase = "sticky explicit end acknowledges original staging failure";
        bool sticky = false;
        try {
            root.rollback();
        } catch (const e::JournalError &error) {
            try {
                std::rethrow_exception(error.result().cause);
            } catch (const f::IoError &cause) {
                sticky = cause.fault() == f::IoFault::append &&
                         cause.code() == std::errc::no_space_on_device;
            }
        }
        require(sticky && root.in_transaction() == core::InTransaction::none,
                "explicit end failed to consume and rethrow the sticky staging failure");
        fixture_phase = "same opened native session resumes after staging failure";
        root.start_transaction();
        root.set(fixture.item, "payload", core::Key::none(),
                 core::Value::string("same session retry"));
        root.commit();
        require(root.get(fixture.item, "payload") == core::Value::string("same session retry") &&
                    opened.storage->get_handle("main").get(fixture.item, "payload") ==
                        core::Value::string("same session retry") &&
                    child.get(fixture.item, "payload") ==
                        core::Value::string("child remains healthy"),
                "retry required a new session or damaged an independent child transaction");
        root.start_transaction();
        root.set(fixture.item, "payload", core::Key::none(),
                 core::Value::string("second later commit"));
        root.commit();
    }
    fixture_phase = "journal-only full replay after two post-staging commits";
    const auto selected =
        s::Discovery(fixture.folder)
            .select(s::DatabaseSelector::by_id(c::DatabaseId::from_uuid(fixture.database)));
    for (const auto &file : selected.database().files()) {
        if (file.header.role == c::FileRole::unit_root ||
            file.header.role == c::FileRole::unit_segment) {
            fixture.folder.remove(file.name);
        }
    }
    auto replayed = s::open(fixture.place.path);
    require(replayed.storage->get_handle("main").get(fixture.item, "payload") ==
                core::Value::string("second later commit"),
            "full replay disagreed with opaque native positions after abandoned staging chunks");
}

void receipt_finalization_failure_repairs_the_native_journal() {
    class Runner final : public core::MigrationRunner {
      public:
        std::string runtime_manifest() const override {
            return R"({"cache_tag":"test","environment_digest":"0000000000000000000000000000000000000000000000000000000000000000","implementation":"cpython","modules":[],"python_version":"3.13","runner":"gyldan.python_migration.v1"})";
        }

        void invoke(const core::MigrationInvocation &, const core::MigrationRecordReader &,
                    core::MigrationRecordTarget &target) override {
            target.set("payload", core::Key::none(), core::Value::string("converted"));
        }
    };

    Fixture fixture;
    const auto key = core::Key::none();
    constexpr std::string_view padding_property = "receipt_failure_padding";
    const auto accepted_value = core::Value::string("post-repair target edit");
    std::optional<core::Value> accepted_receipt;
    core::Uuid discarded;
    core::Key receipt_key = key;
    std::optional<core::Version> original;
    {
        FaultIoTraits::folders folders;
        auto opened = s::Database<FaultIoTraits>::open(
            folders, f::FolderPath::from_native(fixture.place.path));
        auto root = opened.storage->get_handle("main");
        auto child = root.children().front();
        original = root.version();
        fixture_phase = "publish native bulk migration through guarded stage";
        const auto runner = std::make_shared<Runner>();
        root.set_migration_runner(runner);
        root.start_transaction();
        root.install_migrations();
        root.commit();
        const std::string source = "class Convert:\n    pass\n";
        const core::ConceptDescriptor target{
            fixture.kind, "Thing", {}, root.own_property_definitions(fixture.kind)};
        const auto prepared = root.prepare_schema_change(
            {fixture.kind,
             "convert_payload",
             {target},
             core::PythonMigrationScript{source, "Convert", runner->runtime_manifest(),
                                         core::migration_encoding::digest(source)},
             {},
             {},
             {},
             core::ValidatorRetention::retain_existing});
        const auto assessment = root.check_migrations(prepared, {});
        require(assessment.eligible() && assessment.complete(),
                "native conversion preflight failed");
        root.start_transaction();
        root.stage_schema_change(root.transaction_info()->attempt, prepared, assessment);
        root.commit();
        const auto step = *root.get(fixture.kind, "migration_head").as_reference();
        const auto target_id = *root.get(step, "target_schema").as_reference();
        receipt_key = e::migration::receipt_key(fixture.item, target_id);
        const auto receipt = [&] {
            return root.try_get_store(e::migration::applied_store_property, receipt_key);
        };
        const auto base = root.version();

        fixture_phase = "stage bulk result and fill the final receipt journal chunk";
        root.start_transaction();
        const auto attempt = root.transaction_info()->attempt;
        require(root.run_migrations(fixture.kind) == 1 && receipt(), "bulk receipt did not stage");
        discarded = *receipt()->as_reference();
        // Editing an owned slot changes writes_digest. This oversized edit also
        // flushes all preceding records, leaving the next records chunk empty.
        const auto buffer = b::NumberAccess::raw(gyldan::journal::WriterOptions{}.buffer);
        root.set(fixture.item, "payload", key,
                 core::Value::string(std::string(buffer + 1024, 'x')));
        const auto framed_size = [&](const auto &value) {
            const auto record = core::Records::set_store(padding_property, key, value);
            return 4 + record.encoded().size();
        };
        const auto probe = core::Value::string(std::string(buffer - 1, 'p'));
        const auto padding =
            core::Value::string(std::string(2 * (buffer - 1) - framed_size(probe), 'p'));
        require(framed_size(padding) == buffer - 1,
                "modeled record did not leave one byte for receipt finalization");
        root.set_store(padding_property, key, padding);

        const auto is_staging_failure = [&](const e::JournalError &error) {
            require(error.phase() == e::JournalPhase::staging &&
                        error.result().failure == e::JournalFailure::io && error.known_noncommit(),
                    "the append did not fail during definite receipt staging");
            require(error.handle_uuid() == root.uuid() && error.attempt_uuid() == attempt,
                    "commit-time receipt staging lost the exact handle and attempt");
            try {
                std::rethrow_exception(error.result().cause);
            } catch (const f::IoError &cause) {
                return cause.fault() == f::IoFault::append &&
                       cause.code() == std::errc::no_space_on_device;
            }
        };
        fixture_phase = "fail the actual receipt digest append and preserve its noncommit";
        FaultOperations::fail_append = true;
        bool exact = false;
        try {
            root.commit();
        } catch (const e::JournalError &error) {
            exact = is_staging_failure(error);
        }
        require(exact && !FaultOperations::fail_append,
                "receipt failure lost its partial-append cause");
        const auto failed = root.transaction_info();
        require(failed && failed->rollback_only && failed->attempt == attempt &&
                    failed->base == base && root.version() == base,
                "receipt staging failure did not restore the known-noncommit attempt base");
        require(!receipt() && !root.try_get_store(padding_property, key),
                "receipt or unrelated padding remained visible in the failed attempt");

        child.start_transaction();
        child.set_store("independent_child", key, core::Value::boolean(true));
        child.commit();
        fixture_phase = "acknowledge the receipt staging failure and repair in the same session";
        bool sticky = false;
        try {
            root.rollback();
        } catch (const e::JournalError &error) {
            sticky = is_staging_failure(error);
        }
        require(sticky && !root.transaction_info(),
                "rollback did not acknowledge the sticky error");
        root.start_transaction();
        require(root.run_migrations(fixture.kind) == 1 && receipt(),
                "same native session could not convert after journal repair");
        accepted_receipt = receipt();
        require(accepted_receipt->as_reference() != discarded, "retry reused the refused receipt");
        root.set(fixture.item, "payload", key, accepted_value);
        root.commit();
        // The public Shared outcome lookup uses trusted physical journal marks.
        // Repair records the abort that this lookup requires for noncommit.
        require(opened.storage->transaction_outcome(root.uuid(), attempt) ==
                    core::TransactionOutcome::not_committed(),
                "repaired journal did not prove the old attempt's noncommit");
        require(root.get(fixture.item, "payload") == accepted_value &&
                    child.try_get_store("independent_child", key) == core::Value::boolean(true),
                "repair lost the retry or the unrelated unit's commit");
    }

    fixture_phase = "journal-only replay after receipt staging failure and native repair";
    const auto selected =
        s::Discovery(fixture.folder)
            .select(s::DatabaseSelector::by_id(c::DatabaseId::from_uuid(fixture.database)));
    for (const auto &file : selected.database().files()) {
        if (file.header.role == c::FileRole::unit_root ||
            file.header.role == c::FileRole::unit_segment) {
            fixture.folder.remove(file.name);
        }
    }
    auto replayed = s::open(fixture.place.path);
    auto after = replayed.storage->get_handle("main");
    require(after.get(fixture.item, "payload") == accepted_value &&
                after.at(*original).get(fixture.item, "payload") == core::Value::string("base") &&
                after.try_get_store(e::migration::applied_store_property, receipt_key) ==
                    accepted_receipt &&
                !after.try_get_store(padding_property, key) &&
                after.children().front().try_get_store("independent_child", key) ==
                    core::Value::boolean(true),
            "replay recovered receipt staging from the wrong attempt or changed history");
    bool gone = false;
    try {
        after.concept_of(discarded);
    } catch (const core::KeyError &error) {
        gone = error.reason() == core::KeyFault::unknown_instance;
    }
    require(gone, "journal replay recovered the discarded migration receipt");
}
} // namespace

int main() {
    try {
        consecutive_commits_reuse_writable_files_until_rollback(false);
        consecutive_commits_reuse_writable_files_until_rollback(true);
        rotating_overlays_drop_old_writer_and_observe_foreign_commit();
        rebuild_open_lease_failure_retires_only_after_authority_is_lost(OpenLeaseFailure::upgrade);
        rebuild_open_lease_failure_retires_only_after_authority_is_lost(
            OpenLeaseFailure::upgrade_and_reacquisition);
        rebuild_open_lease_failure_retires_only_after_authority_is_lost(
            OpenLeaseFailure::downgrade);
        admitted_journal_loss_retires_writing_and_keeps_retained_reads(JournalOwner::child,
                                                                       s::Refusal::files_replaced);
        admitted_journal_loss_retires_writing_and_keeps_retained_reads(JournalOwner::child,
                                                                       s::Refusal::journal_missing);
        admitted_journal_loss_retires_writing_and_keeps_retained_reads(JournalOwner::root,
                                                                       s::Refusal::journal_missing);
        missing_unadmitted_journal_leaves_session_writable();
        missing_cow_journal_does_not_block_new_concept();
        journal_change_during_admission(JournalChange::lost_on_dependency_reopen);
        journal_change_during_admission(JournalChange::replaced_before_healthy_admission);
        journal_change_during_admission(JournalChange::replaced_before_catchup);
        journal_change_during_admission(JournalChange::replaced_on_dependency_reopen);
        journal_change_during_admission(JournalChange::replaced_during_rescan);
        journal_change_during_admission(JournalChange::available_on_rescan);
        journal_change_during_admission(JournalChange::lost_on_target_reopen);
        confirmed_commit_failure_retires_writing_and_keeps_retained_reads();
        definite_native_staging_failure_rolls_back_locally_and_retries_same_session();
        receipt_finalization_failure_repairs_the_native_journal();
    } catch (const std::exception &error) {
        std::cerr << fixture_phase << ": " << error.what() << '\n';
        return 1;
    }
}
