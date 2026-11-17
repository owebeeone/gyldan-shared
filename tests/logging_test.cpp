#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <gyldan/shared/shared.h>
namespace s = gyldan::shared;
namespace f = gyldan::files;
namespace l = gyldan::log;

namespace {
void require(bool value, const char *message) {
    if (!value) {
        throw std::runtime_error(message);
    }
}

std::string read(const std::filesystem::path &path) {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), {}};
}

struct Place {
    std::filesystem::path parent = std::filesystem::temp_directory_path();
    std::filesystem::path root = parent / ("shared-logging-" + f::SystemUuidSource{}.next().text());

    ~Place() {
        if (root.parent_path() == parent &&
            root.filename().string().starts_with("shared-logging-")) {
            std::error_code error;
            std::filesystem::remove_all(root, error);
        }
    }
};

struct ShortAppend {
    using file_handle = std::shared_ptr<int>;
    using environment = f::detail::NativeOperations::environment;
    inline static unsigned calls = 0;

    static std::filesystem::path absolute(environment, const std::filesystem::path &path) {
        return path;
    }

    static file_handle open_append(const std::filesystem::path &) {
        return std::make_shared<int>(1);
    }

    static f::ProcessIdentity process() {
        return f::detail::NativeOperations::process();
    }

    static gyldan::base::ByteCount append_once(const file_handle &, gyldan::base::ByteView) {
        ++calls;
        return gyldan::base::ByteCount::bytes(2);
    }
};

void short_write_diagnostics() {
    ShortAppend::calls = 0;
    auto reporter = l::Reporter(f::BasicAppendFile<ShortAppend>("short.log"));
    l::Runtime logging(l::Settings{.delivery = l::Delivery::synchronous}, std::move(reporter));
    GYLDAN_LOG_ERROR(logging.logger("files"), "short.write");
    require(ShortAppend::calls == 1, "short write was retried");
    require(logging.statistics().failed.value() == 1 && logging.statistics().delivered.value() == 0,
            "short write was not recorded as a diagnostic failure");
    const auto failure = logging.last_failure();
    require(failure && failure->kind == l::FailureKind::reporting,
            "short-write failure stage lost");
    try {
        std::rethrow_exception(failure->cause);
    } catch (const f::PartialAppend &error) {
        require(error.written() == gyldan::base::ByteCount::bytes(2), "short-write evidence lost");
    }
}

void routing() {
    Place place;
    const auto shared = f::FolderPath::from_native(place.root / ".gyldan");
    const auto first_id = s::DatabaseId::from_uuid(f::SystemUuidSource{}.next());
    const auto second_id = s::DatabaseId::from_uuid(f::SystemUuidSource{}.next());
    s::DatabaseLogging first(shared, f::FileName::from_native("first.journal"), first_id);
    s::DatabaseLogging second(shared, f::FileName::from_native("second.journal"), second_id);
    auto retained = first.logger("files");
    unsigned evaluated = 0;
    GYLDAN_LOG_ERROR(retained, "disabled", "expensive", ++evaluated);
    require(evaluated == 0 && !std::filesystem::exists(place.root), "disabled logging did work");
    const auto a = first.enable(l::Level::debug);
    const auto b = second.enable(l::Level::debug);
    require(a == shared.native() / "logs" / "first.journal.log", "wrong default log name");
    GYLDAN_LOG_DEBUG(retained, "first.event", "value", "owned");
    GYLDAN_LOG_ERROR(second.logger("shared"), "second.event", "value", 2);
    first.set_level(l::Level::error, "files");
    GYLDAN_LOG_DEBUG(retained, "suppressed", "expensive", ++evaluated);
    require(evaluated == 0, "category threshold did not guard arguments");
    first.disable();
    second.disable();
    const auto text = read(a);
    require(text.find("first.event") != std::string::npos &&
                text.find("second.event") == std::string::npos,
            "database routing crossed");
    require(text.find(first_id.uuid().text()) != std::string::npos &&
                text.find("\"process\"") != std::string::npos,
            "automatic identity missing");
    require(read(b).find("second.event") != std::string::npos, "second output missing");
    first.enable(l::Level::debug);
    GYLDAN_LOG_ERROR(retained, "after.reenable", "value", 3);
    first.disable();
    require(read(a).starts_with(text) && read(a).find("after.reenable") != std::string::npos,
            "reenable truncated output or lost retained channel");
    const auto custom =
        first.enable_in(f::FolderPath::from_native(place.root / "custom" / "nested"));
    GYLDAN_LOG_ERROR(retained, "custom.event");
    first.disable();
    require(custom.filename() == "first.journal.log" &&
                read(custom).find("custom.event") != std::string::npos,
            "custom directory did not preserve filename");
    const auto blocked = place.root / "plain-file";
    {
        std::ofstream output(blocked);
        output << "not a directory";
    }
    bool refused = false;
    try {
        first.enable_in(f::FolderPath::from_native(blocked / "logs"));
    } catch (const f::IoError &) {
        refused = true;
    }
    require(refused, "invalid destination was silently accepted");
}

void public_database() {
    Place place;
    std::filesystem::create_directories(place.root / ".gyldan");
    // Build an existing database through UnitFiles' public API. This test
    // exercises open/logging, independently of recursive-directory durability.
    f::DiskFolders folders;
    auto folder = folders.open(f::FolderPath::from_native(place.root / ".gyldan"));
    auto ids = s::SharedUuidSource<>{};
    const auto database = s::DatabaseId::from_uuid(ids.next());
    const auto unit = s::UnitId::from_uuid(database.uuid());
    auto process = s::SystemProcess{};
    auto boot = s::SystemBoot{};
    auto watch = s::NoWatch{};
    {
        s::Authority authority(folder, process);
        auto lease = authority.unit(database, unit);
        s::UnitFiles<s::DiskTraits::space, f::DiskFolder, s::SystemBoot, s::SharedUuidSource<>,
                     s::NoWatch>
            unit_files(folder, boot, ids, watch);
        unit_files.create({s::DatabaseStem::from_text("logged"), {database, unit, {}}},
                          lease.proof(), {gyldan::generations::SegmentSize::smallest().bytes()});
    }
    auto made = s::open(place.root);
    auto root = made.storage->get_handle("main");
    const auto path = s::enable_logging(*made.storage, l::Level::debug);
    auto logger = made.storage->logger(root, "shared");
    GYLDAN_LOG_INFO(logger, "handle.event", "label", root.label());
    root.start_transaction();
    root.set_store("value", gyldan::core::Key::none(), gyldan::core::Value::string("logged"));
    root.commit();
    s::disable_logging(*made.storage);
    const auto text = read(path);
    require(text.find("handle.event") != std::string::npos &&
                text.find(root.uuid().text()) != std::string::npos,
            "bound handle context missing");
    require(text.find("file.") != std::string::npos, "native file instrumentation missing");
    require(s::list(place.root).size() == 1, "logs directory broke discovery");
}
} // namespace

int main() {
    try {
        short_write_diagnostics();
        routing();
        public_database();
    } catch (const f::IoError &error) {
        std::cerr << "native operation=" << static_cast<int>(error.fault())
                  << " code=" << error.code() << " message=" << error.what() << '\n';
        if (const auto path = error.subject().path()) {
            std::cerr << path->get() << '\n';
        }
        return 1;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
