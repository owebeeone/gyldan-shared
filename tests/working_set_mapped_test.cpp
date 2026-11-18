#include <filesystem>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <vector>
#include <gyldan/files/memory.h>
#include <gyldan/journal/journal.h>
#include <gyldan/shared/working_set_mapped.h>

namespace {
namespace s = gyldan::shared;
namespace m = gyldan::mapped;
namespace g = gyldan::generations;
namespace f = gyldan::files;
namespace c = gyldan::catalog;
namespace j = gyldan::journal;
namespace b = gyldan::base;

void require(bool value, const char *message) {
    if (!value) {
        throw std::runtime_error(message);
    }
}

b::Uuid uuid(unsigned value) {
    b::Uuid::Bytes bytes{};
    bytes.back() = static_cast<std::uint8_t>(value);
    return b::Uuid::from_bytes(bytes);
}

auto database() {
    return c::DatabaseId::from_uuid(uuid(1));
}

auto unit() {
    return c::UnitId::from_uuid(uuid(1));
}

auto file(unsigned value) {
    return c::FileId::from_uuid(uuid(value));
}

auto boot() {
    return f::BootIdentity::from_bytes(b::view_of("boot-current"));
}

c::CommonHeader common(unsigned root, unsigned set) {
    return {c::FileKind::root(),
            {c::MajorVersion::of(2), c::MinorVersion::of(0)},
            c::CommonVersion::current(),
            database(),
            file(root),
            unit(),
            c::FileRole::unit_root,
            c::Coordinates::root(c::WorkingSetId::from_uuid(uuid(set))),
            {},
            {}};
}

auto head() {
    return m::RootHead{m::HeadSequence::first(),
                       g::PublicationAddress::from_bytes({}),
                       g::GenerationNumber::first(),
                       {}};
}

m::RootSnapshot initial() {
    m::RootLineage lineage;
    lineage.phase = m::RootPhase::active;
    lineage.intent = head();
    return {common(10, 40),       lineage, head(),         m::Availability::ready,
            m::Standing::current, boot(),  m::Tier::of(1), m::SegmentSize::smallest()};
}

m::RootSnapshot candidate(const m::RootSnapshot &old) {
    m::RootLineage lineage;
    lineage.incarnation = old.lineage().incarnation.next();
    lineage.predecessor = old.identity();
    lineage.intent = head();
    return {common(11, 41),       lineage, head(),         m::Availability::rebuilding,
            m::Standing::current, boot(),  m::Tier::of(1), m::SegmentSize::smallest()};
}

m::RootSnapshot replaced(const m::RootSnapshot &old, const m::RootSnapshot &next) {
    auto lineage = old.lineage();
    lineage.phase = m::RootPhase::replaced;
    lineage.successor =
        m::SuccessorEvidence{next.identity(), next.lineage().incarnation, *next.lineage().intent};
    return {old.common(),          lineage, old.head(), m::Availability::rebuilding,
            m::Standing::replaced, boot(),  old.tier(), old.capacity()};
}

auto decide(std::vector<s::NativeWorkingSetObservation> observations) {
    return s::select_working_set(std::span<const s::NativeWorkingSetObservation>(observations),
                                 database(), unit());
}

template <class Call> void refused(s::Refusal expected, Call &&call) {
    try {
        call();
    } catch (const s::DatabaseRefused &failure) {
        require(failure.reason() == expected, "wrong mapped bridge refusal");
        return;
    }
    throw std::runtime_error("expected mapped bridge refusal");
}

void opaque_conversion_and_durable_activation_evidence() {
    const auto old = initial();
    const auto next = candidate(old);
    const auto retired = replaced(old, next);
    const auto first = s::observation(old, s::WorkingMembers::complete, boot());
    require(first.root == old.identity().file && first.set == old.identity().set,
            "bridge confused the root FileId with the WorkingSetId");
    require(first.head == old.head() && first.incarnation == old.lineage().incarnation,
            "bridge replaced an opaque owner head or typed incarnation");
    require(decide({first}).action == s::WorkingAction::use_current,
            "initial active root was not selectable");
    const auto unproven = decide({s::observation(retired, s::WorkingMembers::complete, boot()),
                                  s::observation(next, s::WorkingMembers::complete, boot())});
    require(unproven.action == s::WorkingAction::rebuild,
            "readable intent invented durable activation evidence");
    const auto proven = decide({s::observation(retired, s::WorkingMembers::complete, boot(),
                                               s::MappedEvidence::validated_durable),
                                s::observation(next, s::WorkingMembers::complete, boot(),
                                               s::MappedEvidence::validated_durable)});
    require(proven.action == s::WorkingAction::resume_activation &&
                proven.root == next.identity().file,
            "exact durable native candidate did not resume");
    auto final_lineage = next.lineage();
    final_lineage.phase = m::RootPhase::active;
    const m::RootSnapshot durably_prepared{
        next.common(),        final_lineage, next.head(), m::Availability::rebuilding,
        m::Standing::current, boot(),        next.tier(), next.capacity()};
    require(decide({s::observation(retired, s::WorkingMembers::complete, boot(),
                                   s::MappedEvidence::validated_durable),
                    s::observation(durably_prepared, s::WorkingMembers::complete, boot(),
                                   s::MappedEvidence::validated_durable)})
                    .action == s::WorkingAction::resume_activation,
            "durable active-lineage candidate became visible before ready");
    auto lineage = next.lineage();
    lineage.phase = m::RootPhase::active;
    auto moved_head = next.head();
    moved_head.sequence = moved_head.sequence.next();
    moved_head.generation = moved_head.generation.next();
    const m::RootSnapshot active{next.common(),        lineage, moved_head,  m::Availability::ready,
                                 m::Standing::current, boot(),  next.tier(), next.capacity()};
    const auto converted = s::observation(active, s::WorkingMembers::complete, boot(),
                                          s::MappedEvidence::validated_durable);
    require(converted.final->head == *next.lineage().intent && converted.head == moved_head,
            "ordinary publication changed the activation intent");
    require(decide({converted}).action == s::WorkingAction::use_current,
            "cleaned native predecessor made a validated active root unusable");
    require(s::observation(old, s::WorkingMembers::complete, f::BootIdentity::none()).trust ==
                m::Trust::not_trusted,
            "unknown boot identity granted trust");
    auto wrong_parent = next.lineage();
    wrong_parent.predecessor->set = c::WorkingSetId::from_uuid(uuid(99));
    const m::RootSnapshot wrong{next.common(),   wrong_parent, next.head(), next.availability(),
                                next.standing(), boot(),       next.tier(), next.capacity()};
    const std::vector snapshots{old, wrong};
    refused(s::Refusal::lineage_mismatch,
            [&] { s::validate_mapped_lineage(snapshots, database(), unit()); });
}

struct JournalFixture {
    using Folder = f::MemoryFolder;
    using Lock = Folder::lock;
    using Traits = j::JournalTraits<Folder::file, Lock, f::FixedProcess, j::FileReopener<Folder>>;
    f::MemoryFolders folders;
    Folder folder = folders.make(f::FolderPath::from_native("mapped-bridge"));
    f::FixedProcess process = f::FixedProcess::identified_by(uuid(90));
    Lock lock{typename Lock::name_type{folder, f::FileName::from_native("writer.lock")}};
    f::FileName name = f::FileName::from_native("bridge.jrnl");
    std::unique_ptr<j::JournalWriter<Traits>> writer;

