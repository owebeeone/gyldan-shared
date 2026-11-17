#include <algorithm>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <gyldan/engine/storage.h>

namespace {
namespace e = gyldan::engine;
namespace g = gyldan::generations;

void require(bool value, const char *message) {
    if (!value) {
        throw std::runtime_error(message);
    }
}

auto bytes(std::string_view value) {
    return std::as_bytes(std::span(value.data(), value.size()));
}

void validated_checkpoint_views_and_writer_entry() {
    using Base = g::GenerationStore<>;
    auto base = std::make_shared<Base>(g::SegmentSize::smallest());
    e::UnitStorage<Base> storage(base);
    const auto initial = base->latest().snapshot().checkpoint();
    auto first = storage.begin_from_checkpoint(initial);
    first->put(bytes("key"), bytes("first"));
    first->commit();
    const auto saved = base->latest().snapshot().checkpoint();
    auto second = storage.begin();
    second->put(bytes("key"), bytes("second"));
    second->commit();
    const auto historical = storage.latest_from_checkpoint(saved);
    const auto old = historical.get(bytes("key"));
    const auto current = storage.latest().get(bytes("key"));
    require(old && std::ranges::equal(*old, bytes("first")) && current &&
                std::ranges::equal(*current, bytes("second")),
            "checkpoint view read the live descriptor instead of its recorded roots");
    bool moved = false;
    try {
        static_cast<void>(storage.begin_from_checkpoint(saved));
    } catch (const g::InvalidUse &) {
        moved = true;
    }
    require(moved, "checkpoint writer accepted a base the private publication no longer named");
    const auto latest = base->latest().snapshot().checkpoint();
    auto third = storage.begin_from_checkpoint(latest);
    third->put(bytes("key"), bytes("third"));
    third->commit();
    const auto retained = historical.get(bytes("key"));
    require(retained && std::ranges::equal(*retained, bytes("first")),
            "later checkpoint entry changed retained table roots");
}
} // namespace

int main() {
    try {
        validated_checkpoint_views_and_writer_entry();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
