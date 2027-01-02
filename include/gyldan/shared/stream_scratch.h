// A bounded tail in memory and an unnamed append-only file for older pages.
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <mutex>
#include <stdexcept>
#include <utility>
#include <vector>
#include <gyldan/files/files.h>
#include <gyldan/shared/stream_limits.h>

namespace gyldan::shared::stream {

struct ScratchFull : std::runtime_error {
    ScratchFull() : std::runtime_error("transaction scratch quota exceeded") {}
};

// One exclusive append owner. Readers of handed-off ranges do not consult the
// mutable frontier. Logical offsets never move as old pages spill.
template <files::File File> class Scratch {
    using Count = base::ByteCount;
    using Offset = base::ByteOffset;

    struct Store {
        ScratchLimits limits;
        std::function<File()> create;
        std::optional<File> file;
        // Admission reserves the maximum. Allocate only the pages actually
        // reached, without copying a growing contiguous tail on each resize.
        static constexpr std::size_t page_size = 64 * 1024;
        std::vector<std::unique_ptr<std::uint8_t[]>> memory;
        mutable std::mutex pages;
        const std::size_t capacity;
        Offset on_disk = Offset::zero();
        Offset end = Offset::zero();
        bool failed = false;

        Store(std::function<File()> open, ScratchLimits bounds)
            : limits(bounds), create(std::move(open)), capacity(base::NumberAccess::raw(bounds.resident())) {
            if (limits.window.is_zero() || limits.quota.is_zero()) {
                throw std::invalid_argument("expected positive scratch limits");
            }
        }

        std::size_t contiguous(std::size_t at) const noexcept {
            return std::min(capacity - at, page_size - at % page_size);
        }

        auto data(std::size_t at) const noexcept {
            return memory[at / page_size].get() + at % page_size;
        }

        void ensure_page(std::size_t at) {
            while (memory.size() <= at / page_size) {
                memory.push_back(std::make_unique_for_overwrite<std::uint8_t[]>(
                    contiguous(memory.size() * page_size)));
            }
        }

        base::Bytes read(Offset at, Count count) const {
            if (count > limits.window) {
                throw std::length_error("scratch window");
            }
            std::lock_guard lock(pages);
            base::Bytes bytes;
            if (at < on_disk) {
                const auto n = std::min(count, distance(at, on_disk));
                bytes = file->read(at, n);
                if (bytes.size() != base::NumberAccess::raw(n)) {
                    throw std::runtime_error("short scratch read");
                }
                at = at + n;
            }
            auto left = base::NumberAccess::raw(count) - bytes.size();
            while (left) {
                const auto offset = base::NumberAccess::raw(at) % capacity;
                const auto n = std::min<std::size_t>(left, contiguous(offset));
                base::append(bytes, base::ByteView(data(offset), n));
                at = at + Count::bytes(n);
                left -= n;
            }
            return bytes;
        }

        // Advance the disk frontier only after the entire page was appended.
        // A failed write poisons this writer but cannot invalidate old ranges.
        void spill(base::ByteView page) {
            if (!file) {
                file.emplace(create());
                if (!file->length().is_zero() || file->names() != files::NameCount::none()) {
                    throw std::invalid_argument("expected private empty scratch");
                }
            }
            file->append(page);
            const auto next = on_disk + Count::bytes(page.size());
            if (Offset::zero() + file->length() != next) {
                throw std::runtime_error("short scratch append");
            }
            on_disk = next;
        }

        void append(base::ByteView input) {
            std::lock_guard lock(pages);
            const auto window = base::NumberAccess::raw(limits.window);
            auto cursor = end;
            while (!input.empty()) {
                const auto used = base::NumberAccess::raw(distance(on_disk, cursor));
                if (!used && input.size() > capacity) {
                    // Bypass the ring for old pages of a single large append.
                    const auto n = std::min<std::size_t>(window, input.size() - capacity);
                    spill(input.first(n));
                    cursor = on_disk;
                    input = input.subspan(n);
                } else if (used == capacity) {
                    const auto first = base::NumberAccess::raw(on_disk) % capacity;
                    spill(base::ByteView(data(first),
                        std::min<std::size_t>(window, contiguous(first))));
                } else {
                    const auto offset = base::NumberAccess::raw(cursor) % capacity;
                    const auto n = std::min({input.size(), contiguous(offset), capacity - used});
                    ensure_page(offset);
                    std::copy_n(input.begin(), n, data(offset));
                    cursor = cursor + Count::bytes(n);
                    input = input.subspan(n);
                }
            }
        }
    };

    std::shared_ptr<Store> store_;

  public:
    class Range {
        friend class Scratch;
        std::shared_ptr<const Store> owner_;
        Offset at_;
        Count length_;

        Range(std::shared_ptr<const Store> store, Offset at, Count length)
            : owner_(std::move(store)), at_(at), length_(length) {}

      public:
        Count size() const noexcept {
            return length_;
        }

        Range slice(Offset relative, Count count) const {
            if (relative + count > Offset::zero() + length_) {
                throw std::out_of_range("outside immutable scratch range");
            }
            return Range(owner_, at_ + distance(Offset::zero(), relative), count);
        }

        base::Bytes read(Offset relative, Count count) const {
            if (relative + count > Offset::zero() + length_) {
                throw std::out_of_range("outside immutable scratch range");
            }
            return owner_->read(at_ + distance(Offset::zero(), relative), count);
        }

        template <class Consumer> void visit(Consumer &&consumer) const {
            auto cursor = Offset::zero();
            const auto end = cursor + length_;
            while (cursor < end) {
                const auto size = std::min(owner_->limits.window, distance(cursor, end));
                const auto bytes = read(cursor, size);
                consumer(base::ByteView(bytes));
                cursor = cursor + size;
            }
        }
    };

    explicit Scratch(std::function<File()> create, ScratchLimits limits)
        : store_(std::make_shared<Store>(std::move(create), limits)) {}

    Scratch(const Scratch &) = delete;
    Scratch &operator=(const Scratch &) = delete;

    Offset end() const noexcept {
        return store_->end;
    }

    Count allocated_memory() const {
        std::lock_guard lock(store_->pages);
        return Count::bytes(std::min(store_->capacity, store_->memory.size() * Store::page_size));
    }

    Count window() const noexcept {
        return store_->limits.window;
    }

    Range range(Offset at, Count count) const {
        if (at + count > end()) {
            throw std::out_of_range("outside accepted scratch");
        }
        return Range(store_, at, count);
    }

    Range append(base::ByteView bytes) {
        if (store_->failed) {
            throw std::runtime_error("failed scratch writer");
        }
        const auto count = Count::bytes(bytes.size());
        const auto at = end();
        if (count > distance(at, Offset::zero() + store_->limits.quota)) {
            throw ScratchFull();
        }
        try {
            store_->append(bytes);
        } catch (...) {
            // Do not retry on a partially written suffix. Prior ranges stay readable.
            store_->failed = true;
            throw;
        }
        store_->end = at + count;
        return Range(store_, at, count);
    }
};

template <files::TemporaryFolder Folder>
auto private_scratch(Folder &folder, ScratchLimits limits) {
    using File = typename Folder::file;
    return Scratch<File>([directory = folder]() mutable {
        return directory.with_temporary_file(files::FileName::from_native("txn-scratch"),
            [](File &candidate) { return std::move(candidate); });
    }, limits);
}

// Share one volume instance across all writers and readers using the same
// physical storage. Reserve the entire file allowance before opening it.
class ScratchVolume {
    using Bytes = base::ByteCount;

