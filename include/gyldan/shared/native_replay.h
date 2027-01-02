// Native framing and positions belong to Journal; logical documents and replay
// semantics belong to Core/Engine. This adapter owns only their typed boundary.
#pragma once
#include <algorithm>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>
#include <gyldan/core/recorded_unit.h>
#include <gyldan/engine/replay.h>
#include <gyldan/journal/reader.h>
#include <gyldan/shared/journal_adapter.h>
#include <gyldan/shared/replay_directory.h>
#include <gyldan/shared/structural_index.h>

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

inline std::string decode_budget_name(const core::DecodeBudgetExceeded &error) {
    const auto limit = std::to_string(error.limit());
    switch (error.budget()) {
    case core::DecodeBudget::items:
        return limit + "-item decode limit";
    case core::DecodeBudget::record_bytes:
        return limit + "-byte logical document limit";
    case core::DecodeBudget::string_bytes:
        return limit + "-byte string limit";
    case core::DecodeBudget::depth:
        return limit + "-level nesting limit";
    }
    return "logical decode limit";
}

inline std::string_view decode_budget_option(core::DecodeBudget budget) {
    switch (budget) {
    case core::DecodeBudget::items:
        return "max-decode-items";
    case core::DecodeBudget::record_bytes:
        return "max-decode-record-bytes";
    case core::DecodeBudget::string_bytes:
        return "max-decode-string-bytes";
    case core::DecodeBudget::depth:
        return {};
    }
    return {};
}

inline std::string decode_budget_recovery_advice(core::DecodeBudget budget) {
    const auto option = decode_budget_option(budget);
    if (option.empty()) {
        return "The journal format supports up to 32 nesting levels.";
    }
    std::string keyword(option);
    std::replace(keyword.begin(), keyword.end(), '-', '_');
    return "Retry with --" + std::string(option) + " N or Catalog.open(" + keyword + "=N).";
}

class JournalDecodeRefused : public DatabaseRefused {
    core::DecodeBudgetExceeded budget_;
    bool commit_;
    core::Uuid transaction_;
    std::string message_;

  public:
    JournalDecodeRefused(const core::DecodeBudgetExceeded &budget, bool commit, UnitId unit,
                         core::Uuid transaction, std::optional<JournalPosition> position = {})
        : DatabaseRefused(Refusal::journal_decode_limit, unit, {}, position), budget_(budget),
          commit_(commit), transaction_(transaction),
          message_("A journal " + std::string(commit ? "commit" : "record") + " exceeds the " +
                   decode_budget_name(budget_) + " in handle " + unit.uuid().text() +
                   ", transaction " + transaction_.text() + ". " +
                   decode_budget_recovery_advice(budget_.budget())) {}

    const core::DecodeBudgetExceeded &budget() const noexcept {
        return budget_;
    }

    bool in_commit() const noexcept {
        return commit_;
    }

    core::Uuid transaction() const noexcept {
        return transaction_;
    }

    const char *what() const noexcept override {
        return message_.c_str();
    }
};

struct JournalDocuments {
    std::vector<core::Record> records;
    core::CommitBody commit;
};

// Records own the bytes they borrow after the native transaction expires.
inline JournalDocuments decode_journal_documents(const journal::CommittedTransaction &transaction,
                                                 UnitId owner, const core::DecodeLimits &limits) {
    bool decoding_commit = false;
    try {
        std::vector<core::Record> records;
        records.reserve(transaction.records.size());
        for (const auto &bytes : transaction.records) {
            records.push_back(core::Record::decode(bytes, limits));
        }
        decoding_commit = true;
        return {std::move(records), core::CommitBody::decode(transaction.commit_body, limits)};
    } catch (const core::DecodeBudgetExceeded &error) {
        throw JournalDecodeRefused(error, decoding_commit, owner, transaction.id.uuid(),
                                   transaction.end);
    }
}

