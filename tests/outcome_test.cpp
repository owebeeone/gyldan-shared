#include <iostream>
#include <stdexcept>
#include <gyldan/files/memory.h>
#include <gyldan/journal/journal.h>
#include <gyldan/shared/outcome.h>

namespace {
namespace s = gyldan::shared;
namespace c = gyldan::catalog;
namespace j = gyldan::journal;
namespace f = gyldan::files;
namespace b = gyldan::base;
namespace core = gyldan::core;

void require(bool accepted, const char *message) {
    if (!accepted) {
        throw std::runtime_error(message);
    }
}

b::Uuid id(unsigned number) {
    b::Uuid::Bytes bytes{};
    for (unsigned part = 0; part < 4; ++part) {
        bytes[15 - part] = static_cast<std::uint8_t>(number >> (part * 8));
    }
    return b::Uuid::from_bytes(bytes);
}

auto unit() {
    return c::UnitId::from_uuid(id(10));
}

auto attempt(unsigned n) {
    return j::TransactionId::from_uuid(id(n));
}

template <class Call> void refused(s::Refusal wanted, Call &&call) {
    try {
        call();
    } catch (const s::DatabaseRefused &error) {
        require(error.reason() == wanted, "wrong outcome refusal");
        return;
    }
    throw std::runtime_error("expected outcome refusal");
}

struct Fixture {
    using Reopen = j::FileReopener<f::MemoryFolder>;
    using Writer =
        j::JournalWriter<j::JournalTraits<f::MemoryFile, f::MemoryLock, f::FixedProcess, Reopen>>;
    using Reader = j::JournalReader<f::MemoryFile>;
    f::MemoryFolders folders;
    f::MemoryFolder folder = folders.make(f::FolderPath::from_native("/outcomes"));
    f::FileName filename = f::FileName::from_native("main.jrnl");
    f::FixedProcess process = f::FixedProcess::identified_by(id(900));
    f::MemoryLock held{
        f::MemoryLock::name_type{folder, f::FileName::from_native("outcome.writer")}};

    explicit Fixture(j::RecordEncoding encoding = j::RecordEncoding::of(static_cast<std::uint32_t>(
                         core::NumericCodec::to_external(core::record_encoding_version)))) {
        c::Catalog<c::CatalogTraits<f::MemoryFolder>> catalog(folder, s::discovery_kind_readers());
        const c::CommonHeader common{c::FileKind::journal(),
                                     gyldan::journal::format_version,
                                     c::CommonVersion::current(),
                                     c::DatabaseId::from_uuid(id(1)),
                                     c::FileId::from_uuid(id(100)),
                                     unit(),
                                     c::FileRole::root_journal,
                                     c::Coordinates::none(),
                                     {},
                                     {}};
        const c::NamingContext naming{c::DatabaseStem::from_text("main"),
                                      {common.database, common.unit, {}}};
        j::JournalHeader header;
        header.records = encoding;
        filename = j::create_journal(catalog, naming, common, header).name;
    }

    Writer writer() {
        return Writer::open(folder.open(filename), held, process, Reopen{&folder, filename},
                            {b::ByteCount::bytes(1)});
    }

    Reader reader() {
        return Reader::open(folder.open(filename, {f::FileAccess::read_only}));
    }

    auto resolver() {
        s::Discovery discovery(folder);
        return s::OutcomeResolver<f::MemoryFolder>(discovery.select());
    }

    static auto lifecycle(core::ChangeNumber after = core::ChangeNumber::before_first()) {
        return core::Commits::make(std::nullopt, after, {}, {});
    }

    static void root(Writer &writer, unsigned transaction = 200) {
        auto tx = writer.begin(attempt(transaction));
        tx.add(core::encode(core::Records::root(unit().uuid(), "main")));
        tx.commit(core::encode(lifecycle()));
    }

