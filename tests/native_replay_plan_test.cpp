#include <array>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <gyldan/files/memory.h>
#include <gyldan/engine/database.h>
#include <gyldan/shared/native_factory.h>
#include <gyldan/shared/native_replay_plan.h>
#include <gyldan/shared/unit_files.h>

namespace {
namespace s = gyldan::shared;
namespace e = gyldan::engine;
namespace c = gyldan::catalog;
namespace j = gyldan::journal;
namespace f = gyldan::files;
namespace b = gyldan::base;
namespace core = gyldan::core;

struct PreflightFactory {
    using Storage = s::NativeFactory<>::Storage;

    Storage make(const e::UnitDefinition &) const {
        throw std::runtime_error("preflight created model storage");
    }
};

using PreflightDatabase = e::BasicDatabase<PreflightFactory>;
using EngineReceiver = PreflightDatabase::BasicReplayReceiver<s::NativeMarkEncoding>;

void require(bool value, const char *message) {
    if (!value) {
        throw std::runtime_error(message);
    }
}

b::Uuid id(unsigned n) {
    b::Uuid::Bytes bytes{};
    bytes[14] = static_cast<std::uint8_t>(n >> 8);
    bytes[15] = static_cast<std::uint8_t>(n);
    return b::Uuid::from_bytes(bytes);
}

c::UnitId owner(unsigned n) {
    return c::UnitId::from_uuid(id(n));
}

const auto fixture_root = owner(10), fixture_child = owner(11), fixture_grandchild = owner(12);
const auto zero = core::ChangeNumber::before_first(), one = core::ChangeNumber::first();
const char *replay_plan_case = "unseeded";

core::Version overlay_chain(const std::vector<core::LayerChange> &points) {
    auto result = core::Version::compose(points.back());
    for (std::size_t i = points.size() - 1; i > 0; --i) {
        result = core::Version::compose(points[i - 1], {{core::HandleMode::overlay, result}});
    }
    return result;
}

struct NativeReadFence {
    b::ByteOffset first;
    b::ByteOffset last;
    unsigned blocked_reads = 0;
    unsigned reads = 0;
};

class FencedFile : public f::MemoryFile {
    std::shared_ptr<NativeReadFence> fence_;

  public:
    FencedFile(f::MemoryFile file, std::shared_ptr<NativeReadFence> fence)
        : f::MemoryFile(std::move(file)), fence_(std::move(fence)) {}

    b::Bytes read(b::ByteOffset at, b::ByteCount count) const {
        ++fence_->reads;
        if (at < fence_->last && at + count > fence_->first) {
            ++fence_->blocked_reads;
            throw std::runtime_error("native replay read an earlier record frame");
        }
        return f::MemoryFile::read(at, count);
    }
};

static_assert(f::File<FencedFile>);

struct Dependencies {
    std::shared_ptr<EngineReceiver> receiver;

    explicit Dependencies(
        PreflightDatabase::ChildReplayPolicy policy = PreflightDatabase::ChildReplayPolicy::full)
        : receiver(std::make_shared<EngineReceiver>(PreflightDatabase(id(950), PreflightFactory{}),
                                                    s::NativeMarkEncoding{},
                                                    PreflightDatabase::ReplayMode::fresh, policy)) {
    }

    auto operator()(const e::BasicReplayHeader<s::JournalPublication> &header) const {
        return receiver->required_dependencies(header);
    }
};

struct World {
    using File = f::MemoryFile;
    using Reopen = j::FileReopener<f::MemoryFolder>;
    using Writer = j::JournalWriter<j::JournalTraits<File, f::MemoryLock, f::FixedProcess, Reopen>>;

    struct Entry {
        c::KnownFile info;
        std::unique_ptr<f::MemoryLock> lock;
        std::unique_ptr<Writer> writer;
    };

    f::MemoryFolders folders;
    f::MemoryFolder folder = folders.make(f::FolderPath::from_native("/source-forest"));
    f::FixedProcess process = f::FixedProcess::identified_by(id(900));
    unsigned file_number = 100, attempt_number = 200;
    std::map<c::UnitId, std::unique_ptr<Entry>> entries;
    std::map<c::UnitId, unsigned> lookups;

    World() {
        add(fixture_root);
    }

    void add(c::UnitId unit, std::optional<c::UnitId> parent = {}) {
        add(unit, parent ? std::vector{*parent} : std::vector<c::UnitId>{});
    }

    void add(c::UnitId unit, std::vector<c::UnitId> parents) {
        c::Catalog<c::CatalogTraits<f::MemoryFolder>> catalog(folder, j::kind_readers());
        const auto file = c::FileId::from_uuid(id(++file_number));
        const c::CommonHeader common{c::FileKind::journal(),
                                     gyldan::journal::format_version,
                                     c::CommonVersion::current(),
                                     c::DatabaseId::from_uuid(id(1)),
                                     file,
                                     unit,
                                     parents.empty() ? c::FileRole::root_journal
                                                     : c::FileRole::unit_journal,
                                     c::Coordinates::none(),
                                     parents,
                                     {}};
        const c::NamingContext naming{c::DatabaseStem::from_text("main"),
                                      {common.database, unit, parents}};
        const auto made = j::create_journal(catalog, naming, common, s::application_journal_header());
        const auto inventory = catalog.scan();
        auto info = *inventory.database(common.database)->find(file);
        auto lock = std::make_unique<f::MemoryLock>(f::MemoryLock::name_type{
            folder, f::FileName::from_native("lock-" + unit.uuid().text())});
        auto writer = std::make_unique<Writer>(
            Writer::open(folder.open(made.name), *lock, process, Reopen{&folder, made.name},
                         j::WriterOptions{b::ByteCount::bytes(1)}));
        entries.emplace(unit, std::make_unique<Entry>(
                                  Entry{std::move(info), std::move(lock), std::move(writer)}));
    }

    auto lookup(c::UnitId unit) {
        ++lookups[unit];
        const auto found = entries.find(unit);
        if (found == entries.end()) {
            throw s::DatabaseRefused(s::Refusal::journal_missing, unit);
        }
        return s::NativeReplayInput<File>{
            found->second->info, folder.open(found->second->info.name, {f::FileAccess::read_only})};
    }

    auto source() {
        return [this](c::UnitId unit) { return lookup(unit); };
    }

