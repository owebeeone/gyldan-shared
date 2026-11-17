// Ordinary heap segments with observable Shared lifecycle/seal state. This
// test binding makes no mappings, native calls or files. Stored nodes retain
// the same Generations object restrictions as the production binding.
#pragma once
#include <array>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>
#include <gyldan/generations/heap_segments.h>
#include <gyldan/shared/traits.h>

namespace gyldan::shared::test_support {
class HeapSpace {
  public:
    using context = generations::HeapSegments::context;
    using Located = generations::HeapSegments::Located;

  private:
    struct Seal {
        generations::SegmentNumber segment;
        base::ByteOffset used_end;
        generations::GenerationNumber generation;
        std::optional<base::Checksum32> checksum{};
    };
    struct State;

    struct Registry {
        std::mutex mutex;
        std::map<context *, std::weak_ptr<State>> states;
    };

    static Registry &registry() {
        static Registry value;
        return value;
    }

    struct State {
        generations::HeapSegments heap;
        std::atomic<mapped::Availability> availability{mapped::Availability::ready};
        std::atomic<mapped::Standing> standing{mapped::Standing::current};
        std::atomic<bool> private_build{false};
        files::BootIdentity current = files::BootIdentity::from_bytes(base::view_of("heap boot"));
        files::BootIdentity recorded = current;
        std::array<std::optional<Seal>, 65536> seals{};
        std::vector<Seal> pending;
        std::vector<Seal> jobs;

        explicit State(generations::SegmentSize capacity)
            : heap(generations::HeapSegments::database(capacity)) {}

        ~State() {
            auto &table = registry();
            std::lock_guard held(table.mutex);
            table.states.erase(heap.context_handle());
        }
    };

    std::shared_ptr<State> state_;

    explicit HeapSpace(std::shared_ptr<State> state) : state_(std::move(state)) {}

    static State *state(context *pointer) {
        struct Cache {
            context *pointer = nullptr;
            State *value = nullptr;
            std::optional<generations::SpaceIdentity> identity;
        };

        thread_local Cache cache;
        const auto identity = generations::HeapSegments::identity(pointer);
        if (cache.pointer == pointer && cache.identity == identity) {
            return cache.value;
        }
        auto &table = registry();
        std::lock_guard held(table.mutex);
        const auto found = table.states.find(pointer);
        if (found == table.states.end()) {
            throw DatabaseRefused(Refusal::not_trusted);
        }
        auto result = found->second.lock();
        if (!result) {
            throw DatabaseRefused(Refusal::not_trusted);
        }
        // Every valid caller pins State through HeapSpace or the aliasing
        // Snapshot pin. A fresh heap identity also rejects address reuse.
        cache = {pointer, result.get(), identity};
        return result.get();
    }

    static auto index(generations::SegmentNumber number) {
        return base::NumberAccess::raw(number);
    }

    static base::Checksum32 checksum(context *pointer, const Seal &seal) {
        const auto view = generations::HeapSegments::view(pointer, seal.segment);
        const auto first = base::ByteCount::kibibytes(4);
        const auto end = base::ByteCount::bytes(base::NumberAccess::raw(seal.used_end));
        return base::Crc32c::of(base::ByteView(
            reinterpret_cast<const std::uint8_t *>(view.base()) + base::NumberAccess::raw(first),
            static_cast<std::size_t>(base::NumberAccess::raw(end) -
                                     base::NumberAccess::raw(first))));
    }

  public:
    static constexpr bool sealing_supported = true;

    static HeapSpace
    database(generations::SegmentSize capacity = generations::SegmentSize::standard()) {
        auto owner = std::make_shared<State>(capacity);
        {
            auto &table = registry();
            std::lock_guard held(table.mutex);
            table.states.emplace(owner->heap.context_handle(), owner);
        }
        return HeapSpace(std::move(owner));
    }

    static HeapSpace private_database(generations::SegmentSize capacity) {
        auto result = database(capacity);
        result.state_->private_build.store(true);
        result.mark_rebuilding();
        return result;
    }

    // The alias pins lifecycle metadata as well as the underlying heap pages.
    std::shared_ptr<context> pin() const noexcept {
        return {state_, context_handle()};
    }

    context *context_handle() const noexcept {
        return state_->heap.context_handle();
    }

    static generations::SpaceIdentity identity(context *pointer) noexcept {
        return generations::HeapSegments::identity(pointer);
    }

    static generations::SegmentSize capacity(context *pointer) noexcept {
        return generations::HeapSegments::capacity(pointer);
    }

    static auto &publication(context *pointer) noexcept {
        return generations::HeapSegments::publication(pointer);
    }

    static auto locate(const void *address) noexcept {
        return generations::HeapSegments::locate(address);
    }