    static void change(Writer &writer, unsigned transaction = 201) {
        auto tx = writer.begin(attempt(transaction));
        tx.add(core::encode(core::Records::begin(
            unit().uuid(),
            core::Version::compose({unit().uuid(), core::ChangeNumber::before_first()}))));
        tx.add(core::encode(
            core::Records::set_store("setting", core::Key::none(), core::Value::null())));
        const auto body = core::Commits::make(
            core::ChangeNumber::first(), core::ChangeNumber::before_first(),
            {{core::OperationNumber::first(), core::ReplayEffect::effective}}, {});
        tx.commit(body.encoded());
    }
};

void committed_lifecycle_numbered_and_child_ownership() {
    Fixture fixture;
    auto writer = fixture.writer();
    Fixture::root(writer);
    Fixture::change(writer);
    auto child = writer.begin(attempt(202));
    child.add(core::encode(core::Records::child(
        id(11), {{unit().uuid(), core::HandleMode::overlay,
                  core::Version::compose({unit().uuid(), core::ChangeNumber::first()})}})));
    child.commit(core::encode(Fixture::lifecycle(core::ChangeNumber::first())));
    const auto names = fixture.folder.entries();
    auto resolver = fixture.resolver();
    auto file = fixture.folder.open(fixture.filename);
    const auto before = file.read(b::ByteOffset::zero(), file.length());
    file.faults().fail_always(f::IoFault::append,
                              std::make_error_code(std::errc::permission_denied));
    file.faults().fail_always(f::IoFault::write_at,
                              std::make_error_code(std::errc::permission_denied));
    file.faults().fail_always(f::IoFault::sync_file,
                              std::make_error_code(std::errc::permission_denied));
    fixture.folder.fail_locks();
    const auto root = resolver.transaction_outcome(unit().uuid(), id(200));
    require(root.status() == core::TransactionStatus::committed && !root.change(),
            "lifecycle outcome acquired a change number");
    const auto numbered = resolver.transaction_outcome(unit().uuid(), id(201));
    require(numbered.status() == core::TransactionStatus::committed &&
                numbered.change() == core::ChangeNumber::first(),
            "numbered commit lost its local number");
    require(resolver.transaction_outcome(unit().uuid(), id(202)) ==
                core::TransactionOutcome::committed(),
            "parent journal did not resolve child lifecycle");
    require(resolver.transaction_outcome(id(11), id(202)).status() ==
                core::TransactionStatus::unknown,
            "child creation was attributed to child journal");
    require(resolver.transaction_outcome(unit().uuid(), id(999)).status() ==
                core::TransactionStatus::unknown,
            "absence fabricated noncommit");
    require(fixture.folder.entries() == names &&
                file.read(b::ByteOffset::zero(), file.length()) == before,
            "diagnostic changed files");
    fixture.folder.heal();
    file.heal();
}

void abort_unfinished_suffix_and_captured_end() {
    Fixture fixture;
    auto writer = fixture.writer();
    Fixture::root(writer);
    const auto boundary = writer.position();
    auto aborted = writer.begin(attempt(203));
    aborted.add(core::encode(core::Records::close(unit().uuid())));
    aborted.rollback();
    require(s::resolve_outcome(fixture.reader(), unit(), attempt(203)) ==
                core::TransactionOutcome::not_committed(),
            "explicit abort did not prove noncommit");
    auto live = writer.begin(attempt(204));
    live.add(core::encode(core::Records::close(unit().uuid())));
    auto captured = fixture.reader();
    require(s::resolve_outcome(fixture.reader(), unit(), attempt(204)).status() ==
                core::TransactionStatus::unknown,
            "live attempt fabricated noncommit");
    live.commit(core::encode(Fixture::lifecycle()));
    require(s::resolve_outcome(std::move(captured), unit(), attempt(204)).status() ==
                core::TransactionStatus::unknown,
            "captured reader followed a later commit");
    require(s::resolve_outcome(fixture.reader(), unit(), attempt(204)) ==
                core::TransactionOutcome::committed(),
            "fresh reader did not see later commit");
    auto suffix = Fixture::Reader::open_from(
        fixture.folder.open(fixture.filename, {f::FileAccess::read_only}), boundary);
    require(s::resolve_outcome(std::move(suffix), unit(), attempt(200)).status() ==
                core::TransactionStatus::unknown,
            "suffix absence fabricated noncommit");
    auto file = fixture.folder.open(fixture.filename);
    file.append(b::Bytes{1});
    require(s::resolve_outcome(fixture.reader(), unit(), attempt(203)).status() ==
                core::TransactionStatus::unknown,
            "torn suffix fabricated noncommit");
    require(s::resolve_outcome(fixture.reader(), unit(), attempt(200)) ==
                core::TransactionOutcome::committed(),
            "torn suffix hid validated earlier commit");
}

void damaged_logical_records_wrong_owner_and_reused_attempt() {
    {
        Fixture fixture;
        auto writer = fixture.writer();
        auto tx = writer.begin(attempt(205));
        tx.add(b::view_of("not Core CBOR"));
        tx.commit(core::encode(Fixture::lifecycle()));
        refused(s::Refusal::journal_invalid, [&] {
            static_cast<void>(s::resolve_outcome(fixture.reader(), unit(), attempt(205)));
        });
    }
    {
        Fixture fixture;
        auto writer = fixture.writer();
        auto tx = writer.begin(attempt(206));
        tx.add(core::encode(core::Records::root(id(99), "foreign")));
        tx.commit(core::encode(Fixture::lifecycle()));
        refused(s::Refusal::journal_mismatch, [&] {
            static_cast<void>(fixture.resolver().transaction_outcome(unit().uuid(), id(206)));
        });
    }
    {
        Fixture fixture;
        auto writer = fixture.writer();
        Fixture::root(writer);
        Fixture::root(writer);
        refused(s::Refusal::journal_invalid, [&] {
            static_cast<void>(s::resolve_outcome(fixture.reader(), unit(), attempt(200)));
        });
    }
    {
        Fixture fixture(j::RecordEncoding::of(99));
        refused(s::Refusal::unsupported_format, [&] {
            static_cast<void>(s::resolve_outcome(fixture.reader(), unit(), attempt(200)));
        });
    }
}

void native_damage_and_io_remain_named() {
    Fixture fixture;
    auto writer = fixture.writer();
    auto file = fixture.folder.open(fixture.filename);
    const auto first_frame = b::ByteOffset::at(b::NumberAccess::raw(file.length()));
    Fixture::root(writer);
    auto resolver = fixture.resolver();
    file.faults().fail_always(f::IoFault::read, std::make_error_code(std::errc::io_error));
    bool io = false;
    try {
        static_cast<void>(resolver.transaction_outcome(unit().uuid(), id(200)));
    } catch (const f::IoError &error) {
        io = error.fault() == f::IoFault::read &&
             error.code() == std::make_error_code(std::errc::io_error);
    }
    file.heal();
    require(io, "read I/O was translated into transaction absence");
    const auto one = file.read(first_frame, b::ByteCount::bytes(1));
    file.write_at(first_frame, b::Bytes{static_cast<std::uint8_t>(one.front() ^ 1U)});
    refused(s::Refusal::journal_damaged,
            [&] { static_cast<void>(resolver.transaction_outcome(unit().uuid(), id(999))); });
}

void copied_locations_missing_history_and_guards() {
    Fixture fixture;
    auto writer = fixture.writer();
    Fixture::root(writer);
    auto source = fixture.folder.open(fixture.filename);
    const auto bytes = source.read(b::ByteOffset::zero(), source.length());
    auto copy = fixture.folders.make(f::FolderPath::from_native("/copy"));
    copy.create(fixture.filename, [&](auto &output) { output.append(bytes); });
    s::Discovery copied(copy);
    auto copy_resolver = s::OutcomeResolver<f::MemoryFolder>(copied.select());
    auto original_resolver = fixture.resolver();
    Fixture::change(writer);
    require(original_resolver.transaction_outcome(unit().uuid(), id(201)).status() ==
                core::TransactionStatus::committed,
            "original location lost committed attempt");
    require(copy_resolver.transaction_outcome(unit().uuid(), id(201)).status() ==
                core::TransactionStatus::unknown,
            "copied UUIDs resolved another location's attempt");
    s::Discovery local(fixture.folder);
    auto process = std::make_shared<f::FixedProcess>(f::FixedProcess::identified_by(id(700)));
    s::OutcomeResolver<f::MemoryFolder, f::FixedProcess> guarded(local.select(), process);
    process->simulate_fork();
    bool forked = false;
    try {
        static_cast<void>(guarded.transaction_outcome(unit().uuid(), id(201)));
    } catch (const core::StateError &error) {
        forked = error.reason() == core::StateFault::forked_session;
    }
    require(forked, "inherited outcome resolver accessed files");
    fixture.folder.remove(fixture.filename);
    require(original_resolver.transaction_outcome(unit().uuid(), id(201)).status() ==
                core::TransactionStatus::unknown,
            "missing history fabricated noncommit");
}
} // namespace

int main() {
    try {
        committed_lifecycle_numbered_and_child_ownership();
        abort_unfinished_suffix_and_captured_end();
        damaged_logical_records_wrong_owner_and_reused_attempt();
        native_damage_and_io_remain_named();
        copied_locations_missing_history_and_guards();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
