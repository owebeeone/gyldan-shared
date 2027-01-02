#include <iostream>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <gyldan/files/memory.h>
#include <gyldan/journal/journal.h>
#include <gyldan/shared/native_replay.h>

namespace {
namespace s = gyldan::shared;
namespace c = gyldan::catalog;
namespace j = gyldan::journal;
namespace f = gyldan::files;
namespace b = gyldan::base;
namespace core = gyldan::core;
static_assert(std::same_as<s::NativeReplayTraits::mark_type, s::JournalPublication>);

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

auto owner() {
    return c::UnitId::from_uuid(id(10));
}

auto attempt(unsigned n) {
    return j::TransactionId::from_uuid(id(n));
}

template <class Call> void refused(s::Refusal wanted, Call &&call) {
    try {
        call();
    } catch (const s::DatabaseRefused &error) {
        require(error.reason() == wanted, "wrong native replay refusal");
        return;
    }
    throw std::runtime_error("expected native replay refusal");
}

struct Fixture {
    using Reopen = j::FileReopener<f::MemoryFolder>;
    using Writer =
        j::JournalWriter<j::JournalTraits<f::MemoryFile, f::MemoryLock, f::FixedProcess, Reopen>>;
    using Reader = j::JournalReader<f::MemoryFile>;
    using Stream = s::NativeReplayStream<f::MemoryFile>;
    f::MemoryFolders folders;
    f::MemoryFolder folder = folders.make(f::FolderPath::from_native("/native-replay"));
    f::FileName filename = f::FileName::from_native("main.jrnl");
    f::FixedProcess process = f::FixedProcess::identified_by(id(900));
    f::MemoryLock held{f::MemoryLock::name_type{folder, f::FileName::from_native("replay.writer")}};

