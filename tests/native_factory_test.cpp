#include <filesystem>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <vector>
#include <gyldan/engine/database.h>
#include <gyldan/shared/native_factory.h>

namespace {
namespace b = gyldan::base;
namespace c = gyldan::catalog;
namespace core = gyldan::core;
namespace e = gyldan::engine;
namespace f = gyldan::files;
namespace s = gyldan::shared;
const auto fixture_database = b::Uuid::parse("00000000-0000-4000-8000-000000000901");
const auto abandoned_id = b::Uuid::parse("00000000-0000-4000-8000-000000000902");
const auto fixture_root = b::Uuid::parse("00000000-0000-4000-8000-000000000903");
using Factory = s::NativeFactory<>;
const char *fixture_phase = "starting";

void require(bool value, const char *message) {
    if (!value) {
        throw std::runtime_error(message);
    }
}

struct Fixture {
    std::filesystem::path path = std::filesystem::temp_directory_path() /
                                 ("shared-factory-" + f::SystemUuidSource{}.next().text());
    f::DiskFolders folders;
    f::DiskFolders::folder folder = [&] {
        // Files' recursive-directory durability is covered by its own suite.
        // Here the existing temporary directory is native test scaffolding.
        std::filesystem::create_directories(path);
        return folders.open(f::FolderPath::from_native(path));
    }();
    std::shared_ptr<const f::SystemProcess> process = std::make_shared<const f::SystemProcess>();

    Factory::Context context(s::Access access = s::Access::read_write) {
        return {folder,
                c::DatabaseId::from_uuid(fixture_database),
                c::DatabaseStem::from_text("factory"),
                process,
                {},
                {},
                std::make_shared<s::SessionControl<>>(access, process),
                {gyldan::generations::SegmentSize::smallest().bytes()},
                {},
                {},
                {},
                {},
                {}};
    }

