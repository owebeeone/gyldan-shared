#include <gyldan/shared/stream_pipeline.h>
#include <gyldan/core/transaction_stream_legacy.h>
#include <gyldan/shared/stream_workspace.h>
#include "candidate/transaction_journal_fixture.h"
#include <filesystem>
#include <iostream>

namespace {
using namespace gyldan;
namespace es = engine::stream;
namespace ss = shared::stream;
using Count = base::ByteCount;
using Mark = journal::JournalPosition;

void check(bool ok) {
    if (!ok) {
        throw std::runtime_error("pipeline invariant");
    }
}

template <class Tx> struct Adapter final : es::Attempt<Mark> {
    Tx &tx;
    Mark start;
    engine::Durability outcome = engine::Durability::confirmed;
    Adapter(Tx &input, Mark position) : tx(input), start(position) {}
    const Mark &before() const noexcept override { return start; }
    void stage(const es::Sequence<es::Operation> &call) override {
        auto cursor = call.open();
        while (auto row = cursor->next()) {
            tx.add(row->record.encoded());
        }
    }
    bool poisoned() const noexcept override { return false; }
    engine::JournalResult make_durable(const es::Commit &terminal,
                                        const es::Sequence<es::Metadata> &metadata) override {
        if (outcome != engine::Durability::confirmed) {
            return {outcome, engine::JournalFailure::io};
        }
        const auto bytes = core::stream::encode_metadata(terminal, metadata,
            [&](base::ByteView page) { tx.add(page); });
        tx.commit(bytes);
        return engine::JournalResult::confirmed();
    }
    void rollback() noexcept override { tx.rollback(); }
};

core::Record row(unsigned n, std::string value) {
    return core::Records::set_store("field", core::Key::text(std::to_string(n)),
                                    core::Value::string(value));
}

struct Receiver final : es::Receiver<Mark> {
    unsigned installed = 0;
    struct Pending final : es::Publication {
        Receiver &receiver;
        unsigned count = 0;
        bool published = false;
        explicit Pending(Receiver &target) : receiver(target) {}
        void publish_storage() override { published = true; }
        bool visible() const noexcept override { return published; }
        void install() noexcept override {
            if (published) {
                receiver.installed = count;
            }
        }
    };
    std::unique_ptr<es::Publication> prepare(const Mark &, const es::Resolved &change) override {
        auto result = std::make_unique<Pending>(*this);
        auto effects = change.effects().open();
        while (auto op = effects->next()) {
            const auto expected = row(result->count++, "final");
            check(std::ranges::equal(expected.encoded(), op->record.encoded()));
        }
        check(result->count == 260);
        return result;
    }
};

void boundary(files::DiskFolders::folder &folder, ss::ProcessBudget &pool) {
    using namespace core;
    ss::ScratchVolume volume(Count::mebibytes(512));
    ss::Admission admission(folder, pool, volume,
                            ss::ScratchLimits{Count::mebibytes(192), Count::kibibytes(64)});
    shared::candidate::test::Fixture fixture(folder);
    const auto owner = fixture.header.unit.uuid(), id = fixture.ids.next();
    const auto after = ChangeNumber::before_first();
    const auto opening = Records::begin(owner, Version::compose({owner, after}));
    const auto large = Records::set_store("p", Key::text(std::string(8388608, '\0')), Value::null());
    const auto neighbor = Records::set_store("p", Key::text(std::string(8388607, '\0')), Value::null());
    const auto verify = [&](const es::Resolved &change) {
        auto cursor = change.effects().open();
        for (const auto *expected : {&large, &neighbor}) {
            const auto op = cursor->next();
            check(op && op->record.encoded() == expected->encoded());
        }
        check(!cursor->next());
    };
    {
        auto workspace = admission.acquire(es::Purpose::writer, owner, id);
        auto writer = fixture.writer(Count::kibibytes(64));
        const auto start = writer.position();
        auto tx = writer.begin(journal::TransactionId::from_uuid(id));
        tx.add(opening.encoded());
        Adapter attempt(tx, start);
        es::stage_call(*workspace, attempt, false, [&](auto put) { put(large); put(neighbor); });
        const auto key = es::writer_detail::target(large).second;
        check(key.size() > 16777216);
        auto scan = workspace->snapshot()->scan(es::Table::stores, key);
        check(scan->next().value().key == key && !scan->next());
        auto discard = workspace->begin();
        discard->erase(es::Table::stores, key);
        check(!discard->find(es::Table::stores, key));
        discard.reset();
        es::OrdinaryResolver resolver(*workspace, after,
            [](const auto &, const auto &) { return es::Disposition::effective; });
        auto frozen = resolver.freeze(owner, id, opening, *workspace->snapshot());
        verify(*frozen);
        check(attempt.make_durable(frozen->commit(), frozen->metadata()).durability ==
              engine::Durability::confirmed);
    }
    const auto replay = [&](std::shared_ptr<const es::Change> captured) {
        auto workspace = admission.acquire(es::Purpose::recovery, owner, id);
        es::WorkspaceReplayResolver resolver(captured, verify);
        static_cast<void>(resolver.validate(*captured, *workspace));
    };
    check(volume.allocated().is_zero());
    auto reader = journal::JournalReader<decltype(fixture.file())>::open(fixture.file());
    unsigned commits = 0;
    const auto scan = reader.for_each_record_stream([&](const auto &summary, const auto &range) {
        replay(ss::capture_change(admission, owner, summary, range));
        ++commits;
    });
    check(scan.end == journal::JournalEnd::clean && commits == 1 && volume.allocated().is_zero());
    const auto first = OperationNumber::first();
    replay(core::stream::from_encoding5(owner, std::make_shared<RecordedUnit>(
        id, std::vector<Record>{opening, large, neighbor},
        Commits::make(after.next(), after, {{first, ReplayEffect::effective},
                                           {first.next(), ReplayEffect::effective}}, {}, {}))));
    check(volume.allocated().is_zero());
}

void exercise(files::DiskFolders::folder &folder, std::optional<engine::Durability> selected) {
    auto &pool = ss::ProcessBudget::process({Count::mebibytes(2048), Count::mebibytes(64),
                                             Count::mebibytes(1), Count::mebibytes(128),
                                             Count::mebibytes(768)});
    if (!selected) {
        return boundary(folder, pool);
    }
    const auto outcome = *selected;
    ss::ScratchVolume volume(Count::mebibytes(256));
    ss::Admission admission(folder, pool, volume,
                            ss::ScratchLimits{Count::mebibytes(64), Count::kibibytes(4)});
    shared::candidate::test::Fixture fixture(folder);
    const auto owner = fixture.header.unit.uuid(), id = fixture.ids.next();
    const auto after = core::ChangeNumber::before_first();
    const auto opening = core::Records::begin(owner, core::Version::compose({owner, after}));
    const bool success = outcome == engine::Durability::confirmed;
    const auto start = [&] {
        auto workspace = admission.acquire(es::Purpose::writer, owner, id);
        auto writer = fixture.writer(Count::kibibytes(64));
        const auto before = writer.position();
        auto tx = writer.begin(journal::TransactionId::from_uuid(id));
        tx.add(opening.encoded());
        Adapter attempt(tx, before);
        attempt.outcome = outcome;
        es::stage_call(*workspace, attempt, false, [](auto put) { put(row(0, "old")); });
        try {
            es::stage_call(*workspace, attempt, false, [](auto put) {
                put(row(999, "discard"));
                throw std::domain_error("refused");
            });
            check(false);
        } catch (const std::domain_error &) {}
        check(workspace->snapshot()->position().operations == 1);
        es::stage_call(*workspace, attempt, false, [](auto put) {
            for (unsigned n = 0; n < 260; ++n) {
                put(row(n, "final"));
            }
        });
        es::OrdinaryResolver resolver(*workspace, after,
            [](const auto &, const auto &) { return es::Disposition::effective; });
        auto frozen = resolver.freeze(owner, id, opening, *workspace->snapshot());
        check(frozen && frozen->commit().totals.operations == 261);
        Receiver live;
        auto prepared = live.prepare(before, *frozen);
        check(ss::commit_change(attempt, *frozen, *prepared).durability == outcome);
        check(prepared->visible() == success && live.installed == (success ? 260u : 0u));
        return before;
    }();
    check(volume.allocated().is_zero());
    std::shared_ptr<const es::Change> captured;
    {
        auto reader = journal::JournalReader<decltype(fixture.file())>::open(fixture.file());
        const auto scan = reader.for_each_record_stream([&](const auto &summary, const auto &range) {
            check(!captured);
            captured = ss::capture_change(admission, owner, summary, range);
        });
        check(scan.end == journal::JournalEnd::clean && bool(captured) == success);
    }
    if (!success) {
        return;
    }
    auto workspace = admission.acquire(es::Purpose::recovery, owner, id);
    es::WorkspaceReplayResolver resolver(captured, [&](const auto &change) {
        check(change.commit().after_change == after);
    });
    auto recovered = resolver.validate(*captured, *workspace);
    Receiver replay;
    auto ready = replay.prepare(start, *recovered);
    check(replay.installed == 0);
    ready->publish_storage();
    ready->install();
    check(replay.installed == 260);
}
} // namespace

int main() {
    try {
        for (auto outcome : {engine::Durability::confirmed, engine::Durability::unknown,
                             engine::Durability::refused}) {
            const auto path = std::filesystem::temp_directory_path() /
                              ("gyldan-pipeline-" + files::SystemUuidSource{}.next().text());
            check(std::filesystem::create_directory(path));
            {
                files::DiskFolders folders;
                auto folder = folders.open(files::FolderPath::from_native(path));
                if (outcome == engine::Durability::confirmed) {
                    const auto keys = path / "boundary";
                    check(std::filesystem::create_directory(keys));
                    auto isolated = folders.open(files::FolderPath::from_native(keys));
                    exercise(isolated, std::nullopt);
                }
                exercise(folder, outcome);
            }
            std::filesystem::remove_all(path);
        }
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
