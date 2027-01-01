#pragma once
// Physical feasibility experiment. All files are in disposable private units.
#include <gyldan/shared/native_store.h>
#include <filesystem>
#include <iostream>
#include <string>

namespace gyldan::shared::candidate::physical {
namespace b = gyldan::base;
namespace m = gyldan::mapped;
namespace g = gyldan::generations;
namespace f = gyldan::files;
namespace c = gyldan::catalog;
namespace s = gyldan::shared;

inline void require(bool ok, const char *reason) {
    if (!ok) {
        throw std::runtime_error(reason);
    }
}

// The fixture owns each file exclusively. Charge its entire length before
// mapping, including roots, prepared files and simultaneous replay units.
struct MappingLimit : std::runtime_error {
    MappingLimit() : std::runtime_error("private mapping limit") {}
};

struct MeasuredMapping : f::Mapping {
    inline static thread_local std::uint64_t live = 0, peak = 0;
    inline static thread_local std::uint64_t limit_bytes = UINT64_MAX;
    inline static thread_local std::uint64_t tick = 0;
    inline static thread_local std::string_view phase = "setup";
    inline static thread_local unsigned row = 0;
    inline static thread_local std::uint64_t start = 0;

    static void mark(std::string_view stage, unsigned at) {
        phase = stage;
        row = at;
        start = live;
    }

    struct Charge {
        std::uint64_t bytes;
        inline static thread_local Charge *head = nullptr;
        Charge *next = nullptr;
        Charge **link = nullptr;
        const void *base = nullptr;
        std::uint64_t used = ++tick;

        explicit Charge(std::uint64_t n) : bytes(n) {
            if (live > limit_bytes || n > limit_bytes - live) {
                throw MappingLimit{};
            }
            live += n;
            peak = std::max(peak, live);
            link = &head;
            next = head;
            if (next) {
                next->link = &next;
            }
            head = this;
        }

        Charge(const Charge &) = delete;
        Charge &operator=(const Charge &) = delete;

        ~Charge() {
            *link = next;
            if (next) {
                next->link = link;
            }
            live -= bytes;
        }
    };

    std::unique_ptr<Charge> charge;

    static MeasuredMapping map(f::DiskFolders::folder::file &file, b::Alignment alignment,
                               f::MappingAccess access,
                               f::AddressLimit limit = f::AddressLimit::none()) {
        auto pin = std::make_unique<Charge>(b::NumberAccess::raw(file.length()));
        auto mapped = f::Mapping::map(file, alignment, access, limit);
        require(b::NumberAccess::raw(mapped.length()) == pin->bytes, "private file changed");
        pin->base = mapped.base();
        return {std::move(mapped), std::move(pin)};
    }
};

using FileSpace = m::SegmentFiles<m::MappedTraits<f::DiskFolders::folder, MeasuredMapping>>;

// Only a disposable shadow may satisfy a segment miss synchronously.
// On the real pass, inherit the normal refusal even during finalization.
struct Space : FileSpace {
    static constexpr bool delegate_fixed_leases = true;
    using Parent = FileSpace;
    inline static thread_local Space *shadow = nullptr;
    inline static thread_local std::size_t accesses = 0;
    inline static thread_local std::size_t access_bytes = 0;
    inline static thread_local std::size_t address_bytes = 0;
    inline static thread_local bool windows = false;
    inline static thread_local std::size_t evictions = 0;
    inline static thread_local std::size_t high_water = 0;
    inline static thread_local unsigned hot = 0;
    inline static thread_local unsigned retain = 6;
    inline static thread_local auto capacity_hint = m::SegmentSize::standard();
    inline static thread_local bool close_files = false;
    inline static thread_local bool activate_cold = false;
    inline static thread_local unsigned read_retries = 0;
    using Parent::view;

    static g::SegmentView view(context *s, m::SegmentNumber number) {
        auto result = Parent::view(s, number);
        if (hot && result.is_known() && number != m::SegmentNumber::control()) {
            s->slots.segment(number)->mapping->charge->used = ++MeasuredMapping::tick;
        }
        return result;
    }

    static void check_registered_payload(const void *payload) {
        if (windows) {
            const auto location = Parent::locate(payload);
            require(location && location->segment == m::SegmentNumber::first(),
                    "copied object escaped pinned first segment");
        }
    }

    void release(m::SegmentNumber number) {
        if (windows && number != m::SegmentNumber::first() &&
            state(number) == m::MappingState::mapped) {
            if (close_files) {
                detach_private(number);
                require(!context_handle()->slots.segment(number)->file, "retained cold handle");
            } else {
                unmap(number);
            }
            ++evictions;
        }
    }

    void provision(m::SegmentNumber last) {
        if (!windows) {
            prepare_through(last);
            return;
        }
        for (auto n = m::SegmentNumber::first();; n = n.next()) {
            prepare_segment(n);
            release(n);
            if (n == last) {
                break;
            }
        }
    }

    // Only used in a private, single-threaded unit, between complete
    // operations. No fixed leases or borrowed payloads survive the boundary.
    void reserve_tree() {
        if (hot && MeasuredMapping::live > 48ULL * 1024 * 1024) {
            trim(retain);
        }
    }

    void boundary(std::uint64_t rows) {
        if (hot) {
            if (MeasuredMapping::live > 64ULL * 1024 * 1024) {
                trim(hot);
            }
        } else if (rows % 32 == 0) {
            trim();
        }
    }

