#include <array>
#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
#include <gyldan/shared/native_store.h>
#include <gyldan/shared/working_set_mapped.h>

namespace {
namespace s = gyldan::shared;
namespace m = gyldan::mapped;
namespace c = gyldan::catalog;
namespace f = gyldan::files;
namespace b = gyldan::base;
using Native = s::NativeUnitStorage<>;
using Space = Native::Space;

struct RetryObservedFolder : f::DiskFolders::folder {
    using Base = f::DiskFolders::folder;
    inline static unsigned scans = 0;

    explicit RetryObservedFolder(Base folder) : Base(std::move(folder)) {}

    void prune_expired_identities() const {
        ++scans;
        Base::prune_expired_identities();
    }
};

struct ObservedMapping {
    struct Lifetime {
        inline static std::uint64_t live = 0;
        inline static std::uint64_t peak = 0;
        std::uint64_t bytes;

        explicit Lifetime(b::ByteCount length) : bytes(b::NumberAccess::raw(length)) {
            live += bytes;
            peak = std::max(peak, live);
        }

        ~Lifetime() {
            live -= bytes;
        }
    };

    f::Mapping mapping;
    std::unique_ptr<Lifetime> lifetime;
    inline static bool fail_next = false;
    inline static unsigned maps = 0;
    inline static unsigned flushes = 0;

    static constexpr auto unit() noexcept {
        return f::Mapping::unit();
    }

    static ObservedMapping map(f::DiskFolders::folder::file &file, b::Alignment alignment,
                               f::MappingAccess access,
                               f::AddressLimit limit = f::AddressLimit::none()) {
        ++maps;
        if (std::exchange(fail_next, false)) {
            throw f::IoError(f::IoFault::map, std::make_error_code(std::errc::not_enough_memory),
                             f::IoSubject::system(f::SystemResource::address_space));
        }
        auto region = f::Mapping::map(file, alignment, access, limit);
        auto lifetime = std::make_unique<Lifetime>(region.length());
        return {std::move(region), std::move(lifetime)};
    }

    auto base() const noexcept {
        return mapping.base();
    }

    auto length() const noexcept {
        return mapping.length();
    }

    auto access() const noexcept {
        return mapping.access();
    }

    void make_read_only() {
        mapping.make_read_only();
    }

    auto make_durable(b::ByteOffset at, b::ByteCount count) {
        ++flushes;
        return mapping.make_durable(at, count);
    }
};

void require(bool value, const char *message) {
    if (!value) {
        throw std::runtime_error(message);
    }
}

b::Uuid uuid(unsigned value) {
    b::Uuid::Bytes bytes{};
    bytes.back() = static_cast<std::uint8_t>(value);
    return b::Uuid::from_bytes(bytes);
}

auto bytes(const std::string &value) {
    return std::as_bytes(std::span(value.data(), value.size()));
}

std::string text(std::span<const std::byte> value) {
    return std::string(reinterpret_cast<const char *>(value.data()), value.size());
}

m::UnitSpec specification(unsigned unit = 1) {
    return {{c::DatabaseStem::from_text("native"),
             {c::DatabaseId::from_uuid(uuid(1)), c::UnitId::from_uuid(uuid(unit)), {}}},
            c::WorkingSetId::from_uuid(uuid(unit + 40)),
            m::Tier::of(1),
            m::SegmentSize::smallest()};
}

struct Fixture {
    std::filesystem::path path = std::filesystem::temp_directory_path() /
                                 ("shared-native-" + f::SystemUuidSource{}.next().text());
    f::DiskFolders folders;
    f::DiskFolders::folder folder = [&] {
        // Folder creation is test scaffolding. Production uses the Files API.
        std::filesystem::create_directories(path);
        return folders.open(f::FolderPath::from_native(path));
    }();

    Fixture() {
        create(specification());
    }

    void create(const m::UnitSpec &selected) {
        auto space = Space::create_unit(folder, selected);
        space.record_boot();
    }

