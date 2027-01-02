#include <gyldan/shared/stream_attempt.h>
#include "candidate/transaction_journal_fixture.h"
#include <iostream>
#include <system_error>
#include <vector>

namespace {
using namespace gyldan;
namespace cs = core::stream;
using Count = base::ByteCount;

void check(bool value) {
    if (!value) {
        throw std::runtime_error("journal attempt invariant");
    }
}

struct Interrupted {};

template <class T> struct Input final : cs::Sequence<T> {
    struct Reader final : cs::Cursor<T> {
        const Input &input;
        std::size_t index = 0;

        explicit Reader(const Input &source) : input(source) {}

        std::optional<T> next() override {
            if (index < input.rows.size()) {
                return input.rows[index++];
            }
            if (input.interrupt) {
                throw Interrupted{};
            }
            return {};
        }
    };

    std::vector<T> rows;
    bool interrupt;

    explicit Input(std::vector<T> values, bool fail = false)
        : rows(std::move(values)), interrupt(fail) {}

    std::unique_ptr<cs::Cursor<T>> open() const override {
        return std::make_unique<Reader>(*this);
    }
};

struct Fixture {
    files::MemoryFolders folders;
    files::MemoryFolder folder = folders.make(files::FolderPath::from_native("attempt"));
    shared::candidate::test::Fixture<files::MemoryFolder> db{folder};
    core::Uuid owner = db.header.unit.uuid(), id = db.ids.next();
    core::ChangeNumber after = core::ChangeNumber::before_first();
    core::Record opening = core::Records::begin(owner, core::Version::compose({owner, after}));
    cs::Operation row{
        core::OperationNumber::first(),
        core::Records::set_store("field", core::Key::text("key"), core::Value::null())};
    Input<cs::Operation> call{{row}};
    Input<cs::Metadata> metadata{{core::ReplayDecision{row.number, core::ReplayEffect::effective}}};
    cs::Commit terminal{owner, id, after, after.next(), {1, 0, 0, 0, 0}};
};

template <class Action> void ended(Action invoke) {
    try {
        invoke();
    } catch (const shared::JournalAdapterStateError &) {
        return;
    }
    check(false);
}

void round_trip() {
    Fixture f;
    auto writer = f.db.writer(Count::bytes(1));
    const auto start = writer.position();
    shared::stream::JournalAttempt tx(writer, f.owner, f.id, f.opening);
    check(start == tx.before());
    tx.stage(f.call);
    try {
        tx.stage(Input<cs::Operation>({}, true));
        check(false);
    } catch (const Interrupted &) {
        check(!tx.poisoned());
    }
    check(tx.make_durable(f.terminal, f.metadata).durability == engine::Durability::confirmed);
    ended([&] { tx.stage(f.call); });
    auto reader = journal::JournalReader<files::MemoryFile>::open(f.db.file());
    unsigned commits = 0;
    const auto scan = reader.for_each_record_stream([&](const auto &summary, const auto &range) {
        ++commits;
        cs::MetadataDecoder decoder(summary.commit_body);
        check(summary.id.uuid() == f.id && decoder.commit().attempt == f.id);
        unsigned i = 0, decisions = 0;
        range([&](base::ByteView bytes) {
            if (i < 2) {
                check(std::ranges::equal(bytes, (i ? f.row.record : f.opening).encoded()));
            } else {
                decoder.consume(bytes, [&](const cs::Metadata &item) {
                    check(std::get<core::ReplayDecision>(item).operation == f.row.number);
                    ++decisions;
                });
            }
            ++i;
        });
        decoder.finish();
        check(i == 3 && decisions == 1);
    });
    check(scan.end == journal::JournalEnd::clean && commits == 1);
}

void partial_call() {
    Fixture f;
    auto writer = f.db.writer(Count::kibibytes(64));
    shared::stream::JournalAttempt tx(writer, f.owner, f.id, f.opening);
    try {
        tx.stage(Input<cs::Operation>({f.row}, true));
        check(false);
    } catch (const Interrupted &) {
        check(tx.poisoned());
    }
    ended([&] { tx.make_durable(f.terminal, f.metadata); });
    tx.rollback();
    tx.rollback();
    check(writer.position() == tx.before());
}

enum class Phase { opening, operation, metadata };

void staging_failure(Phase phase) {
    Fixture f;
    auto writer = f.db.writer(Count::bytes(1));
    auto file = f.db.file();
    file.faults().fail_after_bytes(files::IoFault::append,
                                   files::FailureOrdinal::at(phase == Phase::opening     ? 1
                                                             : phase == Phase::operation ? 2
                                                                                         : 3),
                                   Count::bytes(3), std::make_error_code(std::errc::io_error));
    try {
        shared::stream::JournalAttempt tx(writer, f.owner, f.id, f.opening);
        try {
            tx.stage(f.call);
            tx.make_durable(f.terminal, f.metadata);
        } catch (const engine::JournalError &) {
            check(tx.poisoned());
            ended([&] { tx.stage(f.call); });
            throw;
        }
        check(false);
    } catch (const engine::JournalError &error) {
        check(error.phase() == engine::JournalPhase::staging && error.known_noncommit() &&
              error.result().failure == engine::JournalFailure::io &&
              error.handle_uuid() == f.owner && error.attempt_uuid() == f.id);
        static_cast<void>(writer.staging_failure(journal::TransactionId::from_uuid(f.id)));
    }
}

void terminal_failure(files::IoFault fault, engine::Durability expected) {
    Fixture f;
    auto writer = f.db.writer(Count::kibibytes(64));
    shared::stream::JournalAttempt tx(writer, f.owner, f.id, f.opening);
    tx.stage(f.call);
    auto file = f.db.file();
    file.faults().fail_on(fault, files::FailureOrdinal::at(1),
                          std::make_error_code(std::errc::io_error));
    const auto result = tx.make_durable(f.terminal, f.metadata);
    check(result.durability == expected && result.failure == engine::JournalFailure::io &&
          result.cause);
    ended([&] { tx.make_durable(f.terminal, f.metadata); });
    tx.rollback();
}
} // namespace

int main() {
    try {
        round_trip();
        partial_call();
        staging_failure(Phase::opening);
        staging_failure(Phase::operation);
        staging_failure(Phase::metadata);
        terminal_failure(files::IoFault::length, engine::Durability::refused);
        terminal_failure(files::IoFault::sync_file, engine::Durability::unknown);
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
