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

    struct Charge {
        std::uint64_t bytes;

        explicit Charge(std::uint64_t n) : bytes(n) {
            if (live > limit_bytes || n > limit_bytes - live) {
                throw MappingLimit{};
            }
            live += n;
            peak = std::max(peak, live);
        }

        ~Charge() {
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
            unmap(number);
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
    void trim() {
        if (windows) {
            std::size_t count = 0;
            for (const auto &item : context_handle()->owned) {
                const auto n = item->registration.number;
                if (state(n) == m::MappingState::mapped) {
                    ++count;
                    release(n);
                }
            }
            high_water = std::max(high_water, count);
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
            size};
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
    Space space{Space::open(fixture.folder, config, m::Access::writer)};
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
