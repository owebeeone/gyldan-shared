#include "transaction_workspace.h"
#include <gyldan/mapped/address_table.h>
#include <filesystem>
#include <iostream>
#include <string>

namespace {
namespace b = gyldan::base;
namespace c = gyldan::shared::candidate;
namespace f = gyldan::files;
namespace m = gyldan::mapped;
using Count = b::ByteCount;

struct Reservation {
    f::Reservation data;
    inline static unsigned requests = 0;

    static Reservation reserve(Count size) {
        auto data = f::Reservation::reserve(size);
        ++requests;
        return {std::move(data)};
    }

    auto base() const noexcept {
        return data.base();
    }
};

struct Traits {
    using mutex = std::mutex;
    using address_tables = c::AddressTables<Reservation>;
    static constexpr Count file_budget = Count::kibibytes(16);
    static constexpr Count pin_budget = Count::kibibytes(1);
    static constexpr Count io_window = Count::kibibytes(64);
};

using Pool = c::TransactionBudget<Traits>;
using Workspace = c::TransactionWorkspace<Traits, f::DiskFolders::folder>;

void require(bool ok) {
    if (!ok) {
        throw std::runtime_error("workspace invariant failed");
    }
}

void registry(Pool &pool) {
    const auto baseline = pool.usage();
    using Table = m::detail::AddressTable<Reservation>;
    for (unsigned pass = 0; pass < 2; ++pass) {
        for (std::uintptr_t i = 1; i <= 64; ++i) {
            m::detail::AddressRegistration record{};
            record.base = reinterpret_cast<std::byte *>(i << 35);
            record.capacity = 65536;
            Table::install(record);
            require(Table::find(record.base) == &record);
            Table::remove(record);
            require(!Table::find(record.base));
        }
        require(Reservation::requests == 64 && pool.usage() == baseline);
    }
}

std::optional<std::string> read_key(const Workspace::Snapshot &view, std::string_view key) {
    std::optional<std::string> result;
    view.lookup(b::view_of(key), [&](std::optional<b::ByteView> part) {
        if (part) {
            if (!result) {
                result.emplace();
            }
            result->append(part->begin(), part->end());
        }
    });
    return result;
}

void run(Pool &pool, f::DiskFolders::folder &folder) {
    const auto idle = pool.usage();
    constexpr c::ScratchLimits limits{Count::mebibytes(1), Count::bytes(512)};
    c::ScratchVolume storage(Count::mebibytes(2));
    {
        auto retained = [&] {
            Workspace first(pool, storage, folder, limits);
            first.stage([](auto put) {
                put(b::view_of("a"), b::view_of("one"));
                put(b::view_of("empty"), {});
            });
            const auto old = first.snapshot();
            try {
                first.stage([](auto put) {
                    put(b::view_of("a"), b::view_of("partial"));
                    try {
                        const std::string oversized(1024 * 1024, 'z');
                        put(b::view_of("b"), b::view_of(oversized));
                    } catch (const c::ScratchFull &) {
                    }
                });
                throw std::runtime_error("suppressed error allowed partial call");
            } catch (const c::ScratchFull &) {
                require(read_key(first.snapshot(), "a") == "one");
            }
            try {
                first.stage([&](auto put) {
                    put(b::view_of("a"), b::view_of("invalid"));
                    first.stage([](auto) {});
                });
                throw std::runtime_error("accepted reentry");
            } catch (const std::logic_error &) {
                require(read_key(first.snapshot(), "a") == "one");
            }
            first.stage([](auto put) {
                const std::string payload(1300, 'v');
                put(b::view_of("a"), b::view_of(payload));
            });
            require(read_key(old, "a") == "one");
            require(read_key(old, "empty") == "");
            require(!read_key(old, "none"));
            Workspace second(pool, storage, folder, limits);
            second.merge(old, first.snapshot());
            require(read_key(second.snapshot(), "a") == std::string(1300, 'v'));
            try {
                Workspace extra(pool, storage, folder, limits);
                throw std::runtime_error("aggregate quota bypass");
            } catch (const c::ScratchFull &) {
                require(storage.allocated() == Count::mebibytes(2));
            }
            return second.snapshot();
        }();
        require(storage.allocated() == limits.quota);
        require(pool.usage().cache == Traits::file_budget + Traits::pin_budget);
        require(read_key(retained, "a") == std::string(1300, 'v'));
        auto recovery = pool.recovery();
        require(read_key(retained, "empty") == "");
        auto occupied = storage.reserve(limits.quota);
        unsigned chunks = 0;
        retained.lookup(b::view_of("a"), [&](std::optional<b::ByteView> chunk) {
            require(chunk && !chunk->empty());
            if (++chunks == 1) {
                auto last = std::move(retained);
                return;
            }
            try {
                Workspace replacement(pool, storage, folder, limits);
                throw std::runtime_error("refunded a live lookup");
            } catch (const c::ScratchFull &) {
                require(pool.usage().cache == Traits::file_budget);
            }
        });
        require(chunks == 3 && storage.allocated() == limits.quota);
        Workspace replacement(pool, storage, folder, limits);
    }
    require(storage.allocated().is_zero() && pool.usage() == idle);
}
} // namespace

int main() {
    try {
        const auto mib = Count::mebibytes(1);
        auto &pool = Pool::process({Count::mebibytes(600), Count::mebibytes(64), mib, mib, mib});
        registry(pool);
        const auto path = std::filesystem::temp_directory_path() /
                          ("gyldan-workspace-" + f::SystemUuidSource{}.next().text());
        require(std::filesystem::create_directory(path));
        {
            f::DiskFolders folders;
            auto folder = folders.open(f::FolderPath::from_native(path));
            run(pool, folder);
        }
        require(std::filesystem::remove(path));
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
