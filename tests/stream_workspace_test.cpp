#include <gyldan/shared/stream_workspace.h>
#include <filesystem>
#include <iostream>

namespace {
using namespace gyldan;
namespace es = engine::stream;
namespace ss = shared::stream;
using Count = base::ByteCount;

void check(bool ok) {
    if (!ok) {
        throw std::runtime_error("workspace invariant failed");
    }
}

template <class Error> void refused(auto &&action) {
    try {
        action();
    } catch (const Error &) {
        return;
    }
    throw std::runtime_error("missing workspace refusal");
}

void exercise(files::DiskFolders::folder &folder) {
    auto &pool = ss::ProcessBudget::process({Count::mebibytes(2048), Count::mebibytes(64),
                                             Count::mebibytes(1), Count::mebibytes(128),
                                             Count::mebibytes(768)});
    const auto idle = pool.usage();
    ss::ScratchVolume volume(Count::mebibytes(16));
    const ss::ScratchLimits limits{Count::mebibytes(8), Count::bytes(512)};
    ss::Admission admission(folder, pool, volume, limits);
    const auto unit = files::SystemUuidSource{}.next();
    const auto attempt = files::SystemUuidSource{}.next();
    const auto record = core::Records::create(unit, attempt);
    const auto initial = core::RevisionNumber::initial();
    const auto one = core::OperationNumber::first();
    const auto table = es::Table::slots;
    const base::Bytes empty, key{0x80}, data(2300, 42), large(1300, 0xfe);
    {
        auto writer = admission.acquire(es::Purpose::recovery, unit, attempt);
        auto origin = writer->snapshot();
        refused<ss::BudgetRefused>(
            [&] { admission.acquire(es::Purpose::recovery, unit, attempt); });
        {
            auto batch = writer->begin();
            refused<std::logic_error>([&] { writer->begin(); });
            batch->put(table, key, data);
            check(batch->find(table, key) == data && !origin->find(table, key));
            batch->append({one, record});
            auto frozen = batch->seal({initial, 1}).open();
            check(frozen->next().value().number == one && !frozen->next());
        }
        check(!writer->snapshot()->find(table, key));
        auto first = writer->begin();
        for (int i = 255; i >= 0; --i) {
            first->put(table, base::Bytes{0x80, static_cast<std::uint8_t>(i)}, data);
        }
        first->put(table, empty, empty);
        first->put(table, key, empty);
        first->put(table, large, data);
        first->put(es::Table::operations, key, data);
        first->append({one, record});
        first->append({one.next(), record});
        first->append({one.next().next(), record});
        const auto &staged = first->seal({initial, 3});
        refused<std::logic_error>([&] { first->erase(table, key); });
        check(staged.open()->next().value().number == one);
        first->install();
        auto before = writer->snapshot();
        check(before->position().revision == initial && before->position().operations == 3);
        check(!origin->find(table, key) && before->find(table, key) == empty &&
              before->find(table, empty) == empty && before->find(table, large) == data);
        auto second = writer->begin();
        second->erase(table, key);
        auto scan = second->scan(table, key);
        second->put(table, key, data);
        second->erase(table, base::Bytes{0x80, 0xff});
        check(second->find(table, key) == data && second->find(es::Table::operations, key) == data);
        const auto four = core::NumericCodec::from_external<core::OperationNumber>(4);
        second->append({four, record});
        second->append({four.next(), record});
        const auto revision = core::NumericCodec::from_external<core::RevisionNumber>(2);
        auto call = second->seal({revision, 5}).open();
        second->install();
        auto current = writer->snapshot();
        check(current->position().revision == revision && current->position().operations == 5);
        check(!current->find(table, base::Bytes{0x80, 0xff}) && before->find(table, key) == empty);
        check(!current->scan(table, base::Bytes{0xff})->next());
        {
            auto interrupted = current->operations().open();
            {
                auto occupied = pool.cache(Count::mebibytes(700));
                refused<ss::BudgetRefused>([&] { (void)interrupted->next(); });
            }
            refused<std::logic_error>([&] { (void)interrupted->next(); });
            check(current->operations().open()->next().value().number == one);
        }
        {
            auto bad = writer->begin();
            refused<std::invalid_argument>([&] { bad->append({one, record}); });
            refused<std::logic_error>([&] { bad->seal({revision, 5}); });
        }
        {
            auto bad = writer->begin();
            refused<std::invalid_argument>([&] { bad->seal({initial, 6}); });
        }
        writer.reset();
        check(pool.usage().recovery.is_zero() && pool.usage().progress.is_zero());
        auto fresh = admission.acquire(es::Purpose::recovery, unit, attempt);
        check(!fresh->snapshot()->find(table, key));
        refused<ss::ScratchFull>(
            [&] { admission.acquire(es::Purpose::conversion, unit, attempt); });
        fresh.reset();
        auto a = current->operations().open();
        auto b = current->operations().open();
        current.reset();
        before.reset();
        origin.reset();
        first.reset();
        second.reset();
        check(volume.allocated() == limits.quota);
        check(call->next().value().number == four && call->next().value().number == four.next() &&
              !call->next());
        for (unsigned i = 1; i <= 5; ++i) {
            const auto item = a->next();
            check(item && core::NumericCodec::to_external(item->number) == i &&
                  item->record.encoded() == record.encoded());
        }
        check(!a->next() && !a->next() && b->next().value().number == one);
        for (unsigned i = 0; i < 256; ++i) {
            const auto row = scan->next();
            check(row && row->key == base::Bytes{0x80, static_cast<std::uint8_t>(i)} &&
                  row->value == data);
        }
        check(!scan->next() && !scan->next());
    }
    check(pool.usage() == idle && volume.allocated().is_zero());
    {
        ss::Admission small(folder, pool, volume, {Count::bytes(1024), Count::bytes(512)});
        auto writer = small.acquire(es::Purpose::writer, unit, attempt);
        auto batch = writer->begin();
        batch->put(table, key, empty);
        refused<ss::ScratchFull>([&] { batch->put(table, key, data); });
        refused<std::logic_error>([&] { batch->seal({initial, 0}); });
        check(!writer->snapshot()->find(table, key));
    }
    check(pool.usage() == idle && volume.allocated().is_zero());
}
} // namespace

int main() {
    try {
        const auto path = std::filesystem::temp_directory_path() /
                          ("gyldan-stream-" + files::SystemUuidSource{}.next().text());
        check(std::filesystem::create_directory(path));
        {
            files::DiskFolders folders;
            auto dir = folders.open(files::FolderPath::from_native(path));
            exercise(dir);
            check(dir.entries().empty());
        }
        check(std::filesystem::remove(path));
        std::cout << "stream workspace passed\n";
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
