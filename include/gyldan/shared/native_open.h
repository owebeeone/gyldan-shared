// Native lifecycle orchestration. Engine owns every logical operation; Journal
// and Mapped own framing, persistent heads, readiness and replacement bytes.
#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
#include <gyldan/shared/engine_recovery.h>
#include <gyldan/shared/native_replay_plan.h>
#include <gyldan/shared/replay_source.h>
#include <gyldan/shared/seal_executor.h>
#include <gyldan/shared/unit_catalog.h>
#include <gyldan/shared/working_set_binding.h>
#include <gyldan/mapped/physical_recovery.h>

namespace gyldan::shared {

template <class MappedTraits = mapped::MappedTraits<>, files::ProcessSource Process = SystemProcess,
          Watch Observer = NoWatch, class WorkingBinding = NativeWorkingSetBinding<MappedTraits>>
class NativeOpen {
  public:
    using Factory = NativeFactory<MappedTraits, Process, Observer, WorkingBinding>;
    using Folder = typename Factory::Folder;
    using File = typename Folder::file;
    using Space = typename Factory::Space;
    using Proof = typename Factory::Proof;
    using AuthorityType = typename Factory::AuthorityType;
    using Lease = typename Factory::Lease;
    using Engine = engine::BasicDatabase<Factory>;
    using Storage = typename Factory::Storage;
    using Control = typename Factory::Control;
    using Receiver = EngineRecoveryReceiver<Factory>;
    using RawReceiver = typename Engine::template BasicReplayReceiver<NativeMarkEncoding>;
    using Boot = typename MappedTraits::boot;
    using Uuids = typename MappedTraits::uuids;

    struct Context {
        Folder folder;
        DatabaseId database;
        DatabaseStem stem;
        UnitId root;
        std::shared_ptr<const Process> process;
        Boot boot;
        Uuids uuids;
        Access access = Access::read_write;
        Options options{};
        Observer observer{};
        std::shared_ptr<Control> control{};
    };

    class Resources {
        friend class NativeOpen;
        std::mutex mutex_;
        std::optional<Lease> open_;
        std::optional<Lease> format_reader_;
        std::shared_ptr<const Process> process_;
        files::ProcessIdentity born_;
        std::shared_ptr<void> controller_;
        std::function<std::vector<SealingFailure>()> sealing_;
        std::function<void()> discard_writer_;

        explicit Resources(std::shared_ptr<const Process> process)
            : process_(std::move(process)), born_(process_->current()) {}

      public:
        ~Resources() {
            try {
                if (process_->current() == born_ && discard_writer_) {
                    discard_writer_();
                }
            } catch (...) { /* Closing cannot fail while dropping the idle writer. */ }
        }

        std::vector<SealingFailure> sealing_failures() const {
            if (process_->current() != born_) {
                throw core::StateError(core::StateFault::forked_session);
            }
            return sealing_ ? sealing_() : std::vector<SealingFailure>{};
        }

        void retire() noexcept {
            try {
                if (process_->current() != born_) {
                    return;
                }
                std::lock_guard held(mutex_);
                open_.reset();
            } catch (...) { /* Unknown process identity cannot authorize cleanup. */
            }
        }
    };

    struct Result {
        Factory factory;
        Engine engine;
        Opened opened;
        std::shared_ptr<Resources> resources;
    };

  private:
    enum class JournalRescan { available, performed };

    struct ObservedJournalReopen {
        Folder &folder;
        const catalog::KnownFile &journal;
        JournalRescan *rescan;

        File checked_open(files::FileAccess access) const {
            auto file = folder.open(journal.name, {access});
            if (file.physical() != journal.physical) {
                throw detail::StorageReplaced(journal.header.unit, journal.header.file);
            }
            return file;
        }

        File open(files::FileAccess access) const {
            try {
                return checked_open(access);
            } catch (const files::NotFound &) {
                if (!rescan) {
                    throw;
                }
            }
            if (*rescan == JournalRescan::available) {
                *rescan = JournalRescan::performed;
                const auto fresh = Discovery(folder).scan();
                if (const auto *database = fresh.database(journal.header.database)) {
                    for (const auto &seen : database->journals(journal.header.unit)) {
                        if (seen.header.file == journal.header.file &&
                            seen.physical != journal.physical) {
                            throw detail::StorageReplaced(journal.header.unit, journal.header.file);
                        }
                    }
                }
                // Retry the same observed name and identity. The fresh inventory
                // can expose a replacement but cannot select one for this open.
                try {
                    return checked_open(access);
                } catch (const files::NotFound &) {
                }
            }
            throw DatabaseRefused(Refusal::journal_missing, journal.header.unit,
                                  journal.header.file);
        }

        File operator()() const {
            return open(files::FileAccess::read_write);
        }
    };

    using NativeTraits = journal::JournalTraits<File, Proof, Process, ObservedJournalReopen>;
    using Adapter = JournalAdapter<NativeTraits, SessionJournalSink<Control>>;

    struct CandidateSet {
        UnitAdmission admission;
        Space space;
        std::optional<Space> predecessor;
        std::optional<typename Space::ActivationToken> activation;
        std::vector<catalog::KnownFile> orphans;
    };

    struct State : std::enable_shared_from_this<State> {
        class LostAdmission : public DatabaseRefused, public engine::StorageAdmissionLost {
          public:
            explicit LostAdmission(const DatabaseRefused &error) : DatabaseRefused(error) {}
        };

        Context context;
        log::Channel logger;
        std::weak_ptr<Resources> resources;
        AuthorityType authority;
        typename WorkingBinding::template Catalog<Boot> catalog;
        std::recursive_mutex mutex;
        std::optional<Factory> factory;
        std::map<UnitId, UnitAdmission> admitted;
        std::map<UnitId, std::shared_ptr<Proof>> proofs;
        std::vector<std::unique_ptr<Lease>> extra_leases;
        std::vector<typename Factory::Borrowing> borrowings;
        std::map<UnitId, CandidateSet> candidates;
        std::vector<std::pair<UnitId, Space>> seal_work;
        std::mutex seal_mutex;
        std::optional<UnitId> replay_unit;
        std::unique_ptr<SealExecutor<Space, Folder, Process>> executor;
        std::atomic<bool> replaying{false};
        std::function<engine::capture::Frontier(const core::Version &)> replay_observations;
        std::exception_ptr open_loss;
        bool rebuilding = false;
        bool exposed = false;

        struct DerivedRepair {};

        struct FrozenRepairMade {};

        struct MigrationInspection {
            UnitAdmission admission;
            typename Factory::Native reader;
            typename Storage::View snapshot;
        };

        State(Context supplied, std::weak_ptr<Resources> retained)
            : context(std::move(supplied)),
              logger(files::diagnostic_channel(context.folder, "shared")),
              resources(std::move(retained)), authority(context.folder, *context.process),
              catalog(context.folder, context.database, context.boot) {
            if (context.access == Access::read_write) {
                executor = std::make_unique<SealExecutor<Space, Folder, Process>>(
                    context.folder, context.database, context.process);
            }
        }

        using Index = detail::StructuralIndex;
        bool main_only = false;

        // Select Main first. Dormant publishers are looked up only for takeover.
        std::shared_ptr<const Index> inspect_lifecycle(bool settle = false) {
            auto selected = Discovery(context.folder).select(DatabaseSelector::by_id(context.database),
                                                              context.access, admitted_root_journal());
            auto root = selected.root_journal();
            verify_journal_header(context.folder, root);
            using Protocol = typename Factory::Protocol;
            std::map<core::Uuid, catalog::KnownFile> inventory{{context.root.uuid(), root}};
            Protocol main(context.folder, context.database, context.root.uuid(), inventory,
                          *context.process);
            const auto inspect = [&] {
                context.observer.reached(Point::lifecycle_scan_started, context.root);
                auto result = main.inspect();
                context.observer.reached(Point::lifecycle_scan_finished, context.root);
                return result;
            };
            Index index;
            try {
                index = inspect();
            } catch (const journal::JournalDamaged &) {
                if (context.access != Access::read_only) {
                    throw;
                }
                // A trusted mapped Main may still be read. Never infer a
                // negative lifecycle result for any child across this gap.
                main_only = true;
                return std::make_shared<const Index>();
            }
            if (settle && context.access == Access::read_write) {
                const auto pending = index.pending();
                for (const auto &intent : pending) {
                    const auto unit = UnitId::from_uuid(intent.publisher);
                    auto journal = selected.journal_chain(unit).front().journal;
                    inventory.emplace(intent.publisher, journal);
                }
                if (!pending.empty()) {
                    Protocol recovery(context.folder, context.database, context.root.uuid(),
                                      std::move(inventory), *context.process);
                    for (const auto &intent : pending) {
                        recovery.resolve(intent);
                    }
                    index = inspect();
                }
            }
            // A deleted handle's files can already be missing or incomplete.
            if (index.deleted(context.root.uuid())) {
                throw DatabaseRefused(Refusal::journal_invalid, context.root);
            }
            return std::make_shared<const Index>(std::move(index));
        }

        NativeReplaySeeds replay_seeds() {
            NativeReplaySeeds seeds;
            seeds.structural = inspect_lifecycle();
            return seeds;
        }

        bool replay_unit_is(UnitId unit) {
            if (!replaying.load(std::memory_order_acquire)) {
                return false;
            }
            std::lock_guard held(seal_mutex);
            return replay_unit == unit;
        }

        void retain_replay_space(UnitId unit, Space space) {
            if (!replaying.load(std::memory_order_acquire)) {
                return;
            }
            std::lock_guard held(seal_mutex);
            if (replay_unit == unit) {
                // seal_next drains the entire mapped context. Retain a new
                // one on a segment retry, but only once per consecutive run.
                if (seal_work.empty() ||
                    seal_work.back().second.context_handle() != space.context_handle()) {
                    seal_work.emplace_back(unit, std::move(space));
                }
            }
        }

