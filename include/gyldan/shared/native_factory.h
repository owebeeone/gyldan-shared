// Native storage assembly for Engine. Catalog candidates never grant adoption;
// only Engine's committed unit metadata does so.
#pragma once
#include <algorithm>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string_view>
#include <utility>
#include <vector>
#include <gyldan/core/migration.h>
#include <gyldan/engine/unit_metadata.h>
#include <gyldan/shared/commit_notification.h>
#include <gyldan/shared/journal_router.h>
#include <gyldan/shared/native_store.h>
#include <gyldan/shared/publication_work.h>
#include <gyldan/shared/recovery.h>
#include <gyldan/shared/unit_files.h>
#include <gyldan/shared/structural_publication.h>
#include <gyldan/shared/commit_notification.h>

namespace gyldan::shared {

// The working-set controller supplies only a validated selection. It owns boot,
// lineage, seal, rebuild and recovery decisions; this registry does not guess.
struct UnitAdmission {
    mapped::UnitSpec spec;
    catalog::KnownFile journal;
    Opened opened = Opened::as_found;
    mapped::Access access = mapped::Access::reader;
};

template <class MappedTraits, files::ProcessSource Process, Watch Observer, class WorkingBinding>
class NativeOpen;

template <class MappedTraits = mapped::MappedTraits<>,
          files::ProcessSource Process = files::SystemProcess, Watch Observer = NoWatch,
          class WorkingBinding = NativeWorkingSetBinding<MappedTraits>>
class NativeFactory {
  public:
    using Native = NativeUnitStorage<MappedTraits, Process, WorkingBinding>;
    using Folder = typename Native::Folder;
    using Space = typename Native::Space;
    using AuthorityType = typename Native::AuthorityType;
    using Lease = typename Native::Lease;
    using Proof = typename Native::Proof;
    using Control = SessionControl<Process>;
    using Binding = JournalBinding<Folder, Proof, Process>;
    enum class Promotion { made_current, unknown_unit, unavailable };

    struct Context {
        Folder folder;
        catalog::DatabaseId database;
        catalog::DatabaseStem stem;
        std::shared_ptr<const Process> process;
        typename MappedTraits::boot boot;
        typename MappedTraits::uuids uuids;
        std::shared_ptr<Control> session;
        Options options{};
        Observer observer{};
        std::optional<catalog::UnitId> root_unit{};
        std::function<engine::capture::Frontier(const core::Version &)> replay_observations{};
        std::function<UnitAdmission(core::Uuid)> admission{};
        std::function<void(core::Uuid, std::shared_ptr<Proof>)> before_write{};
        std::function<void()> retirement{};
        std::function<std::optional<UnitAdmission>(const engine::UnitDefinition &)> preparation{};
        std::function<void(core::Uuid, Space)> publication_space{};
        // Admission and ownership happen before durability. Each actual
        // candidate has its own completion ticket, including capacity retries.
        std::function<std::shared_ptr<PublicationWork>(core::Uuid, Space)> publication_work{};
        std::function<std::optional<typename Native::PrivateSpaces>(const mapped::UnitSpec &)>
            private_spaces{};
        std::function<typename Native::View(core::Uuid, const Native *)> migration_assessment{};
        bool retain_root_writer = false;
        bool retain_overlay_writer = false;
        // Only providers with a lifecycle authority may opt into leased
        // admission. The callback reads current Main under the admission gate.
        std::function<void(core::Uuid)> check_access{};
        bool structural_publication = false;
        bool settle_publication = false;
        std::function<void(catalog::UnitId)> drain_seals{};
        std::function<bool(core::Uuid)> retired{};
    };

  private:
    friend class NativeOpen<MappedTraits, Process, Observer, WorkingBinding>;

    using Publication = detail::StructuralJournal<Folder, Process>;

    struct Registered {
        std::shared_ptr<Proof> writer;
        detail::StructuralIntent intent;
        std::optional<Publication> recovery;

        Registered(std::shared_ptr<Proof> proof, detail::StructuralIntent record)
            : writer(std::move(proof)), intent(std::move(record)) {}

        // Engine owns registration outside its writer scope. Settle only
        // after releasing the publisher, in the same order as cold recovery.
        ~Registered() {
            writer.reset();
            if (recovery) {
                try {
                    recovery->resolve(intent);
                } catch (...) {
                    // Main still owns the pending proof. A failed takeover
                    // cannot change the already reported publication outcome.
                }
            }
        }
    };

    struct Entry {
        Native native;
        catalog::KnownFile journal;
        Opened opened;
        std::optional<engine::UnitDefinition> prepared;
        std::optional<Lease> creation_lease;
        std::weak_ptr<Proof> borrowed_writer;
        bool private_rebuild = false;
        std::weak_ptr<Registered> registered;
        std::mutex mutex;

        Entry(Native storage, catalog::KnownFile input, Opened disposition,
              std::optional<engine::UnitDefinition> definition = {},
              std::optional<Lease> lease = {})
            : native(std::move(storage)), journal(std::move(input)), opened(disposition),
              prepared(std::move(definition)), creation_lease(std::move(lease)) {}
    };

    struct State {
        Context context;
        AuthorityType authority;
        std::mutex mutex;
        std::map<core::Uuid, std::shared_ptr<Entry>> units;
        std::set<core::Uuid> draining;

