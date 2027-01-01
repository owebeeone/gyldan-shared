#include "transaction_preflight.h"
#include <gyldan/core/records.h>
#include <algorithm>
#include <array>
#include <cstdio>
#include <optional>
#include <stdexcept>

namespace {

using namespace gyldan;
using shared::candidate::transaction_preflight;

struct Result {
    std::optional<base::Damage> damage;
    std::optional<core::DecodeBudget> budget;
    std::uint64_t limit;
    std::uint64_t items;
    std::uint64_t longest;
    std::uint64_t depth;

    friend bool operator==(const Result &, const Result &) = default;
};

template <class Run> Result observe(Run run) {
    try {
        const auto usage = run();
        return {{}, {}, 0, usage.elements, usage.string_bytes, usage.depth};
    } catch (const core::DecodeBudgetExceeded &error) {
        return {error.reason(), error.budget(), error.limit(), 0, 0, 0};
    } catch (const base::Damaged &error) {
        return {error.reason(), {}, 0, 0, 0, 0};
    }
}

void compare(base::ByteView bytes, const core::DecodeLimits &limits = {}) {
    const auto expected =
        observe([&] { return core::record_detail::Preflight(bytes, limits).run(); });
    for (auto width : {1U, 2U, 3U, 7U, 9U, 23U}) {
        auto rest = bytes;
        std::array<std::uint8_t, 23> buffer{};
        auto read = [&](base::ByteCount remaining) -> base::ByteView {
            if (remaining != base::ByteCount::bytes(rest.size()) || rest.empty()) {
                throw std::runtime_error("incorrect window request");
            }
            const auto size = std::min<std::size_t>(width, rest.size());
            std::copy_n(rest.begin(), size, buffer.begin());
            rest = rest.subspan(size);
            return base::ByteView(buffer).first(size);
        };
        const auto actual = observe([&] {
            return transaction_preflight(read, base::ByteCount::bytes(bytes.size()), limits);
        });
        if (expected != actual || (!expected.damage && !rest.empty())) {
            std::fprintf(stderr, "window %u, input length %zu, initial %02x\n", width, bytes.size(),
                         bytes.empty() ? 0U : static_cast<unsigned>(bytes.front()));
            throw std::runtime_error("streaming result differs from Core");
        }
    }
}

void documents() {
    const auto instance = core::Uuid::from_bytes({1});
    const auto record = core::Records::create(instance, core::Uuid::from_bytes({2}));
    const auto commit = core::Commits::make(
        core::ChangeNumber::first(), core::ChangeNumber::before_first(),
        {{core::OperationNumber::first(), core::ReplayEffect::effective}}, {instance});
    for (auto bytes : {base::ByteView(record.encoded()), base::ByteView(commit.encoded())}) {
        for (std::size_t i = 0; i <= bytes.size(); ++i) {
            compare(bytes.first(i));
        }
    }
    for (unsigned initial = 0; initial < 256; ++initial) {
        base::Bytes bytes{static_cast<std::uint8_t>(initial)};
        compare(bytes);
        bytes.resize(9, 0);
        compare(bytes);
        std::fill(bytes.begin() + 1, bytes.end(), std::uint8_t{0xff});
        compare(bytes);
    }
    for (const auto &bytes : std::array{
             base::Bytes{0x18, 24}, base::Bytes{0x19, 1, 0}, base::Bytes{0x1a, 0, 1, 0, 0},
             base::Bytes{0x1b, 0, 0, 0, 1, 0, 0, 0, 0},
             base::Bytes{0x83, 0xc2, 0x42, 0xde, 0xad, 0xc3, 0x40, 0xa1, 0, 0xf5},
             base::Bytes{0x81, 0x81, 0x80}, base::Bytes{0x80, 0x80}, base::Bytes{0xa1, 0},
             base::Bytes{0x82, 0xc2, 0xc3}, base::Bytes{0xa1, 0x41, 1, 0x45, 1, 2, 3, 4, 5}}) {
        compare(bytes);
        for (std::size_t i = 1; i <= bytes.size(); ++i) {
            core::DecodeLimits limits;
            limits.record_bytes = base::ByteCount::bytes(i);
            compare(bytes, limits);
            limits = {};
            limits.string_bytes = base::ByteCount::bytes(i);
            compare(bytes, limits);
            limits = {};
            limits.elements = core::NumericCodec::from_external<core::ElementLimit>(i);
            compare(bytes, limits);
            limits = {};
            limits.depth = core::NumericCodec::from_external<core::DepthLimit>(i);
            compare(bytes, limits);
        }
    }
    for (auto depth : {32U, 33U}) {
        base::Bytes nested(depth, 0xc2);
        nested.push_back(0x80);
        core::DecodeLimits high;
        high.depth = core::NumericCodec::from_external<core::DepthLimit>(64);
        compare(nested, high);
        nested.back() = 0;
        compare(nested, high);
    }
}

void large_document() {
    // The contiguous oracle needs a complete fixture. Array header + 499,999
    // children is the default item limit, then add one more child.
    base::Bytes items{0x9a, 0, 7, 0xa1, 0x1f};
    items.resize(5 + 499'999, 0);
    compare(items);
    ++items[4];
    items.push_back(0);
    compare(items);

    // Two strings in a 16 MiB array. Reuse the same small buffer for every
    // read, including windows crossing into the second string header.
    constexpr auto total = base::ByteCount::mebibytes(16);
    constexpr auto second = (1U << 23) + 6U;
    constexpr std::array<std::uint8_t, 6> first_header{0x82, 0x5a, 0, 0x80, 0, 0};
    constexpr std::array<std::uint8_t, 5> next_header{0x5a, 0, 0x7f, 0xff, 0xf5};
    std::array<std::uint8_t, 257> buffer{};
    std::size_t offset = 0;
    auto read = [&](base::ByteCount remaining) -> base::ByteView {
        const auto count = std::min<std::size_t>(buffer.size(), base::NumberAccess::raw(remaining));
        for (std::size_t i = 0; i < count; ++i, ++offset) {
            if (offset < first_header.size()) {
                buffer[i] = first_header[offset];
            } else if (offset >= second && offset < second + next_header.size()) {
                buffer[i] = next_header[offset - second];
            }
        }
        return base::ByteView(buffer).first(count);
    };
    const auto over =
        observe([&] { return transaction_preflight(read, total + base::ByteCount::bytes(1)); });
    if (offset != 0 || over.budget != core::DecodeBudget::record_bytes) {
        throw std::runtime_error("over-limit document read before refusal");
    }
    constexpr std::array<std::uint8_t, 5> long_header{0x5a, 0, 0x80, 0, 1};
    auto too_long = [&](base::ByteCount remaining) {
        if (remaining != total) {
            throw std::runtime_error("over-limit string payload requested");
        }
        return base::ByteView(long_header);
    };
    if (observe([&] { return transaction_preflight(too_long, total); }).budget !=
        core::DecodeBudget::string_bytes) {
        throw std::runtime_error("over-limit string accepted");
    }
    const auto usage = transaction_preflight(read, total);
    if (usage.elements != 3 || usage.depth != 1 || usage.string_bytes != (1U << 23) ||
        offset != base::NumberAccess::raw(total)) {
        throw std::runtime_error("incorrect boundary document usage");
    }
}

void reader_errors() {
    auto oversized = [](base::ByteCount) { return base::view_of("ab"); };
    try {
        (void)transaction_preflight(oversized, base::ByteCount::bytes(1));
        throw std::runtime_error("window crossing document boundary accepted");
    } catch (const base::InvalidArgument &error) {
        if (error.reason() != base::ArgumentFault::read_past_end) {
            throw;
        }
    }
    auto truncated = [](base::ByteCount) { return base::ByteView{}; };
    if (observe([&] {
            return transaction_preflight(truncated, base::ByteCount::bytes(1));
        }).damage != base::Damage::cut_short) {
        throw std::runtime_error("early EOF accepted");
    }

    struct IoFailure {};

    auto failed = [](base::ByteCount) -> base::ByteView { throw IoFailure{}; };
    try {
        (void)transaction_preflight(failed, base::ByteCount::bytes(1));
        throw std::runtime_error("read failure ignored");
    } catch (const IoFailure &) {
    }
}

} // namespace

int main() {
    try {
        documents();
        large_document();
        reader_errors();
        std::puts("transaction preflight tests passed");
        return 0;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
