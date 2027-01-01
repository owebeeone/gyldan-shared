// Physical feasibility experiment. All files are in disposable private units.
#include <gyldan/shared/native_store.h>
#include <filesystem>
#include <iostream>
#include <string>

namespace {
namespace b = gyldan::base;
namespace m = gyldan::mapped;
namespace g = gyldan::generations;
namespace f = gyldan::files;
namespace c = gyldan::catalog;
namespace s = gyldan::shared;

void require(bool ok, const char *reason) {
    if (!ok) {
        throw std::runtime_error(reason);
    }
}

// Only a disposable shadow may satisfy a segment miss synchronously.
// On the real pass, inherit the normal refusal even during finalization.
struct Space : m::SegmentFiles<> {
    using Parent = m::SegmentFiles<>;
    inline static thread_local Space *shadow = nullptr;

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

m::UnitSpec spec() {
    const auto id = b::Uuid::parse("00000000-0000-4000-8000-000000000001");
    return {{c::DatabaseStem::from_text("shadow"),
             {c::DatabaseId::from_uuid(id), c::UnitId::from_uuid(id), {}}},
            c::WorkingSetId::from_uuid(b::Uuid::parse("00000000-0000-4000-8000-000000000002")),
            m::Tier::of(1),
            m::SegmentSize::smallest()};
}

struct Fixture {
    std::filesystem::path path = std::filesystem::temp_directory_path() /
                                 ("gyldan-capacity-" + f::SystemUuidSource{}.next().text());
    f::DiskFolders folders;
    f::DiskFolders::folder folder = [&] {
        require(std::filesystem::create_directory(path), "temporary directory collision");
        return folders.open(f::FolderPath::from_native(path));
    }();

    Fixture() {
        auto initial = Space::create_unit(folder, spec());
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

struct Unit {
    Fixture fixture;
    s::NativeUnitStorage<>::AuthorityType authority{fixture.folder};
    s::NativeUnitStorage<>::Lease lease =
        authority.unit(spec().naming.handle.database, spec().naming.handle.unit);
    Space space{Space::open(fixture.folder, spec(), m::Access::writer)};
    std::shared_ptr<Base> store = std::make_shared<Base>(space, g::HeapLock::Name{});
    Backend backend{store, spec().tree_layout};
};

auto bytes(const std::string &value) {
    return std::as_bytes(std::span(value.data(), value.size()));
}

enum class Shape { distinct, hot, divergent, fresh };

auto seed(Unit &unit) {
    unit.space.prepare_segment(m::SegmentNumber::at(1));
    auto writer = unit.backend.begin();
    writer->put(bytes("old"), bytes("retain"));
    writer->put(bytes("hot"), bytes("before"));
    return writer->commit();
}

auto apply(Unit &unit, Shape shape, auto hook) {
    auto writer = unit.backend.begin();
    const auto first = writer->intern(bytes("stable"));
    for (unsigned i = 0; i < 80; ++i) {
        const auto key = shape == Shape::hot ? "hot" : "key-" + std::to_string(i);
        std::string value(48000, 's');
        value += std::to_string(i);
        if (shape == Shape::divergent && i == 37) {
            value.front() = 'x';
        }
        if (shape == Shape::fresh) {
            const auto k = bytes(key);
            const auto v = bytes(value);
            const Backend::FreshRow row{{k.begin(), k.end()}, {v.begin(), v.end()}};
            writer->put_fresh(std::span(&row, 1));
        } else {
            writer->put(bytes(key), bytes(value));
        }
    }
    require(first == writer->intern(bytes("stable")), "intern changed within apply");
    auto view = writer->commit(hook);
    const auto found = view.find_intern(bytes("stable"));
    require(found && *found == first, "published intern differs from writer");
    return view;
}

struct Difference {};

void compare(Unit &shadow, Unit &actual, const g::Checkpoint &planned,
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

void check(Shape shape, bool mismatch) {
    Unit shadow;
    Unit actual;
    const auto old_shadow = seed(shadow);
    const auto old_actual = seed(actual);
    const auto before = actual.store->latest().snapshot().checkpoint();
    compare(shadow, actual, shadow.store->latest().snapshot().checkpoint(), before);
    const auto build = [&] {
        Scope scope(shadow.space);
        return apply(shadow, shape, [] {});
    };
    const auto source = build();
    const auto plan = shadow.store->latest().snapshot().checkpoint();
    const auto last = plan.allocation_mark().segment();
    require(b::NumberAccess::raw(last) >= 80, "rollover coverage lost");
    actual.space.prepare_through(last);
    require(actual.store->latest().snapshot().checkpoint() == before, "starting frontier moved");
    unsigned hooks = 0;
    try {
        const auto result =
            apply(actual, mismatch ? Shape::divergent : shape, [&](const Base::published &pending) {
                actual.lease.proof_handle()->check_exclusive();
                compare(shadow, actual, plan, pending.snapshot().checkpoint());
                ++hooks;
            });
        require(!mismatch && hooks == 1, "unexpected durability boundary");
        require(result.find_intern(bytes("stable")) == source.find_intern(bytes("stable")),
                "shadow intern mismatch");
        require(result.get(bytes(shape == Shape::hot ? "hot" : "key-79")).has_value(),
                "missing final value");
    } catch (const Difference &) {
        require(mismatch && hooks == 0 && actual.store->latest().snapshot().checkpoint() == before,
                "divergence reached publication");
    }
    for (const auto *old : {&old_shadow, &old_actual}) {
        const auto retained = old->get(bytes("hot"));
        require(retained && std::ranges::equal(*retained, bytes("before")), "old view changed");
    }
    std::cout << "segments=" << b::NumberAccess::raw(last) << " hooks=" << hooks << '\n';
}
} // namespace

int main() {
    try {
        check(Shape::distinct, false);
        check(Shape::hot, false);
        check(Shape::fresh, false);
        check(Shape::distinct, true);
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