    JournalFixture() {
        c::Catalog<c::CatalogTraits<Folder>> catalog(folder, s::discovery_kind_readers());
        const c::CommonHeader header{c::FileKind::journal(),
                                     {c::MajorVersion::of(1), c::MinorVersion::of(0)},
                                     c::CommonVersion::current(),
                                     database(),
                                     file(2),
                                     unit(),
                                     c::FileRole::root_journal,
                                     c::Coordinates::none(),
                                     {},
                                     {}};
        const c::NamingContext naming{c::DatabaseStem::from_text("bridge"),
                                      {database(), unit(), {}}};
        const auto made = j::create_journal(catalog, naming, header);
        name = made.name;
        writer = std::make_unique<j::JournalWriter<Traits>>(j::JournalWriter<Traits>::open(
            folder.open(name), lock, process, j::FileReopener<Folder>{&folder, name}));
    }

    auto commit(unsigned number = 20) {
        const auto previous = writer->last_commit();
        const auto before = writer->position();
        const auto id = j::TransactionId::from_uuid(uuid(number));
        auto tx = writer->begin(id);
        tx.add(b::view_of("record"));
        tx.commit(b::view_of("commit"));
        return s::RecoveryAnchor{before, previous, id};
    }
};

struct JournalSource {
    JournalFixture &fixture;
    unsigned boundaries = 0;
    unsigned tails = 0;

