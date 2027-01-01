#include "transaction_decisions.h"
#include <array>
#include <cstdio>
#include <limits>
#include <stdexcept>

namespace {

using namespace gyldan;
using namespace shared::candidate;
using core::NumericCodec;
using core::ReplayEffect;
using core::OperationNumber;

static_assert(sizeof(DecisionPacker) <= decision_page_bytes + 64);
static_assert(sizeof(DecisionValidator) <= 64);

void require(bool ok) {
    if (!ok) {
        throw std::runtime_error("wrong decision stream result");
    }
}

template <class Attempt> void damaged(Attempt attempt) {
    try {
        attempt();
    } catch (const base::Damaged &) {
        return;
    }
    throw std::runtime_error("accepted invalid decision stream");
}

constexpr auto one = OperationNumber::first();
constexpr auto two = one.next();
constexpr auto three = two.next();
constexpr auto single = DecisionCount::first();
constexpr DecisionTotals empty{NumericCodec::from_external<DecisionCount>(0),
                               NumericCodec::from_external<DecisionRangeCount>(0)};
constexpr DecisionTotals pair{single.next(), DecisionRangeCount::first()};
constexpr auto discard = [](core::ReplayDecision) {};

void wide() {
    // Each of 1,024 synthetic rows contributes a creation and 128 assignments.
    constexpr auto operations = 1024U * 129U;
    DecisionValidator validator;
    DecisionPacker packer;
    for (unsigned i = 1; i <= operations; ++i) {
        validator.operation(NumericCodec::from_external<OperationNumber>(i));
    }
    unsigned visited = 0;
    unsigned ranges = 0;
    std::size_t bytes = 0;
    auto emit = [&](DecisionRange range) {
        ++ranges;
        bytes += range.packed.size();
        require(range.packed.size() <= decision_page_bytes);
        validator.range(range, [&](core::ReplayDecision decision) {
            ++visited;
            require(NumericCodec::to_external(decision.operation) == visited);
            require(decision.effect == ReplayEffect::effective);
        });
    };
    for (unsigned i = 1; i <= operations; ++i) {
        packer.append({NumericCodec::from_external<OperationNumber>(i), ReplayEffect::effective},
                      emit);
    }
    const auto terminal = packer.finish(emit);
    require(NumericCodec::to_external(terminal.operations) == operations);
    require(NumericCodec::to_external(terminal.ranges) == 5);
    require(visited == operations && ranges == 5 && bytes == 16512);
    require(validator.finish(terminal) == DecisionSummary::effective);
    damaged([&] { (void)validator.finish(terminal); });
    damaged([&] { (void)packer.finish(emit); });
}

void bit_order() {
    DecisionPacker packer;
    DecisionValidator validator;
    const auto emit = [&](DecisionRange range) {
        require(range.packed.size() == 2 && range.packed[0] == 0x81 && range.packed[1] == 2);
        validator.range(range, [](core::ReplayDecision decision) {
            const auto i = NumericCodec::to_external(decision.operation);
            require((decision.effect == ReplayEffect::effective) == (i == 1 || i == 8 || i == 10));
        });
    };
    for (unsigned i = 1; i <= 10; ++i) {
        const auto number = NumericCodec::from_external<OperationNumber>(i);
        validator.operation(number);
        packer.append(
            {number, i == 1 || i == 8 || i == 10 ? ReplayEffect::effective : ReplayEffect::dropped},
            emit);
    }
    require(validator.finish(packer.finish(emit)) == DecisionSummary::effective);
}

void malformed() {
    constexpr std::array<std::uint8_t, 2> extra{0, 0};
    constexpr std::array<std::uint8_t, 1> spare{4};
    const auto zero = base::ByteView(extra).first(1);
    const auto maximum = NumericCodec::from_external<OperationNumber>(
        std::numeric_limits<OperationNumber::representation>::max());
    const auto begin = [] {
        DecisionValidator v;
        v.operation(one);
        v.operation(two);
        return v;
    };
    for (auto range :
         std::array{DecisionRange{one, empty.operations, {}}, DecisionRange{two, single, zero},
                    DecisionRange{one, single.next(), {}}, DecisionRange{one, single.next(), extra},
                    DecisionRange{one, single.next(), spare},
                    DecisionRange{one, single.next().next(), zero},
                    DecisionRange{NumericCodec::from_external<OperationNumber>(0), single, zero},
                    DecisionRange{maximum, single.next(), zero}}) {
        auto v = begin();
        unsigned visits = 0;
        damaged([&] { v.range(range, [&](auto) { ++visits; }); });
        require(visits == 0);
        damaged([&] { (void)v.finish(pair); });
    }
    const DecisionRange first{one, single, zero};
    const DecisionRange second{two, single, zero};
    const DecisionRange both{one, single.next(), zero};
    damaged([&] { begin().range(second, discard); });
    damaged([&] { DecisionValidator{}.operation(two); });
    damaged([&] { begin().operation(two); });
    damaged([&] { (void)begin().finish(empty); });
    damaged([&] {
        auto v = begin();
        v.range(first, discard);
        v.operation(three);
    });
    damaged([&] {
        auto v = begin();
        v.range(first, discard);
        v.range(first, discard);
    });
    damaged([&] {
        auto v = begin();
        v.range(first, discard);
        (void)v.finish(pair);
    });
    for (const auto terminal : std::array{DecisionTotals{single, pair.ranges},
                                          DecisionTotals{pair.operations, pair.ranges.next()}}) {
        auto v = begin();
        v.range(both, discard);
        damaged([&] { (void)v.finish(terminal); });
    }
    auto dropped = begin();
    dropped.range(first, discard);
    dropped.range(second, discard);
    require(dropped.finish({pair.operations, pair.ranges.next()}) == DecisionSummary::all_dropped);
    damaged([&] { dropped.range(first, discard); });
    const auto last = decision_detail::last(maximum, single);
    require(NumericCodec::to_external(last) == NumericCodec::to_external(maximum));
    damaged([&] { decision_detail::consecutive(last, one); });
    damaged([&] {
        (void)decision_detail::last(
            one, NumericCodec::from_external<DecisionCount>(decision_page_bytes * 8 + 1));
    });
}

void empty_and_failure() {
    DecisionPacker packer;
    unsigned emitted = 0;
    const auto emit = [&](DecisionRange) { ++emitted; };
    require(packer.finish(emit) == empty);
    DecisionValidator v;
    require(v.finish(empty) == DecisionSummary::empty);
    damaged([&] { v.operation(one); });
    damaged([&] { DecisionPacker{}.append({two, ReplayEffect::effective}, emit); });
    DecisionPacker failed;
    failed.append({one, ReplayEffect::effective}, emit);

    struct Failure {};

    try {
        (void)failed.finish([](DecisionRange page) {
            if (!page.packed.empty()) {
                throw Failure{};
            }
        });
        throw std::runtime_error("ignored emit failure");
    } catch (const Failure &) {
    }
    damaged([&] { (void)failed.finish(emit); });
    require(emitted == 0);
}

} // namespace

int main() {
    try {
        wide();
        bit_order();
        malformed();
        empty_and_failure();
        std::puts("transaction decision tests passed");
        return 0;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