    b::Uuid commit(c::UnitId unit, const std::vector<core::Record> &records,
                   const core::CommitBody &body) {
        const auto attempt = id(++attempt_number);
        auto tx = entries.at(unit)->writer->begin(j::TransactionId::from_uuid(attempt));
        for (const auto &record : records) {
            tx.add(record.encoded());
        }
        tx.commit(body.encoded());
        return attempt;
    }

    b::Uuid root() {
        return commit(fixture_root, {core::Records::root(fixture_root.uuid(), "main")},
                      core::Commits::make({}, zero, {}, {}));
    }

    b::Uuid set(c::UnitId unit, core::ChangeNumber after,
                std::vector<core::LayerChange> ancestors = {}) {
        std::vector<core::LayerChange> base{{unit.uuid(), after}};
        base.insert(base.end(), ancestors.begin(), ancestors.end());
        return commit(unit,
                      {core::Records::begin(unit.uuid(), overlay_chain(std::move(base))),
                       core::Records::set_store("value", core::Key::none(), core::Value::null())},
                      core::Commits::make(
                          after.next(), after,
                          {{core::OperationNumber::first(), core::ReplayEffect::effective}}, {}));
    }

    b::Uuid child(c::UnitId unit, c::UnitId parent, core::ChangeNumber after,
                  std::vector<core::LayerChange> ancestors = {}) {
        std::vector<core::LayerChange> base{{parent.uuid(), after}};
        base.insert(base.end(), ancestors.begin(), ancestors.end());
        return commit(parent,
                      {core::Records::child(unit.uuid(), {{parent.uuid(), core::HandleMode::overlay,
                                                           overlay_chain(base)}})},
                      core::Commits::make({}, after, {}, {}));
    }

