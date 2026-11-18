#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>
#include <gyldan/shared/shared.h>
#include "support/heap_working_set.h"

namespace {
namespace s = gyldan::shared;
namespace f = gyldan::files;
namespace b = gyldan::base;
namespace core = gyldan::core;
namespace m = gyldan::mapped;
using Space = s::test_support::HeapWorkingSpace;
const char *heap_binding_phase = "starting";

void require(bool value, const char *message) {
    if (!value) {
        throw std::runtime_error(message);
    }
}

struct Watch {
    std::shared_ptr<bool> fail_replay = std::make_shared<bool>(false);

    void reached(s::Point point, s::UnitId) const {
        if (point == s::Point::state_built && *fail_replay) {
            throw std::runtime_error("injected private replay failure");
        }
    }
};

struct CreationFlush {
    bool fail = false;
    int calls = 0;
};

struct TestFolders : f::MemoryFolders {
    std::shared_ptr<CreationFlush> flush = std::make_shared<CreationFlush>();

    f::PreparedFolder<f::MemoryFolder> prepare(const f::FolderPath &path,
                                               f::DirectoryCreationPolicy policy) {
        auto prepared = f::MemoryFolders::prepare(path, policy);
        if (policy == f::DirectoryCreationPolicy::allow_best_effort) {
            prepared.finish_best_effort = [folder = prepared.folder, path, state = flush] {
                ++state->calls;
                require(s::Discovery(folder).list().size() == 1,
                        "second flush must run after publishing the database");
                if (state->fail) {
                    throw f::IoError(f::IoFault::sync_folder,
                                     std::make_error_code(std::errc::io_error),
                                     f::IoSubject::folder(path.native()));
                }
            };
        }
        return prepared;
    }
};

struct HeapTraits {
    using folders = TestFolders;
    using boot = f::FixedBoot;
    using process = f::FixedProcess;
    using uuid_source = s::SharedUuidSource<b::CountingUuidSource>;
    using watch = Watch;

    struct mapped_traits {
        using folder = f::MemoryFolder;
        using boot = HeapTraits::boot;
        using uuids = uuid_source;
    };

    using space = Space;
    using working_set_binding = s::test_support::HeapWorkingSetBinding;
};

static_assert(s::DatabaseTraits<HeapTraits>);
using Database = s::Database<HeapTraits>;

f::BootIdentity boot(std::string_view value) {
    return f::BootIdentity::from_bytes(b::view_of(value));
}

struct Fixture {
    TestFolders folders;
    f::FolderPath at = f::FolderPath::from_native("public-heap");
    HeapTraits::uuid_source uuids;
    Watch watch;

    s::Sources<HeapTraits> sources(std::string_view identity = "heap boot one") const {
        return {
            f::FixedBoot(boot(identity)),
            f::FixedProcess::identified_by(b::Uuid::parse("00000000-0000-4000-8000-000000007001")),
            uuids, watch};
    }

    auto create() {
        heap_binding_phase = "public heap create";
        return Database::create(folders, at, s::DatabaseStem::from_text("heap"),
                                {gyldan::generations::SegmentSize::smallest().bytes()}, sources());
    }

    auto open(s::DatabaseId database, s::Access access = s::Access::read_write,
              std::string_view identity = "heap boot one") {
        heap_binding_phase = access == s::Access::read_only ? "public heap read-only open"
                                                            : "public heap read-write open";
        return Database::open(folders, at, s::DatabaseSelector::by_id(database), access, {},
                              sources(identity));
    }

