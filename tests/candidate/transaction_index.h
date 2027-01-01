// Copy-on-write scratch index for canonical byte keys. Test candidate only.
#pragma once
#include "transaction_scratch.h"
#include <optional>
#include <span>

namespace gyldan::shared::candidate {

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
        Cursor(Range image, Root root) : image_(std::move(image)) {
            descend(root.node, root.levels);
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
        if (node.bytes != Count::bytes(page_bytes)) {
            throw std::runtime_error("invalid scratch page length");
        }
        const auto data = image.read(node.at, node.bytes);
        std::size_t pos = 0;
        const auto next = [&] {
            std::uint64_t value = 0;
            for (std::size_t i = 0; i < word; ++i) {
                value |= std::uint64_t{data[pos++]} << (8 * i);
            }
            return value;
        };
        const auto location = [&] {
            const Location item{Offset::at(next()), Count::bytes(next())};
            if (item.at + item.bytes > node.at) {
                throw std::runtime_error("scratch forward reference");
            }
            return item;
        };
        Page page;
        page.size = next();
        if (page.size == 0 || page.size > fanout) {
            throw std::runtime_error("invalid scratch page count");
        }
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

    Location copy_range(const Range &range) {
        const auto at = scratch_.end();
        range.visit([&](base::ByteView bytes) { scratch_.append(bytes); });
        return {at, range.size()};
    }

    static int compare_ranges(const Range &left, const Range &right) {
        auto at = Offset::zero();
        const auto end = at + std::min(left.size(), right.size());
        while (at < end) {
            const auto size = std::min(Count::bytes(page_bytes), distance(at, end));
            const auto a = left.read(at, size);
            const auto b = right.read(at, size);
            const auto mismatch = std::ranges::mismatch(a, b);
            if (mismatch.in1 != a.end()) {
                return *mismatch.in1 < *mismatch.in2 ? -1 : 1;
            }
            at = at + size;
        }
        if (left.size() == right.size()) {
            return 0;
        }
        return left.size() < right.size() ? -1 : 1;
    }

    Entry store(std::span<const Entry> items) {
        std::array<std::uint8_t, page_bytes> data{};
        std::size_t pos = 0;
        const auto put = [&](std::uint64_t value) {
            for (std::size_t i = 0; i < word; ++i) {
                data[pos++] = static_cast<std::uint8_t>(value >> (8 * i));
            }
        };
        put(items.size());
        for (const auto &item : items) {
            for (const auto loc : {item.key, item.target}) {
                put(base::NumberAccess::raw(loc.at));
                put(base::NumberAccess::raw(loc.bytes));
            }
        }
        return {items.front().key, append(data)};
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
    class Snapshot {
        friend class TransactionIndex;
        Range image_;
        Root root_;

        Snapshot(Range image, Root root) : image_(std::move(image)), root_(root) {}

        template <class Consumer> void scan(Root root, Consumer &consumer) const {
            const auto page = load(image_, root.node);
            for (std::size_t i = 0; i < page.size; ++i) {
                const auto &item = page.items[i];
                if (root.levels == 1) {
                    consumer(image_.slice(item.key.at, item.key.bytes),
                             image_.slice(item.target.at, item.target.bytes));
                } else {
                    scan({item.target, root.levels - 1}, consumer);
                }
            }
        }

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

        template <class Consumer> void visit(Consumer &&consumer) const {
            if (root_.levels) {
                scan(root_, consumer);
            }
        }
    };

    explicit TransactionIndex(Scratch<File> &scratch) : scratch_(scratch) {
        if (scratch.window() < Count::bytes(page_bytes)) {
            throw std::invalid_argument("scratch window smaller than index page");
        }
    }

    void install(const TransactionIndex &other) {
        if (&scratch_ != &other.scratch_) {
            throw std::invalid_argument("different scratch store");
        }
        root_ = other.root_;
    }

    Snapshot snapshot() const {
        return Snapshot(scratch_.range(Offset::zero(), distance(Offset::zero(), scratch_.end())),
                        root_);
    }

    // Stream two sorted roots into fresh pages. Right wins equal keys.
    // Keep a half page at each level so the last page never underfills.
    void merge(const Snapshot &left, const Snapshot &right) {
        Cursor a(left.image_, left.root_);
        Cursor b(right.image_, right.root_);
        std::array<Page, max_depth> pending{};
        std::size_t height = 0;
        const auto push = [&](std::size_t level, Entry entry) {
            for (;;) {
                if (level == max_depth) {
                    throw ScratchFull();
                }
                height = std::max(height, level + 1);
                auto &page = pending[level];
                page.items[page.size++] = entry;
                if (page.size <= fanout) {
                    return;
                }
                page.size /= 2;
                entry = store(std::span(page.items).first(page.size));
                std::copy_n(page.items.begin() + page.size, page.size, page.items.begin());
                ++level;
            }
        };
        while (!a.finished() || !b.finished()) {
            const auto order =
                a.finished()   ? 1
                : b.finished() ? -1
                               : compare_ranges(a.slice(a.current().key), b.slice(b.current().key));
            auto &chosen = order < 0 ? a : b;
            const auto item = chosen.current();
            push(0, {copy_range(chosen.slice(item.key)), copy_range(chosen.slice(item.target))});
            if (order <= 0) {
                a.advance();
            }
            if (order >= 0) {
                b.advance();
            }
        }
        Root result;
        for (std::size_t level = 0; level < height; ++level) {
            auto &page = pending[level];
            const auto parent = store(std::span(page.items).first(page.size));
            if (level + 1 == height) {
                result = {parent.target, height};
            } else {
                push(level + 1, parent);
            }
        }
        root_ = result;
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

} // namespace gyldan::shared::candidate
