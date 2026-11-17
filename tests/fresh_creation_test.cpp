#include <filesystem>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <gyldan/shared/shared.h>

namespace {
namespace s = gyldan::shared;
namespace f = gyldan::files;
namespace core = gyldan::core;

void require(bool condition, const char *message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

struct FreshPath {
    std::filesystem::path parent =
        std::filesystem::weakly_canonical(std::filesystem::temp_directory_path());
    std::filesystem::path owned = parent / ("shared-fresh-" + s::SystemUuidSource{}.next().text());
    std::filesystem::path catalog = owned / "ancestor" / "child" / "catalog";

    ~FreshPath() {
        try {
            const auto resolved = std::filesystem::weakly_canonical(owned);
            if (resolved.parent_path() != parent ||
                !resolved.filename().string().starts_with("shared-fresh-")) {
                return;
            }
            const auto native = catalog / ".gyldan";
            if (std::filesystem::is_directory(native)) {
                f::DiskFolders folders;
                auto directory = folders.open(f::FolderPath::from_native(native));
                for (const auto &name : directory.entries()) {
                    directory.remove(name);
                }
            }
            std::filesystem::remove_all(resolved);
        } catch (...) {
            // Preserve the test's original failure; cleanup never qualifies creation.
        }
    }
};

struct Publications {
    s::DatabaseId database;
    core::Version original;
    core::Version latest;
};

Publications create_and_write(const std::filesystem::path &path) {
    auto made = s::create(path, s::DatabaseStem::from_text("fresh"),
                          {gyldan::generations::SegmentSize::smallest().bytes()});
    auto root = made.storage->get_handle("main");
    require(root.version().layers().front().change == core::ChangeNumber::first(),
            "fresh public root did not complete bootstrap one");
    root.start_transaction();
    root.set_store("value", core::Key::none(), core::Value::string("original"));
    root.commit();
    const auto original = root.version();
    root.start_transaction();
    root.set_store("value", core::Key::none(), core::Value::string("updated"));
    root.commit();
    const auto latest = root.version();
    require(root.at(original).try_get_store("value") == core::Value::string("original"),
            "fresh public database lost its historical value before close");
    return {made.database, original, latest};
}

void fresh_recursive_creation_closes_and_reopens() {
    FreshPath place;
    require(!std::filesystem::exists(place.owned), "fresh test root already exists");
    require(!std::filesystem::exists(place.catalog), "fresh catalog path already exists");

    // The production Shared path must create every missing ancestor and .gyldan.
    // No existing-root fixture or unsupported-capability catch can pass this case.
    const auto saved = create_and_write(place.catalog);
    require(std::filesystem::is_directory(place.catalog / ".gyldan"),
            "public create did not create its native database directory");
    const auto inventory = s::list(place.catalog);
    require(inventory.size() == 1 && inventory.front().database == saved.database &&
                inventory.front().stem == s::DatabaseStem::from_text("fresh"),
            "fresh public inventory lost database identity or stem");

    {
        auto reopened = s::open(place.catalog, saved.database, s::Access::read_only);
        auto root = reopened.storage->get_handle("main");
        require(root.version() == saved.latest, "read-only reopen lost the committed version");
        require(root.try_get_store("value") == core::Value::string("updated"),
                "read-only reopen lost the current value");
        require(root.at(saved.original).try_get_store("value") == core::Value::string("original"),
                "read-only reopen lost the historical value");
    }
    {
        auto reopened = s::open(place.catalog, saved.database);
        auto root = reopened.storage->get_handle("main");
        root.start_transaction();
        root.set_store("reopened", core::Key::none(), core::Value::boolean(true));
        root.commit();
    }
    {
        auto reopened = s::open(place.catalog, s::Access::read_only);
        auto root = reopened.storage->get_handle("main");
        require(reopened.database == saved.database, "second reopen changed database identity");
        require(root.try_get_store("reopened") == core::Value::boolean(true),
                "second reopen lost a commit from the reopened session");
    }
    std::cout << "Fresh recursive Shared create/write/close/reopen passed\n";
}

void unsupported_profile_refuses_fresh_creation() {
    FreshPath place;
    require(!std::filesystem::exists(place.owned), "unsupported-profile test root already exists");
    bool refused = false;
    try {
        static_cast<void>(s::create(place.catalog, s::DatabaseStem::from_text("unsupported"),
                                    {gyldan::generations::SegmentSize::smallest().bytes()}));
    } catch (const s::IoError &error) {
        require(error.fault() == f::IoFault::sync_folder &&
                    error.code() == std::errc::operation_not_supported,
                "unsupported profile lost the precise directory barrier refusal");
        refused = true;
    }
    require(refused, "unsupported profile unexpectedly accepted fresh durable creation");
    require(s::list(place.catalog).empty(), "unsupported creation published a database");
    std::cout << "ReFS fresh Shared creation preserved the unsupported directory barrier\n";
}
} // namespace

int main() {
    try {
        const auto *expected = std::getenv("GYLDAN_FILES_EXPECT_FILESYSTEM");
        if (expected != nullptr && std::string_view(expected) == "ReFS") {
            // This expectation comes from a harness profile whose filesystem is
            // independently verified by Files; it is not a runtime capability guess.
            unsupported_profile_refuses_fresh_creation();
        } else {
            fresh_recursive_creation_closes_and_reopens();
        }
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
