// Selection policy over validated public Mapped observations. This file owns
// no root codec and does not infer lineage from names, UUIDs or timestamps.
#pragma once
#include <algorithm>
#include <concepts>
#include <iterator>
#include <optional>
#include <span>
#include <vector>
#include <gyldan/mapped/types.h>
#include <gyldan/shared/types.h>

namespace gyldan::shared {

enum class WorkingRoot { valid, missing, damaged, unsupported };
enum class WorkingPhase { active, prepared, replaced };
enum class WorkingMembers { complete, missing, damaged };
enum class WorkingActivation { initial, validated_replacement, unproven };
// Only validated provider evidence, or a recognized durable replacement chain,
// can establish retirement. Common-header ownership alone cannot establish it.
enum class WorkingRetirement { unproven, proved_retired };
enum class WorkingAction { use_current, resume_activation, rebuild };
enum class WorkingNeed {
    none,
    missing_control,
    damaged_control,
    missing_members,
    damaged_members,
    incompatible_format,
    not_trusted,
    rebuilding,
    no_active,
    incomplete_activation
};

template <class Head, class ReplayIdentity> struct WorkingFinal {
    Head head;
    ReplayIdentity replay;
    friend bool operator==(const WorkingFinal &, const WorkingFinal &) = default;
};

template <class Incarnation, class Head, class ReplayIdentity> struct WorkingSuccessor {
    FileId root;
    Incarnation incarnation;
    WorkingFinal<Head, ReplayIdentity> final;
    friend bool operator==(const WorkingSuccessor &, const WorkingSuccessor &) = default;
};

// Filled by an adapter to the public Mapped root reader. "final" is evidence
// that the exact activation head/replay pair is durable; it is not the moving
// current head after ordinary commits. A missing control can carry an expected
// root FileId only when retained, validated metadata actually names that ID.
template <class Incarnation, class Head, class ReplayIdentity> struct WorkingSetObservation {
    DatabaseId database;
    UnitId unit;
    WorkingSetId set;
    std::optional<FileId> root = {};
    WorkingRoot control = WorkingRoot::missing;
    std::optional<Incarnation> incarnation = {};
    std::optional<FileId> predecessor = {};
    WorkingPhase phase = WorkingPhase::prepared;
    mapped::Availability availability = mapped::Availability::rebuilding;
    mapped::Trust trust = mapped::Trust::not_trusted;
    WorkingMembers members = WorkingMembers::missing;
    WorkingActivation activation = WorkingActivation::unproven;
    std::optional<Head> head = {};
    std::optional<WorkingFinal<Head, ReplayIdentity>> final = {};
    std::optional<WorkingSuccessor<Incarnation, Head, ReplayIdentity>> successor = {};
    WorkingRetirement retirement = WorkingRetirement::unproven;
};

struct WorkingSetDecision {
    std::optional<WorkingSetId> set;
    std::optional<FileId> root;
    WorkingAction action;
    WorkingNeed need;
};

template <class Incarnation, class Head, class ReplayIdentity>
    requires std::totally_ordered<Incarnation> && std::equality_comparable<Head> &&
             std::equality_comparable<ReplayIdentity>
WorkingSetDecision select_working_set(
    std::span<const WorkingSetObservation<Incarnation, Head, ReplayIdentity>> observed,
    DatabaseId database, UnitId unit, Access access = Access::read_write) {
    using Observation = WorkingSetObservation<Incarnation, Head, ReplayIdentity>;
    std::vector<const Observation *> sets;
    for (const auto &item : observed) {
        if (item.database == database && item.unit == unit) {
            sets.push_back(&item);
        }
    }
    const auto refuse = [&](Refusal reason) -> void { throw DatabaseRefused(reason, unit); };
    const auto decide = [&](const Observation *item, WorkingAction action, WorkingNeed need) {
        if (access == Access::read_only && action != WorkingAction::use_current) {
            refuse(need == WorkingNeed::rebuilding || need == WorkingNeed::incomplete_activation ||
                           action == WorkingAction::resume_activation
                       ? Refusal::rebuilding
                       : Refusal::not_trusted);
        }
        return WorkingSetDecision{item ? std::optional(item->set) : std::nullopt,
                                  item ? item->root : std::nullopt, action, need};
    };
    const auto find = [&](FileId root) -> const Observation * {
        const auto found =
            std::ranges::find_if(sets, [&](const auto *item) { return item->root == root; });
        return found == sets.end() ? nullptr : *found;
    };
    for (auto at = sets.begin(); at != sets.end(); ++at) {
        const auto &item = **at;
        if (item.control == WorkingRoot::unsupported) {
            refuse(Refusal::unsupported_format);
        }
        for (auto later = std::next(at); later != sets.end(); ++later) {
            if (item.root && item.root == (*later)->root) {
                refuse(Refusal::duplicate_file);
            }
            if (item.set == (*later)->set) {
                refuse(Refusal::role_conflict);
            }
        }
        if (item.control == WorkingRoot::valid && (!item.root || !item.incarnation || !item.head)) {
            refuse(Refusal::lineage_mismatch);
        }
    }
    // Check both predecessor and successor direction before ordering checks, so
    // cycles retain their named diagnosis rather than becoming a bad ordinal.
    for (const auto *item : sets) {
        for (const bool forward : {false, true}) {
            std::vector<const Observation *> walked;
            auto *current = item;
            while (current && current->control == WorkingRoot::valid) {
                if (std::ranges::find(walked, current) != walked.end()) {
                    refuse(Refusal::lineage_cycle);
                }
                walked.push_back(current);
                const auto next =
                    forward ? (current->successor ? std::optional(current->successor->root)
                                                  : std::nullopt)
                            : current->predecessor;
                current = next ? find(*next) : nullptr;
            }
        }
    }
    const auto verify_edge = [&](const Observation &old, const Observation &next) {
        if (!old.root || !old.incarnation || !old.successor || !next.root || !next.incarnation ||
            old.phase != WorkingPhase::replaced || next.predecessor != old.root ||
            old.successor->root != *next.root || old.successor->incarnation != *next.incarnation ||
            !(*next.incarnation > *old.incarnation)) {
            refuse(Refusal::lineage_mismatch);
        }
        if (next.final && old.successor->final != *next.final) {
            refuse(Refusal::journal_mismatch);
        }
    };
    for (const auto *item : sets) {
        if (item->control != WorkingRoot::valid) {
            continue;
        }
        if (item->predecessor) {
            const auto *old = find(*item->predecessor);
            if (old && old->control == WorkingRoot::valid &&
                !(*item->incarnation > *old->incarnation)) {
                refuse(Refusal::lineage_mismatch);
            }
        }
        if (item->successor) {
            if (item->phase != WorkingPhase::replaced ||
                !(item->successor->incarnation > *item->incarnation)) {
                refuse(Refusal::lineage_mismatch);
            }
            const auto *next = find(item->successor->root);
            if (next && next->control == WorkingRoot::valid) {
                verify_edge(*item, *next);
            }
        }
    }
    const Observation *active = nullptr;
    for (const auto *item : sets) {
        if (item->control != WorkingRoot::valid || item->phase != WorkingPhase::active) {
            continue;
        }
        if (active) {
            refuse(Refusal::lineage_mismatch);
        }
        if (item->predecessor) {
            if (item->activation != WorkingActivation::validated_replacement || !item->final) {
                refuse(Refusal::lineage_mismatch);
            }
            const auto *old = find(*item->predecessor);
            // A completed replacement may have cleaned its predecessor. Its
            // validated activation evidence remains sufficient on its own.
            if (old && old->control == WorkingRoot::valid) {
                verify_edge(*old, *item);
            }
        } else if (item->activation != WorkingActivation::initial) {
            refuse(Refusal::lineage_mismatch);
        }
        active = item;
    }
    const auto uncertain = [&]() -> const Observation * {
        for (const auto *item : sets) {
            if (item->control == WorkingRoot::valid ||
                item->retirement == WorkingRetirement::proved_retired) {
                continue;
            }
            if (active && item->root && active->predecessor == item->root &&
                active->activation == WorkingActivation::validated_replacement) {
                continue;
            }
            return item;
        }
        return nullptr;
    };
    if (const auto *damaged = uncertain()) {
        return decide(damaged, WorkingAction::rebuild,
                      damaged->control == WorkingRoot::missing ? WorkingNeed::missing_control
                                                               : WorkingNeed::damaged_control);
    }
    if (active) {
        for (const auto *item : sets) {
            if (item->control != WorkingRoot::valid || item->phase != WorkingPhase::prepared ||
                !item->final || item->retirement == WorkingRetirement::proved_retired) {
                continue;
            }
            const auto *old = item->predecessor ? find(*item->predecessor) : nullptr;
            const bool uncommitted = old && old->control == WorkingRoot::valid &&
                                     (old->phase == WorkingPhase::active ||
                                      (old->successor && old->successor->root != item->root));
            if (!uncommitted) {
                return decide(item, WorkingAction::rebuild, WorkingNeed::incomplete_activation);
            }
        }
        // Every surviving replaced root must lead to this active terminal.
        // A second unresolved replacement chain is not an orphan candidate.
        for (const auto *item : sets) {
            if (item->control != WorkingRoot::valid || item->phase != WorkingPhase::replaced ||
                item->retirement == WorkingRetirement::proved_retired) {
                continue;
            }
            auto *tail = item;
            while (tail && tail != active && tail->successor) {
                tail = find(tail->successor->root);
            }
            if (tail != active) {
                refuse(Refusal::lineage_mismatch);
            }
        }
        if (active->availability != mapped::Availability::ready) {
            return decide(active, WorkingAction::rebuild, WorkingNeed::rebuilding);
        }
        if (active->members != WorkingMembers::complete) {
            return decide(active, WorkingAction::rebuild,
                          active->members == WorkingMembers::missing
                              ? WorkingNeed::missing_members
                              : WorkingNeed::damaged_members);
        }
        if (active->trust != mapped::Trust::trusted) {
            return decide(active, WorkingAction::rebuild, WorkingNeed::not_trusted);
        }
        return decide(active, WorkingAction::use_current, WorkingNeed::none);
    }
    const Observation *resumable = nullptr;
    const Observation *incomplete = nullptr;
    for (const auto *item : sets) {
        if (item->control != WorkingRoot::valid || item->phase != WorkingPhase::replaced ||
            !item->successor) {
            continue;
        }
        auto *terminal = item;
        auto *candidate = find(terminal->successor->root);
        while (candidate && candidate->control == WorkingRoot::valid &&
               candidate->phase == WorkingPhase::replaced && candidate->successor) {
            terminal = candidate;
            candidate = find(terminal->successor->root);
        }
        if (!candidate || candidate->control != WorkingRoot::valid ||
            candidate->phase != WorkingPhase::prepared) {
            incomplete = terminal;
            continue;
        }
        verify_edge(*terminal, *candidate);
        if (!candidate->final) {
            incomplete = candidate;
            continue;
        }
        if (candidate->availability != mapped::Availability::rebuilding ||
            candidate->head != candidate->final->head) {
            refuse(Refusal::journal_mismatch);
        }
        if (candidate->members != WorkingMembers::complete ||
            candidate->trust != mapped::Trust::trusted) {
            incomplete = candidate;
            continue;
        }
        if (resumable && resumable != candidate) {
            refuse(Refusal::lineage_mismatch);
        }
        resumable = candidate;
    }
    if (resumable && incomplete) {
        refuse(Refusal::lineage_mismatch);
    }
    if (resumable) {
        return decide(resumable, WorkingAction::resume_activation, WorkingNeed::rebuilding);
    }
    return decide(incomplete, WorkingAction::rebuild,
                  incomplete ? WorkingNeed::incomplete_activation : WorkingNeed::no_active);
}

} // namespace gyldan::shared