    auto folder() {
        return folders.open(s::database_folder(at));
    }
};

void best_effort_creation_flush_reports_success_and_late_error() {
    for (bool fail : {false, true}) {
        Fixture fixture;
        fixture.folders.flush->fail = fail;
        const s::Options options{gyldan::generations::SegmentSize::smallest().bytes(),
                                 s::DirectoryCreationPolicy::allow_best_effort};
        bool failed = false;
        try {
            auto made =
                Database::create(fixture.folders, fixture.at, s::DatabaseStem::from_text("heap"),
                                 options, fixture.sources());
            require(made.creation_warnings.size() == 1 &&
                        made.creation_warnings.front().code ==
                            s::CreationWarningCode::refs_directory_durability_unconfirmed,
                    "successful best effort did not report the warning");
        } catch (const s::CreationSyncError &error) {
            const auto entries = Database::list(fixture.folders, fixture.at, fixture.sources());
            require(error.fault() == f::IoFault::sync_folder &&
                        error.code() == std::errc::io_error && entries.size() == 1 &&
                        entries.front().database == error.database(),
                    "late sync failure lost its published database or I/O context");
            failed = true;
        }
        require(failed == fail && fixture.folders.flush->calls == 1,
                "second flush did not run exactly once or failed unexpectedly");
    }
}

using Image = std::map<std::filesystem::path, b::Bytes>;

Image image(f::MemoryFolder folder) {
    Image result;
    for (const auto &name : folder.entries()) {
        auto file = folder.open(name, {f::FileAccess::read_only});
        result.emplace(name.native(), file.read(b::ByteOffset::at(0), file.length()));
    }
    return result;
}

void write(s::Handle &root, std::string_view value) {
    root.start_transaction();
    root.set_store("payload", core::Key::none(), core::Value::string(std::string(value)));
    root.commit();
}

void create_open_and_readonly_policy() {
    Fixture fixture;
    auto made = fixture.create();
    const auto database = made.database;
    {
        auto root = made.storage->get_handle("main");
        write(root, "heap payload");
    }
    made.storage.reset();
    const auto before = image(fixture.folder());
    {
        auto opened = fixture.open(database, s::Access::read_only);
        require(opened.opened == s::Opened::as_published,
                "heap read-only open did not use public published policy");
        auto root = opened.storage->get_handle("main");
        require(root.try_get_store("payload") == core::Value::string("heap payload"),
                "public heap open lost Engine data");
        bool refused = false;
        try {
            root.start_transaction();
        } catch (const core::StateError &error) {
            refused = error.reason() == core::StateFault::read_only;
        }
        require(refused, "public heap read-only write was accepted");
    }
    require(image(fixture.folder()) == before,
            "read-only heap opening changed actual MemoryFolder bytes");
    auto reopened = fixture.open(database);
    require(reopened.opened == s::Opened::as_found,
            "same-boot heap open rebuilt a healthy working set");
    auto root = reopened.storage->get_handle("main");
    write(root, "second value");
    const auto selection =
        s::Discovery(fixture.folder()).select(s::DatabaseSelector::by_id(database));
    const auto known = selection.journal_chain(s::UnitId::from_uuid(root.uuid())).front().journal;
    auto reader =
        gyldan::journal::JournalReader<f::MemoryFile>::open(fixture.folder().open(known.name));
    std::size_t numbered = 0;
    reader.for_each_committed([&](const auto &transaction) {
        const auto body = core::CommitBody::decode(transaction.commit_body);
        if (body.wire().change) {
            ++numbered;
        }
    });
    require(numbered == 3,
            "heap public controller did not use actual native Journal bootstrap/user commits");
    for (const auto &item : selection.database().files_of(s::UnitId::from_uuid(root.uuid()))) {
        require(item.header.role != gyldan::catalog::FileRole::unit_root &&
                    item.header.role != gyldan::catalog::FileRole::unit_segment,
                "ordinary-heap binding fabricated mapped working-copy files");
    }
}

void missing_and_changed_boot_rebuild_with_retained_views() {
    Fixture fixture;
    auto made = fixture.create();
    const auto database = made.database;
    {
        auto root = made.storage->get_handle("main");
        write(root, "survives replacement");
    }
    made.storage.reset();
    auto readonly = fixture.open(database, s::Access::read_only);
    auto root = readonly.storage->get_handle("main");
    const auto unit = s::UnitId::from_uuid(root.uuid());
    auto fixed = root.fixed();
    const auto version = fixed.version();
    const auto before = image(fixture.folder());
    bool refused = false;
    try {
        static_cast<void>(fixture.open(database, s::Access::read_only, "another boot"));
    } catch (const s::DatabaseRefused &error) {
        refused = error.reason() == s::Refusal::not_trusted;
    }
    require(refused && image(fixture.folder()) == before,
            "changed-boot read-only heap open repaired or modified the database");
    {
        auto rebuilt = fixture.open(database, s::Access::read_write, "another boot");
        require(rebuilt.opened == s::Opened::rebuilt,
                "changed boot did not run the same public rebuilding controller");
        require(rebuilt.storage->get_handle("main").try_get_store("payload") ==
                    core::Value::string("survives replacement"),
                "changed-boot heap rebuild lost Journal state");
    }
    require(fixed.version() == version &&
                fixed.try_get_store("payload") == core::Value::string("survives replacement"),
            "heap activation changed a retained old snapshot");
    Space::lose_working_copies(fixture.folder(), database, unit);
    auto recreated = fixture.open(database, s::Access::read_write, "another boot");
    require(recreated.opened == s::Opened::rebuilt &&
                recreated.storage->get_handle("main").try_get_store("payload") ==
                    core::Value::string("survives replacement"),
            "journal-only public opening did not reconstruct a fresh ordinary-heap space");
}

void failed_candidate_preserves_old_payload_and_generation() {
    Fixture fixture;
    auto made = fixture.create();
    const auto database = made.database;
    {
        auto root = made.storage->get_handle("main");
        write(root, "old retained payload");
    }
    made.storage.reset();
    auto readonly = fixture.open(database, s::Access::read_only);
    auto root = readonly.storage->get_handle("main");
    auto fixed = root.fixed();
    const auto unit = s::UnitId::from_uuid(root.uuid());
    const auto old_spaces = Space::all(fixture.folder(), database, unit);
    require(old_spaces.size() == 1, "unexpected original heap incarnation count");
    const auto old = old_spaces.front();
    const auto original = old.snapshot().head();
    *fixture.watch.fail_replay = true;
    bool failed = false;
    try {
        static_cast<void>(fixture.open(database, s::Access::read_write, "replacement boot"));
    } catch (const std::runtime_error &error) {
        failed = std::string_view(error.what()) == "injected private replay failure";
    }
    require(failed, "private heap replacement failure injection did not reach public controller");
    require(old.snapshot().head() == original &&
                old.availability() == m::Availability::rebuilding &&
                old.standing() == m::Standing::current,
            "failed heap replacement changed old publication or restored ready availability");
    require(fixed.try_get_store("payload") == core::Value::string("old retained payload"),
            "failed replacement changed retained heap payload");
    *fixture.watch.fail_replay = false;
    auto retry = fixture.open(database, s::Access::read_write, "replacement boot");
    require(retry.opened == s::Opened::rebuilt &&
                retry.storage->get_handle("main").try_get_store("payload") ==
                    core::Value::string("old retained payload"),
            "a later public heap open could not recover after private candidate failure");
}
} // namespace

int main() {
    try {
        create_open_and_readonly_policy();
        best_effort_creation_flush_reports_success_and_late_error();
        missing_and_changed_boot_rebuild_with_retained_views();
        failed_candidate_preserves_old_payload_and_generation();
    } catch (const s::DatabaseRefused &error) {
        std::cerr << heap_binding_phase << ": Shared refusal " << static_cast<int>(error.reason())
                  << '\n';
        return 1;
    } catch (const std::exception &error) {
        std::cerr << heap_binding_phase << ": " << error.what() << '\n';
        return 1;
    }
}