        void require_active(core::Uuid unit) const {
            if (draining.contains(unit)) {
                throw DatabaseRefused(Refusal::busy, catalog::UnitId::from_uuid(unit));
            }
        }

        std::shared_ptr<Lease> acquire_access(catalog::UnitId unit) {
            if (!context.check_access) {
                return {};
            }
            if (context.session->access() == Access::read_only) {
                auto gate = authority.admission_reader(context.database, unit);
                context.check_access(unit.uuid());
                return std::make_shared<Lease>(authority.access(context.database, unit));
            }
            auto gate = authority.admission(context.database, unit);
            context.check_access(unit.uuid());
            return std::make_shared<Lease>(authority.access(context.database, unit));
        }

        std::function<std::shared_ptr<Entry>(core::Uuid)> migration_callback_admission;

        // A rotating workload must not pin writable mappings for every past bucket.
        std::weak_ptr<Entry> last_overlay;

        void remember_overlay(const std::shared_ptr<Entry> &entry) noexcept {
            try {
                std::lock_guard held(mutex);
                if (auto previous = last_overlay.lock(); previous && previous != entry) {
                    previous->native.discard_retained_writer();
                }
                last_overlay = entry;
            } catch (...) {
                // Cache housekeeping cannot change an already published commit.
            }
        }

        explicit State(Context input)
            : context(std::move(input)), authority(context.folder, *context.process) {}
    };

    std::shared_ptr<State> state_;

    static Context checked(Context input) {
        if (!input.process || !input.session) {
            throw core::StateError(core::StateFault::no_provider);
        }
        if (input.session->access() == Access::read_write) {
            static_cast<void>(segment_size(input.options));
        }
        input.session->check_new_handle();
        return input;
    }

    void validate(const UnitAdmission &admitted) const {
        const auto &owner = admitted.spec.naming.handle;
        const auto &header = admitted.journal.header;
        if (owner.database != state_->context.database || header.database != owner.database ||
            header.unit != owner.unit || header.parents != owner.parents ||
            header.kind != catalog::FileKind::journal() ||
            header.role != (owner.parents.empty() ? catalog::FileRole::root_journal
                                                  : catalog::FileRole::unit_journal)) {
            throw DatabaseRefused(Refusal::journal_mismatch, owner.unit, header.file);
        }
        if (admitted.journal.metadata.check != catalog::KindCheck::good) {
            throw DatabaseRefused(admitted.journal.metadata.check == catalog::KindCheck::unsupported
                                      ? Refusal::unsupported_format
                                      : Refusal::journal_damaged,
                                  owner.unit, header.file);
        }
        verify_journal_header(state_->context.folder, admitted.journal);
    }

    std::shared_ptr<Entry> find(core::Uuid unit) const {
        std::lock_guard held(state_->mutex);
        state_->require_active(unit);
        const auto found = state_->units.find(unit);
        return found == state_->units.end() ? nullptr : found->second;
    }

    std::shared_ptr<Entry> ensure(core::Uuid unit) const {
        if (auto existing = find(unit)) {
            return existing;
        }
        if (core::in_migration_callback()) {
            const auto &admit = state_->migration_callback_admission;
            if (!admit) {
                throw core::StateError(core::StateFault::migration_scan_incomplete);
            }
            return admit(unit);
        }
        if (!state_->context.admission) {
            throw core::KeyError(core::KeyFault::unknown_instance);
        }
        auto selected = state_->context.admission(unit);
        if (selected.spec.naming.handle.unit.uuid() != unit) {
            throw DatabaseRefused(Refusal::lineage_mismatch, catalog::UnitId::from_uuid(unit));
        }
        return admit_entry(std::move(selected));
    }

    static typename Native::View admission_view(const Native &native) {
        auto view = native.latest_checked();
        static_cast<void>(view.generation());
        static_cast<void>(engine::ModelLayout<Native>::publication(view));
        if (!view.empty()) {
            static_cast<void>(engine::UnitMetadata<Native>::read(view));
        }
        return view;
    }

