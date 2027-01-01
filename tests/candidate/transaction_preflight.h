#pragma once

#include <algorithm>
#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <gyldan/core/record_codec.h>

namespace gyldan::shared::candidate {

// Read one document of known length from a validated frame. The reader returns
// a nonempty borrowed window of at most the requested remaining bytes, valid
// until the next call. Empty means EOF. I/O and admission errors must throw.
// A refusal may leave unread bytes. Discard the cursor before retrying.
//
// This matches Core's structural pass only. It does not validate the schema,
// decode values, check frame integrity or authorize publication.
template <class Reader>
    requires requires(Reader &read, base::ByteCount remaining) {
        { read(remaining) } -> std::same_as<base::ByteView>;
    }
[[nodiscard]] core::record_detail::DecodeUsage
transaction_preflight(Reader &read, base::ByteCount length, const core::DecodeLimits &limits = {}) {
    using base::Damage;
    using base::NumberAccess;
    using core::DecodeBudget;
    using core::record_detail::damage;
    using core::record_detail::require_budget;

    auto remaining = NumberAccess::raw(length);
    require_budget(DecodeBudget::record_bytes, remaining, NumberAccess::raw(limits.record_bytes));
    base::ByteView window;
    const auto refill = [&] {
        if (window.empty()) {
            if (remaining == 0) {
                damage(Damage::cut_short);
            }
            window = read(base::ByteCount::bytes(remaining));
            if (window.empty()) {
                damage(Damage::cut_short);
            }
            if (window.size() > remaining) {
                throw base::InvalidArgument(base::ArgumentFault::read_past_end);
            }
        }
    };
    const auto byte = [&] {
        refill();
        const auto result = window.front();
        window = window.subspan(1);
        --remaining;
        return result;
    };
    const auto argument = [&](std::uint8_t info) -> std::uint64_t {
        if (info < 24) {
            return info;
        }
        if (info > 27) {
            damage(Damage::not_canonical);
        }
        const unsigned width = 1U << (info - 24U);
        std::uint64_t value{};
        for (unsigned i = 0; i < width; ++i) {
            value = (value << 8U) | byte();
        }
        const auto minimum = width == 1 ? 24U : std::uint64_t{1} << (width / 2U * 8U);
        if (value < minimum) {
            damage(Damage::not_canonical);
        }
        return value;
    };

    constexpr std::size_t max_depth = 32;
    const auto depth_limit =
        std::min<std::uint64_t>(max_depth, core::NumericCodec::to_external(limits.depth));
    const auto item_limit = core::NumericCodec::to_external(limits.elements);
    core::record_detail::DecodeUsage usage{};
    // At each level keep only the number of outstanding children. Count
    // the single root as a child of level zero. Empty containers still nest.
    std::array<std::uint64_t, max_depth + 1> pending{1};
    std::size_t depth = 0;
    for (;;) {
        if (pending[depth] == 0) {
            if (depth == 0) {
                break;
            }
            --depth;
            continue;
        }
        --pending[depth];
        if (usage.elements == item_limit) {
            throw core::DecodeBudgetExceeded(DecodeBudget::items, item_limit);
        }
        ++usage.elements;
        const auto initial = byte();
        const auto major = initial >> 5U;
        const auto info = static_cast<std::uint8_t>(initial & 31U);
        if (major == 7) {
            if (info != 20 && info != 21 && info != 22) {
                damage(Damage::invalid_value);
            }
            continue;
        }
        const auto count = argument(info);
        if (major == 0 || major == 1) {
            continue;
        }
        if (major == 2) {
            if (count > remaining) {
                damage(Damage::cut_short);
            }
            require_budget(DecodeBudget::string_bytes, count,
                           NumberAccess::raw(limits.string_bytes));
            usage.string_bytes = std::max(usage.string_bytes, count);
            auto left = count;
            while (left != 0) {
                refill();
                const auto step = std::min<std::uint64_t>(left, window.size());
                window = window.subspan(static_cast<std::size_t>(step));
                remaining -= step;
                left -= step;
            }
            continue;
        }
        // Match Core's refusal precedence. Tags consume a nested item without
        // the early minimum-byte and item checks used for arrays and maps.
        if (major != 4 && major != 5 && !(major == 6 && (count == 2 || count == 3))) {
            damage(Damage::unknown_kind);
        }
        ++depth;
        require_budget(DecodeBudget::depth, depth, depth_limit);
        usage.depth = std::max<std::uint64_t>(usage.depth, depth);
        if (major == 6) {
            pending[depth] = 1;
            continue;
        }
        if (major == 5 && count > 10) {
            damage(Damage::invalid_value);
        }
        const auto per_entry = major == 5 ? 2U : 1U;
        if (count > remaining / per_entry) {
            damage(Damage::cut_short);
        }
        if (count > (item_limit - usage.elements) / per_entry) {
            throw core::DecodeBudgetExceeded(DecodeBudget::items, item_limit);
        }
        pending[depth] = count * per_entry;
    }
    if (remaining != 0) {
        damage(Damage::trailing_bytes);
    }
    return usage;
}

} // namespace gyldan::shared::candidate
