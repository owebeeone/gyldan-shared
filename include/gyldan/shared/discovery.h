// Header-only directory observation and dependency validation. No recovery or
// lock acquisition happens here; every select takes a fresh Catalog inventory.
#pragma once
#include <algorithm>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>
#include <gyldan/catalog/catalog.h>
#include <gyldan/journal/format.h>
#include <gyldan/mapped/segment_header.h>
#include <gyldan/shared/types.h>

namespace gyldan::shared {

inline catalog::KindReaders discovery_kind_readers() {
    auto result = mapped::kind_readers();
    result.add(journal::kind_descriptor(), journal::read_kind);
    return result;
}

struct JournalDependency {
    catalog::UnitId unit;
    catalog::KnownFile journal;
};

namespace discovery_detail {
inline bool same_alias(const catalog::KnownFile &left, const catalog::KnownFile &right) {
    return left.header.file == right.header.file && left.physical == right.physical &&
           left.common_bytes == right.common_bytes && left.metadata.check == right.metadata.check &&
           left.metadata.lifetime == right.metadata.lifetime &&
           left.metadata.closed_contents == right.metadata.closed_contents;
}

inline std::vector<catalog::KnownFile> coalesce(std::vector<catalog::KnownFile> files,
                                                Access access) {
    if (access == Access::read_write) {
        return files;
    }
    std::vector<catalog::KnownFile> result;
    for (auto &file : files) {
        if (std::ranges::none_of(
                result, [&](const auto &previous) { return same_alias(previous, file); })) {
            result.push_back(std::move(file));
        }
    }
    return result;
}

inline std::optional<catalog::KnownFile>
root_journal(const catalog::DatabaseFiles &database, Access access,
             const std::optional<files::FileName> &preferred = {}) {
    if (access == Access::read_write) {
        return database.root_journal();
    }
    std::vector<catalog::KnownFile> roots;
    for (const auto &file : database.files()) {
        if (file.header.role == catalog::FileRole::root_journal) {
            roots.push_back(file);
        }
    }
    const auto unique = coalesce(roots, access);
    if (unique.size() != 1) {
        return std::nullopt;
    }
    const auto &root = unique.front();
    if (std::ranges::any_of(database.files(), [&](const auto &file) {
            return file.header.unit == root.header.unit &&
                   file.header.role == catalog::FileRole::unit_journal;
        })) {
        return std::nullopt;
    }
    if (preferred) {
        for (const auto &alias : roots) {
            if (alias.name == *preferred) {
                return alias;
            }
        }
    }
    return root;
}
} // namespace discovery_detail

template <files::Folder Folder> class DiscoverySelection {
    using Catalog = catalog::Catalog<catalog::CatalogTraits<Folder>>;
    std::shared_ptr<Folder> folder_;
    std::shared_ptr<Catalog> catalog_;
    catalog::Inventory inventory_;
    catalog::DatabaseId selected_;
    Access access_;
    std::optional<files::FileName> root_hint_;

  public:
    DiscoverySelection(catalog::Inventory inventory, catalog::DatabaseId selected,
                       std::shared_ptr<Folder> folder, std::shared_ptr<Catalog> catalog,
                       Access access = Access::read_write,
                       std::optional<files::FileName> root_hint = {})
        : folder_(std::move(folder)), catalog_(std::move(catalog)),
          inventory_(std::move(inventory)), selected_(selected), access_(access),
          root_hint_(std::move(root_hint)) {}

    const catalog::Inventory &inventory() const noexcept {
        return inventory_;
    }

    Access access() const noexcept {
        return access_;
    }

    const catalog::DatabaseFiles &database() const {
        const auto *result = inventory_.database(selected_);
        if (!result) {
            throw DatabaseRefused(Refusal::no_database);
        }
        return *result;
    }

    catalog::KnownFile root_journal() const {
        const auto root = discovery_detail::root_journal(database(), access_, root_hint_);
        if (!root) {
            throw DatabaseRefused(Refusal::role_conflict);
        }
        return *root;
    }

    catalog::DatabaseStem naming_stem() const {
        if (const auto stem = database().info().stem) {
            return *stem;
        }
        const auto root = root_journal();
        if (const auto stem = catalog::stem_of(root.header, root.name)) {
            return *stem;
        }
        std::optional<catalog::DatabaseStem> inferred;
        for (const auto &file : database().files()) {
            if (const auto stem = catalog::stem_of(file.header, file.name)) {
                if (inferred && *inferred != *stem) {
                    throw DatabaseRefused(Refusal::role_conflict);
                }
                inferred = *stem;
            }
        }
        if (!inferred) {
            throw DatabaseRefused(Refusal::role_conflict);
        }
        return *inferred;
    }

    auto lookup(catalog::FileId file) const {
        return catalog_->lookup(inventory_, selected_, file,
                                access_ == Access::read_only
                                    ? catalog::LookupPolicy::same_physical_aliases
                                    : catalog::LookupPolicy::strict);
    }

    std::vector<catalog::KnownFile> journals(catalog::UnitId unit) const {
        return discovery_detail::coalesce(database().journals(unit), access_);
    }

    Folder folder() const {
        return *folder_;
    }

    // Selected unit first, then ancestors. Missing or damaged child/sibling
    // journals are examined only when that unit is actually requested.
    std::vector<JournalDependency> journal_chain(catalog::UnitId selected) const {
        const auto &db = database();
        const auto root = root_journal();
        std::vector<JournalDependency> result;
        std::set<catalog::UnitId> visiting;
        std::set<catalog::UnitId> complete;
        const auto visit = [&](auto &&self, catalog::UnitId unit) -> void {
            if (complete.contains(unit)) {
                return;
            }
            if (!visiting.insert(unit).second) {
                throw DatabaseRefused(Refusal::lineage_cycle, unit);
            }
            const auto ancestry = db.parents_of(unit);
            if (ancestry.state == catalog::ParentState::unknown_unit) {
                throw DatabaseRefused(Refusal::lineage_mismatch, unit);
            }
            if (ancestry.state != catalog::ParentState::agreed || ancestry.lists.empty()) {
                throw DatabaseRefused(Refusal::lineage_mismatch, unit);
            }
            const auto &parents = ancestry.lists.front();
            if (std::ranges::find(parents, unit) != parents.end()) {
                throw DatabaseRefused(Refusal::lineage_mismatch, unit);
            }
            auto candidates = journals(unit);
            if (candidates.empty()) {
                throw DatabaseRefused(Refusal::journal_missing, unit);
            }
            if (candidates.size() != 1) {
                if (access_ == Access::read_write &&
                    discovery_detail::coalesce(candidates, Access::read_only).size() == 1) {
                    throw DatabaseRefused(Refusal::second_name, unit);
                }
                throw DatabaseRefused(Refusal::role_conflict, unit);
            }
            auto &entry = candidates.front();
            const auto expected = unit == root.header.unit ? catalog::FileRole::root_journal
                                                           : catalog::FileRole::unit_journal;
            if (entry.header.role != expected ||
                (access_ == Access::read_write && !db.find(entry.header.file))) {
                throw DatabaseRefused(Refusal::role_conflict, unit, entry.header.file);
            }
            if (entry.metadata.check == catalog::KindCheck::unsupported) {
                throw DatabaseRefused(Refusal::unsupported_format, unit, entry.header.file);
            }
            if (entry.metadata.check != catalog::KindCheck::good) {
                throw DatabaseRefused(Refusal::journal_damaged, unit, entry.header.file);
            }
            for (const auto &problem : db.problems()) {
                if (std::ranges::find(problem.units, unit) == problem.units.end()) {
                    continue;
                }
                switch (problem.kind) {
                case catalog::ProblemKind::missing_parent_handle:
                case catalog::ProblemKind::foreign_parent_handle:
                case catalog::ProblemKind::parent_list_conflict:
                case catalog::ProblemKind::repeated_parent: {
                    throw DatabaseRefused(Refusal::lineage_mismatch, unit, entry.header.file);
                }
                case catalog::ProblemKind::self_parent:
                case catalog::ProblemKind::parent_cycle: {
                    throw DatabaseRefused(Refusal::lineage_cycle, unit, entry.header.file);
                }
                case catalog::ProblemKind::second_name_on_written_file: {
                    if (access_ == Access::read_only) {
                        break;
                    }
                    if (std::ranges::find(problem.files, entry.header.file) !=
                        problem.files.end()) {
                        throw DatabaseRefused(Refusal::second_name, unit, entry.header.file);
                    }
                    break;
                }
                default: {
                    break;
                }
                }
            }
            result.push_back({unit, std::move(entry)});
            if (parents.empty() != (unit == root.header.unit)) {
                throw DatabaseRefused(Refusal::lineage_mismatch, unit);
            }
            for (const auto parent : parents) {
                self(self, parent);
            }
            visiting.erase(unit);
            complete.insert(unit);
        };
        visit(visit, selected);
        return result;
    }
};

template <files::Folder Folder> class Discovery {
    using Catalog = catalog::Catalog<catalog::CatalogTraits<Folder>>;
    std::shared_ptr<Folder> folder_;
    std::shared_ptr<Catalog> catalog_;

    void refuse_missing_journal(const catalog::KnownFile &journal) const {
        try {
            static_cast<void>(folder_->open(journal.name, {files::FileAccess::read_only}));
        } catch (const files::NotFound &) {
            throw DatabaseRefused(Refusal::journal_missing, journal.header.unit,
                                  journal.header.file);
        }
    }

  public:
    explicit Discovery(Folder folder, catalog::KindReaders readers = discovery_kind_readers())
        : folder_(std::make_shared<Folder>(std::move(folder))),
          catalog_(std::make_shared<Catalog>(
              *folder_, std::move(readers), catalog::MappedVersionPolicy::observe_incompatible)) {}

    Discovery(const Discovery &) = delete;
    Discovery &operator=(const Discovery &) = delete;

    catalog::Inventory scan() const {
        return catalog_->scan();
    }

    std::vector<catalog::DatabaseInfo> list() const {
        const auto inventory = scan();
        std::vector<catalog::DatabaseInfo> result;
        for (const auto &database : inventory.databases()) {
            result.push_back(database.info());
        }
        return result;
    }

    DiscoverySelection<Folder>
    select(const DatabaseSelector &selector = DatabaseSelector::only_database(),
           Access access = Access::read_write,
           const catalog::KnownFile *admitted_root = nullptr) const {
        auto inventory = scan();
        const catalog::DatabaseFiles *selected = nullptr;
        bool named_other_kind = false;
        for (const auto &database : inventory.databases()) {
            bool matches = selector.kind() == SelectorKind::only_database;
            if (selector.kind() == SelectorKind::database_id) {
                matches = database.database() == *selector.database();
            }
            if (selector.kind() == SelectorKind::stem) {
                matches = database.info().stem == selector.stem();
                if (access == Access::read_only && !matches) {
                    for (const auto &entry : database.files()) {
                        if (entry.header.role == catalog::FileRole::root_journal &&
                            entry.name ==
                                catalog::FileAccess<Folder>::name_from_ascii(
                                    catalog::name_of(*selector.stem(), entry.header).text())) {
                            matches = true;
                        }
                    }
                }
            }
            if (selector.kind() == SelectorKind::root_journal) {
                matches = false;
                for (const auto &entry : database.files()) {
                    if (entry.name == *selector.root_journal()) {
                        matches = matches || entry.header.role == catalog::FileRole::root_journal;
                        named_other_kind = named_other_kind ||
                                           entry.header.role != catalog::FileRole::root_journal;
                    }
                }
            }
            if (matches) {
                if (selected) {
                    throw DatabaseRefused(Refusal::several_databases);
                }
                selected = &database;
            }
        }
        if (selector.kind() == SelectorKind::only_database && !inventory.unassigned().empty()) {
            throw DatabaseRefused(Refusal::journal_invalid);
        }
        if (!selected) {
            if (admitted_root && selector.kind() == SelectorKind::database_id &&
                admitted_root->header.database == selector.database()) {
                refuse_missing_journal(*admitted_root);
            }
            if (selector.kind() == SelectorKind::root_journal) {
                for (const auto &problem : inventory.unassigned()) {
                    named_other_kind = named_other_kind ||
                                       std::ranges::find(problem.names, *selector.root_journal()) !=
                                           problem.names.end();
                }
            }
            throw DatabaseRefused(named_other_kind ? Refusal::journal_invalid
                                                   : Refusal::no_database);
        }
        const auto id = selected->database();
        // Two distinct files claiming one identity cannot be repaired by
        // selecting a different unit; preserve SHR-80's database refusal.
        for (const auto &problem : selected->problems()) {
            if (problem.kind != catalog::ProblemKind::duplicate_file_id) {
                continue;
            }
            std::vector<files::PhysicalFile> distinct;
            for (const auto &entry : selected->files()) {
                if (std::ranges::find(problem.files, entry.header.file) != problem.files.end() &&
                    std::ranges::find(distinct, entry.physical) == distinct.end()) {
                    distinct.push_back(entry.physical);
                }
            }
            if (distinct.size() > 1) {
                throw DatabaseRefused(Refusal::duplicate_file);
            }
        }
        std::optional<files::FileName> root_hint;
        if (selector.kind() == SelectorKind::root_journal) {
            root_hint = *selector.root_journal();
        }
        if (selector.kind() == SelectorKind::stem) {
            for (const auto &entry : selected->files()) {
                if (entry.header.role == catalog::FileRole::root_journal) {
                    root_hint = catalog::FileAccess<Folder>::name_from_ascii(
                        catalog::name_of(*selector.stem(), entry.header).text());
                    break;
                }
            }
        }
        const auto root = discovery_detail::root_journal(*selected, access, root_hint);
        if (!root) {
            for (const auto &problem : selected->problems()) {
                if (problem.kind != catalog::ProblemKind::second_name_on_written_file &&
                    problem.kind != catalog::ProblemKind::duplicate_file_id) {
                    continue;
                }
                const auto touches_root =
                    std::ranges::any_of(selected->files(), [&](const auto &entry) {
                        return entry.header.role == catalog::FileRole::root_journal &&
                               std::ranges::find(problem.files, entry.header.file) !=
                                   problem.files.end();
                    });
                if (touches_root) {
                    throw DatabaseRefused(Refusal::second_name);
                }
            }
            if (admitted_root && admitted_root->header.database == id &&
                std::ranges::none_of(selected->files(), [&](const auto &entry) {
                    return entry.header.role == catalog::FileRole::root_journal ||
                           entry.header.file == admitted_root->header.file;
                })) {
                refuse_missing_journal(*admitted_root);
            }
            throw DatabaseRefused(Refusal::role_conflict);
        }
        DiscoverySelection<Folder> result(std::move(inventory), id, folder_, catalog_, access,
                                          std::move(root_hint));
        static_cast<void>(result.journal_chain(root->header.unit));
        return result;
    }
};

} // namespace gyldan::shared
