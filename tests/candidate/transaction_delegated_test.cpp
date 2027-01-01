#include "transaction_fresh.h"

namespace {
void invalid(auto &&action) {
    try {
        action();
    } catch (const store::InvalidReference &) {
        return;
    }
    throw std::runtime_error("expected invalid reference");
}

void leases() {
    p::DirectUnit unit;
    unit.space.prepare_segment(mapped::SegmentNumber::at(1));
    using Table = p::DirectBackend::Store;
    using Bytes = Table::fixed_ref<std::byte>;
    Table table(*unit.store);
    const auto allocate = [](auto &tx) {
        return Bytes::allocate(tx, b::ByteCount::bytes(128), b::Alignment::word());
    };
    auto stale = [&] {
        auto base_tx = unit.store->begin();
        Table::transaction tx(table, base_tx);
        auto owned = allocate(tx);
        owned.object.with_bytes([](auto span) { span.front() = std::byte{21}; });
        table.discarded(tx);
        unit.store->abandon(std::move(base_tx));
        return owned;
    }();
    auto base_tx = unit.store->begin();
    Table::transaction tx(table, base_tx);
    auto made = allocate(tx);
    require(stale.ref == made.ref, "fixture requires physical reuse");
    const auto touch = [](auto span) { span.front() = std::byte{67}; };
    invalid([&] { stale.object.with_bytes(touch); });
    invalid([&] { static_cast<void>(stale.ref.read_bytes(tx)); });
    invalid([&] { static_cast<void>(stale.ref.write_bytes(tx)); });
    auto moved = std::move(stale.ref);
    invalid([&] { static_cast<void>(moved.read_bytes(tx)); });
    if (!stale.ref.is_null()) {
        invalid([&] { static_cast<void>(stale.ref.read_bytes(tx)); });
    }
    auto again = made.ref.write_bytes(tx);
    again.with_bytes(touch);

    struct Holder {
        Table::stored_fixed_ref<std::byte> target;
    };

    auto holder = Table::fixed_ref<Holder>::create(
        tx, [&](Holder &object) { object.target.store(tx, made.ref); });
    const auto reloaded = holder.ref.read(tx)->target.load(tx);
    auto typed = holder.ref.write(tx);
    typed.with_object([&](Holder &object) {
        require(object.target.load(tx) == made.ref, "incorrect typed holder");
    });
    reloaded.write_bytes(tx).with_bytes(touch);
    require(made.ref.read_bytes(tx).front() == std::byte{67}, "write lease mismatch");
    const auto saved = tx.state();
    auto published = unit.store->publish(std::move(base_tx));
    const auto view = table.complete(tx, published, saved);
    invalid([&] { again.with_bytes(touch); });
    invalid([&] { made.object.with_bytes(touch); });
    invalid([&] { typed.with_object([](Holder &) {}); });
    require(holder.ref.read(view)->target.load(view) == made.ref, "published holder mismatch");
    require(made.ref.read_bytes(view).front() == std::byte{67}, "published bytes missing");
    auto later = unit.store->begin();
    Table::transaction next(table, later, saved);
    invalid([&] { static_cast<void>(made.ref.write_bytes(next)); });
    invalid([&] { static_cast<void>(holder.ref.write(next)); });
    auto fresh = allocate(next);
    auto target = Table::fixed_ref<Holder>::create(
        next, [&](Holder &object) { object.target.store(next, fresh.ref); });
    auto bytes = std::move(fresh.object);
    auto object = std::move(target.object);
    const auto inspect = [&](Holder &entry) {
        require(entry.target.load(next) == fresh.ref, "moved holder lost target");
    };
    bytes.with_bytes(touch);
    object.with_object(inspect);
    invalid([&] { fresh.object.with_bytes(touch); });
    invalid([&] { target.object.with_object(inspect); });
    table.discarded(next);
    unit.store->abandon(std::move(later));
    invalid([&] { fresh.object.with_bytes(touch); });
    invalid([&] { target.object.with_object(inspect); });
    invalid([&] { bytes.with_bytes(touch); });
    invalid([&] { object.with_object(inspect); });
}
} // namespace

int main(int argc, char **argv) {
    try {
        leases();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return run_fresh<p::DirectUnit>(argc, argv);
}