        void initialise(std::optional<std::pair<UnitId, typename Factory::Native::PrivateSpaces>>
                            overrides = {}) {
            const auto weak = this->weak_from_this();
            typename Factory::Context supplied{.folder = context.folder,
                                               .database = context.database,
                                               .stem = context.stem,
                                               .process = context.process,
                                               .boot = context.boot,
                                               .uuids = context.uuids,
                                               .session = context.control,
                                               .options = context.options,
                                               .observer = context.observer,
                                               .root_unit = context.root};
            supplied.structural_publication = true;
            supplied.settle_publication = true;
            supplied.drain_seals = [weak](UnitId unit) {
                if (auto owner = weak.lock(); owner && owner->executor) {
                    owner->executor->drain(unit);
                }
            };
            const auto known = Discovery(context.folder)
                                   .select(DatabaseSelector::by_id(context.database),
                                           context.access, admitted_root_journal())
                                   .root_journal();
            using Protocol = typename Factory::Protocol;
            auto journal = std::make_shared<Protocol>(
                context.folder, context.database, context.root.uuid(),
                std::map<core::Uuid, catalog::KnownFile>{{context.root.uuid(), known}},
                *context.process);
            supplied.retired = [weak, restricted = main_only, journal,
                                cache = std::make_shared<typename Protocol::AdmissionCache>(),
                                known, root = context.root.uuid()](core::Uuid id) {
                if (restricted && id != root) {
                    throw DatabaseRefused(Refusal::not_trusted, UnitId::from_uuid(id));
                }
                if (id == root) {
                    return false;
                }
                // Without the observed Main no negative result is available.
                // An open session must also retire its writers on such a loss.
                const auto lost = [&](const DatabaseRefused &error) {
                    if (const auto state = weak.lock(); state && state->exposed) {
                        throw LostAdmission(error);
                    }
                    throw error;
                };
                try {
                    return journal->deleted(id, *cache);
                } catch (const detail::StorageReplaced &error) {
                    lost(error);
                } catch (const files::NotFound &) {
                    lost(DatabaseRefused(Refusal::journal_missing, UnitId::from_uuid(root),
                                         known.header.file));
                }
                std::unreachable();
            };
            supplied.check_access = [retired = supplied.retired](core::Uuid id) {
                if (retired(id)) {
                    throw DatabaseRefused(Refusal::handle_deleted, UnitId::from_uuid(id));
                }
            };
            supplied.replay_observations = [weak](const core::Version &capture) {
                const auto state = weak.lock();
                if (!state || !state->replay_observations) {
                    throw RecoveryRefused(RecoveryFault::missing_dependencies);
                }
                return state->replay_observations(capture);
            };
            supplied.admission = [weak](core::Uuid unit) {
                const auto state = weak.lock();
                if (!state) {
                    throw core::StateError(core::StateFault::no_provider);
                }
                std::lock_guard held(state->mutex);
                if (state->replaying) {
                    return state->catalog.current(UnitId::from_uuid(unit), Access::read_only);
                }
                return state->open_unit(UnitId::from_uuid(unit), {}).first;
            };
            supplied.migration_assessment = [weak](core::Uuid unit,
                                                   const typename Factory::Native *admitted) {
                const auto state = weak.lock();
                if (!state) {
                    throw core::StateError(core::StateFault::no_provider);
                }
                std::lock_guard held(state->mutex);
                return state->inspect_migration_unit(UnitId::from_uuid(unit), admitted).snapshot;
            };
            supplied.before_write = [weak](core::Uuid unit, std::shared_ptr<Proof> proof) {
                const auto state = weak.lock();
                if (!state) {
                    throw core::StateError(core::StateFault::no_provider);
                }
                std::lock_guard held(state->mutex);
                static_cast<void>(state->open_unit(UnitId::from_uuid(unit), std::move(proof)));
            };
            supplied.retain_root_writer = !overrides;
            supplied.retain_overlay_writer = !overrides;
            supplied.retirement = [retained = resources] {
                if (const auto owner = retained.lock()) {
                    owner->retire();
                }
            };
            supplied.preparation =
                [weak](const engine::UnitDefinition &definition) -> std::optional<UnitAdmission> {
                const auto state = weak.lock();
                if (!state) {
                    throw core::StateError(core::StateFault::no_provider);
                }
                std::lock_guard held(state->mutex);
                if (!state->replaying) {
                    return std::nullopt;
                }
                return state->prepare_replay(definition);
            };
            supplied.publication_space = [weak](core::Uuid unit, Space space) {
                if (const auto state = weak.lock()) {
                    state->retain_replay_space(UnitId::from_uuid(unit), std::move(space));
                }
            };
            supplied.publication_work = [weak](core::Uuid unit,
                                               Space space) -> std::shared_ptr<PublicationWork> {
                const auto state = weak.lock();
                if (!state || state->replay_unit_is(UnitId::from_uuid(unit)) || !state->executor) {
                    return {};
                }
                return state->executor->admit(UnitId::from_uuid(unit), std::move(space));
            };
            if (overrides) {
                supplied.private_spaces = [overrides =
                                               std::move(overrides)](const mapped::UnitSpec &spec)
                    -> std::optional<typename Factory::Native::PrivateSpaces> {
                    return spec.naming.handle.unit == overrides->first
                               ? std::optional(overrides->second)
                               : std::nullopt;
                };
            }
            factory.emplace(std::move(supplied));
            // A public callback read admits a verified reader for ordinary later use.
            // Preparation uses migration_assessment above and keeps only its private snapshot.
            factory->state_->migration_callback_admission = [weak](core::Uuid unit) {
                const auto state = weak.lock();
                if (!state) {
                    throw core::StateError(core::StateFault::no_provider);
                }
                std::lock_guard held(state->mutex);
                const auto id = UnitId::from_uuid(unit);
                auto inspected = state->inspect_migration_unit(id, nullptr);
                auto entry = state->factory->admit_entry(inspected.admission,
                                                         std::move(inspected.reader));
                state->admitted.insert_or_assign(id, std::move(inspected.admission));
                return entry;
            };
        }

        const catalog::KnownFile *admitted_root_journal() const {
            const auto previous = admitted.find(context.root);
            return exposed && previous != admitted.end() ? &previous->second.journal : nullptr;
        }

        void require_admitted_journal(const catalog::KnownFile &known) const {
            const auto previous = admitted.find(known.header.unit);
            if (previous != admitted.end() &&
                (previous->second.journal.physical != known.physical ||
                 previous->second.journal.header.file != known.header.file)) {
                throw detail::StorageReplaced(known.header.unit, known.header.file);
            }
        }

        void require_admitted_chain(const DiscoverySelection<Folder> &selection, UnitId unit) {
            for (const auto &dependency : selection.journal_chain(unit)) {
                require_admitted_journal(dependency.journal);
            }
        }

        detail::ReplayPaging replay_paging() const {
            if (context.access == Access::read_only) {
                return {};
            }
            return detail::replay_paging(context.folder, context.options.transaction_memory_bytes);
        }

        NativeReplayInput<File> replay_input(const DiscoverySelection<Folder> &selection,
                                             UnitId unit, JournalRescan *rescan) {
            auto known = selection.journal_chain(unit).front().journal;
            require_admitted_journal(known);
            auto file = ObservedJournalReopen{context.folder, known, rescan}.open(
                files::FileAccess::read_only);
            return {std::move(known), std::move(file), context.options.replay_decode_limits,
                    context.options.journal_pending_limits, replay_paging()};
        }

        auto source(const catalog::KnownFile &known, const std::shared_ptr<Proof> &proof,
                    const std::optional<RecoveryAnchor> &saved = {},
                    JournalRescan *rescan = nullptr, bool prevalidated = false,
                    const std::optional<JournalPublication> &repair_seed = {}) {
            const auto reopen = ObservedJournalReopen{context.folder, known, rescan};
            const auto read = [reopen] { return reopen.open(files::FileAccess::read_only); };
            const auto sink = SessionJournalSink<Control>{context.control};
            const auto pending_limits = context.options.journal_pending_limits;
            const journal::WriterOptions options{.pending_limits = pending_limits};
            try {
                auto adapter = Adapter::open(reopen(), *proof, *context.process, reopen,
                                             known.header.unit.uuid(), options, sink);
                return ReplaySource(std::move(adapter), read, pending_limits);
            } catch (const journal::JournalRecoveryRefused &error) {
                if (error.fault() != journal::RecoveryFault::untrusted_commit_boundary) {
                    throw;
                }
            }
            // Torn publication slots have a separate owner-issued repair path.
            // Before requesting it, validate the complete logical source and
            // every required historical dependency, without changing a file.
            if (repair_seed &&
                (!prevalidated ||
                 repair_seed->previous != (saved ? std::optional(saved->own) : std::nullopt))) {
                throw DatabaseRefused(Refusal::journal_mismatch, known.header.unit);
            }
            std::vector<Lease> dependencies_held;
            if (!prevalidated) {
                auto selection = Discovery(context.folder)
                                     .select(DatabaseSelector::by_id(context.database),
                                             context.access, admitted_root_journal());
                const auto lookup = [this, selection = std::move(selection), rescan](UnitId unit) {
                    return replay_input(selection, unit, rescan);
                };
                Engine validation_owner(context.database.uuid(), *factory);
                RawReceiver validation(validation_owner, NativeMarkEncoding{},
                                       Engine::ReplayMode::fresh,
                                       Engine::ChildReplayPolicy::adoption_only);
                const auto dependencies = [&validation](const auto &header) {
                    auto result = validation.required_dependencies(header);
                    if (header.source) {
                        for (const auto point : header.source->layers()) {
                            if (std::ranges::find(result, point) == result.end()) {
                                result.push_back(point);
                            }
                        }
                    }
                    return result;
                };
                const std::array requested{known.header.unit};
                NativeReplayPlan plan(context.root,
                                      known.header.unit == context.root
                                          ? std::span<const UnitId>{}
                                          : std::span<const UnitId>(requested),
                                      lookup, dependencies, replay_seeds());
                plan.validate();
                for (const auto unit : plan.units()) {
                    if (unit != known.header.unit) {
                        dependencies_held.push_back(authority.unit(context.database, unit));
                    }
                }
                for (const auto unit : plan.units()) {
                    if (unit == known.header.unit) {
                        continue;
                    }
                    const auto &dependency = plan.known_file(unit);
                    const auto open = ObservedJournalReopen{context.folder, dependency, rescan};
                    if (plan.cut(unit) == NativeReplayCut::required_prefix) {
                        const auto &prefix = plan.prefix(unit);
                        if (!prefix) {
                            throw RecoveryRefused(RecoveryFault::missing_dependencies);
                        }
                        auto reader = journal::JournalReader<File>::open(
                            open.open(files::FileAccess::read_only), pending_limits);
                        reader.verify_position(prefix->end, prefix->own);
                    }
                    auto file = open();
                    file.sync();
                }
            }
            proof->check_exclusive();
            auto reader = journal::JournalReader<File>::open(read(), pending_limits);
            if (repair_seed) {
                reader.verify_position(repair_seed->before, repair_seed->previous);
            } else if (saved) {
                reader.verify_position(saved->before, saved->previous);
            }
            JournalPublication cursor =
                repair_seed ? *repair_seed : JournalPublication{reader.beginning_position(), {}};
            bool represented_found = repair_seed.has_value() || !saved;
            const auto validate = [&](const journal::CommitSummary &transaction,
                                      const auto &records) {
                if (!transaction.has_records && known.header.unit == context.root) {
                    inspect_lifecycle()->require_control(transaction.commit_body);
                } else {
                    static_cast<void>(decode_effects(transaction, records, known.header.unit, cursor,
                                                    context.options.replay_decode_limits, replay_paging()));
                }
                if (!repair_seed && saved && cursor.before == saved->before) {
                    if (cursor.previous != saved->previous || transaction.id != saved->own) {
                        throw RecoveryRefused(RecoveryFault::journal_mismatch, saved->before);
                    }
                    represented_found = true;
                }
                cursor = {transaction.end, transaction.id};
            };
            auto input = [&] {
                if (repair_seed) {
                    if constexpr (requires {
                                      std::move(reader).template recovery_input_from<true>(
                                          repair_seed->before, repair_seed->previous, validate);
                                  }) {
                        return std::move(reader).template recovery_input_from<true>(
                            repair_seed->before, repair_seed->previous, validate);
                    } else {
                        throw journal::JournalRecoveryRefused(
                            journal::RecoveryFault::untrusted_commit_boundary);
                    }
                }
                return std::move(reader).template recovery_input<true>(validate);
            }();
            if (!represented_found) {
                throw RecoveryRefused(RecoveryFault::journal_mismatch, saved->before);
            }
            auto adapter =
                Adapter::recover_open(reopen(), *proof, *context.process, reopen,
                                      known.header.unit.uuid(), std::move(input), options, sink);
            return ReplaySource(std::move(adapter), read, pending_limits);
        }

