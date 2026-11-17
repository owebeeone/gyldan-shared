// Native framing and positions belong to Journal; logical documents and replay
// semantics belong to Core/Engine. This adapter owns only their typed boundary.
#pragma once
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <utility>
#include <vector>
#include <gyldan/core/recorded_unit.h>
#include <gyldan/engine/replay.h>
#include <gyldan/journal/reader.h>
#include <gyldan/shared/journal_adapter.h>

namespace gyldan::shared {
struct NativeReplayTraits : engine::CoreJournalTraits {
    using mark_type = JournalPublication;
};

using NativeChangeRecords = engine::BasicChangeRecords<NativeReplayTraits>;

// Passed to Engine's BasicReplayReceiver. No ordinal conversion, offset
// arithmetic or independently updated side file stands in for this mark.
struct NativeMarkEncoding {
    base::Bytes operator()(const JournalPublication &mark) const {
        return mark.encode();
    }
};

// Bounded by Core's explicit per-document DecodeLimits. Records own the bytes
// they borrow from generated wire fields after the native transaction expires.
inline NativeChangeRecords decode_change(const journal::CommittedTransaction &transaction,
                                         UnitId journal_owner, JournalPublication before,
                                         const core::DecodeLimits &limits = {}) {
    try {
        std::vector<core::Record> records;
        records.reserve(transaction.records.size());
        for (const auto &bytes : transaction.records) {
            records.push_back(core::Record::decode(bytes, limits));
        }
        NativeChangeRecords change{journal_owner.uuid(), transaction.id.uuid(), std::move(before),
                                   std::move(records),
                                   core::CommitBody::decode(transaction.commit_body, limits)};
        if (change.records.empty()) {
            throw base::Damaged(base::Damage::missing);
        }
        const auto &first = change.records.front().wire();
        core::Uuid owner;
        switch (first.kind) {
        case core::RecordKind::Root: {
            owner = core::RecordFields::uuid(first.root->handle);
            break;
        }
        case core::RecordKind::Child: {
            // The parent journal owns child-creation's attempt and prior mark.
            owner = core::RecordFields::uuid(first.child->parents.front());
            break;
        }
        case core::RecordKind::Close: {
            owner = core::RecordFields::uuid(first.close->handle);
            break;
        }
        case core::RecordKind::Begin: {
            owner = core::RecordFields::uuid(first.begin->handle);
            break;
        }
        case core::RecordKind::Merge: {
            owner = core::RecordFields::uuid(first.merge->destination);
            break;
        }
        default: {
            throw base::Damaged(base::Damage::invalid_value);
        }
        }
        if (owner != journal_owner.uuid()) {
            throw DatabaseRefused(Refusal::journal_mismatch, journal_owner, {}, transaction.end);
        }
        // Public Engine validation reuses Core's complete RecordedUnit and
        // determines the authoritative effect plan; this adapter invents none.
        static_cast<void>(engine::validate_change(change));
        return change;
    } catch (const base::Damaged &) {
        throw DatabaseRefused(Refusal::journal_invalid, journal_owner, {}, transaction.end);
    } catch (const core::ValueError &) {
        throw DatabaseRefused(Refusal::journal_invalid, journal_owner, {}, transaction.end);
    }
}

// A captured input, not a journal writer/recovery service. The caller verifies
// its Catalog location/common identity and holds the required assembly policy.
// For recovery, validate the entire fixed input and make it durable before
// applying any effect; for_each itself performs neither mutation nor replay.
template <files::File File> class NativeReplayStream {
    using Reader = journal::JournalReader<File>;
    Reader reader_;
    UnitId owner_;
    JournalPublication initial_;
    core::DecodeLimits limits_;

    NativeReplayStream(Reader reader, UnitId owner, JournalPublication initial,
                       core::DecodeLimits limits)
        : reader_(std::move(reader)), owner_(owner), initial_(std::move(initial)),
          limits_(std::move(limits)) {}

  public:
    static NativeReplayStream open(File file, UnitId owner,
                                   std::optional<JournalPublication> start = {},
                                   const core::DecodeLimits &limits = {}) {
        auto reader = start ? Reader::open_from(std::move(file), start->before)
                            : Reader::open(std::move(file));
        constexpr auto encoding = core::NumericCodec::to_external(core::record_encoding_version);
        static_assert(encoding <= std::numeric_limits<std::uint32_t>::max());
        if (reader.header().records !=
            journal::RecordEncoding::of(static_cast<std::uint32_t>(encoding))) {
            throw DatabaseRefused(Refusal::unsupported_format, owner);
        }
        auto initial =
            start ? *start : JournalPublication{reader.beginning_position(), std::nullopt};
        reader.verify_position(initial.before, initial.previous);
        return NativeReplayStream(std::move(reader), owner, std::move(initial), limits);
    }

    const JournalPublication &beginning() const noexcept {
        return initial_;
    }

    const journal::JournalHeader &header() const noexcept {
        return reader_.header();
    }

    journal::Protection protection() const noexcept {
        return reader_.protection();
    }

  private:
    template <class Visit> auto visitor(Visit &visit, JournalPublication &before) {
        return [&](const journal::CommittedTransaction &transaction) {
            auto change = decode_change(transaction, owner_, before, limits_);
            std::invoke(visit, std::move(change), transaction.end);
            before = JournalPublication{transaction.end, transaction.id};
        };
    }

  public:
    // Each pass resets only this small cursor; the native Reader retains the
    // original EOF. A visitor may retain a change because its documents own
    // their bytes. No vector of all changes is accumulated by this stream.
    template <class Visit> journal::JournalEnded for_each(Visit &&visit) {
        auto before = initial_;
        return reader_.for_each_committed(visitor(visit, before),
                                          journal::OutcomeRetention::discard);
    }

    // Historical evidence only. A later protected end/checkpoint is not a
    // prerequisite for proving an earlier complete, checksummed prefix. The
    // caller stops at its required commit; this makes no latest-tail claim.
    template <class Visit> journal::JournalEnded for_each_prefix(Visit &&visit) {
        auto before = initial_;
        return reader_.for_each_committed_prefix(visitor(visit, before));
    }
};
} // namespace gyldan::shared