    static generations::SegmentView view(context *pointer, generations::SegmentNumber number) {
        auto result = generations::HeapSegments::view(pointer, number);
        if (!result.is_known()) {
            return result;
        }
        const auto owner = state(pointer);
        const auto &seal = owner->seals[index(number)];
        return result.metadata(number, generations::Tier::of(1), capacity(pointer),
                               seal ? generations::Sealing::sealed : generations::Sealing::unsealed,
                               seal ? std::optional(seal->generation) : std::nullopt);
    }

    generations::SegmentView view(generations::SegmentNumber number) const {
        return view(context_handle(), number);
    }

    static generations::SegmentView create(context *pointer, generations::SegmentNumber number,
                                           generations::SegmentSize size) {
        static_cast<void>(generations::HeapSegments::create(pointer, number, size));
        return view(pointer, number);
    }

    template <class Header>
    static void register_allocation(context *pointer, generations::SegmentNumber number,
                                    base::ByteOffset offset, base::ByteCount count,
                                    Header *header) noexcept {
        generations::HeapSegments::register_allocation(pointer, number, offset, count, header);
    }

    static auto allocation_at(context *pointer, generations::SegmentNumber number,
                              base::ByteOffset offset) {
        return generations::HeapSegments::allocation_at(pointer, number, offset);
    }

    static void check_current(context *pointer) {
        const auto owner = state(pointer);
        if (owner->standing.load() == mapped::Standing::replaced) {
            throw DatabaseRefused(Refusal::files_replaced);
        }
        if (owner->availability.load() != mapped::Availability::ready &&
            !owner->private_build.load()) {
            throw DatabaseRefused(Refusal::rebuilding);
        }
    }

    static void begin_write(context *pointer, generations::AllocationMark) {
        check_current(pointer);
    }

    static void prepare_publication(context *pointer, generations::GenerationNumber generation,
                                    generations::AllocationMark,
                                    std::span<const generations::FrozenExtent> extents) {
        const auto owner = state(pointer);
        owner->pending.clear();
        owner->pending.reserve(extents.size());
        owner->jobs.reserve(owner->jobs.size() + extents.size());
        for (const auto &extent : extents) {
            if (!owner->seals[index(extent.segment)]) {
                owner->pending.push_back({extent.segment, extent.used_end, generation});
            }
        }
    }

    static void publication_succeeded(context *pointer) noexcept {
        const auto owner = state(pointer);
        for (const auto &seal : owner->pending) {
            owner->seals[index(seal.segment)] = seal;
            owner->jobs.push_back(seal);
        }
        owner->pending.clear();
    }

    static void abandon_publication(context *pointer) noexcept {
        state(pointer)->pending.clear();
    }

    mapped::Trust trust() const {
        return standing() == mapped::Standing::current && !state_->current.is_none() &&
                       state_->recorded == state_->current
                   ? mapped::Trust::trusted
                   : mapped::Trust::not_trusted;
    }

    void record_boot() {
        state_->recorded = state_->current;
    }

    void set_boot(files::BootIdentity boot) {
        state_->current = boot;
    }

    mapped::Standing standing() const noexcept {
        return state_->standing.load();
    }

    mapped::Availability availability() const noexcept {
        return state_->availability.load();
    }

    void mark_rebuilding() noexcept {
        state_->availability.store(mapped::Availability::rebuilding);
    }

    void publish_ready() noexcept {
        state_->private_build.store(false);
        state_->availability.store(mapped::Availability::ready);
    }

    void quarantine() noexcept {
        state_->private_build.store(false);
        mark_rebuilding();
    }

    void mark_replaced() noexcept {
        mark_rebuilding();
        state_->standing.store(mapped::Standing::replaced);
    }

    void refresh_seals(generations::AllocationMark) {}

    std::optional<generations::GenerationNumber>
    sealed_by(generations::SegmentNumber number) const {
        const auto &seal = state_->seals[index(number)];
        return seal && seal->checksum ? std::optional(seal->generation) : std::nullopt;
    }

    mapped::SealCheck check_seal(generations::SegmentNumber number) const {
        const auto &seal = state_->seals[index(number)];
        if (!seal || !seal->checksum) {
            return mapped::SealCheck::not_sealed;
        }
        return *seal->checksum == checksum(context_handle(), *seal) ? mapped::SealCheck::matches
                                                                    : mapped::SealCheck::differs;
    }

    bool seal_next() {
        if (state_->jobs.empty()) {
            return false;
        }
        auto job = state_->jobs.front();
        job.checksum = checksum(context_handle(), job);
        state_->seals[index(job.segment)] = job;
        state_->jobs.erase(state_->jobs.begin());
        return true;
    }
};

static_assert(UnitSpace<HeapSpace>);
static_assert(generations::SealingProvider<HeapSpace>);
} // namespace gyldan::shared::test_support