    ~Fixture() {
        try {
            if (path.parent_path() != std::filesystem::temp_directory_path() ||
                !path.filename().string().starts_with("shared-factory-")) {
                return;
            }
            for (const auto &name : folder.entries()) {
                folder.remove(name);
            }
            std::filesystem::remove_all(path);
        } catch (...) { /* Preserve the test result. */
        }
    }
};

auto router(Factory factory) {
    return s::JournalRouter([factory](core::Uuid unit) { return factory.journal_binding(unit); },
                            s::SessionJournalSink{factory.control()});
}

void structural_registration_precedes_native_publication() {
    Fixture fixture;
    auto context = fixture.context();
    context.root_unit = c::UnitId::from_uuid(fixture_root);
    context.structural_publication = true;
    context.check_access = [](core::Uuid) {};
    Factory factory(std::move(context));
    e::BasicDatabase<Factory> database(fixture_database, factory);
    auto session = database.open(b::CountingUuidSource{}, router(factory));
    auto root = session->get_handle("main");
    root.start_transaction();
    const auto kind = root.create_instance(core::builtins::concept_id, "NestedThing");
    root.commit();
    auto settle = [&](core::Uuid owner) {
        auto control = factory.structural_journal();
        const auto pending = control.load().pending();
        require(pending.size() == 1 && pending.front().publisher == owner,
                "Engine did not register the actual publisher");
        require(control.resolve(pending.front()) == s::detail::IntentState::committed,
                "could not resolve the exact Engine attempt");
        control.load().require_adoptable(pending.front());
    };
    fixture_phase = "Main structural birth";
    auto child = root.create_handle(core::HandleMode::overlay);
    settle(root.uuid());
    fixture_phase = "nested structural birth";
    auto nested = child.create_handle(core::HandleMode::overlay);
    settle(child.uuid());
    nested.start_transaction();
    const auto item = nested.create_instance(kind, "");
    nested.commit();
    require(factory.structural_journal().load().pending().empty(),
            "ordinary transaction created structural work");
    fixture_phase = "nested structural merge";
    nested.merge_all_to_parent();
    settle(child.uuid());
    require(child.concept_of(item) == kind,
            "resolved merge lost its effect");
    // Every live ancestor is excluded for a multi-parent birth. Registration
    // must use that Main proof when another handle owns the new child.
    fixture_phase = "mixed structural birth owned outside Main";
    auto sibling = root.create_handle(core::HandleMode::overlay);
    settle(root.uuid());
    for (const auto mode : {core::HandleMode::overlay, core::HandleMode::cow}) {
        const auto mixed = child.create_handle(
            {{child, core::HandleMode::overlay}, {sibling, mode}}, b::TreeLayout{});
        settle(child.uuid());
        require(mixed.concept_of(item) == kind, "mixed birth lost its first parent");
    }
    require(sibling.children().empty(), "secondary parent adopted a mixed child");
    root.start_transaction();
    root.rollback();
}

void engine_fresh_bootstrap_transactions_child_and_read_only_reopen() {
    Fixture fixture;
    auto context = fixture.context();
    context.root_unit = c::UnitId::from_uuid(fixture_root);
    Factory factory(std::move(context));
    e::BasicDatabase<Factory> database(fixture_database, factory);
    auto session = database.open(b::CountingUuidSource{}, router(factory));
    fixture_phase = "fresh native root/bootstrap";
    auto root = session->get_handle("main");
    require(root.uuid() == fixture_root && root.uuid() != fixture_database,
            "root unit identity was collapsed into the database UUID");
    require(root.version().layers().front().change == core::ChangeNumber::first(),
            "native root returned before journalled bootstrap change one");
    require(root.find_concept("concept") == core::builtins::concept_id,
            "native Engine omitted builtins");
    root.start_transaction();
    fixture_phase = "property definition";
    const auto property =
        root.create_instance(core::builtins::property_id, "payload",
                             {{"property_type", core::Key::none(), core::Value::string("unknown")},
                              {"required", core::Key::none(), core::Value::boolean(false)}});
    const auto kind = root.create_instance(core::builtins::concept_id, "Thing");
    fixture_phase = "concept properties";
    root.set(kind, "properties", core::Key::text("payload"), core::Value::reference(property));
    const auto item = root.create_instance(kind, "");
    root.set(item, "payload", core::Key::none(), core::Value::string("native value"));
    root.commit();
    fixture_phase = "committed query";
    require(root.get(item, "payload") == core::Value::string("native value"),
            "native transaction value lost");
    auto found = root.instances_of(kind);
    require(found.next().has_value(), "native indexed instance query found no committed object");
    auto child = root.create_handle(core::HandleMode::overlay);
    fixture_phase = "child adoption";
    require(root.children().size() == 1 &&
                child.get(item, "payload") == core::Value::string("native value"),
            "native child adoption or ancestry was lost");
    const auto root_storage = factory.open(root.uuid());
    const auto child_storage = factory.open(child.uuid());
    auto native_view = root_storage.native().latest();
    const auto publication = e::ModelLayout<Factory::Native>::publication(native_view);
    auto root_space = Factory::Space::open(fixture.folder, root_storage.native().spec(),
                                           gyldan::mapped::Access::reader);
    const auto anchor = root_space.snapshot().head().anchor;
    require(publication && anchor && anchor->own() == publication->attempt,
            "mapped publication omitted Engine's native journal anchor");
    const auto prior = s::JournalPublication::decode(publication->prior);
    const auto expected_previous =
        prior.previous ? std::optional<core::Uuid>(prior.previous->uuid()) : std::nullopt;
    const auto encoded_before = prior.before.encode();
    require(std::equal(anchor->before().begin(), anchor->before().end(), encoded_before.begin(),
                       encoded_before.end()) &&
                anchor->previous() == expected_previous,
            "mapped anchor changed native journal prior proof");
    auto observation =
        s::Discovery(fixture.folder)
            .select(s::DatabaseSelector::by_id(c::DatabaseId::from_uuid(fixture_database)));
    const auto root_journal =
        observation.journal_chain(c::UnitId::from_uuid(root.uuid())).front().journal;
    const auto child_journal =
        observation.journal_chain(c::UnitId::from_uuid(child.uuid())).front().journal;
    const auto root_admission =
        s::UnitAdmission{root_storage.native().spec(), root_journal, s::Opened::as_found};
    const auto child_admission =
        s::UnitAdmission{child_storage.native().spec(), child_journal, s::Opened::as_found};
    auto read_context = fixture.context(s::Access::read_only);
    fixture_phase = "readonly factory/reopen";
    read_context.options.segment_size = b::ByteCount::bytes(1); // ignored by read-only admission
    read_context.root_unit = c::UnitId::from_uuid(root.uuid());
    read_context.admission = [root_admission, child_admission](core::Uuid id) {
        if (id == root_admission.spec.naming.handle.unit.uuid()) {
            return root_admission;
        }
        if (id == child_admission.spec.naming.handle.unit.uuid()) {
            return child_admission;
        }
        throw core::KeyError(core::KeyFault::unknown_instance);
    };
    auto leased = read_context;
    leased.check_access = [](core::Uuid) {};
    // Separate sessions share a process and physical lock file. Releasing
    // the idle registry must not drop the other session's snapshot lease.
    Factory idle(leased);
    Factory pinned(leased);
    e::BasicDatabase<Factory> idle_db(fixture_database, idle);
    e::BasicDatabase<Factory> pinned_db(fixture_database, pinned);
    auto idle_session = idle_db.open(b::CountingUuidSource{}, router(idle));
    auto pinned_session = pinned_db.open(b::CountingUuidSource{}, router(pinned));
    require(idle_session->get_handle("main").children().size() == 1, "idle admission failed");
    const auto owner = c::DatabaseId::from_uuid(fixture_database);
    const auto target = c::UnitId::from_uuid(child.uuid());
    s::Authority<f::DiskFolders::folder> authority(fixture.folder);
    const auto blocked = [&] {
        try {
            authority.access(owner, target, f::LockHold::alone);
        } catch (const s::DatabaseRefused &error) {
            return error.reason() == s::Refusal::busy;
        }
        return false;
    };
    {
        auto fixed = pinned_session->get_handle("main").children().front().snapshot();
        pinned_db.drain_unit(child.uuid());
        idle_db.drain_unit(child.uuid());
        require(blocked(), "releasing the idle session dropped another snapshot's lock");
        require(fixed.get(item, "payload") == core::Value::string("native value"),
                "inherited layer was unavailable to the admitted snapshot");
    }
    require(!blocked(), "session cache retained the last child mapping");
    Factory read_only(std::move(read_context));
    e::BasicDatabase<Factory> reopened(fixture_database, read_only);
    auto reading = reopened.open(b::CountingUuidSource{}, router(read_only));
    auto again = reading->get_handle("main");
    require(again.get(item, "payload") == core::Value::string("native value") &&
                again.children().size() == 1,
            "new Engine instance did not load committed native root and child");
    bool refused = false;
    try {
        again.start_transaction();
    } catch (const core::StateError &error) {
        refused = error.reason() == core::StateFault::read_only;
    }
    require(refused, "read-only admitted storage started a native writer");
    require(factory.opened().size() == 2, "factory dispositions omitted adopted child");
}

void prepared_unadopted_candidate_is_not_openable() {
    fixture_phase = "unadopted native candidate";
    Fixture fixture;
    Factory factory(fixture.context());
    auto abandoned = factory.prepare(
        {abandoned_id,
         {{fixture_database, core::HandleMode::overlay,
           core::Version::compose({fixture_database, core::ChangeNumber::before_first()})}},
         "orphan"});
    bool refused = false;
    try {
        static_cast<void>(factory.open(abandoned_id));
    } catch (const s::DatabaseRefused &error) {
        refused = error.reason() == s::Refusal::not_trusted;
    }
    require(refused, "uncommitted prepared candidate became a discovered Engine child");
    require(abandoned.latest().empty(), "preparing native storage fabricated model metadata");
}

void catch_up_borrows_one_lease_and_retirement_preserves_read_pins() {
    fixture_phase = "borrowed catch-up authority";
    Fixture fixture;
    std::optional<Factory> factory;
    std::optional<Factory::Storage> prepared;
    std::shared_ptr<Factory::Proof> observed;
    unsigned calls = 0;
    bool retired = false;
    auto context = fixture.context();
    context.retirement = [&] { retired = true; };
    context.before_write = [&](core::Uuid unit, std::shared_ptr<Factory::Proof> proof) {
        ++calls;
        observed = proof;
        auto borrowing = factory->borrow_writing(unit, proof);
        require(factory->journal_binding(unit).proof == proof,
                "recovery journal borrowed another authority");
        auto replaying = prepared->begin();
        const std::string key = "catchup";
        const std::string value = "visible before caller write";
        replaying->put(std::as_bytes(std::span(key.data(), key.size())),
                       std::as_bytes(std::span(value.data(), value.size())));
        replaying->commit();
        require(proof->status() == f::LockStatus::held,
                "replay publication released caller's retained lease");
    };
    factory.emplace(std::move(context));
    prepared = factory->prepare({fixture_database, {}, "main"});
    auto writing = prepared->begin();
    require(calls == 1 && writing->proof_handle() == observed,
            "outer begin reacquired or recursively recovered authority");
    const std::string key = "catchup";
    require(writing->get(std::as_bytes(std::span(key.data(), key.size()))).has_value(),
            "caller writer missed catch-up publication");
    writing->abort();
    require(observed->status() == f::LockStatus::released,
            "outer writer failed to release unit lease");
    const auto retained = prepared->latest();
    factory->control()->mark_stale();
    factory->retire_writing();
    require(retired && retained.get(std::as_bytes(std::span(key.data(), key.size()))).has_value(),
            "retiring write capability discarded a retained read pin");
}

struct RetainedWork final : s::PublicationWork {
    core::Uuid unit;
    Factory::Space space;
    bool done = false;