    struct State {
        explicit State(Bytes capacity) : limit(capacity) {}

        std::mutex mutex;
        Bytes limit;
        Bytes allocated = Bytes::zero();
    };

    std::shared_ptr<State> state_;

  public:
    class Reservation {
        friend class ScratchVolume;
        std::shared_ptr<State> state_;
        Bytes bytes_;

        Reservation(std::shared_ptr<State> state, Bytes bytes)
            : state_(std::move(state)), bytes_(bytes) {
            std::lock_guard lock(state_->mutex);
            if (bytes.is_zero() || bytes > distance(base::ByteOffset::zero() + state_->allocated,
                                                    base::ByteOffset::zero() + state_->limit)) {
                throw ScratchFull();
            }
            state_->allocated = state_->allocated + bytes;
        }

      public:
        Reservation(const Reservation &) = delete;
        Reservation(Reservation &&) noexcept = default;

        ~Reservation() {
            if (state_) {
                std::lock_guard lock(state_->mutex);
                state_->allocated = distance(base::ByteOffset::zero() + bytes_,
                                             base::ByteOffset::zero() + state_->allocated);
            }
        }
    };

    explicit ScratchVolume(Bytes capacity) : state_(std::make_shared<State>(capacity)) {}

    [[nodiscard]] Reservation reserve(Bytes bytes) const {
        return Reservation(state_, bytes);
    }

    Bytes allocated() const {
        std::lock_guard lock(state_->mutex);
        return state_->allocated;
    }
};

} // namespace gyldan::shared::stream