    std::shared_ptr<Entry> admit_entry(UnitAdmission admitted,
                                       std::optional<Native> verified_reader = {},
                                       std::optional<typename Native::View> *captured = nullptr,
                                       const mapped::ReadInventory *observed = nullptr) const {
        state_->context.session->check_new_handle();
        if (state_->context.session->access() == Access::read_only &&
            admitted.access != mapped::Access::reader) {
            throw core::StateError(core::StateFault::read_only);
        }
        validate(admitted);
        const auto unit = admitted.spec.naming.handle.unit.uuid();
        const auto checked_existing = [&](std::shared_ptr<Entry> existing,
                                          const catalog::KnownFile &journal) {
            if (existing->native.spec().set != admitted.spec.set) {
                throw DatabaseRefused(Refusal::files_replaced, admitted.spec.naming.handle.unit);
            }
            if (existing->native.spec().tree_layout != admitted.spec.tree_layout) {
                throw DatabaseRefused(Refusal::journal_mismatch, admitted.spec.naming.handle.unit);
            }
            if (existing->journal.physical != journal.physical ||
                existing->journal.header.file != journal.header.file) {
                throw detail::StorageReplaced(admitted.spec.naming.handle.unit,
                                              journal.header.file);
            }
            if (captured) {
                captured->emplace(admission_view(existing->native));
            }
            return existing;
        };
        if (auto existing = find(unit)) {
            return checked_existing(std::move(existing), admitted.journal);
        }
        auto access = state_->acquire_access(admitted.spec.naming.handle.unit);
        auto &supplied = state_->context;
        auto native = verified_reader
                          ? std::move(*verified_reader)
                          : Native(supplied.folder, admitted.spec, *supplied.process, supplied.boot,
                                   supplied.uuids, admitted.access,
                                   supplied.private_spaces ? supplied.private_spaces(admitted.spec)
                                                           : std::nullopt, std::move(access),
                                   observed);
        if (captured) {
            captured->emplace(admission_view(native));
        }
        auto entry = std::make_shared<Entry>(std::move(native), std::move(admitted.journal),
                                             admitted.opened);
        std::unique_lock held(state_->mutex);
        state_->require_active(unit);
        auto [where, inserted] = state_->units.emplace(unit, entry);
        if (!inserted) {
            auto existing = where->second;
            held.unlock();
            return checked_existing(std::move(existing), entry->journal);
        }
        if (entry->native.spec().naming.handle.parents.empty()) {
            if (supplied.root_unit && *supplied.root_unit != catalog::UnitId::from_uuid(unit)) {
                state_->units.erase(where);
                throw DatabaseRefused(Refusal::role_conflict, catalog::UnitId::from_uuid(unit));
            }
            supplied.root_unit = catalog::UnitId::from_uuid(unit);
        }
        return where->second;
    }

    auto descriptor(const std::shared_ptr<Entry> &entry) const {
        auto view = entry->native.latest_checked();
        auto found = engine::UnitMetadata<Native>::read(view);
        if (!found || found->database_uuid != state_->context.database.uuid() ||
            found->definition.id != entry->native.spec().naming.handle.unit.uuid()) {
            throw DatabaseRefused(Refusal::not_trusted, entry->native.spec().naming.handle.unit);
        }
        const auto &parents = entry->native.spec().naming.handle.parents;
        if (!std::ranges::equal(parents, found->definition.links, {}, &catalog::UnitId::uuid,
                                &core::ParentLink::parent)) {
            throw DatabaseRefused(Refusal::lineage_mismatch,
                                  entry->native.spec().naming.handle.unit);
        }
        return *found;
    }

    void require_adopted(const std::shared_ptr<Entry> &entry, std::set<core::Uuid> &visited) const {
        const auto definition = descriptor(entry).definition;
        if (!visited.insert(definition.id).second) {
            throw DatabaseRefused(Refusal::lineage_cycle,
                                  catalog::UnitId::from_uuid(definition.id));
        }
        if (definition.links.empty()) {
            if (!state_->context.root_unit ||
                *state_->context.root_unit != catalog::UnitId::from_uuid(definition.id)) {
                throw DatabaseRefused(Refusal::lineage_mismatch,
                                      catalog::UnitId::from_uuid(definition.id));
            }
            return;
        }
        auto parent = ensure(definition.links.front().parent);
        require_adopted(parent, visited);
        auto parent_view = parent->native.latest_checked();
        const auto adopted =
            engine::UnitMetadata<Native>::child_definition(parent_view, definition.id);
        if (!adopted) {
            throw core::KeyError(core::KeyFault::unknown_instance);
        }
        if (*adopted != definition) {
            throw DatabaseRefused(Refusal::lineage_mismatch,
                                  catalog::UnitId::from_uuid(definition.id));
        }
    }

  public:
    class Storage {
        friend class NativeFactory;
        std::shared_ptr<State> owner_;
        std::shared_ptr<Entry> entry_;
        std::optional<typename Native::View> assessment_;

        Storage(std::shared_ptr<State> owner, std::shared_ptr<Entry> entry)
            : owner_(std::move(owner)), entry_(std::move(entry)) {}

        Storage(std::shared_ptr<State> owner, typename Native::View assessment)
            : owner_(std::move(owner)), assessment_(std::move(assessment)) {}

      public:
        using InternId = typename Native::InternId;
        using KeyView = typename Native::KeyView;
        using Bytes = typename Native::Bytes;
        using Row = typename Native::Row;
        using Record = typename Native::Record;
        using View = typename Native::View;

        class Writer {
            std::shared_ptr<State> owner_;
            std::shared_ptr<Entry> entry_;
            std::unique_ptr<typename Native::Writer> native_;
            bool overlay_;

            template <class Function> decltype(auto) use(Function &&action) {
                owner_->context.session->check_write();
                try {
                    return std::invoke(std::forward<Function>(action));
                } catch (const files::IoError &) {
                    owner_->context.session->mark_stale();
                    throw;
                }
            }

          public:
            using FreshRow = typename Native::FreshRow;
            using InternResult = typename Native::InternResult;

            Writer(std::shared_ptr<State> owner, std::shared_ptr<Entry> entry,
                   std::unique_ptr<typename Native::Writer> native, bool overlay = false)
                : owner_(std::move(owner)), entry_(std::move(entry)), native_(std::move(native)),
                  overlay_(overlay) {}

            auto find_intern(KeyView key) {
                return use([&] { return native_->find_intern(key); });
            }

            auto interned(InternId id) {
                return use([&] { return native_->interned(id); });
            }

