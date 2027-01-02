#include <gyldan/shared/stream_session.h>
#include <gyldan/shared/stream_workspace.h>
#include "candidate/transaction_journal_fixture.h"
#include <iostream>

namespace {
using namespace gyldan;
namespace es = engine::stream;
namespace ss = shared::stream;
using Count = base::ByteCount;
using Mark = shared::JournalPublication;

void check(bool ok) {
    if (!ok) {
        throw std::runtime_error("stream session invariant");
    }
}

struct Publication final : es::Publication {
    bool published = false;
    bool installed = false;
    void publish_storage(const BeforeVisible &hook) override {
        hook();
        published = true;
    }
    bool visible() const noexcept override { return published; }
    void install() noexcept override { installed = true; }
};

void run(bool lose_checkpoint) {
    files::MemoryFolders folders;
    auto folder = folders.make(files::FolderPath::from_native("session"));
    shared::candidate::test::Fixture db(folder, journal::RecordEncoding::of(6));
    auto &pool = ss::ProcessBudget::process({Count::mebibytes(2048), Count::mebibytes(64),
                                             Count::mebibytes(1), Count::mebibytes(128),
                                             Count::mebibytes(768)});
    ss::ScratchVolume volume(Count::mebibytes(256));
    ss::Admission admission(folder, pool, volume,
        ss::ScratchLimits{Count::mebibytes(64), Count::kibibytes(4), Count::zero()});
    const auto owner = db.header.unit.uuid();
    const auto id = db.ids.next();
    auto after = core::ChangeNumber::before_first();
    std::vector<Mark> marks;
    {
        auto writer = db.writer(Count::bytes(1));
        for (unsigned i = 0; i < 3; ++i) {
            const auto opening = core::Records::begin(owner, core::Version::compose({owner, after}));
            ss::WriteSession session(writer, admission, owner, id, opening);
            auto &workspace = session.workspace();
            es::stage_call(workspace, session.attempt(), false, [&](auto put) {
                put(core::Records::set_store("item", core::Key::none(),
                                              core::Value::string(std::to_string(i))));
            });
            if (i == 1) {
                session.rollback();
                continue;
            }
            marks.push_back(session.before());
            es::OrdinaryResolver resolver(workspace, after,
                [](const auto &, const auto &) { return es::Disposition::effective; });
            auto frozen = resolver.freeze(owner, id, opening, *workspace.snapshot());
            Publication publication;
            const bool uncertain = lose_checkpoint && i == 2;
            auto file = db.file();
            if (uncertain) {
                file.faults().fail_on(files::IoFault::write_at, files::FailureOrdinal::at(1),
                                      std::make_error_code(std::errc::io_error));
            }
            const auto result = session.commit(*frozen, publication);
            check(result.durability == (uncertain ? engine::Durability::unknown
                                                  : engine::Durability::confirmed));
            check(publication.installed == !uncertain && publication.visible() == !uncertain);
            file.heal();
            after = after.next();
        }
    }
    {
        auto reopened = db.writer(Count::bytes(1));
        const auto opening = core::Records::begin(owner, core::Version::compose({owner, after}));
        ss::WriteSession next(reopened, admission, owner, id, opening);
        marks.push_back(next.before());
        check(next.before().before == next.attempt().before());
        next.rollback();
    }
    check(volume.allocated().is_zero());
    unsigned applied = 0, barriers = 0;
    const auto apply = [&](const Mark &before, const es::Resolved &change) {
        check(barriers && before == marks.at(applied) && change.commit().attempt == id);
        auto effects = change.effects().open();
        auto effect = effects->next();
        check(effect && !effects->next());
        check(core::RecordFields::value(effect->record.wire().set_store->value) ==
              core::Value::string(applied ? "2" : "0"));
        ++applied;
    };
    struct SyncFailed {};
    try {
        ss::recover_private(db.file(), admission, db.header.unit, [] { throw SyncFailed{}; }, apply);
        check(false);
    } catch (const SyncFailed &) {
        check(!applied);
    }
    for (unsigned i = 0; i <= 2; ++i) {
        applied = i;
        barriers = 0;
        const auto end = ss::recover_private(db.file(), admission, db.header.unit,
            [&] { db.file().sync(); ++barriers; }, apply, i ? std::optional(marks[i]) : std::nullopt);
        check(end == marks.back() && applied == 2 && barriers == (i == 2 ? 0u : 1u));
        check(volume.allocated().is_zero());
    }
}
} // namespace

int main() {
    try {
        run(false);
        run(true);
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
