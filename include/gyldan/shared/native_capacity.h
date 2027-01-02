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
#include <new>
#include <span>
#include <utility>
#include <vector>
#include <gyldan/engine/configured_storage.h>
#include <gyldan/mapped/mapped.h>

namespace gyldan::shared::capacity_detail {

template <class Traits, class Source> class Shadow {
    using Number = generations::SegmentNumber;
    using Size = generations::SegmentSize;
    using View = generations::SegmentView;
    using Checkpoint = generations::Checkpoint;
    using Offset = base::ByteOffset;
    using Mapping = typename Traits::mapping;
    using Folder = typename Traits::folder;

    struct DeleteImage {
        void operator()(std::byte *p) const noexcept {
            ::operator delete(p, std::align_val_t{4096});
        }
    };

    struct Page {
        std::unique_ptr<std::byte, DeleteImage> resident;
        std::optional<Mapping> mapping;
        generations::AllocationIndex allocations;

        Page(Folder &folder, Size size, std::uint64_t &remaining)
            : allocations(size.bytes()) {
            const auto n = base::NumberAccess::raw(size.bytes());
            if (n <= remaining) {
                resident.reset(static_cast<std::byte *>(::operator new(n, std::align_val_t{4096})));
                remaining -= n;
            } else {
                mapping.emplace(folder.with_temporary_file(files::FileName::from_native("capacity"),
                    [&](auto &file) {
                        file.allocate(size.bytes());
                        return Mapping::map(file, base::Alignment::bytes(4096),
                                            files::MappingAccess::read_write);
                    }));
            }
        }

        std::byte *address() const noexcept {
            return resident ? resident.get() : mapping->base();
        }
    };

  public:
    struct context {
        Source source;
        Folder folder;
        Checkpoint before;
        std::uint64_t remaining;
        generations::SpaceIdentity identity = generations::SpaceIdentity::fresh();
        std::atomic<std::uint64_t> publication;
        std::map<Number, Page> pages;
        std::map<std::uintptr_t, Number> addresses;
        std::optional<Checkpoint> plan;
        std::vector<generations::UsedExtent> used;

        context(Source original, Folder directory, Checkpoint start, base::ByteCount memory)
            : source(std::move(original)), folder(std::move(directory)), before(start),
              remaining(base::NumberAccess::raw(memory)),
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
        const auto mark = start.allocation_mark();
        const auto old = state_->source.view(mark.segment());
        const auto tail = create(state_.get(), mark.segment(), capacity(state_.get()));
        const auto from = old.first_object();
        std::memcpy(tail.address(from), old.address(from),
                    base::NumberAccess::raw(distance(from, mark.next_free())));
    }

    auto pin() const noexcept { return state_; }
    context *context_handle() const noexcept { return state_.get(); }
    static auto identity(context *s) noexcept { return s->identity; }
    static auto &publication(context *s) noexcept { return s->publication; }
    static Size capacity(context *s) noexcept { return Source::capacity(s->source.context_handle()); }

    static View view(context *s, Number number) {
        if (number < s->before.allocation_mark().segment()) {
            return s->source.view(number);
        }
        const auto found = s->pages.find(number);
        if (found == s->pages.end()) {
            return View::unknown();
        }
        return View::whole(found->second.address(), capacity(s))
            .metadata(number, generations::Tier::of(0), capacity(s));
    }

    static View create(context *s, Number number, Size size) {
        auto page = s->pages.try_emplace(number, s->folder, size, s->remaining).first;
        const auto address = reinterpret_cast<std::uintptr_t>(page->second.address());
        s->addresses.emplace(address, number);
        return view(s, number);
    }

    static std::optional<Located> locate(const void *pointer) noexcept {
        auto *s = active_;
        const auto address = reinterpret_cast<std::uintptr_t>(pointer);
        auto found = s->addresses.upper_bound(address);
        if (found != s->addresses.begin()) {
            --found;
            const auto offset = address - found->first;
            if (offset < base::NumberAccess::raw(capacity(s).bytes())) {
                return Located{s, found->second, Offset::at(offset)};
            }
        }
        if (const auto old = Source::locate(pointer);
            old && old->space == s->source.context_handle() &&
            old->segment < s->before.allocation_mark().segment()) {
            return Located{s, old->segment, old->offset};
        }
        return {};
    }

    static void register_allocation(context *s, Number n, Offset at, base::ByteCount bytes,
                                    generations::AllocationMetadata *header) {
        s->pages.at(n).allocations.insert(at, bytes, header);
    }

    static auto *allocation_at(context *s, Number n, Offset at) {
        if (n < s->before.allocation_mark().segment()) {
            return Source::allocation_at(s->source.context_handle(), n, at);
        }
        return s->pages.at(n).allocations.find(view(s, n), at);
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

    void provision() {
        const auto last = state_->plan->allocation_mark().segment();
        for (auto number = state_->before.allocation_mark().segment(); number < last;) {
            number = number.next();
            state_->source.prepare_segment(number);
        }
    }

    void verify(const Checkpoint &candidate) const {
        if (candidate != *state_->plan) {
            throw base::Damaged(base::Damage::inconsistent, "capacity checkpoint mismatch");
        }
        const auto mark = state_->before.allocation_mark();
        for (const auto &extent : state_->used) {
            const auto number = extent.segment;
            const auto expected = view(state_.get(), number);
            const auto actual = state_->source.view(number);
            const auto first = number == mark.segment() ? mark.next_free() : expected.first_object();
            // Mapped has already frozen the prior segments at their exact
            // used ends. The active tail still exposes its full capacity.
            const auto end = number == candidate.allocation_mark().segment()
                                 ? candidate.allocation_mark().next_free() : actual.end();
            if (end != extent.end || std::memcmp(expected.address(first), actual.address(first),
                    base::NumberAccess::raw(distance(first, end))) != 0) {
                throw base::Damaged(base::Damage::inconsistent, "capacity extent mismatch");
            }
        }
    }
};

} // namespace gyldan::shared::capacity_detail