            auto get(KeyView key) {
                return use([&] { return native_->get(key); });
            }

            auto first_at_or_after(KeyView key) {
                return use([&] { return native_->first_at_or_after(key); });
            }

            template <class Visit> void for_prefix(KeyView key, Visit &&visit) {
                use([&] { native_->for_prefix(key, std::forward<Visit>(visit)); });
            }

            auto intern(KeyView key) {
                return use([&] { return native_->intern(key); });
            }

            auto intern_batch(std::span<const KeyView> keys) {
                return use([&] { return native_->intern_batch(keys); });
            }

            void put(KeyView key, Bytes value) {
                use([&] { native_->put(key, value); });
            }

            void put_fresh(std::vector<FreshRow> rows) {
                use([&] { native_->put_fresh(std::move(rows)); });
            }

            bool erase(KeyView key) {
                return use([&] { return native_->erase(key); });
            }

            void record(engine::RecordNumber number, Bytes value) {
                use([&] { native_->record(number, value); });
            }

            void abort() {
                native_->abort();
            }

            auto proof_handle() const {
                return native_->proof_handle();
            }

            Space &space() {
                return native_->space();
            }

            template <class Apply> void prepare_stream(Apply &&apply) {
                use([&] {
                    native_->prepare_stream(std::forward<Apply>(apply),
                                            owner_->context.options.transaction_memory_bytes);
                });
            }

            template <class Hook> View commit(Hook &&before_visible) {
                return use([&] {
                    struct Completion {
                        std::shared_ptr<PublicationWork> work;
                        void finish() noexcept {
                            if (work) {
                                work->finished();
                                work.reset();
                            }
                        }
                        ~Completion() {
                            finish();
                        }
                    } completion;
                    std::optional<mapped::ReplayAnchor> anchor;
                    if (const auto publication =
                            engine::ModelLayout<Native>::publication(*native_)) {
                        const auto prior = JournalPublication::decode(publication->prior);
                        const auto previous =
                            prior.previous ? std::optional<base::Uuid>(prior.previous->uuid())
                                           : std::nullopt;
                        anchor = mapped::ReplayAnchor::from_bytes(prior.before.encode(),
                                                                  publication->attempt, previous);
                    }
                    native_->stage_replay_anchor(std::move(anchor));
                    owner_->context.observer.reached(Point::state_built,
                                                     entry_->native.spec().naming.handle.unit);
                    auto view = native_->commit_with_space(
                        std::forward<Hook>(before_visible), [&](Space &candidate) {
                            completion.finish();
                            if (owner_->context.publication_work) {
                                completion.work = owner_->context.publication_work(
                                    entry_->native.spec().naming.handle.unit.uuid(), candidate);
                            }
                            if (owner_->context.publication_space) {
                                owner_->context.publication_space(
                                    entry_->native.spec().naming.handle.unit.uuid(), candidate);
                            }
                        });
                    if (overlay_) {
                        owner_->remember_overlay(entry_);
                    }
                    // Signal only after the mapped state is visible to readers.
                    detail::notify_commit(entry_->native.spec().naming.handle.unit.uuid());
                    try {
                        owner_->context.observer.reached(Point::state_visible,
                                                         entry_->native.spec().naming.handle.unit);
                    } catch (...) {
                        owner_->context.session->mark_stale();
                        throw NativePublicationFailure(std::current_exception());
                    }
                    return view;
                });
            }

            View commit() {
                return commit([] {});
            }
        };

        View latest() const {
            owner_->context.session->check_read();
            return assessment_ ? *assessment_ : entry_->native.latest();
        }

        View latest_checked() const {
            owner_->context.session->check_read();
            return assessment_ ? *assessment_ : entry_->native.latest_checked();
        }

        std::unique_ptr<Writer> begin() {
            return begin_admitted(nullptr);
        }

      private:
        bool journals_current(const Entry &parent) const noexcept {
            try {
                verify_journal_header(owner_->context.folder, parent.journal);
                verify_journal_header(owner_->context.folder, entry_->journal);
                return true;
            } catch (...) {
                // Repeat full admission for classification, recovery or session retirement.
                return false;
            }
        }

