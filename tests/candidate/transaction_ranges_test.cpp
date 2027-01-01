#include "transaction_journal_fixture.h"
#include "transaction_decisions.h"
#include <charconv>
#include <cstdlib>
#include <filesystem>
#include <iostream>

namespace {
using namespace gyldan;
namespace j = journal;
namespace d = j::detail;
namespace s = shared::candidate;
namespace f = files;
namespace b = base;
namespace c = catalog;
using Count = b::ByteCount;
using Offset = b::ByteOffset;

void require(bool ok) {
    if (!ok) {
        throw std::runtime_error("unexpected range replay");
    }
}

template <class Error> void refused(auto &&fn) {
    try {
        fn();
    } catch (const Error &) {
        return;
    }
    throw std::runtime_error("expected range refusal");
}

using s::test::Fixture;

void interleaved() {
    f::MemoryFolders folders;
    auto dir = folders.make(f::FolderPath::from_native("ranges"));
    Fixture fixture(dir);
    const auto a = j::TransactionId::from_uuid(fixture.ids.next());
    const auto b_id = j::TransactionId::from_uuid(fixture.ids.next());
    const auto cut = [&] {
        auto writer = fixture.writer(Count::bytes(1));
        auto x = writer.begin(a);
        x.add(b::view_of("first"));
        auto y = writer.begin(b_id);
        y.add(b::view_of("other"));
        const auto pos = y.commit(b::view_of("one"));
        auto cancel = writer.begin(b_id);
        cancel.add(b::view_of("never"));
        cancel.rollback();
        x.add(b::view_of("second"));
        x.commit(b::view_of("two"));
        auto reuse = writer.begin(a);
        reuse.add(b::view_of("new"));
        reuse.commit(b::view_of("three"));
        writer.begin(b_id).commit();
        return pos;
    }();
    using Reader = j::JournalReader<decltype(fixture.file())>;
    for (bool suffix : {false, true}) {
        auto reader =
            suffix ? Reader::open_from(fixture.file(), cut) : Reader::open(fixture.file());
        std::vector<j::CommittedTransaction> expected;
        const auto scan =
            reader.for_each_committed([&](auto tx) { expected.push_back(std::move(tx)); });
        require(scan.end == j::JournalEnd::clean && expected.size() == (suffix ? 3U : 4U));
        auto temp = fixture.temp();
        s::TransactionRanges captured(fixture.file(), temp, j::PendingLimits{2, 139},
                                      suffix ? std::optional(cut) : std::nullopt);
        std::size_t commit = 0, record = 0;
        std::optional<Offset> attempt;
        captured.replay(
            [&](auto id, auto first, auto bytes) {
                const auto &tx = expected.at(commit);
                require(tx.id == id && std::ranges::equal(tx.records.at(record++), bytes));
                require(!attempt || *attempt == first);
                attempt = first;
            },
            [&](auto id, auto first, auto bytes) {
                const auto &tx = expected.at(commit++);
                require(tx.id == id && tx.records.size() == record &&
                        std::ranges::equal(tx.commit_body, bytes));
                require(!attempt || *attempt == first);
                record = 0;
                attempt.reset();
            });
        require(commit == expected.size());
    }
    for (const auto limits : {j::PendingLimits{1, 139}, j::PendingLimits{2, 138}}) {
        auto temp = fixture.temp();
        refused<j::JournalLimit>(
            [&] { s::TransactionRanges ranges(fixture.file(), temp, limits); });
    }
    auto temp = fixture.temp();
    s::TransactionRanges capture(fixture.file(), temp);
    auto source = fixture.file();
    const auto at = d::read_headers(source).data;
    const auto before = j::read_frame(source, at, Offset::zero() + source.length());
    auto changed = before.payload;
    changed.back() ^= 1;
    source.write_at(at, j::encode_frame(*before.number, changed));
    unsigned calls = 0;
    const auto visit = [&](auto, auto, auto) { ++calls; };
    refused<j::JournalRecoveryRefused>([&] { capture.replay(visit, visit); });
    require(!calls);
    source.write_at(at, j::encode_frame(*before.number, before.payload));
    const auto tail = d::PositionAccess::end(cut);
    source.write_at(tail, b::view_of("bad!"));
    const auto prefix = [&] {
        auto fresh = fixture.temp();
        return s::TransactionRanges(fixture.file(), fresh, s::range_limits, std::nullopt, cut);
    }();
    prefix.replay(visit, visit);
    require(calls == 2);
    refused<j::JournalDamaged>([&] { s::TransactionRanges damaged(fixture.file(), temp); });
    require(std::ranges::equal(source.read(tail, Count::bytes(4)), b::view_of("bad!")));
    source.write_at(at, b::view_of("bad!"));
    refused<j::JournalDamaged>([&] { s::TransactionRanges damaged(fixture.file(), temp); });
}

// Private generic Journal payloads, never a Shared catalog encoding.
b::Bytes stage_wide(auto &tx, unsigned operations, std::size_t width) {
    using core::NumericCodec;
    b::Bytes input(width, 42);
    input[0] = 0;
    for (unsigned i = 1; i <= operations; ++i) {
        d::put(input, 1, 8, i);
        tx.add(input);
    }
    s::DecisionPacker packer;
    const auto emit = [&](s::DecisionRange page) {
        b::Bytes data(17, 1);
        d::put(data, 1, 8, NumericCodec::to_external(page.first));
        d::put(data, 9, 8, NumericCodec::to_external(page.count));
        b::append(data, page.packed);
        tx.add(data);
    };
    for (unsigned i = 1; i <= operations; ++i) {
        packer.append(
            {NumericCodec::from_external<core::OperationNumber>(i), core::ReplayEffect::effective},
            emit);
    }
    const auto totals = packer.finish(emit);
    b::Bytes end(16);
    d::put(end, 0, 8, NumericCodec::to_external(totals.operations));
    d::put(end, 8, 8, NumericCodec::to_external(totals.ranges));
    return end;
}

void wide(auto &dir, unsigned operations, std::size_t width) {
    Fixture fixture(dir);
    using core::NumericCodec;
    const auto id = j::TransactionId::from_uuid(fixture.ids.next());
    {
        auto writer = fixture.writer(Count::kibibytes(64));
        auto tx = writer.begin(id);
        const auto end = stage_wide(tx, operations, width);
        tx.commit(end);
    }
    auto temp = fixture.temp();
    s::TransactionRanges capture(fixture.file(), temp);
    s::DecisionValidator validator;
    unsigned rows = 0, decisions = 0, commits = 0;
    capture.replay(
        [&](auto tx, auto, b::ByteView bytes) {
            require(tx == id && bytes.size() >= 9);
            const auto op = NumericCodec::from_external<core::OperationNumber>(d::get(bytes, 1, 8));
            if (bytes.front() == 0) {
                require(bytes.size() == width &&
                        std::ranges::all_of(bytes.subspan(9), [](auto v) { return v == 42; }));
                validator.operation(op);
                ++rows;
            } else {
                require(bytes.front() == 1 && bytes.size() >= 17);
                validator.range({op,
                                 NumericCodec::from_external<s::DecisionCount>(d::get(bytes, 9, 8)),
                                 bytes.subspan(17)},
                                [&](auto decision) {
                                    require(decision.effect == core::ReplayEffect::effective);
                                    ++decisions;
                                });
            }
        },
        [&](auto tx, auto, b::ByteView bytes) {
            require(tx == id && bytes.size() == 16);
            require(validator.finish(
                        {NumericCodec::from_external<s::DecisionCount>(d::get(bytes, 0, 8)),
                         NumericCodec::from_external<s::DecisionRangeCount>(
                             d::get(bytes, 8, 8))}) == s::DecisionSummary::effective);
            ++commits;
        });
    require(rows == operations && decisions == operations && commits == 1);
    std::cout << "operations=" << rows << " input=" << rows * width
              << " journal=" << d::raw(fixture.file().length()) << " scratch=" << d::raw(temp.end())
              << '\n';
}

// Subprocess-only modes use fresh directories owned by the Python harness.
const auto crash_id =
    j::TransactionId::from_uuid(b::Uuid::parse("4f696f8a-016e-4e15-89b6-ab21c67b5a95"));
constexpr std::size_t crash_width = 16;
constexpr std::size_t large_width = 1U << 20;

// Independent of DecisionValidator and the writer's packing helpers. Check
// each field and bit against the generated stream, including zero spare bits.
struct Oracle {
    unsigned expected;
    std::size_t width;
    unsigned rows = 0;
    unsigned decisions = 0;
    unsigned ranges = 0;
    unsigned commits = 0;

