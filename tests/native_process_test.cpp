// Native process worker. Python owns launch/timeout/IPC scaffolding; the
// operations being exercised use the public Shared provider and actual files.
#include <array>
#include <filesystem>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <gyldan/shared/shared.h>

int shared_native_process_fork(const std::filesystem::path &at);

namespace {
namespace s = gyldan::shared;
namespace f = gyldan::files;
namespace c = gyldan::catalog;
namespace e = gyldan::engine;
namespace core = gyldan::core;
const char *native_process_stage = "dispatch";

void require(bool accepted, const char *message) {
    if (!accepted) {
        throw std::runtime_error(message);
    }
}

void await_release() {
    std::cout << "held\n" << std::flush;
    std::string release;
    require(static_cast<bool>(std::getline(std::cin, release)) && release == "release",
            "holder did not receive its release command");
}

template <class Call> void require_writer_busy(Call &&call, const char *message) {
    try {
        call();
    } catch (const core::WriterBusy &) {
        return;
    }
    throw std::runtime_error(message);
}

void seed(const std::filesystem::path &at) {
    // The existing directory is fixture setup, not SHR-19 qualification.
    f::DiskFolders folders;
    auto folder = folders.open(f::FolderPath::from_native(at / ".gyldan"));
    const auto database = s::SystemUuidSource{}.next(), root_id = s::SystemUuidSource{}.next();
    auto process = std::make_shared<const f::SystemProcess>();
    using Factory = s::NativeFactory<>;
    Factory::Context context{
        .folder = folder,
        .database = c::DatabaseId::from_uuid(database),
        .stem = c::DatabaseStem::from_text("process"),
        .process = process,
        .boot = {},
        .uuids = {},
        .session = std::make_shared<s::SessionControl<>>(s::Access::read_write, process),
        .check_access = [](core::Uuid) {},
        .structural_publication = true};
    context.options.segment_size = gyldan::generations::SegmentSize::smallest().bytes();
    context.root_unit = c::UnitId::from_uuid(root_id);
    Factory factory(std::move(context));
    e::BasicDatabase<Factory> engine(database, factory);
    auto router =
        s::JournalRouter([factory](core::Uuid unit) { return factory.journal_binding(unit); },
                         s::SessionJournalSink{factory.control()});
    auto session = engine.open(s::SystemUuidSource{}, std::move(router));
    auto root = session->get_handle("main");
    root.start_transaction();
    root.set_store("value", core::Key::none(), core::Value::string("published"));
    root.commit();
    static_cast<void>(root.create_handle(core::HandleMode::overlay));
}

void hold_final_mapping(const std::filesystem::path &at) {
    f::DiskFolders folders;
    auto folder = folders.open(f::FolderPath::from_native(at / ".gyldan"));
    const auto database = s::SystemUuidSource{}.next();
    const auto root_id = s::SystemUuidSource{}.next();
    auto process = std::make_shared<const f::SystemProcess>();
    using Factory = s::NativeFactory<>;
    auto marked = std::make_shared<std::optional<core::Uuid>>();
    Factory factory({.folder = folder,
                     .database = c::DatabaseId::from_uuid(database),
                     .stem = c::DatabaseStem::from_text("process"),
                     .process = process,
                     .boot = {},
                     .uuids = {},
                     .session = std::make_shared<s::SessionControl<>>(s::Access::read_write, process),
                     .options = {gyldan::generations::SegmentSize::smallest().bytes()},
                     .root_unit = c::UnitId::from_uuid(root_id),
                     .check_access = [marked](core::Uuid unit) {
                         if (*marked == unit) {
                             throw s::DatabaseRefused(s::Refusal::busy);
                         }
                     }});
    std::optional<Factory::Native::View> pinned;
    e::BasicDatabase<Factory> engine(database, factory);
    auto router = s::JournalRouter(
        [factory](core::Uuid unit) { return factory.journal_binding(unit); },
        s::SessionJournalSink{factory.control()});
    auto session = engine.open(s::SystemUuidSource{}, std::move(router));
    auto root = session->get_handle("main");
    {
        auto child = root.create_handle(core::HandleMode::overlay);
        pinned.emplace(factory.open(child.uuid()).native().latest());
        *marked = child.uuid();
        engine.drain_unit(child.uuid());
        require(factory.opened().size() == 1, "target remained in unit registry");
        require(root.children().empty(), "retired child was enumerated");
        try {
            child.start_transaction();
            throw std::runtime_error("cached handle admitted a new writer after drain");
        } catch (const s::DatabaseRefused &error) {
            require(error.reason() == s::Refusal::busy, "wrong cached writer refusal");
        }
        root.start_transaction();
        root.set_store("drain", core::Key::none(), core::Value::boolean(true));
        root.commit();
    }
    // Only the view still owns the target. Probe from here and another process.
    s::Authority<f::DiskFolders::folder> authority(folder);
    const auto target = c::UnitId::from_uuid(marked->value());
    try {
        authority.access(c::DatabaseId::from_uuid(database), target, f::LockHold::alone);
        throw std::runtime_error("snapshot lost access with wrapper");
    } catch (const s::DatabaseRefused &error) {
        require(error.reason() == s::Refusal::busy, "unexpected access refusal");
    }
    await_release();
    require(!pinned->empty(), "pinned child lost metadata");
    pinned.reset();
    auto exclusive = authority.access(c::DatabaseId::from_uuid(database), target, f::LockHold::alone);
    exclusive.proof().check_exclusive();
    require(root.try_get_store("drain") == core::Value::boolean(true),
            "drain invalidated independent Main session");
}

void probe_mapping(const std::filesystem::path &at, bool busy) {
    f::DiskFolders folders;
    auto folder = folders.open(f::FolderPath::from_native(at / ".gyldan"));
    s::Authority<f::DiskFolders::folder> authority(folder);
    try {
        c::Catalog<c::CatalogTraits<f::DiskFolders::folder>> catalog(folder, s::discovery_kind_readers());
        const auto inventory = catalog.scan();
        require(inventory.databases().size() == 1, "expected one database");
        const auto files = inventory.databases().front().files();
        const auto child = std::ranges::find_if(files, [](const auto &file) {
            return file.header.role == c::FileRole::unit_journal;
        });
        require(child != files.end(), "expected a child journal");
        auto held = authority.access(child->header.database, child->header.unit, f::LockHold::alone);
        require(!busy, "another process acquired exclusive during drain");
    } catch (const s::DatabaseRefused &error) {
        require(busy && error.reason() == s::Refusal::busy, "target failed to drain");
    }
}

void hold(const std::filesystem::path &at) {
    auto opened = s::open(at);
    auto root = opened.storage->get_handle("main");
    root.start_transaction();
    root.set_store("value", core::Key::none(), core::Value::string("private parent"));
    await_release();
    root.rollback();
    require(root.try_get_store("value") == core::Value::string("published"),
            "holder rollback changed published value");
}

void probe(const std::filesystem::path &at) {
    native_process_stage = "open while root held";
    auto rival = s::open(at);
    require(rival.opened == s::Opened::as_published,
            "cross-process occupied writer did not yield as_published");
    auto root = rival.storage->get_handle("main");
    native_process_stage = "same-root writer refusal";
    bool busy = false;
    try {
        root.start_transaction();
    } catch (const core::WriterBusy &) {
        busy = true;
    }
    require(busy, "another OS process entered the held root writer");
    native_process_stage = "read-only open";
    auto reading = s::open(at, s::Access::read_only);
    auto published = reading.storage->get_handle("main");
    require(reading.opened == s::Opened::as_published &&
                published.try_get_store("value") == core::Value::string("published"),
            "read-only process observed private changes or needed writer authority");
    native_process_stage = "open adopted child";
    auto children = root.children();
    require(children.size() == 1, "committed child registry missing in independent process");
    auto &child = children.front();
    native_process_stage = "independent child writer";
    child.start_transaction();
    child.set_store("child-process", core::Key::none(), core::Value::string("independent"));
    native_process_stage = "independent child commit";
    child.commit();
    require(child.try_get_store("child-process") == core::Value::string("independent"),
            "independent unit process could not publish");
    require(published.try_get_store("value") == core::Value::string("published"),
            "independent unit changed parent read snapshot");
    std::cout << "independent\n";
}

void verify(const std::filesystem::path &at) {
    auto opened = s::open(at);
    auto root = opened.storage->get_handle("main");
    require(root.try_get_store("value") == core::Value::string("published"),
            "foreign process exposed abandoned parent transaction");
    const auto children = root.children();
    require(children.size() == 1 && children.front().try_get_store("child-process") ==
                                        core::Value::string("independent"),
            "fresh process lost independently committed child state");
    root.start_transaction();
    root.set_store("after-process", core::Key::none(), core::Value::string("reacquired"));
    root.commit();
    require(root.try_get_store("after-process") == core::Value::string("reacquired"),
            "finished process left writer authority occupied");
}

void hold_migration(const std::filesystem::path &at) {
    auto opened = s::open(at);
    auto root = opened.storage->get_handle("main");
    auto children = root.children();
    require(children.size() == 1, "expected one fixture child");
    auto &child = children.front();
    static_cast<void>(child.create_handle(core::HandleMode::overlay));

    native_process_stage = "reserve child writer authority without storage admission";
    f::DiskFolders folders;
    auto folder = folders.open(f::FolderPath::from_native(at / ".gyldan"));
    auto process = std::make_shared<const f::SystemProcess>();
    s::NativeFactory<> factory(
        {.folder = folder,
         .database = opened.database,
         .stem = c::DatabaseStem::from_text("process"),
         .process = process,
         .boot = {},
         .uuids = {},
         .session = std::make_shared<s::SessionControl<>>(s::Access::read_write, process)});
    const std::array units{child.uuid()};
    const auto reserved = factory.reserve_migration_units(units);
    reserved.for_unit(c::UnitId::from_uuid(child.uuid())).check_exclusive();
    require(factory.opened().empty(), "migration reservation admitted storage");
    await_release();
}

enum class MigrationAuthority { reserved, released };

void probe_migration(const std::filesystem::path &at, MigrationAuthority authority) {
    native_process_stage = "open reserved child and unreserved relatives";
    auto opened = s::open(at);
    auto root = opened.storage->get_handle("main");
    root.start_transaction();
    root.rollback();
    auto children = root.children();
    require(children.size() == 1, "unexpected root topology during reservation");
    auto &child = children.front();
    auto grandchildren = child.children();
    require(grandchildren.size() == 1, "unexpected child topology during reservation");
    auto &grandchild = grandchildren.front();

    if (authority == MigrationAuthority::reserved) {
        native_process_stage = "reserved child authority contention";
        require_writer_busy([&] { child.start_transaction(); }, "reserved child accepted a writer");
        require_writer_busy(
            [&] { static_cast<void>(child.create_handle(core::HandleMode::overlay)); },
            "reserved child accepted child creation");
        require_writer_busy([&] { child.close(); }, "reserved child accepted close");
        require_writer_busy([&] { static_cast<void>(child.merge_all_to_parent()); },
                            "reserved child was accepted as a merge source");
        require_writer_busy([&] { static_cast<void>(grandchild.merge_all_to_parent()); },
                            "reserved child was accepted as a merge destination");
        require(child.children().size() == 1, "refused child creation changed topology");
        return;
    }
    native_process_stage = "retry after migration authority release";
    child.start_transaction();
    child.rollback();
    static_cast<void>(child.create_handle(core::HandleMode::overlay));
    static_cast<void>(child.merge_all_to_parent());
    static_cast<void>(grandchild.merge_all_to_parent());
    child.close();
}

struct CrashWatch {
    struct State {
        s::Point point = s::Point::state_built;
        bool armed = false;
        bool pause = false;
    };

