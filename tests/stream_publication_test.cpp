#include <gyldan/shared/stream_publication.h>
#include <gyldan/shared/stream_session.h>
#include <gyldan/shared/stream_workspace.h>
#include "candidate/transaction_journal_fixture.h"
#include <filesystem>
#include <iostream>

namespace {
using namespace gyldan;
namespace ss = shared::stream;
struct TestFolder : files::DiskFolders::folder {
    using Base = files::DiskFolders::folder;
    bool deny_scratch;
    TestFolder(Base dir, bool deny) : Base(std::move(dir)), deny_scratch(deny) {}

    template <class Action>
    std::invoke_result_t<Action &, file &> with_temporary_file(
        const files::FileName &target, Action &&action) {
        if (deny_scratch) {
            throw std::runtime_error("small transaction opened temporary storage");
        }
        return Base::with_temporary_file(target, std::forward<Action>(action));
    }
};

using Store = shared::NativeUnitStorage<mapped::MappedTraits<TestFolder>>;
using SeedLayout = engine::ModelLayout<Store>;
using View = engine::ModelView<Store>;
using SeedMetadata = engine::UnitMetadata<Store>;
using SessionBytes = base::ByteCount;
using Folder = TestFolder;
using Fixture = shared::candidate::test::Fixture<Folder>;
using Mark = shared::JournalPublication;
const auto none = core::Key::none();
const auto seed_change = core::ChangeNumber::first();


void check(bool ok, const char *message) {
    if (!ok) {
        throw std::runtime_error(message);
    }
}

struct Schema {
    core::Uuid kind;
    core::Uuid property;
    std::vector<core::Uuid> items;
};

void seed(Store &storage, const Fixture &db, const Schema &schema) {
    auto writer = storage.begin();
    for (const auto &instance : core::builtins::instances()) {
        SeedLayout::create(*writer, instance.identity, instance.concept_identity);
        for (const auto &property : instance.properties) {
            SeedLayout::write(*writer, {instance.identity, property.property, property.key},
                          property.value);
        }
    }
    SeedLayout::create(*writer, schema.kind, core::builtins::concept_id);
    SeedLayout::create(*writer, schema.property, core::builtins::property_id);
    SeedLayout::write(*writer, {schema.kind, "name", none}, core::Value::string("Thing"));
    SeedLayout::write(*writer, {schema.property, "name", none}, core::Value::string("payload"));
    SeedLayout::write(*writer, {schema.property, "property_type", none}, core::Value::string("string"));
    SeedLayout::write(*writer, {schema.kind, "properties", core::Key::text("payload")},
                  core::Value::reference(schema.property));
    const auto owner = db.header.unit.uuid();
    SeedMetadata::write(*writer, {db.header.database.uuid(), {owner, {}, "main"}, seed_change,
                              core::Version::compose({owner, seed_change})});
    static_cast<void>(writer->commit());
}

View capture(Store &storage) {
    auto snapshot = storage.latest();
    const auto descriptor = SeedMetadata::require(snapshot);
    return View({{descriptor.definition.id, descriptor.change, std::move(snapshot)}},
                core::DatabaseIdentity::create());
}

void verify(Store &storage, const Schema &schema, const Mark &before, core::Uuid attempt) {
    auto snapshot = storage.latest();
    const auto model = capture(storage);
    const auto history = SeedMetadata::history_metadata(snapshot);
    const auto anchor = SeedLayout::publication(snapshot);
    check(anchor && anchor->attempt == attempt &&
              Mark::decode(anchor->prior) == before, "lost journal boundary");
    check(model.version().layers().front().change == seed_change.next(), "wrong version");
    check(history.creations == schema.items && history.touched.size() == schema.items.size(), "history size");
    for (unsigned i = 0; i < schema.items.size(); ++i) {
        const auto item = schema.items[i];
        const auto expected = core::Value::string(std::to_string(i));
        check(history.touched[i].instance == item && history.touched[i].property == "payload",
              "touch order");
        check(model.concept_of(item) == schema.kind, "missing creation");
        check(model.try_get(item, "payload", none) == expected, "wrong scalar");
        check(model.try_get_store("metric", core::Key::text(std::to_string(i))) == expected,
              "wrong store");
    }
}

void exercise(const std::filesystem::path &path, bool small) {
    files::DiskFolders folders;
    const auto directory = [&](const char *name) {
        const auto sub = path / name;
        check(std::filesystem::create_directory(sub), "test directory");
        return TestFolder(folders.open(files::FolderPath::from_native(sub)), small);
    };
    auto journals = directory("journal");
    Fixture db(journals, journal::RecordEncoding::of(6));
    const auto owner = db.header.unit.uuid();
    const auto attempt = db.ids.next();
    Schema schema{db.ids.next(), db.ids.next(), {}};
    for (unsigned i = 0; i < (small ? 1u : 260u); ++i) {
        schema.items.push_back(db.ids.next());
    }
    const mapped::UnitSpec spec{db.context, catalog::WorkingSetId::from_uuid(db.ids.next()),
                                mapped::Tier::of(1), small
                                    ? mapped::SegmentSize::of(SessionBytes::mebibytes(128))
                                    : mapped::SegmentSize::smallest()};
    auto &budget = ss::ProcessBudget::process({SessionBytes::mebibytes(2048), SessionBytes::mebibytes(64),
                                               SessionBytes::mebibytes(1), SessionBytes::mebibytes(128),
                                               SessionBytes::mebibytes(768)});
    ss::ScratchVolume volume(SessionBytes::mebibytes(512));
    shared::Options options;
    if (!small) {
        options.transaction_memory_bytes = SessionBytes::kibibytes(8);
    }
    ss::Admission admission(journals, budget, volume, options.transaction_scratch_limits(
        SessionBytes::mebibytes(128), SessionBytes::kibibytes(64)));
    const auto initialize = [&](Folder folder) {
        Store::Space::create_unit(folder, spec).record_boot();
        Store storage(folder, spec);
        seed(storage, db, schema);
    };
    auto live_dir = directory("live");
    initialize(live_dir);
    const auto before = [&] {
        Store storage(live_dir, spec);
        const auto previous = capture(storage);
        auto writer = db.writer(SessionBytes::kibibytes(32));
        const auto opening = core::Records::begin(owner, previous.version());
        ss::WriteSession session(writer, admission, owner, attempt, opening);
        engine::stream::LiveTransaction live(session.workspace(), session.attempt(), owner,
                                              attempt, opening, previous);
        for (unsigned i = 0; i < schema.items.size(); ++i) {
            const auto item = schema.items[i];
            const auto value = core::Value::string(std::to_string(i));
            live.stage_checked([&](auto put) {
                put(core::Records::create(item, schema.kind));
                put(core::Records::set({item, "payload", none}, core::Value::string("old")));
                put(core::Records::set_store("metric", core::Key::text(std::to_string(i)), value));
                put(core::Records::set({item, "payload", none}, value));
            });
        }
        auto frozen = live.freeze();
        check(bool(frozen), "effective change dropped");
        {
            ss::ModelReceiver<Store> failed(storage.begin(), previous, options);
            auto held = failed.prepare(session.before(), *frozen);
            auto result = held->commit([] {
                return engine::JournalResult{engine::Durability::refused, engine::JournalFailure::io};
            });
            check(result.durability == engine::Durability::refused && !held->visible() &&
                      !failed.installed(), "refused commit became visible");
        }
        check(capture(storage).version() == previous.version(), "refusal advanced version");
        ss::ModelReceiver<Store> receiver(storage.begin(), previous, options);
        auto ready = receiver.prepare(session.before(), *frozen);
        check(!ready->visible() && !receiver.installed(), "premature publication");
        const auto result = session.commit(*frozen, *ready);
        check(result.durability == engine::Durability::confirmed &&
                  ready->visible() && receiver.installed(), "commit missing");
        check(!previous.instance_origin(schema.items.front()), "old view changed");
        verify(storage, schema, session.before(), attempt);
        return session.before();
    }();
    check(volume.allocated().is_zero(), "live scratch retained");
    auto target = directory("recovery");
    initialize(target);
    {
        Store storage(target, spec);
        unsigned applied = 0;
        auto end = ss::recover_private(db.file(), admission, db.header.unit,
            [&] { db.file().sync(); },
            [&](const Mark &mark, const engine::stream::Resolved &change) {
                check(mark == before, "recovery start");
                const auto base = capture(storage);
                ss::ModelReceiver<Store> receiver(storage.begin(), base, options);
                auto ready = receiver.prepare(mark, change);
                ready->publish_recovered();
                check(ready->visible() && receiver.installed(), "recovery not installed");
                ++applied;
            });
        check(applied == 1 && end.previous && end.previous->uuid() == attempt, "replay count");
    }
    check(volume.allocated().is_zero(), "recovery scratch retained");
    Store reopened(target, spec);
    verify(reopened, schema, before, attempt);
}
} // namespace

int main() {
    const auto path = std::filesystem::temp_directory_path() /
                      ("gyldan-publication-" + files::SystemUuidSource{}.next().text());
    try {
        check(std::filesystem::create_directory(path), "test root");
        exercise(path, false);
        check(std::filesystem::create_directory(path / "small"), "small test root");
        exercise(path / "small", true);
        std::filesystem::remove_all(path);
    } catch (const std::exception &error) {
        std::cerr << error.what() << " in " << path << '\n';
        return 1;
    }
}