    ~Fixture() {
        try {
            const auto resolved = std::filesystem::weakly_canonical(path);
            const auto temporary =
                std::filesystem::weakly_canonical(std::filesystem::temp_directory_path());
            if (resolved.parent_path() != temporary ||
                !resolved.filename().string().starts_with("shared-native-")) {
                return;
            }
            for (const auto &name : folder.entries()) {
                folder.remove(name);
            }
            std::filesystem::remove_all(resolved);
        } catch (...) { /* A cleanup failure cannot replace the test result. */
        }
    }
};

void snapshots_and_transaction_scoped_locks() {
    Fixture fixture;
    Native first(fixture.folder, specification());
    Native second(fixture.folder, specification());
    const auto empty = first.latest();
    require(empty.empty(), "new unit was not empty");
    auto writing = first.begin();
    auto held = writing->proof_handle();
    bool excluded = false;
    try {
        static_cast<void>(second.begin());
    } catch (const gyldan::core::WriterBusy &) {
        excluded = true;
    }
    require(excluded, "second writer entered an occupied unit");
    writing->put(bytes("book"), bytes("first"));
    const auto intern = writing->intern(bytes("canonical"));
    writing->record(gyldan::engine::RecordNumberCodec::from_external(1), bytes("create"));
    const auto committed = writing->commit();
    require(held->status() == f::LockStatus::released, "commit retained native writer authority");
    require(empty.empty(), "publication changed a captured empty snapshot");
    require(text(*committed.get(bytes("book"))) == "first", "writer snapshot lost its value");
    require(committed.find_intern(bytes("canonical")) == intern,
            "intern identity was not persisted");
    require(text(committed.interned(intern)) == "canonical", "intern bytes changed");
    auto editing = second.begin();
    editing->put(bytes("book"), bytes("second"));
    const auto newer = editing->commit();
    require(text(*newer.get(bytes("book"))) == "second", "second commit was not visible");
    require(text(*committed.get(bytes("book"))) == "first",
            "old writer context snapshot was overwritten");
    require(text(*first.latest().get(bytes("book"))) == "second",
            "cached reader did not refresh publication");
    const auto previous = newer.previous();
    require(previous && text(*previous->get(bytes("book"))) == "first",
            "publication chain lost prior state");
}

void retained_publications_release_writer_mappings() {
    Fixture fixture;
    std::vector<Native::View> views;
    {
        Native storage(fixture.folder, specification());
        for (unsigned index = 0; index < 24; ++index) {
            std::weak_ptr<Space::context> writer_context;
            {
                auto tx = storage.begin();
                tx->put(bytes("value"), bytes(std::to_string(index)));
                writer_context = tx->space().pin();
                views.push_back(tx->commit());
            }
            require(writer_context.expired(),
                    "retained publication pinned a private writer mapping context");
            for (unsigned prior = 0; prior <= index; ++prior) {
                require(text(*views[prior].get(bytes("value"))) == std::to_string(prior),
                        "shared reader changed a retained publication");
            }
        }
    }
    // Captures must own the shared reader even after Native itself is gone.
    for (unsigned index = 0; index < views.size(); ++index) {
        require(text(*views[index].get(bytes("value"))) == std::to_string(index),
                "publication outlived neither its writer nor its storage owner");
        const auto previous = views[index].previous();
        require(index == 0
                    ? !previous
                    : previous && text(*previous->get(bytes("value"))) == std::to_string(index - 1),
                "shared reader lost immutable publication history");
    }
}

void retained_view_preparation_failure_precedes_durability() {
    Fixture fixture;
    using Observed = s::NativeUnitStorage<m::MappedTraits<f::DiskFolders::folder, ObservedMapping>>;
    Observed storage(fixture.folder, specification());
    const auto before = storage.latest();
    auto tx = storage.begin();
    tx->put(bytes("value"), bytes("not durable"));
    ObservedMapping::fail_next = true;
    unsigned durable_hooks = 0;
    bool failed = false;
    try {
        static_cast<void>(tx->commit([&] { ++durable_hooks; }));
    } catch (const f::IoError &) {
        failed = true;
    }
    require(failed && !ObservedMapping::fail_next,
            "reader preparation mapping failure was not exercised");
    require(durable_hooks == 0, "reader preparation failed after the durability hook");
    require(storage.latest().generation() == before.generation(),
            "reader preparation failure published a private generation");
    tx->abort();
    auto retry = storage.begin();
    retry->put(bytes("value"), bytes("committed"));
    const auto committed = retry->commit([&] { ++durable_hooks; });
    require(durable_hooks == 1 && text(*committed.get(bytes("value"))) == "committed",
            "reader preparation failure prevented a fresh commit");
    require(before.empty(), "failed candidate changed a retained empty view");
}

void abandoned_candidates_do_not_poison_shared_reader_indexes() {
    Fixture fixture;
    Native storage(fixture.folder, specification());
    std::vector<Native::View> views;
    for (unsigned index = 0; index < 12; ++index) {
        auto failed = storage.begin();
        // Vary reused allocation boundaries, including segment rollover.
        const std::string abandoned(8000 + index * 3701, 'x');
        failed->put(bytes("abandoned-" + std::to_string(index)), bytes(abandoned));
        bool refused = false;
        try {
            // A runtime-controlled refusal stops MSVC Release from treating
            // the hook as always throwing and reporting C4702 inside publish.
            static_cast<void>(failed->commit([] {
                const volatile bool refuse = true;
                if (refuse) {
                    throw std::runtime_error("durability refused");
                }
            }));
        } catch (const std::runtime_error &) {
            refused = true;
        }
        require(refused, "durability refusal was not exercised");
        auto retry = storage.begin();
        const std::string kept(101 + index * 19, static_cast<char>('a' + index));
        retry->put(bytes("kept"), bytes(kept));
        views.push_back(retry->commit());
        require(text(*views.back().get(bytes("kept"))) == kept,
                "abandoned candidate poisoned a later reader holder index");
        require(!views.back().get(bytes("abandoned-" + std::to_string(index))),
                "abandoned candidate became visible");
        for (unsigned prior = 0; prior < index; ++prior) {
            require(text(*views[prior].get(bytes("kept"))) ==
                        std::string(101 + prior * 19, static_cast<char>('a' + prior)),
                    "retiring a candidate reader invalidated an older snapshot");
        }
    }
}

void rollback_reuses_allocations_without_stale_bytes() {
    Fixture fixture;
    Native storage(fixture.folder, specification());
    const std::string key = "rollback";
    const std::string large(16000, 'a');
    const std::string small(300, 'b');
    {
        auto tx = storage.begin();
        tx->put(bytes(key), bytes(large));
        tx->intern(bytes("abandoned"));
        tx->abort();
    }
    require(storage.latest().empty(), "abort published a private root");
    auto retry = storage.begin();
    retry->put(bytes(key), bytes(small));
    const auto id = retry->intern(bytes("retained"));
    const auto view = retry->commit();
    require(text(*view.get(bytes(key))) == small, "allocation reuse exposed abandoned bytes");
    require(!view.find_intern(bytes("abandoned")), "abort retained an intern mapping");
    require(gyldan::engine::InternIdCodec::to_external(id) == 1,
            "abort consumed an intern identity");
    auto rejected = storage.begin();
    const auto before = rejected->allocation_mark();
    bool too_large = false;
    try {
        const std::string oversized(
            static_cast<std::size_t>(b::NumberAccess::raw(specification().capacity)), 'x');
        rejected->put(bytes("too-large"), bytes(oversized));
    } catch (const gyldan::engine::ValueTooLarge &) {
        too_large = true;
    }
    require(too_large, "oversized object was not refused");
    require(rejected->allocation_mark() == before,
            "oversized refusal changed published allocator start");
    require(!rejected->get(bytes("too-large")), "oversized refusal mutated the index");
    rejected->abort();
    require(text(*storage.latest().get(bytes(key))) == small,
            "failed transaction changed the prior publication");
}

struct ProbeReservation {
    f::Reservation memory;
    inline static unsigned leaves = 0;

