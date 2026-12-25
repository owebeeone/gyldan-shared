#pragma once
#include <gyldan/shared/structural_index.h>
#include <gyldan/shared/unit_files.h>
#include <gyldan/shared/native_replay.h>

namespace gyldan::shared::detail {
// The provider pins the catalog and supplies the full validated inventory.
// No side file or process-local outcome authorizes resolution.
template <files::Folder Folder, class Process = files::SystemProcess,
          class File = typename Folder::file>
class StructuralJournal {
    using AuthorityType = Authority<Folder, Process>;
    using Proof = typename AuthorityType::Proof;
    using Lease = typename AuthorityType::Lease;
    struct Reopen {
        StructuralJournal *owner;
        StructuralId unit;
        File operator()() const {
            return owner->open_file(unit);
        }
    };
    using Traits = journal::JournalTraits<File, Proof, Process, Reopen>;
    using Writer = journal::JournalWriter<Traits>;
    Folder folder_;
    Process process_;
    DatabaseId database_;
    StructuralId main_;
    std::map<StructuralId, catalog::KnownFile> inventory_;
    AuthorityType authority_;

    File open_file(StructuralId unit, files::FileAccess access = files::FileAccess::read_write) {
        const auto &known = inventory_.at(unit);
        auto file = folder_.open(known.name, {access});
        if (file.physical() != known.physical) {
            throw detail::StorageReplaced(known.header.unit, known.header.file);
        }
        const auto [common, header] = journal::inspect_header(file);
        if (common != known.header ||
            common.database != database_ || common.unit.uuid() != unit ||
            common.role != (unit == main_ ? catalog::FileRole::root_journal
                                          : catalog::FileRole::unit_journal) ||
            header != application_journal_header()) {
            throw DatabaseRefused(Refusal::journal_mismatch, UnitId::from_uuid(unit));
        }
        return File{std::move(file)};
    }

    Writer writer(StructuralId unit, const Proof &proof) {
        proof.check_exclusive();
        if (proof.database() != database_ || proof.unit() != UnitId::from_uuid(unit) ||
            proof.purpose() != AuthorityPurpose::unit_writer) {
            throw AuthorityRefused(AuthorityFault::wrong_purpose);
        }
        return Writer::open(open_file(unit), proof, process_, Reopen{this, unit});
    }

    struct Scan {
        StructuralIndex index;
        StructuralSet publications;
        bool closed = false;
    };

    Scan scan(StructuralId owner, StructuralIndex index, const Writer *protected_writer) {
        auto reader = journal::JournalReader<File>::open(open_file(owner, files::FileAccess::read_only));
        JournalPublication before{reader.beginning_position(), std::nullopt};
        StructuralSet publications;
        bool closed = false;
        const auto ended = reader.for_each_committed([&](const journal::CommittedTransaction &tx) {
            if (tx.records.empty()) {
                if (owner != main_) {
                    throw base::Damaged(base::Damage::inconsistent);
                }
                index.apply(tx.commit_body);
            } else {
                const auto change = decode_change(tx, UnitId::from_uuid(owner), before);
                const auto &record = change.records.front();
                const auto kind = record.wire().kind;
                if (closed) {
                    throw base::Damaged(base::Damage::inconsistent);
                }
                closed = kind == core::RecordKind::Close;
                if (kind == core::RecordKind::Child || kind == core::RecordKind::Merge) {
                    const auto intent = StructuralIntent::from(owner, tx.id.uuid(), record);
                    if (index.state(intent) == IntentState::aborted ||
                        !publications.insert(intent.attempt).second) {
                        throw base::Damaged(base::Damage::inconsistent);
                    }
                } else if (index.used(tx.id.uuid())) {
                    throw base::Damaged(base::Damage::inconsistent);
                }
            }
            before = {tx.end, tx.id};
        });
        if (ended.end == journal::JournalEnd::damaged ||
            (protected_writer && (ended.end != journal::JournalEnd::clean ||
                                   reader.protection() != journal::Protection::trusted ||
                                   before.before != protected_writer->position() ||
                                   before.previous != protected_writer->last_commit()))) {
            throw DatabaseRefused(Refusal::journal_invalid, UnitId::from_uuid(owner));
        }
        return {std::move(index), std::move(publications), closed};
    }