inline void require_journal_owner(const core::Record &opening, UnitId journal_owner,
                                  const JournalPosition &end) {
    const auto &first = opening.wire();
    core::Uuid owner;
    switch (first.kind) {
    case core::RecordKind::Root: {
        owner = core::RecordFields::uuid(first.root->handle);
        break;
    }
    case core::RecordKind::Child: {
        // The parent journal owns child-creation's attempt and prior mark.
        owner = core::RecordFields::uuid(first.child->links.front().parent);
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
        throw DatabaseRefused(Refusal::journal_mismatch, journal_owner, {}, end);
    }
}

using NativeReplayEffects = engine::ReplayEffects<NativeReplayTraits>;

template <class Records>
NativeReplayEffects decode_effects(const journal::CommitSummary &transaction,
                                   const Records &records, UnitId owner,
                                   JournalPublication before, const core::DecodeLimits &limits,
                                   const detail::ReplayPaging &paging = {}) {
    bool decoding_commit = true;
    try {
        auto body = core::decode_commit(transaction.commit_body, limits);
        decoding_commit = false;
        auto at = base::ByteOffset::zero();
        std::optional<NativeReplayEffects::Backing> backing;
        std::shared_ptr<detail::NativeDirectory> directory;
        if constexpr (requires { records.index(); }) {
            if (!body.wire().decisions.empty()) {
                const auto index = records.index();
                using Window = typename std::remove_reference_t<decltype(*index)>::Window;
                if (paging) {
                    directory = paging();
                    directory->load = [index, limits, window = Window{}](
                                          base::ByteOffset offset, std::uint32_t size) mutable {
                        return core::decode_record(index->read_at(offset, size, window), limits);
                    };
                } else {
                    backing.emplace(NativeReplayEffects::Backing{
                        [index, &at](const core::Record &record) { index->keep(at, record.encoded()); },
                        [index, limits, window = Window{}](std::size_t ordinal) mutable {
                            return core::decode_record(index->read(ordinal, window), limits);
                        }});
                }
            }
        }
        const auto source = [&](auto next) {
            bool first = true;
            records.located([&](base::ByteView bytes, base::ByteOffset position) {
                const auto record = core::decode_record(bytes, limits);
                if (first) {
                    require_journal_owner(record, owner, transaction.end);
                    first = false;
                }
                at = position;
                if (directory) {
                    directory->at = position;
                }
                next(record);
            });
        };
        return NativeReplayEffects::read(owner.uuid(), transaction.id.uuid(), std::move(before),
                                         std::move(body), source, std::move(backing), directory);
    } catch (const core::DecodeBudgetExceeded &error) {
        throw JournalDecodeRefused(error, decoding_commit, owner, transaction.id.uuid(),
                                   transaction.end);
    } catch (const base::Damaged &) {
        throw DatabaseRefused(Refusal::journal_invalid, owner, {}, transaction.end);
    } catch (const core::ValueError &) {
        throw DatabaseRefused(Refusal::journal_invalid, owner, {}, transaction.end);
    }
}

inline NativeChangeRecords decode_change(const journal::CommittedTransaction &transaction,
                                         UnitId journal_owner, JournalPublication before,
                                         const core::DecodeLimits &limits = {}) {
    try {
        auto documents = decode_journal_documents(transaction, journal_owner, limits);
        NativeChangeRecords change{journal_owner.uuid(), transaction.id.uuid(), std::move(before),
                                   std::move(documents.records), std::move(documents.commit)};
        if (change.records.empty()) {
            throw base::Damaged(base::Damage::missing);
        }
        require_journal_owner(change.records.front(), journal_owner, transaction.end);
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
    std::shared_ptr<const detail::StructuralIndex> structural_;
    bool main_ = false;
    detail::ReplayPaging paging_;
    core::DecodeLimits limits_;

    NativeReplayStream(Reader reader, UnitId owner, JournalPublication initial,
                       core::DecodeLimits limits)
        : reader_(std::move(reader)), owner_(owner), initial_(std::move(initial)),
          limits_(std::move(limits)) {}

  public:
    static NativeReplayStream open(File file, UnitId owner,
                                   std::optional<JournalPublication> start = {},
                                   const core::DecodeLimits &limits = {},
                                   journal::PendingLimits pending_limits = {},
                                   std::shared_ptr<const detail::StructuralIndex> structural = {},
                                   bool main = false, detail::ReplayPaging paging = {}) {
        auto reader = start ? Reader::open_from(std::move(file), start->before, pending_limits)
                            : Reader::open(std::move(file), pending_limits);
        constexpr auto encoding = core::NumericCodec::to_external(core::record_encoding_version);
        static_assert(encoding <= std::numeric_limits<std::uint32_t>::max());
        const auto expected = journal::RecordEncoding::of(static_cast<std::uint32_t>(encoding));
        if (reader.header().records != expected) {
            throw DatabaseRefused(Refusal::unsupported_format, owner);
        }
        auto initial =
            start ? *start : JournalPublication{reader.beginning_position(), std::nullopt};
        reader.verify_position(initial.before, initial.previous);
        NativeReplayStream result(std::move(reader), owner, std::move(initial), limits);
        result.structural_ = std::move(structural);
        result.main_ = main;
        result.paging_ = std::move(paging);
        return result;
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
            // Control transactions advance the physical mark only. Their
            // evidence has already been loaded from protected Main.
            if (structural_ && main_ && transaction.records.empty()) {
                structural_->require_control(transaction.commit_body);
                before = JournalPublication{transaction.end, transaction.id};
                return;
            }
            auto change = decode_change(transaction, owner_, before, limits_);
            if (structural_) {
                const auto &first = change.records.front();
                const auto kind = first.wire().kind;
                if (kind == core::RecordKind::Child || kind == core::RecordKind::Merge) {
                    structural_->require_adoptable(detail::StructuralIntent::from(
                        owner_.uuid(), transaction.id.uuid(), first));
                }
            }
            std::invoke(visit, std::move(change), transaction.end);
            before = JournalPublication{transaction.end, transaction.id};
        };
    }

  public:
    template <class Visit> journal::JournalEnded effects(Visit &&visit, bool prefix) {
        auto before = initial_;
        const auto scan = [&](const journal::CommitSummary &tx, const auto &records) {
            if (structural_ && main_ && !tx.has_records) {
                structural_->require_control(tx.commit_body);
            } else {
                auto change = decode_effects(tx, records, owner_, before, limits_, paging_);
                const auto &first = change.opening();
                const auto kind = first.wire().kind;
                if (structural_ && (kind == core::RecordKind::Child ||
                                    kind == core::RecordKind::Merge)) {
                    structural_->require_adoptable(detail::StructuralIntent::from(
                        owner_.uuid(), tx.id.uuid(), first));
                }
                std::invoke(visit, std::move(change), tx.end);
            }
            before = {tx.end, tx.id};
        };
        return prefix ? reader_.for_each_record_stream_prefix(scan)
                      : reader_.for_each_record_stream(scan);
    }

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
