#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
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

struct FaultOperations : f::detail::NativeOperations {
    struct Replacement {
        std::filesystem::path name;
        folder_handle folder;
    };

    inline static bool fail_append = false;
    inline static thread_local const Replacement *replace_on_write = nullptr;

    static file_handle open_file(const folder_handle &folder, const std::filesystem::path &name,
                                 f::OpenOptions options) {
        if (replace_on_write && replace_on_write->name == name &&
            options.access == f::FileAccess::read_write) {
            const auto *replacement = std::exchange(replace_on_write, nullptr);
            return f::detail::NativeOperations::open_file(replacement->folder, name, options);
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

    Fixture() {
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
        child = root.create_handle(core::HandleMode::overlay).uuid();
    }
};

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
    require(writer.in_transaction() == core::InTransaction::none &&
                writer.get(fixture.item, "payload") == core::Value::string("pending value") &&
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

void missing_unadmitted_journal_leaves_session_writable() {
    Fixture fixture;
    fixture_phase = "open root without admitting its child";
    auto opened = s::open(fixture.place.path);
    auto root = opened.storage->get_handle("main");
    const auto database = c::DatabaseId::from_uuid(fixture.database);
    const auto child_id = c::UnitId::from_uuid(fixture.child);
    const auto inventory =
        s::Discovery(fixture.folder).select(s::DatabaseSelector::by_id(database));
    const auto journals = inventory.database().journals(child_id);
    require(journals.size() == 1, "expected exactly one unadmitted child journal");
    std::filesystem::rename(fixture.place.path / ".gyldan" / journals.front().name.native(),
                            fixture.place.path / "unadmitted-journal");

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

enum class ReplacementTiming { before_inventory, writable_reopen };

void replaced_catchup_dependency_retires_session(ReplacementTiming timing) {
    namespace j = gyldan::journal;
    using Reopen = j::FileReopener<f::DiskFolder>;
    using Writer =
        j::JournalWriter<j::JournalTraits<f::DiskFile, Factory::Proof, f::SystemProcess, Reopen>>;
    Fixture fixture;
    FaultIoTraits::folders folders;
    fixture_phase = "native admission before a journal-only child commit";
    auto opened =
        s::Database<FaultIoTraits>::open(folders, f::FolderPath::from_native(fixture.place.path));
    auto root = opened.storage->get_handle("main");
    auto child = root.children().front();
    child.start_transaction();
    child.set_store("child", core::Key::none(), core::Value::string("published"));
    child.commit();
    auto fixed = child.fixed();

    const auto database = c::DatabaseId::from_uuid(fixture.database);
    const auto root_id = c::UnitId::from_uuid(root.uuid());
    const auto child_id = c::UnitId::from_uuid(child.uuid());
    const auto inventory =
        s::Discovery(fixture.folder).select(s::DatabaseSelector::by_id(database));
    const auto child_journal = inventory.journal_chain(child_id).front().journal;
    const auto root_journal = inventory.root_journal();
    s::Authority authority(fixture.folder);
    fixture_phase = "append an unpublished child change under its writer lease";
    {
        f::SystemProcess process;
        auto lease = authority.unit(database, child_id);
        auto writer = Writer::open(fixture.folder.open(child_journal.name), lease.proof(), process,
                                   Reopen{&fixture.folder, child_journal.name});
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

    const auto root_name = root_journal.name.native();
    const auto directory = fixture.place.path / ".gyldan";
    const auto original = directory / root_name;
    const auto saved = fixture.place.path / root_name;
    if (timing == ReplacementTiming::before_inventory) {
        fixture_phase = "replace an admitted dependency before the catch-up scan";
        std::filesystem::rename(original, saved);
        std::filesystem::copy_file(saved, original);
    } else {
        fixture_phase = "substitute a distinct root journal on writable dependency reopen";
        std::filesystem::copy_file(original, saved);
    }
    const auto &replacement_directory =
        timing == ReplacementTiming::before_inventory ? directory : fixture.place.path;
    auto replacement_folder =
        fixture.folders.open(f::FolderPath::from_native(replacement_directory));
    const auto replacement = replacement_folder.open(root_journal.name, {f::FileAccess::read_only});
    const auto bytes = replacement.read(b::ByteOffset::zero(), replacement.length());
    require(replacement.physical() != root_journal.physical,
            "catch-up journal copy reused file identity");
    const FaultOperations::Replacement fault{
        root_name, f::detail::NativeOperations::open_folder({}, replacement_directory)};
    if (timing == ReplacementTiming::writable_reopen) {
        FaultOperations::replace_on_write = &fault;
    }
    bool refused = false;
    try {
        child.start_transaction();
    } catch (const s::DatabaseRefused &error) {
        refused = error.reason() == s::Refusal::files_replaced && error.unit() == root_id &&
                  error.file() == root_journal.header.file;
    }
    const auto *unused_fault = std::exchange(FaultOperations::replace_on_write, nullptr);
    require(refused && !unused_fault,
            "catch-up did not preserve the dependency journal replacement refusal");
    stale([&] { root.start_transaction(); });
    stale([&] { child.start_transaction(); });
    stale([&] { static_cast<void>(opened.storage->get_handle("main")); });
    require(fixed.try_get_store("child") == core::Value::string("published") &&
                replacement.read(b::ByteOffset::zero(), replacement.length()) == bytes,
            "catch-up retirement changed a retained view or wrote to the replacement journal");
    auto exclusive = authority.open(database, f::LockHold::alone);
    auto root_writing = authority.unit(database, root_id);
    auto child_writing = authority.unit(database, child_id);
    require(exclusive.proof().hold() == f::LockHold::alone &&
                root_writing.proof().hold() == f::LockHold::alone &&
                child_writing.proof().hold() == f::LockHold::alone,
            "catch-up rejection retained native write authority");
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
} // namespace

int main() {
    try {
        admitted_journal_loss_retires_writing_and_keeps_retained_reads(JournalOwner::child,
                                                                       s::Refusal::files_replaced);
        admitted_journal_loss_retires_writing_and_keeps_retained_reads(JournalOwner::child,
                                                                       s::Refusal::journal_missing);
        admitted_journal_loss_retires_writing_and_keeps_retained_reads(JournalOwner::root,
                                                                       s::Refusal::journal_missing);
        missing_unadmitted_journal_leaves_session_writable();
        replaced_catchup_dependency_retires_session(ReplacementTiming::before_inventory);
        replaced_catchup_dependency_retires_session(ReplacementTiming::writable_reopen);
        confirmed_commit_failure_retires_writing_and_keeps_retained_reads();
        definite_native_staging_failure_rolls_back_locally_and_retries_same_session();
    } catch (const std::exception &error) {
        std::cerr << fixture_phase << ": " << error.what() << '\n';
        return 1;
    }
}