    b::Uuid merge(c::UnitId source_unit, core::ChangeNumber source_change,
                  core::ChangeNumber destination_change) {
        return commit(
            fixture_root,
            {core::Records::merge(source_unit.uuid(), fixture_root.uuid(),
                                  overlay_chain({{source_unit.uuid(), source_change},
                                                 {fixture_root.uuid(), destination_change}}),
                                  overlay_chain({{fixture_root.uuid(), destination_change}})),
             core::Records::set_store("value", core::Key::none(), core::Value::null())},
            core::Commits::make(destination_change.next(), destination_change,
                                {{core::OperationNumber::first(), core::ReplayEffect::effective}},
                                {}));
    }
};

std::vector<core::ParentLink> mixed_links(core::ChangeNumber root, core::ChangeNumber child) {
    return {{fixture_root.uuid(), core::HandleMode::overlay,
             core::Version::compose({fixture_root.uuid(), root})},
            {fixture_child.uuid(), core::HandleMode::overlay,
             overlay_chain({{fixture_child.uuid(), child}, {fixture_root.uuid(), one}})}};
}

core::Version mixed_capture(core::ChangeNumber local, core::ChangeNumber root,
                            core::ChangeNumber child) {
    const auto links = mixed_links(root, child);
    return core::Version::compose(
        {fixture_grandchild.uuid(), local},
        {{links[0].mode, links[0].capture}, {links[1].mode, links[1].capture}});
}

b::Uuid mixed_birth(World &world) {
    return world.commit(fixture_root,
                        {core::Records::child(fixture_grandchild.uuid(), mixed_links(one, zero))},
                        core::Commits::make({}, one, {}, {}));
}

void merge_mixed_and_write_dependency(World &world) {
    world.commit(
        fixture_root,
        {core::Records::merge(fixture_grandchild.uuid(), fixture_root.uuid(),
                              mixed_capture(one, one.next(), one.next()),
                              core::Version::compose({fixture_root.uuid(), one.next()})),
         core::Records::set_store("value", core::Key::none(), core::Value::null())},
        core::Commits::make(one.next().next(), one.next(),
                            {{core::OperationNumber::first(), core::ReplayEffect::effective}}, {}));
    world.commit(
        fixture_grandchild,
        {core::Records::begin(fixture_grandchild.uuid(),
                              mixed_capture(zero, one.next(), one.next())),
         core::Records::set_store("value", core::Key::none(), core::Value::null())},
        core::Commits::make(one, zero,
                            {{core::OperationNumber::first(), core::ReplayEffect::effective}}, {}));
}

template <class Call> void refused(s::Refusal wanted, Call &&call) {
    try {
        call();
    } catch (const s::DatabaseRefused &error) {
        require(error.reason() == wanted, "wrong source forest refusal");
        return;
    }
    throw std::runtime_error("expected source forest refusal");
}

void malformed_record(World &world, c::UnitId unit);

void adopting_child_does_not_require_its_journal() {
    World world;
    world.root();
    world.set(fixture_root, zero);
    world.child(fixture_child, fixture_root, one);
    s::NativeReplayPlan plan(fixture_root, world.source(), Dependencies{});
    plan.validate();
    require(plan.units() == std::vector{fixture_root} && world.lookups[fixture_child] == 0,
            "parent adoption loaded a missing child journal");
    unsigned changes = 0;
    plan.for_each([&](const s::NativeReplayEffects &, const auto &) { ++changes; });
    require(changes == 3, "root-only replay dropped parent-owned Child event");
    world.add(fixture_child, fixture_root);
    world.set(fixture_child, zero, {{fixture_root.uuid(), one}});
    auto file = world.folder.open(world.entries.at(fixture_child)->info.name);
    file.write_at(b::ByteOffset::at(b::NumberAccess::raw(file.length()) - 1), b::Bytes{255});
    s::NativeReplayPlan unaffected(fixture_root, world.source(), Dependencies{});
    unaffected.validate();
    require(world.lookups[fixture_child] == 0 && unaffected.units().size() == 1,
            "unrelated child damage blocked parent-only preflight");
    world.merge(fixture_child, one, one);
    s::NativeReplayPlan required(fixture_root, world.source(), Dependencies{});
    bool damaged = false;
    try {
        required.validate();
    } catch (const j::JournalDamaged &) {
        damaged = true;
    }
    require(damaged && world.lookups[fixture_child] == 1,
            "actual required child damage was ignored");
}

void adopted_merge_still_requires_its_source_journal() {
    World world;
    world.root();
    world.set(fixture_root, zero);
    world.child(fixture_child, fixture_root, one);
    world.merge(fixture_child, one, one);
    s::NativeReplayPlan plan(fixture_root, world.source(),
                             Dependencies{PreflightDatabase::ChildReplayPolicy::adoption_only});
    refused(s::Refusal::journal_missing, [&] { plan.validate(); });
}

void explicit_child_and_parent_birth_proof() {
    World world;
    world.root();
    world.set(fixture_root, zero);
    const auto birth = world.child(fixture_child, fixture_root, one);
    world.add(fixture_child, fixture_root);
    const std::vector requested{fixture_child};
    s::NativeReplayPlan plan(fixture_root, std::span<const c::UnitId>(requested), world.source(),
                             Dependencies{});
    plan.validate();
    require(plan.units() == std::vector{fixture_root, fixture_child},
            "explicit empty child source was not captured");
    const auto proof = plan.child_proof(fixture_child);
    require(proof && proof->child == fixture_child && proof->parent == fixture_root &&
                proof->transaction.uuid() == birth &&
                proof->links.front().capture.layers() ==
                    std::vector<core::LayerChange>{{fixture_root.uuid(), one}},
            "selected child lacked its committed parent birth proof");
    world.child(fixture_grandchild, fixture_child, zero, {{fixture_root.uuid(), one}});
    malformed_record(world, fixture_child);
    world.add(fixture_grandchild, fixture_child);
    const std::vector grandchild{fixture_grandchild};
    s::NativeReplayPlan deep(fixture_root, std::span<const c::UnitId>(grandchild), world.source(),
                             Dependencies{});
    deep.validate();
    require(deep.units().size() == 3 &&
                deep.child_proof(fixture_grandchild)->parent == fixture_child &&
                deep.cut(fixture_child) == s::NativeReplayCut::required_prefix &&
                deep.prefix(fixture_child)->change == zero,
            "selected descendant omitted required birth proof or read later malformed parent tail");
}

void causal_merge_reads_only_required_sources_and_keeps_fixed_eof() {
    World world;
    const auto root = world.root();
    const auto first = world.set(fixture_root, zero);
    const auto birth = world.child(fixture_child, fixture_root, one);
    world.add(fixture_child, fixture_root);
    const auto child_change = world.set(fixture_child, zero, {{fixture_root.uuid(), one}});
    const auto merge = world.merge(fixture_child, one, one);
    s::NativeReplayPlan plan(fixture_root, world.source(), Dependencies{});
    plan.validate();
    require(plan.units() == std::vector{fixture_root, fixture_child} &&
                world.lookups[fixture_child] == 1,
            "merge failed to capture its actual required source");
    world.set(fixture_child, one, {{fixture_root.uuid(), one}});
    world.set(fixture_root, one.next());
    std::vector<b::Uuid> order;
    plan.for_each([&](const s::NativeReplayEffects &change, const auto &) {
        order.push_back(change.header().transaction);
    });
    require(order == std::vector{root, first, birth, child_change, merge},
            "causal source merge followed independent journal order or newer EOF");
    std::vector<b::Uuid> again;
    plan.for_each([&](const s::NativeReplayEffects &change, const auto &) {
        again.push_back(change.header().transaction);
    });
    require(again == order && plan.database() == c::DatabaseId::from_uuid(id(1)),
            "source rescan changed captured input or database identity");
}

void needed_missing_child_or_unadopted_unit_refuses_without_mutation() {
    {
        World world;
        world.root();
        world.set(fixture_root, zero);
        world.child(fixture_child, fixture_root, one);
        world.merge(fixture_child, one, one);
        const auto names = world.folder.entries();
        s::NativeReplayPlan plan(fixture_root, world.source(), Dependencies{});
        refused(s::Refusal::journal_missing, [&] { plan.validate(); });
        require(world.folder.entries() == names, "missing dependency preflight made files");
    }
    {
        World world;
        world.root();
        world.add(fixture_child, fixture_root);
        const std::vector requested{fixture_child};
        s::NativeReplayPlan plan(fixture_root, std::span<const c::UnitId>(requested),
                                 world.source(), Dependencies{});
        refused(s::Refusal::lineage_mismatch, [&] { plan.validate(); });
    }
    {
        World world;
        world.root();
        world.set(fixture_root, zero, {{fixture_child.uuid(), one}});
        world.child(fixture_child, fixture_root, one);
        world.add(fixture_child, fixture_root);
        world.set(fixture_child, zero, {{fixture_root.uuid(), one}});
        s::NativeReplayPlan plan(fixture_root, world.source(), Dependencies{});
        refused(s::Refusal::lineage_mismatch, [&] { plan.validate(); });
    }
}

void preflight_is_read_only_and_reports_native_end() {
    World world;
    world.root();
    world.set(fixture_root, zero);
    auto file = world.folder.open(world.entries.at(fixture_root)->info.name);
    file.append(b::Bytes{1});
    const auto before = file.read(b::ByteOffset::zero(), file.length());
    const auto names = world.folder.entries();
    file.faults().fail_always(f::IoFault::append,
                              std::make_error_code(std::errc::permission_denied));
    file.faults().fail_always(f::IoFault::write_at,
                              std::make_error_code(std::errc::permission_denied));
    file.faults().fail_always(f::IoFault::sync_file,
                              std::make_error_code(std::errc::permission_denied));
    world.folder.fail_locks();
    s::NativeReplayPlan plan(fixture_root, world.source(), Dependencies{});
    plan.validate();
    require(plan.journal_end(fixture_root).end == j::JournalEnd::torn,
            "preflight hid torn uncommitted suffix");
    unsigned count = 0;
    plan.for_each([&](const auto &, const auto &) { ++count; });
    require(count == 2 && world.folder.entries() == names &&
                file.read(b::ByteOffset::zero(), file.length()) == before,
            "preflight repaired, wrote or locked journal input");
    file.heal();
    world.folder.heal();
    file.faults().fail_always(f::IoFault::read, std::make_error_code(std::errc::io_error));
    s::NativeReplayPlan failed(fixture_root, world.source(), Dependencies{});
    bool io = false;
    try {
        failed.validate();
    } catch (const f::IoError &error) {
        io = error.fault() == f::IoFault::read;
    }
    file.heal();
    require(io, "preflight turned I/O into available/absent history");
}

void uninterrupted_replay_reads_grow_linearly() {
    const auto measure = [](unsigned count) {
        World world;
        world.root();
        auto revision = zero;
        for (unsigned i = 0; i < count; ++i) {
            world.set(fixture_root, revision);
            revision = revision.next();
        }
        auto fence = std::make_shared<NativeReadFence>(
            NativeReadFence{b::ByteOffset::zero(), b::ByteOffset::zero()});
        auto lookup = [&](c::UnitId unit) {
            auto input = world.lookup(unit);
            return s::NativeReplayInput<FencedFile>{std::move(input.journal),
                                                    FencedFile(std::move(input.file), fence)};
        };
        s::NativeReplayPlan plan(fixture_root, lookup, Dependencies{});
        plan.validate();
        unsigned delivered = 0;
        plan.for_each([&](const auto &, const auto &) { ++delivered; });
        require(delivered == count + 1, "stream skipped replay transactions");
        return fence->reads;
    };
    const auto small = measure(16);
    const auto large = measure(64);
    require(small > 0 && large < 5 * small, "replay repeatedly scanned earlier transactions");
}

void earlier_ready_journal_preempts_a_streaming_child() {
    World world;
    const auto root = world.root();
    const auto first = world.set(fixture_root, zero);
    const auto birth = world.child(fixture_child, fixture_root, one);
    world.add(fixture_child, fixture_root);
    const auto a = world.set(fixture_child, zero, {{fixture_root.uuid(), one}});
    const auto b = world.set(fixture_child, one, {{fixture_root.uuid(), one}});
    const auto c = world.set(fixture_child, one.next(), {{fixture_root.uuid(), one}});
    const auto merge = world.merge(fixture_child, one.next(), one);
    const std::array requested{fixture_child};
    s::NativeReplayPlan plan(fixture_root, std::span<const c::UnitId>(requested), world.source(),
                             Dependencies{});
    plan.validate();
    std::vector<b::Uuid> seen;
    plan.for_each([&](const auto &change, const auto &) { seen.push_back(change.header().transaction); });
    require(seen == std::vector{root, first, birth, a, b, merge, c},
            "streaming changed the deterministic replay order");
}

void repeated_attempt_identity_refuses_without_history_index() {
    World world;
    world.root();
    const auto repeated = world.set(fixture_root, zero);
    auto transaction =
        world.entries.at(fixture_root)->writer->begin(j::TransactionId::from_uuid(repeated));
    transaction.add(core::encode(
        core::Records::begin(fixture_root.uuid(), overlay_chain({{fixture_root.uuid(), one}}))));
    transaction.add(
        core::encode(core::Records::set_store("value", core::Key::none(), core::Value::null())));
    transaction.commit(core::encode(core::Commits::make(
        one.next(), one, {{core::OperationNumber::first(), core::ReplayEffect::effective}}, {})));
    s::NativeReplayPlan plan(fixture_root, world.source(), Dependencies{});
    refused(s::Refusal::journal_invalid, [&] { plan.validate(); });
}

void malformed_record(World &world, c::UnitId unit) {
    auto tx = world.entries.at(unit)->writer->begin(
        j::TransactionId::from_uuid(id(++world.attempt_number)));
    tx.add(b::view_of("malformed later Core record"));
    tx.commit(core::encode(core::Commits::make({}, one, {}, {})));
}

void historical_dependency_ignores_later_logical_records_and_closure() {
    World world;
    world.root();
    world.set(fixture_root, zero);
    world.child(fixture_child, fixture_root, one);
    world.add(fixture_child, fixture_root);
    const auto historical = world.set(fixture_child, zero, {{fixture_root.uuid(), one}});
    const auto boundary = world.entries.at(fixture_child)->writer->position();
    const auto unknown = owner(99);
    world.child(owner(98), fixture_child, one, {{fixture_root.uuid(), one}, {unknown.uuid(), one}});
    malformed_record(world, fixture_child);
    world.merge(fixture_child, one, one);
    s::NativeReplayPlan plan(fixture_root, world.source(), Dependencies{});
    plan.validate();
    require(plan.units() == std::vector{fixture_root, fixture_child} && world.lookups[unknown] == 0,
            "unneeded later child/provenance expanded historical source closure");
    require(plan.cut(fixture_root) == s::NativeReplayCut::full_tail &&
                plan.cut(fixture_child) == s::NativeReplayCut::required_prefix &&
                plan.prefix(fixture_child) &&
                plan.prefix(fixture_child)->own.uuid() == historical &&
                plan.prefix(fixture_child)->end == boundary &&
                plan.prefix(fixture_child)->change == one,
            "dependency did not expose exact native historical-prefix evidence");
    bool full_end = false;
    try {
        static_cast<void>(plan.journal_end(fixture_child));
    } catch (const std::logic_error &) {
        full_end = true;
    }
    require(full_end, "bounded dependency fabricated full journal-end evidence");
    unsigned count = 0;
    plan.for_each([&](const auto &, const auto &) { ++count; });
    require(count == 5, "bounded replay parsed or emitted unrelated later dependency records");
    const std::vector selected{fixture_child};
    s::NativeReplayPlan selected_full(fixture_root, std::span<const c::UnitId>(selected),
                                      world.source(), Dependencies{});
    bool refused_tail = false;
    try {
        selected_full.validate();
    } catch (const s::DatabaseRefused &) {
        refused_tail = true;
    }
    require(refused_tail, "explicit selected child incorrectly used a historical cutoff");
}

void historical_prefix_survives_later_protected_native_truncation() {
    World world;
    world.root();
    world.set(fixture_root, zero);
    world.child(fixture_child, fixture_root, one);
    world.add(fixture_child, fixture_root);
    world.set(fixture_child, zero, {{fixture_root.uuid(), one}});
    auto file = world.folder.open(world.entries.at(fixture_child)->info.name);
    const auto prefix_length = file.length();
    const auto prefix_end = world.entries.at(fixture_child)->writer->position();
    world.set(fixture_child, one, {{fixture_root.uuid(), one}});
    file.truncate(prefix_length); // Keep newer protected slots, lose only later frames.
    const auto before = file.read(b::ByteOffset::zero(), file.length());
    world.merge(fixture_child, one, one);
    s::NativeReplayPlan plan(fixture_root, world.source(), Dependencies{});
    plan.validate();
    require(plan.prefix(fixture_child)->end == prefix_end,
            "later protected loss hid valid required prefix");
    auto reader = j::JournalReader<World::File>::open(
        world.folder.open(world.entries.at(fixture_child)->info.name, {f::FileAccess::read_only}));
    reader.verify_position(plan.prefix(fixture_child)->end, plan.prefix(fixture_child)->own);
    plan.for_each([](const auto &, const auto &) {});
    require(file.read(b::ByteOffset::zero(), file.length()) == before,
            "historical proof repaired unrelated later damage");
    const std::vector requested{fixture_child};
    s::NativeReplayPlan full(fixture_root, std::span<const c::UnitId>(requested), world.source(),
                             Dependencies{});
    bool damaged = false;
    try {
        full.validate();
    } catch (const j::JournalDamaged &) {
        damaged = true;
    }
    require(damaged, "selected own journal failed to validate its full protected tail");
}

void historical_prefix_still_refuses_damage_in_required_frames() {
    World world;
    world.root();
    world.set(fixture_root, zero);
    world.child(fixture_child, fixture_root, one);
    world.add(fixture_child, fixture_root);
    auto file = world.folder.open(world.entries.at(fixture_child)->info.name);
    const auto first = b::ByteOffset::at(b::NumberAccess::raw(file.length()));
    world.set(fixture_child, zero, {{fixture_root.uuid(), one}});
    world.merge(fixture_child, one, one);
    const auto byte = file.read(first, b::ByteCount::bytes(1));
    file.write_at(first, b::Bytes{static_cast<std::uint8_t>(byte.front() ^ 1U)});
    s::NativeReplayPlan plan(fixture_root, world.source(), Dependencies{});
    bool damaged = false;
    try {
        plan.validate();
    } catch (const j::JournalDamaged &) {
        damaged = true;
    }
    require(damaged, "historical prefix scan hid damage before required change");
}

void needed_prefix_extends_without_recapturing_eof() {
    World world;
    world.root();
    world.set(fixture_root, zero);
    world.child(fixture_child, fixture_root, one);
    world.add(fixture_child, fixture_root);
    mixed_birth(world);
    world.add(fixture_grandchild, std::vector{fixture_root, fixture_child});
    world.set(fixture_child, zero, {{fixture_root.uuid(), one}});
    world.set(fixture_child, one, {{fixture_root.uuid(), one}});
    malformed_record(world, fixture_child);
    world.merge(fixture_child, one, one);
    merge_mixed_and_write_dependency(world);
    s::NativeReplayPlan plan(fixture_root, world.source(), Dependencies{});
    plan.validate();
    require(plan.prefix(fixture_child)->change == one.next() && world.lookups[fixture_child] == 1,
            "closure growth failed to extend the same captured historical input");
    unsigned count = 0;
    plan.for_each([&](const auto &, const auto &) { ++count; });
    require(count == 9,
            "extended prefix emitted a later malformed record or lost dependency ordering");
}

void prefix_extension_cannot_admit_frames_after_its_capture() {
    World world;
    world.root();
    world.set(fixture_root, zero);
    world.child(fixture_child, fixture_root, one);
    world.add(fixture_child, fixture_root);
    mixed_birth(world);
    world.add(fixture_grandchild, std::vector{fixture_root, fixture_child});
    world.set(fixture_child, zero, {{fixture_root.uuid(), one}});
    world.merge(fixture_child, one, one);
    merge_mixed_and_write_dependency(world);
    bool grew = false;
    auto lookup = [&](c::UnitId unit) {
        auto input = world.lookup(unit);
        if (unit == fixture_grandchild && !grew) {
            grew = true;
            world.set(fixture_child, one, {{fixture_root.uuid(), one}});
        }
        return input;
    };
    s::NativeReplayPlan plan(fixture_root, lookup, Dependencies{});
    bool refused_growth = false;
    try {
        plan.validate();
    } catch (const s::RecoveryRefused &error) {
        refused_growth = error.fault() == s::RecoveryFault::missing_dependencies;
    }
    require(grew && refused_growth && world.lookups[fixture_child] == 1,
            "prefix extension recaptured a newer dependency EOF");
}

e::UnitDefinition checkpoint_child(c::UnitId unit = fixture_child, c::UnitId parent = fixture_root,
                                   core::ChangeNumber birth = one) {
    return {unit.uuid(),
            {{parent.uuid(), core::HandleMode::overlay,
              core::Version::compose({parent.uuid(), birth})}},
            "main.1"};
}

s::NativeReplaySeeds
checkpoint_seed(c::UnitId unit, const j::JournalPosition &before, b::Uuid previous,
                core::Version base,
                std::function<std::optional<e::UnitDefinition>(c::UnitId)> adopted = {}) {
    const auto observed = [unit](c::UnitId requested, core::ChangeNumber revision)
        -> std::optional<e::capture::Frontier> {
        if (requested == unit && unit == fixture_root && revision == one) {
            // These fixtures publish root change one directly after genesis.
            return e::capture::Frontier{{unit.uuid(), zero}};
        }
        return {};
    };
    return {{{unit, {before, j::TransactionId::from_uuid(previous)}, std::move(base)}},
            std::move(adopted), {}, observed};
}

void seeded_source_never_decodes_earlier_records_and_keeps_fixed_tail() {
    World world;
    auto original_file = world.folder.open(world.entries.at(fixture_root)->info.name);
    const auto first = b::ByteOffset::at(b::NumberAccess::raw(original_file.length()));
    world.root();
    const auto last = b::ByteOffset::at(b::NumberAccess::raw(original_file.length()));
    malformed_record(world, fixture_root);
    const auto prior = world.set(fixture_root, zero);
    const auto start = world.entries.at(fixture_root)->writer->position();
    const auto next = world.set(fixture_root, one);
    auto file = world.folder.open(world.entries.at(fixture_root)->info.name);
    file.append(b::Bytes{1});
    const auto untouched = file.read(b::ByteOffset::zero(), file.length());
    auto seeds =
        checkpoint_seed(fixture_root, start, prior, overlay_chain({{fixture_root.uuid(), one}}));
    auto fence = std::make_shared<NativeReadFence>(NativeReadFence{first, last});
    auto lookup = [&](c::UnitId unit) {
        auto input = world.lookup(unit);
        return s::NativeReplayInput<FencedFile>{std::move(input.journal),
                                                FencedFile(std::move(input.file), fence)};
    };
    s::NativeReplayPlan plan(fixture_root, lookup, Dependencies{}, std::move(seeds));
    plan.validate();
    require(plan.journal_end(fixture_root).end == j::JournalEnd::torn,
            "seeded full-tail preflight hid a torn uncommitted suffix");
    std::vector<b::Uuid> replayed;
    plan.for_each(
        [&](const auto &change, const auto &) { replayed.push_back(change.header().transaction); });
    require(replayed == std::vector{next},
            "seeded replay read or emitted records before its certified boundary");
    require(file.read(b::ByteOffset::zero(), file.length()) == untouched,
            "seeded plan repaired its torn source");
    file.truncate(b::ByteCount::bytes(b::NumberAccess::raw(file.length()) - 1));
    world.set(fixture_root, one.next());
    replayed.clear();
    plan.for_each(
        [&](const auto &change, const auto &) { replayed.push_back(change.header().transaction); });
    require(replayed == std::vector{next}, "seeded rescan followed a later EOF");
    require(fence->blocked_reads == 0, "seeded input attempted a whole-prefix native record read");
    s::NativeReplayPlan unseeded(fixture_root, world.source(), Dependencies{});
    refused(s::Refusal::journal_invalid, [&] { unseeded.validate(); });
}

void seeded_child_adoption_is_lazy_distinct_and_supports_historical_sources() {
    World world;
    world.root();
    world.set(fixture_root, zero);
    const auto prior = world.child(fixture_child, fixture_root, one);
    world.child(fixture_grandchild, fixture_root, one); // unrelated, never requested
    const auto start = world.entries.at(fixture_root)->writer->position();
    // The last parent-owned attempt is the unrelated Child record. Obtain its
    // public identity without interpreting a native position's private bytes.
    const auto last = id(world.attempt_number);
    static_cast<void>(prior);
    world.add(fixture_child, fixture_root);
    const auto source = world.set(fixture_child, zero, {{fixture_root.uuid(), one}});
    const auto source_end = world.entries.at(fixture_child)->writer->position();
    malformed_record(world, fixture_child);
    const auto merge = world.merge(fixture_child, one, one);
    std::map<c::UnitId, unsigned> definitions;
    auto adopted = [&](c::UnitId unit) -> std::optional<e::UnitDefinition> {
        ++definitions[unit];
        return unit == fixture_child ? std::optional(checkpoint_child()) : std::nullopt;
    };
    s::NativeReplayPlan plan(fixture_root, world.source(), Dependencies{},
                             checkpoint_seed(fixture_root, start, last,
                                             overlay_chain({{fixture_root.uuid(), one}}), adopted));
    plan.validate();
    require(plan.units() == std::vector{fixture_root, fixture_child} &&
                world.lookups[fixture_grandchild] == 0 && definitions[fixture_grandchild] == 0,
            "seeded model adoption eagerly loaded unrelated child state");
    require(plan.checkpoint_definition(fixture_child) == checkpoint_child() &&
                !plan.child_proof(fixture_child),
            "checkpoint adoption fabricated a streamed native Child attempt");
    require(plan.prefix(fixture_child)->end == source_end &&
                plan.cut(fixture_child) == s::NativeReplayCut::required_prefix,
            "seeded source closure lost exact historical dependency proof");
    std::vector<b::Uuid> order;
    plan.for_each([&](const auto &change, const auto &) { order.push_back(change.header().transaction); });
    require(order == std::vector{source, merge},
            "seeded scheduler did not start from checkpoint progress");
    s::NativeReplayPlan missing_proof(
        fixture_root, world.source(), Dependencies{},
        checkpoint_seed(fixture_root, start, last, overlay_chain({{fixture_root.uuid(), one}})));
    refused(s::Refusal::lineage_mismatch, [&] { missing_proof.validate(); });
    s::NativeReplayPlan wrong_proof(
        fixture_root, world.source(), Dependencies{},
        checkpoint_seed(fixture_root, start, last, overlay_chain({{fixture_root.uuid(), one}}),
                        [&](c::UnitId unit) -> std::optional<e::UnitDefinition> {
                            return unit == fixture_child ? std::optional(checkpoint_child(
                                                               fixture_child, fixture_grandchild))
                                                         : std::nullopt;
                        }));
    refused(s::Refusal::lineage_mismatch, [&] { wrong_proof.validate(); });
}

void seeded_zero_child_requires_no_child_journal_and_child_owner_starts_at_its_seed() {
    {
        World world;
        world.root();
        world.set(fixture_root, zero);
        const auto prior = world.child(fixture_child, fixture_root, one);
        const auto start = world.entries.at(fixture_root)->writer->position();
        const auto merge = world.merge(fixture_child, zero, one);
        s::NativeReplayPlan plan(
            fixture_root, world.source(), Dependencies{},
            checkpoint_seed(fixture_root, start, prior, overlay_chain({{fixture_root.uuid(), one}}),
                            [](c::UnitId unit) -> std::optional<e::UnitDefinition> {
                                return unit == fixture_child ? std::optional(checkpoint_child())
                                                             : std::nullopt;
                            }));
        plan.validate();
        unsigned count = 0;
        plan.for_each([&](const auto &change, const auto &) {
            require(change.header().transaction == merge, "unexpected zero-child seed replay");
            ++count;
        });
        require(count == 1 && plan.units() == std::vector{fixture_root} &&
                    world.lookups[fixture_child] == 0,
                "checkpoint-proved child zero required a missing child journal");
    }
    {
        World world;
        world.root();
        world.set(fixture_root, zero);
        world.child(fixture_child, fixture_root, one);
        world.add(fixture_child, fixture_root);
        malformed_record(world, fixture_child);
        const auto prior = world.set(fixture_child, zero, {{fixture_root.uuid(), one}});
        const auto start = world.entries.at(fixture_child)->writer->position();
        const auto next = world.set(fixture_child, one, {{fixture_root.uuid(), one}});
        const std::array requested{fixture_child};
        s::NativeReplayPlan plan(
            fixture_root, std::span<const c::UnitId>(requested), world.source(), Dependencies{},
            checkpoint_seed(
                fixture_child, start, prior,
                overlay_chain({{fixture_child.uuid(), one}, {fixture_root.uuid(), one}}),
                [](c::UnitId unit) -> std::optional<e::UnitDefinition> {
                    return unit == fixture_child ? std::optional(checkpoint_child()) : std::nullopt;
                }));
        plan.validate();
        unsigned selected = 0;
        plan.for_each([&](const auto &change, const auto &) {
            if (change.header().journal_handle == fixture_child.uuid()) {
                require(change.header().transaction == next, "child replay consulted earlier own records");
                ++selected;
            }
        });
        require(selected == 1 && plan.cut(fixture_root) == s::NativeReplayCut::required_prefix,
                "child-owner checkpoint needlessly replayed the complete parent journal");
    }
}

void seeded_boundary_counter_damage_and_forward_closure_are_validated() {
    {
        World world;
        world.root();
        const auto prior = world.set(fixture_root, zero);
        const auto start = world.entries.at(fixture_root)->writer->position();
        world.set(fixture_root, one);
        s::NativeReplayPlan wrong_base(
            fixture_root, world.source(), Dependencies{},
            checkpoint_seed(fixture_root, start, prior,
                            overlay_chain({{fixture_root.uuid(), zero}})));
        refused(s::Refusal::journal_mismatch, [&] { wrong_base.validate(); });
        s::NativeReplayPlan wrong_previous(
            fixture_root, world.source(), Dependencies{},
            checkpoint_seed(fixture_root, start, id(999),
                            overlay_chain({{fixture_root.uuid(), one}})));
        bool refused_previous = false;
        try {
            wrong_previous.validate();
        } catch (const j::JournalDamaged &) {
            refused_previous = true;
        }
        require(refused_previous,
                "seeded native position accepted a different predecessor attempt");
        auto file = world.folder.open(world.entries.at(fixture_root)->info.name);
        const auto last = b::ByteOffset::at(b::NumberAccess::raw(file.length()) - 1);
        const auto original = file.read(last, b::ByteCount::bytes(1));
        file.write_at(last, b::Bytes{static_cast<std::uint8_t>(original.front() ^ 1U)});
        s::NativeReplayPlan damaged(fixture_root, world.source(), Dependencies{},
                                    checkpoint_seed(fixture_root, start, prior,
                                                    overlay_chain({{fixture_root.uuid(), one}})));
        bool damaged_tail = false;
        try {
            damaged.validate();
        } catch (const j::JournalDamaged &) {
            damaged_tail = true;
        }
        require(damaged_tail, "seeded selected journal ignored damaged required suffix");
    }
    {
        World world;
        world.root();
        world.set(fixture_root, zero);
        world.child(fixture_child, fixture_root, one);
        const auto prior = mixed_birth(world);
        const auto start = world.entries.at(fixture_root)->writer->position();
        world.add(fixture_child, fixture_root);
        world.add(fixture_grandchild, std::vector{fixture_root, fixture_child});
        world.set(fixture_child, zero, {{fixture_root.uuid(), one}});
        world.merge(fixture_child, one, one);
        merge_mixed_and_write_dependency(world);
        bool grew = false;
        auto lookup = [&](c::UnitId unit) {
            auto input = world.lookup(unit);
            if (unit == fixture_grandchild && !grew) {
                grew = true;
                world.set(fixture_child, one, {{fixture_root.uuid(), one}});
            }
            return input;
        };
        s::NativeReplayPlan plan(
            fixture_root, lookup, Dependencies{},
            checkpoint_seed(fixture_root, start, prior, overlay_chain({{fixture_root.uuid(), one}}),
                            [](c::UnitId unit) -> std::optional<e::UnitDefinition> {
                                if (unit == fixture_grandchild) {
                                    return e::UnitDefinition{unit.uuid(), mixed_links(one, zero),
                                                             "main.2"};
                                }
                                if (unit == fixture_child) {
                                    return checkpoint_child(unit);
                                }
                                return std::nullopt;
                            }));
        bool missing = false;
        try {
            plan.validate();
        } catch (const s::RecoveryRefused &error) {
            missing = error.fault() == s::RecoveryFault::missing_dependencies;
        }
        require(grew && missing && world.lookups[fixture_child] == 1,
                "seeded closure recaptured a later dependency EOF");
    }
}

void mixed_birth_checks_order_and_frozen_occurrences() {
    World world;
    world.root();
    world.set(fixture_root, zero);
    world.child(fixture_child, fixture_root, one);
    world.add(fixture_child, fixture_root);
    const auto frozen = overlay_chain({{fixture_child.uuid(), zero}, {fixture_root.uuid(), one}});
    auto links = mixed_links(one, zero);
    links[1].mode = core::HandleMode::cow;
    world.commit(fixture_root, {core::Records::child(fixture_grandchild.uuid(), links)},
                 core::Commits::make({}, one, {}, {}));
    world.add(fixture_grandchild, std::vector{fixture_root, fixture_child});
    world.set(fixture_root, one);
    const auto root = core::Version::compose({fixture_root.uuid(), one.next()});
    const auto publish = [&](core::ChangeNumber after, const core::Version &secondary) {
        const auto version = core::Version::compose(
            {fixture_grandchild.uuid(), after},
            {{core::HandleMode::overlay, root}, {core::HandleMode::cow, secondary}});
        world.commit(fixture_grandchild,
                     {core::Records::begin(fixture_grandchild.uuid(), version),
                      core::Records::set_store("value", core::Key::none(), core::Value::null())},
                     core::Commits::make(
                         after.next(), after,
                         {{core::OperationNumber::first(), core::ReplayEffect::effective}}, {}));
    };
    publish(zero, frozen);
    const std::array requested{fixture_grandchild};
    const auto plan_for_child = [&] {
        return s::NativeReplayPlan(fixture_root, std::span<const c::UnitId>(requested),
                                   world.source(), Dependencies{});
    };
    auto valid = plan_for_child();
    valid.validate();
    require(valid.child_proof(fixture_grandchild)->links == links, "mixed birth proof changed");
    const auto swapped = [&](c::UnitId unit) {
        auto entry = world.lookup(unit);
        if (unit == fixture_grandchild) {
            std::ranges::reverse(entry.journal.header.parents);
        }
        return entry;
    };
    s::NativeReplayPlan wrong_order(fixture_root, std::span<const c::UnitId>(requested), swapped,
                                    Dependencies{});
    refused(s::Refusal::lineage_mismatch, [&] { wrong_order.validate(); });
    // Same secondary UUID and local revision, but a different root pin.
    publish(one, overlay_chain({{fixture_child.uuid(), zero}, {fixture_root.uuid(), one.next()}}));
    auto drifted = plan_for_child();
    refused(s::Refusal::lineage_mismatch, [&] { drifted.validate(); });
}

void merge_frontier_retains_only_proven_transitive_sources() {
    for (const auto legacy : {false, true}) {
        World world;
        world.root();
        world.set(fixture_root, zero);
        world.child(fixture_child, fixture_root, one);
        world.add(fixture_child, fixture_root);
        world.child(fixture_grandchild, fixture_child, zero, {{fixture_root.uuid(), one}});
        world.add(fixture_grandchild, fixture_child);
        world.set(fixture_grandchild, zero, {{fixture_child.uuid(), zero}, {fixture_root.uuid(), one}});
        const auto before = overlay_chain({{fixture_child.uuid(), zero}, {fixture_root.uuid(), one}});
        const auto source = overlay_chain({{fixture_grandchild.uuid(), one}, {fixture_child.uuid(), zero},
                                           {fixture_root.uuid(), one}});
        const auto merge = core::Records::merge(fixture_grandchild.uuid(), fixture_child.uuid(), source, before);
        auto wire = merge.wire();
        if (legacy) {
            wire.merge->legacy_no_source_evidence = true;
        }
        world.commit(fixture_child,
                     {core::Record::from_wire(wire),
                      core::Records::set_store("value", core::Key::none(), core::Value::null())},
                     core::Commits::make(one, zero,
                         {{core::OperationNumber::first(), core::ReplayEffect::effective}}, {}));
        world.merge(fixture_child, one, one);
        s::NativeReplayPlan plan(fixture_root, world.source(), Dependencies{});
        plan.validate();
        const auto selected = overlay_chain({{fixture_child.uuid(), one}, {fixture_root.uuid(), one}});
        const auto observations = plan.replay_frontier(selected);
        require(observations.at(fixture_child.uuid()) == one &&
                observations.at(fixture_root.uuid()) == one,
                "source coordinates were lost");
        require(legacy ? !observations.contains(fixture_grandchild.uuid())
                       : observations.at(fixture_grandchild.uuid()) == one,
                "replayed transitive merge evidence changed");
    }
}

void numbered_overlay_cannot_rewind_its_observed_parent() {
    World world;
    world.root();
    world.set(fixture_root, zero);
    world.child(fixture_child, fixture_root, one);
    world.add(fixture_child, std::vector{fixture_root});
    world.set(fixture_root, one);
    world.set(fixture_child, zero, {{fixture_root.uuid(), one.next()}});
    world.set(fixture_child, one, {{fixture_root.uuid(), one}});
    const std::array requested{fixture_child};
    s::NativeReplayPlan plan(fixture_root, std::span<const c::UnitId>(requested), world.source(),
                             Dependencies{});
    refused(s::Refusal::lineage_mismatch, [&] { plan.validate(); });
}

void genesis_seed_does_not_invent_an_existing_root() {
    World world;
    const auto beginning = world.entries.at(fixture_root)->writer->position();
    const auto root = world.root();
    const auto first = world.set(fixture_root, zero);
    const s::NativeReplaySeeds initial{
        {{fixture_root, {beginning, {}}, overlay_chain({{fixture_root.uuid(), zero}}), true}}, {}};
    s::NativeReplayPlan plan(fixture_root, world.source(), Dependencies{}, initial);
    plan.validate();
    std::vector<b::Uuid> order;
    plan.for_each([&](const auto &change, const auto &) { order.push_back(change.header().transaction); });
    require(order == std::vector{root, first},
            "genesis checkpoint fabricated a logical root before replay");
    auto existing = initial;
    existing.units.front().initial_root = false;
    s::NativeReplayPlan wrong(fixture_root, world.source(), Dependencies{}, std::move(existing));
    refused(s::Refusal::journal_mismatch, [&] { wrong.validate(); });
}
} // namespace