        static std::optional<RecoveryAnchor> represented(const typename Storage::View &view) {
            if (const auto link = engine::ModelLayout<Storage>::publication(view)) {
                const auto prior = JournalPublication::decode(link->prior);
                return RecoveryAnchor{prior.before, prior.previous,
                                      journal::TransactionId::from_uuid(link->attempt)};
            }
            return {};
        }

        template <class Read> static decltype(auto) read_derived(Read &&read) {
            try {
                return std::forward<Read>(read)();
            } catch (const base::Damaged &) {
                throw DerivedRepair{};
            } catch (const generations::InvalidPointer &) {
                throw DerivedRepair{};
            } catch (const store::InvalidReference &) {
                throw DerivedRepair{};
            } catch (const mapped::DatabaseRefused &error) {
                if (error.reason() == mapped::Refusal::damaged ||
                    error.reason() == mapped::Refusal::missing ||
                    error.reason() == mapped::Refusal::wrong_length) {
                    throw DerivedRepair{};
                }
                throw;
            }
        }

        MigrationInspection inspect_migration_unit(UnitId unit,
                                                    const typename Factory::Native *existing) {
            try {
                const auto inspected = catalog.inspect(unit, Access::read_only,
                                                       admitted_root_journal());
                require_admitted_chain(inspected.selection, unit);
                require_same_incarnation(unit, inspected.selected());
                auto admission = WorkingBinding::admission(
                    inspected.selection, inspected.selected(), inspected.choice,
                    context.boot.current(), Opened::as_published);
                if (existing && existing->spec().set != admission.spec.set) {
                    throw DatabaseRefused(Refusal::files_replaced, unit);
                }
                auto storage = existing ? *existing : typename Factory::Native(
                                     context.folder, admission.spec, *context.process,
                                     context.boot, context.uuids, mapped::Access::reader, std::nullopt,
                                     factory->state_->acquire_access(unit));
                auto captured = storage.latest_checked();
                const auto saved = represented(captured);
                WorkingBinding::verify_checkpoint(inspected.selected(), captured.generation(),
                                                  saved);
                verify_assessment_journal(admission.journal, saved);
                return {std::move(admission), std::move(storage), std::move(captured)};
            } catch (const generations::InvalidPointer &) {
                std::throw_with_nested(core::StateError(core::StateFault::migration_scan_incomplete));
            } catch (const store::InvalidReference &) {
                std::throw_with_nested(core::StateError(core::StateFault::migration_scan_incomplete));
            } catch (const std::runtime_error &) {
                // No recovery or loss-of-admission side effect is initiated by a scan.
                std::throw_with_nested(core::StateError(core::StateFault::migration_scan_incomplete));
            }
        }

        void verify_assessment_journal(const catalog::KnownFile &known,
                                       const std::optional<RecoveryAnchor> &saved) {
            using Reader = journal::JournalReader<File>;
            const ObservedJournalReopen open{context.folder, known, nullptr};
            auto file = open.open(files::FileAccess::read_only);
            const auto pending_limits = context.options.journal_pending_limits;
            auto reader = saved ? Reader::open_from(std::move(file), saved->before, pending_limits)
                                : Reader::open(std::move(file), pending_limits);
            const auto refuse = [&] { throw DatabaseRefused(Refusal::not_trusted, known.header.unit); };
            if (reader.protection() != journal::Protection::trusted) {
                refuse();
            }
            bool controls = false;
            std::optional<journal::JournalPosition> represented_end;
            const auto ended = reader.for_each_commit_summary(
                [&](const journal::CommitSummary &transaction) {
                    if (represented_end && known.header.unit == context.root &&
                        !transaction.has_records) {
                        inspect_lifecycle()->require_control(transaction.commit_body);
                        controls = true;
                        return;
                    }
                    if (!saved || represented_end || transaction.id != saved->own) {
                        refuse();
                    }
                    represented_end = transaction.end;
                });
            // A pending or aborted ordinary writer does not alter committed state.
            // Any extra commit, torn bytes, or untrusted boundary requires regular admission.
            if (ended.end != journal::JournalEnd::clean ||
                (saved && (!represented_end || (!controls && !reader.latest_commit_follows(
                                                   saved->before, saved->previous, saved->own,
                                                   *represented_end))))) {
                refuse();
            }
        }

        Engine owner(UnitId unit, const Storage &storage, const typename Storage::View &captured,
                     const Factory &binding) {
            Engine result(context.database.uuid(), binding);
            auto root = unit == context.root ? storage : binding.open(context.root.uuid());
            auto root_view = unit == context.root ? captured : root.latest_checked();
            if (!root_view.empty()) {
                result.adopt(std::move(root), std::move(root_view));
            }
            if (unit != context.root) {
                result.ensure_required_unit(unit.uuid());
            }
            return result;
        }

        std::pair<UnitAdmission, std::optional<Engine>> open_published(
            UnitId unit, UnitAdmission admission, const mapped::ReadInventory *observed = nullptr) {
            std::optional<Engine> engine;
            try {
                read_derived([&] {
                    auto [storage, captured] = factory->admit_checked(admission, observed);
                    if (unit == context.root && !exposed) {
                        engine.emplace(owner(unit, storage, captured, *factory));
                    }
                });
            } catch (const DerivedRepair &) {
                throw DatabaseRefused(Refusal::not_trusted, unit);
            }
            admitted.insert_or_assign(unit, admission);
            return {std::move(admission), std::move(engine)};
        }

        Factory
        private_factory(UnitAdmission admission,
                        std::optional<typename Factory::Native::PrivateSpaces> overrides = {}) {
            admission.access = mapped::Access::rebuilding;
            const auto selected = admission.spec.naming.handle.unit;
            const auto weak = this->weak_from_this();
            typename Factory::Context supplied{.folder = context.folder,
                                               .database = context.database,
                                               .stem = context.stem,
                                               .process = context.process,
                                               .boot = context.boot,
                                               .uuids = context.uuids,
                                               .session = context.control,
                                               .options = context.options,
                                               .observer = context.observer,
                                               .root_unit = context.root};
            supplied.replay_observations = [weak](const core::Version &capture) {
                const auto state = weak.lock();
                if (!state || !state->replay_observations) {
                    throw RecoveryRefused(RecoveryFault::missing_dependencies);
                }
                return state->replay_observations(capture);
            };
            supplied.admission = [weak, selected, admission](core::Uuid unit) {
                if (unit == selected.uuid()) {
                    return admission;
                }
                const auto state = weak.lock();
                if (!state) {
                    throw core::StateError(core::StateFault::no_provider);
                }
                return state->catalog.current(UnitId::from_uuid(unit), Access::read_only);
            };
            supplied.preparation =
                [selected, admission](
                    const engine::UnitDefinition &definition) -> std::optional<UnitAdmission> {
                if (definition.id != selected.uuid()) {
                    throw DatabaseRefused(Refusal::lineage_mismatch,
                                          UnitId::from_uuid(definition.id));
                }
                return admission;
            };
            supplied.publication_space = [weak](core::Uuid unit, Space space) {
                if (const auto state = weak.lock()) {
                    state->retain_replay_space(UnitId::from_uuid(unit), std::move(space));
                }
            };
            if (overrides) {
                supplied.private_spaces =
                    [selected, overrides = std::move(overrides)](const mapped::UnitSpec &spec)
                    -> std::optional<typename Factory::Native::PrivateSpaces> {
                    return spec.naming.handle.unit == selected ? overrides : std::nullopt;
                };
            }
            return Factory(std::move(supplied));
        }

        void borrow(UnitId unit, std::shared_ptr<Proof> proof) {
            if (proofs.contains(unit)) {
                return;
            }
            proofs.emplace(unit, proof);
            borrowings.push_back(factory->borrow_writing(unit.uuid(), std::move(proof)));
        }

        void clear_replay() noexcept {
            // A copied recovery scope cannot touch a parent's copied mutexes
            // or release authority if its process identity is unavailable.
            try {
                static_cast<void>(context.control->phase());
            } catch (...) {
                return;
            }
            try {
                borrowings.clear();
                proofs.clear();
                extra_leases.clear();
                replay_observations = {};
                replaying.store(false, std::memory_order_release);
                rebuilding = false;
                candidates.clear();
                std::lock_guard held(seal_mutex);
                replay_unit.reset();
                seal_work.clear();
            } catch (...) {
                context.control->mark_stale();
            }
        }

        struct ReplayScope {
            State &state;

            template <class Plan>
            ReplayScope(State &owner, UnitId unit, const Plan &plan) : state(owner) {
                state.replay_observations = [&plan](const core::Version &capture) {
                    return plan.replay_frontier(capture);
                };
                std::lock_guard held(state.seal_mutex);
                state.replay_unit = unit;
                state.replaying.store(true, std::memory_order_release);
            }

            ~ReplayScope() {
                state.clear_replay();
            }
        };

        void lose_open_authority(std::exception_ptr cause) noexcept {
            if (!open_loss) {
                open_loss = std::move(cause);
            }
            context.control->mark_stale();
        }

        struct ExclusiveOpen {
            State &state;
            std::shared_ptr<Resources> retained;
            bool finished = false;

            explicit ExclusiveOpen(State &owner) : state(owner), retained(owner.resources.lock()) {
                if (state.open_loss) {
                    std::rethrow_exception(state.open_loss);
                }
                if (!retained) {
                    throw core::StateError(core::StateFault::no_provider);
                }
                std::lock_guard held(retained->mutex_);
                retained->open_.reset();
                try {
                    retained->open_.emplace(
                        state.authority.open(state.context.database, files::LockHold::alone));
                } catch (...) {
                    const auto primary = std::current_exception();
                    try {
                        retained->open_.emplace(state.authority.open(state.context.database));
                    } catch (...) {
                        state.lose_open_authority(primary);
                        retained->open_.reset();
                    }
                    std::rethrow_exception(primary);
                }
            }

            ~ExclusiveOpen() {
                if (finished) {
                    return;
                }
                try {
                    // Establish process identity before touching copied mutexes.
                    static_cast<void>(state.context.control->phase());
                    std::lock_guard held(retained->mutex_);
                    if (!retained->open_) {
                        return;
                    }
                    state.context.control->check_new_handle();
                    if (retained->open_->proof().hold() == files::LockHold::alone) {
                        static_cast<void>(retained->open_->make_shared());
                    }
                } catch (...) {
                    state.lose_open_authority(std::current_exception());
                    retained->retire();
                }
            }
        };

        void activated(UnitId unit) {
            try {
                GYLDAN_LOG_INFO(logger, "recovery.phase", "phase", Point::new_files_in_place,
                                "handle", (unit).uuid().text());
                context.observer.reached(Point::new_files_in_place, unit);
            } catch (...) {
                throw NativePublicationFailure(std::current_exception());
            }
        }

