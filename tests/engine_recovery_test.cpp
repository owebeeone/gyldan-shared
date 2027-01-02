#include <filesystem>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <gyldan/shared/engine_recovery.h>
#include <gyldan/shared/replay_source.h>

namespace {
namespace s = gyldan::shared;
namespace e = gyldan::engine;
namespace c = gyldan::catalog;
namespace j = gyldan::journal;
namespace f = gyldan::files;
namespace b = gyldan::base;
namespace core = gyldan::core;
using Factory = s::NativeFactory<>;
using Database = e::BasicDatabase<Factory>;
using Receiver = s::EngineRecoveryReceiver<Factory>;
const auto fixture_database = b::Uuid::parse("00000000-0000-4000-8000-000000000901");
const auto fixture_root = b::Uuid::parse("00000000-0000-4000-8000-000000000903");
const auto fixture_invalid = b::Uuid::parse("00000000-0000-4000-8000-000000000999");
const char *fixture_phase = "starting";

void require(bool value, const char *message) {
    if (!value) {
        throw std::runtime_error(message);
    }
}

struct NoModelUuids {
    std::function<b::Uuid()> draw = []() -> b::Uuid {
        throw std::runtime_error("recovery drew a model UUID");
    };

    b::Uuid next() {
        return draw();
    }
};

struct Folder {
    std::filesystem::path path = std::filesystem::temp_directory_path() /
                                 ("shared-engine-recovery-" + f::SystemUuidSource{}.next().text());
    f::DiskFolders folders;
    f::DiskFolders::folder folder = [&] {
        // Existing native test directory; not a claim about Files' Windows
        // durable recursive-directory creation support.
        std::filesystem::create_directories(path);
        return folders.open(f::FolderPath::from_native(path));
    }();
    std::shared_ptr<const f::SystemProcess> process = std::make_shared<const f::SystemProcess>();

    Factory::Context context() {
        auto control = std::make_shared<s::SessionControl<>>(s::Access::read_write, process);
        Factory::Context result{folder,
                                c::DatabaseId::from_uuid(fixture_database),
                                c::DatabaseStem::from_text("recovery"),
                                process,
                                {},
                                {},
                                control};
        result.options.segment_size = gyldan::generations::SegmentSize::smallest().bytes();
        result.root_unit = c::UnitId::from_uuid(fixture_root);
        return result;
    }

    ~Folder() {
        try {
            const auto absolute = std::filesystem::weakly_canonical(path);
            if (absolute.parent_path() !=
                    std::filesystem::weakly_canonical(std::filesystem::temp_directory_path()) ||
                !absolute.filename().string().starts_with("shared-engine-recovery-")) {
                return;
            }
            for (const auto &name : folder.entries()) {
                folder.remove(name);
            }
            std::filesystem::remove_all(absolute);
        } catch (...) { /* Preserve the test result. */
        }
    }
};

auto router(Factory factory) {
    return s::JournalRouter([factory](core::Uuid unit) { return factory.journal_binding(unit); },
                            s::SessionJournalSink{factory.control()});
}

c::KnownFile journal(Folder &owner) {
    auto selected =
        s::Discovery(owner.folder)
            .select(s::DatabaseSelector::by_id(c::DatabaseId::from_uuid(fixture_database)));
    return selected.journal_chain(c::UnitId::from_uuid(fixture_root)).front().journal;
}

b::Bytes bytes(Folder &owner, const f::FileName &filename) {
    auto file = owner.folder.open(filename, {f::FileAccess::read_only});
    return file.read(b::ByteOffset::zero(), file.length());
}

void copy_journal(Folder &from, Folder &to) {
    const auto input = journal(from);
    const auto output = journal(to);
    auto file = to.folder.open(output.name);
    file.truncate(b::ByteCount::zero());
    file.append(bytes(from, input.name));
    file.sync();
}

struct ReadFile {
    f::DiskFolders::folder folder;
    f::FileName filename;

