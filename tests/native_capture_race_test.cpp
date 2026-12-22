// Rendezvous changes only the timing of a real mapped publication load.
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <gyldan/shared/native_store.h>

namespace {
namespace s = gyldan::shared;
namespace m = gyldan::mapped;
namespace g = gyldan::generations;
namespace f = gyldan::files;
namespace c = gyldan::catalog;
namespace b = gyldan::base;
using Traits = m::MappedTraits<>;
using Native = s::NativeUnitStorage<>;
using Space = Native::Space;

void require(bool value, const char *message) {
    if (!value) {
        throw std::runtime_error(message);
    }
}

auto bytes(const std::string &value) {
    return std::as_bytes(std::span(value.data(), value.size()));
}

std::string text(std::span<const std::byte> value) {
    return {reinterpret_cast<const char *>(value.data()), value.size()};
}

struct Rendezvous {
    std::mutex mutex;
    std::condition_variable changed;
    bool intercepted = false;
    bool at_load = false;
    bool permit_load = false;
    bool loaded = false;
    bool permit_return = false;
    bool cancelled = false;
    std::uint64_t observed = 0;

    template <class Predicate> void wait(std::unique_lock<std::mutex> &held, Predicate predicate) {
        if (!changed.wait_for(held, std::chrono::seconds(15),
                              [&] { return cancelled || predicate(); })) {
            throw std::runtime_error("mapped capture rendezvous timed out");
        }
        if (cancelled) {
            throw std::runtime_error("mapped capture rendezvous cancelled");
        }
    }

    void cancel() noexcept {
        std::lock_guard held(mutex);
        cancelled = true;
        changed.notify_all();
    }
};

class RaceSpace : public Space {
  public:
    inline static thread_local Rendezvous *rendezvous = nullptr;
    inline static thread_local bool inside_snapshot = false;

    explicit RaceSpace(Space space) : Space(std::move(space)) {}

    RaceSpace private_rebuild_peer() const {
        return RaceSpace(Space::private_rebuild_peer());
    }

    RaceSpace writer_retry_peer() const {
        return RaceSpace(Space::writer_retry_peer());
    }

    static RaceSpace open(Traits::folder folder, m::UnitSpec spec,
                          m::Access access = m::Access::reader, Traits::boot boot = {},
                          Traits::uuids uuids = {}) {
        return RaceSpace(Space::open(std::move(folder), std::move(spec), access, std::move(boot),
                                     std::move(uuids)));
    }

    static void check_current(context *state) {
        Space::check_current(state);
        if (rendezvous) {
            inside_snapshot = !inside_snapshot;
        }
    }

    struct Publication {
        Space::Publication base;

        std::uint64_t load(std::memory_order order = std::memory_order_seq_cst) const {
            auto *gate = rendezvous;
            if (!gate || !inside_snapshot) {
                return base.load(order);
            }
            std::unique_lock held(gate->mutex);
            if (gate->intercepted) {
                return base.load(order);
            }
            gate->intercepted = true;
            gate->at_load = true;
            gate->changed.notify_all();
            gate->wait(held, [&] { return gate->permit_load; });
            held.unlock();
            const auto value = base.load(order);
            held.lock();
            gate->observed = value;
            gate->loaded = true;
            gate->changed.notify_all();
            gate->wait(held, [&] { return gate->permit_return; });
            return value;
        }

        void store(std::uint64_t value,
                   std::memory_order order = std::memory_order_seq_cst) const noexcept {
            base.store(value, order);
        }
    };

    static Publication publication(context *state) noexcept {
        return {Space::publication(state)};
    }