        struct ObservedReceiver {
            using StreamRecords = void;
            State &state;
            UnitId unit;
            Receiver &receiver;

            bool control(const auto &transaction) const {
                return unit == state.context.root && !transaction.has_records;
            }

            void verify_initial() const {
                receiver.verify_initial();
            }

            void verify_current(const RecoveryAnchor &anchor) const {
                receiver.verify_current(anchor);
            }

            void verify_represented(const auto &transaction) {
                receiver.verify_represented(transaction);
            }

            void validate_dependencies(const auto &transaction) {
                receiver.validate_dependencies(transaction);
            }

            void preflight(const auto &transaction) const {
                receiver.preflight(transaction);
            }

            auto prepare(const auto &transaction,
                         const RecoveryAnchor &anchor) {
                return receiver.prepare(transaction, anchor);
            }

            void apply(typename Receiver::Candidate &candidate,
                       const auto &transaction) {
                state.context.observer.reached(Point::applying_change, unit);
                receiver.apply(candidate, transaction);
            }

            void publish(typename Receiver::Candidate &candidate) const {
                receiver.publish(candidate);
            }

            bool published(const typename Receiver::Candidate &candidate) const noexcept {
                return receiver.published(candidate);
            }

            void abort(typename Receiver::Candidate &candidate) noexcept {
                receiver.abort(candidate);
            }
        };

        void require_same_incarnation(UnitId unit, const mapped::RootSnapshot &snapshot) {
            const auto previous = admitted.find(unit);
            if (previous != admitted.end() &&
                previous->second.spec.set != snapshot.identity().set) {
                throw DatabaseRefused(Refusal::files_replaced, unit, snapshot.identity().file);
            }
        }

        template <class Source>
        static bool preflight(Source &input, const std::optional<RecoveryAnchor> &saved,
                              Receiver &receiver) {
            if (saved) {
                input.verify_boundary(saved->before, saved->previous);
            } else {
                receiver.verify_initial();
            }
            auto reader = input.capture(saved ? std::optional(saved->before) : std::nullopt);
            bool found = !saved;
            bool unchanged = true;
            const auto ended =
                recovery_detail::scan<Receiver>(reader, [&](const auto &transaction) {
                    if (!found) {
                        if (transaction.id != saved->own) {
                            throw RecoveryRefused(RecoveryFault::journal_mismatch, saved->before);
                        }
                        receiver.verify_represented(transaction);
                        found = true;
                    } else {
                        if (!transaction.has_records) {
                            // NativeReplayPlan has already checked Main's controls.
                            return;
                        }
                        unchanged = false;
                    }
                    receiver.validate_dependencies(transaction);
                    receiver.preflight(transaction);
                });
            if (!found) {
                throw RecoveryRefused(RecoveryFault::journal_mismatch, saved->before);
            }
            if (ended.end == journal::JournalEnd::damaged) {
                throw journal::JournalDamaged(ended.found, ended.good_end);
            }
            // A torn uncommitted suffix is repairable only after every complete
            // captured logical record and dependency has passed this scan.
            return unchanged && ended.end == journal::JournalEnd::clean;
        }

        void drain_seals() {
            // The controller already retains the affected unit's seal-job
            // exclusion before making it unavailable or changing its files.
            for (auto &[unit, space] : seal_work) {
                static_cast<void>(unit);
                for (;;) {
                    const auto result = space.seal_next();
                    if (result.progress == mapped::SealProgress::idle ||
                        result.progress == mapped::SealProgress::protection_failed) {
                        break;
                    }
                }
            }
        }

        std::pair<UnitAdmission, std::optional<Engine>> open_unit(UnitId unit,
                                                                  std::shared_ptr<Proof> held) {
            try {
                if (main_only && unit != context.root) {
                    throw DatabaseRefused(Refusal::not_trusted, unit);
                }
                factory->check_handle_access(unit.uuid());
                auto result = open_unit_with_refusals(unit, std::move(held));
                if (open_loss) {
                    std::rethrow_exception(open_loss);
                }
                return result;
            } catch (const engine::StorageAdmissionLost &) {
                throw;
            } catch (...) {
                // Rebuild guards have unwound. Retire Engine's writers even if
                // an earlier failure is the one the caller needs to receive.
                if (exposed && open_loss) {
                    throw engine::StorageAdmissionLost{std::current_exception()};
                }
                throw;
            }
        }

        std::pair<UnitAdmission, std::optional<Engine>>
        open_unit_with_refusals(UnitId unit, std::shared_ptr<Proof> held) {
            try {
                try {
                    return open_unit_checked(unit, std::move(held));
                } catch (const DerivedRepair &) {
                    if ((!exposed || !admitted.contains(unit)) &&
                        context.access == Access::read_write) {
                        return rebuild(unit);
                    }
                    throw DatabaseRefused(Refusal::not_trusted, unit);
                }
            } catch (const detail::StorageReplaced &error) {
                if (exposed && error.unit() && admitted.contains(*error.unit())) {
                    throw LostAdmission(error);
                }
                throw;
            } catch (const DatabaseRefused &error) {
                if (error.reason() == Refusal::journal_missing && exposed && error.unit() &&
                    admitted.contains(*error.unit())) {
                    throw LostAdmission(error);
                }
                throw;
            } catch (const base::Damaged &) {
                throw DatabaseRefused(Refusal::not_trusted, unit);
            } catch (const generations::InvalidPointer &) {
                throw DatabaseRefused(Refusal::not_trusted, unit);
            } catch (const store::InvalidReference &) {
                throw DatabaseRefused(Refusal::not_trusted, unit);
            } catch (const mapped::DatabaseRefused &error) {
                if (error.reason() == mapped::Refusal::replaced) {
                    throw DatabaseRefused(Refusal::files_replaced, unit);
                }
                if (error.reason() == mapped::Refusal::rebuilding) {
                    throw DatabaseRefused(Refusal::rebuilding, unit);
                }
                if (error.reason() == mapped::Refusal::unsupported_format) {
                    throw DatabaseRefused(Refusal::unsupported_format, unit);
                }
                throw DatabaseRefused(Refusal::not_trusted, unit);
            }
        }