    Scan stabilize(StructuralId owner, const Proof &proof, StructuralIndex index = {}) {
        // Validate the readable tail before writer recovery can protect it.
        static_cast<void>(scan(owner, index, nullptr));
        auto current = writer(owner, proof);
        current.prepare();
        // A previous process may have died during checkpoint sync.
        open_file(owner).sync();
        return scan(owner, std::move(index), &current);
    }

    void control(const Proof &proof, const StructuralIntent &intent, IntentState state) {
        auto main = writer(main_, proof);
        auto tx = main.begin(journal::TransactionId::from_uuid(files::SystemUuidSource{}.next()));
        tx.commit(StructuralIndex::encode(intent, state));
    }

    auto gates(const StructuralIntent &intent) {
        std::vector<Lease> result;
        for (const auto id : intent.dependencies) {
            result.push_back(authority_.admission(database_, UnitId::from_uuid(id)));
        }
        return result;
    }

    auto writers(StructuralId publisher) {
        const std::array units{UnitId::from_uuid(main_), UnitId::from_uuid(publisher)};
        return authority_.units_ordered(database_, units);
    }

  public:
    StructuralJournal(Folder folder, DatabaseId database, StructuralId root,
                      std::map<StructuralId, catalog::KnownFile> inventory, Process process = {})
        : folder_(std::move(folder)), process_(std::move(process)), database_(database),
          main_(root), inventory_(std::move(inventory)), authority_(folder_, process_) {}

    // Acquired before Engine takes any writer. The exact attempt and
    // canonical header become available later, under the publisher's proof.
    struct Reservation {
        Lease structural;
        std::vector<Lease> gates;
        StructuralSet dependencies;
    };

    Reservation reserve(const StructuralSet &dependencies) {
        auto structural = authority_.structural(database_);
        std::vector<Lease> held;
        for (const auto id : dependencies) {
            held.push_back(authority_.admission(database_, UnitId::from_uuid(id)));
        }
        return {std::move(structural), std::move(held), dependencies};
    }

    // A birth or merge can already exclude Main as a live ancestor. Its caller
    // supplies that proof. A second native lock would refuse its own operation.
    template <class Check>
    void register_locked(const Reservation &reservation, const StructuralIntent &intent,
                         const Proof &publisher, Check check_active,
                         const std::optional<Proof> &held_main = {}) {
        const auto structural = reservation.structural.proof();
        structural.check_exclusive();
        if (structural.database() != database_ ||
            structural.purpose() != AuthorityPurpose::structural ||
            reservation.dependencies != intent.dependencies ||
            reservation.gates.size() != intent.dependencies.size()) {
            throw DatabaseRefused(Refusal::busy, UnitId::from_uuid(intent.publisher));
        }
        auto at = reservation.gates.begin();
        for (const auto id : intent.dependencies) {
            const auto proof = (at++)->proof();
            proof.check_exclusive();
            if (proof.unit() != UnitId::from_uuid(id) || proof.database() != database_ ||
                proof.purpose() != AuthorityPurpose::admission_gate) {
                throw AuthorityRefused(AuthorityFault::wrong_purpose);
            }
            check_active(id);
        }
        std::optional<Lease> root;
        if (intent.publisher != main_ && !held_main) {
            root.emplace(authority_.unit(database_, UnitId::from_uuid(main_)));
        }
        const auto &proof = intent.publisher == main_ ? publisher
                            : held_main               ? *held_main
                                                      : root->held_lock();
        auto main = stabilize(main_, proof);
        if (std::ranges::any_of(intent.dependencies, [&](auto id) {
                return main.index.retiring().contains(id);
            })) {
            throw DatabaseRefused(Refusal::handle_deleted, UnitId::from_uuid(intent.publisher));
        }
        if (main.index.used(intent.attempt)) {
            throw base::Damaged(base::Damage::inconsistent);
        }
        if (intent.publisher != main_) {
            stabilize(intent.publisher, publisher, main.index);
        }
        control(proof, intent, IntentState::pending);
    }

