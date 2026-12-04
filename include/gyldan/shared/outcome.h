// Read-only evidence for one attempt in the journal at this opened location.
#pragma once
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <utility>
#include <vector>
#include <gyldan/core/cursor.h>
#include <gyldan/core/recorded_unit.h>
#include <gyldan/journal/reader.h>
#include <gyldan/shared/discovery.h>
#include <gyldan/shared/native_replay.h>

namespace gyldan::shared {
namespace outcome_detail {
inline void require_encoding(const journal::JournalHeader &header, UnitId owner) {
    constexpr auto encoding = core::NumericCodec::to_external(core::record_encoding_version);
    static_assert(encoding <= std::numeric_limits<std::uint32_t>::max());
    if (header.records != journal::RecordEncoding::of(static_cast<std::uint32_t>(encoding))) {
        throw DatabaseRefused(Refusal::unsupported_format, owner);
    }
}

inline std::optional<core::ChangeNumber>
committed_change(const journal::CommittedTransaction &transaction, UnitId owner,
                 const core::DecodeLimits &limits) {
    auto documents = decode_journal_documents(transaction, owner, limits);
    const core::RecordedUnit unit(transaction.id.uuid(), std::move(documents.records),
                                  std::move(documents.commit));
    const auto &first = unit.records().front().wire();
    const auto &body = unit.commit().wire();
    core::Uuid recorded_owner;
    switch (first.kind) {
    case core::RecordKind::Root: {
        recorded_owner = core::RecordFields::uuid(first.root->handle);
        if (core::RecordFields::change(body.after_change) != core::ChangeNumber::before_first()) {
            throw base::Damaged(base::Damage::invalid_value);
        }
        break;
    }
    case core::RecordKind::Child: {
        // Child creation is an unnumbered operation in its parent's journal.
        recorded_owner = core::RecordFields::uuid(first.child->links.front().parent);
        if (core::RecordFields::change(body.after_change) !=
            core::RecordFields::version(first.child->links.front().capture)
                .layers()
                .front()
                .change) {
            throw base::Damaged(base::Damage::invalid_value);
        }
        break;
    }
    case core::RecordKind::Close: {
        recorded_owner = core::RecordFields::uuid(first.close->handle);
        break;
    }
    case core::RecordKind::Begin: {
        recorded_owner = core::RecordFields::uuid(first.begin->handle);
        break;
    }
    case core::RecordKind::Merge: {
        recorded_owner = core::RecordFields::uuid(first.merge->destination);
        break;
    }
    default: {
        throw base::Damaged(base::Damage::invalid_value);
    }
    }
    if (recorded_owner != owner.uuid()) {
        throw DatabaseRefused(Refusal::journal_mismatch, owner);
    }
    if (!body.change) {
        return std::nullopt;
    }
    return core::RecordFields::change(*body.change);
}
} // namespace outcome_detail

// The reader owns its captured end. A suffix reader cannot turn absence into
// noncommit, and a concurrently growing file cannot expand this query's span.
// No writer authority, recovery, replay, retry or global UUID index is used.
template <files::File File>
core::TransactionOutcome resolve_outcome(journal::JournalReader<File> reader, UnitId owner,
                                         journal::TransactionId attempt,
                                         const core::DecodeLimits &limits = {}) {
    outcome_detail::require_encoding(reader.header(), owner);
    bool committed = false;
    std::optional<core::ChangeNumber> change;
    const auto ended =
        reader.for_each_committed([&](const journal::CommittedTransaction &candidate) {
            if (candidate.id != attempt) {
                return;
            }
            if (committed) {
                throw DatabaseRefused(Refusal::journal_invalid, owner, {}, candidate.end);
            }
            try {
                change = outcome_detail::committed_change(candidate, owner, limits);
            } catch (const base::Damaged &) {
                throw DatabaseRefused(Refusal::journal_invalid, owner, {}, candidate.end);
            } catch (const core::ValueError &) {
                throw DatabaseRefused(Refusal::journal_invalid, owner, {}, candidate.end);
            }
            committed = true;
        });
    if (ended.end == journal::JournalEnd::damaged) {
        throw DatabaseRefused(Refusal::journal_damaged, owner, {}, ended.good_end);
    }
    const auto native = reader.outcome_of(attempt);
    if (committed) {
        // A reused UUID with a later abort/unfinished attempt is contradictory
        // evidence, not proof that the earlier commit never happened.
        if (native != journal::Outcome::committed) {
            return core::TransactionOutcome::unknown();
        }
        return core::TransactionOutcome::committed(change);
    }
    if (native == journal::Outcome::aborted && ended.end == journal::JournalEnd::clean &&
        reader.protection() == journal::Protection::trusted) {
        return core::TransactionOutcome::not_committed();
    }
    return core::TransactionOutcome::unknown();
}

// Retains the Catalog observation and physical file identities of one opened
// folder. Matching persisted UUIDs in another copied folder are never queried.
template <files::Folder Folder, files::ProcessSource Process = files::SystemProcess>
class OutcomeResolver {
    DiscoverySelection<Folder> selected_;
    std::shared_ptr<const Process> process_;
    files::ProcessIdentity born_;
    std::shared_ptr<const core::ViewGuard> guard_;
    core::DecodeLimits limits_;
    journal::PendingLimits pending_limits_;

