#include "transaction_stores.h"
#include "transaction_journal_fixture.h"
#include <gyldan/base/uuid_source.h>
#include <gyldan/engine/transaction.h>
#include <iostream>

namespace {
using namespace gyldan;
namespace s = shared::candidate;
using Count = base::ByteCount;
using Provider = generations::GenerationStore<generations::HeapSegments>;
using Storage = engine::UnitStorage<Provider>;
using Layout = engine::ModelLayout<Storage>;
using View = engine::ModelView<Storage>;
using Folder = files::MemoryFolders::folder;

struct Traits {
    using mutex = std::mutex;
    using address_tables = s::AddressTables<files::Reservation>;
    static constexpr Count file_budget = Count::kibibytes(16);
    static constexpr Count pin_budget = Count::kibibytes(1);
    static constexpr Count io_window = Count::kibibytes(64);
};

struct Baseline {
    View view;

    auto operator()(std::string_view name, const core::Key &key) const {
        return view.try_get_store(name, key);
    }
};

using Stream = s::StoreStream<Traits, Folder, Baseline>;
using Pool = s::TransactionBudget<Traits>;
const auto none = core::Key::none();
const auto seed_value = core::Value::string("seed_value");
const auto next_value = core::Value::string("next_value");

void require(bool ok) {
    if (!ok) {
        throw std::runtime_error("store mismatch");
    }
}

template <class Error> void refused(auto &&fn) {
    try {
        fn();
    } catch (const Error &) {
        return;
    }
    throw std::runtime_error("missing refusal");
}

struct StageFailure {};

void exercise(Pool &pool, Folder &folder) {
    Storage storage(std::make_shared<Provider>());
    auto seed = storage.begin();
    Layout::write_store(*seed, "hot", none, seed_value);
    static_cast<void>(seed->commit());
    base::CountingUuidSource ids;
    const auto handle = ids.next();
    const auto before = core::ChangeNumber::before_first();
    const View base_view({{handle, before, storage.latest()}}, core::DatabaseIdentity::create());
    const s::ScratchLimits limits{Count::mebibytes(8), Count::bytes(512)};
    const s::ScratchVolume volume(Count::mebibytes(32));
    const auto fresh = [&] { return Stream(pool, volume, folder, limits, Baseline{base_view}); };
    auto candidate = fresh();
    engine::NoJournal journal;
    auto attempt = journal.begin(handle, ids.next());
    engine::Transaction<Storage, decltype(attempt)> oracle(base_view, ids.next(),
                                                           std::move(attempt));
    unsigned staged = 0;
    const auto sink = [&](const core::Record &document) {
        require(document.wire().kind == core::RecordKind::SetStore);
        ++staged;
    };
    const auto compare = [&](auto produce) {
        produce([&](auto name, const auto &key, const auto &value) {
            oracle.set_store(name, key, value);
        });
        candidate.accept(produce, sink);
    };
    const auto first = [&](auto set) { set("hot", none, next_value); };
    compare(first);
    const auto held = candidate.view();
    require(held.get("hot", none) == next_value);
    refused<core::ValueError>([&] {
        candidate.accept(
            [&](auto set) {
                set("hot", none, seed_value);
                try {
                    set("", none, next_value);
                } catch (const core::ValueError &) {
                }
            },
            sink);
    });
    require(staged == 1 && candidate.view().get("hot", none) == next_value);
    compare([&](auto set) { set("hot", none, seed_value); });
    require(!oracle.prepare(before).change);
    require(!candidate.view().resolve([](auto decision, auto, const auto &, const auto &) {
        require(decision.effect == core::ReplayEffect::dropped);
    }));
    compare([&](auto set) {
        for (unsigned i = 0; i < 200; ++i) {
            set("distinct", core::Key::text(std::to_string(i)),
                core::Value::string(std::string(600, 'v')));
            set("repeat", none, core::Value::string(std::to_string(i)));
        }
    });
    const auto frozen = candidate.freeze();
    refused<std::logic_error>([&] { candidate.accept(first, sink); });
    require(staged == 402 && held.get("hot", none) == next_value && !held.get("repeat", none));
    require(frozen.get("repeat", none) == oracle.view().try_get_store("repeat"));
    require(frozen.get("hot", none) == seed_value);
    const auto prepared = oracle.prepare(before);
    require(prepared.body && prepared.body->wire().decisions.size() == staged);
    for (unsigned pass = 0; pass < 2; ++pass) {
        unsigned seen = 0, writes = 0;
        require(frozen.resolve([&](auto decision, auto name, const auto &key, const auto &value) {
            const auto &expected = prepared.body->wire().decisions.at(seen++);
            require(core::NumericCodec::to_external(decision.operation) == seen);
            require(expected.effective == (decision.effect == core::ReplayEffect::effective));
            if (expected.effective) {
                const auto &write = prepared.store_writes.at(writes++);
                require(write.property == name && write.key == key && write.value == value);
            }
        }));
        require(seen == staged && writes == 201 && writes == prepared.store_writes.size());
    }
    const auto ignore = [](const auto &) {};
    auto poisoned = fresh();
    poisoned.accept(first, ignore);
    const auto old = poisoned.view();
    unsigned partial = 0;
    refused<StageFailure>([&] {
        poisoned.accept(
            [&](auto set) {
                set("a", none, seed_value);
                set("b", none, next_value);
            },
            [&](const auto &) {
                if (++partial == 2) {
                    throw StageFailure{};
                }
            });
    });
    require(partial == 2 && poisoned.view().get("hot", none) == seed_value &&
            old.get("hot", none) == next_value);
    refused<StageFailure>([&] { poisoned.accept(first, ignore); });
    refused<StageFailure>([&] { static_cast<void>(poisoned.freeze()); });
    refused<StageFailure>([&] { poisoned.abort(); });
    auto retry = fresh();
    retry.accept(first, ignore);
    retry.abort();
    require(retry.view().get("hot", none) == seed_value);

    // Force a short write after the first complete record of the call.
    s::test::Fixture fixture(folder);
    auto writer = fixture.writer(Count::bytes(1));
    auto tx = writer.begin(journal::TransactionId::from_uuid(ids.next()));
    auto failed = fresh();
    auto fault = fixture.file();
    unsigned submitted = 0;
    const auto send = [&](const core::Record &r) {
        if (++submitted == 3) {
            fault.faults().fail_after_bytes(files::IoFault::append, files::FailureOrdinal::at(1),
                                            Count::bytes(3),
                                            std::make_error_code(std::errc::no_space_on_device));
        }
        tx.add(r.encoded());
    };
    failed.accept(first, send);
    const auto prior = failed.view();
    refused<files::IoError>([&] {
        failed.accept(
            [&](auto set) {
                set("one", none, next_value);
                set("two", none, next_value);
            },
            send);
    });
    fault.heal();
    require(submitted == 3 && failed.view().get("hot", none) == seed_value &&
            prior.get("hot", none) == next_value);
    refused<files::IoError>([&] { failed.abort(); });
    auto scratch = fixture.temp();
    refused<s::TornRange>([&] { s::TransactionRanges torn(fixture.file(), scratch); });
}
} // namespace

int main() {
    try {
        const auto mib = Count::mebibytes(1);
        auto &pool = Pool::process({Count::mebibytes(600), Count::mebibytes(64), mib, mib, mib});
        const auto idle = pool.usage();
        files::MemoryFolders folders;
        auto folder = folders.make(files::FolderPath::from_native("stores"));
        exercise(pool, folder);
        require(pool.usage() == idle && folder.leftovers().empty());
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
