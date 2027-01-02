#pragma once
#include <array>
#include <atomic>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <gyldan/engine/transaction_workspace.h>
#include <gyldan/shared/stream_budget.h>
#include <gyldan/shared/stream_index.h>

namespace gyldan::shared::stream {

struct ProcessTraits {
    using address_tables = AddressTables<files::Reservation>;
    using mutex = std::mutex;
};

using ProcessBudget = TransactionBudget<ProcessTraits>;

namespace workspace_detail {
namespace es = engine::stream;
using Count = base::ByteCount;
using Offset = base::ByteOffset;
using Charge = ProcessBudget::Charge;
using Operation = es::Operation;
using Cell = es::Cell;

inline constexpr auto cell_limit = core::DecodeLimits{}.record_bytes;
// Canonical keys escape each zero byte as two bytes. Include room for
// UUIDs, separators, type tags and an activation scope ordinal.
inline constexpr auto key_limit = cell_limit + cell_limit + Count::bytes(128);
inline constexpr auto pin_bytes = Count::kibibytes(4);
inline constexpr auto traversal = Count::kibibytes(64);

inline Count checked(base::ByteView bytes, Count limit = cell_limit) {
    const auto size = Count::bytes(bytes.size());
    if (size > limit) {
        throw std::length_error("workspace item exceeds allowance");
    }
    return size;
}

// Table byte plus the canonical caller key. Operations use a private prefix,
// distinct even from Table::operations which belongs to the resolver.
inline base::Bytes tagged(es::Table table, base::ByteView key) {
    if (table < es::Table::instances || table > es::Table::payloads) {
        throw std::invalid_argument("unknown workspace table");
    }
    base::Bytes result;
    result.reserve(key.size() + 1);
    result.push_back(static_cast<std::uint8_t>(table));
    base::append(result, key);
    return result;
}

inline auto operation_key(core::OperationNumber number) {
    std::array<std::uint8_t, 9> key{0xff};
    auto value = core::NumericCodec::to_external(number);
    for (std::size_t i = key.size() - 1; i != 0; --i) {
        key[i] = static_cast<std::uint8_t>(value);
        value >>= 8;
    }
    return key;
}

inline core::OperationNumber ordinal(std::uint64_t prior) {
    if (prior == std::numeric_limits<std::uint64_t>::max()) {
        throw core::StateError(core::StateFault::number_exhausted);
    }
    return core::NumericCodec::from_external<core::OperationNumber>(prior + 1);
}

template <files::File File> struct Provider {
    using Index = TransactionIndex<File>;
    using Root = typename Index::Snapshot;
    using Range = typename Scratch<File>::Range;

    struct Backing {
        ProcessBudget &pool;
        ScratchVolume::Reservation volume;
        Charge charge;
        Scratch<File> scratch;

        template <class Folder>
        Backing(ProcessBudget &budget, const ScratchVolume &storage, Folder &folder,
                ScratchLimits limits)
            : pool(budget), volume(storage.reserve(limits.quota)),
              charge(pool.cache(Count::kibibytes(16) + limits.resident())),
              scratch(private_scratch(folder, limits)) {}

        Count cursor_budget() const {
            return traversal + scratch.window() + scratch.window();
        }
    };

    using Pin = std::shared_ptr<Backing>;

    static base::Bytes materialize(const Range &range, Count limit = cell_limit) {
        if (range.size() > limit) {
            throw std::runtime_error("invalid workspace extent");
        }
        base::Bytes bytes;
        bytes.reserve(static_cast<std::size_t>(base::NumberAccess::raw(range.size())));
        range.visit([&](base::ByteView part) { base::append(bytes, part); });
        return bytes;
    }

    // A zero-length extent represents erasure. Every present value has a
    // leading byte, even an empty value. Model tombstones are caller data.
    static base::Bytes value(const Range &range) {
        const auto one = Count::bytes(1);
        if (range.read(Offset::zero(), one).front() != 1) {
            throw std::runtime_error("invalid workspace value");
        }
        return materialize(
            range.slice(Offset::at(1), distance(Offset::at(1), Offset::zero() + range.size())));
    }

    static std::optional<base::Bytes> lookup(const Pin &pin, const Root &root, es::Table table,
                                             base::ByteView key) {
        auto charge = pin->pool.cache(pin->cursor_budget() + checked(key, key_limit));
        auto range = root.find(tagged(table, key));
        if (!range || range->size().is_zero()) {
            return {};
        }
        auto item = pin->pool.cache(range->size());
        return value(*range);
    }

    // Caller owns the item returned by next(). Keep the working allowance
    // through the next advance. Failure permanently invalidates this cursor.
    template <class T> struct Reader : es::Cursor<T> {
        Pin pin;
        Charge charge;
        std::optional<Charge> item;
        typename Index::Iterator cursor;
        bool failed = false;

        Reader(Pin owner, Charge reservation, const Root &root, base::ByteView start)
            : pin(std::move(owner)), charge(std::move(reservation)), cursor(root.seek(start)) {}

        virtual std::optional<T> advance() = 0;

        std::optional<T> next() final {
            if (failed) {
                throw std::logic_error("abandoned workspace cursor");
            }
            item.reset();
            try {
                return advance();
            } catch (...) {
                failed = true;
                throw;
            }
        }
    };

    struct Cells final : Reader<Cell> {
        base::Bytes prefix;
        bool done = false;

        Cells(Pin pinning, Charge reservation, const Root &root, base::Bytes start)
            : Reader<Cell>(std::move(pinning), std::move(reservation), root, start),
              prefix(std::move(start)) {}

        bool matches(const Range &key) const {
            const auto length = Count::bytes(prefix.size());
            if (key.size() < length) {
                return false;
            }
            auto rest = base::ByteView(prefix);
            bool equal = true;
            key.slice(Offset::zero(), length).visit([&](base::ByteView part) {
                equal = equal && std::equal(part.begin(), part.end(), rest.begin());
                rest = rest.subspan(part.size());
            });
            return equal;
        }

        std::optional<Cell> advance() override {
            while (!done) {
                auto entry = this->cursor.next();
                if (!entry) {
                    break;
                }
                const auto &[key, data] = *entry;
                // An unrelated large value following the requested prefix
                // cannot turn clean exhaustion into a cache refusal.
                if (!matches(key)) {
                    break;
                }
                if (!data.size().is_zero()) {
                    this->item.emplace(this->pin->pool.cache(key.size() + data.size()));
                    auto bytes = materialize(key, key_limit + Count::bytes(1));
                    bytes.erase(bytes.begin());
                    return Cell{std::move(bytes), value(data)};
                }
            }
            this->item.reset();
            done = true;
            return {};
        }
    };

    static auto cells(const Pin &pin, const Root &root, es::Table table, base::ByteView prefix) {
        auto charge = pin->pool.cache(pin->cursor_budget() + checked(prefix, key_limit));
        return std::make_unique<Cells>(pin, std::move(charge), root, tagged(table, prefix));
    }

    static core::Record operation_at(const Pin &pin, const Root &root,
                                     core::OperationNumber number) {
        auto traversal_charge = pin->pool.cache(pin->cursor_budget());
        const auto row = root.find(operation_key(number)).value();
        auto item = pin->pool.cache(pin->pool.window() + row.size());
        return core::Record::decode(materialize(row));
    }

    struct Operations final : es::Sequence<Operation> {
        Pin pin;
        Root root;
        std::uint64_t prior, end;

        Operations(Pin owner, Root image, std::uint64_t start, std::uint64_t last)
            : pin(std::move(owner)), root(std::move(image)), prior(start), end(last) {}

        struct Records final : Reader<Operation> {
            std::uint64_t current, last;

            Records(const Operations &source, Charge reservation)
                : Reader<Operation>(source.pin, std::move(reservation), source.root,
                                    operation_key(source.prior == source.end
                                                      ? core::OperationNumber::first()
                                                      : ordinal(source.prior))),
                  current(source.prior), last(source.end) {}

            std::optional<Operation> advance() override {
                if (current == last) {
                    return {};
                }
                const auto number = ordinal(current);
                const auto entry = this->cursor.next();
                if (!entry || entry->first.size() != Count::bytes(9) ||
                    !std::ranges::equal(materialize(entry->first), operation_key(number)) ||
                    entry->second.size() > cell_limit) {
                    throw std::runtime_error("missing or invalid workspace operation");
                }
                // The assembly sizes a worker window for Core decoding.
                // An independent cursor can outlive its original worker.
                this->item.emplace(
                    this->pin->pool.cache(this->pin->pool.window() + entry->second.size()));
                auto record = core::Record::decode(materialize(entry->second));
                ++current;
                return Operation{number, std::move(record)};
            }
        };

        std::unique_ptr<es::Cursor<Operation>> open() const override {
            return std::make_unique<Records>(*this, pin->pool.cache(pin->cursor_budget()));
        }
    };

    struct Frozen final : es::Snapshot {
        Charge charge;
        Index index;
        Operations records;
        es::Position at;

        Frozen(const Pin &pin, const Index &source, es::Position position)
            : charge(pin->pool.cache(pin_bytes)), index(source),
              records(pin, source.snapshot(), 0, position.operations), at(position) {}

        es::Position position() const noexcept override {
            return at;
        }

        const es::Sequence<Operation> &operations() const override {
            return records;
        }

        core::Record operation(core::OperationNumber number) const override {
            return operation_at(records.pin, records.root, number);
        }

        std::optional<base::Bytes> find(es::Table table, base::ByteView key) const override {
            return lookup(records.pin, records.root, table, key);
        }

        std::unique_ptr<es::Cursor<Cell>> scan(es::Table table,
                                               base::ByteView prefix) const override {
            return cells(records.pin, records.root, table, prefix);
        }
    };

    struct State {
        Charge worker;
        Charge progress;
        Pin pin;
        std::atomic<std::shared_ptr<const Frozen>> accepted;
        std::atomic<bool> active{false};

        State(Charge task, Charge reserve, Pin owner)
            : worker(std::move(task)), progress(std::move(reserve)), pin(std::move(owner)),
              accepted(std::make_shared<Frozen>(pin, Index(pin->scratch),
                                                es::Position{core::RevisionNumber::initial(), 0})) {
        }
    };

    struct Batch final : es::Batch {
        std::shared_ptr<State> state;
        Pin pin;
        Charge charge;
        Index candidate;
        es::Position prior;
        std::uint64_t total;
        std::shared_ptr<const Frozen> sealed;
        std::optional<Operations> call;
        bool failed = false;

        Batch(std::shared_ptr<State> writer, const Frozen &source)
            : state(std::move(writer)), pin(state->pin), charge(pin->pool.cache(pin_bytes)),
              candidate(source.index), prior(source.at), total(prior.operations) {}

        ~Batch() override {
            if (state) {
                state->active.store(false);
            }
        }

        Root image() const {
            return sealed ? sealed->records.root : candidate.snapshot();
        }

        core::Record operation(core::OperationNumber number) const override {
            return operation_at(pin, image(), number);
        }

        std::optional<base::Bytes> find(es::Table table, base::ByteView key) const override {
            return lookup(pin, image(), table, key);
        }

        std::unique_ptr<es::Cursor<Cell>> scan(es::Table table,
                                               base::ByteView prefix) const override {
            return cells(pin, image(), table, prefix);
        }

        void mutate(auto &&action) {
            if (sealed || failed) {
                throw std::logic_error("workspace batch closed");
            }
            failed = true;
            action();
            failed = false;
        }

        void put(es::Table table, base::ByteView key, base::ByteView bytes) override {
            mutate([&] {
                auto buffer = pin->pool.cache(checked(key, key_limit) + checked(bytes) + Count::bytes(2));
                base::Bytes encoded;
                encoded.reserve(bytes.size() + 1);
                encoded.push_back(1);
                base::append(encoded, bytes);
                candidate.put(tagged(table, key), encoded);
            });
        }

        void erase(es::Table table, base::ByteView key) override {
            mutate([&] {
                auto buffer = pin->pool.cache(checked(key, key_limit) + Count::bytes(1));
                candidate.put(tagged(table, key), {});
            });
        }

        void append(const Operation &operation) override {
            mutate([&] {
                if (operation.number != ordinal(total)) {
                    throw std::invalid_argument("nonconsecutive workspace operation");
                }
                operation.record.require_decode_limits();
                switch (operation.record.wire().kind) {
                case core::RecordKind::Create:
                case core::RecordKind::Set:
                case core::RecordKind::Remove:
                case core::RecordKind::SetStore:
                    break;
                default:
                    throw std::invalid_argument("opening is not an operation");
                }
                candidate.put(operation_key(operation.number), operation.record.encoded());
                ++total;
            });
        }

        const es::Sequence<Operation> &seal(es::Position next) override {
            mutate([&] {
                const auto before = core::NumericCodec::to_external(prior.revision);
                const auto after = core::NumericCodec::to_external(next.revision);
                if (next.operations != total || after < before ||
                    (after != before && after - before != total - prior.operations)) {
                    throw std::invalid_argument("invalid workspace position");
                }
                call.emplace(pin, candidate.snapshot(), prior.operations, total);
                sealed = std::make_shared<Frozen>(pin, candidate, next);
            });
            return *call;
        }

        void install() noexcept override {
            if (!sealed || !state) {
                std::terminate();
            }
            state->accepted.store(sealed);
            state->active.store(false);
            state.reset();
        }
    };

    struct Workspace final : es::Workspace {
        std::shared_ptr<State> state;

        explicit Workspace(std::shared_ptr<State> writer) : state(std::move(writer)) {}

        std::unique_ptr<es::Batch> begin() override {
            if (state->active.exchange(true)) {
                throw std::logic_error("workspace batch already active");
            }
            try {
                return std::make_unique<Batch>(state, *state->accepted.load());
            } catch (...) {
                state->active.store(false);
                throw;
            }
        }

        std::shared_ptr<const es::Snapshot> snapshot() const override {
            return state->accepted.load();
        }
    };
};
} // namespace workspace_detail

// Construct once per scratch location. Bind all admissions on the same volume
// to the same reservation ledger. Folder is borrowed until acquire returns.
// The assembly sizes the worker window for Core's maximum decoder expansion.
// Opaque private tables, including erased cells and abandoned pages, consume
// quota until the last pin on this attempt retires.
template <files::TemporaryFolder Folder> class Admission final : public engine::stream::Admission {
    using Provider = workspace_detail::Provider<typename Folder::file>;
    Folder &folder_;
    ProcessBudget &pool_;
    ScratchVolume volume_;
    ScratchLimits limits_;

  public:
    Admission(Folder &folder, ProcessBudget &pool, ScratchVolume volume, ScratchLimits limits)
        : folder_(folder), pool_(pool), volume_(std::move(volume)), limits_(limits) {
        if (limits.window < base::ByteCount::bytes(512) ||
            limits.window > workspace_detail::cell_limit ||
            pool.window() < base::ByteCount::kibibytes(256) + limits.window + limits.window) {
            throw BudgetRefused(BudgetFault::insufficient);
        }
    }

    std::unique_ptr<engine::stream::Workspace> acquire(engine::stream::Purpose purpose, core::Uuid,
                                                       core::Uuid) override {
        // Files are unnamed and never looked up by owner/attempt. Reusing an
        // identity cannot reopen a stale generation.
        auto task =
            purpose == engine::stream::Purpose::recovery ? pool_.recovery() : pool_.worker();
        // Parallel ordinary jobs must not consume the recovery reserve.
        auto progress = purpose == engine::stream::Purpose::recovery
                            ? pool_.progress(workspace_detail::pin_bytes)
                            : pool_.cache(workspace_detail::pin_bytes);
        auto backing =
            std::make_shared<typename Provider::Backing>(pool_, volume_, folder_, limits_);
        auto writer = std::make_shared<typename Provider::State>(
            std::move(task), std::move(progress), std::move(backing));
        return std::make_unique<typename Provider::Workspace>(std::move(writer));
    }
};
} // namespace gyldan::shared::stream