int main() {
    try {
        replay_plan_case = "adopting_child_does_not_require_its_journal";
        adopting_child_does_not_require_its_journal();
        replay_plan_case = "adopted_merge_still_requires_its_source_journal";
        adopted_merge_still_requires_its_source_journal();
        replay_plan_case = "explicit_child_and_parent_birth_proof";
        explicit_child_and_parent_birth_proof();
        replay_plan_case = "causal_merge_reads_only_required_sources_and_keeps_fixed_eof";
        causal_merge_reads_only_required_sources_and_keeps_fixed_eof();
        replay_plan_case = "needed_missing_child_or_unadopted_unit_refuses_without_mutation";
        needed_missing_child_or_unadopted_unit_refuses_without_mutation();
        replay_plan_case = "preflight_is_read_only_and_reports_native_end";
        preflight_is_read_only_and_reports_native_end();
        replay_plan_case = "uninterrupted replay";
        uninterrupted_replay_reads_grow_linearly();
        replay_plan_case = "interleaved replay";
        earlier_ready_journal_preempts_a_streaming_child();
        replay_plan_case = "repeated_attempt_identity_refuses_without_history_index";
        repeated_attempt_identity_refuses_without_history_index();
        replay_plan_case = "historical_dependency_ignores_later_logical_records_and_closure";
        historical_dependency_ignores_later_logical_records_and_closure();
        replay_plan_case = "historical_prefix_survives_later_protected_native_truncation";
        historical_prefix_survives_later_protected_native_truncation();
        replay_plan_case = "historical_prefix_still_refuses_damage_in_required_frames";
        historical_prefix_still_refuses_damage_in_required_frames();
        replay_plan_case = "needed_prefix_extends_without_recapturing_eof";
        needed_prefix_extends_without_recapturing_eof();
        replay_plan_case = "prefix_extension_cannot_admit_frames_after_its_capture";
        prefix_extension_cannot_admit_frames_after_its_capture();
        replay_plan_case = "seeded fixed-tail source";
        replay_plan_case = "seeded_source_never_decodes_earlier_records_and_keeps_fixed_tail";
        seeded_source_never_decodes_earlier_records_and_keeps_fixed_tail();
        replay_plan_case = "seeded adoption";
        replay_plan_case = "seeded_child_adoption_is_lazy_distinct_and_supports_historical_sources";
        seeded_child_adoption_is_lazy_distinct_and_supports_historical_sources();
        replay_plan_case = "seeded zero/child owner";
        replay_plan_case =
            "seeded_zero_child_requires_no_child_journal_and_child_owner_starts_at_its_seed";
        seeded_zero_child_requires_no_child_journal_and_child_owner_starts_at_its_seed();
        replay_plan_case = "seeded boundary/closure";
        replay_plan_case = "seeded_boundary_counter_damage_and_forward_closure_are_validated";
        seeded_boundary_counter_damage_and_forward_closure_are_validated();
        replay_plan_case = "genesis seed";
        replay_plan_case = "merge_frontier_retains_only_proven_transitive_sources";
        merge_frontier_retains_only_proven_transitive_sources();
        replay_plan_case = "numbered_overlay_cannot_rewind_its_observed_parent";
        numbered_overlay_cannot_rewind_its_observed_parent();
        replay_plan_case = "mixed_birth_checks_order_and_frozen_occurrences";
        mixed_birth_checks_order_and_frozen_occurrences();
        replay_plan_case = "genesis_seed_does_not_invent_an_existing_root";
        genesis_seed_does_not_invent_an_existing_root();
    } catch (const std::exception &error) {
        std::cerr << replay_plan_case << ": " << error.what() << '\n';
        return 1;
    }
}
