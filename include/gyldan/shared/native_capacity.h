// Private capacity pass for a repeatable stream of physical writes. The
// Generations allocator, model layout and finalization are the production
// ones. Only the segment provider and publication word belong to this pass.
#pragma once
#include <atomic>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <limits>
#include <span>
#include <utility>
#include <vector>
#include <gyldan/engine/configured_storage.h>
#include <gyldan/mapped/mapped.h>
#include <gyldan/shared/stream_scratch.h>

namespace gyldan::shared::capacity_detail {

template <class Traits, class Source> class Shadow {
    using Number = generations::SegmentNumber;
    using Size = generations::SegmentSize;
    using View = generations::SegmentView;
    using Checkpoint = generations::Checkpoint;
    using Offset = base::ByteOffset;
    using Folder = typename Traits::folder;
    using Trace = stream::Scratch<typename Folder::file>;

  public:
    struct context {
        Source source;
        Checkpoint before;
        Trace trace;
        generations::SpaceIdentity identity = generations::SpaceIdentity::fresh();
        std::atomic<std::uint64_t> publication;
        std::map<Number, generations::AllocationIndex> allocations;
        std::optional<Checkpoint> plan;
        std::vector<generations::UsedExtent> used;

        context(Source original, Folder directory, Checkpoint start, base::ByteCount memory)
            : source(std::move(original)), before(start),
              trace(stream::private_scratch(directory, {
                  base::ByteCount::bytes(std::numeric_limits<std::uint64_t>::max()),
                  base::ByteCount::kibibytes(64), memory})),
              publication(Source::publication(source.context_handle()).load(std::memory_order_acquire)) {}
    };

    struct Located {
        context *space;
        Number segment;
        Offset offset;
    };

  private:
    std::shared_ptr<context> state_;

    // Stored pointers locate their own fields without a context argument.
    // A shadow is synchronous and never escapes the sizing callback. Borrowed
    // old segments use the original address registry with a private identity.
    inline static thread_local context *active_ = nullptr;
    struct Scope {
        context *prior;
        explicit Scope(context *current) : prior(std::exchange(active_, current)) {}
        ~Scope() { active_ = prior; }
    };

  public:
    Shadow(Source source, Folder directory, Checkpoint start, base::ByteCount memory)
        : state_(std::make_shared<context>(std::move(source), std::move(directory), start, memory)) {
        state_->allocations.try_emplace(start.allocation_mark().segment(), capacity(state_.get()).bytes());
    }

    auto pin() const noexcept { return state_; }
    context *context_handle() const noexcept { return state_.get(); }
    static auto identity(context *s) noexcept { return s->identity; }
    static auto &publication(context *s) noexcept { return s->publication; }
    static Size capacity(context *s) noexcept { return Source::capacity(s->source.context_handle()); }

    // Under the exclusive lease, only bytes beyond the captured allocation
    // mark are writable. Reuse that unpublished suffix as a sizing arena.
    // The shadow has its own allocation index and publication word. An
    // abandoned pass leaves the same reusable space as an aborted writer.
    static View view(context *s, Number number) {
        if (number > s->before.allocation_mark().segment() &&
            !s->allocations.contains(number)) {
            return View::unknown();
        }
        return s->source.view(number);
    }

    static View create(context *s, Number number, Size size) {
        s->source.prepare_segment(number);
        s->allocations.try_emplace(number, size.bytes());
        return view(s, number);
    }

    static std::optional<Located> locate(const void *pointer) noexcept {
        if (const auto old = Source::locate(pointer);
            old && old->space == active_->source.context_handle()) {
            return Located{active_, old->segment, old->offset};
        }
        return {};
    }

    static void register_allocation(context *s, Number n, Offset at, base::ByteCount bytes,
                                    generations::AllocationMetadata *header) {
        s->allocations.at(n).insert(at, bytes, header);
    }

    static auto *allocation_at(context *s, Number n, Offset at) {
        if (n < s->before.allocation_mark().segment()) {
            return Source::allocation_at(s->source.context_handle(), n, at);
        }
        return s->allocations.at(n).find(view(s, n), at);
    }

    static void begin_generation(context *, const Checkpoint &) {}
    static void publication_succeeded(context *) noexcept {}
    static void abandon_publication(context *) noexcept {}
    static void prepare_checkpoint(context *s, const Checkpoint &, const Checkpoint &after,
                                   std::span<const generations::UsedExtent> used) {
        s->plan = after;
        s->used.assign(used.begin(), used.end());
    }

    template <class Apply> void measure(base::TreeLayout layout, Apply &apply) {
        Scope scope(state_.get());
        using Provider = generations::GenerationStore<Shadow>;
        auto provider = std::make_shared<Provider>(*this, generations::HeapLock::Name{});
        engine::ConfiguredUnitStorage<Provider> store(provider, layout);
        auto writer = store.begin_from_checkpoint(state_->before);
        apply(*writer);
        writer->commit();
    }

    // Save only the bytes produced by this projection. Neither the
    // committed prefix nor the unused capacity counts toward the trace.
    void capture() {
        const auto mark = state_->before.allocation_mark();
        for (const auto &extent : state_->used) {
            const auto image = view(state_.get(), extent.segment);
            const auto first = extent.segment == mark.segment() ? mark.next_free() : image.first_object();
            const auto bytes = base::NumberAccess::raw(distance(first, extent.end));
            state_->trace.append(base::ByteView(
                reinterpret_cast<const std::uint8_t *>(image.address(first)), bytes));
        }
        state_->allocations.clear();
    }

    void verify(const Checkpoint &candidate) const {
        if (candidate != *state_->plan) {
            throw base::Damaged(base::Damage::inconsistent, "capacity checkpoint mismatch");
        }
        const auto mark = state_->before.allocation_mark();
        auto cursor = Offset::zero();
        for (const auto &extent : state_->used) {
            const auto number = extent.segment;

            const auto actual = state_->source.view(number);
            const auto first = number == mark.segment() ? mark.next_free() : actual.first_object();
            // Mapped has already frozen the prior segments at their exact
            // used ends. The active tail still exposes its full capacity.
            const auto end = number == candidate.allocation_mark().segment()
                                 ? candidate.allocation_mark().next_free() : actual.end();
            if (end != extent.end) {
                throw base::Damaged(base::Damage::inconsistent, "capacity extent mismatch");
            }
            auto at = first;
            const auto length = distance(first, end);
            state_->trace.range(cursor, length).visit([&](base::ByteView expected) {
                if (std::memcmp(expected.data(), actual.address(at), expected.size()) != 0) {
                    throw base::Damaged(base::Damage::inconsistent, "capacity projection mismatch");
                }
                at = at + base::ByteCount::bytes(expected.size());
            });
            cursor = cursor + length;
        }
    }
};

} // namespace gyldan::shared::capacity_detail
