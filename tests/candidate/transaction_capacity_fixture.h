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

// Only a disposable shadow may satisfy a segment miss synchronously.
// On the real pass, inherit the normal refusal even during finalization.
struct Space : m::SegmentFiles<> {
    static constexpr bool delegate_fixed_leases = true;
    using Parent = m::SegmentFiles<>;
    inline static thread_local Space *shadow = nullptr;
    inline static thread_local std::size_t accesses = 0;
    inline static thread_local std::size_t access_bytes = 0;
    inline static thread_local std::size_t address_bytes = 0;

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
        if (tail) {
            return;
        }
    }
}

} // namespace gyldan::shared::candidate::physical