    auto operator()() {
        return folder.open(filename, {f::FileAccess::read_only});
    }
};

using Reopen = j::FileReopener<f::DiskFolders::folder>;
using NativeTraits =
    j::JournalTraits<f::DiskFolders::folder::file, Factory::Proof, f::SystemProcess, Reopen>;
using Adapter = s::JournalAdapter<NativeTraits>;

auto source(Folder &owner, const std::shared_ptr<Factory::Proof> &proof) {
    const auto info = journal(owner);
    auto adapter = Adapter::open(owner.folder.open(info.name), *proof, *owner.process,
                                 Reopen{&owner.folder, info.name}, fixture_root);
    return s::ReplaySource(std::move(adapter), ReadFile{owner.folder, info.name});
}

template <class Source> struct ObservedSource {
    Source source;
    unsigned captures = 0, barriers = 0;

    void prepare() {
        source.prepare();
    }

    void verify_boundary(const j::JournalPosition &position,
                         std::optional<j::TransactionId> previous) {
        source.verify_boundary(position, previous);
    }

    auto latest_transaction() {
        return source.latest_transaction();
    }

    bool latest_commit_follows(const j::JournalPosition &before,
                               std::optional<j::TransactionId> previous, j::TransactionId own) {
        return source.latest_commit_follows(before, previous, own);
    }

    auto beginning_position() {
        return source.beginning_position();
    }

    auto capture(std::optional<j::JournalPosition> after = {}) {
        ++captures;
        return source.capture(after);
    }

    void make_durable() {
        ++barriers;
        source.make_durable();
    }
};

struct Live {
    Folder files;
    Factory factory{files.context()};
    Database database{fixture_database, factory};
    std::unique_ptr<core::Storage> session =
        database.open(b::CountingUuidSource{}, router(factory));
    core::Handle root = session->get_handle("main");

    void set(std::string value) {
        root.start_transaction();
        root.set_store("payload", core::Key::none(), core::Value::string(std::move(value)));
        root.commit();
    }
};

// Make native candidate files first, then install the immutable logical source
// journal and obtain fresh Catalog observations. The candidate model is empty.
struct Target {
    Folder files;
    std::optional<Factory> factory;
    std::optional<Factory::Storage> storage;

