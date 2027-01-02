#include <gyldan/shared/stream_workspace.h>
#include <filesystem>
#include <chrono>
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

struct ObservedFolder : files::DiskFolder {
    unsigned &opens;
    bool &deny;

    template <class Action>
    decltype(auto) with_temporary_file(const files::FileName &name, Action &&action) {
        ++opens;
        if (deny) {
            throw ss::ScratchFull();
        }
        return files::DiskFolder::with_temporary_file(name, std::forward<Action>(action));
    }
};

void spill(files::DiskFolder &folder, ss::ProcessBudget &pool, core::Uuid owner, core::Uuid id) {
    unsigned opens = 0;
    bool deny = true;
    ObservedFolder observed{folder, opens, deny};
    const ss::ScratchLimits limits{Count::mebibytes(8), Count::bytes(512), Count::bytes(1024)};
    const base::Bytes a(1000, 9), b(1000, 7);
    using Offset = base::ByteOffset;
    {
        auto scratch = ss::private_scratch(observed, limits);
        auto old = scratch.append(a);
        scratch.append(base::ByteView(b).first(24));
        check(opens == 0);
        refused<ss::ScratchFull>([&] { scratch.append(b); });
        check(opens == 1 && old.read(Offset::zero(), Count::bytes(1)) == base::Bytes{9});
    }
    deny = false;
    opens = 0;
    {
        auto scratch = ss::private_scratch(observed, limits);
        auto old = scratch.append(a);
        auto cross = scratch.append(b);
        scratch.append(a);
        check(opens == 1 && old.read(Offset::at(999), Count::bytes(1)) == base::Bytes{9});
        base::Bytes data;
        cross.visit([&](auto part) { base::append(data, part); });
        check(data == b);
        check(scratch.range(Offset::at(999), Count::bytes(26)).read(
            Offset::zero(), Count::bytes(26)).front() == 9);
    }
    {
        // Non-aligned threshold. Repeated wrap, direct large append and a
        // read spanning the flushed prefix and live tail.
        const ss::ScratchLimits odd{limits.quota, Count::bytes(512), Count::bytes(777)};
        opens = 0;
        auto scratch = ss::private_scratch(observed, odd);
        base::Bytes expected;
        for (unsigned i = 0; i < 20; ++i) {
            const base::Bytes chunk(i == 3 ? 2301 : 259, static_cast<std::uint8_t>(i));
            scratch.append(chunk);
            base::append(expected, chunk);
            check(opens == (i < 3 ? 0u : 1u));
            base::Bytes all;
            scratch.range(Offset::zero(), Count::bytes(expected.size())).visit(
                [&](auto part) { base::append(all, part); });
            check(all == expected);
        }
    }
    {
        opens = 0;
        const ss::ScratchLimits paged{limits.quota, Count::kibibytes(128), Count::bytes(131077)};
        auto scratch = ss::private_scratch(observed, paged);
        check(scratch.allocated_memory().is_zero());
        scratch.append(a);
        check(scratch.allocated_memory() == Count::kibibytes(64));
        base::Bytes expected = a;
        for (auto n : {130077u, 1u, 131076u, 400000u}) {
            base::Bytes chunk(n, static_cast<std::uint8_t>(n));
            scratch.append(chunk);
            base::append(expected, chunk);
            check(opens == (expected.size() > 131077 ? 1u : 0u));
            check(scratch.allocated_memory() == paged.memory);
            base::Bytes all;
            scratch.range(Offset::zero(), Count::bytes(expected.size())).visit(
                [&](auto part) { base::append(all, part); });
            check(all == expected);
        }
    }
    ss::ScratchVolume volume(Count::mebibytes(32));
    for (unsigned mib : {1u, 8u}) {
        opens = 0;
        ss::Admission probe(observed, pool, volume,
                            {Count::mebibytes(32), limits.window, Count::mebibytes(mib)});
        auto workspace = probe.acquire(es::Purpose::writer, owner, id);
        auto batch = workspace->begin();
        unsigned n = 0;
        while (!opens && n < 8192) {
            batch->put(es::Table::slots, base::Bytes{static_cast<std::uint8_t>(n >> 8),
                                                       static_cast<std::uint8_t>(n)}, a);
            ++n;
        }
        std::cout << mib << " MiB first spill at 1000-byte slot " << n << std::endl;
    }
    // Compare identical admitted batches. Report wall time without a timing gate.
    for (const bool memory : {true, false}) {
        opens = 0;
        deny = memory;
        ss::ScratchLimits budget{limits.quota, limits.window};
        if (!memory) {
            budget.memory = Count::zero();
        }
        ss::Admission admission(observed, pool, volume, budget);
        const auto start = std::chrono::steady_clock::now();
        constexpr unsigned repetitions = 50;
        for (unsigned i = 0; i < repetitions; ++i) {
            auto workspace = admission.acquire(es::Purpose::writer, owner, id);
            auto batch = workspace->begin();
            for (unsigned n = 0; n < 16; ++n) {
                batch->put(es::Table::slots, base::Bytes{static_cast<std::uint8_t>(n)}, a);
            }
            batch->seal({core::RevisionNumber::initial(), 0});
            batch->install();
            check(workspace->snapshot()->find(es::Table::slots, base::Bytes{15}) == a);
        }
        const auto elapsed = std::chrono::steady_clock::now() - start;
        std::cout << repetitions << " batches, " << opens << " scratch files, "
                  << std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count()
                  << " us" << std::endl;
        check(opens == (memory ? 0u : repetitions));
    }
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
    spill(folder, pool, unit, attempt);
    check(pool.usage() == idle);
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
