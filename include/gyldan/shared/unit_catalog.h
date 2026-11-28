// Unit-scoped selection over a fresh complete directory inventory. Catalog
// and Mapped remain the only interpreters of their respective header bytes.
#pragma once
#include <algorithm>
#include <map>
#include <set>
#include <span>
#include <vector>
#include <gyldan/shared/sources.h>
#include <gyldan/shared/working_set_mapped.h>

namespace gyldan::shared {
namespace detail {
inline bool incompatible_working_file(const catalog::KnownFile &file) {
    if (file.header.role == catalog::FileRole::unit_root) {
        return file.metadata.check == catalog::KindCheck::unsupported;
    }
    return file.header.role == catalog::FileRole::unit_segment &&
           (file.metadata.check == catalog::KindCheck::unsupported ||
            file.header.version.major != mapped::segment_format_version.major);
}
} // namespace detail

template <files::Folder Folder, files::BootSource Boot = SystemBoot, class Mapping = files::Mapping>
class UnitCatalog {
    Folder folder_;
    DatabaseId database_;
    Boot boot_;

  public:
    struct Inspection {
        DiscoverySelection<Folder> selection;
        std::vector<mapped::RootSnapshot> snapshots;
        std::vector<NativeWorkingSetObservation> observations;
        WorkingSetDecision choice;

        const mapped::RootSnapshot &selected() const {
            const auto found = std::ranges::find_if(
                snapshots, [&](const auto &item) { return choice.root == item.common().file; });
            if (found == snapshots.end()) {
                throw DatabaseRefused(Refusal::not_trusted);
            }
            return *found;
        }
    };

    UnitCatalog(Folder folder, DatabaseId database, Boot boot)
        : folder_(std::move(folder)), database_(database), boot_(std::move(boot)) {}

    Inspection inspect(UnitId unit, Access access = Access::read_write,
                       const catalog::KnownFile *admitted_root = nullptr) const {
        const auto current_boot = boot_.current();
        if (current_boot.is_none()) {
            throw DatabaseRefused(Refusal::boot_unknown, unit);
        }
        auto selection =
            Discovery(folder_).select(DatabaseSelector::by_id(database_), access, admitted_root);
        static_cast<void>(selection.journal_chain(unit));
        const auto &database = selection.database();
        std::vector<mapped::RootSnapshot> snapshots;
        std::vector<NativeWorkingSetObservation> observed;
        std::set<WorkingSetId> present;
        std::set<WorkingSetId> incompatible;
        std::map<WorkingSetId, catalog::KnownFile> controls;
        for (const auto &item : database.files_of(unit)) {
            const auto set = item.header.coordinates.working_set();
            if (!set) {
                continue;
            }
            present.insert(*set);
            if (detail::incompatible_working_file(item)) {
                incompatible.insert(*set);
            }
            if (item.header.role != catalog::FileRole::unit_root) {
                continue;
            }
            if (const auto previous = controls.find(*set); previous != controls.end()) {
                if (access == Access::read_only &&
                    previous->second.header.file == item.header.file &&
                    previous->second.physical == item.physical &&
                    previous->second.common_bytes == item.common_bytes) {
                    continue;
                }
                throw DatabaseRefused(Refusal::role_conflict, unit, item.header.file);
            }
            controls.emplace(*set, item);
            NativeWorkingSetObservation observation{.database = database_,
                                                    .unit = unit,
                                                    .set = *set,
                                                    .root = item.header.file,
                                                    .control = WorkingRoot::damaged,
                                                    .incarnation = {},
                                                    .predecessor = {},
                                                    .head = {},
                                                    .final = {},
                                                    .successor = {}};
            auto lookup = selection.lookup(item.header.file);
            if (lookup.state == catalog::LookupState::changed) {
                throw detail::StorageReplaced(unit, item.header.file);
            }
            if (lookup.state == catalog::LookupState::missing) {
                observation.control = WorkingRoot::missing;
            }
            if (lookup.state == catalog::LookupState::found &&
                lookup.metadata->metadata.check == catalog::KindCheck::good) {
                try {
                    auto snapshot =
                        mapped::inspect_root<Mapping>(lookup.opened->file, *lookup.metadata);
                    auto members = WorkingMembers::complete;
                    for (const auto &segment : database.segments(unit)) {
                        if (segment.header.coordinates.working_set() == set &&
                            (segment.metadata.check != catalog::KindCheck::good ||
                             detail::incompatible_working_file(segment))) {
                            members = WorkingMembers::damaged;
                        }
                    }
                    // A validated active control is published only after the
                    // provider's candidate barrier and predecessor protocol.
                    // Prepared observations are still unavailable; resuming
                    // them must repeat the explicit native barriers below.
                    observation = gyldan::shared::observation(snapshot, members, current_boot,
                                                              MappedEvidence::validated_durable);
                    snapshots.push_back(std::move(snapshot));
                } catch (const mapped::DatabaseRefused &error) {
                    if (error.reason() == mapped::Refusal::unsupported_format) {
                        throw DatabaseRefused(Refusal::unsupported_format, unit, item.header.file);
                    }
                    observation.control = WorkingRoot::damaged;
                }
            }
            observed.push_back(std::move(observation));
        }
        for (const auto set : present) {
            if (controls.contains(set)) {
                continue;
            }
            observed.push_back({.database = database_,
                                .unit = unit,
                                .set = set,
                                .root = {},
                                .control = WorkingRoot::missing,
                                .incarnation = {},
                                .predecessor = {},
                                .head = {},
                                .final = {},
                                .successor = {}});
        }
        validate_mapped_lineage(snapshots, database_, unit);
        for (const auto &snapshot : snapshots) {
            if (snapshot.standing() == mapped::Standing::replaced) {
                incompatible.erase(snapshot.identity().set);
            }
        }
        if (!incompatible.empty() && access == Access::read_only) {
            throw DatabaseRefused(Refusal::unsupported_format, unit);
        }
        auto choice = select_working_set(std::span<const NativeWorkingSetObservation>(observed),
                                         database_, unit, access);
        if (!incompatible.empty()) {
            choice.action = WorkingAction::rebuild;
            choice.need = WorkingNeed::incompatible_format;
        }
        return {std::move(selection), std::move(snapshots), std::move(observed), std::move(choice)};
    }

    UnitAdmission current(UnitId unit, Access access = Access::read_write) const {
        auto inspected = inspect(unit, access);
        return assemble_unit_admission(inspected.selection, inspected.selected(), inspected.choice,
                                       boot_.current());
    }
};
} // namespace gyldan::shared