    explicit Fixture(j::RecordEncoding encoding = j::RecordEncoding::of(static_cast<std::uint32_t>(
                         core::NumericCodec::to_external(core::record_encoding_version)))) {
        c::Catalog<c::CatalogTraits<f::MemoryFolder>> catalog(folder, j::kind_readers());
        const c::CommonHeader common{c::FileKind::journal(),
                                     gyldan::journal::format_version,
                                     c::CommonVersion::current(),
                                     c::DatabaseId::from_uuid(id(1)),
                                     c::FileId::from_uuid(id(100)),
                                     owner(),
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

    auto read_file() {
        return folder.open(filename, {f::FileAccess::read_only});
    }

    Writer writer() {
        return Writer::open(folder.open(filename), held, process, Reopen{&folder, filename},
                            {b::ByteCount::bytes(1)});
    }

    Reader reader() {
        return Reader::open(read_file());
    }

    Stream stream(std::optional<s::JournalPublication> start = {}) {
        return Stream::open(read_file(), owner(), std::move(start));
    }

    static auto lifecycle(core::ChangeNumber after = core::ChangeNumber::before_first()) {
        return core::Commits::make(std::nullopt, after, {}, {});
    }

    static j::JournalPosition root(Writer &writer, unsigned transaction = 200) {
        auto tx = writer.begin(attempt(transaction));
        tx.add(core::encode(core::Records::root(owner().uuid(), "main")));
        return tx.commit(core::encode(lifecycle()));
    }

    static j::JournalPosition change(Writer &writer, unsigned transaction = 201) {
        auto tx = writer.begin(attempt(transaction));
        tx.add(core::encode(core::Records::begin(
            owner().uuid(),
            core::Version::compose({owner().uuid(), core::ChangeNumber::before_first()}))));
        tx.add(core::encode(
            core::Records::set_store("setting", core::Key::none(), core::Value::string("value"))));
        const auto body = core::Commits::make(
            core::ChangeNumber::first(), core::ChangeNumber::before_first(),
            {{core::OperationNumber::first(), core::ReplayEffect::effective}}, {});
        return tx.commit(body.encoded());
    }

    static j::JournalPosition child(Writer &writer, unsigned transaction = 202) {
        auto tx = writer.begin(attempt(transaction));
        tx.add(core::encode(core::Records::child(
            id(11), {{owner().uuid(), core::HandleMode::overlay,
                      core::Version::compose({owner().uuid(), core::ChangeNumber::first()})}})));
        return tx.commit(core::encode(lifecycle(core::ChangeNumber::first())));
    }
};

void native_positions_owning_documents_and_child_parent() {
    Fixture fixture;
    auto writer = fixture.writer();
    const auto beginning = writer.position();
    const auto root_end = Fixture::root(writer);
    auto aborted = writer.begin(attempt(299));
    aborted.add(core::encode(core::Records::close(owner().uuid())));
    aborted.rollback();
    const auto change_before = writer.position();
    const auto change_end = Fixture::change(writer);
    const auto child_end = Fixture::child(writer);
    std::optional<s::NativeChangeRecords> retained;
    auto stream = fixture.stream();
    require(stream.beginning().before == beginning && !stream.beginning().previous,
            "stream fabricated native first position");
    unsigned count = 0;
    const auto ended =
        stream.for_each([&](s::NativeChangeRecords change, const j::JournalPosition &end) {
            require(change.handle == owner().uuid(), "change lost its journal owner");
            const auto encoded = s::NativeMarkEncoding{}(change.before);
            const auto mark = s::JournalPublication::decode(encoded);
            require(mark.before == change.before.before && mark.previous == change.before.previous,
                    "mark encoding changed native replay identity");
            if (count == 0) {
                require(change.transaction == id(200) && change.before.before == beginning &&
                            !change.before.previous && end == root_end,
                        "root before/end differs from native writer");
            } else if (count == 1) {
                require(change.transaction == id(201) && change.before.before == change_before &&
                            change.before.previous == attempt(200) && end == change_end,
                        "prior commit UUID/position was not threaded across abort");
                retained = std::move(change);
            } else if (count == 2) {
                require(change.transaction == id(202) && change.before.before == change_end &&
                            change.before.previous == attempt(201) && end == child_end,
                        "child replay lost native prior identity");
                require(change.records.front().wire().kind == core::RecordKind::Child &&
                            core::RecordFields::uuid(change.records.front().wire().child->handle) ==
                                id(11),
                        "child record was translated to parent target");
            } else {
                throw std::runtime_error("unexpected replay unit");
            }
            ++count;
        });
    require(ended.end == j::JournalEnd::clean && count == 3,
            "native stream did not return each complete committed unit");
    require(retained && retained->records.size() == 2 &&
                retained->records[1].wire().set_store->property == "setting" &&
                retained->records[1].wire().set_store->value.text ==
                    std::optional<std::string_view>("value"),
            "owning decoded wire fields outlived their bytes");
    auto suffix = fixture.stream(s::JournalPublication{root_end, attempt(200)});
    unsigned suffix_count = 0;
    suffix.for_each([&](const s::NativeChangeRecords &change, const auto &) {
        require(change.transaction != id(200), "suffix replay repeated represented root");
        ++suffix_count;
    });
    require(suffix_count == 2, "suffix replay lost committed input");
    bool wrong = false;
    try {
        static_cast<void>(fixture.stream(s::JournalPublication{root_end, attempt(999)}));
    } catch (const j::JournalDamaged &) {
        wrong = true;
    }
    require(wrong, "suffix accepted a forged preceding UUID");
}

void fixed_eof_rescans_and_copied_location() {
    Fixture fixture;
    auto writer = fixture.writer();
    Fixture::root(writer);
    auto file = fixture.read_file();
    const auto bytes = file.read(b::ByteOffset::zero(), file.length());
    auto copy = fixture.folders.make(f::FolderPath::from_native("/native-replay-copy"));
    copy.create(fixture.filename, [&](auto &output) { output.append(bytes); });
    auto copied =
        Fixture::Stream::open(copy.open(fixture.filename, {f::FileAccess::read_only}), owner());
    auto captured = fixture.stream();
    unsigned count = 0;
    captured.for_each([&](const auto &, const auto &) {
        ++count;
        Fixture::change(writer);
    });
    require(count == 1, "first scan followed concurrent journal growth");
    count = 0;
    captured.for_each([&](const auto &, const auto &) { ++count; });
    require(count == 1, "rescan recaptured a newer EOF");
    count = 0;
    copied.for_each([&](const auto &, const auto &) { ++count; });
    require(count == 1, "copied identities redirected input to original location");
    auto fresh = fixture.stream();
    count = 0;
    fresh.for_each([&](const auto &, const auto &) { ++count; });
    require(count == 2, "fresh capture did not admit later commit");
}

// A protocol observer, not another model. Engine alone chooses the effective
// records and owns the immutable source envelope paired with each plan.
struct ReplayProbe {
    struct Candidate {
        s::JournalPublication mark;
    };

    unsigned preparations = 0, effects = 0, publications = 0, aborts = 0;

    Candidate prepare(const gyldan::engine::BasicReplayHeader<s::JournalPublication> &header) {
        ++preparations;
        require(s::NativeMarkEncoding{}(header.before) == header.before.encode(),
                "receiver encoded a different native mark");
        return {header.before};
    }

    void apply(Candidate &, const core::Record &record,
               std::optional<core::OperationNumber> operation) {
        require(record.wire().kind == core::RecordKind::SetStore &&
                    operation == core::OperationNumber::first(),
                "Engine replay did not choose the actual effective record");
        ++effects;
    }

    void publish(Candidate &) {
        ++publications;
    }

    void abort(Candidate &) noexcept {
        ++aborts;
    }
};

struct ObservedFolder : f::MemoryFolder {
    unsigned &opens;

    template <class Action>
    decltype(auto) with_temporary_file(const f::FileName &name, Action &&action) {
        ++opens;
        return f::MemoryFolder::with_temporary_file(name, std::forward<Action>(action));
    }
};

void indexed_effects_outlive_reader_and_retry_after_io_failure(
    std::optional<b::ByteCount> memory = {}) {
    Fixture fixture;
    auto writer = fixture.writer();
    Fixture::root(writer);
    auto tx = writer.begin(attempt(201));
    const auto zero = core::ChangeNumber::before_first();
    tx.add(core::encode(core::Records::begin(owner().uuid(),
                                             core::Version::compose({owner().uuid(), zero}))));
    std::vector<core::ReplayDecision> decisions;
    const auto value = [](unsigned n) {
        return std::to_string(n) + std::string(n == 32 ? 70000 : 4096, 'a');
    };
    for (unsigned n = 1; n <= 64; ++n) {
        tx.add(core::encode(core::Records::set_store("setting", core::Key::text(std::to_string(n)),
                                                     core::Value::string(value(n)))));
        decisions.push_back({core::NumericCodec::from_external<core::OperationNumber>(n),
                             core::ReplayEffect::effective});
    }
    const auto body = core::Commits::make(core::ChangeNumber::first(), zero, decisions, {});
    tx.commit(body.encoded());
    std::optional<s::NativeReplayEffects> retained;
    unsigned opens = 0;
    auto paging = memory ? s::detail::replay_paging(ObservedFolder{fixture.folder, opens}, *memory)
                         : s::detail::ReplayPaging{};
    Fixture::Stream::open(fixture.read_file(), owner(), {}, {}, {}, {}, false, paging)
        .effects([&](auto plan, const auto &) {
            if (plan.header().transaction == id(201)) {
                retained.emplace(std::move(plan));
            }
        }, false);
    require(retained.has_value(), "missing indexed plan");
    require(opens == (memory && memory->is_zero() ? 1u : 0u), "wrong replay scratch policy");
    auto file = fixture.read_file();
    file.faults().fail_always(f::IoFault::read, std::make_error_code(std::errc::io_error));
    ReplayProbe probe;
    bool refused = false;
    try {
        retained->apply(probe);
    } catch (const f::IoError &) {
        refused = true;
    }
    file.heal();
    require(refused && probe.aborts == 1 && !probe.effects && !probe.publications,
            "missing indexed payload escaped abort");
    struct Check : ReplayProbe {
        std::vector<core::Record> rows;
        void apply(Candidate &, const core::Record &row, std::optional<core::OperationNumber> op) {
            rows.push_back(row);
            require(op && core::NumericCodec::to_external(*op) == rows.size(), "wrong ordinal");
        }
    } check;
    retained->apply(check);
    require(check.publications == 1 && check.rows.size() == 64, "incomplete retry");
    for (unsigned n = 1; n <= 64; ++n) {
        const auto &item = *check.rows[n - 1].wire().set_store;
        require(core::RecordFields::value(item.value) == core::Value::string(value(n)) &&
                    core::RecordFields::key(item.key) == core::Key::text(std::to_string(n)),
                "indexed window lost record ownership or order");
    }
}

void deferred_store_dispatch(bool receipt) {
    Fixture fixture;
    auto writer = fixture.writer();
    auto tx = writer.begin(attempt(218));
    const auto zero = core::ChangeNumber::before_first();
    tx.add(core::encode(core::Records::begin(owner().uuid(),
                                             core::Version::compose({owner().uuid(), zero}))));
    tx.add(core::encode(core::Records::set_store(receipt ? "migration_applied" : "metric",
                                                 core::Key::none(), core::Value::null())));
    const auto body = core::Commits::make(core::ChangeNumber::first(), zero,
        {{core::OperationNumber::first(), core::ReplayEffect::effective}}, {});
    tx.commit(body.encoded());
    struct Probe : ReplayProbe {
        using Directory = gyldan::engine::replay_detail::EffectDirectory;
        std::shared_ptr<const Directory> pinned;
        unsigned deferred = 0;
        void defer_stores(Candidate &, std::shared_ptr<const Directory> input) {
            ++deferred;
            pinned = std::move(input);
        }
        void publish(Candidate &candidate) {
            if (pinned) {
                pinned->visit({}, [&](const auto &row, auto number) {
                    apply(candidate, row, number);
                });
                pinned.reset();
            }
            ReplayProbe::publish(candidate);
        }
    } probe;
    auto paging = s::detail::replay_paging(fixture.folder, b::ByteCount::zero());
    Fixture::Stream::open(fixture.read_file(), owner(), {}, {}, {}, {}, false, paging)
        .effects([&](auto plan, const auto &) {
            auto file = fixture.read_file();
            file.faults().fail_always(f::IoFault::read, std::make_error_code(std::errc::io_error));
            try {
                plan.apply(probe);
                throw std::runtime_error("missing store input error");
            } catch (const f::IoError &) {
                file.heal();
            }
            require(probe.aborts == 1 && probe.publications == 0, "failed store plan published");
            plan.apply(probe);
        }, false);
    require(probe.deferred == (receipt ? 0u : 2u) && probe.effects == 1 && probe.publications == 1,
            "store dispatch bypassed receipt validation or failed retry");
}

void paged_order() {
    Fixture fixture;
    auto writer = fixture.writer();
    auto tx = writer.begin(attempt(215));
    const auto zero = core::ChangeNumber::before_first();
    tx.add(core::encode(core::Records::begin(owner().uuid(),
                                             core::Version::compose({owner().uuid(), zero}))));
    const auto set = core::Records::set({id(1), "name", core::Key::none()}, core::Value::null());
    std::vector<core::ReplayDecision> decisions;
    auto number = core::OperationNumber::first();
    for (const auto &row : {core::Records::create(id(1), id(8)), set,
                            core::Records::create(id(2), id(8)),
                            core::Records::set_store("name", core::Key::none(), core::Value::null()),
                            set}) {
        tx.add(core::encode(row));
        decisions.push_back({number, decisions.size() == 1 ? core::ReplayEffect::dropped
                                                           : core::ReplayEffect::effective});
        number = number.next();
    }
    const auto body = core::Commits::make(core::ChangeNumber::first(), zero, decisions,
                                          {id(2), id(1)});
    tx.commit(body.encoded());
    struct Check : ReplayProbe {
        std::vector<std::uint64_t> order;
        void apply(Candidate &, const core::Record &, std::optional<core::OperationNumber> n) {
            order.push_back(core::NumericCodec::to_external(n.value()));
        }
    } check;
    auto paging = s::detail::replay_paging(fixture.folder, b::ByteCount::bytes(17));
    Fixture::Stream::open(fixture.read_file(), owner(), {}, {}, {}, {}, false, paging)
        .effects([&](auto plan, const auto &) {
            plan.apply(check);
            plan.apply(check);
        }, false);
    require(check.order == std::vector<std::uint64_t>{3, 1, 4, 5, 3, 1, 4, 5},
            "paged replay changed creation rank or retained a dropped record");
}

void public_engine_plan_pairs_the_native_prior_mark() {
    Fixture fixture;
    auto writer = fixture.writer();
    Fixture::root(writer);
    Fixture::change(writer);
    auto stream = fixture.stream();
    std::optional<s::NativeChangeRecords> source;
    stream.for_each([&](s::NativeChangeRecords change, const auto &) {
        if (change.transaction == id(201)) {
            source = std::move(change);
        }
    });
    require(source.has_value(), "missing native change fixture");
    auto plan = gyldan::engine::validate_change(*source);
    auto altered = *source;
    altered.before.previous = attempt(999);
    ReplayProbe probe;
    bool mismatch = false;
    try {
        gyldan::engine::apply_change(probe, altered, plan);
    } catch (const b::Damaged &) {
        mismatch = true;
    }
    require(mismatch && probe.preparations == 0,
            "foreign opaque prior mark reached receiver prepare");
    source.reset();
    gyldan::engine::apply_change(probe, plan);
    require(probe.preparations == 1 && probe.effects == 1 && probe.publications == 1 &&
                probe.aborts == 0,
            "owning public plan did not apply once through the receiver protocol");
}

void decoding_refusals_and_limits() {
    {
        Fixture fixture(j::RecordEncoding::of(99));
        refused(s::Refusal::unsupported_format, [&] { static_cast<void>(fixture.stream()); });
    }
    {
        Fixture fixture;
        auto writer = fixture.writer();
        auto tx = writer.begin(attempt(210));
        tx.add(core::encode(core::Records::root(id(99), "wrong-owner")));
        tx.commit(core::encode(Fixture::lifecycle()));
        auto stream = fixture.stream();
        refused(s::Refusal::journal_mismatch,
                [&] { stream.for_each([](const auto &, const auto &) {}); });
    }
    {
        Fixture fixture;
        auto writer = fixture.writer();
        auto tx = writer.begin(attempt(211));
        tx.add(b::view_of("not-Core"));
        tx.commit(core::encode(Fixture::lifecycle()));
        auto stream = fixture.stream();
        refused(s::Refusal::journal_invalid,
                [&] { stream.for_each([](const auto &, const auto &) {}); });
    }
    {
        Fixture fixture;
        auto writer = fixture.writer();
        auto tx = writer.begin(attempt(214));
        tx.add(core::encode(core::Records::begin(
            owner().uuid(),
            core::Version::compose({owner().uuid(), core::ChangeNumber::before_first()}))));
        tx.add(
            core::encode(core::Records::set_store("same", core::Key::none(), core::Value::null())));
        tx.add(
            core::encode(core::Records::set_store("same", core::Key::none(), core::Value::null())));
        const auto body = core::Commits::make(
            core::ChangeNumber::first(), core::ChangeNumber::before_first(),
            {{core::OperationNumber::first(), core::ReplayEffect::effective},
             {core::OperationNumber::first().next(), core::ReplayEffect::effective}},
            {});
        tx.commit(body.encoded());
        auto stream = fixture.stream();
        refused(s::Refusal::journal_invalid,
                [&] { stream.for_each([](const auto &, const auto &) {}); });
        auto paging = s::detail::replay_paging(fixture.folder, b::ByteCount::zero());
        auto paged = Fixture::Stream::open(fixture.read_file(), owner(), {}, {}, {}, {}, false, paging);
        refused(s::Refusal::journal_invalid,
                [&] { paged.effects([](const auto &, const auto &) {}, false); });
    }
    {
        Fixture fixture;
        auto writer = fixture.writer();
        auto tx = writer.begin(attempt(212));
        tx.add(core::encode(core::Records::close(owner().uuid())));
        tx.commit(b::view_of("not-Core"));
        auto stream = fixture.stream();
        refused(s::Refusal::journal_invalid,
                [&] { stream.for_each([](const auto &, const auto &) {}); });
    }
    {
        Fixture fixture;
        auto writer = fixture.writer();
        Fixture::root(writer);
        auto limits = core::DecodeLimits{};
        limits.record_bytes = b::ByteCount::bytes(1);
        auto stream = Fixture::Stream::open(fixture.read_file(), owner(), {}, limits);
        refused(s::Refusal::journal_decode_limit,
                [&] { stream.for_each([](const auto &, const auto &) {}); });
    }
    {
        Fixture fixture;
        auto writer = fixture.writer();
        auto tx = writer.begin(attempt(213));
        tx.add(core::encode(core::Records::child(
            id(11), {{owner().uuid(), core::HandleMode::cow,
                      core::Version::compose({owner().uuid(), core::ChangeNumber::first()})}})));
        tx.commit(core::encode(Fixture::lifecycle()));
        auto stream = fixture.stream();
        refused(s::Refusal::journal_invalid,
                [&] { stream.for_each([](const auto &, const auto &) {}); });
    }
}

void streaming_is_read_only_and_io_is_not_absence() {
    Fixture fixture;
    auto writer = fixture.writer();
    Fixture::root(writer);
    auto file = fixture.folder.open(fixture.filename);
    const auto bytes = file.read(b::ByteOffset::zero(), file.length());
    const auto names = fixture.folder.entries();
    auto stream = fixture.stream();
    file.faults().fail_always(f::IoFault::append,
                              std::make_error_code(std::errc::permission_denied));
    file.faults().fail_always(f::IoFault::write_at,
                              std::make_error_code(std::errc::permission_denied));
    file.faults().fail_always(f::IoFault::sync_file,
                              std::make_error_code(std::errc::permission_denied));
    fixture.folder.fail_locks();
    require(stream.for_each([](const auto &, const auto &) {}).end == j::JournalEnd::clean,
            "read-only native replay failed");
    require(fixture.folder.entries() == names &&
                file.read(b::ByteOffset::zero(), file.length()) == bytes,
            "stream rewrote native input");
    file.faults().fail_always(f::IoFault::read, std::make_error_code(std::errc::io_error));
    bool io = false;
    try {
        stream.for_each([](const auto &, const auto &) {});
    } catch (const f::IoError &error) {
        io = error.fault() == f::IoFault::read;
    }
    file.heal();
    fixture.folder.heal();
    require(io, "stream translated I/O into missing changes");
}
} // namespace

int main() {
    try {
        native_positions_owning_documents_and_child_parent();
        fixed_eof_rescans_and_copied_location();
        indexed_effects_outlive_reader_and_retry_after_io_failure();
        indexed_effects_outlive_reader_and_retry_after_io_failure(b::ByteCount::zero());
        indexed_effects_outlive_reader_and_retry_after_io_failure(b::ByteCount::mebibytes(64));
        paged_order();
        deferred_store_dispatch(false);
        deferred_store_dispatch(true);
        public_engine_plan_pairs_the_native_prior_mark();
        decoding_refusals_and_limits();
        streaming_is_read_only_and_io_is_not_absence();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