    void trim(unsigned keep = 0) {
        if (windows) {
            // Scan active mappings only. Collect coordinates before eviction
            // since unmap removes the corresponding charge from the list.
            using Entry = std::pair<std::uint64_t, m::SegmentNumber>;
            std::vector<Entry> eligible;
            for (auto *item = MeasuredMapping::Charge::head; item; item = item->next) {
                const auto found = Parent::locate(item->base);
                if (found && found->space == context_handle() &&
                    found->segment != m::SegmentNumber::control() &&
                    found->segment != m::SegmentNumber::first()) {
                    eligible.emplace_back(item->used, found->segment);
                }
            }
            high_water = std::max(high_water, eligible.size() + 1);
            std::sort(eligible.begin(), eligible.end(), std::greater<>{});
            for (std::size_t i = keep; i < eligible.size(); ++i) {
                release(eligible[i].second);
            }
        }
    }

    static void observe_table(std::size_t count, std::size_t records, std::size_t nodes) noexcept {
        accesses = count;
        access_bytes = records;
        address_bytes = nodes;
    }

    template <gyldan::store::Checking Check> static auto writer_snapshot(const Space &space) {
        Parent::check_writer_current(space.context_handle());
        return g::Snapshot<Space, Check>::latest(space);
    }

    static g::SegmentView create(context *state, m::SegmentNumber number, m::SegmentSize size) {
        if (shadow && shadow->context_handle() == state && size == capacity(state)) {
            shadow->prepare_segment(number);
            return view(state, number);
        }
        return Parent::create(state, number, size);
    }
};

struct Scope {
    explicit Scope(Space &space) {
        require(!Space::shadow, "nested shadow");
        Space::shadow = &space;
    }

    ~Scope() {
        Space::shadow = nullptr;
    }
};

using Base = g::GenerationStore<Space>;
using Backend = gyldan::engine::ConfiguredUnitStorage<Base>;
using DirectBase = g::GenerationStore<Space, g::HeapLock, store::Checking::checked>;
using DirectBackend = gyldan::engine::ConfiguredUnitStorage<DirectBase, store::Checking::unchecked>;

inline m::UnitSpec spec(m::SegmentSize size = m::SegmentSize::smallest()) {
    const auto id = b::Uuid::parse("00000000-0000-4000-8000-000000000001");
    return {{c::DatabaseStem::from_text("shadow"),
             {c::DatabaseId::from_uuid(id), c::UnitId::from_uuid(id), {}}},
            c::WorkingSetId::from_uuid(b::Uuid::parse("00000000-0000-4000-8000-000000000002")),
            m::Tier::of(1),
            size,
            Space::hot ? m::Availability::rebuilding : m::Availability::ready};
}

struct Fixture {
    std::filesystem::path path = std::filesystem::temp_directory_path() /
                                 ("gyldan-capacity-" + f::SystemUuidSource{}.next().text());
    f::DiskFolders folders;
    f::DiskFolders::folder folder = [&] {
        require(std::filesystem::create_directory(path), "temporary directory collision");
        return folders.open(f::FolderPath::from_native(path));
    }();

    explicit Fixture(m::SegmentSize size) {
        auto initial = Space::create_unit(folder, spec(size));
        initial.record_boot();
    }

    ~Fixture() {
        try {
            for (const auto &name : folder.entries()) {
                folder.remove(name);
            }
            std::filesystem::remove(path);
        } catch (...) {
            // Never mask the failure that brought the fixture here.
        }
    }
};

template <class Provider, class Storage> struct TestUnit {
    using BackendType = Storage;
    m::UnitSpec config;
    Fixture fixture;

    explicit TestUnit(m::SegmentSize size = m::SegmentSize::smallest())
        : config(spec(size)), fixture(size) {}

    s::NativeUnitStorage<>::AuthorityType authority{fixture.folder};
    s::NativeUnitStorage<>::Lease lease =
        authority.unit(config.naming.handle.database, config.naming.handle.unit);
    // All test units are private and have an exclusive lease. Use the
    // rebuild directory to bind files once before any data segments exist.
    Space space = [&] {
        if (Space::hot) {
            auto source = Space::open(fixture.folder, config, m::Access::rebuilding);
            return Space{source.private_rebuild_peer()};
        }
        return Space{Space::open(fixture.folder, config, m::Access::writer)};
    }();
    std::shared_ptr<Provider> store = std::make_shared<Provider>(space, g::HeapLock::Name{});
    Storage backend{store, config.tree_layout};
};

using Unit = TestUnit<Base, Backend>;
using DirectUnit = TestUnit<DirectBase, DirectBackend>;

struct Difference {};

inline void compare(auto &shadow, auto &actual, const g::Checkpoint &planned,
                    const g::Checkpoint &candidate) {
    if (planned != candidate) {
        throw Difference{};
    }
    const auto mark = planned.allocation_mark();
    for (auto n = m::SegmentNumber::at(1);; n = n.next()) {
        const auto source = shadow.space.view(n);
        const auto target = actual.space.view(n);
        const auto tail = n == mark.segment();
        if (!source.is_known() || !target.is_known() || source.end() != target.end() ||
            source.first_object() != target.first_object()) {
            throw Difference{};
        }
        const auto end = tail ? mark.next_free() : source.end();
        const auto first = source.first_object();
        if (end < first || end > source.end() ||
            !std::equal(source.address(first), source.address(end), target.address(first))) {
            throw Difference{};
        }
        shadow.space.release(n);
        actual.space.release(n);
        if (tail) {
            return;
        }
    }
}

} // namespace gyldan::shared::candidate::physical
