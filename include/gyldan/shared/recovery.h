// Per-unit recovery orchestration. Journal owns its bytes and saved positions;
// Engine owns decoded model application; this layer chooses safe boundaries.
#pragma once
#include <concepts>
#include <exception>
#include <limits>
#include <optional>
#include <type_traits>
#include <utility>
#include <gyldan/journal/reader.h>

namespace gyldan::shared {

struct RecoveryAnchor {
    journal::JournalPosition before;
    std::optional<journal::TransactionId> previous;
    journal::TransactionId own;
    friend bool operator==(const RecoveryAnchor &, const RecoveryAnchor &) = default;
};

enum class RecoveryFault { journal_mismatch, unprepared_tail, missing_dependencies };

class RecoveryRefused : public std::runtime_error {
  public:
    explicit RecoveryRefused(RecoveryFault fault,
                             std::optional<journal::JournalPosition> position = {})
        : std::runtime_error("unit recovery refused"), fault_(fault),
          position_(std::move(position)) {}

    RecoveryFault fault() const noexcept {
        return fault_;
    }

    const std::optional<journal::JournalPosition> &position() const noexcept {
        return position_;
    }

  private:
    RecoveryFault fault_;
    std::optional<journal::JournalPosition> position_;
};

class AppliedChanges : public base::TypedNumber<AppliedChanges, std::uint64_t> {
    friend struct base::NumberAccess;

    explicit constexpr AppliedChanges(std::uint64_t value) noexcept : TypedNumber(value) {}

    static constexpr AppliedChanges from_representation(std::uint64_t value) noexcept {
        return AppliedChanges(value);
    }

  public:
    static constexpr AppliedChanges none() noexcept {
        return AppliedChanges(0);
    }

    AppliedChanges next() const {
        if (this->raw() == std::numeric_limits<std::uint64_t>::max()) {
            throw base::InvalidArgument(base::ArgumentFault::result_does_not_fit);
        }
        return AppliedChanges(this->raw() + 1);
    }
};

enum class RecoveryDisposition { as_found, brought_up_to_date };

struct RecoveryResult {
    RecoveryDisposition disposition;
    AppliedChanges applied;
    std::optional<RecoveryAnchor> anchor;
};

// A mapped provider can publish successfully and then fail while constructing
// its return snapshot. Retain the native committed identity in that case; do
// not invoke candidate rollback or continue replaying through an uncertain view.
class PublishedRecoveryFailure : public std::runtime_error {
  public:
    PublishedRecoveryFailure(RecoveryAnchor anchor, std::exception_ptr cause)
        : std::runtime_error("recovery publication succeeded before its return path failed"),
          anchor_(std::move(anchor)), cause_(std::move(cause)) {}

    const RecoveryAnchor &anchor() const noexcept {
        return anchor_;
    }

    std::exception_ptr cause() const noexcept {
        return cause_;
    }

