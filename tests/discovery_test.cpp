#include <iostream>
#include <stdexcept>
#include <gyldan/files/memory.h>
#include <gyldan/shared/discovery.h>
#include <gyldan/shared/outcome.h>
#include <gyldan/shared/unit_files.h>

namespace {
namespace s = gyldan::shared;
namespace c = gyldan::catalog;
namespace j = gyldan::journal;
namespace f = gyldan::files;
namespace b = gyldan::base;
using Catalog = c::Catalog<c::CatalogTraits<f::MemoryFolder>>;

void require(bool accepted, const char *message) {
    if (!accepted) {
        throw std::runtime_error(message);
    }
}

b::Uuid id(unsigned number) {
    b::Uuid::Bytes bytes{};
    for (unsigned part = 0; part < 4; ++part) {
        bytes[15 - part] = static_cast<std::uint8_t>(number >> (part * 8));
    }
    return b::Uuid::from_bytes(bytes);
}

c::DatabaseId db(unsigned n) {
    return c::DatabaseId::from_uuid(id(n));
}

c::UnitId unit(unsigned n) {
    return c::UnitId::from_uuid(id(n));
}

c::FileId file_id(unsigned n) {
    return c::FileId::from_uuid(id(n));
}

f::FileName name(std::string_view text) {
    return f::FileName::from_native(std::string(text));
}

c::CommonHeader header(unsigned database, unsigned owner, unsigned file,
                       std::vector<c::UnitId> parents = {}) {
    return {c::FileKind::journal(),
            gyldan::journal::format_version,
            c::CommonVersion::current(),
            db(database),
            file_id(file),
            unit(owner),
            parents.empty() ? c::FileRole::root_journal : c::FileRole::unit_journal,
            c::Coordinates::none(),
            std::move(parents),
            {}};
}

auto make_journal(f::MemoryFolder &folder, std::string_view stem, c::CommonHeader common) {
    Catalog catalog(folder, s::discovery_kind_readers());
    const c::NamingContext context{c::DatabaseStem::from_text(stem),
                                   {common.database, common.unit, common.parents}};
    return j::create_journal(catalog, context, common, s::application_journal_header());
}

auto make_root(f::MemoryFolder &folder, std::string_view stem, unsigned database, unsigned owner,
               unsigned file, std::vector<c::UnitId> parents = {}) {
    auto common = header(database, owner, file, std::move(parents));
    common.kind = c::FileKind::root();
    common.version.major = c::MajorVersion::of(4);
    common.role = c::FileRole::unit_root;
    common.coordinates = c::Coordinates::root(c::WorkingSetId::from_uuid(id(900)));
    const auto readers = s::discovery_kind_readers();
    Catalog catalog(folder, readers);
    const c::NamingContext context{c::DatabaseStem::from_text(stem),
                                   {common.database, common.unit, common.parents}};
    auto bytes = gyldan::mapped::encode_root_header(gyldan::generations::Tier::of(1),
                                                    gyldan::generations::SegmentSize::standard());
    // This test needs a recognized common root envelope, not a usable mapped
    // working set. Size its owner-private placeholder through the registry.
    const auto *descriptor = readers.registry().find(common.kind, common.version.major);
    if (!descriptor) {
        throw std::runtime_error("Mapped root kind not registered");
    }
    bytes.resize(static_cast<std::size_t>(b::NumberAccess::raw(descriptor->minimum)), 0);
    return catalog.create_file(context, common, bytes, [](auto &, const auto &) {});
}

template <class Call> void refused(s::Refusal wanted, Call &&call) {
    try {
        call();
    } catch (const s::DatabaseRefused &error) {
        require(error.reason() == wanted, "wrong named discovery refusal");
        return;
    }
    throw std::runtime_error("expected discovery refusal");
}

void selection_and_fresh_scans() {
    f::MemoryFolders folders;
    auto folder = folders.make(f::FolderPath::from_native("/discovery"));
    s::Discovery discovery(folder);
    refused(s::Refusal::no_database, [&] { static_cast<void>(discovery.select()); });
    require(folder.entries().empty(), "empty discovery created a file");
    const auto first = make_journal(folder, "first", header(1, 10, 100));
    auto selected = discovery.select();
    require(selected.database().database() == db(1), "sole database not selected");
    require(selected.journal_chain(unit(10)).size() == 1, "root dependency chain wrong");
    require(discovery.select(s::DatabaseSelector::by_stem(c::DatabaseStem::from_text("first")))
                    .database()
                    .database() == db(1),
            "stem selection failed");
    require(
        discovery.select(s::DatabaseSelector::by_root_journal(first.name)).database().database() ==
            db(1),
        "exact journal selection failed");
    make_journal(folder, "second", header(2, 20, 200));
    require(discovery.list().size() == 2, "list reused stale inventory");
    refused(s::Refusal::several_databases, [&] { static_cast<void>(discovery.select()); });
    require(discovery.select(s::DatabaseSelector::by_id(db(1))).database().database() == db(1),
            "explicit ID did not resolve");
    require(selected.inventory().databases().size() == 1, "retained observation changed");
    const auto before = folder.entries();
    folder.faults().fail_always(f::IoFault::open_file,
                                std::make_error_code(std::errc::permission_denied));
    bool io = false;
    try {
        static_cast<void>(discovery.select(s::DatabaseSelector::by_id(db(1))));
    } catch (const f::IoError &error) {
        io = error.fault() == f::IoFault::open_file;
    }
    folder.heal();
    require(io, "explicit selector bypassed mandatory fresh header scan");
    require(folder.entries() == before, "refused selection changed folder entries");
}

void dependency_scoping_and_entry_points() {
    f::MemoryFolders folders;
    auto folder = folders.make(f::FolderPath::from_native("/dependencies"));
    make_journal(folder, "main", header(1, 10, 100));
    const auto child = make_journal(folder, "main", header(1, 11, 101, {unit(10)}));
    const auto root = make_root(folder, "main", 1, 12, 102, {unit(10)});
    s::Discovery discovery(folder);
    auto selected = discovery.select();
    const auto chain = selected.journal_chain(unit(11));
    require(chain.size() == 2 && chain.front().unit == unit(11) && chain.back().unit == unit(10),
            "child ancestry chain wrong");
    refused(s::Refusal::journal_missing,
            [&] { static_cast<void>(selected.journal_chain(unit(12))); });
    refused(s::Refusal::journal_invalid, [&] {
        static_cast<void>(discovery.select(s::DatabaseSelector::by_root_journal(root.name)));
    });
    auto opened = folder.open(child.name);
    const auto bad_at = child.layout.kind.from;
    auto one = opened.read(bad_at, b::ByteCount::bytes(1));
    one.front() ^= 1;
    opened.write_at(bad_at, one);
    auto damaged = discovery.select();
    require(damaged.journal_chain(unit(10)).size() == 1,
            "damaged child refused its independent parent");
    refused(s::Refusal::journal_damaged,
            [&] { static_cast<void>(damaged.journal_chain(unit(11))); });
    require(chain.front().journal.metadata.check == c::KindCheck::good,
            "old child observation changed");
}

void mixed_ancestry_visits_shared_units_once_in_link_order() {
    f::MemoryFolders folders;
    auto folder = folders.make(f::FolderPath::from_native("/mixed-ancestry"));
    make_journal(folder, "main", header(1, 10, 100));
    make_journal(folder, "main", header(1, 12, 102, {unit(10)}));
    make_journal(folder, "main", header(1, 11, 101, {unit(10)}));
    make_journal(folder, "main", header(1, 13, 103, {unit(12), unit(11)}));
    auto selection = s::Discovery(folder).select();
    const auto dependencies = selection.journal_chain(unit(13));
    const std::vector expected{unit(13), unit(12), unit(10), unit(11)};
    require(std::ranges::equal(dependencies, expected, {}, &s::JournalDependency::unit),
            "mixed ancestry lost order or duplicated the common root");
}

void selection_pins_catalog_and_rejects_duplicate_roots() {
    f::MemoryFolders folders;
    auto folder = folders.make(f::FolderPath::from_native("/pins"));
    const auto created = make_journal(folder, "main", header(1, 10, 100));
    auto selected = [&] {
        s::Discovery transient(folder);
        return transient.select();
    }();
    require(selected.lookup(file_id(100)).state == c::LookupState::found,
            "selection lost catalog observation owner");
    auto original = folder.open(created.name, {f::FileAccess::read_only});
    const auto bytes = original.read(b::ByteOffset::zero(), original.length());
    folder.create(name("duplicate.jrnl"), [&](auto &output) { output.append(bytes); });
    s::Discovery discovery(folder);
    refused(s::Refusal::duplicate_file,
            [&] { static_cast<void>(discovery.select(s::DatabaseSelector::by_id(db(1)))); });
    refused(s::Refusal::duplicate_file, [&] {
        static_cast<void>(
            discovery.select(s::DatabaseSelector::by_id(db(1)), s::Access::read_only));
    });
}

void read_only_aliases_keep_inventory_and_never_acquire_writing_capabilities() {
    f::MemoryFolders folders;
    auto folder = folders.make(f::FolderPath::from_native("/read-only-aliases"));
    const auto root = make_journal(folder, "main", header(1, 10, 100));
    const auto child = make_journal(folder, "main", header(1, 11, 101, {unit(10)}));
    const auto root_alias = name("zalias.jrnl");
    folder.add_name(root.name, root_alias);
    folder.add_name(child.name, name("zchild-alias"));
    const auto entries = folder.entries();
    auto root_file = folder.open(root.name);
    const auto content = root_file.read(b::ByteOffset::zero(), root_file.length());
    root_file.faults().fail_always(f::IoFault::append,
                                   std::make_error_code(std::errc::permission_denied));
    root_file.faults().fail_always(f::IoFault::write_at,
                                   std::make_error_code(std::errc::permission_denied));
    root_file.faults().fail_always(f::IoFault::sync_file,
                                   std::make_error_code(std::errc::permission_denied));
    folder.fail_locks();
    s::Discovery discovery(folder);
    refused(s::Refusal::second_name, [&] { static_cast<void>(discovery.select()); });
    auto selected =
        discovery.select(s::DatabaseSelector::by_root_journal(root_alias), s::Access::read_only);
    require(selected.access() == s::Access::read_only && selected.root_journal().name == root_alias,
            "read-only exact alias entry point was not retained");
    require(selected.naming_stem() == c::DatabaseStem::from_text("zalias"),
            "read-only explicit alias naming context was inferred outside Catalog grammar");
    require(selected.database().files().size() == 4 && selected.journals(unit(11)).size() == 1,
            "aliases were erased from inventory or retained as competing journal histories");
    bool duplicate = false, second_name = false, role = false;
    for (const auto &problem : selected.database().problems()) {
        duplicate = duplicate || problem.kind == c::ProblemKind::duplicate_file_id;
        second_name = second_name || problem.kind == c::ProblemKind::second_name_on_written_file;
        role = role || problem.kind == c::ProblemKind::role_conflict;
    }
    require(duplicate && second_name && role, "read-only alias selection hid diagnostic evidence");
    const auto chain = selected.journal_chain(unit(11));
    require(chain.size() == 2 && chain.front().unit == unit(11) && chain.back().unit == unit(10),
            "read-only aliased child ancestry was not resolved");
    require(selected.lookup(file_id(101)).state == c::LookupState::found,
            "read-only selection did not use Catalog's physical alias proof");
    auto stem = discovery.select(s::DatabaseSelector::by_stem(c::DatabaseStem::from_text("main")),
                                 s::Access::read_only);
    require(stem.root_journal().name == root.name,
            "stem selector did not retain its observed journal entry point");
    require(stem.naming_stem() == c::DatabaseStem::from_text("main"),
            "stem-selected naming context changed");
    const auto listing = discovery.list();
    require(listing.size() == 1 && !listing.front().problems.empty(),
            "listing filtered alias diagnostics");
    s::OutcomeResolver<f::MemoryFolder> resolver(std::move(selected));
    require(resolver.transaction_outcome(unit(10).uuid(), id(500)).status() ==
                gyldan::core::TransactionStatus::unknown,
            "aliased empty journal invented outcome evidence");
    require(folder.entries() == entries &&
                root_file.read(b::ByteOffset::zero(), root_file.length()) == content,
            "read-only alias discovery/outcome lookup changed native files");
}
} // namespace

int main() {
    try {
        selection_and_fresh_scans();
        dependency_scoping_and_entry_points();
        mixed_ancestry_visits_shared_units_once_in_link_order();
        selection_pins_catalog_and_rejects_duplicate_roots();
        read_only_aliases_keep_inventory_and_never_acquire_writing_capabilities();
    } catch (const c::ReaderContractError &error) {
        std::cerr << error.what() << ": kind reader " << static_cast<unsigned>(error.fault())
                  << '\n';
        return 1;
    } catch (const c::InvalidObservation &error) {
        std::cerr << error.what() << ": observation " << static_cast<unsigned>(error.fault())
                  << '\n';
        return 1;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