        std::unique_ptr<Writer> begin_admitted(Lease *admitted, const Entry *parent = nullptr) {
            core::require_outside_migration_callback();
            if (assessment_) {
                throw core::StateError(core::StateFault::read_only);
            }
            owner_->context.session->check_write();
            if (owner_->context.check_access) {
                // A full rebuild already checked lifecycle under exclusive
                // open and unit locks. Other borrows still need a fresh check.
                std::shared_ptr<Proof> rebuild;
                if (!admitted) {
                    std::lock_guard held(entry_->mutex);
                    if (entry_->private_rebuild) {
                        rebuild = entry_->borrowed_writer.lock();
                    }
                }
                const auto unit = entry_->native.spec().naming.handle.unit.uuid();
                if (!rebuild) {
                    owner_->context.check_access(unit);
                }
                {
                    std::lock_guard guard(owner_->mutex);
                    owner_->require_active(unit);
                }
                if (rebuild) {
                    auto native = entry_->native.begin_borrowing(std::move(rebuild));
                    return std::make_unique<Writer>(owner_, entry_, std::move(native));
                }
            }
            try {
                bool overlay = false;
                auto native = [&]() -> std::unique_ptr<typename Native::Writer> {
                    std::unique_lock held(entry_->mutex);
                    if (auto borrowed = entry_->borrowed_writer.lock(); borrowed && !admitted) {
                        held.unlock();
                        return entry_->native.begin_borrowing(std::move(borrowed));
                    }
                    overlay = parent && !entry_->creation_lease && !admitted;
                    auto lease = [&] {
                        if (admitted) {
                            return std::move(*admitted);
                        }
                        if (entry_->creation_lease) {
                            auto lease = std::move(*entry_->creation_lease);
                            entry_->creation_lease.reset();
                            return lease;
                        }
                        return owner_->authority.unit(owner_->context.database,
                                                      entry_->native.spec().naming.handle.unit);
                    }();
                    held.unlock();
                    const auto unit = entry_->native.spec().naming.handle.unit;
                    if (owner_->context.check_access) {
                        // Close the gap between the early check and writer ownership.
                        owner_->context.check_access(unit.uuid());
                    }
                    const bool retain =
                        overlay || (owner_->context.retain_root_writer &&
                                    entry_->native.spec().naming.handle.parents.empty());
                    auto retained = retain ? entry_->native.take_retained_writer(
                                                 lease.held_lock(),
                                                 owner_->context.options.journal_pending_limits)
                                           : std::nullopt;
                    if (retained && overlay && !journals_current(*parent)) {
                        retained.reset();
                    }
                    if (!retained && owner_->context.before_write) {
                        owner_->context.before_write(unit.uuid(), lease.proof_handle());
                    }
                    owner_->context.session->check_write();
                    return entry_->native.begin_with(std::move(lease), retain, std::move(retained));
                }();
                return std::make_unique<Writer>(owner_, entry_, std::move(native), overlay);
            } catch (const files::IoError &) {
                throw;
            }
        }

      public:
        Native native() const {
            if (assessment_) {
                throw core::StateError(core::StateFault::read_only);
            }
            return entry_->native;
        }
    };

    explicit NativeFactory(Context context)
        : state_(std::make_shared<State>(checked(std::move(context)))) {}

    void check_handle_access(core::Uuid id) const {
        if (state_->context.check_access) {
            state_->context.check_access(id);
        }
    }

    bool retired(core::Uuid unit) const {
        return state_->context.retired && state_->context.retired(unit);
    }

    std::optional<Lease> reserve_close(core::Uuid unit) const {
        if (structural_enabled() && unit == root_uuid()) {
            return structural_journal().reserve_close();
        }
        return {};
    }

    core::Uuid mark_deleted(core::Uuid unit) const {
        check_write();
        const auto operation = structural_journal().mark_deleted(unit);
        try {
            state_->context.observer.reached(Point::deletion_durable, catalog::UnitId::from_uuid(unit));
        } catch (...) {
            // Delivery of a hint cannot change a confirmed deletion.
        }
        detail::notify_commit(unit);
        return operation;
    }

    bool remove_deleted(core::Uuid unit) const {
        check_write();
        return structural_journal().remove_deleted(unit, [&] {
            state_->context.observer.reached(Point::deletion_file_removed,
                                             catalog::UnitId::from_uuid(unit));
        });
    }

    bool structural_enabled() const {
        return state_->context.structural_publication;
    }

    using Protocol = detail::StructuralJournal<Folder, Process>;

    Protocol structural_journal() const {
        const auto &context = state_->context;
        if (!structural_enabled() || !context.check_access || !context.root_unit) {
            throw DatabaseRefused(Refusal::unsupported_format);
        }
        std::map<core::Uuid, catalog::KnownFile> journals;
        {
            std::lock_guard held(state_->mutex);
            for (const auto &[id, entry] : state_->units) {
                journals.emplace(id, entry->journal);
            }
        }
        return Protocol(context.folder, context.database, context.root_unit->uuid(),
                        std::move(journals), *context.process);
    }

    using HeldUnits = typename AuthorityType::OrderedLeases;
    // An entry is null when that step of the operation needed no other writer.
    using HeldWriters = std::span<const HeldUnits *const>;
    using StructuralRegistration =
        std::function<void(core::Uuid, const core::Record &, HeldWriters)>;

    StructuralRegistration
    reserve_structure(core::Uuid publisher, const detail::StructuralSet &dependencies) const {
        check_write();
        auto protocol = structural_journal();
        auto reservation = std::make_shared<typename Protocol::Reservation>(
            protocol.reserve(dependencies));
        return [factory = *this, publisher, protocol = std::move(protocol),
                reservation = std::move(reservation), ticket = std::shared_ptr<Registered>{}]
               (core::Uuid attempt, const core::Record &record, HeldWriters writers) mutable {
            if (!reservation) {
                throw AuthorityRefused(AuthorityFault::released);
            }
            auto entry = factory.ensure(publisher);
            auto binding = factory.journal_binding(publisher);
            ticket = std::make_shared<Registered>(
                binding.proof, detail::StructuralIntent::from(publisher, attempt, record));
            std::optional<Proof> main;
            for (const auto *held : writers) {
                if (held && !main) {
                    main = held->find(catalog::UnitId::from_uuid(factory.root_uuid()));
                }
            }
            protocol.register_locked(*reservation, ticket->intent, *ticket->writer,
                                     factory.state_->context.check_access, main);
            {
                std::lock_guard held(entry->mutex);
                entry->registered = ticket;
            }
            reservation.reset();
            if (factory.state_->context.settle_publication) {
                ticket->recovery.emplace(std::move(protocol));
            }
        };
    }