    static files::ProcessIdentity identity(const std::shared_ptr<const Process> &process) {
        if (!process) {
            throw core::StateError(core::StateFault::no_provider);
        }
        return process->current();
    }

  public:
    explicit OutcomeResolver(
        DiscoverySelection<Folder> selected,
        std::shared_ptr<const Process> process = std::make_shared<const Process>(),
        std::shared_ptr<const core::ViewGuard> guard = {},
        core::DecodeLimits limits = {}, journal::PendingLimits pending_limits = {})
        : selected_(std::move(selected)), process_(std::move(process)), born_(identity(process_)),
          guard_(std::move(guard)), limits_(limits), pending_limits_(pending_limits) {}

    core::TransactionOutcome transaction_outcome(const core::Uuid &handle,
                                                 const core::Uuid &transaction) const {
        if (process_->current() != born_) {
            throw core::StateError(core::StateFault::forked_session);
        }
        if (guard_) {
            guard_->check();
        }
        const auto owner = UnitId::from_uuid(handle);
        const auto journals = selected_.journals(owner);
        if (journals.empty()) {
            return core::TransactionOutcome::unknown();
        }
        if (journals.size() != 1) {
            throw DatabaseRefused(Refusal::role_conflict, owner);
        }
        const auto &observed = journals.front();
        auto lookup = selected_.lookup(observed.header.file);
        switch (lookup.state) {
        case catalog::LookupState::unknown_file:
        case catalog::LookupState::missing: {
            return core::TransactionOutcome::unknown();
        }
        case catalog::LookupState::changed: {
            throw DatabaseRefused(Refusal::files_replaced, owner, observed.header.file);
        }
        case catalog::LookupState::conflicted: {
            throw DatabaseRefused(Refusal::role_conflict, owner, observed.header.file);
        }
        case catalog::LookupState::invalid_header: {
            throw DatabaseRefused(Refusal::journal_invalid, owner, observed.header.file);
        }
        case catalog::LookupState::found: {
            break;
        }
        }
        const auto check = lookup.metadata->metadata.check;
        if (check == catalog::KindCheck::unsupported) {
            throw DatabaseRefused(Refusal::unsupported_format, owner, observed.header.file);
        }
        if (check != catalog::KindCheck::good) {
            throw DatabaseRefused(Refusal::journal_invalid, owner, observed.header.file);
        }
        // Catalog opens read-only and verifies the original physical/common
        // identity before the native reader captures its bounded end.
        using Reader = journal::JournalReader<typename Folder::file>;
        auto reader = Reader::open(std::move(lookup.opened->file), pending_limits_);
        return resolve_outcome(std::move(reader), owner,
                               journal::TransactionId::from_uuid(transaction), limits_);
    }
};
} // namespace gyldan::shared
