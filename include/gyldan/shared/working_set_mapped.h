// Public Mapped-to-Shared observations. Provider-owned heads and replay anchors
// remain opaque values; Catalog owns all physical names and common headers.
#pragma once
#include <span>
#include <gyldan/shared/native_factory.h>
#include <gyldan/shared/recovery.h>
#include <gyldan/shared/working_set.h>

namespace gyldan::shared {

enum class MappedEvidence { unverified, validated_durable };
using NativeWorkingSetObservation = WorkingSetObservation<mapped::Incarnation, mapped::RootHead,
                                                          std::optional<mapped::ReplayAnchor>>;

namespace working_set_mapped_detail {
inline void validate_identity(const mapped::RootSnapshot &snapshot) {
    const auto &common = snapshot.common();
    if (common.kind != catalog::FileKind::root() || common.role != catalog::FileRole::unit_root ||
        !common.coordinates.working_set() || common.coordinates.segment_number()) {
        throw DatabaseRefused(Refusal::lineage_mismatch, common.unit, common.file);
    }
    const auto identity = snapshot.identity();
    const auto same_owner = [&](const mapped::RootIdentity &other) {
        return other.database == identity.database && other.unit == identity.unit &&
               other.file != identity.file && other.set != identity.set;
    };
    const auto &lineage = snapshot.lineage();
    const auto physical_retiring =
        snapshot.physical_recovery() &&
        snapshot.physical_recovery()->phase == mapped::PhysicalRecoveryPhase::retiring;
    if ((lineage.incarnation == mapped::Incarnation::first()) != !lineage.predecessor ||
        (lineage.predecessor && !same_owner(*lineage.predecessor)) ||
        (lineage.successor && (!same_owner(lineage.successor->identity) ||
                               lineage.successor->incarnation != lineage.incarnation.next())) ||
        (lineage.phase == mapped::RootPhase::replaced) != lineage.successor.has_value() ||
        (lineage.phase != mapped::RootPhase::prepared && !lineage.intent) ||
        ((lineage.phase == mapped::RootPhase::replaced) !=
             (snapshot.standing() == mapped::Standing::replaced) &&
         !(physical_retiring && lineage.phase == mapped::RootPhase::active &&
           snapshot.standing() == mapped::Standing::replaced &&
           snapshot.availability() == mapped::Availability::rebuilding)) ||
        (lineage.phase != mapped::RootPhase::active &&
         snapshot.availability() != mapped::Availability::rebuilding)) {
        throw DatabaseRefused(Refusal::lineage_mismatch, identity.unit, identity.file);
    }
}
} // namespace working_set_mapped_detail

// Reading a well-formed snapshot does not itself establish an fsync barrier.
// validated_durable is supplied only after the public provider's durable
// preparation/inspection contract (or explicit caller-held sync) establishes
// the final intent. In particular, readable prepared files are not sufficient.
inline NativeWorkingSetObservation
observation(const mapped::RootSnapshot &snapshot, WorkingMembers members,
            const files::BootIdentity &current_boot,
            MappedEvidence evidence = MappedEvidence::unverified) {
    working_set_mapped_detail::validate_identity(snapshot);
    const auto identity = snapshot.identity();
    const auto &lineage = snapshot.lineage();
    NativeWorkingSetObservation result{identity.database, identity.unit,      identity.set,
                                       identity.file,     WorkingRoot::valid, lineage.incarnation};
    result.predecessor =
        lineage.predecessor ? std::optional(lineage.predecessor->file) : std::nullopt;
    switch (lineage.phase) {
    case mapped::RootPhase::active: {
        result.phase = WorkingPhase::active;
        break;
    }
    case mapped::RootPhase::prepared: {
        result.phase = WorkingPhase::prepared;
        break;
    }
    case mapped::RootPhase::replaced: {
        result.phase = WorkingPhase::replaced;
        break;
    }
    }
    // Mapped writes the final active lineage durably before releasing ready.
    // That exact-head replacement is still a candidate until activation. An
    // existing active root marked rebuilding after later commits has a moving
    // head beyond this intent and remains an unavailable current incarnation.
    if (lineage.phase == mapped::RootPhase::active && lineage.predecessor &&
        snapshot.availability() == mapped::Availability::rebuilding &&
        lineage.intent == snapshot.head() &&
        !(snapshot.physical_recovery() &&
          snapshot.physical_recovery()->phase == mapped::PhysicalRecoveryPhase::retiring)) {
        result.phase = WorkingPhase::prepared;
    }
    result.availability = snapshot.availability();
    result.trust = snapshot.boot_trust(current_boot);
    result.members = members;
    result.head = snapshot.head();
    if (!lineage.predecessor && lineage.phase == mapped::RootPhase::active) {
        result.activation = WorkingActivation::initial;
    }
    if (evidence == MappedEvidence::validated_durable) {
        if (lineage.intent) {
            result.final = WorkingFinal{*lineage.intent, lineage.intent->anchor};
        }
        if (lineage.predecessor && result.phase == WorkingPhase::active && lineage.intent) {
            result.activation = WorkingActivation::validated_replacement;
        }
        if (lineage.successor) {
            result.successor = WorkingSuccessor{
                lineage.successor->identity.file, lineage.successor->incarnation,
                WorkingFinal{lineage.successor->intent, lineage.successor->intent.anchor}};
        }
    }
    return result;
}

// Preserve the full RootIdentity checks that a generic FileId-keyed selection
// cannot express by itself. The working-set UUID is not a root-file UUID.
inline void validate_mapped_lineage(std::span<const mapped::RootSnapshot> snapshots,
                                    DatabaseId database, UnitId unit) {
    for (const auto &snapshot : snapshots) {
        if (snapshot.common().database != database || snapshot.common().unit != unit) {
            continue;
        }
        working_set_mapped_detail::validate_identity(snapshot);
        const auto check = [&](const mapped::RootIdentity &named) {
            for (const auto &other : snapshots) {
                if (other.common().database == database && other.common().unit == unit &&
                    other.common().file == named.file && other.identity() != named) {
                    throw DatabaseRefused(Refusal::lineage_mismatch, unit, named.file);
                }
            }
        };
        if (snapshot.lineage().predecessor) {
            check(*snapshot.lineage().predecessor);
        }
        if (snapshot.lineage().successor) {
            check(snapshot.lineage().successor->identity);
        }
    }
}

inline mapped::ReplayAnchor mapped_replay_anchor(const RecoveryAnchor &anchor) {
    const auto before = anchor.before.encode();
    return mapped::ReplayAnchor::from_bytes(before, anchor.own.uuid(),
                                            anchor.previous ? std::optional(anchor.previous->uuid())
                                                            : std::nullopt);
}

inline RecoveryAnchor recovery_anchor(const mapped::ReplayAnchor &anchor) {
    return {journal::JournalPosition::decode(anchor.before()),
            anchor.previous() ? std::optional(journal::TransactionId::from_uuid(*anchor.previous()))
                              : std::nullopt,
            journal::TransactionId::from_uuid(anchor.own())};
}

// Call before trusting a journal-tail identity fast path. Equal attempt UUIDs
// cannot make a different physical generation or different native position the
// same snapshot. The captured Engine storage generation is supplied explicitly.
inline void verify_mapped_checkpoint(const mapped::RootSnapshot &snapshot,
                                     store::TransactionNumber captured_generation,
                                     const std::optional<RecoveryAnchor> &represented) {
    working_set_mapped_detail::validate_identity(snapshot);
    if (base::NumberAccess::raw(captured_generation) !=
        base::NumberAccess::raw(snapshot.head().generation)) {
        throw DatabaseRefused(Refusal::not_trusted, snapshot.common().unit, snapshot.common().file);
    }
    const auto expected =
        represented ? std::optional(mapped_replay_anchor(*represented)) : std::nullopt;
    if (snapshot.head().anchor != expected) {
        throw DatabaseRefused(Refusal::journal_mismatch, snapshot.common().unit,
                              snapshot.common().file,
                              represented ? std::optional(represented->before) : std::nullopt);
    }
}
enum class MappedJournalState { current, needs_catch_up };

// Source has already been prepared under authority. Journal proves the saved
// boundary and its adjacency to the latest commit. Initial-child
// adoption still needs the receiver's ordinary verify_initial policy.
template <class Source>
MappedJournalState mapped_journal_state(Source &source, const mapped::RootSnapshot &snapshot,
                                        store::TransactionNumber captured_generation,
                                        const std::optional<RecoveryAnchor> &represented) {
    verify_mapped_checkpoint(snapshot, captured_generation, represented);
    if (represented) {
        if (source.latest_transaction() == represented->own) {
            recovery_detail::verify_latest_successor(source, *represented);
            return MappedJournalState::current;
        }
        source.verify_boundary(represented->before, represented->previous);
        return MappedJournalState::needs_catch_up;
    }
    return source.latest_transaction() ? MappedJournalState::needs_catch_up
                                       : MappedJournalState::current;
}

template <files::Folder Folder>
UnitAdmission
assemble_unit_admission(const DiscoverySelection<Folder> &selection,
                        const mapped::RootSnapshot &snapshot, const WorkingSetDecision &chosen,
                        const files::BootIdentity &current_boot, Opened opened = Opened::as_found) {
    working_set_mapped_detail::validate_identity(snapshot);
    const auto identity = snapshot.identity();
    if (chosen.action != WorkingAction::use_current || chosen.need != WorkingNeed::none ||
        chosen.root != identity.file || chosen.set != identity.set ||
        selection.database().database() != identity.database) {
        throw DatabaseRefused(Refusal::not_trusted, identity.unit, identity.file);
    }
    if (snapshot.availability() != mapped::Availability::ready) {
        throw DatabaseRefused(Refusal::rebuilding, identity.unit, identity.file);
    }
    if (snapshot.standing() != mapped::Standing::current) {
        throw DatabaseRefused(Refusal::files_replaced, identity.unit, identity.file);
    }
    if (snapshot.boot_trust(current_boot) != mapped::Trust::trusted) {
        throw DatabaseRefused(Refusal::not_trusted, identity.unit, identity.file);
    }
    auto located = selection.lookup(identity.file);
    if (located.state == catalog::LookupState::changed) {
        throw DatabaseRefused(Refusal::files_replaced, identity.unit, identity.file);
    }
    const auto &root = located.metadata;
    if (located.state != catalog::LookupState::found || !root ||
        root->header != snapshot.common()) {
        throw DatabaseRefused(Refusal::lineage_mismatch, identity.unit, identity.file);
    }
    if (root->metadata.check != catalog::KindCheck::good) {
        throw DatabaseRefused(root->metadata.check == catalog::KindCheck::unsupported
                                  ? Refusal::unsupported_format
                                  : Refusal::not_trusted,
                              identity.unit, identity.file);
    }
    auto chain = selection.journal_chain(identity.unit);
    if (chain.empty() || chain.front().journal.header.parents != snapshot.common().parents) {
        throw DatabaseRefused(Refusal::lineage_mismatch, identity.unit, identity.file);
    }
    const auto member_stem = catalog::stem_of(root->header, root->name);
    const catalog::NamingContext naming{
        member_stem ? *member_stem : selection.naming_stem(),
        {identity.database, identity.unit, snapshot.common().parents}};
    return {snapshot.unit_spec(naming), std::move(chain.front().journal), opened};
}

} // namespace gyldan::shared