    template <g::Checking Check>
    static g::Snapshot<RaceSpace, Check> writer_snapshot(const RaceSpace &space) {
        Space::check_writer_current(space.context_handle());
        return g::Snapshot<RaceSpace, Check>::latest(space);
    }
};

struct RaceBinding {
    using Space = RaceSpace;
};

using Reader = s::NativeUnitStorage<Traits, f::SystemProcess, RaceBinding>;
static_assert(g::DatabaseSpace<RaceSpace>);

struct Fixture {
    std::filesystem::path parent = std::filesystem::temp_directory_path();
    std::filesystem::path path = parent / ("shared-capture-" + f::SystemUuidSource{}.next().text());
    f::DiskFolders folders;
    Traits::folder folder = [&] {
        // Existing-directory scaffolding does not qualify durable creation.
        std::filesystem::create_directory(path);
        return folders.open(f::FolderPath::from_native(path));
    }();
    m::UnitSpec spec{
        {c::DatabaseStem::from_text("capture"),
         {c::DatabaseId::from_uuid(b::Uuid::parse("00000000-0000-4000-8000-000000000001")),
          c::UnitId::from_uuid(b::Uuid::parse("00000000-0000-4000-8000-000000000001")),
          {}}},
        c::WorkingSetId::from_uuid(b::Uuid::parse("00000000-0000-4000-8000-000000000002")),
        m::Tier::of(1),
        m::SegmentSize::smallest()};

    Fixture() {
        auto initial = Space::create_unit(folder, spec);
        initial.record_boot();
    }

    ~Fixture() {
        try {
            const auto absolute = std::filesystem::weakly_canonical(path);
            if (absolute.parent_path() != std::filesystem::weakly_canonical(parent) ||
                !absolute.filename().string().starts_with("shared-capture-")) {
                return;
            }
            for (const auto &name : folder.entries()) {
                folder.remove(name);
            }
            std::filesystem::remove(absolute);
        } catch (...) { /* Preserve the test failure. */
        }
    }
};

void capture_retries_across_a_complete_unavailable_interval() {
    Fixture fixture;
    Native writer(fixture.folder, fixture.spec, {}, {}, {}, m::Access::rebuilding);
    {
        auto tx = writer.begin();
        tx->put(bytes("row"), bytes("original"));
        static_cast<void>(tx->commit());
    }
    Reader reader(fixture.folder, fixture.spec);
    auto control = Space::open(fixture.folder, fixture.spec, m::Access::writer);
    const auto original =
        Space::publication(control.context_handle()).load(std::memory_order_acquire);
    Rendezvous gate;
    std::optional<Reader::View> captured;
    std::exception_ptr failure;
    std::jthread reading([&] {
        RaceSpace::rendezvous = &gate;
        RaceSpace::inside_snapshot = false;
        try {
            captured.emplace(reader.latest());
        } catch (...) {
            failure = std::current_exception();
        }
        RaceSpace::rendezvous = nullptr;
        RaceSpace::inside_snapshot = false;
    });

    struct CancelBeforeJoin {
        Rendezvous &gate;

        ~CancelBeforeJoin() {
            gate.cancel();
        }
    } cancel{gate};

    {
        std::unique_lock held(gate.mutex);
        gate.wait(held, [&] { return gate.at_load; });
    }
    // The reader passed its readiness precheck. Perform a genuine current-root
    // replay, publishing two real Engine indexed-storage generations while the
    // shared availability is zero throughout their construction.
    auto replay = control.begin_current_replay(control.snapshot());
    {
        auto tx = writer.begin();
        tx->put(bytes("row"), bytes("intermediate"));
        static_cast<void>(tx->commit());
    }
    const auto intermediate =
        Space::publication(control.context_handle()).load(std::memory_order_acquire);
    require(intermediate != original, "intermediate publication did not advance");
    {
        std::unique_lock held(gate.mutex);
        gate.permit_load = true;
        gate.changed.notify_all();
        gate.wait(held, [&] { return gate.loaded; });
        require(gate.observed == intermediate, "reader did not load the intermediate publication");
    }
    {
        auto tx = writer.begin();
        tx->put(bytes("row"), bytes("final"));
        static_cast<void>(tx->commit());
    }
    const auto final = Space::publication(control.context_handle()).load(std::memory_order_acquire);
    require(final != intermediate, "final publication did not advance");
    require(control.complete_current_replay(std::move(replay), control.snapshot().head()) ==
                Space::Activation::ready,
            "real replay did not restore ready availability");
    {
        std::lock_guard held(gate.mutex);
        gate.permit_return = true;
        gate.changed.notify_all();
    }
    reading.join();
    if (failure) {
        std::rethrow_exception(failure);
    }
    require(captured && text(*captured->get(bytes("row"))) == "final",
            "latest exposed an intermediate generation after readiness returned");
}
} // namespace

int main() {
    try {
        capture_retries_across_a_complete_unavailable_interval();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
