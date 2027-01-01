#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <utility>
#include <gyldan/base/bytes.h>
#include <gyldan/core/records.h>

namespace gyldan::shared::candidate {

// Isolated logical section. No physical framing or format identifier.
// The envelope reader must bound the bitmap before allocating or borrowing it.
inline constexpr std::size_t decision_page_bytes = 4096;
using DecisionCount = core::Ordinal<struct DecisionCountTag>;
using DecisionRangeCount = core::Ordinal<struct DecisionRangeCountTag>;

struct DecisionRange {
    core::OperationNumber first;
    DecisionCount count;
    base::ByteView packed;
};

struct DecisionTotals {
    DecisionCount operations;
    DecisionRangeCount ranges;

    friend bool operator==(const DecisionTotals &, const DecisionTotals &) = default;
};

enum class DecisionSummary { empty, all_dropped, effective };

namespace decision_detail {

using core::NumericCodec;
constexpr auto maximum = std::numeric_limits<std::uint64_t>::max();
constexpr auto page_bits = decision_page_bytes * 8;

inline void require(bool valid) {
    if (!valid) {
        throw base::Damaged(base::Damage::inconsistent, "decision stream");
    }
}

inline void consecutive(DecisionCount prior, core::OperationNumber next) {
    const auto count = NumericCodec::to_external(prior);
    require(count < maximum && NumericCodec::to_external(next) == count + 1);
}

inline DecisionCount last(core::OperationNumber first, DecisionCount count) {
    const auto start = NumericCodec::to_external(first);
    const auto length = NumericCodec::to_external(count);
    require(start != 0 && length != 0 && length <= page_bits && length - 1 <= maximum - start);
    return NumericCodec::from_external<DecisionCount>(start + (length - 1));
}

inline constexpr DecisionTotals empty{NumericCodec::from_external<DecisionCount>(0),
                                      NumericCodec::from_external<DecisionRangeCount>(0)};

} // namespace decision_detail

// emit consumes the borrowed range synchronously. Any failure closes this
// encoder. Abandon the attempt even if earlier ranges have been staged.
class DecisionPacker {
    std::array<std::uint8_t, decision_page_bytes> buffer_{};
    DecisionTotals totals_ = decision_detail::empty;
    core::OperationNumber first_ = core::OperationNumber::first();
    std::size_t size_ = 0;
    bool open_ = true;

    template <class Emit> void flush(Emit &emit) {
        if (size_ != 0) {
            totals_.ranges = totals_.ranges.next();
            emit(DecisionRange{first_, core::NumericCodec::from_external<DecisionCount>(size_),
                               base::ByteView(buffer_).first((size_ + 7) / 8)});
            size_ = 0;
        }
    }

  public:
    template <class Emit> void append(core::ReplayDecision decision, Emit &&emit) {
        decision_detail::require(open_);
        open_ = false;
        decision_detail::consecutive(totals_.operations, decision.operation);
        decision_detail::require(decision.effect == core::ReplayEffect::effective ||
                                 decision.effect == core::ReplayEffect::dropped);
        if (size_ == 0) {
            first_ = decision.operation;
        }
        auto &byte = buffer_[size_ / 8];
        if (size_ % 8 == 0) {
            byte = 0;
        }
        if (decision.effect == core::ReplayEffect::effective) {
            byte |= static_cast<std::uint8_t>(1U << (size_ % 8));
        }
        totals_.operations = totals_.operations.next();
        ++size_;
        if (size_ == decision_detail::page_bits) {
            flush(emit);
        }
        open_ = true;
    }

    template <class Emit> [[nodiscard]] DecisionTotals finish(Emit &&emit) {
        decision_detail::require(open_);
        open_ = false;
        flush(emit);
        return totals_;
    }
};

// One validator per attempt. Visits are provisional until the terminal and
// the other sections validate. Never publish directly from a visit. The
// caller checks lifecycle and change-number rules against the summary.
class DecisionValidator {
    enum class Phase { operations, decisions, closed };
    Phase phase_ = Phase::operations;
    DecisionTotals observed_ = decision_detail::empty;
    DecisionCount covered_ = decision_detail::empty.operations;
    DecisionSummary summary_ = DecisionSummary::empty;

  public:
    void operation(core::OperationNumber number) {
        const auto previous = std::exchange(phase_, Phase::closed);
        decision_detail::require(previous == Phase::operations);
        decision_detail::consecutive(observed_.operations, number);
        observed_.operations = observed_.operations.next();
        phase_ = Phase::operations;
    }

    template <class Visit> void range(DecisionRange page, Visit &&visit) {
        const auto previous = std::exchange(phase_, Phase::closed);
        decision_detail::require(previous != Phase::closed);
        const auto end = decision_detail::last(page.first, page.count);
        decision_detail::consecutive(covered_, page.first);
        decision_detail::require(end <= observed_.operations);
        const auto count = core::NumericCodec::to_external(page.count);
        decision_detail::require(page.packed.size() == (count + 7) / 8);
        if (count % 8 != 0 && (page.packed.back() >> (count % 8)) != 0) {
            throw base::Damaged(base::Damage::not_canonical, "decision spare bits");
        }
        // Nonempty disjoint ranges cannot outnumber the observed operations.
        observed_.ranges = observed_.ranges.next();
        if (summary_ == DecisionSummary::empty) {
            summary_ = DecisionSummary::all_dropped;
        }
        auto number = page.first;
        for (std::size_t i = 0; i < count; ++i) {
            const bool effective = (page.packed[i / 8] & (1U << (i % 8))) != 0;
            if (effective) {
                summary_ = DecisionSummary::effective;
            }
            visit(core::ReplayDecision{number, effective ? core::ReplayEffect::effective
                                                         : core::ReplayEffect::dropped});
            if (i + 1 != count) {
                number = number.next();
            }
        }
        covered_ = end;
        phase_ = Phase::decisions;
    }

    [[nodiscard]] DecisionSummary finish(DecisionTotals terminal) {
        const auto previous = std::exchange(phase_, Phase::closed);
        decision_detail::require(previous != Phase::closed && observed_ == terminal &&
                                 covered_ == observed_.operations);
        return summary_;
    }
};

} // namespace gyldan::shared::candidate