    enum class Evidence { readable, checkpointed };

    StructuralIndex inspect(Evidence evidence = Evidence::readable) {
        // A published read need not decode a later, unpublished model tail.
        auto reader = journal::JournalReader<File>::open(open_file(main_, files::FileAccess::read_only));
        StructuralIndex index;
        JournalPublication previous{reader.beginning_position(), std::nullopt};
        auto latest = previous;
        const auto end = reader.for_each_committed([&](const journal::CommittedTransaction &tx) {
            if (tx.records.empty()) {
                index.apply(tx.commit_body);
            }
            if (evidence == Evidence::checkpointed) {
                previous = latest;
                latest = {tx.end, tx.id};
            }
        }, journal::OutcomeRetention::discard);
        if (end.end == journal::JournalEnd::damaged) {
            throw journal::JournalDamaged(end.found, end.good_end);
        }
        // Journal writes a checkpoint only after the commit data sync.
        // An unprotected suffix can fence access, but cannot justify permanent
        // local eviction. On a racing append defer eviction until a later poll.
        // This read-only proof never authorizes a namespace mutation.
        if (evidence == Evidence::checkpointed && !index.retiring().empty() &&
            (!latest.previous || !reader.latest_commit_follows(
                previous.before, previous.previous, *latest.previous, latest.before))) {
            throw DatabaseRefused(Refusal::not_trusted, UnitId::from_uuid(main_));
        }
        return index;
    }

    // Both close and retirement take structural authority before Main's
    // writer. The closer retains this lease until publication or rollback.
    Lease reserve_close() {
        auto held = authority_.structural(database_);
        if (!inspect().retiring().empty()) {
            throw DatabaseRefused(Refusal::busy, UnitId::from_uuid(main_));
        }
        return held;
    }

    StructuralId retire(StructuralId target) {
        const auto unit = UnitId::from_uuid(target);
        if (target == main_) {
            throw DatabaseRefused(Refusal::lineage_mismatch, unit);
        }
        auto structural = authority_.structural(database_);
        auto gate = authority_.admission(database_, unit);
        auto lease = authority_.unit(database_, UnitId::from_uuid(main_));
        auto main = stabilize(main_, lease.held_lock());
        const auto &markers = main.index.retiring();
        if (const auto found = markers.find(target); found != markers.end()) {
            return found->second;
        }
        if (main.closed) {
            throw core::StateError(core::StateFault::closed_handle);
        }
        if (!main.index.pending().empty() || main.index.blocks(target)) {
            throw DatabaseRefused(Refusal::busy, unit);
        }
        const auto birth = main.index.birth(target);
        if (!birth) {
            throw core::KeyError(core::KeyFault::unknown_instance);
        }
        // Validate every publisher, including journals absent from the
        // Engine cache. No new dependency can register during this scan.
        auto selected = Discovery(folder_).select(DatabaseSelector::by_id(database_));
        const auto root = selected.root_journal();
        if (root.physical != inventory_.at(main_).physical ||
            root.header != inventory_.at(main_).header) {
            throw DatabaseRefused(Refusal::files_replaced, root.header.unit);
        }
        const auto journal = selected.journal_chain(unit).front().journal;
        const auto header = core::Record::decode(birth->header);
        std::vector<UnitId> parents;
        for (const auto &link : header.wire().child->links) {
            parents.push_back(UnitId::from_uuid(core::RecordFields::uuid(link.parent)));
        }
        if (journal.header.parents != parents) {
            throw DatabaseRefused(Refusal::lineage_mismatch, unit);
        }
        for (const auto &item : selected.database().files()) {
            if (item.header.role != catalog::FileRole::unit_journal) {
                continue;
            }
            const auto owner = item.header.unit;
            if (selected.journals(owner).size() != 1) {
                throw DatabaseRefused(Refusal::role_conflict, owner);
            }
            inventory_.insert_or_assign(owner.uuid(), item);
            const auto other = scan(owner.uuid(), main.index, nullptr);
            main.publications.insert(other.publications.begin(), other.publications.end());
        }
        main.index.verify_publications(main.publications);
        const auto operation = files::SystemUuidSource{}.next();
        auto current = writer(main_, lease.held_lock());
        auto tx = current.begin(journal::TransactionId::from_uuid(files::SystemUuidSource{}.next()));
        try {
            tx.commit(StructuralIndex::retirement(target, operation));
        } catch (...) {
            std::throw_with_nested(RetirementUncertain(unit, operation));
        }
        return operation;
    }

