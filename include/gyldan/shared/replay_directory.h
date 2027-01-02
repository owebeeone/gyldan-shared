// One private effect directory per pinned production replay plan.
#pragma once
#include <functional>
#include <limits>
#include <memory>
#include <gyldan/engine/replay.h>
#include <gyldan/engine/value_codec.h>
#include <gyldan/shared/stream_index.h>

namespace gyldan::shared::detail {
struct NativeDirectory : engine::replay_detail::EffectDirectory {
    // Set by the located reader before handing the current record to Engine.
    base::ByteOffset at = base::ByteOffset::zero();
    // Copy for each visit so the pinned file is shared but its window is not.
    std::function<core::Record(base::ByteOffset, std::uint32_t)> load;
};

using ReplayPaging = std::function<std::shared_ptr<NativeDirectory>()>;

template <files::File File> class PagedDirectory final : public NativeDirectory {
    using Count = base::ByteCount;
    stream::Scratch<File> scratch_;
    stream::TransactionIndex<File> index_;

    // Distinct namespaces for property claims, store claims, creations and
    // writes. A seek to the last namespace streams writes in ordinal order.
    static base::Bytes creation(core::Uuid id) {
        base::Bytes key{2};
        base::append(key, id.bytes());
        return key;
    }

    static void append_word(base::Bytes &bytes, std::uint64_t n) {
        for (unsigned i = 8; i; --i) {
            bytes.push_back(static_cast<std::uint8_t>(n >> (8 * (i - 1))));
        }
    }

    static std::uint64_t word(base::ByteView bytes) {
        std::uint64_t n = 0;
        for (auto byte : bytes) {
            n = (n << 8) | byte;
        }
        return n;
    }

  public:
    template <files::TemporaryFolder Folder>
    PagedDirectory(Folder &folder, Count memory)
        : scratch_(stream::private_scratch(folder,
              {Count::bytes(std::numeric_limits<std::uint64_t>::max()), Count::kibibytes(64), memory})),
          index_(scratch_) {}

    bool claim(const engine::replay_detail::Slot &slot, bool effective) override {
        const auto &[instance, property, key] = slot;
        key_encoding::KeyWriter writer;
        if (instance) {
            writer.uuid(instance->bytes());
        }
        writer.text(property);
        engine::KeyCodec<>::append(writer, key);
        base::Bytes address{static_cast<std::uint8_t>(instance.has_value())};
        base::append(address, writer.bytes());
        if (index_.snapshot().find(address)) {
            return false;
        }
        if (effective) {
            index_.put(address, {});
        }
        return true;
    }

    void keep(const core::Record &record, core::OperationNumber number) override {
        const auto ordinal = core::NumericCodec::to_external(number);
        base::Bytes key;
        if (record.wire().kind == core::RecordKind::Create) {
            key = creation(core::RecordFields::uuid(record.wire().create->instance));
        } else {
            key.push_back(3);
            append_word(key, ordinal);
        }
        base::Bytes row;
        row.reserve(24);
        append_word(row, ordinal);
        append_word(row, base::NumberAccess::raw(at));
        append_word(row, record.encoded().size());
        index_.put(key, row);
    }

    void visit(std::span<const core::Uuid> creations, const Visit &emit) const override {
        auto read = load;
        const auto apply = [&](const auto &range) {
            const auto bytes = range.read(base::ByteOffset::zero(), Count::bytes(24));
            const auto row = base::ByteView(bytes);
            const auto ordinal = word(row.first(8));
            const auto offset = base::ByteOffset::at(word(row.subspan(8, 8)));
            const auto size = static_cast<std::uint32_t>(word(row.last(8)));
            emit(read(offset, size), core::NumericCodec::from_external<core::OperationNumber>(ordinal));
        };
        const auto root = index_.snapshot();
        for (const auto &id : creations) {
            apply(root.find(creation(id)).value());
        }
        auto writes = root.seek(base::Bytes{3});
        while (const auto entry = writes.next()) {
            apply(entry->second);
        }
    }
};

template <class Folder>
ReplayPaging replay_paging(Folder folder, base::ByteCount memory) {
    if constexpr (files::TemporaryFolder<Folder>) {
        return [folder = std::move(folder), memory]() mutable {
            return std::make_shared<PagedDirectory<typename Folder::file>>(folder, memory);
        };
    } else {
        return {};
    }
}
} // namespace gyldan::shared::detail