    RetainedWork(core::Uuid selected, Factory::Space retained)
        : unit(selected), space(std::move(retained)) {}

    void finished() noexcept override {
        done = true;
    }
};

void publication_tickets_are_per_candidate_and_complete_after_cleanup() {
    fixture_phase = "per-candidate background publication tickets";
    Fixture fixture;
    std::vector<std::shared_ptr<RetainedWork>> tickets;
    auto context = fixture.context();
    context.publication_work = [&](core::Uuid unit, Factory::Space space) {
        auto ticket = std::make_shared<RetainedWork>(unit, std::move(space));
        tickets.push_back(ticket);
        return ticket;
    };
    Factory factory(std::move(context));
    auto root = factory.prepare({fixture_database, {}, "main"});
    auto child = factory.prepare(
        {abandoned_id,
         {{fixture_database, core::HandleMode::overlay,
           core::Version::compose({fixture_database, core::ChangeNumber::before_first()})}},
         "child"});
    const std::string key = "work";
    const std::string value = "retained mapped context";
    const auto bytes = [](const std::string &text) {
        return std::as_bytes(std::span(text.data(), text.size()));
    };
    auto first = root.begin();
    auto second = child.begin();
    first->put(bytes(key), bytes(value));
    second->put(bytes(key), bytes(value));
    first->commit([&] {
        require(tickets.size() == 1 && !tickets.front()->done &&
                    tickets.front()->unit == fixture_database,
                "publication ticket was absent or already finished before durability");
        second->commit([&] {
            require(tickets.size() == 2 && !tickets.front()->done && !tickets.back()->done,
                    "independent candidate lost its pending publication ticket");
        });
        require(tickets.back()->done && !tickets.front()->done &&
                    tickets.back()->unit == abandoned_id,
                "finishing one unit incorrectly completed another staged candidate");
    });
    require(tickets.front()->done && tickets.back()->done,
            "successful native publication did not finish its ticket");
    auto failed = root.begin();
    failed->put(bytes(key), bytes(std::string("unpublished")));
    bool stopped = false;
    const std::function<void()> stop_publication = [&] {
        require(tickets.size() == 3 && !tickets.back()->done,
                "failed candidate ticket finished before its hook");
        throw std::runtime_error("stop native publication hook");
    };
    try {
        failed->commit(stop_publication);
    } catch (const std::runtime_error &error) {
        stopped = std::string_view(error.what()) == "stop native publication hook";
    }
    require(stopped && tickets.back()->done,
            "failed native publication did not finish its own retained ticket");
    const auto latest = root.latest();
    const auto visible = latest.get(bytes(key));
    require(visible && std::ranges::equal(*visible, bytes(value)),
            "failed publication ticket cleanup changed the old mapped state");
    auto again = root.begin();
    again->abort();
}

struct MutableProcess {
    std::shared_ptr<f::FixedProcess> source =
        std::make_shared<f::FixedProcess>(f::FixedProcess::identified_by(fixture_root));