    StructuralIndex load() {
        auto structural = authority_.structural(database_);
        auto lease = authority_.unit(database_, UnitId::from_uuid(main_));
        return stabilize(main_, lease.held_lock()).index;
    }

    IntentState resolve(const StructuralIntent &intent) {
        auto structural = authority_.structural(database_);
        auto held = gates(intent);
        auto leases = writers(intent.publisher);
        const auto root = leases.for_unit(UnitId::from_uuid(main_));
        auto main = stabilize(main_, root);
        const auto status = main.index.state(intent);
        if (status != IntentState::pending) {
            return status;
        }
        const auto found = intent.publisher == main_ ? main.publications.contains(intent.attempt)
            : stabilize(intent.publisher, leases.for_unit(UnitId::from_uuid(intent.publisher)),
                        main.index).publications.contains(intent.attempt);
        // The publisher remains excluded until this decision is durable.
        // The committed resolution itself retains the complete dependency.
        const auto outcome = found ? IntentState::committed : IntentState::aborted;
        control(root, intent, outcome);
        return outcome;
    }

    template <class Check, class Prepare, class Observe>
    void publish(StructuralId publisher, StructuralId attempt,
                 std::span<const core::Record> records, const core::CommitBody &body,
                 Check check_active, Prepare prepare, Observe observe) {
        if (records.empty()) {
            throw base::Damaged(base::Damage::missing);
        }
        const auto intent = StructuralIntent::from(publisher, attempt, records.front());
        {
            auto publisher_lease = [&] {
                auto reservation = reserve(intent.dependencies);
                auto publisher_lock = authority_.unit(database_, UnitId::from_uuid(publisher));
                register_locked(reservation, intent, publisher_lock.held_lock(), check_active);
                return publisher_lock;
            }();
            observe(IntentPoint::registered);
            prepare();
            observe(IntentPoint::prepared);
            auto current = writer(publisher, publisher_lease.held_lock());
            NativeChangeRecords change{publisher, attempt,
                                        {current.position(), current.last_commit()},
                                        {records.begin(), records.end()}, body};
            static_cast<void>(engine::validate_change(change));
            if (StructuralIntent::from(publisher, attempt, change.records.front()) != intent) {
                throw base::Damaged(base::Damage::inconsistent);
            }
            auto tx = current.begin(journal::TransactionId::from_uuid(attempt));
            for (const auto &record : change.records) {
                tx.add(record.encoded());
            }
            tx.commit(body.encoded());
            observe(IntentPoint::protected_commit);
        }
        if (resolve(intent) != IntentState::committed) {
            throw base::Damaged(base::Damage::inconsistent);
        }
        observe(IntentPoint::resolved);
    }
};
} // namespace gyldan::shared::detail
