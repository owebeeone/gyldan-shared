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

} // namespace gyldan::shared::candidate