    static ProbeReservation reserve(b::ByteCount size) {
        auto memory = f::Reservation::reserve(size);
        ++leaves;
        return {std::move(memory)};
    }

    auto base() const noexcept {
        return memory.base();
    }
};

struct ProbeTraits : m::MappedTraits<f::DiskFolders::folder, ObservedMapping, ProbeReservation> {
    // Fresh fixtures only. Bound the dirty allocation span per segment across
    // all retries, including gaps and padding between payloads.
    struct Span {
        std::uint64_t first;
        std::uint64_t end;
    };
    inline static std::array<Span, 128> spans{};
    inline static std::uint64_t allocated = 0;
    inline static std::uint64_t last_segment = 0;

    static void observe_allocation(m::SegmentNumber number, b::ByteOffset offset,
                                   b::ByteCount bytes) noexcept {
        allocated += b::NumberAccess::raw(bytes);
        last_segment =
            std::max(last_segment, static_cast<std::uint64_t>(b::NumberAccess::raw(number)));
        if (last_segment < spans.size()) {
            auto &span = spans[b::NumberAccess::raw(number)];
            const auto start = b::NumberAccess::raw(offset);
            span.first = span.end ? std::min(span.first, start) : start;
            span.end = std::max(span.end, start + b::NumberAccess::raw(bytes));
        }
    }

    inline static std::size_t restores = 0;
    inline static std::size_t repeats = 0;
    inline static std::size_t repeated_bytes = 0;

    static void observe_restore() noexcept {
        ++restores;
    }