    // After a durable fence, release only this registry's ownership.
    // Existing operations and pinned views keep their mapped contexts.
    void drain(core::Uuid unit) const {
        static_cast<void>(state_->context.session->phase());
        auto idle = state_->authority.idle_writer(state_->context.database,
                                                  catalog::UnitId::from_uuid(unit));
        std::shared_ptr<Entry> entry;
        {
            std::lock_guard held(state_->mutex);
            if (!state_->context.check_access ||
                state_->context.root_unit == catalog::UnitId::from_uuid(unit)) {
                throw DatabaseRefused(Refusal::unsupported_format, catalog::UnitId::from_uuid(unit));
            }
            state_->draining.insert(unit);
            if (auto node = state_->units.extract(unit)) {
                entry = std::move(node.mapped());
            }
        }
        if (state_->context.drain_seals) {
            state_->context.drain_seals(catalog::UnitId::from_uuid(unit));
        }
        if (entry) {
            entry->native.discard_retained_writer();
        }
    }

    bool read_only() const {
        return state_->context.session->access() == Access::read_only;
    }

    std::shared_ptr<Control> control() const noexcept {
        return state_->context.session;
    }

    Promotion promote_current(core::Uuid unit, Opened disposition) const noexcept {
        try {
            static_cast<void>(state_->context.session->phase());
            std::lock_guard held(state_->mutex);
            const auto found = state_->units.find(unit);
            if (found == state_->units.end()) {
                return Promotion::unknown_unit;
            }
            found->second->native.make_current();
            found->second->opened = disposition;
            return Promotion::made_current;
        } catch (...) {
            return Promotion::unavailable;
        }
    }

    void check_write() const {
        state_->context.session->check_write();
    }

    // Engine already holds the publishing writer. Reserve the other units
    // without opening their storage or granting anyone a borrowed writer.
    typename AuthorityType::OrderedLeases
    reserve_migration_units(std::span<const core::Uuid> units) const {
        core::require_outside_migration_callback();
        check_write();
        std::vector<catalog::UnitId> ids;
        ids.reserve(units.size());
        for (const auto unit : units) {
            ids.push_back(catalog::UnitId::from_uuid(unit));
        }
        return state_->authority.units_ordered(state_->context.database, ids);
    }

    // Engine supplies the adopted links. Only a direct overlay of the public
    // root has a complete journal chain that we can check with these two entries.
    auto begin(Storage &storage, const engine::UnitDefinition &definition) const {
        if (state_->context.retain_overlay_writer && storage.owner_ == state_ && storage.entry_ &&
            definition.links.size() == 1 &&
            definition.links.front().mode == core::HandleMode::overlay) {
            const auto &handle = storage.entry_->native.spec().naming.handle;
            const auto parent = definition.links.front().parent;
            if (handle.unit.uuid() == definition.id && handle.parents.size() == 1 &&
                handle.parents.front().uuid() == parent) {
                if (const auto root = find(parent);
                    root && root->native.spec().naming.handle.parents.empty()) {
                    return storage.begin_admitted(nullptr, root.get());
                }
            }
        }
        return storage.begin();
    }

    auto begin_birth(core::Uuid owner, std::span<const core::Uuid> units) const {
        auto storage = open(owner);
        auto leases = reserve_migration_units(units);
        auto lease = leases.take(catalog::UnitId::from_uuid(owner));
        auto writer = storage.begin_admitted(&lease);
        return std::pair(std::move(writer), std::move(leases));
    }

    void check_new_handle() const {
        state_->context.session->check_new_handle();
    }

    void mark_stale() const noexcept {
        state_->context.session->mark_stale();
    }

    void ready(const engine::UnitDefinition &, const typename Native::View &) const {
        // Fresh native files already have ready availability; Engine calls
        // this only once complete bootstrap/adoption is visible. Rebuilding
        // sets must be activated by their separately admitted controller.
        state_->context.session->check_new_handle();
    }

    // Engine calls this only after destroying/aborting private writers. It
    // retires capabilities without releasing retained mapped read ownership.
    void retire_writing() const noexcept {
        try {
            static_cast<void>(
                state_->context.session->phase()); // process check before cleanup/callbacks
            {
                std::lock_guard held(state_->mutex);
                for (const auto &[id, entry] : state_->units) {
                    static_cast<void>(id);
                    std::lock_guard unit_held(entry->mutex);
                    entry->creation_lease.reset();
                    entry->native.discard_retained_writer();
                }
            }
            if (state_->context.retirement) {
                state_->context.retirement();
            }
        } catch (...) { /* Retirement cannot replace the primary failure. */
        }
    }

    class Borrowing {
        friend class NativeFactory;
        std::shared_ptr<Entry> entry_;
        std::shared_ptr<Proof> proof_;

        Borrowing(std::shared_ptr<Entry> entry, std::shared_ptr<Proof> proof)
            : entry_(std::move(entry)), proof_(std::move(proof)) {}