        std::pair<UnitAdmission, std::optional<Engine>>
        open_unit_checked(UnitId unit, std::shared_ptr<Proof> held) {
            context.control->check_new_handle();
            std::optional<mapped::NamespaceNames> before;
            if (context.access == Access::read_only) {
                before = mapped::NamespaceNames::capture(context.folder);
            }
            auto inspected = catalog.inspect(unit, context.access, admitted_root_journal());
            require_admitted_chain(inspected.selection, unit);
            const auto journals = inspected.selection.journal_chain(unit);
            verify_journal_header(context.folder, journals.front().journal);
            if (inspected.choice.action != WorkingAction::use_current) {
                if (context.access == Access::read_only) {
                    throw DatabaseRefused(Refusal::not_trusted, unit);
                }
                if (exposed && admitted.contains(unit)) {
                    throw DatabaseRefused(Refusal::rebuilding, unit);
                }
                if (inspected.choice.action == WorkingAction::resume_activation) {
                    return resume(unit, std::move(inspected));
                }
                return rebuild(unit);
            }
            require_same_incarnation(unit, inspected.selected());
            auto admission = WorkingBinding::admission(
                inspected.selection, inspected.selected(), inspected.choice, context.boot.current(),
                context.access == Access::read_only ? Opened::as_published : Opened::as_found);
            if (context.access == Access::read_only) {
                const mapped::ReadInventory observed{*before, inspected.selection.inventory()};
                return open_published(unit, std::move(admission), &observed);
            }
            std::optional<Lease> local;
            if (!held) {
                try {
                    local.emplace(authority.unit(context.database, unit));
                    held = local->proof_handle();
                } catch (const core::WriterBusy &) {
                    admission.opened = Opened::as_published;
                    return open_published(unit, std::move(admission));
                }
                inspected = catalog.inspect(unit, context.access, admitted_root_journal());
                require_admitted_chain(inspected.selection, unit);
                if (inspected.choice.action != WorkingAction::use_current) {
                    local.reset();
                    if (exposed && admitted.contains(unit)) {
                        throw DatabaseRefused(Refusal::rebuilding, unit);
                    }
                    return rebuild(unit);
                }
                require_same_incarnation(unit, inspected.selected());
                admission = WorkingBinding::admission(inspected.selection, inspected.selected(),
                                                      inspected.choice, context.boot.current());
            }
            std::optional<Factory> initial_probe;
            auto [storage, captured] = read_derived([&] {
                if (admitted.contains(unit)) {
                    return factory->admit_checked(admission);
                }
                initial_probe.emplace(private_factory(admission));
                auto private_admission = admission;
                private_admission.access = mapped::Access::rebuilding;
                return initial_probe->admit_checked(std::move(private_admission));
            });
            const auto saved = read_derived([&] { return represented(captured); });
            const auto finish_current = [&] {
                std::optional<Engine> engine;
                if (unit == context.root && !exposed) {
                    read_derived([&] {
                        auto root = factory->admit(admission);
                        engine.emplace(owner(unit, root, captured, *factory));
                    });
                }
                admitted.insert_or_assign(unit, admission);
                return std::pair(std::move(admission), std::move(engine));
            };
            WorkingBinding::verify_checkpoint(inspected.selected(), captured.generation(), saved);
            auto rescan = JournalRescan::available;
            auto input = source(admission.journal, held, saved, &rescan);
            auto file = ObservedJournalReopen{context.folder, admission.journal, &rescan}.open(
                files::FileAccess::read_only);
            const auto beyond = journal::JournalReader<File>::beyond(file, input.position());
            // A fresh/empty root is intentionally not bootstrapped here. The
            // first Core get_handle owns ordinary journalled root creation.
            if (!saved && !input.latest_transaction() && beyond == journal::Beyond::nothing_more) {
                if (!captured.empty()) {
                    const auto descriptor = engine::UnitMetadata<Storage>::require(captured);
                    if (descriptor.definition.links.empty() ||
                        descriptor.change != core::ChangeNumber::before_first() ||
                        descriptor.closed || descriptor.database_uuid != context.database.uuid() ||
                        descriptor.definition.id != unit.uuid()) {
                        throw DatabaseRefused(Refusal::not_trusted, unit);
                    }
                    // Engine's ordinary adoption/hydration path proves the
                    // committed parent registry and exact recorded birth view.
                    // It reads immutable published state, taking no parent
                    // writer lock and scanning no parent journal records.
                    static_cast<void>(owner(unit, storage, captured,
                                            initial_probe ? *initial_probe : *factory));
                }
                return finish_current();
            }
            if (saved) {
                const auto tail = journal::JournalReader<File>::beyond(file, input.position());
                if (tail == journal::Beyond::nothing_more &&
                    WorkingBinding::journal_state(input, inspected.selected(),
                                                  captured.generation(),
                                                  saved) == MappedJournalState::current) {
                    return finish_current();
                }
            }
            // The physical tip may be a Main control with no model effect.
            // Prove the represented transaction and every subsequent frame
            // against the captured, trusted writer end before using the view.
            if (saved && unit == context.root && beyond == journal::Beyond::nothing_more) {
                auto suffix = input.capture(saved->before);
                std::optional<journal::JournalPosition> end;
                bool controls_only = true;
                const auto index = inspect_lifecycle();
                const auto result = suffix.for_each_commit_summary([&](const auto &tx) {
                    if (!end) {
                        if (tx.id != saved->own || !tx.has_records) {
                            throw DatabaseRefused(Refusal::journal_mismatch, unit);
                        }
                    } else if (!tx.has_records) {
                        index->require_control(tx.commit_body);
                    } else {
                        controls_only = false;
                    }
                    end = tx.end;
                });
                if (controls_only && end == input.position() &&
                    suffix.protection() == journal::Protection::trusted &&
                    result.end == journal::JournalEnd::clean) {
                    return finish_current();
                }
            }
            auto source_selection = Discovery(context.folder)
                                        .select(DatabaseSelector::by_id(context.database),
                                                context.access, admitted_root_journal());
            const auto lookup = [this, selection = std::move(source_selection),
                                 &rescan](UnitId wanted) {
                return replay_input(selection, wanted, &rescan);
            };
            Engine validation_owner(context.database.uuid(), *factory);
            RawReceiver validation(validation_owner, NativeMarkEncoding{},
                                   Engine::ReplayMode::fresh,
                                   Engine::ChildReplayPolicy::adoption_only);
            const auto dependencies = [&validation](const auto &header) {
                auto result = validation.required_dependencies(header);
                if (header.source) {
                    for (const auto point : header.source->layers()) {
                        if (std::ranges::find(result, point) == result.end()) {
                            result.push_back(point);
                        }
                    }
                }
                return result;
            };
            const std::array requested{unit};
            NativeReplayPlan sources(context.root,
                                     unit == context.root ? std::span<const UnitId>{}
                                                          : std::span<const UnitId>(requested),
                                     lookup, dependencies, replay_seeds());
            sources.validate();
            std::vector<Lease> dependencies_held;
            for (const auto wanted : sources.units()) {
                if (wanted != unit) {
                    dependencies_held.push_back(authority.unit(context.database, wanted));
                }
            }
            // Independent Engine owners keep receiver preflight/replay outside
            // any live Engine metadata mutex. The first one is discarded.
            const auto mode =
                captured.empty() ? Engine::ReplayMode::fresh : Engine::ReplayMode::catch_up;
            bool unchanged = false;
            {
                Receiver checking(owner(unit, storage, captured, *factory), storage, captured, unit,
                                  {saved ? saved->before : input.beginning_position(),
                                   saved ? saved->previous : std::nullopt},
                                  mode, Engine::ChildReplayPolicy::adoption_only, {},
                                  inspect_lifecycle());
                unchanged = preflight(input, saved, checking);
            }
            if (saved && unchanged) {
                // A fully framed abort/unfinished suffix needs only Journal's
                // ordinary writer preparation. The published model is already
                // represented, so it must not contend with background sealing.
                // Initial adoption, torn suffixes and committed catch-up still
                // follow their existing receiver and exclusion paths below.
                input.prepare();
                if (input.latest_transaction() != saved->own ||
                    WorkingBinding::journal_state(input, inspected.selected(),
                                                  captured.generation(), saved) ==
                        MappedJournalState::current) {
                    return finish_current();
                }
            }
            for (const auto wanted : sources.units()) {
                if (wanted == unit) {
                    continue;
                }
                for (const auto &lease : dependencies_held) {
                    lease.proof().check_exclusive();
                }
                const auto &known = sources.known_file(wanted);
                const auto open = ObservedJournalReopen{context.folder, known, &rescan};
                if (sources.cut(wanted) == NativeReplayCut::required_prefix) {
                    const auto &prefix = sources.prefix(wanted);
                    if (!prefix) {
                        throw RecoveryRefused(RecoveryFault::missing_dependencies);
                    }
                    auto proof_reader =
                        journal::JournalReader<File>::open(open.open(files::FileAccess::read_only),
                                                           context.options.journal_pending_limits);
                    proof_reader.verify_position(prefix->end, prefix->own);
                }
                auto durable = open();
                durable.sync();
            }
            auto seal_exclusion =
                authority.unit(context.database, unit, catalog::LockPurpose::seal_job);
            ReplayScope replay(*this, unit, sources);
            auto replay_space = Space::open(context.folder, admission.spec, mapped::Access::writer,
                                            context.boot, context.uuids);
            auto replay_token = replay_space.begin_current_replay(inspected.selected());
            auto isolated = private_factory(admission);
            auto private_admission = admission;
            private_admission.access = mapped::Access::rebuilding;
            auto private_storage = isolated.admit(std::move(private_admission));
            auto borrowing = isolated.borrow_writing(unit.uuid(), held);
            Receiver receiver(owner(unit, private_storage, captured, isolated), private_storage,
                              captured, unit,
                              {saved ? saved->before : input.beginning_position(),
                               saved ? saved->previous : std::nullopt},
                              mode, Engine::ChildReplayPolicy::adoption_only,
                              context.options.replay_decode_limits, inspect_lifecycle(), replay_paging());
            ObservedReceiver observed{*this, unit, receiver};
            const auto recovered = catch_up(input, saved, observed);
            static_cast<void>(receiver.finish());
            drain_seals();
            admission.opened = recovered.disposition == RecoveryDisposition::as_found
                                   ? Opened::as_found
                                   : Opened::brought_up_to_date;
            const bool already_admitted = admitted.contains(unit);
            admitted.insert_or_assign(unit, admission);
            auto ready = replay_space.prepare_current_ready(std::move(replay_token),
                                                            replay_space.snapshot().head());
            if (already_admitted && factory->promote_current(unit.uuid(), admission.opened) !=
                                        Factory::Promotion::made_current) {
                throw DatabaseRefused(Refusal::rebuilding, unit);
            }
            std::pair<UnitAdmission, std::optional<Engine>> result{std::move(admission), {}};
            if (std::move(ready).publish() != Space::Activation::ready) {
                throw DatabaseRefused(Refusal::rebuilding, unit);
            }
            return result;
        }

        static const mapped::RootSnapshot *
        replay_predecessor(const typename WorkingBinding::template Catalog<Boot>::Inspection &
                               inspected) {
            if (inspected.choice.need == WorkingNeed::incompatible_format) {
                const auto active = std::ranges::find_if(inspected.snapshots, [](const auto &root) {
                    return root.lineage().phase == mapped::RootPhase::active;
                });
                return active == inspected.snapshots.end() ? nullptr : &*active;
            }
            if (inspected.choice.root) {
                const auto found = std::ranges::find_if(inspected.snapshots, [&](const auto &item) {
                    return item.identity().file == inspected.choice.root;
                });
                if (found != inspected.snapshots.end()) {
                    return &*found;
                }
            }
            if (inspected.snapshots.size() == 1 && inspected.snapshots.front().lineage().intent) {
                return &inspected.snapshots.front();
            }
            return nullptr;
        }

        base::TreeLayout rebuild_tree_layout(UnitId unit, const mapped::RootSnapshot *old,
                                             generations::SegmentSize capacity) const {
            const auto layout = requested_replay_tree_layout(context.options, unit)
                                    .value_or(old ? old->tree_layout() : base::TreeLayout{});
            if (!Factory::Native::layout_fits(layout, capacity)) {
                throw core::ValueError(core::ValueFault::invalid_tree_layout);
            }
            return layout;
        }

        UnitAdmission prepare_replay(const engine::UnitDefinition &definition) {
            const auto unit = UnitId::from_uuid(definition.id);
            if (const auto ready = candidates.find(unit); ready != candidates.end()) {
                return ready->second.admission;
            }
            if (!rebuilding) {
                auto inspected = catalog.inspect(unit);
                auto admission =
                    WorkingBinding::admission(inspected.selection, inspected.selected(),
                                              inspected.choice, context.boot.current());
                static_cast<void>(factory->admit(admission));
                auto lease = std::make_unique<Lease>(authority.unit(context.database, unit));
                borrow(unit, lease->proof_handle());
                extra_leases.push_back(std::move(lease));
                return admission;
            }
            const auto proof = proofs.find(unit);
            if (proof == proofs.end()) {
                throw RecoveryRefused(RecoveryFault::missing_dependencies);
            }
            auto selected =
                Discovery(context.folder).select(DatabaseSelector::by_id(context.database));
            const auto chain = selected.journal_chain(unit);
            auto inspected = catalog.inspect(unit);
            const auto *old = replay_predecessor(inspected);
            const auto capacity = old ? old->capacity() : segment_size(context.options);
            const auto tree_layout = rebuild_tree_layout(unit, old, capacity);
            std::vector<catalog::KnownFile> orphans;
            for (const auto &item : selected.database().files_of(unit)) {
                if (item.header.role != catalog::FileRole::unit_root &&
                    item.header.role != catalog::FileRole::unit_segment) {
                    continue;
                }
                const auto set = item.header.coordinates.working_set();
                const bool recognized =
                    std::ranges::any_of(inspected.snapshots, [&](const auto &root) {
                        return root.identity().set == set &&
                               ((old && root.identity() == old->identity()) ||
                                root.lineage().intent.has_value());
                    });
                const bool incompatible = detail::incompatible_working_file(item);
                if (incompatible && inspected.choice.need != WorkingNeed::incompatible_format) {
                    continue;
                }
                if (!recognized || incompatible) {
                    orphans.push_back(item);
                }
            }
            std::vector<UnitId> parents;
            for (const auto &link : definition.links) {
                parents.push_back(UnitId::from_uuid(link.parent));
            }
            mapped::UnitSpec spec{{context.stem, {context.database, unit, std::move(parents)}},
                                  WorkingSetId::from_uuid(context.uuids.next()),
                                  old ? old->tier() : generations::Tier::of(1),
                                  capacity,
                                  mapped::Availability::rebuilding,
                                  old ? old->lineage().incarnation.next()
                                      : mapped::Incarnation::first(),
                                  old ? std::optional(old->identity()) : std::nullopt,
                                  tree_layout};
            std::optional<Space> predecessor;
            if (old) {
                predecessor.emplace(WorkingBinding::open_predecessor(
                    context.folder, *old, spec.naming, selected, context.boot, context.uuids));
                predecessor->mark_rebuilding();
            }
            GYLDAN_LOG_INFO(logger, "recovery.phase", "phase", Point::rebuild_started, "handle",
                            (unit).uuid().text());
            context.observer.reached(Point::rebuild_started, unit);
            auto space = Space::create_unit(context.folder, spec, context.boot, context.uuids);
            space.record_boot();
            GYLDAN_LOG_INFO(logger, "recovery.phase", "phase", Point::working_copy_made, "handle",
                            (unit).uuid().text());
            context.observer.reached(Point::working_copy_made, unit);
            UnitAdmission admission{spec, chain.front().journal, Opened::rebuilt,
                                    mapped::Access::rebuilding};
            candidates.emplace(
                unit,
                CandidateSet{admission, space, std::move(predecessor), {}, std::move(orphans)});
            static_cast<void>(factory->admit(admission));
            borrowings.push_back(factory->borrow_writing(unit.uuid(), proof->second, true));
            return admission;
        }