    auto current() const noexcept {
        return source->current();
    }
};

void inherited_recovery_borrowing_does_not_clear_parent_authority() {
    fixture_phase = "inherited recovery borrowing cleanup";
    Fixture fixture;
    using ProcessFactory = s::NativeFactory<gyldan::mapped::MappedTraits<>, MutableProcess>;
    auto process = std::make_shared<const MutableProcess>();
    const auto parent = process->current();
    ProcessFactory::Context context{
        fixture.folder,
        c::DatabaseId::from_uuid(fixture_database),
        c::DatabaseStem::from_text("borrowed"),
        process,
        {},
        {},
        std::make_shared<s::SessionControl<MutableProcess>>(s::Access::read_write, process),
        {gyldan::generations::SegmentSize::smallest().bytes()},
        {},
        {},
        {},
        {},
        {}};
    ProcessFactory factory(std::move(context));
    auto storage = factory.prepare({fixture_database, {}, "main"});
    auto writer = storage.begin();
    auto proof = writer->proof_handle();
    std::optional<ProcessFactory::Borrowing> borrowed(
        factory.borrow_writing(fixture_database, proof));
    process->source->simulate_fork();
    bool rejected = false;
    try {
        static_cast<void>(factory.root_uuid());
    } catch (const core::StateError &error) {
        rejected = error.reason() == core::StateFault::forked_session;
    }
    borrowed.reset();
    require(rejected, "inherited factory touched its registry instead of refusing");
    process->source->set(parent);
    bool still_borrowed = false;
    try {
        static_cast<void>(factory.borrow_writing(fixture_database, proof));
    } catch (const core::StateError &error) {
        still_borrowed = error.reason() == core::StateFault::transaction_open;
    }
    require(still_borrowed && proof->status() == f::LockStatus::held,
            "inherited borrowing destruction changed the parent's recovery authority");
    writer->abort();
}
} // namespace

int main() {
    try {
        fixture_phase = "structural fixture";
        structural_registration_precedes_native_publication();
        engine_fresh_bootstrap_transactions_child_and_read_only_reopen();
        prepared_unadopted_candidate_is_not_openable();
        catch_up_borrows_one_lease_and_retirement_preserves_read_pins();
        publication_tickets_are_per_candidate_and_complete_after_cleanup();
        inherited_recovery_borrowing_does_not_clear_parent_authority();
    } catch (const std::exception &error) {
        std::cerr << fixture_phase << ": " << error.what() << '\n';
        return 1;
    }
}
