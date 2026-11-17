#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <gyldan/shared/shared.h>

namespace {
namespace s = gyldan::shared;
namespace core = gyldan::core;

void require(bool value, const char *message) {
    if (!value) {
        throw std::runtime_error(message);
    }
}

struct Place {
    std::filesystem::path parent = std::filesystem::temp_directory_path();
    std::filesystem::path path = parent / ("shared-public-" + s::SystemUuidSource{}.next().text());

    Place() {
        std::filesystem::create_directory(path);
    }

    ~Place() {
        if (path.parent_path() == parent &&
            path.filename().string().starts_with("shared-public-")) {
            std::error_code error;
            std::filesystem::remove_all(path, error);
        }
    }
};

void native_create_list_and_no_effect_refusals() {
    Place place;
    require(s::list(place.path).empty(), "absent .gyldan directory was listed as a database");
    require(!std::filesystem::exists(place.path / ".gyldan"), "listing made the database folder");
    bool refused = false;
    try {
        static_cast<void>(
            s::create(place.path, s::DatabaseStem::from_text("native"), {s::ByteCount::bytes(1)}));
    } catch (const core::ValueError &error) {
        refused = error.reason() == core::ValueFault::invalid_segment_size;
    }
    require(refused && !std::filesystem::exists(place.path / ".gyldan"),
            "invalid options had directory effects");
    std::optional<s::OpenedDatabase> made;
    try {
        made.emplace(s::create(place.path, s::DatabaseStem::from_text("native"),
                               {gyldan::generations::SegmentSize::smallest().bytes()}));
    } catch (const s::IoError &error) {
        // Files explicitly refuses a recursive directory guarantee where its
        // native platform has no directory barrier. Verify that exact limit;
        // this is not evidence that native SHR-19 creation succeeded there.
        require(error.fault() == gyldan::files::IoFault::sync_folder &&
                    error.code() == std::errc::operation_not_supported,
                "public create lost an unexpected native I/O error");
        require(s::list(place.path).empty(), "failed directory barrier left database files");
        std::cout << "Files has no durable recursive-directory barrier; exact refusal preserved\n";
        return;
    }
    require(made->storage->opened().size() == 1, "fresh root unit disposition missing");
    auto root = made->storage->get_handle("main");
    require(root.version().layers().front().change == core::ChangeNumber::first(),
            "public root did not complete bootstrap one");
    const auto listed = s::list(place.path);
    require(listed.size() == 1 && listed.front().database == made->database &&
                listed.front().stem == s::DatabaseStem::from_text("native"),
            "public list lost database identity or stem");
    root.start_transaction();
    root.set_store("value", core::Key::none(), core::Value::string("stored through Shared"));
    root.commit();
    require(root.try_get_store("value") == core::Value::string("stored through Shared"),
            "public native Engine store failed");
}
} // namespace

int main() {
    try {
        native_create_list_and_no_effect_refusals();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
