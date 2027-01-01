#include "transaction_fresh.h"
#include <cstdlib>

namespace {
using Unit = p::DirectUnit;
using Backend = Unit::BackendType;
namespace f = files;
using Count = b::ByteCount;

// Exit inside the one hook, on either side of journal durability and
// always before mapped publication. The parent owns the whole fixture.
void interrupt(auto &dir, unsigned rows, std::string_view mode) {
    sc::test::Fixture journal_fixture(dir);
    auto journal_writer = journal_fixture.writer(Count::kibibytes(1));
    auto tx = journal_writer.begin(attempt);
    const auto begin = opening();
    tx.add(begin.encoded());
    Unit shadow(p::Space::capacity_hint);
    {
        p::Scope scope(shadow.space);
        auto writer = shadow.backend.begin();
        Fresh<Backend> model{*writer, true, shadow.space};
        generate(rows, [&](const k::Record &document) {
            model.apply(document);
            tx.add(document.encoded());
        });
        static_cast<void>(writer->commit());
    }
    const auto plan = frontier(shadow);
    shadow.space.trim();
    Unit live(p::Space::capacity_hint);
    live.space.provision(plan.allocation_mark().segment());
    auto writer = live.backend.begin();
    Fresh<Backend> model{*writer, true, live.space};
    generate(rows, [&](const auto &document) { model.apply(document); });
    const auto body = metadata(tx, rows);
    static_cast<void>(writer->commit([&](const auto &pending) {
        live.lease.proof_handle()->check_exclusive();
        p::compare(shadow, live, plan, pending.snapshot().checkpoint());
        if (mode == "postcommit") {
            tx.commit(body);
        }
        std::cout << mode << ' ' << rows << ' ' << journal_fixture.name.native().string()
                  << std::endl;
        if (std::cout.good()) {
            std::_Exit(mode == "precommit" ? 73 : 74);
        }
    }));
    throw std::runtime_error("missing hook or boundary marker failure");
}

void recover(auto &dir, unsigned rows, std::string_view mode) {
    const auto entries = dir.entries();
    require(entries.size() == 1, "journal only");
    const auto open = [&] { return dir.open(entries.front(), {f::FileAccess::read_only}); };
    if (mode == "exhaust") {
        auto tiny = sc::private_scratch(dir, {Count::bytes(1), Count::kibibytes(4)});
        try {
            sc::TransactionRanges rejected(open(), tiny);
        } catch (const sc::ScratchFull &) {
            std::cout << "scratch-full\n";
            return;
        }
        throw std::runtime_error("scratch accepted");
    }
    auto source = open();
    const auto header = d::read_headers(source);
    const auto checkpoints = d::read_checkpoints(source, header);
    const auto end = b::ByteOffset::zero() + source.length();
    d::DiscardOutcomes ignored;
    const auto scan = d::scan(
        source, header, checkpoints, end, {}, ignored, [](const auto &) {}, sc::range_limits,
        d::ScanMode::discard_payloads);
    require(scan.ended.end == journal::JournalEnd::clean && checkpoints.trusted, "bad end");
    auto temp = sc::private_scratch(dir, {Count::mebibytes(128), Count::kibibytes(4)});
    sc::TransactionRanges capture(open(), temp);
    Unit rebuilt(p::Space::capacity_hint);
    if (mode == "verify-precommit") {
        require(scan.unfinished.size() == 1 && scan.unfinished.contains(attempt) &&
                    !scan.last_commit,
                "missing unfinished attempt");
        unsigned callbacks = 0;
        const auto visit = [&](auto, auto, auto) { ++callbacks; };
        capture.replay(visit, visit);
        auto ids = b::CountingUuidSource::continuing_after(attempt.uuid());
        const auto read = rebuilt.backend.latest();
        require(!callbacks && !engine::ModelLayout<Backend>::instance(read, ids.next()),
                "partial model");
        std::cout << "verified 0 0 0\n";
        return;
    }
    require(mode == "verify-postcommit" && scan.unfinished.empty() && scan.last_id == attempt &&
                checkpoints.latest && d::PositionAccess::end(checkpoints.latest->position) == end,
            "missing durable attempt");
    rebuild_fresh(rebuilt, capture, rows, true);
    require(activate_fresh(rebuilt) > 0, "missing sealed prefix");
    // Once ready, ordinary unmap retains the file handle.
    p::Space::close_files = false;
    const auto last = frontier(rebuilt).allocation_mark().segment();
    auto current = rebuilt.backend.latest();
    check_values<engine::ModelLayout<Backend>>(current, rows, rebuilt.space);
    // Open an independent reader after activation, without handing over
    // writer pointers, mapping state, or an observed inventory.
    const auto retained = p::MeasuredMapping::live;
    p::MeasuredMapping::limit_bytes = retained + (64ULL << 20);
    if (rows == 1024) {
        bool refused = false;
        try {
            static_cast<void>(p::Space::open(rebuilt.fixture.folder, rebuilt.config));
        } catch (const p::MappingLimit &) {
            refused = true;
        }
        require(refused && p::MeasuredMapping::live == retained, "eager open control");
    }
    {
        p::Space reader{p::Space::open_windowed_reader(rebuilt.fixture.folder, rebuilt.config)};
        auto provider = std::make_shared<p::DirectBase>(reader, generations::HeapLock::Name{});
        Backend backend(provider, rebuilt.config.tree_layout);
        auto view = backend.latest();
        check_values<engine::ModelLayout<Backend>>(view, rows, reader);
        for (auto n = mapped::SegmentNumber::at(2); n <= last; n = n.next()) {
            const auto slot = reader.context_handle()->slots.segment(n);
            require(slot && !slot->mapping && !slot->file, "retained reader attachment");
        }
    }
    require(p::MeasuredMapping::live == retained, "reader retained mapping");
    std::cout << "verified " << rows << ' ' << rows * (columns + 1) << " 1\n";
}
} // namespace

int main(int argc, char **argv) {
    try {
        require(argc == 3, "expected mode and rows");
        const std::string_view mode(argv[1]), count(argv[2]);
        require(count == "128" || count == "1024", "wrong width");
        const unsigned rows = count == "128" ? 128 : 1024;
        p::Space::capacity_hint = mapped::SegmentSize::of(Count::mebibytes(1));
        p::Space::hot = 36;
        p::Space::retain = 24;
        p::Space::windows = p::Space::close_files = true;
        f::DiskFolders folders;
        const auto cwd = std::filesystem::current_path();
        if (mode == "precommit" || mode == "postcommit") {
            p::MeasuredMapping::limit_bytes = 96ULL << 20;
            const auto path = cwd / "writer";
            require(std::filesystem::create_directory(path), "writer path exists");
            auto dir = folders.open(f::FolderPath::from_native(path));
            interrupt(dir, rows, mode);
        } else {
            p::MeasuredMapping::limit_bytes = 80ULL << 20;
            auto dir = folders.open(f::FolderPath::from_native(cwd));
            recover(dir, rows, mode);
            require(!p::MeasuredMapping::live, "mapping leak");
        }
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
