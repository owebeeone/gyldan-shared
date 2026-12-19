#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <gyldan/shared/structural_publication.h>

namespace {
namespace b = gyldan::base;
namespace c = gyldan::catalog;
namespace f = gyldan::files;
namespace j = gyldan::journal;
namespace core = gyldan::core;
namespace s = gyldan::shared;
namespace d = gyldan::shared::detail;
using Folder = f::DiskFolders::folder;
const auto main_id = b::Uuid::parse("00000000-0000-4000-8000-000000000001");
const auto sibling = b::Uuid::parse("00000000-0000-4000-8000-000000000002");
const auto target = b::Uuid::parse("00000000-0000-4000-8000-000000000003");
const auto child = b::Uuid::parse("00000000-0000-4000-8000-000000000004");
const auto attempt = b::Uuid::parse("00000000-0000-4000-8000-000000000005");
const auto database = c::DatabaseId::from_uuid(main_id);

void require(bool value, const char *message) {
    if (!value) {
        throw std::runtime_error(message);
    }
}

// Exit after appending a complete commit frame but before synchronizing it.
// No synthetic journal bytes or assumed checkpoint offsets.
struct ObservedFile {
    Folder::file file;
    static inline bool crash = false;
    static inline bool fail_after_append = false;
    static inline bool prevent_cleanup = false;
    static inline std::optional<b::Uuid> fail;

    auto length() const { return file.length(); }
    auto read(b::ByteOffset at, b::ByteCount length) const { return file.read(at, length); }
    void append(b::ByteView data) {
        file.append(data);
        if (fail_after_append) {
            fail = main_id;
        }
    }
    void write_at(b::ByteOffset at, b::ByteView data) { file.write_at(at, data); }
    auto sync() {
        if (crash) {
            std::_Exit(91);
        }
        if (fail && j::inspect_header(file).first.unit.uuid() == *fail) {
            throw std::runtime_error("injected sync failure");
        }
        return file.sync();
    }
    void truncate(b::ByteCount count) {
        if (prevent_cleanup) {
            throw std::runtime_error("injected cleanup failure");
        }
        file.truncate(count);
    }
    auto allocate(b::ByteCount count) { return file.allocate(count); }
    void make_read_only() { file.make_read_only(); }
    auto physical() const { return file.physical(); }
    auto names() const { return file.names(); }
};

using Protocol = d::StructuralJournal<Folder, f::SystemProcess, ObservedFile>;

void create(Folder folder, b::Uuid unit) {
    c::Catalog<c::CatalogTraits<Folder>> catalog(folder, j::kind_readers());
    std::vector<c::UnitId> parents;
    if (unit != main_id) {
        parents.push_back(c::UnitId::from_uuid(main_id));
    }
    c::NamingContext naming{c::DatabaseStem::from_text("fixture"),
                            {database, c::UnitId::from_uuid(unit), parents}};
    const c::CommonHeader common{
        c::FileKind::journal(), j::format_version, c::CommonVersion::current(), database,
        c::FileId::from_uuid(f::SystemUuidSource{}.next()), naming.handle.unit,
        unit == main_id ? c::FileRole::root_journal : c::FileRole::unit_journal,
        c::Coordinates::none(), parents, {}};
    require(j::create_journal(catalog, naming, common, s::application_journal_header()).outcome ==
                f::Creation::created, "fixture creation failed");
}

Protocol open_protocol(Folder folder) {
    c::Catalog<c::CatalogTraits<Folder>> catalog(folder, j::kind_readers());
    const auto inventory = catalog.scan();
    const auto *db = inventory.database(database);
    require(db != nullptr, "missing fixture");
    std::map<b::Uuid, c::KnownFile> units;
    for (const auto &file : db->files()) {
        units.emplace(file.header.unit.uuid(), file);
    }
    return Protocol(folder, database, main_id, std::move(units));
}

void replay(Folder folder, b::Uuid publisher, const d::StructuralIndex &index, bool allowed) {
    c::Catalog<c::CatalogTraits<Folder>> catalog(folder, j::kind_readers());
    const auto inventory = catalog.scan();
    const auto *db = inventory.database(database);
    require(db != nullptr, "cold replay lost database");
    for (const auto &item : db->files()) {
        if (item.header.unit.uuid() != publisher) {
            continue;
        }
        auto stream = s::NativeReplayStream<Folder::file>::open(
            folder.open(item.name, {f::FileAccess::read_only}), item.header.unit, {}, {}, {},
            std::make_shared<const d::StructuralIndex>(index), publisher == main_id);
        unsigned adopted = 0;
        try {
            stream.for_each([&](auto, auto) { ++adopted; });
        } catch (const b::Damaged &) {
            require(!allowed && adopted == 0, "wrong replay rejection");
            return;
        }
        require(allowed && adopted == 1, "unexpected structural adoption");
        return;
    }
    throw std::runtime_error("missing publisher");
}

void exercise(Folder folder, std::string_view action, b::Uuid publisher, bool merge) {
    const auto first = core::ChangeNumber::first();
    const auto base = core::Version::compose({publisher, first});
    const auto source = core::Version::compose({target, first}, {{core::HandleMode::cow, base}});
    const auto header = merge ? core::Records::merge(target, publisher, source, base)
                              : core::Records::child(child, {{publisher, core::HandleMode::overlay, base},
                                                             {target, core::HandleMode::cow, source}});
    const auto intent = d::StructuralIntent::from(publisher, attempt, header);
    auto protocol = open_protocol(folder);
    if (action == "busy") {
        s::Authority<Folder> authority(folder);
        auto active = authority.unit(database, c::UnitId::from_uuid(publisher));
        try {
            protocol.resolve(intent);
        } catch (const core::WriterBusy &) {
            active.release();
            require(protocol.load().pending() == std::vector{intent},
                    "busy writer lost its pending intent");
            return;
        }
        throw std::runtime_error("resolver passed a live writer");
    }
    if (action == "fail") {
        ObservedFile::fail = publisher;
        try {
            protocol.resolve(intent);
        } catch (const std::runtime_error &error) {
            require(std::string_view(error.what()) == "injected sync failure", "wrong failure");
            return;
        }
        throw std::runtime_error("resolution ignored failed sync");
    }
    if (action == "abort" || action == "recover" || action == "finished") {
        const auto cold = protocol.load();
        if (action != "finished") {
            require(cold.pending() == std::vector{intent} && cold.blocks(target),
                    "cold discovery lost recoverable dependency");
            try {
                cold.require_adoptable(intent);
                throw std::runtime_error("adopted unresolved attempt");
            } catch (const b::Damaged &) {
            }
        }
        const auto expected = action == "abort" ? d::IntentState::aborted : d::IntentState::committed;
        require(protocol.resolve(intent) == expected, "incorrect resolution");
        require(protocol.resolve(intent) == expected, "resolution changed on retry");
        const auto after = open_protocol(folder).load();
        require(after.pending().empty() && after.blocks(target) == (action != "abort"),
                "resolution left a gap or stale dependency");
        if (action != "abort") {
            after.require_adoptable(intent);
            replay(folder, publisher, {}, false);
            replay(folder, publisher, after, true);
            if (!merge) {
                const std::vector<core::ParentLink> links{
                    {publisher, core::HandleMode::overlay, base},
                    {target, core::HandleMode::cow, source}};
                after.require_birth(child, links);
                try {
                    after.require_birth(child, {links.front()});
                    throw std::runtime_error("checkpoint lost secondary capture");
                } catch (const b::Damaged &) {
                }
            }
        }
        auto wrong = intent;
        wrong.publisher = target;
        try {
            after.require_adoptable(wrong);
            throw std::runtime_error("adopted wrong publisher");
        } catch (const b::Damaged &) {
        }
        return;
    }
    std::vector<core::Record> records{header};
    std::vector<core::ReplayDecision> decisions;
    if (merge) {
        records.push_back(core::Records::set_store("fixture", core::Key::none(),
                                                  core::Value::boolean(true)));
        decisions.push_back({core::OperationNumber::first(), core::ReplayEffect::effective});
    }
    const auto body = core::Commits::make(merge ? std::optional(first.next()) : std::nullopt,
                                          first, decisions, {});
    bool checked = false;
    try {
        protocol.publish(publisher, attempt, records, body,
            [&](b::Uuid id) {
                if (id == target) {
                    checked = true;
                    if (action == "marked") {
                        throw s::DatabaseRefused(s::Refusal::busy);
                    }
                }
            },
            [&] {
                require(checked, "missed frozen dependency");
                if (!merge) {
                    create(folder, child);
                }
            },
            [&](d::IntentPoint point) {
                if ((action == "registered" && point == d::IntentPoint::registered) ||
                    (action == "prepared" && point == d::IntentPoint::prepared) ||
                    (action == "protected" && point == d::IntentPoint::protected_commit) ||
                    (action == "resolved" && point == d::IntentPoint::resolved)) {
                    std::_Exit(91);
                }
                if (point == d::IntentPoint::prepared && action == "readable") {
                    ObservedFile::crash = true;
                }
            });
    } catch (const b::Damaged &) {
        if (action == "reuse") {
            return;
        }
        throw;
    } catch (const s::DatabaseRefused &error) {
        if (action == "marked" && error.reason() == s::Refusal::busy &&
            !protocol.load().used(attempt)) {
            return;
        }
        throw;
    }
    require(action == "publish", "unexpected success");
}
} // namespace