        std::pair<UnitAdmission, std::optional<Engine>>
        resume(UnitId unit, typename WorkingBinding::template Catalog<Boot>::Inspection inspected) {
            ExclusiveOpen upgrade(*this);
            const auto retained = upgrade.retained;
            auto lease = authority.unit(context.database, unit);
            auto seal_exclusion =
                authority.unit(context.database, unit, catalog::LockPurpose::seal_job);
            auto proof = lease.proof_handle();
            inspected = catalog.inspect(unit);
            if (inspected.choice.action != WorkingAction::resume_activation) {
                lease.release();
                seal_exclusion.release();
                return rebuild(unit);
            }
            const auto &selected = inspected.selected();
            const auto chain = inspected.selection.journal_chain(unit);
            const catalog::NamingContext naming{
                context.stem, {context.database, unit, selected.common().parents}};
            UnitAdmission admission{selected.unit_spec(naming), chain.front().journal,
                                    Opened::rebuilt, mapped::Access::rebuilding};
            auto isolated = private_factory(admission);
            auto captured = read_derived([&] { return isolated.admit_checked(admission).second; });
            const auto saved = represented(captured);
            WorkingBinding::verify_checkpoint(selected, captured.generation(), saved);
            auto input = source(admission.journal, proof, saved);
            auto file = context.folder.open(admission.journal.name, {files::FileAccess::read_only});
            if (journal::JournalReader<File>::beyond(file, input.position()) !=
                    journal::Beyond::nothing_more ||
                WorkingBinding::journal_state(input, selected, captured.generation(), saved) !=
                    MappedJournalState::current) {
                lease.release();
                seal_exclusion.release();
                return rebuild(unit);
            }
            input.make_durable();
            auto candidate = Space::open(context.folder, admission.spec, mapped::Access::rebuilding,
                                         context.boot, context.uuids);
            auto activation = candidate.prepare_activation(selected.head());
            candidate.make_candidate_durable(activation);
            if (!selected.lineage().predecessor) {
                throw DatabaseRefused(Refusal::lineage_mismatch, unit);
            }
            WorkingBinding::confirm_predecessor(candidate, activation, context.folder,
                                                inspected.selection,
                                                *selected.lineage().predecessor);
            admission.access = mapped::Access::reader;
            admission.spec.initial_availability = mapped::Availability::ready;
            admitted.insert_or_assign(unit, admission);
            if (isolated.promote_current(unit.uuid(), admission.opened) !=
                Factory::Promotion::made_current) {
                throw DatabaseRefused(Refusal::rebuilding, unit);
            }
            std::pair<UnitAdmission, std::optional<Engine>> result{std::move(admission), {}};
            if (candidate.activate(std::move(activation)) != Space::Activation::ready) {
                throw DatabaseRefused(Refusal::rebuilding, unit);
            }
            activated(unit);
            try {
                std::lock_guard held(retained->mutex_);
                const auto route = retained->open_->make_shared();
                if (route.route == files::DowngradeRoute::non_atomic &&
                    catalog.inspect(unit, Access::read_only).choice.root !=
                        selected.identity().file) {
                    throw DatabaseRefused(Refusal::files_replaced, unit);
                }
            } catch (...) {
                throw NativePublicationFailure(std::current_exception());
            }
            upgrade.finished = true;
            return result;
        }

