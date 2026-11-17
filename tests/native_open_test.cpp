#include <filesystem>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <gyldan/shared/native_open.h>

namespace {
namespace s = gyldan::shared;
namespace f = gyldan::files;
namespace c = gyldan::catalog;
namespace b = gyldan::base;
namespace core = gyldan::core;
using Open = s::NativeOpen<>;
const auto database_uuid = b::Uuid::parse("00000000-0000-4000-8000-000000002101");
const auto root_uuid = b::Uuid::parse("00000000-0000-4000-8000-000000002102");
void require(bool value, const char* message) { if (!value) { throw std::runtime_error(message); } }
const char* fixture_phase = "starting";
struct OpenProbe {
    std::optional<Open::Space> observed;
    bool fail_old_marked = false;
    bool require_unavailable = false;
    unsigned publications = 0;
};
struct OpenWatch {
    std::shared_ptr<OpenProbe> probe;
    void reached(s::Point point, s::UnitId) const {
        if (!probe) { return; }
        if (point == s::Point::state_visible && probe->require_unavailable) {
            ++probe->publications;
            require(probe->observed && probe->observed->availability() == gyldan::mapped::Availability::rebuilding,
                "catch-up exposed an intermediate model publication");
        }
        if (point == s::Point::old_files_marked && std::exchange(probe->fail_old_marked, false)) {
            throw std::runtime_error("interrupted before activation");
        }
    }
};
using WatchedOpen = s::NativeOpen<gyldan::mapped::MappedTraits<>, f::SystemProcess, OpenWatch>;
struct Fixture {
    std::filesystem::path path = std::filesystem::temp_directory_path() /
        ("shared-native-open-" + f::SystemUuidSource{}.next().text());
    f::DiskFolders folders;
    f::DiskFolders::folder folder = [&] {
        std::filesystem::create_directories(path);
        return folders.open(f::FolderPath::from_native(path));
    }();
    std::shared_ptr<const f::SystemProcess> process = std::make_shared<const f::SystemProcess>();
    auto context(s::Access access = s::Access::read_write) {
        return Open::Context{folder, c::DatabaseId::from_uuid(database_uuid), c::DatabaseStem::from_text("opening"),
            c::UnitId::from_uuid(root_uuid), process, {}, {}, access,
            {gyldan::generations::SegmentSize::smallest().bytes()}, {}, {}};
    }
    Fixture() {
        const auto supplied = context();
        Open::AuthorityType authority(folder, *process);
        auto lease = authority.unit(supplied.database, supplied.root);
        s::UnitFiles<Open::Space, f::DiskFolders::folder, f::SystemBoot, f::SystemUuidSource> files(folder, {}, {});
        static_cast<void>(files.create({supplied.stem, {supplied.database, supplied.root, {}}}, lease.proof(), supplied.options));
    }
    ~Fixture() {
        try {
            for (const auto& name : folder.entries()) { folder.remove(name); }
            std::filesystem::remove_all(path);
        } catch (...) { /* Preserve the test result. */ }
    }
};
auto router(const Open::Factory& factory) {
    return s::JournalRouter([factory](core::Uuid unit) { return factory.journal_binding(unit); },
        s::SessionJournalSink{factory.control()});
}

void empty_bootstrap_reopen_readonly_and_busy_publication() {
    Fixture fixture;
    fixture_phase = "empty open";
    auto opened = Open::open(fixture.context());
    require(opened.opened == s::Opened::as_found, "empty prepared database was not admitted as found");
    auto session = opened.engine.open(b::CountingUuidSource{}, router(opened.factory));
    fixture_phase = "ordinary bootstrap";
    auto root = session->get_handle("main");
    require(root.uuid() == root_uuid && root.version().layers().front().change == core::ChangeNumber::first(),
        "first get_handle did not perform ordinary root/bootstrap publication");
    root.start_transaction();
    root.set_store("payload", core::Key::none(), core::Value::string("native"));
    root.commit();
    fixture_phase = "readonly open";
    auto readonly = Open::open(fixture.context(s::Access::read_only));
    auto reader = readonly.engine.open(b::CountingUuidSource{});
    require(reader->get_handle("main").try_get_store("payload", core::Key::none()) == core::Value::string("native"),
        "read-only controller did not return the trusted publication");
    fixture_phase = "busy open";
    Open::AuthorityType authority(fixture.folder, *fixture.process);
    auto held = authority.unit(c::DatabaseId::from_uuid(database_uuid), c::UnitId::from_uuid(root_uuid));
    auto busy = Open::open(fixture.context());
    require(busy.opened == s::Opened::as_published, "busy trusted unit did not return its last publication");
    auto observing = busy.engine.open(b::CountingUuidSource{}, router(busy.factory));
    require(observing->get_handle("main").try_get_store("payload", core::Key::none()) == core::Value::string("native"),
        "busy open exposed different data");
}

void journals_alone_rebuild_without_changing_logical_history() {
    Fixture fixture;
    fixture_phase = "source bootstrap";
    auto source = Open::open(fixture.context());
    auto session = source.engine.open(b::CountingUuidSource{}, router(source.factory));
    auto root = session->get_handle("main");
    root.start_transaction(); root.set_store("payload", core::Key::none(), core::Value::string("replayed")); root.commit();
    const auto expected = root.version();
    auto selected = s::Discovery(fixture.folder).select();
    const auto journal = selected.root_journal();
    const auto before = fixture.folder.open(journal.name, {f::FileAccess::read_only}).read(b::ByteOffset::zero(),
        fixture.folder.open(journal.name, {f::FileAccess::read_only}).length());
    source.resources->retire();
    fixture_phase = "remove derived working files";
    for (const auto& item : selected.database().files()) {
        if (item.header.role == c::FileRole::unit_root || item.header.role == c::FileRole::unit_segment) {
            fixture.folder.remove(item.name);
        }
    }
    fixture_phase = "rebuild from journals";
    auto rebuilt = Open::open(fixture.context());
    require(rebuilt.opened == s::Opened::rebuilt, "journal-only opening did not report rebuild");
    auto replayed = rebuilt.engine.open(b::CountingUuidSource{}, router(rebuilt.factory));
    const auto recovered = replayed->get_handle("main");
    require(recovered.uuid() == root_uuid && recovered.version() == expected &&
        recovered.try_get_store("payload", core::Key::none()) == core::Value::string("replayed"),
        "journal-only rebuild changed logical identity/version/value");
    const auto current = s::Discovery(fixture.folder).select().root_journal();
    auto file = fixture.folder.open(current.name, {f::FileAccess::read_only});
    require(file.read(b::ByteOffset::zero(), file.length()) == before, "rebuild rewrote logical journal history");
}

auto journal_info(Fixture& fixture) { return s::Discovery(fixture.folder).select().root_journal(); }
void append_unpublished(Fixture& fixture, const core::Version& base, bool invalid = false) {
    namespace j = gyldan::journal;
    using Reopen = j::FileReopener<f::DiskFolders::folder>;
    using Writer = j::JournalWriter<j::JournalTraits<f::DiskFolders::folder::file,
        Open::Proof, f::SystemProcess, Reopen>>;
    Open::AuthorityType authority(fixture.folder, *fixture.process);
    auto lease = authority.unit(c::DatabaseId::from_uuid(database_uuid), c::UnitId::from_uuid(root_uuid));
    auto proof = lease.proof_handle();
    const auto info = journal_info(fixture);
    auto writer = Writer::open(fixture.folder.open(info.name), *proof, *fixture.process,
        Reopen{&fixture.folder, info.name});
    const auto identity = b::Uuid::parse(invalid ? "00000000-0000-4000-8000-000000002104" : "00000000-0000-4000-8000-000000002103");
    auto tx = writer.begin(j::TransactionId::from_uuid(identity));
    if (invalid) { tx.add(b::view_of("invalid logical Core record")); }
    else {
        tx.add(core::encode(core::Records::begin(root_uuid, base)));
        tx.add(core::encode(core::Records::set_store("payload", core::Key::none(), core::Value::string("journal tail"))));
    }
    const auto prior = base.layers().front().change;
    const auto body = core::Commits::make(prior.next(), prior,
        {{core::OperationNumber::first(), core::ReplayEffect::effective}}, {});
    tx.commit(body.encoded());
    if (invalid) {
        auto file = fixture.folder.open(info.name);
        file.append(b::view_of("torn suffix")); file.sync();
    }
}
void durable_unpublished_tail_catches_up_and_preflight_precedes_repair() {
    Fixture fixture;
    auto original = Open::open(fixture.context());
    auto session = original.engine.open(b::CountingUuidSource{}, router(original.factory));
    auto root = session->get_handle("main");
    root.start_transaction(); root.set_store("payload", core::Key::none(), core::Value::string("old publication")); root.commit();
    fixture_phase = "append durable unpublished tail";
    append_unpublished(fixture, root.version());
    auto readonly = Open::open(fixture.context(s::Access::read_only));
    auto old_view = readonly.engine.open(b::CountingUuidSource{});
    require(old_view->get_handle("main").try_get_store("payload") == core::Value::string("old publication"),
        "read-only open replayed a durable unpublished transaction");
    fixture_phase = "native catch-up";
    auto caught_up = Open::open(fixture.context());
    require(caught_up.opened == s::Opened::brought_up_to_date, "unpublished tail was not caught up");
    auto current = caught_up.engine.open(b::CountingUuidSource{}, router(caught_up.factory));
    auto current_root = current->get_handle("main");
    require(current_root.try_get_store("payload") == core::Value::string("journal tail"), "catch-up lost journal facts");
    fixture_phase = "invalid source preflight";
    append_unpublished(fixture, current_root.version(), true);
    const auto info = journal_info(fixture);
    auto file = fixture.folder.open(info.name, {f::FileAccess::read_only});
    const auto before = file.read(b::ByteOffset::zero(), file.length());
    const auto names = fixture.folder.entries();
    bool refused = false;
    try { static_cast<void>(Open::open(fixture.context())); }
    catch (const s::DatabaseRefused& error) { refused = error.reason() == s::Refusal::journal_invalid; }
    require(refused, "invalid complete logical record was not refused");
    auto after = fixture.folder.open(info.name, {f::FileAccess::read_only});
    require(after.read(b::ByteOffset::zero(), after.length()) == before,
        "Journal.prepare repaired a tail before logical preflight refusal");
    require(fixture.folder.entries() == names, "invalid logical source created replacement files");
    auto still_readonly = Open::open(fixture.context(s::Access::read_only));
    auto surviving = still_readonly.engine.open(b::CountingUuidSource{});
    require(surviving->get_handle("main").try_get_store("payload") == core::Value::string("journal tail"),
        "invalid future source spoiled trusted published read-only state");
}

void selected_child_rebuild_preserves_parent_and_unrelated_units() {
    Fixture fixture;
    fixture_phase = "create child source";
    auto source = Open::open(fixture.context());
    auto session = source.engine.open(b::CountingUuidSource{}, router(source.factory));
    auto root = session->get_handle("main");
    auto child = root.create_handle(core::HandleMode::overlay);
    child.start_transaction(); child.set_store("child-value", core::Key::none(), core::Value::string("child replay")); child.commit();
    const auto child_version = child.version();
    const auto parent_version = root.version();
    source.resources->retire();
    const auto inventory = s::Discovery(fixture.folder).select();
    for (const auto& file : inventory.database().files_of(c::UnitId::from_uuid(child.uuid()))) {
        if (file.header.role == c::FileRole::unit_root || file.header.role == c::FileRole::unit_segment) {
            fixture.folder.remove(file.name);
        }
    }
    fixture_phase = "reopen healthy parent";
    auto opened = Open::open(fixture.context());
    require(opened.opened == s::Opened::as_found, "missing child cache forced parent reconstruction");
    auto current = opened.engine.open(b::CountingUuidSource{}, router(opened.factory));
    require(current->get_handle("main").version() == parent_version, "child loss changed parent publication");
    fixture_phase = "selected child reconstruction";
    const auto repaired = current->get_handle("main").children().front();
    require(repaired.uuid() == child.uuid() && repaired.version() == child_version &&
        repaired.try_get_store("child-value") == core::Value::string("child replay"),
        "selected child did not recover its own journal over its recorded birth view");
    require(current->get_handle("main").version() == parent_version, "child rebuild republished parent logical state");
}

void catchup_visibility_and_durable_activation_restart() {
    Fixture fixture;
    auto original = Open::open(fixture.context());
    auto session = original.engine.open(b::CountingUuidSource{}, router(original.factory));
    auto root = session->get_handle("main");
    root.start_transaction(); root.set_store("payload", core::Key::none(), core::Value::string("before")); root.commit();
    auto native = original.factory.open(root_uuid).native();
    const auto initial_space = Open::Space::open(fixture.folder, native.spec(), gyldan::mapped::Access::reader);
    const auto initial_lineage = initial_space.snapshot().lineage();
    append_unpublished(fixture, root.version());
    auto probe = std::make_shared<OpenProbe>();
    probe->observed = initial_space;
    probe->require_unavailable = true;
    auto plain = fixture.context();
    WatchedOpen::Context watched{plain.folder, plain.database, plain.stem, plain.root, plain.process,
        plain.boot, plain.uuids, plain.access, plain.options, OpenWatch{probe}, {}};
    fixture_phase = "check catch-up visibility";
    auto current = WatchedOpen::open(watched);
    require(probe->publications != 0 && initial_space.availability() == gyldan::mapped::Availability::ready,
        "catch-up did not hide publications and finally restore ready");
    require(initial_space.snapshot().lineage() == initial_lineage, "in-place catch-up changed activation lineage");
    original.resources->retire(); current.resources->retire();
    probe->require_unavailable = false;
    probe->fail_old_marked = true;
    auto control = Open::Space::open(fixture.folder, native.spec(), gyldan::mapped::Access::writer);
    control.mark_rebuilding();
    fixture_phase = "interrupt final replacement activation";
    bool interrupted = false;
    try { static_cast<void>(WatchedOpen::open(watched)); }
    catch (const std::runtime_error& error) { interrupted = std::string_view(error.what()) == "interrupted before activation"; }
    require(interrupted, "rebuild did not reach the injected durable activation boundary");
    const auto names = fixture.folder.entries();
    fixture_phase = "resume durable activation";
    auto resumed = Open::open(fixture.context());
    require(resumed.opened == s::Opened::rebuilt, "durable candidate activation was not resumed");
    require(fixture.folder.entries() == names, "activation restart created another working set");
    auto replayed = resumed.engine.open(b::CountingUuidSource{}, router(resumed.factory));
    require(replayed->get_handle("main").try_get_store("payload") == core::Value::string("journal tail"),
        "resumed durable candidate lost its final journal facts");
}
}
int main() {
    try {
        empty_bootstrap_reopen_readonly_and_busy_publication();
        journals_alone_rebuild_without_changing_logical_history();
        durable_unpublished_tail_catches_up_and_preflight_precedes_repair();
        selected_child_rebuild_preserves_parent_and_unrelated_units();
        catchup_visibility_and_durable_activation_restart();
    } catch (const std::exception& error) {
        std::cerr << fixture_phase << ": " << error.what() << '\n';
        return 1;
    }
}
