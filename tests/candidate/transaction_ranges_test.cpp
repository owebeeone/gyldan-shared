#include "transaction_ranges.h"
#include "transaction_decisions.h"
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

template <class Folder> struct Fixture {
    using File = typename Folder::file;
    using Lock = typename Folder::lock;
    using Reopen = j::FileReopener<Folder>;
    using Traits = j::JournalTraits<File, Lock, f::FixedProcess, Reopen>;
    Folder &folder;
    f::SystemUuidSource ids;
    f::FixedProcess process = f::FixedProcess::identified_by(ids.next());
    c::CommonHeader header{c::FileKind::journal(),
                           j::format_version,
                           c::CommonVersion::current(),
                           c::DatabaseId::from_uuid(ids.next()),
                           c::FileId::from_uuid(ids.next()),
                           c::UnitId::from_uuid(ids.next()),
                           c::FileRole::root_journal,
                           c::Coordinates::none(),
                           {},
                           {}};
    c::Catalog<c::CatalogTraits<Folder>> catalog{folder, j::kind_readers()};
    Lock held{typename Lock::name_type{
        folder, f::FileName::from_native(
                    std::string(c::lock_file_of(header.database, header.unit).text()))}};
    c::NamingContext context{c::DatabaseStem::from_text("stream"),
                             {header.database, header.unit, {}}};
    f::FileName name = j::create_journal(catalog, context, header).name;

    explicit Fixture(Folder &dir) : folder(dir) {}

    auto writer(Count buffer) {
        return j::JournalWriter<Traits>::open(folder.open(name), held, process,
                                              Reopen{&folder, name},
                                              j::WriterOptions{buffer, s::range_limits});
    }

    auto file() {
        return folder.open(name);
    }

    auto temp() {
        return s::private_scratch(folder, {Count::mebibytes(128), Count::kibibytes(4)});
    }
};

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
void wide(auto &dir, unsigned operations, std::size_t width) {
    Fixture fixture(dir);
    using core::NumericCodec;
    const auto id = j::TransactionId::from_uuid(fixture.ids.next());
    {
        auto writer = fixture.writer(Count::kibibytes(64));
        auto tx = writer.begin(id);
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
            packer.append({NumericCodec::from_external<core::OperationNumber>(i),
                           core::ReplayEffect::effective},
                          emit);
        }
        const auto totals = packer.finish(emit);
        b::Bytes end(16);
        d::put(end, 0, 8, NumericCodec::to_external(totals.operations));
        d::put(end, 8, 8, NumericCodec::to_external(totals.ranges));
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
} // namespace

int main(int argc, char **argv) {
    try {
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