  private:
    RecoveryAnchor anchor_;
    std::exception_ptr cause_;
};

namespace recovery_detail {

// This range borrows the captured journal only for the duration of visit.
// Native receivers finish validation before preparing an Engine candidate.
template <class Records> struct StreamedTransaction : journal::CommitSummary {
    const Records &records;
};

template <class Receiver, class Reader, class Visit>
auto scan(Reader &reader, Visit &&visit) {
    if constexpr (requires { typename Receiver::StreamRecords; }) {
        return reader.for_each_record_stream(
            [&](journal::CommitSummary summary, const auto &records) {
                visit(StreamedTransaction<std::remove_cvref_t<decltype(records)>>{
                    std::move(summary), records});
            });
    } else {
        return reader.for_each_committed(std::forward<Visit>(visit));
    }
}

template <class Source> void verify_latest_successor(Source &source, const RecoveryAnchor &anchor) {
    if (!source.latest_commit_follows(anchor.before, anchor.previous, anchor.own)) {
        throw RecoveryRefused(RecoveryFault::journal_mismatch, anchor.before);
    }
}

inline void require_clean(const journal::JournalEnded &ended) {
    if (ended.end == journal::JournalEnd::damaged) {
        throw journal::JournalDamaged(ended.found, ended.good_end);
    }
    if (ended.end != journal::JournalEnd::clean) {
        throw RecoveryRefused(RecoveryFault::unprepared_tail, ended.good_end);
    }
}
} // namespace recovery_detail

// Source (borrowed for this operation):
//   prepare()                         validate/repair the journal under authority
//   verify_boundary(position, id?)    Journal-owned verification of the saved
//                                    preceding commit, or its initial boundary
//   latest_commit_follows(position, id?, id) -> bool; verify boundary and
//                                    prove its next commit is the durable tail
//   latest_transaction() -> optional<journal::TransactionId>
//   beginning_position() -> journal::JournalPosition
//   capture(optional<position>) -> an owned JournalReader-like fixed-end value
//   make_durable()                    barrier for every byte about to be applied
//
// Receiver (one independently written unit):
//   verify_initial()                  validate empty/adopted-child provenance
//   verify_current(anchor)            no mutation; trust/identity checks
//   verify_represented(transaction)   verify the state's own journal transaction
//   validate_dependencies(transaction) validate all ancestor dependencies
//   preflight(transaction)            immutable record/number checks, no apply
//   prepare(transaction, anchor) -> candidate
//   apply(candidate, transaction)
//   publish(candidate)
//   published(candidate) noexcept -> bool
//   abort(candidate) noexcept
//
// The source must remain under writer authority: both scans use the SAME
// captured end. The first pass validates all dependencies before applying
// anything to this unit. Logical apply refusal may retain a prior successfully
// applied prefix (SHR-81). No whole-history record vector is constructed.
template <class Source, class Receiver>
RecoveryResult catch_up(Source &source, const std::optional<RecoveryAnchor> &represented,
                        Receiver &receiver) {
    source.prepare();
    if (represented) {
        if (source.latest_transaction() == represented->own) {
            recovery_detail::verify_latest_successor(source, *represented);
            receiver.verify_current(*represented);
            return {RecoveryDisposition::as_found, AppliedChanges::none(), represented};
        }
        source.verify_boundary(represented->before, represented->previous);
    } else {
        receiver.verify_initial();
        if (!source.latest_transaction()) {
            return {RecoveryDisposition::as_found, AppliedChanges::none(), {}};
        }
    }

    auto reader = source.capture(represented ? std::optional(represented->before) : std::nullopt);
    bool found_represented = !represented;
    std::optional<journal::JournalPosition> represented_end;
    const auto validated =
        recovery_detail::scan<Receiver>(reader, [&](const auto &transaction) {
            if (!found_represented) {
                if (transaction.id != represented->own) {
                    throw RecoveryRefused(RecoveryFault::journal_mismatch, represented->before);
                }
                receiver.verify_represented(transaction);
                receiver.validate_dependencies(transaction);
                represented_end = transaction.end;
                found_represented = true;
                return;
            }
            if constexpr (requires { receiver.control(transaction); }) {
                if (receiver.control(transaction)) {
                    return;
                }
            }
            receiver.validate_dependencies(transaction);
            receiver.preflight(transaction);
        });
    recovery_detail::require_clean(validated);
    if (!found_represented) {
        throw RecoveryRefused(RecoveryFault::journal_mismatch, represented->before);
    }

    // A readable frame is not proof that its data reached the device. This
    // barrier is deliberately after validation and before any receiver apply.
    source.make_durable();
    auto before = represented ? *represented_end : source.beginning_position();
    std::optional<journal::TransactionId> previous =
        represented ? std::optional(represented->own) : std::nullopt;
    std::optional<RecoveryAnchor> final_anchor = represented;
    auto applied = AppliedChanges::none();
    bool skip_represented = represented.has_value();
    const auto ended =
        recovery_detail::scan<Receiver>(reader, [&](const auto &transaction) {
            if (skip_represented) {
                if (transaction.id != represented->own || transaction.end != *represented_end) {
                    throw RecoveryRefused(RecoveryFault::journal_mismatch, represented->before);
                }
                skip_represented = false;
                return;
            }
            if constexpr (requires { receiver.control(transaction); }) {
                if (receiver.control(transaction)) {
                    before = transaction.end;
                    previous = transaction.id;
                    return;
                }
            }
            RecoveryAnchor anchor{before, previous, transaction.id};
            auto candidate = receiver.prepare(transaction, anchor);
            static_assert(noexcept(receiver.abort(candidate)));
            static_assert(noexcept(receiver.published(candidate)));
            try {
                receiver.apply(candidate, transaction);
                receiver.publish(candidate);
            } catch (...) {
                if (receiver.published(candidate)) {
                    throw PublishedRecoveryFailure(std::move(anchor), std::current_exception());
                }
                receiver.abort(candidate);
                throw;
            }
            if (!receiver.published(candidate)) {
                receiver.abort(candidate);
                throw RecoveryRefused(RecoveryFault::journal_mismatch, transaction.end);
            }
            final_anchor = std::move(anchor);
            applied = applied.next();
            before = transaction.end;
            previous = transaction.id;
        });
    recovery_detail::require_clean(ended);
    return {applied == AppliedChanges::none() ? RecoveryDisposition::as_found
                                              : RecoveryDisposition::brought_up_to_date,
            applied, std::move(final_anchor)};
}

} // namespace gyldan::shared