    void verify_boundary(const j::JournalPosition &position,
                         std::optional<j::TransactionId> previous) {
        ++boundaries;
        const auto reader = j::JournalReader<JournalFixture::Folder::file>::open(
            fixture.folder.open(fixture.name, {f::FileAccess::read_only}));
        reader.verify_position(position, previous);
    }

    auto latest_transaction() {
        ++tails;
        return fixture.writer->last_commit();
    }

    bool latest_commit_follows(const j::JournalPosition &before,
                               std::optional<j::TransactionId> previous, j::TransactionId own) {
        ++boundaries;
        const auto reader = j::JournalReader<JournalFixture::Folder::file>::open(
            fixture.folder.open(fixture.name, {f::FileAccess::read_only}));
        return reader.latest_commit_follows(before, previous, own, fixture.writer->position());
    }
};

void journal_fast_path_validates_mapped_checkpoint_and_adjacency() {
    JournalFixture fixture;
    const auto anchor = fixture.commit();
    require(s::recovery_anchor(s::mapped_replay_anchor(anchor)) == anchor,
            "public native anchor conversion did not round trip");
    const auto old = initial();
    auto native_head = old.head();
    native_head.anchor = s::mapped_replay_anchor(anchor);
    auto lineage = old.lineage();
    lineage.intent = native_head;
    const m::RootSnapshot snapshot{old.common(),   lineage, native_head, old.availability(),
                                   old.standing(), boot(),  old.tier(),  old.capacity()};
    const auto generation = b::NumberAccess::make<gyldan::store::TransactionNumber>(1);
    JournalSource source{fixture};
    require(s::mapped_journal_state(source, snapshot, generation, anchor) ==
                s::MappedJournalState::current,
            "equal native checkpoint did not use the journal fast path");
    require(source.boundaries == 1 && source.tails == 1,
            "fast path skipped Journal's prior-position proof");
    refused(s::Refusal::not_trusted, [&] {
        static_cast<void>(s::mapped_journal_state(
            source, snapshot, b::NumberAccess::make<gyldan::store::TransactionNumber>(2), anchor));
    });
    require(source.boundaries == 1 && source.tails == 1,
            "generation mismatch was checked after journal-tail trust");
    auto wrong = anchor;
    wrong.own = j::TransactionId::from_uuid(uuid(21));
    refused(s::Refusal::journal_mismatch, [&] {
        static_cast<void>(s::mapped_journal_state(source, snapshot, generation, wrong));
    });
    require(source.boundaries == 1 && source.tails == 1,
            "wrong represented attempt reached journal fast path");

    const auto intervening = fixture.commit(21);
    const auto latest = fixture.commit(22);
    auto skipped = intervening;
    skipped.own = latest.own;
    native_head.anchor = s::mapped_replay_anchor(skipped);
    lineage.intent = native_head;
    const m::RootSnapshot mismatched{old.common(),   lineage, native_head, old.availability(),
                                     old.standing(), boot(),  old.tier(),  old.capacity()};
    bool rejected = false;
    try {
        static_cast<void>(s::mapped_journal_state(source, mismatched, generation, skipped));
    } catch (const s::RecoveryRefused &error) {
        rejected = error.fault() == s::RecoveryFault::journal_mismatch &&
                   error.position() == skipped.before;
    }
    require(rejected, "matching Mapped anchor and tail hid an intervening commit");
}

void catalog_selection_assembles_only_chosen_ready_unit() {
    struct DiskFixture {
        using Space = m::SegmentFiles<
            m::MappedTraits<f::DiskFolders::folder, f::Mapping, f::Reservation, f::FixedBoot>>;
        std::filesystem::path path =
            std::filesystem::temp_directory_path() /
            ("shared-mapped-bridge-" + f::SystemUuidSource{}.next().text());
        f::DiskFolders folders;
        f::DiskFolders::folder folder = [&] {
            std::filesystem::create_directories(path);
            return folders.open(f::FolderPath::from_native(path));
        }();
        std::optional<Space> space;

        ~DiskFixture() {
            space.reset();
            try {
                for (const auto &name : folder.entries()) {
                    folder.remove(name);
                }
                std::filesystem::remove_all(path);
            } catch (...) { /* Preserve the test result. */
            }
        }
    } fixture;

    c::Catalog<c::CatalogTraits<f::DiskFolders::folder>> catalog(fixture.folder,
                                                                 s::discovery_kind_readers());
    const c::NamingContext naming{c::DatabaseStem::from_text("bridge"), {database(), unit(), {}}};
    const c::CommonHeader journal_header{c::FileKind::journal(),
                                         {c::MajorVersion::of(1), c::MinorVersion::of(0)},
                                         c::CommonVersion::current(),
                                         database(),
                                         file(2),
                                         unit(),
                                         c::FileRole::root_journal,
                                         c::Coordinates::none(),
                                         {},
                                         {}};
    j::create_journal(catalog, naming, journal_header);
    const m::UnitSpec spec{naming, c::WorkingSetId::from_uuid(uuid(40)), m::Tier::of(1),
                           m::SegmentSize::smallest()};
    fixture.space.emplace(
        DiskFixture::Space::create_unit(fixture.folder, spec, f::FixedBoot(boot())));
    fixture.space->record_boot();
    const auto snapshot = fixture.space->snapshot();
    s::Discovery discovery(fixture.folder);
    const auto selection = discovery.select();
    const auto root_info = selection.database().find(snapshot.identity().file);
    require(root_info.has_value(), "native root was absent from fresh Catalog inventory");
    auto opened_root = fixture.folder.open(root_info->name, {f::FileAccess::read_only});
    const auto inspected = m::inspect_root(opened_root, *root_info);
    require(inspected.identity() == snapshot.identity() && inspected.head() == snapshot.head(),
            "public native root inspection changed identity or publication head");
    const auto chosen = decide({s::observation(snapshot, s::WorkingMembers::complete, boot())});
    const auto admitted = s::assemble_unit_admission(selection, snapshot, chosen, boot());
    require(admitted.spec.set == snapshot.identity().set &&
                admitted.spec.naming.handle.unit == unit(),
            "admission changed the working-set or unit identity");
    require(admitted.journal.header.file == file(2) &&
                admitted.journal.header.file != snapshot.identity().file,
            "admission confused root and journal files");
    auto wrong = chosen;
    wrong.set = c::WorkingSetId::from_uuid(uuid(99));
    refused(s::Refusal::not_trusted, [&] {
        static_cast<void>(s::assemble_unit_admission(selection, snapshot, wrong, boot()));
    });
    // Exercise the provider's actual durable-intent layout. Its candidate
    // lineage is already active on disk while ready remains unreleased.
    fixture.space->mark_rebuilding();
    auto candidate_spec = spec;
    candidate_spec.set = c::WorkingSetId::from_uuid(uuid(41));
    candidate_spec.initial_availability = m::Availability::rebuilding;
    candidate_spec.incarnation = snapshot.lineage().incarnation.next();
    candidate_spec.predecessor = snapshot.identity();
    auto replacement =
        DiskFixture::Space::create_unit(fixture.folder, candidate_spec, f::FixedBoot(boot()));
    replacement.record_boot();
    auto activation = replacement.prepare_activation(replacement.snapshot().head());
    replacement.make_candidate_durable(activation);
    const auto pending = replacement.snapshot();
    require(pending.lineage().phase == m::RootPhase::active &&
                pending.availability() == m::Availability::rebuilding,
            "native durable candidate did not retain unavailable active-lineage state");
    require(decide({s::observation(fixture.space->snapshot(), s::WorkingMembers::complete, boot(),
                                   s::MappedEvidence::validated_durable),
                    s::observation(pending, s::WorkingMembers::complete, boot(),
                                   s::MappedEvidence::validated_durable)})
                    .action == s::WorkingAction::rebuild,
            "native candidate became current before predecessor replacement");
    fixture.space->mark_replaced_durable(activation);
    const auto superseded = fixture.space->snapshot();
    const auto prepared_choice =
        decide({s::observation(superseded, s::WorkingMembers::complete, boot(),
                               s::MappedEvidence::validated_durable),
                s::observation(pending, s::WorkingMembers::complete, boot(),
                               s::MappedEvidence::validated_durable)});
    require(prepared_choice.action == s::WorkingAction::resume_activation &&
                prepared_choice.root == pending.identity().file,
            "native durable predecessor evidence did not authorize candidate resumption");
    const auto refreshed = discovery.select();
    const auto pending_file = refreshed.database().find(pending.identity().file);
    require(pending_file.has_value(), "candidate root absent from fresh inventory");
    auto cold_file = fixture.folder.open(pending_file->name, {f::FileAccess::read_only});
    const auto cold_pending = m::inspect_root(cold_file, *pending_file);
    require(cold_pending.head() == pending.head() &&
                cold_pending.lineage().intent == pending.lineage().intent &&
                cold_pending.availability() == m::Availability::rebuilding,
            "cold public inspection lost final intent or exposed candidate readiness");
    require(replacement.activate(std::move(activation)) == DiskFixture::Space::Activation::ready,
            "native final activation refused valid predecessor authorization");
    const auto active = replacement.snapshot();
    const auto final_choice = decide({s::observation(superseded, s::WorkingMembers::complete,
                                                     boot(), s::MappedEvidence::validated_durable),
                                      s::observation(active, s::WorkingMembers::complete, boot(),
                                                     s::MappedEvidence::validated_durable)});
    require(final_choice.action == s::WorkingAction::use_current &&
                final_choice.root == active.identity().file,
            "native activated replacement was not selected");
    refused(s::Refusal::not_trusted, [&] {
        static_cast<void>(
            s::assemble_unit_admission(selection, snapshot, chosen, f::BootIdentity::none()));
    });
    wrong = chosen;
    wrong.action = s::WorkingAction::resume_activation;
    refused(s::Refusal::not_trusted, [&] {
        static_cast<void>(s::assemble_unit_admission(selection, snapshot, wrong, boot()));
    });
}
} // namespace