        std::optional<std::pair<UnitAdmission, std::optional<Engine>>> frozen_restart(UnitId unit) {
            if constexpr (!std::same_as<Space, mapped::SegmentFiles<MappedTraits>>) {
                static_cast<void>(unit);
                return {};
            } else {
                using Frozen = mapped::FrozenReplay<MappedTraits>;
                using Physical = mapped::PhysicalRecovery<MappedTraits>;
                auto inspected = catalog.inspect(unit);
                if (inspected.choice.need == WorkingNeed::incompatible_format) {
                    return {};
                }
                const mapped::RootSnapshot *observed = nullptr;
                if (inspected.choice.root) {
                    const auto found =
                        std::ranges::find_if(inspected.snapshots, [&](const auto &item) {
                            return item.identity().file == inspected.choice.root;
                        });
                    if (found != inspected.snapshots.end()) {
                        observed = &*found;
                    }
                }
                if (!observed && inspected.snapshots.size() == 1) {
                    observed = &inspected.snapshots.front();
                }
                if (!observed || observed->lineage().phase != mapped::RootPhase::active) {
                    return {};
                }
                const auto requested_layout = requested_replay_tree_layout(context.options, unit);
                if (requested_layout && *requested_layout != observed->tree_layout()) {
                    return {};
                }
                const auto naming = catalog::NamingContext{
                    context.stem, {context.database, unit, observed->common().parents}};
                const auto original_root = inspected.selection.lookup(observed->identity().file);
                if (original_root.state != catalog::LookupState::found || !original_root.metadata) {
                    throw DatabaseRefused(Refusal::files_replaced, unit, observed->identity().file);
                }
                auto old = WorkingBinding::open_predecessor(context.folder, *observed, naming,
                                                            inspected.selection, context.boot,
                                                            context.uuids);
                std::vector<mapped::SegmentCertificate> certificates;
                try {
                    certificates = old.certificates();
                } catch (const mapped::DatabaseRefused &error) {
                    if (error.reason() == mapped::Refusal::damaged ||
                        error.reason() == mapped::Refusal::wrong_length) {
                        return {};
                    }
                    throw;
                }
                if (certificates.empty()) {
                    return {};
                }
                const auto newest = std::ranges::max_element(
                    certificates, {}, [](const auto &item) { return item.seal.generation; });
                const auto damaged = Frozen::damaged_members(old, certificates);
                const bool repairing = !damaged.empty();
                const auto selected = repairing
                                          ? std::ranges::find(certificates, damaged.front(),
                                                              &mapped::SegmentCertificate::number)
                                          : newest;
                const auto &origin = repairing ? selected->opened : selected->sealing;
                const bool genesis = !origin.replay && unit != context.root;
                if (!origin.replay && !genesis) {
                    return {};
                }
                std::optional<engine::UnitDefinition> birth;
                if (genesis) {
                    if (observed->common().parents.empty()) {
                        throw DatabaseRefused(Refusal::lineage_mismatch, unit);
                    }
                    auto parent = factory->open(observed->common().parents.front().uuid());
                    auto parent_view = parent.latest_checked();
                    birth =
                        engine::UnitMetadata<Storage>::child_definition(parent_view, unit.uuid());
                    if (!birth) {
                        return {};
                    }
                    if (!std::ranges::equal(birth->links, observed->common().parents, {},
                                            &core::ParentLink::parent, &UnitId::uuid)) {
                        throw DatabaseRefused(Refusal::lineage_mismatch, unit);
                    }
                }
                ExclusiveOpen upgrade(*this);
                const auto retained = upgrade.retained;
                auto lease = authority.unit(context.database, unit);
                auto maintenance =
                    authority.unit(context.database, unit, catalog::LockPurpose::maintenance);
                auto seal_exclusion =
                    authority.unit(context.database, unit, catalog::LockPurpose::seal_job);
                const auto proof = lease.proof_handle();
                // Revalidate the exact control after namespace/writer admission.
                const auto fresh = catalog.inspect(unit);
                if (fresh.choice.need == WorkingNeed::incompatible_format) {
                    return {};
                }
                const auto root = fresh.selection.lookup(observed->identity().file);
                if (root.state != catalog::LookupState::found || !root.metadata ||
                    root.metadata->physical != original_root.metadata->physical) {
                    throw DatabaseRefused(Refusal::files_replaced, unit, observed->identity().file);
                }
                auto replay = std::make_shared<Frozen>(
                    repairing ? Frozen::repair(old, *selected, certificates)
                              : Frozen::restart(old, *selected, certificates));
                typename Factory::Native::PrivateSpaces spaces{
                    [replay] { return replay->space(); },
                    [replay] { return replay->writer_space(); },
                    [replay](const Space &space) { return replay->checkpoint(space); }};
                const auto chain = fresh.selection.journal_chain(unit);
                UnitAdmission admission{observed->unit_spec(naming), chain.front().journal,
                                        Opened::rebuilt, mapped::Access::rebuilding};
                auto isolated = private_factory(admission, std::move(spaces));
                auto [storage, before] = isolated.admit_checked(admission);
                const auto represented_before = represented(before);
                if ((represented_before ? std::optional(mapped_replay_anchor(*represented_before))
                                        : std::nullopt) != origin.represented) {
                    throw DatabaseRefused(Refusal::journal_mismatch, unit);
                }
                const auto boundary =
                    origin.replay ? std::optional(recovery_anchor(*origin.replay)) : std::nullopt;
                const auto pending_limits = context.options.journal_pending_limits;
                auto reader = journal::JournalReader<File>::open(
                    context.folder.open(admission.journal.name, {files::FileAccess::read_only}),
                    pending_limits);
                const JournalPublication cut{boundary ? boundary->before
                                                      : reader.beginning_position(),
                                             boundary ? boundary->previous : std::nullopt};
                reader.verify_position(cut.before, cut.previous);
                if (boundary) {
                    auto exact = journal::JournalReader<File>::open_from(
                        context.folder.open(admission.journal.name, {files::FileAccess::read_only}),
                        boundary->before, pending_limits);
                    bool own_found = false;
                    const auto checked = exact.for_each_record_stream_prefix(
                        [&](const journal::CommitSummary &transaction, const auto &) {
                            if (own_found) {
                                return;
                            }
                            if (transaction.id != boundary->own) {
                                throw DatabaseRefused(Refusal::journal_mismatch, unit);
                            }
                            own_found = true;
                        });
                    if (checked.end == journal::JournalEnd::damaged) {
                        throw journal::JournalDamaged(checked.found, checked.good_end);
                    }
                    if (!own_found) {
                        throw DatabaseRefused(Refusal::journal_mismatch, unit);
                    }
                } else if (!before.empty() || origin.represented) {
                    throw DatabaseRefused(Refusal::not_trusted, unit);
                }
                const auto descriptor = before.empty()
                                            ? std::optional<engine::UnitDescriptor>{}
                                            : engine::UnitMetadata<Storage>::read(before);
                if (descriptor && !descriptor->definition.links.empty()) {
                    auto parent = factory->open(descriptor->definition.links.front().parent);
                    auto parent_view = parent.latest_checked();
                    const auto adopted =
                        engine::UnitMetadata<Storage>::child_definition(parent_view, unit.uuid());
                    if (!adopted) {
                        return {};
                    } // Legacy metadata requires explicit full-source birth proof.
                    if (*adopted != descriptor->definition) {
                        throw DatabaseRefused(Refusal::lineage_mismatch, unit);
                    }
                }
                const auto version =
                    descriptor ? descriptor->version()
                    : birth
                        ? birth->birth()
                        : core::Version::compose({unit.uuid(), core::ChangeNumber::before_first()});
                auto seeds = replay_seeds();
                seeds.units.push_back({unit, cut, version, before.empty() && unit == context.root});
                const auto checkpoint =
                    [unit,
                     before](UnitId requested,
                             core::ChangeNumber revision) -> std::optional<typename Storage::View> {
                    if (requested == unit) {
                        auto current = std::optional(before);
                        while (current && !current->empty()) {
                            const auto row = engine::UnitMetadata<Storage>::require(*current);
                            if (row.change == revision) {
                                return current;
                            }
                            if (row.change < revision) {
                                break;
                            }
                            current = current->previous();
                        }
                    }
                    return {};
                };
                seeds.checkpoint =
                    [checkpoint](UnitId requested,
                                 core::ChangeNumber revision) -> std::optional<core::Version> {
                    if (auto view = checkpoint(requested, revision)) {
                        return engine::UnitMetadata<Storage>::require(*view).version();
                    }
                    return {};
                };
                seeds.observations = [checkpoint](UnitId requested, core::ChangeNumber revision)
                    -> std::optional<engine::capture::Frontier> {
                    if (auto view = checkpoint(requested, revision)) {
                        return engine::UnitMetadata<Storage>::frontier(*view);
                    }
                    return {};
                };
                seeds.adopted = [before, descriptor, birth, unit](
                                    UnitId child) mutable -> std::optional<engine::UnitDefinition> {
                    if (child == unit && descriptor) {
                        return descriptor->definition;
                    }
                    if (child == unit && birth) {
                        return birth;
                    }
                    if (before.empty()) {
                        return {};
                    }
                    if constexpr (requires {
                                      engine::UnitMetadata<Storage>::child_definition(before,
                                                                                      child.uuid());
                                  }) {
                        return engine::UnitMetadata<Storage>::child_definition(before,
                                                                               child.uuid());
                    } else {
                        return {};
                    }
                };
                const auto make_owner = [&] {
                    if (!genesis) {
                        return owner(unit, storage, before, isolated);
                    }
                    Engine database(context.database.uuid(), isolated);
                    auto root_storage = isolated.open(context.root.uuid());
                    auto root_view = root_storage.latest_checked();
                    database.adopt(std::move(root_storage), std::move(root_view));
                    for (const auto &link : birth->links) {
                        database.ensure_required_unit(link.parent);
                    }
                    return database;
                };
                Engine validation_owner = make_owner();
                RawReceiver validation(validation_owner, NativeMarkEncoding{},
                                       before.empty() && !genesis ? Engine::ReplayMode::fresh
                                                                  : Engine::ReplayMode::catch_up,
                                       Engine::ChildReplayPolicy::adoption_only);
                const auto dependencies = [&validation](const auto &header) {
                    auto result = validation.required_dependencies(header);
                    if (header.source) {
                        for (const auto point : header.source->layers()) {
                            if (std::ranges::find(result, point) == result.end()) {
                                result.push_back(point);
                            }
                        }
                    }
                    return result;
                };
                const auto lookup = [folder = context.folder, selection = fresh.selection,
                                     limits = context.options.replay_decode_limits,
                                     paging = replay_paging(), pending_limits](UnitId wanted) mutable {
                    auto required = selection.journal_chain(wanted);
                    auto journal = required.front().journal;
                    auto file = folder.open(journal.name, {files::FileAccess::read_only});
                    return NativeReplayInput<File>{std::move(journal), std::move(file), limits,
                                                   pending_limits, paging};
                };
                const std::array requested{unit};
                NativeReplayPlan plan(context.root,
                                      unit == context.root ? std::span<const UnitId>{}
                                                           : std::span<const UnitId>(requested),
                                      lookup, dependencies, std::move(seeds));
                plan.validate();
                std::vector<Lease> external;
                for (const auto required : plan.units()) {
                    if (required != unit) {
                        external.push_back(authority.unit(context.database, required));
                    }
                }
                for (const auto required : plan.units()) {
                    const auto &known = plan.known_file(required);
                    if (plan.cut(required) == NativeReplayCut::required_prefix) {
                        const auto &prefix = plan.prefix(required);
                        if (!prefix) {
                            throw RecoveryRefused(RecoveryFault::missing_dependencies);
                        }
                        auto proof_reader = journal::JournalReader<File>::open(
                            context.folder.open(known.name, {files::FileAccess::read_only}),
                            pending_limits);
                        proof_reader.verify_position(prefix->end, prefix->own);
                    }
                    auto durable = context.folder.open(known.name, {files::FileAccess::read_write});
                    if (durable.physical() != known.physical) {
                        throw DatabaseRefused(Refusal::files_replaced, required, known.header.file);
                    }
                    durable.sync();
                }
                auto input =
                    source(admission.journal, proof, represented_before, nullptr, true, cut);
                input.prepare();
                input.make_durable();
                old.mark_rebuilding();
                GYLDAN_LOG_INFO(logger, "recovery.phase", "phase", Point::rebuild_started, "handle",
                                (unit).uuid().text());
                context.observer.reached(Point::rebuild_started, unit);
                ReplayScope replay_scope(*this, unit, plan);
                auto borrowed = isolated.borrow_writing(unit.uuid(), proof);
                RawReceiver receiver(make_owner(), NativeMarkEncoding{},
                                     before.empty() && !genesis ? Engine::ReplayMode::fresh
                                                                : Engine::ReplayMode::catch_up,
                                     Engine::ChildReplayPolicy::adoption_only);
                if (genesis) {
                    GYLDAN_LOG_INFO(logger, "recovery.phase", "phase", Point::applying_change,
                                    "handle", (unit).uuid().text());
                    context.observer.reached(Point::applying_change, unit);
                    receiver.initialize_required_unit(*birth);
                }
                bool repair_complete =
                    repairing && !selected->sealing.replay && genesis &&
                    replay->checkpoint(replay->space())->generation() == selected->seal.generation;
                plan.for_each([&](const NativeReplayEffects &change, const auto &) {
                    if (change.header().journal_handle != unit.uuid() || repair_complete) {
                        return;
                    }
                    GYLDAN_LOG_INFO(logger, "recovery.phase", "phase", Point::applying_change,
                                    "handle", (unit).uuid().text());
                    context.observer.reached(Point::applying_change, unit);
                    change.apply(receiver);
                    if (repairing && selected->sealing.replay &&
                        change.header().transaction == selected->sealing.replay->own()) {
                        repair_complete = true;
                    }
                });
                static_cast<void>(receiver.finish());
                replay->verify_and_rebind();
                drain_seals();
                if (repairing) {
                    if (!repair_complete) {
                        throw DatabaseRefused(Refusal::journal_mismatch, unit);
                    }
                    GYLDAN_LOG_INFO(logger, "recovery.phase", "phase", Point::old_files_marked,
                                    "handle", (unit).uuid().text());
                    context.observer.reached(Point::old_files_marked, unit);
                    static_cast<void>(replay->repair_target());
                    activated(unit);
                    {
                        std::lock_guard held(retained->mutex_);
                        static_cast<void>(retained->open_->make_shared());
                    }
                    upgrade.finished = true;
                    throw FrozenRepairMade{};
                }
                const auto final = *replay->checkpoint(replay->space());
                auto token = Physical::prepare(old, replay->space(), final, selected->common.file,
                                               context.uuids.next());
                token.make_candidate_durable();
                token.retire_old_durable();
                replay->install_suffix();
                GYLDAN_LOG_INFO(logger, "recovery.phase", "phase", Point::old_files_marked,
                                "handle", (unit).uuid().text());
                context.observer.reached(Point::old_files_marked, unit);
                admission.access = mapped::Access::reader;
                admission.spec.initial_availability = mapped::Availability::ready;
                std::optional<std::pair<UnitAdmission, std::optional<Engine>>> result;
                catalog::Catalog<catalog::CatalogTraits<Folder>> writer(context.folder,
                                                                        mapped::kind_readers());
                const auto inventory = writer.scan();
                const auto installed = writer.replace_file(
                    inventory, context.database, observed->identity().file,
                    [&](File &destination, const catalog::KnownFile &known) {
                        if (known.physical != token.expected_physical()) {
                            throw DatabaseRefused(Refusal::files_replaced, unit, known.header.file);
                        }
                        token.write_control_to(destination);
                        auto bound = token.control_space(destination);
                        typename Factory::Native::PrivateSpaces returning{
                            [bound] { return bound; }, [bound] { return bound; },
                            [final](const Space &) { return std::optional(final); }};
                        initialise(std::pair{unit, std::move(returning)});
                        auto [restored, captured] = factory->admit_checked(admission);
                        auto engine = owner(unit, restored, captured, *factory);
                        admitted.insert_or_assign(unit, admission);
                        if (factory->promote_current(unit.uuid(), Opened::rebuilt) !=
                            Factory::Promotion::made_current) {
                            throw DatabaseRefused(Refusal::rebuilding, unit);
                        }
                        result.emplace(admission, std::move(engine));
                    });
                if (installed.outcome != files::Replacement::replaced || !result) {
                    throw DatabaseRefused(Refusal::rebuilding, unit);
                }
                activated(unit);
                try {
                    std::lock_guard held(retained->mutex_);
                    static_cast<void>(retained->open_->make_shared());
                } catch (...) {
                    throw NativePublicationFailure(std::current_exception());
                }
                upgrade.finished = true;
                return result;
            }
        }

        auto full_replay_plan(UnitId selected_unit, const DiscoverySelection<Folder> &selected) {
            const auto pending_limits = context.options.journal_pending_limits;
            const auto lookup = [folder = context.folder, selected,
                                 limits = context.options.replay_decode_limits,
                                 paging = replay_paging(), pending_limits](UnitId unit) mutable {
                auto chain = selected.journal_chain(unit);
                auto journal = chain.front().journal;
                auto file = folder.open(journal.name, {files::FileAccess::read_only});
                return NativeReplayInput<File>{std::move(journal), std::move(file), limits,
                                               pending_limits, paging};
            };
            auto receiver = std::make_shared<RawReceiver>(
                Engine(context.database.uuid(), *factory), NativeMarkEncoding{},
                Engine::ReplayMode::fresh, Engine::ChildReplayPolicy::adoption_only);
            const auto dependencies = [receiver](const auto &header) {
                return receiver->required_dependencies(header);
            };
            const std::array requested{selected_unit};
            NativeReplayPlan plan(context.root,
                                  selected_unit == context.root
                                      ? std::span<const UnitId>{}
                                      : std::span<const UnitId>(requested),
                                  lookup, dependencies, replay_seeds());
            plan.validate();
            return plan;
        }