    std::shared_ptr<State> state = std::make_shared<State>();

    void reached(s::Point point, s::UnitId) const {
        if (state->armed && point == state->point) {
            if (state->pause) {
                state->armed = false;
                await_release();
                return;
            }
            std::_Exit(91);
        }
    }
};

struct CrashTraits : s::DiskTraits {
    using watch = CrashWatch;
};

void deletion_process(const std::filesystem::path &at, std::string_view action) {
    native_process_stage = "retirement and close takeover";
    s::Sources<CrashTraits> sources{};
    const auto watch = sources.watch.state;
    f::DiskFolders folders;
    auto opened = s::Database<CrashTraits>::open(folders, s::FolderPath::from_native(at),
                                                 s::Access::read_write, {}, std::move(sources));
    auto root = opened.storage->get_handle("main");
    if (action == "delete-close") {
        watch->point = s::Point::state_built;
        watch->pause = true;
        watch->armed = true;
        root.close();
    } else if (action == "delete-held") {
        auto child = root.children().at(0);
        const auto id = child.uuid();
        await_release();
        require(root.children().empty(), "cached child survived a lost notification");
        try {
            static_cast<void>(child.version());
            throw std::runtime_error("retired handle admitted a read");
        } catch (const s::DatabaseRefused &error) {
            require(error.reason() == s::Refusal::handle_deleted, "wrong cached refusal");
        }
        require(opened.storage->pending_deletions().contains(id), "missing durable marker");
    } else if (action == "delete-crash" || action == "delete-busy") {
        const auto id = root.children().at(0).uuid();
        watch->point = s::Point::deletion_durable;
        watch->armed = action == "delete-crash";
        try {
            opened.storage->delete_handle(id);
            throw std::runtime_error("unexpected successful retirement");
        } catch (const s::DatabaseRefused &error) {
            require(action == "delete-busy" && error.reason() == s::Refusal::busy,
                    "retirement did not contend with Main close");
        }
        require(opened.storage->pending_deletions().empty(), "busy retirement set a marker");
    } else if (action == "delete-crash-removing") {
        // The first file is gone, and the journal still identifies the rest.
        const auto id = root.children().at(0).uuid();
        watch->point = s::Point::deletion_file_removed;
        watch->armed = true;
        opened.storage->delete_handle(id);
        throw std::runtime_error("deletion missed its crash point");
    } else if (action == "delete-waiting") {
        const auto markers = opened.storage->pending_deletions();
        require(markers.size() == 1 && root.children().empty(), "reopen missed marker");
        const auto [id, operation] = *markers.begin();
        const auto retry = opened.storage->delete_handle(id);
        require(retry.operation == operation && retry.state == s::HandleState::waiting,
                "wrong operation or removed files under another process");
    } else {
        require(action == "delete-drained" && opened.storage->pending_deletions().empty() &&
                    root.children().empty(),
                "a writable open did not finish the deletion");
        const auto selected = s::Discovery(folders.open(s::FolderPath::from_native(at / ".gyldan")))
                                  .select();
        for (const auto &file : selected.database().files()) {
            require(file.header.unit.uuid() == root.uuid(), "a finished deletion left files");
        }
    }
}

// A merge reaches its destination's journal, but not that handle's segments,
// before the process exits. The source is then deleted while the destination
// is still closed, so the destination must recover the merge without it.
void merge_process(const std::filesystem::path &at, std::string_view action) {
    native_process_stage = "recover a merge from a deleted handle";
    s::Sources<CrashTraits> sources{};
    const auto watch = sources.watch.state;
    f::DiskFolders folders;
    auto opened = s::Database<CrashTraits>::open(folders, s::FolderPath::from_native(at),
                                                 s::Access::read_write, {}, std::move(sources));
    auto root = opened.storage->get_handle("main");
    if (action == "merge-crash") {
        auto middle = root.children().at(0);
        auto leaf = middle.create_handle(core::HandleMode::overlay);
        leaf.start_transaction();
        const auto kind = leaf.create_instance(core::builtins::concept_id, "Recovered");
        leaf.commit();
        static_cast<void>(kind);
        watch->point = s::Point::record_durable;
        watch->armed = true;
        leaf.merge_all_to_parent();
        throw std::runtime_error("merge missed its crash point");
    }
    std::optional<core::Uuid> leaf;
    const auto selected = s::Discovery(folders.open(s::FolderPath::from_native(at / ".gyldan")))
                              .select();
    for (const auto &file : selected.database().files()) {
        if (!file.header.parents.empty() && file.header.parents.front().uuid() != root.uuid()) {
            leaf = file.header.unit.uuid();
        }
    }
    require(leaf.has_value(), "merge fixture has no leaf");
    require(opened.storage->delete_handle(*leaf).state == s::HandleState::deleted,
            "closed merge source kept waiting");
    auto middle = root.children().at(0);
    require(middle.children().empty(), "recovery revived the deleted source");
    auto kinds = middle.instances_of(core::builtins::concept_id);
    bool found = false;
    while (const auto item = kinds.next()) {
        const auto name = middle.try_get(item->instance_uuid(), "name", core::Key::none());
        found = found || name == core::Value::string("Recovered");
    }
    require(found, "recovery lost a merge from the deleted source");
}

void crash_commit(const std::filesystem::path &at, std::string_view boundary, bool overlay) {
    native_process_stage = "abrupt commit boundary";
    s::Sources<CrashTraits> sources{};
    const bool birth = boundary.starts_with("birth-");
    if (birth) {
        boundary.remove_prefix(6);
    }
    if (boundary == "built") {
        sources.watch.state->point = s::Point::state_built;
    } else if (boundary == "durable") {
        sources.watch.state->point = s::Point::record_durable;
    } else if (boundary == "visible") {
        sources.watch.state->point = s::Point::state_visible;
    } else {
        throw std::runtime_error("unknown crash boundary");
    }
    auto armed = sources.watch.state;
    f::DiskFolders folders;
    auto opened = s::Database<CrashTraits>::open(folders, s::FolderPath::from_native(at),
                                                 s::Access::read_write, {}, std::move(sources));
    auto root = opened.storage->get_handle("main");
    auto target = overlay ? root.children().front() : root;
    if (birth) {
        armed->armed = true;
        static_cast<void>(target.create_handle(core::HandleMode::overlay));
        throw std::runtime_error("birth missed crash point");
    }
    target.start_transaction();
    target.set_store("value", core::Key::none(), core::Value::string("committed after crash"));
    armed->armed = true;
    target.commit();
    throw std::runtime_error("commit failed to reach its requested crash point");
}

void verify_crash(const std::filesystem::path &at, std::string_view boundary) {
    native_process_stage = "fresh process after abrupt commit exit";
    auto opened = s::open(at);
    auto root = opened.storage->get_handle("main");
    const auto expected = boundary == "built" ? "published" : "committed after crash";
    require(root.try_get_store("value") == core::Value::string(expected),
            "crash recovery disagreed with the journal-before-visible boundary");
    root.start_transaction();
    root.set_store("after-crash", core::Key::none(), core::Value::string("new writer"));
    root.commit();
    require(root.try_get_store("after-crash") == core::Value::string("new writer"),
            "abrupt exit leaked writer authority or stopped future journal commits");
}

void write_foreign(const std::filesystem::path &at, bool overlay) {
    auto opened = s::open(at);
    auto root = opened.storage->get_handle("main");
    auto target = overlay ? root.children().front() : root;
    target.start_transaction();
    target.set_store("value", core::Key::none(), core::Value::string("foreign commit"));
    target.commit();
}

void resume_warm_writer(const std::filesystem::path &at, std::string_view boundary, bool overlay) {
    native_process_stage = "prime a retained writer session";
    auto opened = s::open(at);
    auto root = opened.storage->get_handle("main");
    auto target = overlay ? root.children().front() : root;
    target.start_transaction();
    if (overlay) {
        // Store properties belong to the individual layer.
        target.set_store("value", core::Key::none(), core::Value::string("published"));
    }
    target.set_store("first-writer", core::Key::none(), core::Value::boolean(true));
    target.commit();
    auto fixed = target.fixed();
    const auto prior = target.version().layers().front().change;

    // Pause with the session and its cached files alive, with no active writer.
    await_release();
    native_process_stage = "resume the same writer after a foreign transaction";
    target.start_transaction();
    const auto expected = boundary == "clean"   ? "foreign commit"
                          : boundary == "built" ? "published"
                                                : "committed after crash";
    require(target.try_get_store("value") == core::Value::string(expected),
            "retained writer did not observe the recovered foreign writer state");
    target.set_store("warm-resumed", core::Key::none(), core::Value::boolean(true));
    target.commit();
    const auto base = boundary == "built" ? prior : prior.next();
    require(target.version().layers().front().change == base.next(),
            "retained writer published against the wrong change");
    require(fixed.try_get_store("value") == core::Value::string("published") &&
                !fixed.try_get_store("warm-resumed"),
            "retained writer changed its fixed snapshot");
}

void verify_warm_reopen(const std::filesystem::path &at, bool overlay) {
    auto opened = s::open(at, s::Access::read_only);
    auto root = opened.storage->get_handle("main");
    auto target = overlay ? root.children().front() : root;
    require(target.try_get_store("first-writer") == core::Value::boolean(true) &&
                target.try_get_store("warm-resumed") == core::Value::boolean(true),
            "retained writer commit did not survive reopen");
}
} // namespace

