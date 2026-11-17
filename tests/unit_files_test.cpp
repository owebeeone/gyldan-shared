#include <iostream>
#include <stdexcept>
#include <gyldan/journal/reader.h>
#include <gyldan/shared/unit_files.h>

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

b::Uuid id(unsigned value) {
    b::Uuid::Bytes bytes{};
    bytes.back() = static_cast<std::uint8_t>(value);
    return b::Uuid::from_bytes(bytes);
}

struct Uuids {
    unsigned value = 10;

    b::Uuid next() {
        return id(++value);
    }
};

struct State {
    std::vector<s::Point> events;
    bool fail_after_journal = false;
};

struct Observer {
    std::shared_ptr<State> state;

    void reached(s::Point point, c::UnitId) {
        state->events.push_back(point);
        if (point == s::Point::journal_made && state->fail_after_journal) {
            throw std::runtime_error("creation cut");
        }
    }
};

struct Space {
    bool boot_recorded = false;

    template <class Boot, class Source>
    static Space create_unit(f::MemoryFolder folder, m::UnitSpec spec, Boot, Source) {
        s::Discovery discovery(folder);
        const auto selected =
            discovery.select(s::DatabaseSelector::by_id(spec.naming.handle.database));
        const auto journal = selected.root_journal();
        auto file = folder.open(journal.name);
        require(file.durable_bytes() == file.read(b::ByteOffset::zero(), file.length()),
                "working copy preceded journal durability");
        return {};
    }

    void record_boot() {
        boot_recorded = true;
    }
};

void location_and_creation() {
    f::MemoryFolders folders;
    const auto at = f::FolderPath::from_native("/shared-unit/new/place");
    const auto boot = f::FixedBoot(f::BootIdentity::from_bytes(b::view_of("boot")));
    s::Location location(folders, boot);
    require(!location.observe(at), "observing absent location made a folder");
    bool refused = false;
    try {
        static_cast<void>(location.create(at, {b::ByteCount::bytes(1)}));
    } catch (const gyldan::core::ValueError &error) {
        refused = error.reason() == gyldan::core::ValueFault::invalid_segment_size;
    }
    require(refused && !location.observe(at), "invalid capacity had directory effects");
    auto folder = location.create(at);
    require(location.observe(at).has_value(), "durable create did not make the database folder");
    auto events = std::make_shared<State>();
    s::Authority authority(folder);
    const auto database = c::DatabaseId::from_uuid(id(1));
    const auto unit = c::UnitId::from_uuid(id(2));
    auto lease = authority.unit(database, unit);
    s::UnitFiles<Space, f::MemoryFolder, f::FixedBoot, Uuids, Observer> files(folder, boot, {},
                                                                              {events});
    auto made =
        files.create({c::DatabaseStem::from_text("test"), {database, unit, {}}}, lease.proof());
    require(made.space.boot_recorded, "initial working copy omitted boot identity");
    require(made.spec.capacity == gyldan::generations::SegmentSize::standard(),
            "Shared changed the default segment size");
    require(events->events == std::vector{s::Point::journal_made, s::Point::working_copy_made},
            "creation watch order changed");
    lease.release();
    refused = false;
    try {
        static_cast<void>(files.create({c::DatabaseStem::from_text("other"), {database, unit, {}}},
                                       lease.proof()));
    } catch (const s::AuthorityRefused &) {
        refused = true;
    }
    require(refused, "released authority made a unit");
}

void unknown_boot_and_interrupted_creation() {
    f::MemoryFolders folders;
    const auto at = f::FolderPath::from_native("/unknown-boot");
    s::Location unknown(folders, f::FixedBoot(f::BootIdentity::none()));
    bool refused = false;
    try {
        static_cast<void>(unknown.create(at));
    } catch (const s::DatabaseRefused &error) {
        refused = error.reason() == s::Refusal::boot_unknown;
    }
    require(refused && !unknown.observe(at), "unknown boot made directories");
    const auto boot = f::FixedBoot(f::BootIdentity::from_bytes(b::view_of("boot")));
    s::Location location(folders, boot);
    auto folder = location.create(at);
    auto events = std::make_shared<State>();
    events->fail_after_journal = true;
    const auto database = c::DatabaseId::from_uuid(id(1));
    const auto unit = c::UnitId::from_uuid(id(2));
    s::Authority authority(folder);
    auto lease = authority.unit(database, unit);
    s::UnitFiles<Space, f::MemoryFolder, f::FixedBoot, Uuids, Observer> files(folder, boot, {},
                                                                              {events});
    refused = false;
    try {
        static_cast<void>(
            files.create({c::DatabaseStem::from_text("cut"), {database, unit, {}}}, lease.proof()));
    } catch (const std::runtime_error &) {
        refused = true;
    }
    require(refused && events->events == std::vector{s::Point::journal_made},
            "creation cut reached working-copy creation");
    s::Discovery discovery(folder);
    auto selected = discovery.select();
    auto file = folder.open(selected.root_journal().name, {f::FileAccess::read_only});
    auto reader = gyldan::journal::JournalReader<f::MemoryFile>::open(std::move(file));
    unsigned commits = 0;
    reader.for_each_committed([&](const auto &) { ++commits; });
    require(commits == 0, "interrupted creation invented a model root");
}
} // namespace

int main() {
    try {
        location_and_creation();
        unknown_boot_and_interrupted_creation();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