        std::pair<UnitAdmission, std::optional<Engine>> rebuild(UnitId selected_unit) {
            if (selected_unit != context.root) {
                const auto selection =
                    Discovery(context.folder).select(DatabaseSelector::by_id(context.database));
                const auto journal = selection.journal_chain(selected_unit).front().journal;
                std::vector<UnitId> missing;
                for (const auto parent : journal.header.parents) {
                    if (catalog.inspect(parent).choice.action != WorkingAction::use_current) {
                        missing.push_back(parent);
                    }
                }
                if (!missing.empty()) {
                    // Validate the selected child's adoption and all required revisions before
                    // rebuilding a parent. Each parent rebuild owns its own namespace exclusion.
                    static_cast<void>(full_replay_plan(selected_unit, selection));
                    for (const auto parent : missing) {
                        static_cast<void>(open_unit(parent, {}));
                    }
                }
            }
            for (;;) {
                try {
                    if (auto recovered = frozen_restart(selected_unit)) {
                        return std::move(*recovered);
                    }
                    break;
                } catch (const FrozenRepairMade
                             &) { /* Reclassify fresh physical members under fresh authority. */
                }
            }
            ExclusiveOpen upgrade(*this);
            const auto retained = upgrade.retained;
            std::optional<Lease> format_exclusion;
            const auto inspected = catalog.inspect(selected_unit);
            if (inspected.choice.need == WorkingNeed::incompatible_format) {
                format_exclusion.emplace(authority.format(context.database));
            }
            auto selected =
                Discovery(context.folder).select(DatabaseSelector::by_id(context.database));
            const auto pending_limits = context.options.journal_pending_limits;
            auto plan = full_replay_plan(selected_unit, selected);
            auto units = plan.units();
            auto locks = authority.units_ordered(context.database, units);
            std::vector<Lease> maintenance;
            for (const auto unit : units) {
                maintenance.push_back(
                    authority.unit(context.database, unit, catalog::LockPurpose::maintenance));
            }
            auto seal_exclusion =
                authority.unit(context.database, selected_unit, catalog::LockPurpose::seal_job);
            const auto *old = replay_predecessor(inspected);
            const auto capacity = old ? old->capacity() : segment_size(context.options);
            static_cast<void>(rebuild_tree_layout(selected_unit, old, capacity));
            // All selected logical inputs are valid before any Journal.prepare
            // truncation/checkpoint or old/candidate derived-file mutation.
            for (const auto unit : units) {
                auto proof = std::make_shared<Proof>(locks.for_unit(unit));
                const auto &known = plan.known_file(unit);
                if (plan.cut(unit) == NativeReplayCut::required_prefix) {
                    proof->check_exclusive();
                    const auto &prefix = plan.prefix(unit);
                    if (!prefix) {
                        throw RecoveryRefused(RecoveryFault::missing_dependencies);
                    }
                    auto reader = journal::JournalReader<File>::open(
                        context.folder.open(known.name, {files::FileAccess::read_only}),
                        pending_limits);
                    reader.verify_position(prefix->end, prefix->own);
                    auto durable = context.folder.open(known.name, {files::FileAccess::read_write});
                    if (durable.physical() != known.physical) {
                        throw DatabaseRefused(Refusal::files_replaced, unit, known.header.file);
                    }
                    durable.sync();
                } else {
                    auto input = source(known, proof, {}, nullptr, true);
                    input.prepare();
                    input.make_durable();
                }
            }
            initialise();
            admitted.clear();
            ReplayScope replay(*this, selected_unit, plan);
            rebuilding = true;
            for (const auto unit : units) {
                proofs.emplace(unit, std::make_shared<Proof>(locks.for_unit(unit)));
            }
            auto recovered = [&]() -> std::optional<Engine> {
                if (selected_unit == context.root && !plan.prefix(selected_unit)) {
                    // A validated empty journal can rebuild its physical
                    // working set without publishing model initialization.
                    const engine::UnitDefinition empty{selected_unit.uuid(), {}, {}};
                    static_cast<void>(prepare_replay(empty));
                    return std::nullopt;
                }
                Engine database(context.database.uuid(), *factory);
                if (selected_unit != context.root) {
                    const auto root_admission = catalog.current(context.root, Access::read_only);
                    auto [root_storage, root_view] = factory->admit_checked(root_admission);
                    database.adopt(std::move(root_storage), std::move(root_view));
                    const auto &child = plan.child_proof(selected_unit);
                    if (!child) {
                        throw DatabaseRefused(Refusal::lineage_mismatch, selected_unit);
                    }
                    for (const auto &link : child->links) {
                        database.ensure_required_unit(link.parent);
                    }
                }
                RawReceiver receiver(database, NativeMarkEncoding{},
                                     selected_unit == context.root ? Engine::ReplayMode::fresh
                                                                   : Engine::ReplayMode::catch_up,
                                     Engine::ChildReplayPolicy::adoption_only);
                if (selected_unit != context.root) {
                    const auto &child = *plan.child_proof(selected_unit);
                    auto parent = factory->open(child.parent.uuid());
                    auto parent_view = parent.latest_checked();
                    const auto parent_metadata = engine::UnitMetadata<Storage>::require(parent_view);
                    const auto children =
                        engine::UnitMetadata<Storage>::children_metadata(parent_view).children;
                    const auto found = std::ranges::find(children, selected_unit.uuid());
                    if (found == children.end()) {
                        throw DatabaseRefused(Refusal::lineage_mismatch, selected_unit);
                    }
                    const auto ordinal =
                        static_cast<std::size_t>(std::distance(children.begin(), found)) + 1;
                    const engine::UnitDefinition definition{selected_unit.uuid(), child.links,
                                                            parent_metadata.definition.label + "." +
                                                                std::to_string(ordinal)};
                    receiver.initialize_required_unit(definition);
                }
                plan.for_each([&](const NativeReplayEffects &change, const auto &) {
                    if (change.header().journal_handle != selected_unit.uuid()) {
                        return;
                    }
                    GYLDAN_LOG_INFO(logger, "recovery.phase", "phase", Point::applying_change,
                                    "handle", UnitId::from_uuid(change.header().journal_handle).uuid().text());
                    context.observer.reached(Point::applying_change,
                                             UnitId::from_uuid(change.header().journal_handle));
                    change.apply(receiver);
                    // A capacity retry can replace the whole mapping. Once this
                    // publication succeeds, seal earlier work under the same
                    // exclusion before retaining another generation of mappings.
                    if (seal_work.size() > 1) {
                        drain_seals();
                        seal_work.clear();
                    }
                });
                return receiver.finish();
            }();
            drain_seals();
            for (auto &[unit, candidate] : candidates) {
                static_cast<void>(unit);
                const auto current = candidate.space.snapshot();
                candidate.activation.emplace(candidate.space.prepare_activation(current.head()));
                candidate.space.make_candidate_durable(*candidate.activation);
            }
            // Retire only derived files proved owned by the selected unit,
            // after its complete private replacement is validated and durable.
            // A failure here leaves the ready bit unreleased for later repair.
            for (auto &[unit, candidate] : candidates) {
                for (const auto &file : candidate.orphans) {
                    if (context.folder.physical(file.name) != file.physical) {
                        throw DatabaseRefused(Refusal::files_replaced, unit, file.header.file);
                    }
                    context.folder.remove(file.name);
                }
            }
            for (auto &[unit, candidate] : candidates) {
                static_cast<void>(unit);
                if (candidate.predecessor) {
                    candidate.predecessor->mark_replaced_durable(*candidate.activation);
                }
            }
            GYLDAN_LOG_INFO(logger, "recovery.phase", "phase", Point::old_files_marked, "handle",
                            (selected_unit).uuid().text());
            context.observer.reached(Point::old_files_marked, selected_unit);
            // Allocate/copy every returning and cached admission before ready
            // becomes visible. Promotion itself changes only local guards.
            for (auto &[unit, candidate] : candidates) {
                auto current = candidate.admission;
                current.access = mapped::Access::reader;
                current.spec.initial_availability = mapped::Availability::ready;
                admitted.insert_or_assign(unit, std::move(current));
                if (factory->promote_current(unit.uuid(), Opened::rebuilt) !=
                    Factory::Promotion::made_current) {
                    throw DatabaseRefused(Refusal::rebuilding, unit);
                }
            }
            std::pair<UnitAdmission, std::optional<Engine>> result{admitted.at(selected_unit),
                                                                   std::move(recovered)};
            for (auto &[unit, candidate] : candidates) {
                if (candidate.space.activate(std::move(*candidate.activation)) !=
                    Space::Activation::ready) {
                    throw DatabaseRefused(Refusal::rebuilding, unit);
                }
            }
            activated(selected_unit);
            try {
                std::lock_guard held(retained->mutex_);
                const auto route = retained->open_->make_shared();
                if (route.route == files::DowngradeRoute::non_atomic) {
                    const auto current = catalog.inspect(selected_unit, Access::read_only);
                    if (current.choice.root !=
                        candidates.at(selected_unit).space.root_identity().file) {
                        throw DatabaseRefused(Refusal::files_replaced, selected_unit);
                    }
                }
            } catch (...) {
                // Native activation is already complete. A later OS lock
                // downgrade failure must never be represented as rollback.
                throw NativePublicationFailure(std::current_exception());
            }
            upgrade.finished = true;
            return result;
        }
    };

  public:
    static Result open(Context supplied) {
        if (supplied.access == Access::read_write) {
            core::require_outside_migration_callback();
        }
        if (const auto layout = supplied.options.default_tree_layout;
            layout && (supplied.access == Access::read_only || !layout->valid())) {
            throw core::ValueError(core::ValueFault::invalid_tree_layout);
        }
        for (const auto &entry : supplied.options.replay_tree_layouts) {
            if (supplied.access == Access::read_only || !entry.second.valid()) {
                throw core::ValueError(core::ValueFault::invalid_tree_layout);
            }
        }
        if (!supplied.process) {
            throw core::StateError(core::StateFault::no_provider);
        }
        if (!supplied.control) {
            supplied.control = std::make_shared<Control>(supplied.access, supplied.process);
        }
        supplied.control->check_new_handle();
        if (supplied.access == Access::read_write) {
            static_cast<void>(segment_size(supplied.options));
        }
        auto resources = std::shared_ptr<Resources>(new Resources(supplied.process));
        auto state = std::make_shared<State>(std::move(supplied), resources);
        resources->controller_ = state;
        resources->sealing_ = [weak = std::weak_ptr<State>(state)] {
            const auto owner = weak.lock();
            return owner && owner->executor ? owner->executor->failures()
                                            : std::vector<SealingFailure>{};
        };
        resources->discard_writer_ = [weak = std::weak_ptr<State>(state)] {
            if (const auto owner = weak.lock(); owner && owner->factory) {
                auto &registry = *owner->factory->state_;
                std::lock_guard held(registry.mutex);
                for (const auto &[unit, entry] : registry.units) {
                    static_cast<void>(unit);
                    entry->native.discard_retained_writer();
                }
            }
        };
        if (state->context.access == Access::read_write) {
            resources->open_.emplace(state->authority.open(state->context.database));
        } else {
            try {
                resources->format_reader_.emplace(
                    state->authority.format_reader(state->context.database));
            } catch (const files::NotFound &) {
                throw DatabaseRefused(Refusal::not_trusted, state->context.root);
            }
        }
        static_cast<void>(state->inspect_lifecycle(true));
        state->initialise();
        auto opened = state->open_unit(state->context.root, {});
        auto engine = [&] {
            if (opened.second) {
                return std::move(*opened.second);
            }
            try {
                return State::read_derived([&] {
                    auto [root, captured] = state->factory->admit_checked(opened.first);
                    return state->owner(state->context.root, root, captured, *state->factory);
                });
            } catch (const typename State::DerivedRepair &) {
                throw DatabaseRefused(Refusal::not_trusted, state->context.root);
            }
        }();
        state->exposed = true;
        return {*state->factory, std::move(engine), opened.first.opened, std::move(resources)};
    }
};

} // namespace gyldan::shared