    explicit Target(Folder &from) {
        Factory creating(files.context());
        auto empty = creating.prepare({fixture_root, {}, "main"});
        const auto spec = empty.native().spec();
        {
            auto release_creation = empty.begin();
            release_creation->abort();
        }
        copy_journal(from, files);
        factory.emplace(files.context());
        storage = factory->admit({spec, journal(files), s::Opened::rebuilt});
        require(storage->latest().empty(), "test candidate was not empty");
    }
};

void fresh_replay_incremental_catch_up_and_healthy_fast_path() {
    fixture_phase = "live bootstrap";
    Live live;
    live.root.start_transaction();
    live.root.set_store("payload", core::Key::none(), core::Value::string("first"));
    for (unsigned i = 0; i < 320; ++i) {
        const auto key = core::Key::text(std::to_string(i));
        live.root.set_store("metric", key, core::Value::string("obsolete"));
        live.root.set_store("metric", key, core::Value::string(std::to_string(i)));
    }
    live.root.commit();
    auto child = live.root.create_handle(core::HandleMode::overlay);
    const auto child_id = child.uuid();
    Target target(live.files);
    s::Authority authority(target.files.folder);
    auto lease = authority.unit(c::DatabaseId::from_uuid(fixture_database),
                                c::UnitId::from_uuid(fixture_root));
    auto borrowing = target.factory->borrow_writing(fixture_root, lease.proof_handle());
    auto input = ObservedSource{source(target.files, lease.proof_handle())};
    Database empty(fixture_database, *target.factory);
    auto captured = target.storage->latest();
    Receiver receiver(empty, *target.storage, captured, c::UnitId::from_uuid(fixture_root),
                      {input.beginning_position(), {}}, Database::ReplayMode::fresh,
                      Database::ChildReplayPolicy::full, {}, {},
                      s::detail::replay_paging(target.files.folder, b::ByteCount::bytes(8193)));
    const auto source_bytes = bytes(target.files, journal(target.files).name);
    fixture_phase = "fresh streaming recovery";
    const auto result = s::catch_up(input, receiver.represented(), receiver);
    require(result.applied != s::AppliedChanges::none() && input.barriers == 1,
            "fresh replay did not establish its source durability barrier");
    require(lease.proof().status() == f::LockStatus::held,
            "replay publication released the retained caller lease");
    auto recovered = receiver.finish();
    auto recovered_session = recovered.open(NoModelUuids{}, router(*target.factory));
    auto root = recovered_session->get_handle("main");
    require(root.version().layers().front().change == core::ChangeNumber::first().next() &&
                root.try_get_store("payload") == core::Value::string("first"),
            "native replay diverged from live Engine model");
    for (unsigned i = 0; i < 320; ++i) {
        const auto key = core::Key::text(std::to_string(i));
        require(root.try_get_store("metric", key) == core::Value::string(std::to_string(i)),
                "streamed store replay lost an effective write");
    }
    require(root.find_concept("concept") == core::builtins::concept_id &&
                root.children().size() == 1,
            "bootstrap or child adoption was not replayed");
    auto child_storage = target.factory->open(child_id);
    auto child_view = child_storage.latest();
    require(!e::ModelLayout<Factory::Storage>::publication(child_view),
            "child initial checkpoint stole parent attempt anchor");
    require(bytes(target.files, journal(target.files).name) == source_bytes,
            "recovery appended or rewrote logical journal input");
    recovered_session.reset();
    fixture_phase = "new source change";
    live.set("second");
    copy_journal(live.files, target.files);
    Database adopted(fixture_database, *target.factory);
    adopted.adopt(*target.storage);
    auto delta = ObservedSource{source(target.files, lease.proof_handle())};
    auto represented_view = target.storage->latest();
    const auto link = e::ModelLayout<Factory::Storage>::publication(represented_view);
    require(link.has_value(), "recovered publication lacked native anchor");
    Receiver incremental(
        adopted, *target.storage, represented_view, c::UnitId::from_uuid(fixture_root),
        s::JournalPublication::decode(link->prior), Database::ReplayMode::catch_up,
        Database::ChildReplayPolicy::adoption_only, {}, {},
        s::detail::replay_paging(target.files.folder, b::ByteCount::zero()));
    fixture_phase = "incremental streaming catch-up";
    const auto advanced = s::catch_up(delta, incremental.represented(), incremental);
    require(advanced.applied == s::AppliedChanges::none().next() && delta.barriers == 1,
            "incremental replay repeated represented transactions");
    auto completed = incremental.finish();
    auto current_session = completed.open(NoModelUuids{}, router(*target.factory));
    auto current = current_session->get_handle("main");
    require(current.version().layers().front().change ==
                    core::ChangeNumber::first().next().next() &&
                current.try_get_store("payload") == core::Value::string("second"),
            "incremental Engine model did not advance exactly once");
    current_session.reset();
    fixture_phase = "healthy no-record fast path";
    auto healthy_source = ObservedSource{source(target.files, lease.proof_handle())};
    auto healthy_view = target.storage->latest();
    const auto healthy_link = e::ModelLayout<Factory::Storage>::publication(healthy_view);
    Receiver healthy(completed, *target.storage, healthy_view, c::UnitId::from_uuid(fixture_root),
                     s::JournalPublication::decode(healthy_link->prior),
                     Database::ReplayMode::catch_up);
    const auto unchanged = s::catch_up(healthy_source, healthy.represented(), healthy);
    require(unchanged.disposition == s::RecoveryDisposition::as_found &&
                healthy_source.captures == 0 && healthy_source.barriers == 0,
            "healthy checkpoint fast path scanned record history or rewrote input");
    static_cast<void>(healthy.finish());
}

void missing_external_ancestry_refuses_before_any_model_mutation() {
    fixture_phase = "missing ancestor fixture";
    Live live;
    live.set("eligible prefix");
    auto external =
        s::Authority(live.files.folder)
            .unit(c::DatabaseId::from_uuid(fixture_database), c::UnitId::from_uuid(fixture_root));
    // Use public Journal/Core writers to create a structurally sound child
    // whose recorded view names an unavailable external ancestor coordinate.
    const auto info = journal(live.files);
    auto adapter =
        Adapter::open(live.files.folder.open(info.name), external.held_lock(), *live.files.process,
                      Reopen{&live.files.folder, info.name}, fixture_root);
    auto attempt = adapter.begin(fixture_root, fixture_invalid);
    attempt.add(core::Records::child(
        b::Uuid::parse("00000000-0000-4000-8000-000000000998"),
        {{fixture_root, core::HandleMode::overlay,
          core::Version::compose(
              {fixture_root, core::ChangeNumber::first().next()},
              {{core::HandleMode::overlay,
                core::Version::compose(
                    {fixture_invalid, core::ChangeNumber::before_first()})}})}}));
    attempt.make_durable(
        core::Commits::make(std::nullopt, core::ChangeNumber::first().next(), {}, {}));
    Target target(live.files);
    auto lease =
        s::Authority(target.files.folder)
            .unit(c::DatabaseId::from_uuid(fixture_database), c::UnitId::from_uuid(fixture_root));
    auto borrowing = target.factory->borrow_writing(fixture_root, lease.proof_handle());
    auto input = ObservedSource{source(target.files, lease.proof_handle())};
    Database empty(fixture_database, *target.factory);
    const auto captured = target.storage->latest();
    Receiver receiver(empty, *target.storage, captured, c::UnitId::from_uuid(fixture_root),
                      {input.beginning_position(), {}}, Database::ReplayMode::fresh);
    bool refused = false;
    try {
        static_cast<void>(s::catch_up(input, receiver.represented(), receiver));
    } catch (const s::RecoveryRefused &error) {
        refused = error.fault() == s::RecoveryFault::missing_dependencies;
    }
    require(refused && input.barriers == 0 && target.storage->latest().empty() &&
                target.storage->latest().generation() == captured.generation(),
            "external dependency refusal applied an eligible prefix first");
}

void parent_only_recovery_keeps_child_adoption_without_child_files() {
    fixture_phase = "parent-only adoption recovery";
    Live live;
    live.set("parent value");
    const auto child_id = live.root.create_handle(core::HandleMode::overlay).uuid();
    Target target(live.files);
    auto lease =
        s::Authority(target.files.folder)
            .unit(c::DatabaseId::from_uuid(fixture_database), c::UnitId::from_uuid(fixture_root));
    auto borrowing = target.factory->borrow_writing(fixture_root, lease.proof_handle());
    auto input = source(target.files, lease.proof_handle());
    Database empty(fixture_database, *target.factory);
    Receiver receiver(empty, *target.storage, target.storage->latest(),
                      c::UnitId::from_uuid(fixture_root), {input.beginning_position(), {}},
                      Database::ReplayMode::fresh);
    static_cast<void>(s::catch_up(input, receiver.represented(), receiver));
    auto recovered = receiver.finish();
    auto view = target.storage->latest();
    require(e::UnitMetadata<Factory::Storage>::children_metadata(view).children ==
                std::vector{child_id},
            "parent-only replay lost committed child adoption");
    auto selected =
        s::Discovery(target.files.folder)
            .select(s::DatabaseSelector::by_id(c::DatabaseId::from_uuid(fixture_database)));
    require(selected.database().journals(c::UnitId::from_uuid(child_id)).empty(),
            "parent-only replay created unrelated child journal");
    auto session = recovered.open(NoModelUuids{}, router(*target.factory));
    require(session->get_handle("main").try_get_store("payload") ==
                core::Value::string("parent value"),
            "parent failed to open without unrelated child files");
}

struct PublicationWatch {
    std::shared_ptr<std::optional<c::UnitId>> fail;