      public:
        Borrowing(const Borrowing &) = delete;
        Borrowing &operator=(const Borrowing &) = delete;
        Borrowing(Borrowing &&) noexcept = default;
        Borrowing &operator=(Borrowing &&) = delete;

        ~Borrowing() {
            try {
                // A recovery callback can fork while this scoped borrowing
                // exists. Check the proof before touching a copied mutex.
                if (entry_ && proof_ && proof_->status() != files::LockStatus::inherited) {
                    std::lock_guard held(entry_->mutex);
                    entry_->borrowed_writer.reset();
                    entry_->private_rebuild = false;
                }
            } catch (...) { /* Failed identity checks grant no cleanup authority. */
            }
        }
    };

    Borrowing borrow_writing(core::Uuid unit, std::shared_ptr<Proof> proof) const {
        return borrow_writing(unit, std::move(proof), false);
    }

  private:
    Borrowing borrow_writing(core::Uuid unit, std::shared_ptr<Proof> proof,
                             bool private_rebuild) const {
        state_->context.session->check_write();
        if (!proof) {
            throw AuthorityRefused(AuthorityFault::released);
        }
        proof->check_exclusive();
        if (proof->database() != state_->context.database ||
            proof->unit() != catalog::UnitId::from_uuid(unit) ||
            proof->purpose() != AuthorityPurpose::unit_writer) {
            throw AuthorityRefused(AuthorityFault::wrong_purpose);
        }
        const auto entry = ensure(unit);
        std::lock_guard held(entry->mutex);
        if (!entry->borrowed_writer.expired()) {
            throw core::StateError(core::StateFault::transaction_open);
        }
        entry->borrowed_writer = proof;
        entry->private_rebuild = private_rebuild;
        return Borrowing(entry, std::move(proof));
    }

  public:
    core::Uuid root_uuid() const {
        static_cast<void>(state_->context.session->phase());
        std::lock_guard held(state_->mutex);
        return state_->context.root_unit ? state_->context.root_unit->uuid()
                                         : state_->context.database.uuid();
    }

    Storage admit(UnitAdmission selected) const {
        return Storage(state_, admit_entry(std::move(selected)));
    }

  private:
    std::pair<Storage, typename Native::View>
    admit_checked(UnitAdmission selected, const mapped::ReadInventory *observed = nullptr) const {
        std::optional<typename Native::View> captured;
        auto entry = admit_entry(std::move(selected), {}, &captured, observed);
        return {Storage(state_, std::move(entry)), std::move(*captured)};
    }

  public:
    Storage prepare(const engine::UnitDefinition &definition,
                    std::optional<base::TreeLayout> layout = {}) const {
        state_->context.session->check_write();
        if (layout && !layout->valid()) {
            throw core::ValueError(core::ValueFault::invalid_tree_layout);
        }
        if (definition.links.empty()) {
            std::lock_guard held(state_->mutex);
            if (state_->context.root_unit && state_->context.root_unit->uuid() != definition.id) {
                throw DatabaseRefused(Refusal::lineage_mismatch,
                                      catalog::UnitId::from_uuid(definition.id));
            }
        }
        if (auto existing = find(definition.id)) {
            std::lock_guard held(existing->mutex);
            if ((layout && *layout != existing->native.spec().tree_layout) ||
                !std::ranges::equal(definition.links, existing->native.spec().naming.handle.parents,
                                    {}, &core::ParentLink::parent, &catalog::UnitId::uuid)) {
                throw DatabaseRefused(Refusal::lineage_mismatch,
                                      catalog::UnitId::from_uuid(definition.id));
            }
            auto view = existing->native.latest_checked();
            const auto metadata = engine::UnitMetadata<Native>::read(view);
            if ((existing->prepared && *existing->prepared != definition) ||
                (metadata && metadata->definition != definition)) {
                throw DatabaseRefused(Refusal::lineage_mismatch,
                                      catalog::UnitId::from_uuid(definition.id));
            }
            if (!existing->prepared) {
                existing->prepared = definition;
            }
            return Storage(state_, std::move(existing));
        }
        auto &context = state_->context;
        if (context.preparation) {
            try {
                if (auto selected = context.preparation(definition)) {
                    if (selected->spec.naming.handle.unit.uuid() != definition.id) {
                        throw DatabaseRefused(Refusal::lineage_mismatch,
                                              catalog::UnitId::from_uuid(definition.id));
                    }
                    static_cast<void>(admit_entry(std::move(*selected)));
                    return prepare(definition, layout);
                }
            } catch (const files::IoError &) {
                context.session->mark_stale();
                throw;
            }
        }
        std::vector<catalog::UnitId> parents;
        for (const auto &link : definition.links) {
            parents.push_back(catalog::UnitId::from_uuid(link.parent));
        }
        const catalog::NamingContext naming{
            context.stem,
            {context.database, catalog::UnitId::from_uuid(definition.id), std::move(parents)}};
        auto options = context.options;
        if (layout) {
            options.tree_layout = *layout;
        }
        if (!Native::layout_fits(options.tree_layout, segment_size(options))) {
            throw core::ValueError(core::ValueFault::invalid_tree_layout);
        }
        try {
            auto access = state_->acquire_access(naming.handle.unit);
            auto lease = state_->authority.unit(context.database, naming.handle.unit);
            UnitFiles<Space, Folder, typename MappedTraits::boot, typename MappedTraits::uuids,
                      Observer>
                files(context.folder, context.boot, context.uuids, context.observer);
            // Fresh empty creation is a ready interrupted-creation candidate.
            // Engine metadata/bootstrap and parent adoption control visibility.
            // Replacement candidates are admitted by the rebuilding controller.
            auto made = files.create(naming, lease.proof(), options, mapped::Availability::ready);
            catalog::Catalog<catalog::CatalogTraits<Folder>> catalog(context.folder,
                                                                     discovery_kind_readers());
            const auto inventory = catalog.scan();
            const auto *database = inventory.database(context.database);
            const auto journal =
                database && made.journal.file ? database->find(*made.journal.file) : std::nullopt;
            if (!journal) {
                throw DatabaseRefused(Refusal::journal_missing, naming.handle.unit);
            }
            auto private_spaces =
                context.private_spaces ? context.private_spaces(made.spec) : std::nullopt;
            auto entry = std::make_shared<Entry>(
                Native(context.folder, made.spec, *context.process, context.boot, context.uuids,
                       mapped::Access::reader, std::move(private_spaces), std::move(access)),
                *journal, Opened::as_found, definition, std::optional<Lease>(std::move(lease)));
            std::lock_guard held(state_->mutex);
            state_->require_active(definition.id);
            auto [where, inserted] = state_->units.emplace(definition.id, entry);
            if (!inserted) {
                throw core::WriterBusy(definition.id);
            }
            if (definition.links.empty()) {
                context.root_unit = naming.handle.unit;
            }
            return Storage(state_, where->second);
        } catch (const files::IoError &) {
            context.session->mark_stale();
            throw;
        }
    }

