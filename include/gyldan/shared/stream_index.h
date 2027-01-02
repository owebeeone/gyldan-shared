// Copy-on-write scratch index for canonical byte keys.
#pragma once
#include <gyldan/shared/stream_scratch.h>
#include <optional>
#include <bit>
#include <span>

namespace gyldan::shared::stream {

// Each branch entry carries the minimum key of its child. Splitting a full
// page leaves at least eight entries per non-root page. Even a 64-bit file
// cannot contain a valid depth-24 tree. Keep only fixed descriptors on the
// call stack and compare arbitrarily long keys through a single window.
template <files::File File> class TransactionIndex {
    using Count = base::ByteCount;
    using Offset = base::ByteOffset;
    using Range = typename Scratch<File>::Range;
    static constexpr std::size_t fanout = 15;
    static constexpr std::size_t max_depth = 24;
    static constexpr std::size_t word = sizeof(std::uint64_t);
    static constexpr std::size_t page_bytes = (1 + fanout * 4) * word;

    struct Location {
        Offset at = Offset::zero();
        Count bytes = Count::zero();
    };

    struct Entry {
        Location key;
        Location target;
    };

    struct Page {
        std::array<Entry, fanout + 1> items{};
        std::size_t size = 0;
    };

    struct Root {
        Location node;
        std::size_t levels = 0;
    };

    // A cursor holds at most one fixed-size directory per level. Child pages
    // are loaded only when visited. Ranges never borrow cursor storage.
    class Cursor {
        Range image_;
        std::array<Page, max_depth> pages_{};
        std::array<std::size_t, max_depth> positions_{};
        std::size_t depth_ = 0;

        void descend(Location node, std::size_t levels) {
            while (depth_ < levels) {
                auto &page = pages_[depth_];
                page = load(image_, node);
                positions_[depth_++] = 0;
                node = page.items[0].target;
            }
        }

      public:
        Cursor(Range image, Root root, base::ByteView first) : image_(std::move(image)) {
            auto node = root.node;
            while (depth_ < root.levels) {
                auto &page = pages_[depth_];
                page = load(image_, node);
                const auto i = depth_ + 1 == root.levels ? lower(image_, page, first)
                                                         : child(image_, page, first);
                positions_[depth_++] = i;
                if (i == page.size) {
                    // Leaf exhausted. Advance to the next sibling, if any.
                    --positions_[depth_ - 1];
                    advance();
                    break;
                }
                node = page.items[i].target;
            }
        }

        std::optional<std::pair<Range, Range>> next() {
            if (finished()) {
                return {};
            }
            const auto entry = current();
            auto result = std::pair{slice(entry.key), slice(entry.target)};
            advance();
            return result;
        }

        bool finished() const noexcept {
            return depth_ == 0;
        }

        Entry current() const {
            return pages_[depth_ - 1].items[positions_[depth_ - 1]];
        }

        Range slice(Location location) const {
            return image_.slice(location.at, location.bytes);
        }

        void advance() {
            const auto levels = depth_;
            while (depth_) {
                auto &position = positions_[depth_ - 1];
                const auto &page = pages_[depth_ - 1];
                if (++position < page.size) {
                    descend(page.items[position].target, levels);
                    return;
                }
                --depth_;
            }
        }
    };

    struct Split {
        Entry first;
        std::optional<Entry> second;
    };

    static Page load(const Range &image, Location node) {
        const auto data = image.read(node.at, node.bytes);
        if (data.size() < 3) {
            throw std::runtime_error("invalid scratch page length");
        }
        Page page;
        page.size = data[0];
        const auto offsets = data[1], lengths = data[2];
        if (!page.size || page.size > fanout || offsets > word || lengths > word ||
            data.size() != 3 + 2 * page.size * (offsets + lengths)) {
            throw std::runtime_error("invalid scratch page layout");
        }
        std::size_t pos = 3;
        const auto next = [&](std::size_t width) {
            std::uint64_t value = 0;
            for (std::size_t i = 0; i < width; ++i) {
                value |= std::uint64_t{data[pos++]} << (8 * i);
            }
            return value;
        };
        const auto location = [&] {
            const Location item{Offset::at(next(offsets)), Count::bytes(next(lengths))};
            if (item.at + item.bytes > node.at) {
                throw std::runtime_error("scratch forward reference");
            }
            return item;
        };
        for (std::size_t i = 0; i < page.size; ++i) {
            page.items[i] = {location(), location()};
        }
        return page;
    }

    static int compare(const Range &image, Location stored, base::ByteView key) {
        const auto end = stored.at + stored.bytes;
        for (auto cursor = stored.at; cursor < end;) {
            if (key.empty()) {
                return 1;
            }
            auto amount = std::min(
                {distance(cursor, end), Count::bytes(key.size()), Count::bytes(page_bytes)});
            const auto bytes = image.read(cursor, amount);
            const auto mismatch = std::ranges::mismatch(bytes, key.first(bytes.size()));
            if (mismatch.in1 != bytes.end()) {
                return *mismatch.in1 < *mismatch.in2 ? -1 : 1;
            }
            cursor = cursor + amount;
            key = key.subspan(bytes.size());
        }
        return key.empty() ? 0 : -1;
    }

    static std::size_t lower(const Range &image, const Page &page, base::ByteView key) {
        std::size_t start = 0;
        auto end = page.size;
        while (start < end) {
            const auto mid = start + (end - start) / 2;
            if (compare(image, page.items[mid].key, key) < 0) {
                start = mid + 1;
            } else {
                end = mid;
            }
        }
        return start;
    }

    static std::size_t child(const Range &image, const Page &page, base::ByteView key) {
        const auto i = lower(image, page, key);
        if (i == 0 || (i < page.size && compare(image, page.items[i].key, key) == 0)) {
            return i;
        }
        return i - 1;
    }

    Scratch<File> &scratch_;
    Root root_;

    Location append(base::ByteView bytes) {
        const auto at = scratch_.end();
        return {at, scratch_.append(bytes).size()};
    }

    Entry store(std::span<const Entry> items) {
        std::array<std::uint8_t, page_bytes> data{};
        // Scratch pages are never persisted across opens. Use the actual
        // widths of offsets and lengths, including all 64 bits when needed.
        std::uint64_t offsets = 0, lengths = 0;
        for (const auto &item : items) {
            for (const auto loc : {item.key, item.target}) {
                offsets |= base::NumberAccess::raw(loc.at);
                lengths |= base::NumberAccess::raw(loc.bytes);
            }
        }
        data[0] = static_cast<std::uint8_t>(items.size());
        data[1] = static_cast<std::uint8_t>((std::bit_width(offsets) + 7) / 8);
        data[2] = static_cast<std::uint8_t>((std::bit_width(lengths) + 7) / 8);
        std::size_t pos = 3;
        const auto put = [&](std::uint64_t value, std::size_t width) {
            for (std::size_t i = 0; i < width; ++i) {
                data[pos++] = static_cast<std::uint8_t>(value >> (8 * i));
            }
        };
        for (const auto &item : items) {
            for (const auto loc : {item.key, item.target}) {
                put(base::NumberAccess::raw(loc.at), data[1]);
                put(base::NumberAccess::raw(loc.bytes), data[2]);
            }
        }
        return {items.front().key, append(base::ByteView(data).first(pos))};
    }

    Split update(const Range &image, Root current, base::ByteView key, Entry replacement) {
        auto page = load(image, current.node);
        const auto insert = [&](std::size_t i, Entry entry) {
            auto *start = page.items.data();
            std::move_backward(start + i, start + page.size, start + page.size + 1);
            page.items[i] = entry;
            ++page.size;
        };
        if (current.levels == 1) {
            const auto i = lower(image, page, key);
            if (i < page.size && compare(image, page.items[i].key, key) == 0) {
                page.items[i] = replacement;
            } else {
                insert(i, replacement);
            }
        } else {
            const auto i = child(image, page, key);
            const auto split =
                update(image, {page.items[i].target, current.levels - 1}, key, replacement);
            page.items[i] = split.first;
            if (split.second) {
                insert(i + 1, *split.second);
            }
        }
        const auto entries = std::span(page.items).first(page.size);
        if (page.size <= fanout) {
            return {store(entries), {}};
        }
        return {store(entries.first(page.size / 2)), store(entries.subspan(page.size / 2))};
    }

  public:
    using Iterator = Cursor;

    class Snapshot {
        friend class TransactionIndex;
        Range image_;
        Root root_;

        Snapshot(Range image, Root root) : image_(std::move(image)), root_(root) {}

      public:
        std::optional<Range> find(base::ByteView key) const {
            auto current = root_;
            while (current.levels) {
                const auto page = load(image_, current.node);
                if (current.levels == 1) {
                    const auto i = lower(image_, page, key);
                    if (i == page.size || compare(image_, page.items[i].key, key) != 0) {
                        return {};
                    }
                    const auto &target = page.items[i].target;
                    return image_.slice(target.at, target.bytes);
                }
                current.node = page.items[child(image_, page, key)].target;
                --current.levels;
            }
            return {};
        }

        Cursor seek(base::ByteView first) const {
            return Cursor(image_, root_, first);
        }
    };

    explicit TransactionIndex(Scratch<File> &scratch) : scratch_(scratch) {
        if (scratch.window() < Count::bytes(page_bytes)) {
            throw std::invalid_argument("scratch window smaller than index page");
        }
    }

    Snapshot snapshot() const {
        return Snapshot(scratch_.range(Offset::zero(), distance(Offset::zero(), scratch_.end())),
                        root_);
    }

    void put(base::ByteView key, base::ByteView value) {
        const auto previous = snapshot();
        const Entry entry{append(key), append(value)};
        if (!root_.levels) {
            root_ = {store(std::span(&entry, 1)).target, 1};
            return;
        }
        const auto split = update(previous.image_, root_, key, entry);
        if (split.second) {
            if (root_.levels >= max_depth) {
                throw ScratchFull();
            }
            const std::array items{split.first, *split.second};
            root_ = {store(items).target, root_.levels + 1};
        } else {
            root_.node = split.first.target;
        }
    }
};

} // namespace gyldan::shared::stream