    // This workload uses scalar puts only. Count accepted key and value bytes.
    static void observe_replay(const auto &operation) noexcept {
        ++repeats;
        repeated_bytes += operation.key.size() + operation.value.size();
    }
};

void prepared_rollover() {
    Fixture fixture;
    s::NativeUnitStorage<ProbeTraits> storage(fixture.folder, specification());
    auto seed = storage.begin();
    seed->put(bytes("seed"), bytes("old"));
    const auto first = seed->commit();
    for (const auto memory : {b::ByteCount::zero(), b::ByteCount::mebibytes(4)}) {
        auto writer = storage.begin();
        ProbeTraits::restores = ProbeTraits::repeats = 0;
        unsigned passes = 0, hooks = 0;
        const auto prefix = memory.is_zero() ? "spill" : "ram";
        writer->prepare_stream([&](auto &target) {
            ++passes;
            for (unsigned i = 0; i < 10; ++i) {
                const auto key = prefix + std::to_string(i);
                static_cast<void>(target.intern(bytes(key)));
                target.put(bytes(key), bytes(std::string(48000, 'z') + key));
            }
        }, memory);
        const auto view = writer->commit([&] { ++hooks; });
        require(passes == 2 && hooks == 1 && !ProbeTraits::restores && !ProbeTraits::repeats,
                "stream repeated a prefix or invoked another durability hook");
        for (unsigned i = 0; i < 10; ++i) {
            const auto key = prefix + std::to_string(i);
            require(!first.get(bytes(key)) && view.find_intern(bytes(key)) &&
                        text(*view.get(bytes(key))) == std::string(48000, 'z') + key,
                    "prepared application changed a value or damaged an older view");
        }
        require(text(*view.get(bytes("seed"))) == "old", "lost old value");
    }
    auto mismatch = storage.begin();
    unsigned passes = 0, hooks = 0;
    bool refused = false;
    try {
        mismatch->prepare_stream([&](auto &target) {
            target.put(bytes("new"), bytes(++passes == 1 ? "a" : "b"));
        });
        mismatch->commit([&] { ++hooks; });
    } catch (const b::Damaged &) {
        refused = true;
    }
    mismatch->abort();
    require(refused && !hooks && !storage.latest().get(bytes("new")),
            "divergent physical projection reached durability");
}

void measure_rollover() {
    for (const bool hot : {false, true}) {
        for (const unsigned count : {20U, 40U, 80U}) {
            Fixture fixture;
            ObservedMapping::maps = ObservedMapping::flushes = 0;
            require(ObservedMapping::Lifetime::live == 0, "mapping survived its fixture");
            ObservedMapping::Lifetime::peak = 0;
            ProbeTraits::allocated = ProbeTraits::last_segment = 0;
            ProbeTraits::spans.fill({});
            s::NativeUnitStorage<ProbeTraits> storage(fixture.folder, specification());
            auto writer = storage.begin();
            ProbeTraits::restores = ProbeTraits::repeats = ProbeTraits::repeated_bytes = 0;
            unsigned hooks = 0;
            const auto key = [hot](unsigned i) { return "entry-" + std::to_string(hot ? 0 : i); };
            const auto value = [](unsigned i) {
                return std::string(48000, 'z') + std::to_string(i);
            };
            for (unsigned i = 0; i < count; ++i) {
                writer->put(bytes(key(i)), bytes(value(i)));
            }
            const auto view = writer->commit([&] { ++hooks; });
            require(hooks == 1, "expected a single durability hook");
            for (unsigned i = 0; i < count; ++i) {
                const auto row = view.get(bytes(key(i)));
                require(row && text(*row) == value(hot ? count - 1 : i), "wrong rollover value");
            }
            require(ProbeTraits::last_segment < ProbeTraits::spans.size(), "probe span overflow");
            std::uint64_t dirty = 0;
            for (const auto &span : ProbeTraits::spans) {
                dirty += span.end - span.first;
            }
            require(dirty > 0 && dirty <= ObservedMapping::Lifetime::peak, "invalid dirty span");
            std::cout << "rollover hot=" << hot << " puts=" << count
                      << " restores=" << ProbeTraits::restores
                      << " repeated=" << ProbeTraits::repeats
                      << " repeated_bytes=" << ProbeTraits::repeated_bytes
                      << " maps=" << ObservedMapping::maps
                      << " flushes=" << ObservedMapping::flushes
                      << " peak_mapped=" << ObservedMapping::Lifetime::peak
                      << " dirty_span=" << dirty
                      << " allocation_payload=" << ProbeTraits::allocated
                      << " last_segment=" << ProbeTraits::last_segment
                      << " lifetime_leaves=" << ProbeReservation::leaves << '\n';
        }
    }
}

void independent_unit_authority_and_capacity_retry() {
    Fixture fixture;
    fixture.create(specification(2));
    using Observed = s::NativeUnitStorage<m::MappedTraits<RetryObservedFolder>>;
    Observed first(RetryObservedFolder(fixture.folder), specification());
    Native second(fixture.folder, specification(2));
    auto one = first.begin();
    auto two = second.begin();
    const auto intern = one->intern(bytes("stable-through-retry"));
    two->put(bytes("other"), bytes("unit"));
    const auto other = two->commit();
    require(text(*other.get(bytes("other"))) == "unit", "independent unit writer was blocked");
    // This exceeds a complete segment and forces native preparation failure,
    // abandonment, reopening and deterministic operation replay at least once.
    const std::string payload(48000, 'z');
    const auto scans_before_retry = RetryObservedFolder::scans;
    for (unsigned index = 0; index < 40; ++index) {
        const auto key = "entry-" + std::to_string(index);
        one->put(bytes(key), bytes(payload));
    }
    // The other unit created files after admission. One rediscovery is needed;
    // this writer's own capacity retries must then reuse the validated bindings.
    require(RetryObservedFolder::scans - scans_before_retry <= 2,
            "capacity retries repeatedly scanned the catalog");
    unsigned hook_calls = 0;
    const auto view = one->commit([&] { ++hook_calls; });
    require(hook_calls == 1, "capacity retry repeated the durability hook");
    require(view.find_intern(bytes("stable-through-retry")) == intern,
            "capacity retry changed intern identity");
    for (unsigned index = 0; index < 40; ++index) {
        const auto key = "entry-" + std::to_string(index);
        require(text(*view.get(bytes(key))) == payload,
                "capacity retry lost a completed private operation");
    }
    require(!view.get(bytes("other")), "unit storage crossed an object namespace");
    require(!other.get(bytes("entry-0")), "unrelated publication changed another unit snapshot");
}

void operation_log_replays_in_order_across_growth() {
    Fixture fixture;
    Native storage(fixture.folder, specification());
    auto tx = storage.begin();
    std::map<std::string, std::optional<std::string>> expected;
    std::weak_ptr<Space::context> candidate = tx->space().pin();
    unsigned logged = 0;
    unsigned replays = 0;
    unsigned replayed = 0;
    // A replaced candidate context means the whole log was replayed before
    // the operation that has just completed.
    const auto observe = [&] {
        if (candidate.expired()) {
            ++replays;
            replayed = logged;
            candidate = tx->space().pin();
        }
        ++logged;
    };
    const auto put = [&](const std::string &key, const std::string &value) {
        tx->put(bytes(key), bytes(value));
        expected[key] = value;
        observe();
    };
    const auto erase = [&](const std::string &key) {
        const auto found = expected.find(key);
        const bool present = found != expected.end() && found->second.has_value();
        require(tx->erase(bytes(key)) == present, "erase reported the wrong prior state");
        expected[key] = std::nullopt;
        observe();
    };
    const auto small_key = [](unsigned index) { return "small-" + std::to_string(index); };
    const auto first = tx->intern(bytes("log-intern"));
    observe();
    require(tx->intern(bytes("log-intern")) == first, "repeated intern changed identity");
    for (unsigned index = 1; index < 16; ++index) {
        put(small_key(index), "value-" + std::to_string(index));
    }
    // The log is full at its first capacity: 1 intern plus 15 puts matches
    // Writer::first_operation_capacity (16), so a change to the constant must
    // update both. A refused operation still grows the log first, but must not
    // be recorded: every later replay would refuse it.
    bool too_large = false;
    try {
        const std::string oversized(
            static_cast<std::size_t>(b::NumberAccess::raw(specification().capacity)), 'x');
        tx->put(bytes("refused"), bytes(oversized));
    } catch (const gyldan::engine::ValueTooLarge &) {
        too_large = true;
    }
    require(too_large, "oversized operation was not refused");
    const auto binary_key = std::string("log-intern") + '\0' + "suffix";
    const auto binary = tx->intern(bytes(binary_key));
    observe();
    require(binary != first, "intern confused a binary key with its prefix");
    // Each large value needs most of a smallest segment, so the log is
    // replayed from the start at many sizes across several doublings. Later
    // overwrites and erasures make a reordered or lost operation visible.
    const std::string payload(48000, 'g');
    std::optional<Native::InternId> late;
    for (unsigned round = 0; round < 24; ++round) {
        const auto suffix = std::to_string(round);
        put("large-" + suffix, payload);
        for (unsigned step = 0; step < 4; ++step) {
            put(small_key((round * 4 + step) % 15 + 1),
                "round-" + suffix + "-" + std::to_string(step));
        }
        erase(small_key((round * 7) % 15 + 1));
        if (round == 12) {
            late = tx->intern(bytes("late-intern"));
            observe();
        }
        require(tx->intern(bytes("log-intern")) == first &&
                    tx->intern(bytes(binary_key)) == binary &&
                    tx->find_intern(bytes(binary_key)) == binary,
                "cache or replacement writer lost a resolved ID");
    }
    require(replays > 1 && replayed > 128, "large operations did not replay a grown log");
    const auto view = tx->commit();
    require(view.find_intern(bytes("log-intern")) == first, "log replay changed intern identity");
    require(view.find_intern(bytes(binary_key)) == binary, "log replay truncated a binary key");
    require(view.find_intern(bytes("late-intern")) == late,
            "log replay changed a later intern identity");
    require(!view.get(bytes("refused")), "refused operation was recorded in the log");
    for (const auto &[key, value] : expected) {
        const auto stored = view.get(bytes(key));
        require(value ? stored && text(*stored) == *value : !stored,
                "log replay lost or reordered an operation");
    }
}

void replay_identity_mismatch_closes_the_writer() {
    Fixture fixture;
    const auto source = specification();
    const auto replacement = specification(2);
    fixture.create(replacement);
    Native original(fixture.folder, source);
    Native alternate(fixture.folder, replacement);

    const auto seed = [](Native &store, const std::string &first, const std::string &second) {
        auto tx = store.begin();
        tx->intern(bytes(first));
        tx->intern(bytes(second));
        tx->commit();
        auto next = store.begin();
        const auto mark = next->allocation_mark();
        next->abort();
        return mark;
    };
    // Matching byte lengths and operation shapes give both snapshots the same
    // allocation mark, while the reversed insert order changes the intern IDs.
    const auto original_mark = seed(original, "first-key", "other-key");
    const auto replacement_mark = seed(alternate, "other-key", "first-key");
    require(original_mark == replacement_mark, "test snapshots have different allocation marks");
    const auto original_view = original.latest();
    const auto alternate_view = alternate.latest();
    const auto original_id = original_view.find_intern(bytes("first-key"));
    require(original_id && alternate_view.find_intern(bytes("first-key")) != original_id,
            "test snapshots must disagree on the stored ID");

    Native::AuthorityType authority(fixture.folder);
    const auto replacement_lease =
        authority.unit(replacement.naming.handle.database, replacement.naming.handle.unit);
    replacement_lease.proof_handle()->check_exclusive();
    unsigned candidates = 0;
    // Supply the alternate snapshot only when the physical writer is reopened.
    // PrivateSpaces is the existing seam for selecting writer snapshots.
    Native observed(fixture.folder, source, {}, {}, {}, m::Access::rebuilding,
                    Native::PrivateSpaces{
                        [&] { return Space::open(fixture.folder, source, m::Access::reader); },
                        [&] {
                            return Space::open(fixture.folder,
                                               ++candidates == 1 ? source : replacement,
                                               m::Access::writer);
                        },
                        [](const Space &) { return std::nullopt; }});
    auto tx = observed.begin();
    const auto id = tx->intern(bytes("first-key"));
    require(candidates == 1 && id == original_id && tx->intern(bytes("first-key")) == id,
            "initial writer did not populate the cache with the original ID");
    const auto encoded_id = std::to_string(gyldan::engine::InternIdCodec::to_external(id));
    tx->put(bytes("uses-original-id"), bytes(encoded_id));
    require(text(*tx->get(bytes("uses-original-id"))) == encoded_id,
            "test did not complete the dependent put before retry");

    bool mismatch = false;
    try {
        const std::string payload(48000, 'm');
        for (unsigned index = 0; index < 6; ++index) {
            tx->put(bytes("entry-" + std::to_string(index)), bytes(payload));
        }
    } catch (const b::Damaged &error) {
        mismatch = error.reason() == b::Damage::inconsistent &&
                   std::string_view(error.what()).find("native retry changed intern identity") !=
                       std::string_view::npos;
    }
    require(candidates == 2 && mismatch, "retry did not detect the injected ID change");
    const auto expect_closed = [](auto operation) {
        try {
            operation();
        } catch (const gyldan::store::InvalidTransaction &) {
            return;
        }
        throw std::runtime_error("failed replay left a usable writer");
    };
    expect_closed([&] { static_cast<void>(tx->intern(bytes("first-key"))); });
    expect_closed([&] { static_cast<void>(tx->commit()); });
    require(original.latest().generation() == original_view.generation() &&
                alternate.latest().generation() == alternate_view.generation() &&
                !original.latest().get(bytes("uses-original-id")) &&
                !alternate.latest().get(bytes("uses-original-id")),
            "retry with changed IDs exposed an unpublished operation");
    auto fresh = original.begin();
    require(fresh->intern(bytes("first-key")) == original_id,
            "failed retry kept the writer lease or altered the source IDs");
    fresh->abort();
}

void intern_cache_grows_with_distinct_keys_and_retires_on_abort() {
    Fixture fixture;
    auto selected = specification(2);
    selected.capacity = m::SegmentSize::of(b::ByteCount::mebibytes(16));
    fixture.create(selected);
    Native storage(fixture.folder, selected);
    auto attempt = storage.begin();
    const std::string suffix(240, 'x');
    const auto key = [&](unsigned index) { return std::to_string(index) + suffix; };
    std::vector<Native::InternId> ids;
    for (unsigned i = 0; i < 2048; ++i) {
        ids.push_back(attempt->intern(bytes(key(i))));
    }
    for (unsigned i = 0; i < ids.size(); ++i) {
        require(attempt->intern(bytes(key(i))) == ids[i] &&
                    attempt->find_intern(bytes(key(i))) == ids[i],
                "growing the intern memo changed a stored mapping");
    }
    attempt->abort();
    const auto unchanged = storage.latest();
    require(unchanged.empty() && !unchanged.find_intern(bytes(key(0))) &&
                !unchanged.find_intern(bytes(key(2047))),
            "aborting a large intern memo published its private keys");
    // Keep the old writer alive while a new writer changes the allocation
    // order, so carrying private IDs into the new attempt would be visible.
    auto fresh = storage.begin();
    const auto first = fresh->intern(bytes("fresh"));
    const auto reused_key = fresh->intern(bytes(key(0)));
    require(first == ids.front() && reused_key != ids.front() &&
                fresh->intern(bytes(key(0))) == reused_key,
            "new attempt reused an ID from the abandoned memo");
    fresh->abort();
}

void admission_failure_and_throwing_hook_do_not_publish() {
    Fixture fixture;
    using Observed = s::NativeUnitStorage<m::MappedTraits<f::DiskFolders::folder, ObservedMapping>>;
    Observed storage(fixture.folder, specification());
    {
        auto tx = storage.begin();
        tx->put(bytes("completed"), bytes("private"));
        ObservedMapping::fail_next = true;
        bool failed = false;
        try {
            const std::string payload(48000, 'p');
            for (unsigned index = 0; index < 6; ++index) {
                tx->put(bytes("entry-" + std::to_string(index)), bytes(payload));
            }
        } catch (const f::IoError &) {
            failed = true;
        }
        require(failed && !ObservedMapping::fail_next, "native admission fault was not exercised");
        require(storage.latest().empty(), "failed admission exposed a private operation");
        bool closed = false;
        try {
            static_cast<void>(tx->get(bytes("completed")));
        } catch (const gyldan::store::InvalidTransaction &) {
            closed = true;
        }
        require(closed, "failed replay retained an unusable open writer");
    }
    {
        auto tx = storage.begin();
        tx->intern(bytes("discard-intern"));
        const std::string payload(48000, 'q');
        for (unsigned index = 0; index < 4; ++index) {
            tx->put(bytes("entry-" + std::to_string(index)), bytes(payload));
        }
        unsigned calls = 0;
        bool failed = false;
        std::function<void()> fail_sync = [&] {
            ++calls;
            if (calls == 1) {
                throw std::runtime_error("journal sync failure");
            }
        };
        try {
            static_cast<void>(tx->commit(fail_sync));
        } catch (const std::runtime_error &) {
            failed = true;
        }
        require(failed && calls == 1, "throwing durability hook was retried");
        bool retry_refused = false;
        try {
            static_cast<void>(tx->commit());
        } catch (const gyldan::store::InvalidTransaction &) {
            retry_refused = true;
        }
        require(retry_refused, "post-hook failure allowed another commit attempt");
        tx->abort();
        require(storage.latest().empty(), "hook failure published model roots");
    }
    auto retry = storage.begin();
    const auto canonical = retry->intern(bytes("retained"));
    retry->put(bytes("value"), bytes("after-abort"));
    const auto committed = retry->commit();
    require(gyldan::engine::InternIdCodec::to_external(canonical) == 1,
            "failed hook consumed intern IDs");
    require(text(*committed.get(bytes("value"))) == "after-abort",
            "fresh context could not reuse aborted allocations");
    require(!committed.get(bytes("entry-0")), "fresh context retained an abandoned private index");
    bool expired = false;
    try {
        static_cast<void>(storage.active_proof());
    } catch (const s::AuthorityRefused &) {
        expired = true;
    }
    require(expired, "router proof remained valid after commit released its lease");
}

void private_rebuild_reuses_only_successful_writers_under_one_proof() {
    Fixture fixture;
    const auto spec = specification();
    Native storage(fixture.folder, spec, {}, {}, {}, m::Access::rebuilding);
    Native::AuthorityType authority(fixture.folder);
    auto lease = authority.unit(spec.naming.handle.database, spec.naming.handle.unit);
    auto proof = lease.proof_handle();
    auto first = storage.begin_borrowing(proof);
    first->put(bytes("replay"), bytes("one"));
    const auto original = first->space();
    const auto historical = first->commit();
    auto second = storage.begin_borrowing(proof);
    require(second->space().context_handle() == original.context_handle(),
            "private replay remapped an unchanged working set");
    second->put(bytes("replay"), bytes("abandoned"));
    second->abort();
    auto retry = storage.begin_borrowing(proof);
    const auto replacement = retry->space();
    require(replacement.context_handle() != original.context_handle(),
            "private replay reused an aborted candidate");
    require(text(*retry->get(bytes("replay"))) == "one", "replay exposed an aborted write");
    retry->put(bytes("replay"), bytes("two"));
    static_cast<void>(retry->commit());
    lease.release();
    auto next = authority.unit(spec.naming.handle.database, spec.naming.handle.unit);
    auto fresh = storage.begin_borrowing(next.proof_handle());
    require(fresh->space().context_handle() != replacement.context_handle(),
            "rebuild mapping crossed an authority boundary");
    require(text(*historical.get(bytes("replay"))) == "one" &&
                text(*fresh->get(bytes("replay"))) == "two",
            "private writer reuse changed snapshot visibility");
    fresh->abort();
}

void caller_authority_spans_multiple_replay_publications() {
    Fixture fixture;
    Native storage(fixture.folder, specification());
    Native::AuthorityType authority(fixture.folder);
    auto lease =
        authority.unit(specification().naming.handle.database, specification().naming.handle.unit);
    auto proof = lease.proof_handle();
    auto first = storage.begin_borrowing(proof);
    require(storage.active_proof() == proof, "router did not see borrowed unit authority");
    bool duplicate = false;
    try {
        static_cast<void>(storage.begin_borrowing(proof));
    } catch (const gyldan::store::InvalidTransaction &error) {
        duplicate = error.fault() == gyldan::store::TransactionFault::writer_active;
    }
    require(duplicate, "one borrowed authority started overlapping private writers");
    first->put(bytes("replay"), bytes("one"));
    const auto retained = first->commit();
    proof->check_exclusive();
    bool inactive = false;
    try {
        static_cast<void>(storage.active_proof());
    } catch (const s::AuthorityRefused &) {
        inactive = true;
    }
    require(inactive, "finished writer remained in the active router registry");
    auto second = storage.begin_borrowing(proof);
    second->put(bytes("replay"), bytes("two"));
    const auto latest = second->commit();
    proof->check_exclusive();
    require(text(*retained.get(bytes("replay"))) == "one",
            "borrowed authority rebound a retained view");
    require(text(*latest.get(bytes("replay"))) == "two",
            "second borrowed publication was not visible");
    auto third = storage.begin_borrowing(proof);
    third->put(bytes("abandoned"), bytes("value"));
    third->abort();
    proof->check_exclusive();
    lease.release();
    auto ordinary = storage.begin();
    require(!ordinary->get(bytes("abandoned")), "borrowed abort changed published state");
    ordinary->abort();
}

void native_head_keeps_journal_anchor_across_capacity_retries() {
    namespace j = gyldan::journal;
    Fixture fixture;
    Native storage(fixture.folder, specification());
    auto tx = storage.begin();
    auto proof = tx->proof_handle();
    f::SystemProcess process;
    using Folder = f::DiskFolders::folder;
    using Journal = j::JournalWriter<
        j::JournalTraits<Folder::file, Native::Proof, f::SystemProcess, j::FileReopener<Folder>>>;
    c::Catalog<c::CatalogTraits<Folder>> catalog(fixture.folder, s::discovery_kind_readers());
    const c::CommonHeader header{c::FileKind::journal(),
                                 gyldan::journal::format_version,
                                 c::CommonVersion::current(),
                                 specification().naming.handle.database,
                                 c::FileId::from_uuid(uuid(90)),
                                 specification().naming.handle.unit,
                                 c::FileRole::root_journal,
                                 c::Coordinates::none(),
                                 {},
                                 {}};
    const auto journal_file = j::create_journal(catalog, specification().naming, header);
    auto journal = Journal::open(fixture.folder.open(journal_file.name), *proof, process,
                                 j::FileReopener<Folder>{&fixture.folder, journal_file.name});
    const auto own = j::TransactionId::from_uuid(uuid(91));
    const s::RecoveryAnchor represented{journal.position(), journal.last_commit(), own};
    const auto anchor = s::mapped_replay_anchor(represented);
    auto recording = journal.begin(own);
    recording.add(b::view_of("model change"));
    // Stage before private operations, so every native admission restart must
    // retain it rather than relying on the first mapped context surviving.
    tx->stage_replay_anchor(anchor);
    const std::string payload(48000, 'r');
    for (unsigned index = 0; index < 12; ++index) {
        tx->put(bytes("anchor-" + std::to_string(index)), bytes(payload));
    }
    auto pinned = tx->space();
    const auto view = tx->commit([&] { recording.commit(b::view_of("commit")); });
    const auto root = pinned.snapshot();
    require(root.head().anchor == anchor, "capacity retry dropped the native journal anchor");
    require(b::NumberAccess::raw(root.head().generation) == b::NumberAccess::raw(view.generation()),
            "native head anchor was not bound to the returned physical generation");
    s::verify_mapped_checkpoint(root, view.generation(), represented);
    require(s::recovery_anchor(*root.head().anchor) == represented,
            "native head changed Journal-owned saved coordinates or attempt identity");
    require(text(*view.get(bytes("anchor-11"))) == payload,
            "anchor retry lost a completed operation");
    auto next = storage.begin();
    next->stage_replay_anchor(std::nullopt);
    next->put(bytes("empty-anchor"), bytes("adoption metadata"));
    auto next_space = next->space();
    const auto newer = next->commit();
    const auto new_root = next_space.snapshot();
    require(!new_root.head().anchor, "explicit empty-child anchor retained a prior attempt");
    s::verify_mapped_checkpoint(new_root, newer.generation(), std::nullopt);
    require(root.head().anchor == anchor && text(*view.get(bytes("anchor-0"))) == payload,
            "later anchor staging changed a retained snapshot");
}

void intern_batch_survives_segment_rollover_and_detects_replay_mismatch() {
    // 1. Rollover mid-intern_batch across small segments replays identically and commits cleanly.
    {
        Fixture fixture;
        auto selected = specification(30);
        fixture.create(selected);
        Native storage(fixture.folder, selected);
        auto tx = storage.begin();
        const std::string pad(2048, 'k');
        std::vector<std::string> storage_keys;
        storage_keys.reserve(160);
        for (unsigned i = 0; i < 160; ++i) {
            storage_keys.push_back("batch-" + std::to_string(i) + "-" + pad);
        }
        std::vector<Native::KeyView> views;
        views.reserve(storage_keys.size() + 1);
        for (const auto &k : storage_keys) {
            views.push_back(bytes(k));
        }
        // Repeat the first key at the end to verify within-batch dedup + created=false.
        views.push_back(bytes(storage_keys.front()));
        const auto res = tx->intern_batch(views);
        require(res.size() == views.size(), "native intern_batch wrong result count");
        require(res.front().created && !res.back().created && res.front().id == res.back().id,
                "native intern_batch within-batch dedup wrong");
        // Second call must hit cache with created=false and identical IDs.
        const auto cached = tx->intern_batch(views);
        for (std::size_t i = 0; i < res.size(); ++i) {
            require(cached[i].id == res[i].id && !cached[i].created,
                    "native intern_batch cache hit returned wrong id or created flag");
        }
        const auto published = tx->commit();
        for (std::size_t i = 0; i < storage_keys.size(); ++i) {
            require(published.find_intern(bytes(storage_keys[i])) == res[i].id,
                    "committed native intern_batch mapping lost after rollover");
        }
    }

    // 2. Injected replay InternId mismatch on intern_batch closes the writer without publication.
    {
        Fixture fixture;
        const auto source = specification(31);
        const auto replacement = specification(32);
        fixture.create(source);
        fixture.create(replacement);
        Native original(fixture.folder, source);
        Native alternate(fixture.folder, replacement);
        const auto seed = [](Native &storage, const std::string &first_key,
                             const std::string &second_key) {
            auto tx = storage.begin();
            static_cast<void>(tx->intern(bytes(first_key)));
            static_cast<void>(tx->intern(bytes(second_key)));
            static_cast<void>(tx->commit());
            auto next = storage.begin();
            const auto mark = next->allocation_mark();
            next->abort();
            return mark;
        };
        const auto mark_a = seed(original, "alpha-key", "beta-key");
        const auto mark_b = seed(alternate, "beta-key", "alpha-key");
        require(mark_a == mark_b, "intern_batch mismatch test marks differed");
        const auto original_view = original.latest();
        const auto alternate_view = alternate.latest();

        Native::AuthorityType authority(fixture.folder);
        const auto replacement_lease =
            authority.unit(replacement.naming.handle.database, replacement.naming.handle.unit);
        replacement_lease.proof_handle()->check_exclusive();
        unsigned candidates = 0;
        Native observed(fixture.folder, source, {}, {}, {}, m::Access::rebuilding,
                        Native::PrivateSpaces{
                            [&] { return Space::open(fixture.folder, source, m::Access::reader); },
                            [&] {
                                return Space::open(fixture.folder,
                                                   ++candidates == 1 ? source : replacement,
                                                   m::Access::writer);
                            },
                            [](const Space &) { return std::nullopt; }});
        auto tx = observed.begin();
        const std::string alpha_key = "alpha-key";
        const std::string gamma_key = "gamma-key";
        const std::array<Native::KeyView, 2> keys{bytes(alpha_key), bytes(gamma_key)};
        const auto initial_res = tx->intern_batch(keys);
        require(candidates == 1 && !initial_res[0].created && initial_res[1].created,
                "initial intern_batch flags wrong");
        bool mismatch = false;
        try {
            const std::string payload(48000, 'm');
            for (unsigned index = 0; index < 6; ++index) {
                tx->put(bytes("entry-" + std::to_string(index)), bytes(payload));
            }
        } catch (const b::Damaged &error) {
            mismatch =
                error.reason() == b::Damage::inconsistent &&
                std::string_view(error.what()).find("native retry changed intern identity") !=
                    std::string_view::npos;
        }
        require(candidates == 2 && mismatch, "intern_batch retry did not detect ID mismatch");
        bool closed = false;
        try {
            static_cast<void>(tx->commit());
        } catch (const gyldan::store::InvalidTransaction &) {
            closed = true;
        }
        require(closed, "failed intern_batch replay left writer open");
        require(original.latest().generation() == original_view.generation() &&
                    alternate.latest().generation() == alternate_view.generation(),
                "failed intern_batch replay published changes");
    }
}

void failed_intern_batch_can_retry_and_abort() {
    Fixture fixture;
    const auto selected = specification();
    Native storage(fixture.folder, selected);
    auto tx = storage.begin();
    const std::string cached = "cached-before-batch";
    const auto first = tx->intern(bytes(cached));
    const std::string oversized(static_cast<std::size_t>(b::NumberAccess::raw(selected.capacity)),
                                'x');
    std::vector<std::string> fresh;
    for (unsigned i = 0; i < 160; ++i) {
        fresh.push_back("retry-batch-" + std::to_string(i));
    }
    std::vector<Native::KeyView> keys{bytes(oversized), bytes(cached)};
    for (const auto &key : fresh) {
        keys.push_back(bytes(key));
    }

    bool refused = false;
    try {
        static_cast<void>(tx->intern_batch(keys));
    } catch (const gyldan::store::AllocationRefused &error) {
        refused = error.fault() == gyldan::store::AllocationFault::too_large;
    }
    require(refused, "intern_batch accepted an oversized key");

    const auto retried = tx->intern_batch(std::span(keys).subspan(1));
    require(retried.size() == fresh.size() + 1 && retried.front().id == first &&
                !retried.front().created,
            "failed intern_batch lost a previously cached key");
    for (std::size_t i = 1; i < retried.size(); ++i) {
        require(retried[i].created && gyldan::engine::InternIdCodec::to_external(retried[i].id) ==
                                          gyldan::engine::InternIdCodec::to_external(first) + i,
                "failed intern_batch consumed an identity or left a cached placeholder");
    }
    tx->abort();
    require(storage.latest().empty(), "aborted batch retry published intern mappings");
}
} // namespace

int main() {
    try {
        snapshots_and_transaction_scoped_locks();
        retained_publications_release_writer_mappings();
        retained_view_preparation_failure_precedes_durability();
        abandoned_candidates_do_not_poison_shared_reader_indexes();
        rollback_reuses_allocations_without_stale_bytes();
        independent_unit_authority_and_capacity_retry();
        prepared_rollover();
        measure_rollover();
        operation_log_replays_in_order_across_growth();
        replay_identity_mismatch_closes_the_writer();
        intern_cache_grows_with_distinct_keys_and_retires_on_abort();
        admission_failure_and_throwing_hook_do_not_publish();
        private_rebuild_reuses_only_successful_writers_under_one_proof();
        caller_authority_spans_multiple_replay_publications();
        native_head_keeps_journal_anchor_across_capacity_retries();
        intern_batch_survives_segment_rollover_and_detects_replay_mismatch();
        failed_intern_batch_can_retry_and_abort();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