    Storage make(const engine::UnitDefinition &definition,
                 std::optional<base::TreeLayout> layout = {}) const {
        return prepare(definition, layout);
    }

    std::optional<Storage> lookup_root(std::string_view name) const {
        state_->context.session->check_new_handle();
        std::optional<catalog::UnitId> root;
        {
            std::lock_guard held(state_->mutex);
            root = state_->context.root_unit;
        }
        if (!root) {
            return std::nullopt;
        }
        auto entry = find(root->uuid());
        if (!entry) {
            if (!state_->context.admission) {
                return std::nullopt;
            }
            entry = ensure(root->uuid());
        }
        auto view = entry->native.latest_checked();
        const auto metadata = engine::UnitMetadata<Native>::read(view);
        if (!metadata) {
            return std::nullopt;
        }
        const auto known = descriptor(entry);
        if (!known.definition.links.empty() || known.definition.label != name) {
            throw core::KeyError(core::KeyFault::unknown_instance);
        }
        return Storage(state_, entry);
    }

    Storage open(core::Uuid unit) const {
        state_->context.session->check_new_handle();
        if (state_->context.check_access) {
            state_->context.check_access(unit);
        }
        const auto entry = ensure(unit);
        std::set<core::Uuid> visited;
        require_adopted(entry, visited);
        return Storage(state_, entry);
    }

    // Engine proves adoption against the captured parent registry. The storage
    // carries only this view and cannot install an entry or acquire a writer.
    Storage open_for_migration_assessment(core::Uuid unit) const {
        state_->context.session->check_new_handle();
        if (state_->context.check_access) {
            state_->context.check_access(unit);
        }
        const auto entry = find(unit);
        if (state_->context.migration_assessment) {
            auto captured = state_->context.migration_assessment(unit, entry ? &entry->native : nullptr);
            return Storage(state_, std::move(captured));
        }
        if (!entry) {
            throw core::StateError(core::StateFault::migration_scan_incomplete);
        }
        return Storage(state_, entry->native.latest_checked());
    }

    engine::capture::Frontier replay_frontier(const core::Version &capture) const {
        if (!state_->context.replay_observations) {
            throw RecoveryRefused(RecoveryFault::missing_dependencies);
        }
        return state_->context.replay_observations(capture);
    }

    Binding journal_binding(core::Uuid unit) const {
        state_->context.session->check_write();
        const auto entry = ensure(unit);
        std::shared_ptr<Proof> proof;
        {
            std::lock_guard held(entry->mutex);
            proof = entry->borrowed_writer.lock();
        }
        if (!proof) {
            proof = entry->native.active_proof();
        }
        auto retained = entry->native.active_journal(proof);
        Binding binding{state_->context.folder, entry->journal.name, proof,
                        state_->context.process, std::move(retained)};
        if (structural_enabled()) {
            binding.check_structure = [entry, proof, unit](core::Uuid attempt,
                                                           const core::Record &record) {
                proof->check_exclusive();
                std::lock_guard held(entry->mutex);
                const auto registered = entry->registered.lock();
                if (!registered || registered->writer != proof ||
                    registered->intent != detail::StructuralIntent::from(unit, attempt, record)) {
                    throw AuthorityRefused(AuthorityFault::wrong_purpose);
                }
            };
        }
        return binding;
    }

    std::vector<UnitOpened> opened() const {
        static_cast<void>(state_->context.session->phase());
        std::lock_guard held(state_->mutex);
        std::vector<UnitOpened> result;
        for (const auto &[id, entry] : state_->units) {
            result.push_back({catalog::UnitId::from_uuid(id), entry->opened});
        }
        return result;
    }
};
} // namespace gyldan::shared