void physical_retirement_preserves_logical_selection() {
    g::GenerationStore<> base(g::SegmentSize::smallest());
    auto transaction = base.begin();
    const auto checkpoint = base.publish(std::move(transaction)).snapshot().checkpoint();
    const m::RootHead published{
        m::HeadSequence::first(), checkpoint.address(), checkpoint.generation(), {}};
    m::RootLineage lineage;
    lineage.phase = m::RootPhase::active;
    lineage.intent = published;
    const m::PhysicalRecoveryRecord marker{m::PhysicalRecoveryRevision::first(),
                                           m::PhysicalRecoveryPhase::retiring,
                                           uuid(80),
                                           file(81),
                                           checkpoint,
                                           published};
    const m::RootSnapshot retired{common(10, 40),
                                  lineage,
                                  published,
                                  m::Availability::rebuilding,
                                  m::Standing::replaced,
                                  boot(),
                                  m::Tier::of(1),
                                  m::SegmentSize::smallest(),
                                  marker};
    const auto observed = s::observation(retired, s::WorkingMembers::complete, boot(),
                                         s::MappedEvidence::validated_durable);
    const auto decision = decide({observed});
    require(observed.phase == s::WorkingPhase::active && !observed.successor &&
                !observed.predecessor && decision.action == s::WorkingAction::rebuild &&
                decision.root == retired.identity().file && decision.set == retired.identity().set,
            "physical retirement invented another logical working set");
    refused(s::Refusal::rebuilding, [&] {
        const std::array observations{observed};
        static_cast<void>(
            s::select_working_set(std::span<const s::NativeWorkingSetObservation>(observations),
                                  database(), unit(), s::Access::read_only));
    });
    const m::RootSnapshot unsupported{
        retired.common(),      lineage, published,      m::Availability::rebuilding,
        m::Standing::replaced, boot(),  retired.tier(), retired.capacity()};
    refused(s::Refusal::lineage_mismatch, [&] {
        static_cast<void>(s::observation(unsupported, s::WorkingMembers::complete, boot()));
    });
}

int main() {
    try {
        opaque_conversion_and_durable_activation_evidence();
        journal_fast_path_validates_mapped_checkpoint_and_adjacency();
        catalog_selection_assembles_only_chosen_ready_unit();
        physical_retirement_preserves_logical_selection();
    } catch (const std::exception &failure) {
        std::cerr << failure.what() << '\n';
        return 1;
    }
}
