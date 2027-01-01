#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <exception>
#include <mutex>
#include <type_traits>
#include <utility>
#include <gyldan/base/byte_quantity.h>

namespace gyldan::shared::candidate {

// MAP-18. Mirror AddressTable<Reservation>'s permanent layout. The runtime
// baseline must also include allocator overhead and platform rounding.
template <class Reservation> constexpr base::ByteCount address_table_bytes() {
    static_assert(sizeof(void *) == 8);

    struct Owner {
        Reservation memory;
        Owner *next;
    };

    constexpr auto leaves = 8192;
    using Top = std::array<std::atomic<std::uintptr_t *>, leaves>;
    using Bytes = base::ByteCount;
    return Bytes::mebibytes(512) + Bytes::of<Owner[leaves]>() + Bytes::of<Top>() +
           Bytes::of<Owner *>() + Bytes::of<std::mutex>();
}

// Name each distinct Mapped reservation type once. Tables are static per type.
template <class First, class... Rest> struct AddressTables {
    static_assert((!std::is_same_v<First, Rest> && ...));

    static constexpr base::ByteCount allowance() {
        if constexpr (sizeof...(Rest) == 0) {
            return address_table_bytes<First>();
        } else {
            return address_table_bytes<First>() + AddressTables<Rest...>::allowance();
        }
    }
};

enum class BudgetFault {
    empty_partition,
    insufficient,
    configuration_changed,
    worker_busy,
    recovery_busy,
    cache_full,
    progress_busy
};

class BudgetRefused final : public std::exception {
    BudgetFault reason_;

  public:
    explicit BudgetRefused(BudgetFault reason) noexcept : reason_(reason) {}

    BudgetFault reason() const noexcept {
        return reason_;
    }

    const char *what() const noexcept override {
        return "Shared transaction memory admission refused";
    }
};

struct BudgetLimits {
    base::ByteCount cap;
    base::ByteCount runtime;
    base::ByteCount progress;
    base::ByteCount window;
    base::ByteCount cache;

    friend bool operator==(const BudgetLimits &, const BudgetLimits &) = default;
};

// One specialization shared by all users in the candidate executable. Traits
// supplies address_tables (AddressTables<...>) and mutex. Configure at startup,
// before any mappings. No reset on database close, eviction or failed work.
template <class Traits> class TransactionBudget {
    using Bytes = base::ByteCount;

  public:
    struct Usage {
        Bytes baseline;
        Bytes workers;
        Bytes recovery;
        Bytes cache;
        Bytes progress;

        friend bool operator==(const Usage &, const Usage &) = default;
    };

  private:
    using Bucket = Bytes Usage::*;
    const BudgetLimits limits_;
    const Bytes worker_capacity_;
    typename Traits::mutex mutex_;
    Usage used_;

    static constexpr Bytes remaining(Bytes capacity, Bytes used) {
        return distance(base::ByteOffset::zero() + used, base::ByteOffset::zero() + capacity);
    }

    static constexpr Bytes baseline(const BudgetLimits &limits) {
        return limits.runtime + Traits::address_tables::allowance();
    }

    static constexpr Bytes worker_capacity(const BudgetLimits &limits) {
        if (limits.window.is_zero() || limits.progress.is_zero() || limits.cache.is_zero() ||
            limits.runtime.is_zero()) {
            throw BudgetRefused(BudgetFault::empty_partition);
        }
        // Reserve C, R and a full recovery W even when all three are idle.
        // Use checked additions and charge each additional W on demand.
        const auto fixed = baseline(limits) + limits.progress + limits.cache + limits.window;
        if (fixed > limits.cap) {
            throw BudgetRefused(BudgetFault::insufficient);
        }
        return remaining(limits.cap, fixed);
    }

    explicit TransactionBudget(BudgetLimits limits)
        : limits_(limits), worker_capacity_(worker_capacity(limits)),
          used_{baseline(limits), Bytes::zero(), Bytes::zero(), Bytes::zero(), Bytes::zero()} {}

    void release(Bucket bucket, Bytes amount) noexcept {
        std::lock_guard lock(mutex_);
        used_.*bucket = remaining(used_.*bucket, amount);
    }

  public:
    static TransactionBudget &process(BudgetLimits limits) {
        static TransactionBudget pool(limits);
        if (pool.limits_ != limits) {
            throw BudgetRefused(BudgetFault::configuration_changed);
        }
        return pool;
    }

    class Charge {
        friend class TransactionBudget;
        TransactionBudget *pool_;
        Bucket bucket_;
        Bytes amount_;

        Charge(TransactionBudget &pool, Bucket bucket, Bytes amount) noexcept
            : pool_(&pool), bucket_(bucket), amount_(amount) {}

      public:
        Charge(const Charge &) = delete;
        Charge &operator=(const Charge &) = delete;

        Charge(Charge &&other) noexcept
            : pool_(std::exchange(other.pool_, nullptr)), bucket_(other.bucket_),
              amount_(other.amount_) {}

        ~Charge() {
            if (pool_) {
                pool_->release(bucket_, amount_);
            }
        }
    };

  private:
    Charge admit(Bucket bucket, Bytes capacity, Bytes amount, BudgetFault fault) {
        std::lock_guard lock(mutex_);
        auto &used = used_.*bucket;
        if (amount.is_zero()) {
            throw BudgetRefused(BudgetFault::empty_partition);
        }
        if (remaining(capacity, used) < amount) {
            throw BudgetRefused(fault);
        }
        used = used + amount;
        return Charge(*this, bucket, amount);
    }

  public:
    [[nodiscard]] Charge worker() {
        return admit(&Usage::workers, worker_capacity_, limits_.window, BudgetFault::worker_busy);
    }

    Bytes window() const noexcept {
        return limits_.window;
    }

    [[nodiscard]] Charge recovery() {
        return admit(&Usage::recovery, limits_.window, limits_.window, BudgetFault::recovery_busy);
    }

    [[nodiscard]] Charge cache(Bytes amount) {
        return admit(&Usage::cache, limits_.cache, amount, BudgetFault::cache_full);
    }

    [[nodiscard]] Charge progress(Bytes amount) {
        return admit(&Usage::progress, limits_.progress, amount, BudgetFault::progress_busy);
    }

    Usage usage() {
        std::lock_guard lock(mutex_);
        return used_;
    }
};

} // namespace gyldan::shared::candidate