    void reached(s::Point point, c::UnitId unit) {
        if (point == s::Point::state_visible && fail && *fail == unit) {
            fail->reset();
            throw std::runtime_error("published return failure");
        }
    }
};

using FaultFactory =
    s::NativeFactory<gyldan::mapped::MappedTraits<>, f::SystemProcess, PublicationWatch>;
using FaultDatabase = e::BasicDatabase<FaultFactory>;

auto fault_factory(Target &target, std::shared_ptr<std::optional<c::UnitId>> fail) {
    auto context = target.files.context();
    FaultFactory::Context converted{context.folder,  context.database, context.stem,
                                    context.process, context.boot,     context.uuids,
                                    context.session};
    converted.options = context.options;
    converted.root_unit = context.root_unit;
    converted.observer = {std::move(fail)};
    FaultFactory result(std::move(converted));
    result.admit({target.storage->native().spec(), journal(target.files), s::Opened::rebuilt});
    return result;
}

void visible_publication_failure_is_never_rolled_back() {
    fixture_phase = "published return failure";
    Live live;
    live.set("committed source");
    Target target(live.files);
    auto fail = std::make_shared<std::optional<c::UnitId>>(c::UnitId::from_uuid(fixture_root));
    auto factory = fault_factory(target, fail);
    auto storage = factory.prepare({fixture_root, {}, "main"});
    auto lease =
        s::Authority(target.files.folder)
            .unit(c::DatabaseId::from_uuid(fixture_database), c::UnitId::from_uuid(fixture_root));
    auto borrowing = factory.borrow_writing(fixture_root, lease.proof_handle());
    auto input = source(target.files, lease.proof_handle());
    FaultDatabase empty(fixture_database, factory);
    s::EngineRecoveryReceiver<FaultFactory> receiver(
        empty, storage, storage.latest(), c::UnitId::from_uuid(fixture_root),
        {input.beginning_position(), {}}, FaultDatabase::ReplayMode::fresh,
        FaultDatabase::ChildReplayPolicy::full);
    std::optional<s::RecoveryAnchor> visible;
    try {
        static_cast<void>(s::catch_up(input, receiver.represented(), receiver));
    } catch (const s::PublishedRecoveryFailure &error) {
        visible = error.anchor();
        bool native = false;
        try {
            std::rethrow_exception(error.cause());
        } catch (const s::NativePublicationFailure &) {
            native = true;
        }
        require(native, "published recovery failure lost native cause");
    }
    require(visible.has_value() && !fail->has_value(),
            "visible native failure was reported as ordinary rollback");
    auto view = target.storage->latest();
    const auto publication = e::ModelLayout<Factory::Storage>::publication(view);
    require(!view.empty() && publication && publication->attempt == visible->own.uuid() &&
                lease.proof().status() == f::LockStatus::held,
            "published failure rewound allocation/root state or released external authority");
}

void child_initial_failure_does_not_claim_parent_attempt_visibility() {
    fixture_phase = "child initial return failure";
    Live live;
    live.set("parent prefix");
    const auto child_id = live.root.create_handle(core::HandleMode::overlay).uuid();
    Target target(live.files);
    auto fail = std::make_shared<std::optional<c::UnitId>>(c::UnitId::from_uuid(child_id));
    auto factory = fault_factory(target, fail);
    auto storage = factory.prepare({fixture_root, {}, "main"});
    auto lease =
        s::Authority(target.files.folder)
            .unit(c::DatabaseId::from_uuid(fixture_database), c::UnitId::from_uuid(fixture_root));
    auto borrowing = factory.borrow_writing(fixture_root, lease.proof_handle());
    auto input = source(target.files, lease.proof_handle());
    FaultDatabase empty(fixture_database, factory);
    s::EngineRecoveryReceiver<FaultFactory> receiver(
        empty, storage, storage.latest(), c::UnitId::from_uuid(fixture_root),
        {input.beginning_position(), {}}, FaultDatabase::ReplayMode::fresh,
        FaultDatabase::ChildReplayPolicy::full);
    bool failed = false;
    try {
        static_cast<void>(s::catch_up(input, receiver.represented(), receiver));
    } catch (const s::PublishedRecoveryFailure &) {
        throw std::runtime_error(
            "child initial visibility was mistaken for parent attempt publication");
    } catch (const s::NativePublicationFailure &) {
        failed = true;
    }
    auto view = target.storage->latest();
    require(failed && !fail->has_value() &&
                e::UnitMetadata<Factory::Storage>::children_metadata(view).children.empty(),
            "failed child initial publication adopted the child in parent metadata");
}
} // namespace

int main() {
    try {
        fresh_replay_incremental_catch_up_and_healthy_fast_path();
        missing_external_ancestry_refuses_before_any_model_mutation();
        parent_only_recovery_keeps_child_adoption_without_child_files();
        visible_publication_failure_is_never_rolled_back();
        child_initial_failure_does_not_claim_parent_attempt_visibility();
    } catch (const std::exception &error) {
        std::cerr << fixture_phase << ": " << error.what() << '\n';
        return 1;
    }
}