    void record(b::ByteView bytes) {
        require(commits == 0);
        if (rows < expected) {
            ++rows;
            require(bytes.size() == width && bytes[0] == 0 && d::get(bytes, 1, 8) == rows &&
                    std::ranges::all_of(bytes.subspan(9), [](auto value) { return value == 42; }));
            return;
        }
        const auto count = std::min(32768U, expected - decisions);
        require(count != 0 && bytes.size() == 17 + (count + 7) / 8 && bytes[0] == 1 &&
                d::get(bytes, 1, 8) == decisions + 1 && d::get(bytes, 9, 8) == count);
        for (unsigned i = 0; i < count; i += 8) {
            require(bytes[17 + i / 8] == (1U << std::min(8U, count - i)) - 1);
        }
        decisions += count;
        ++ranges;
    }

    void terminal(b::ByteView bytes) {
        require(commits == 0 && rows == expected && decisions == expected && bytes.size() == 16 &&
                d::get(bytes, 0, 8) == expected && d::get(bytes, 8, 8) == ranges);
        ++commits;
    }
};

void verify(auto &dir, const auto &name, unsigned operations, bool committed, std::size_t width) {
    const auto open = [&] { return dir.open(name, {f::FileAccess::read_only}); };
    auto file = open();
    const auto headers = d::read_headers(file);
    const auto checkpoints = d::read_checkpoints(file, headers);
    const auto limit = Offset::zero() + file.length();
    // Demonstrate an actual surviving attempt even when replay must be empty.
    Oracle persisted{operations, width};
    d::DiscardOutcomes ignored;
    const auto scan = d::scan(
        file, headers, checkpoints, limit, std::nullopt, ignored, [](const auto &) {},
        s::range_limits, d::ScanMode::discard_payloads,
        [&](auto first, auto, const auto &, const auto &chunk) {
            require(first == headers.data && chunk.transaction == crash_id);
            if (chunk.kind == j::ChunkKind::records) {
                chunk.visit_records([&](auto bytes) { persisted.record(bytes); });
            } else {
                require(chunk.kind == j::ChunkKind::commit);
                persisted.terminal(chunk.body);
            }
        });
    require(scan.ended.end == j::JournalEnd::clean && persisted.rows == operations &&
            persisted.decisions >= operations / 32768U * 32768U);
    if (committed) {
        require(scan.unfinished.empty() && persisted.commits == 1 && checkpoints.trusted &&
                checkpoints.latest &&
                d::PositionAccess::end(checkpoints.latest->position) == limit);
    } else {
        require(scan.unfinished.size() == 1 && scan.unfinished.contains(crash_id) &&
                persisted.commits == 0 && !scan.last_commit);
    }
    auto temp = s::private_scratch(dir, {Count::mebibytes(512), Count::kibibytes(4)});
    s::TransactionRanges capture(open(), temp);
    Oracle replayed{operations, width};
    capture.replay(
        [&](auto tx, auto first, auto bytes) {
            require(committed && tx == crash_id && first == headers.data);
            replayed.record(bytes);
        },
        [&](auto tx, auto first, auto bytes) {
            require(committed && tx == crash_id && first == headers.data);
            replayed.terminal(bytes);
        });
    require(replayed.commits == (committed ? 1U : 0U));
    std::cout << "verified " << replayed.rows << ' ' << replayed.decisions << ' '
              << replayed.commits << '\n';
}

void subprocess(std::string_view mode, std::string_view count, std::size_t width) {
    unsigned operations{};
    const auto result = std::from_chars(count.data(), count.data() + count.size(), operations);
    require(result.ec == std::errc{} && result.ptr == count.data() + count.size() &&
            operations >= 32768U && operations <= 16777216U);
    require(width == crash_width || operations == 34816U);
    f::DiskFolders folders;
    const auto cwd = std::filesystem::current_path();
    if (mode == "precommit" || mode == "postcommit") {
        const auto path = cwd / "writer";
        require(std::filesystem::create_directory(path));
        auto dir = folders.open(f::FolderPath::from_native(path));
        Fixture fixture(dir);
        // A complete decision page exceeds this threshold. At least one
        // page and all operations reach the journal before the first exit.
        auto writer = fixture.writer(Count::kibibytes(4));
        auto tx = writer.begin(crash_id);
        const auto end = stage_wide(tx, operations, width);
        if (mode == "postcommit") {
            tx.commit(end);
        }
        std::cout << mode << ' ' << operations << ' ' << fixture.name.native().string()
                  << std::endl;
        std::_Exit(mode == "precommit" ? 73 : 74);
    }
    require(mode == "exhaust" || mode == "verify-precommit" || mode == "verify-postcommit");
    auto dir = folders.open(f::FolderPath::from_native(cwd));
    const auto entries = dir.entries();
    require(entries.size() == 1);
    const auto &name = entries.front();
    if (mode == "exhaust") {
        auto temp = s::private_scratch(dir, {Count::bytes(1), Count::kibibytes(4)});
        refused<s::ScratchFull>([&] {
            s::TransactionRanges capture(dir.open(name, {f::FileAccess::read_only}), temp);
        });
        std::cout << "scratch-full\n";
    } else {
        verify(dir, name, operations, mode == "verify-postcommit", width);
    }
}
} // namespace

int main(int argc, char **argv) {
    try {
        if (argc == 3 || argc == 4) {
            require(argc == 3 || std::string_view(argv[3]) == "--34-gib");
            subprocess(argv[1], argv[2], argc == 3 ? crash_width : large_width);
            return 0;
        }
        interleaved();
        const auto path = std::filesystem::temp_directory_path() /
                          ("gyldan-ranges-" + f::SystemUuidSource{}.next().text());
        require(std::filesystem::create_directory(path));
        {
            f::DiskFolders folders;
            auto dir = folders.open(f::FolderPath::from_native(path));
            if (argc == 1) {
                wide(dir, 132096, 16);
            } else {
                const std::string_view mode(argv[1]);
                require(mode == "1" || mode == "4" || mode == "16" || mode == "34");
                const unsigned factor = mode == "1"    ? 1U
                                        : mode == "4"  ? 4U
                                        : mode == "16" ? 16U
                                                       : 34U;
                wide(dir, 65536U * factor, 1024);
            }
            for (const auto &entry : dir.entries()) {
                dir.remove(entry);
            }
        }
        require(std::filesystem::remove(path));
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
