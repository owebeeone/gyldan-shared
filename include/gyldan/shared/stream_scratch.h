// Unnamed append-only storage. Immutable ranges keep the file alive.
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <utility>
#include <gyldan/files/files.h>

namespace gyldan::shared::stream {

struct ScratchLimits {
    base::ByteCount quota;
    base::ByteCount window;
};

struct ScratchFull : std::runtime_error {
    ScratchFull() : std::runtime_error("transaction scratch quota exceeded") {}
};

// One exclusive append owner. Readers of handed-off ranges do not consult the
// mutable frontier. An immutable range keeps the unnamed backing file alive.
template <files::File File> class Scratch {
    using Count = base::ByteCount;
    using Offset = base::ByteOffset;

    struct Store {
        File file;
        ScratchLimits limits;
        Offset end = Offset::zero();
        bool failed = false;

        Store(File input, ScratchLimits bounds) : file(std::move(input)), limits(bounds) {
            if (!file.length().is_zero() || file.names() != files::NameCount::none() ||
                limits.window.is_zero() || limits.quota.is_zero()) {
                throw std::invalid_argument("expected private empty scratch and positive limits");
            }
        }

        base::Bytes read(Offset at, Count count) const {
            if (count > limits.window) {
                throw std::length_error("scratch window");
            }
            auto bytes = file.read(at, count);
            if (bytes.size() != base::NumberAccess::raw(count)) {
                throw std::runtime_error("short scratch read");
            }
            return bytes;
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

    explicit Scratch(File file, ScratchLimits limits)
        : store_(std::make_shared<Store>(std::move(file), limits)) {}

    Scratch(const Scratch &) = delete;
    Scratch &operator=(const Scratch &) = delete;

    Offset end() const noexcept {
        return store_->end;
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
            while (!bytes.empty()) {
                const auto n = std::min(
                    bytes.size(),
                    static_cast<std::size_t>(base::NumberAccess::raw(store_->limits.window)));
                store_->file.append(bytes.first(n));
                bytes = bytes.subspan(n);
            }
            if (Offset::zero() + store_->file.length() != at + count) {
                throw std::runtime_error("short scratch append");
            }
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
    auto file = folder.with_temporary_file(files::FileName::from_native("txn-scratch"),
                                           [](File &candidate) { return std::move(candidate); });
    return Scratch<File>(std::move(file), limits);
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