int main(int argc, char **argv) {
    try {
        require(argc == 5, "expected directory, publisher, operation and action");
        f::DiskFolders folders;
        auto folder = folders.open(f::FolderPath::from_native(std::filesystem::path(argv[1])));
        const std::string_view action(argv[4]);
        if (action == "seed") {
            create(folder, main_id);
            create(folder, sibling);
            create(folder, target);
        } else if (action == "uncertain-retirement" || action == "cleaned-retirement") {
            auto protocol = open_protocol(folder);
            const auto first = core::ChangeNumber::first();
            const auto base = core::Version::compose({main_id, first});
            const std::vector<core::Record> records{core::Records::child(
                target, {{main_id, core::HandleMode::overlay, base}})};
            protocol.publish(main_id, attempt, records, core::Commits::make({}, first, {}, {}),
                             [](auto) {}, [] {}, [](auto) {});
            ObservedFile::fail_after_append = true;
            ObservedFile::prevent_cleanup = action == "uncertain-retirement";
            try {
                protocol.retire(target);
                throw std::runtime_error("sync failure reported retirement success");
            } catch (const s::RetirementUncertain &error) {
                if (ObservedFile::prevent_cleanup) {
                    require(protocol.inspect().retiring().at(target) == error.operation,
                            "readable marker failed to fence the target");
                } else {
                    require(protocol.inspect().retiring().empty(),
                            "cleaned attempt left a phantom marker");
                }
                std::cout << error.operation.text() << '\n';
            }
        } else if (action == "resume-retirement") {
            auto protocol = open_protocol(folder);
            const auto operation = protocol.retire(target);
            require(protocol.load().retiring().at(target) == operation,
                    "takeover lost the protected marker");
            std::cout << operation.text() << '\n';
        } else {
            exercise(folder, action, std::string_view(argv[2]) == "main" ? main_id : sibling,
                     std::string_view(argv[3]) == "merge");
        }
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