int main(int argc, char **argv) {
    if (argc != 3) {
        std::cerr << "usage: native_process_test action path\n";
        return 2;
    }
    try {
        const std::filesystem::path at(argv[2]);
        std::string_view action(argv[1]);
        constexpr std::string_view prefix = "overlay-";
        const bool overlay = action.starts_with(prefix);
        if (overlay) {
            action.remove_prefix(prefix.size());
        }
        if (action.starts_with("delete-")) {
            deletion_process(at, action);
        } else if (action.starts_with("merge-")) {
            merge_process(at, action);
        } else if (action == "hold-mapping") {
            hold_final_mapping(at);
        } else if (action == "probe-mapping" || action == "verify-mapping") {
            probe_mapping(at, action == "probe-mapping");
        } else if (action == "seed") {
            seed(at);
        } else if (action == "hold") {
            hold(at);
        } else if (action == "probe") {
            probe(at);
        } else if (action == "verify") {
            verify(at);
        } else if (action == "hold-migration") {
            hold_migration(at);
        } else if (action == "probe-migration") {
            probe_migration(at, MigrationAuthority::reserved);
        } else if (action == "verify-migration") {
            probe_migration(at, MigrationAuthority::released);
        } else if (action == "fork") {
            return shared_native_process_fork(at);
        } else if (action.starts_with("crash-")) {
            crash_commit(at, action.substr(6), overlay);
        } else if (action.starts_with("verify-crash-birth-")) {
            auto opened = s::open(at);
            auto root = opened.storage->get_handle("main");
            auto target = overlay ? root.children().front() : root;
            const std::size_t before = overlay ? 0 : 1;
            require(target.children().size() == before + (action.ends_with("built") ? 0U : 1U),
                    "reopen adopted the wrong birth after process exit");
            static_cast<void>(target.create_handle(core::HandleMode::overlay));
        } else if (action.starts_with("verify-crash-")) {
            verify_crash(at, std::string_view(action).substr(13));
        } else if (action == "write-foreign") {
            write_foreign(at, overlay);
        } else if (action.starts_with("resume-warm-after-")) {
            resume_warm_writer(at, action.substr(18), overlay);
        } else if (action == "verify-warm-reopen") {
            verify_warm_reopen(at, overlay);
        } else {
            throw std::runtime_error("unknown native process worker mode");
        }
    } catch (const std::exception &error) {
        std::cerr << argv[1] << " at " << native_process_stage << ": " << error.what() << '\n';
        return 1;
    }
}
