#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <gyldan/shared/unit_catalog.h>

namespace {
namespace b = gyldan::base;
namespace f = gyldan::files;
namespace c = gyldan::catalog;
namespace s = gyldan::shared;
namespace m = gyldan::mapped;

void require(bool value, const char *message) {
    if (!value) {
        throw std::runtime_error(message);
    }
}

struct Place {
    std::filesystem::path parent = std::filesystem::temp_directory_path();
    std::filesystem::path path =
        parent / ("shared-unit-catalog-" + f::SystemUuidSource{}.next().text());
    f::DiskFolders folders;
    f::DiskFolders::folder folder = [&] {
        std::filesystem::create_directory(path);
        return folders.open(f::FolderPath::from_native(path));
    }();

    ~Place() {
        if (path.parent_path() == parent &&
            path.filename().string().starts_with("shared-unit-catalog-")) {
            std::error_code error;
            std::filesystem::remove_all(path, error);
        }
    }
};

void native_selection_and_readiness() {
    Place place;
    const auto id = f::SystemUuidSource{}.next();
    const auto database = c::DatabaseId::from_uuid(id);
    const auto unit = c::UnitId::from_uuid(id);
    s::Authority authority(place.folder);
    auto lease = authority.unit(database, unit);
    s::UnitFiles<m::SegmentFiles<>, f::DiskFolder, f::SystemBoot, f::SystemUuidSource> files(
        place.folder, {}, {});
    auto made = files.create({c::DatabaseStem::from_text("select"), {database, unit, {}}},
                             lease.proof(), {m::SegmentSize::smallest().bytes()});
    s::UnitCatalog catalog(place.folder, database, f::SystemBoot{});
    auto inspected = catalog.inspect(unit, s::Access::read_only);
    require(inspected.choice.action == s::WorkingAction::use_current &&
                inspected.choice.set == made.spec.set,
            "native selected set did not match published control");
    require(catalog.current(unit, s::Access::read_only).spec.capacity == m::SegmentSize::smallest(),
            "native admission guessed the configured segment size");
    require(lease.proof().status() == f::LockStatus::held,
            "read-only inspection disturbed the writer lease");
    made.space.mark_rebuilding();
    bool refused = false;
    try {
        static_cast<void>(catalog.inspect(unit, s::Access::read_only));
    } catch (const s::DatabaseRefused &error) {
        refused = error.reason() == s::Refusal::rebuilding;
    }
    require(refused, "read-only inspection exposed an unavailable mapped root");
    require(catalog.inspect(unit).choice.action == s::WorkingAction::rebuild,
            "writable control inspection lost rebuild need");
    made.space.publish_ready();
    s::UnitCatalog changed(place.folder, database,
                           f::FixedBoot(f::BootIdentity::from_bytes(b::view_of("another boot"))));
    require(changed.inspect(unit).choice.need == s::WorkingNeed::not_trusted,
            "different boot trusted working bytes");
    refused = false;
    try {
        static_cast<void>(changed.inspect(unit, s::Access::read_only));
    } catch (const s::DatabaseRefused &error) {
        refused = error.reason() == s::Refusal::not_trusted;
    }
    require(refused, "read-only different-boot inspection attempted recovery");
}
} // namespace

int main() {
    try {
        native_selection_and_readiness();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
