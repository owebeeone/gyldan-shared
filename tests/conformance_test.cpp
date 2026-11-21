#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <gyldan/core/conformance/graph_suite.h>
#include <gyldan/core/conformance/suite.h>
#include <gyldan/engine/database.h>
#include <gyldan/shared/native_factory.h>

namespace {
namespace native_conformance {
using Factory = gyldan::shared::NativeFactory<>;
using Engine = gyldan::engine::BasicDatabase<Factory>;
namespace b = gyldan::base;
namespace c = gyldan::catalog;
namespace core = gyldan::core;
namespace f = gyldan::files;
namespace s = gyldan::shared;

struct NativeWorld {
    static constexpr std::string_view name = "Shared/native mapped Engine";
    std::filesystem::path path = std::filesystem::temp_directory_path() /
                                 ("shared-conformance-" + f::SystemUuidSource{}.next().text());
    f::DiskFolders folders;
    f::DiskFolders::folder folder = [&] {
        // Existing temporary-directory scaffolding does not qualify SHR-19's
        // production durable-recursive-create requirement. All database bytes,
        // mappings, authority and journals below are the actual native stack.
        std::filesystem::create_directories(path);
        return folders.open(f::FolderPath::from_native(path));
    }();
    core::Uuid logical = f::SystemUuidSource{}.next();
    std::shared_ptr<const f::SystemProcess> process = std::make_shared<const f::SystemProcess>();
    std::optional<Factory> factory;
    std::optional<Engine> engine;

    Factory::Context context() const {
        return {.folder = folder,
                .database = c::DatabaseId::from_uuid(logical),
                .stem = c::DatabaseStem::from_text("native"),
                .process = process,
                .boot = {},
                .uuids = {},
                .session = std::make_shared<s::SessionControl<>>(s::Access::read_write, process)};
    }

    std::unique_ptr<core::Storage> actor() {
        auto selected = *factory;
        auto journal =
            s::JournalRouter([selected](core::Uuid unit) { return selected.journal_binding(unit); },
                             s::SessionJournalSink{selected.control()});
        return engine->open(f::SystemUuidSource{}, std::move(journal));
    }

    std::unique_ptr<core::Storage> create() {
        factory.emplace(context());
        engine.emplace(logical, *factory);
        return actor();
    }

    std::unique_ptr<core::Storage> reopen() {
        // Admission here uses the exact already-created provider specifications
        // and a fresh Catalog observation. Production discovery/rebuild policy
        // is tested separately by Shared's working-set controller suites.
        const auto observed = s::Discovery(folder).select(
            s::DatabaseSelector::by_id(c::DatabaseId::from_uuid(logical)));
        auto admitted = std::make_shared<std::map<core::Uuid, s::UnitAdmission>>();
        for (const auto &item : factory->opened()) {
            const auto storage = factory->open(item.unit.uuid());
            const auto journal = observed.journal_chain(item.unit).front().journal;
            admitted->emplace(item.unit.uuid(), s::UnitAdmission{storage.native().spec(), journal,
                                                                 s::Opened::as_found});
        }
        auto supplied = context();
        supplied.root_unit = observed.root_journal().header.unit;
        supplied.admission = [admitted](core::Uuid unit) {
            const auto found = admitted->find(unit);
            if (found == admitted->end()) {
                throw core::KeyError(core::KeyFault::unknown_instance);
            }
            return found->second;
        };
        factory.emplace(std::move(supplied));
        engine.emplace(logical, *factory);
        return actor();
    }

    ~NativeWorld() {
        engine.reset();
        factory.reset();
        try {
            if (path.parent_path() != std::filesystem::temp_directory_path() ||
                !path.filename().string().starts_with("shared-conformance-")) {
                return;
            }
            for (const auto &filename : folder.entries()) {
                folder.remove(filename);
            }
            std::filesystem::remove_all(path);
        } catch (...) { /* Cleanup does not replace conformance evidence. */
        }
    }
};

static_assert(core::conformance::ConformanceWorld<NativeWorld>);
} // namespace native_conformance
} // namespace

namespace gyldan::core::conformance {
using NativeWorlds = ::testing::Types<::native_conformance::NativeWorld>;
INSTANTIATE_TYPED_TEST_SUITE_P(SharedNative, CoreConformance, NativeWorlds);
INSTANTIATE_TYPED_TEST_SUITE_P(SharedNative, GraphConformance, NativeWorlds);
} // namespace gyldan::core::conformance
