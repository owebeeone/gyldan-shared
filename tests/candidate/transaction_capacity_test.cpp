#include "transaction_capacity_fixture.h"

namespace {
using namespace gyldan::shared::candidate::physical;

auto bytes(const std::string &value) {
    return std::as_bytes(std::span(value.data(), value.size()));
}

enum class Shape { distinct, hot, divergent, fresh };

auto seed(Unit &unit) {
    unit.space.prepare_segment(m::SegmentNumber::at(1));
    auto writer = unit.backend.begin();
    writer->put(bytes("old"), bytes("retain"));
    writer->put(bytes("hot"), bytes("before"));
    return writer->commit();
}

auto apply(Unit &unit, Shape shape, auto hook) {
    auto writer = unit.backend.begin();
    const auto first = writer->intern(bytes("stable"));
    for (unsigned i = 0; i < 80; ++i) {
        const auto key = shape == Shape::hot ? "hot" : "key-" + std::to_string(i);
        std::string value(48000, 's');
        value += std::to_string(i);
        if (shape == Shape::divergent && i == 37) {
            value.front() = 'x';
        }
        if (shape == Shape::fresh) {
            const auto k = bytes(key);
            const auto v = bytes(value);
            const Backend::FreshRow row{{k.begin(), k.end()}, {v.begin(), v.end()}};
            writer->put_fresh(std::span(&row, 1));
        } else {
            writer->put(bytes(key), bytes(value));
        }
    }
    require(first == writer->intern(bytes("stable")), "intern changed within apply");
    auto view = writer->commit(hook);
    const auto found = view.find_intern(bytes("stable"));
    require(found && *found == first, "published intern differs from writer");
    return view;
}

void check(Shape shape, bool mismatch) {
    Unit shadow;
    Unit actual;
    const auto old_shadow = seed(shadow);
    const auto old_actual = seed(actual);
    const auto before = actual.store->latest().snapshot().checkpoint();
    compare(shadow, actual, shadow.store->latest().snapshot().checkpoint(), before);
    const auto build = [&] {
        Scope scope(shadow.space);
        return apply(shadow, shape, [] {});
    };
    const auto source = build();
    const auto plan = shadow.store->latest().snapshot().checkpoint();
    const auto last = plan.allocation_mark().segment();
    require(b::NumberAccess::raw(last) >= 80, "rollover coverage lost");
    actual.space.prepare_through(last);
    require(actual.store->latest().snapshot().checkpoint() == before, "starting frontier moved");
    unsigned hooks = 0;
    try {
        const auto result =
            apply(actual, mismatch ? Shape::divergent : shape, [&](const Base::published &pending) {
                actual.lease.proof_handle()->check_exclusive();
                compare(shadow, actual, plan, pending.snapshot().checkpoint());
                ++hooks;
            });
        require(!mismatch && hooks == 1, "unexpected durability boundary");
        require(result.find_intern(bytes("stable")) == source.find_intern(bytes("stable")),
                "shadow intern mismatch");
        require(result.get(bytes(shape == Shape::hot ? "hot" : "key-79")).has_value(),
                "missing final value");
    } catch (const Difference &) {
        require(mismatch && hooks == 0 && actual.store->latest().snapshot().checkpoint() == before,
                "divergence reached publication");
    }
    for (const auto *old : {&old_shadow, &old_actual}) {
        const auto retained = old->get(bytes("hot"));
        require(retained && std::ranges::equal(*retained, bytes("before")), "old view changed");
    }
    std::cout << "segments=" << b::NumberAccess::raw(last) << " hooks=" << hooks << '\n';
}
} // namespace

int main() {
    try {
        check(Shape::distinct, false);
        check(Shape::hot, false);
        check(Shape::fresh, false);
        check(Shape::distinct, true);
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
