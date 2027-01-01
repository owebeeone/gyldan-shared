#include "transaction_budget.h"
#include <atomic>
#include <cstdio>
#include <latch>
#include <limits>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <vector>

namespace {

using namespace gyldan::shared::candidate;
using Bytes = gyldan::base::ByteCount;

struct Reservation {
    void *base;
    Bytes length;
};

struct Traits {
    using address_tables = AddressTables<Reservation>;
    using mutex = std::mutex;
};

struct MinimumTraits : Traits {};

struct SecondReservation : Reservation {};

using Pool = TransactionBudget<Traits>;
constexpr auto table = Traits::address_tables::allowance();
constexpr auto window = Bytes::kibibytes(32);
constexpr auto runtime = Bytes::kibibytes(8);
constexpr auto progress = Bytes::kibibytes(4);
constexpr auto cache = Bytes::kibibytes(16);
constexpr auto minimum = runtime + table + progress + window + cache;
constexpr BudgetLimits test_limits{minimum + window + window, runtime, progress, window, cache};
constexpr auto maximum = Bytes::bytes(std::numeric_limits<Bytes::representation>::max());
static_assert(table > Bytes::mebibytes(512) + Bytes::kibibytes(64));
static_assert(AddressTables<Reservation, SecondReservation>::allowance() == table + table);
static_assert(!std::is_copy_constructible_v<Pool::Charge>);
static_assert(std::is_nothrow_move_constructible_v<Pool::Charge>);

void require(bool ok, const char *message) {
    if (!ok) {
        throw std::runtime_error(message);
    }
}

template <class Try> void refused(BudgetFault reason, Try attempt) {
    try {
        attempt();
    } catch (const BudgetRefused &error) {
        require(error.reason() == reason, "incorrect refusal");
        return;
    }
    throw std::runtime_error("expected refusal");
}

void configuration() {
    using Minimum = TransactionBudget<MinimumTraits>;
    auto config = test_limits;
    config.window = Bytes::zero();
    refused(BudgetFault::empty_partition, [&] { Minimum::process(config); });
    config = test_limits;
    config.cap = minimum;
    config.runtime = config.runtime + Bytes::bytes(1);
    refused(BudgetFault::insufficient, [&] { Minimum::process(config); });
    config.runtime = maximum;
    try {
        Minimum::process(config);
        throw std::runtime_error("baseline wrapped");
    } catch (const gyldan::base::InvalidArgument &error) {
        require(error.reason() == gyldan::base::ArgumentFault::result_does_not_fit,
                "unexpected arithmetic failure");
    }
    config.runtime = runtime;
    auto &pool = Minimum::process(config);
    refused(BudgetFault::configuration_changed, [&] { Minimum::process(test_limits); });
    refused(BudgetFault::worker_busy, [&] { (void)pool.worker(); });
    const auto idle = pool.usage();
    {
        auto pages = pool.cache(cache);
        auto recovery = pool.recovery();
        auto emergency = pool.progress(progress);
        require(pool.usage().recovery == window, "minimum lost recovery capacity");
        refused(BudgetFault::recovery_busy, [&] { (void)pool.recovery(); });
        refused(BudgetFault::progress_busy, [&] { (void)pool.progress(Bytes::bytes(1)); });
    }
    require(pool.usage() == idle, "minimum leaked charges");
}

void lifecycle() {
    auto &pool = Pool::process(test_limits);
    const auto idle = pool.usage();
    require(idle.baseline == runtime + table, "missing MAP-18 allowance");

    struct Cancelled {};

    try {
        auto outer = pool.worker();
        auto inner = Pool::process(test_limits).worker();
        auto transferred = std::move(inner);
        auto first = pool.cache(Bytes::bytes(1));
        auto last = pool.cache(
            distance(gyldan::base::ByteOffset::at(1), gyldan::base::ByteOffset::zero() + cache));
        auto full = pool.usage();
        require(full.workers == window + window && full.cache == cache, "charges not shared");
        refused(BudgetFault::cache_full, [&] { (void)pool.cache(maximum); });
        refused(BudgetFault::cache_full, [&] { (void)pool.cache(Bytes::bytes(1)); });
        refused(BudgetFault::empty_partition, [&] { (void)pool.progress(Bytes::zero()); });
        refused(BudgetFault::worker_busy, [&] { (void)pool.worker(); });
        require(pool.usage() == full, "refusal changed accounting");
        throw Cancelled{};
    } catch (const Cancelled &) {
    }
    require(pool.usage() == idle, "unwinding leaked charges");
    for (int pass = 0; pass < 10; ++pass) {
        auto page = pool.cache(cache);
        auto recovery = pool.recovery();
        require(pool.usage().baseline == idle.baseline, "permanent address allowance changed");
    }
    require(pool.usage() == idle, "eviction refunded or duplicated permanent storage");
}

void concurrent_workers() {
    auto &pool = Pool::process(test_limits);
    const auto idle = pool.usage();
    constexpr int competitors = 12;
    std::latch ready(competitors);
    std::latch release(1);
    std::atomic<int> busy{};
    std::vector<std::jthread> threads;

    // Release admitted workers before joining even if thread creation or
    // recovery admission fails.
    struct Unblock {
        std::latch &gate;
        bool pending = true;

        ~Unblock() {
            if (pending) {
                gate.count_down();
            }
        }
    } unblock{release};

    for (int i = 0; i < competitors; ++i) {
        threads.emplace_back([&] {
            try {
                auto worker = Pool::process(test_limits).worker();
                ready.count_down();
                release.wait();
            } catch (const BudgetRefused &error) {
                if (error.reason() == BudgetFault::worker_busy) {
                    ++busy;
                }
                ready.count_down();
            }
        });
    }
    ready.wait();
    const auto saturated = pool.usage();
    {
        auto recovery = pool.recovery();
        auto emergency = pool.progress(progress);
        release.count_down();
        unblock.pending = false;
    }
    threads.clear();
    require(saturated.workers == window + window && busy == competitors - 2,
            "concurrent workers escaped the cap");
    require(pool.usage() == idle, "thread exit leaked charges");
}

} // namespace

int main() {
    try {
        configuration();
        lifecycle();
        concurrent_workers();
        std::puts("transaction budget tests passed");
        return 0;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
