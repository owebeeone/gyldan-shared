#pragma once
#include "transaction_budget.h"
#include "transaction_index.h"

namespace gyldan::shared::candidate {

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

// Isolated sorted-run adapter. File and memory reservations survive the
// writer when a snapshot still owns the private generation.
template <class Traits, files::TemporaryFolder Folder> class TransactionWorkspace {
    using Pool = TransactionBudget<Traits>;
    using Charge = typename Pool::Charge;
    using Bytes = base::ByteCount;
    using File = typename Folder::file;
    using Index = TransactionIndex<File>;

    struct Generation {
        ScratchVolume::Reservation volume;
        Charge charge;
        Scratch<File> file;

        Generation(Pool &pool, const ScratchVolume &storage, Folder &folder, ScratchLimits limits)
            : volume(storage.reserve(limits.quota)), charge(pool.cache(Traits::file_budget)),
              file(private_scratch(folder, limits)) {}
    };

    Pool &pool_;
    std::shared_ptr<Generation> generation_;
    Index index_;
    bool active_ = false;

    struct Mutation {
        bool &active;

        explicit Mutation(bool &flag) : active(flag) {
            if (std::exchange(active, true)) {
                throw std::logic_error("nested transaction staging");
            }
        }

        ~Mutation() {
            active = false;
        }
    };

    static ScratchLimits checked(Pool &pool, ScratchLimits limits) {
        // Reserve stack for bounded traversal, split buffers and bookkeeping.
        // Limit the two-way merge to the same input window as point lookups.
        if (limits.window < Bytes::bytes(512) || limits.window > Traits::io_window ||
            pool.window() < Bytes::kibibytes(256) + Traits::io_window + Traits::io_window) {
            throw BudgetRefused(BudgetFault::insufficient);
        }
        return limits;
    }

  public:
    class Snapshot {
        friend class TransactionWorkspace;
        Pool &pool_;
        std::shared_ptr<Generation> owner_;
        Charge pin_;
        typename Index::Snapshot root_;

        Snapshot(const TransactionWorkspace &workspace, const Index &source)
            : pool_(workspace.pool_), owner_(workspace.generation_),
              pin_(pool_.cache(Traits::pin_budget)), root_(source.snapshot()) {}

      public:
        Snapshot(const Snapshot &) = delete;
        Snapshot(Snapshot &&) noexcept = default;

        // Return no range to the caller. Any captured bytes are caller-owned.
        template <class Consumer> void lookup(base::ByteView key, Consumer &&consume) const {
            // A callback may move or release this snapshot. Retain all generation
            // charges until the last local file range has been destroyed.
            const auto retained = owner_;
            if (!retained) {
                throw std::logic_error("moved transaction snapshot");
            }
            auto worker = pool_.worker();
            const auto found = root_.find(key);
            if (!found) {
                consume(std::optional<base::ByteView>{});
                return;
            }
            found->visit([&](base::ByteView chunk) { consume(std::optional(chunk)); });
            if (found->size().is_zero()) {
                consume(std::optional(base::ByteView{}));
            }
        }
    };

    TransactionWorkspace(Pool &pool, const ScratchVolume &storage, Folder &folder,
                         ScratchLimits limits)
        : pool_(pool),
          generation_(std::make_shared<Generation>(pool, storage, folder, checked(pool, limits))),
          index_(generation_->file) {}

    TransactionWorkspace(const TransactionWorkspace &) = delete;
    TransactionWorkspace &operator=(const TransactionWorkspace &) = delete;

    Snapshot snapshot() const {
        return Snapshot(*this, index_);
    }

    template <class Producer> void stage(Producer &&produce) {
        stage_then(std::forward<Producer>(produce), nullptr);
    }

    // The staging sink can reread the prospective root after the last
    // preflight write. A throwing sink leaves the installed root alone.
    template <class Producer, class Accept> void stage_then(Producer &&produce, Accept &&accept) {
        Mutation guard(active_);
        auto worker = pool_.worker();
        auto candidate = index_;
        std::exception_ptr failed;
        // Producer borrows this synchronous sink only until it returns.
        produce([&](base::ByteView key, base::ByteView value) {
            if (failed) {
                std::rethrow_exception(failed);
            }
            try {
                candidate.put(key, value);
            } catch (...) {
                failed = std::current_exception();
                throw;
            }
        });
        if (failed) {
            std::rethrow_exception(failed);
        }
        if constexpr (!std::is_same_v<std::remove_cvref_t<Accept>, std::nullptr_t>) {
            const Snapshot pending(*this, candidate);
            accept(pending);
        }
        index_.install(candidate);
    }

    void merge(const Snapshot &left, const Snapshot &right) {
        if (!left.owner_ || !right.owner_) {
            throw std::logic_error("moved transaction snapshot");
        }
        Mutation guard(active_);
        auto worker = pool_.worker();
        index_.merge(left.root_, right.root_);
    }
};
} // namespace gyldan::shared::candidate
