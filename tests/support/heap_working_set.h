// Ordinary-heap implementation of Shared's working-set collaborator. Journals,
// discovery and authority still use the actual Files MemoryFolder providers.
// Public Mapped DTOs describe lifecycle values; no mapped format is fabricated.
#pragma once
#include <map>
#include <memory>
#include <mutex>
#include <utility>
#include <gyldan/shared/native_open.h>
#include "heap_space.h"

namespace gyldan::shared::test_support {
class HeapWorkingSpace {
  public:
    using context = HeapSpace::context;
    using Located = HeapSpace::Located;
    enum class Activation { ready, replaced, consumed, not_durable, changed, missing_predecessor };

  private:
    struct State {
        // PhysicalFile identities remain meaningful while their folder/domain
        // is pinned. Keeping only the identity lets a later MemoryFolders world
        // reuse its allocator address and alias an unrelated incarnation.
        files::MemoryFolder folder;
        HeapSpace heap;
        mapped::UnitSpec spec;
        catalog::CommonHeader common;
        files::BootIdentity boot;
        files::BootIdentity current_boot;
        mapped::RootLineage lineage;
        std::optional<mapped::RootHead> head;
        std::optional<mapped::RootHead> pending_head;
        std::optional<mapped::ReplayAnchor> staged_anchor;
        bool private_use;
        std::mutex mutex;

        State(files::MemoryFolder owner, mapped::UnitSpec selected, catalog::CommonHeader header,
              files::BootIdentity current)
            : folder(std::move(owner)), heap(HeapSpace::database(selected.capacity)),
              spec(std::move(selected)), common(std::move(header)), boot(current),
              current_boot(current),
              private_use(spec.initial_availability == mapped::Availability::rebuilding) {
            heap.set_boot(current);
            heap.record_boot();
            lineage.incarnation = spec.incarnation;
            lineage.predecessor = spec.predecessor;
            lineage.phase = private_use ? mapped::RootPhase::prepared : mapped::RootPhase::active;
            if (private_use) {
                heap.mark_rebuilding();
            }
        }
    };

    struct Registry {
        std::mutex mutex;
        std::map<std::pair<files::PhysicalFile, WorkingSetId>, std::shared_ptr<State>> incarnations;
        std::map<context *, std::weak_ptr<State>> contexts;
    };

    static Registry &registry() {
        static Registry value;
        return value;
    }

    std::shared_ptr<State> state_;

    // Pins retain unit access like a mapped context. The static registry holds
    // only State, so closing the last user still releases the access lease.
    std::shared_ptr<const void> owner_;

    explicit HeapWorkingSpace(std::shared_ptr<State> state, std::shared_ptr<const void> access = {})
        : state_(std::move(state)), owner_(state_) {
        if (access) {
            owner_ = std::make_shared<std::pair<std::shared_ptr<State>, std::shared_ptr<const void>>>(
                state_, std::move(access));
        }
    }

    static std::shared_ptr<State> state(context *pointer) {
        auto &table = registry();
        std::lock_guard held(table.mutex);
        const auto found = table.contexts.find(pointer);
        if (found == table.contexts.end()) {
            throw DatabaseRefused(Refusal::not_trusted);
        }
        auto result = found->second.lock();
        if (!result) {
            throw DatabaseRefused(Refusal::not_trusted);
        }
        return result;
    }

    static files::PhysicalFile journal_identity(files::MemoryFolder folder,
                                                const mapped::UnitSpec &spec) {
        auto selected =
            Discovery(folder).select(DatabaseSelector::by_id(spec.naming.handle.database));
        return selected.journal_chain(spec.naming.handle.unit).front().journal.physical;
    }

    static mapped::RootIdentity identity(const State &value) {
        return {value.common.database, value.common.unit, value.spec.set, value.common.file};
    }

    static std::uint64_t word(generations::PublicationAddress address) noexcept {
        std::uint64_t result = 0;
        for (const auto byte : address.bytes()) {
            result = (result << 8) | byte;
        }
        return result;
    }

  public:
    static constexpr bool sealing_supported = true;

    template <class Boot, class Uuids>
    static HeapWorkingSpace create_unit(files::MemoryFolder folder, mapped::UnitSpec spec,
                                        Boot boot, Uuids uuids) {
        const auto journal = journal_identity(folder, spec);
        catalog::CommonHeader common{catalog::FileKind::root(),
                                     {catalog::MajorVersion::of(1), catalog::MinorVersion::of(0)},
                                     catalog::CommonVersion::current(),
                                     spec.naming.handle.database,
                                     FileId::from_uuid(uuids.next()),
                                     spec.naming.handle.unit,
                                     catalog::FileRole::unit_root,
                                     catalog::Coordinates::root(spec.set),
                                     spec.naming.handle.parents,
                                     {}};
        auto owned = std::make_shared<State>(std::move(folder), std::move(spec), std::move(common),
                                             boot.current());
        {
            auto &table = registry();
            std::lock_guard held(table.mutex);
            const auto key = std::pair{journal, owned->spec.set};
            if (table.incarnations.contains(key)) {
                throw DatabaseRefused(Refusal::role_conflict, owned->common.unit);
            }
            table.contexts.insert_or_assign(owned->heap.context_handle(), owned);
            table.incarnations.emplace(key, owned);
        }
        HeapWorkingSpace result(owned);
        const auto initial = generations::Snapshot<HeapSpace>::candidate(owned->heap);
        owned->head = mapped::RootHead{
            mapped::HeadSequence::first(), initial.address(), initial.generation(), {}};
        if (!owned->private_use) {
            owned->lineage.intent = owned->head;
        }
        return result;
    }

    template <class Boot, class Uuids>
    static HeapWorkingSpace open(files::MemoryFolder folder, const mapped::UnitSpec &spec,
                                 mapped::Access access, Boot boot, Uuids,
                                 std::shared_ptr<const void> access_lease = {}) {
        const auto physical = journal_identity(folder, spec);
        auto &table = registry();
        std::lock_guard held(table.mutex);
        const auto found = table.incarnations.find({physical, spec.set});
        if (found == table.incarnations.end()) {
            throw mapped::DatabaseRefused(mapped::Refusal::missing);
        }
        auto owned = found->second;
        if (owned->spec.capacity != spec.capacity ||
            owned->common.unit != spec.naming.handle.unit) {
            throw mapped::DatabaseRefused(mapped::Refusal::damaged);
        }
        std::lock_guard lifecycle(owned->mutex);
        owned->current_boot = boot.current();
        owned->heap.set_boot(owned->current_boot);
        if (access != mapped::Access::rebuilding &&
            owned->heap.availability() != mapped::Availability::ready) {
            throw mapped::DatabaseRefused(mapped::Refusal::rebuilding);
        }
        return HeapWorkingSpace(std::move(owned), std::move(access_lease));
    }

    template <class Boot, class Uuids>
    static HeapWorkingSpace open_control(files::MemoryFolder folder, const mapped::UnitSpec &spec,
                                         const catalog::KnownFile &, mapped::Access access,
                                         Boot boot, Uuids uuids) {
        return open(std::move(folder), spec, access, std::move(boot), std::move(uuids));
    }

    static std::vector<HeapWorkingSpace> all(files::MemoryFolder folder, DatabaseId database,
                                             UnitId unit) {
        auto selected = Discovery(folder).select(DatabaseSelector::by_id(database));
        const auto physical = selected.journal_chain(unit).front().journal.physical;
        auto &table = registry();
        std::lock_guard held(table.mutex);
        std::vector<HeapWorkingSpace> result;
        for (const auto &[key, value] : table.incarnations) {
            if (key.first == physical && value->common.database == database &&
                value->common.unit == unit) {
                result.push_back(HeapWorkingSpace(value));
            }
        }
        return result;
    }

    static void lose_working_copies(files::MemoryFolder folder, DatabaseId database, UnitId unit) {
        const auto selected = Discovery(folder).select(DatabaseSelector::by_id(database));
        const auto physical = selected.journal_chain(unit).front().journal.physical;
        auto &table = registry();
        std::lock_guard held(table.mutex);
        std::erase_if(table.incarnations,
                      [&](const auto &item) { return item.first.first == physical; });
    }

    std::shared_ptr<context> pin() const noexcept {
        return {owner_, context_handle()};
    }

    context *context_handle() const noexcept {
        return state_->heap.context_handle();
    }

    static auto identity(context *pointer) noexcept {
        return HeapSpace::identity(pointer);
    }

    static auto capacity(context *pointer) noexcept {
        return HeapSpace::capacity(pointer);
    }

    static auto &publication(context *pointer) noexcept {
        return HeapSpace::publication(pointer);
    }

    static auto locate(const void *address) noexcept {
        return HeapSpace::locate(address);
    }

    static generations::SegmentView view(context *pointer, generations::SegmentNumber number) {
        auto owned = state(pointer);
        std::lock_guard held(owned->mutex);
        return HeapSpace::view(pointer, number);
    }

    generations::SegmentView view(generations::SegmentNumber number) const {
        return view(context_handle(), number);
    }

    static generations::SegmentView create(context *pointer, generations::SegmentNumber number,
                                           generations::SegmentSize size) {
        auto owned = state(pointer);
        std::lock_guard held(owned->mutex);
        return HeapSpace::create(pointer, number, size);
    }

    template <class Header>
    static void register_allocation(context *pointer, generations::SegmentNumber number,
                                    base::ByteOffset offset, base::ByteCount count,
                                    Header *header) {
        HeapSpace::register_allocation(pointer, number, offset, count, header);
    }

    static auto allocation_at(context *pointer, generations::SegmentNumber number,
                              base::ByteOffset offset) {
        auto owned = state(pointer);
        std::lock_guard held(owned->mutex);
        return HeapSpace::allocation_at(pointer, number, offset);
    }

    static void check_current(context *pointer) {
        const auto owned = state(pointer);
        if (owned->heap.standing() == mapped::Standing::replaced) {
            throw mapped::DatabaseRefused(mapped::Refusal::replaced);
        }
    }

    static void begin_write(context *pointer, generations::AllocationMark) {
        check_current(pointer);
    }

    void prepare_segment(generations::SegmentNumber) {}

    void stage_replay_anchor(std::optional<mapped::ReplayAnchor> anchor) {
        std::lock_guard held(state_->mutex);
        state_->staged_anchor = std::move(anchor);
    }

    static void prepare_head(context *pointer, generations::PublicationAddress address,
                             generations::GenerationNumber generation) {
        const auto owned = state(pointer);
        std::lock_guard held(owned->mutex);
        owned->pending_head = mapped::RootHead{owned->head->sequence.next(), address, generation,
                                               owned->staged_anchor};
    }

    static void prepare_publication(context *pointer, generations::GenerationNumber generation,
                                    generations::AllocationMark mark,
                                    std::span<const generations::FrozenExtent> extents) {
        const auto owned = state(pointer);
        std::lock_guard held(owned->mutex);
        HeapSpace::prepare_publication(pointer, generation, mark, extents);
    }

    static void publication_succeeded(context *pointer) noexcept {
        const auto owned = state(pointer);
        std::lock_guard held(owned->mutex);
        HeapSpace::publication_succeeded(pointer);
        owned->head = owned->pending_head;
        owned->pending_head.reset();
        owned->staged_anchor.reset();
    }

    static void abandon_publication(context *pointer) noexcept {
        const auto owned = state(pointer);
        std::lock_guard held(owned->mutex);
        HeapSpace::abandon_publication(pointer);
        owned->pending_head.reset();
        owned->staged_anchor.reset();
    }

    mapped::Trust trust() const {
        std::lock_guard held(state_->mutex);
        return state_->heap.trust();
    }

    mapped::Standing standing() const noexcept {
        return state_->heap.standing();
    }

    mapped::Availability availability() const noexcept {
        return state_->heap.availability();
    }

    void record_boot() {
        std::lock_guard held(state_->mutex);
        state_->boot = state_->current_boot;
        state_->heap.record_boot();
    }

    void mark_rebuilding() {
        std::lock_guard held(state_->mutex);
        state_->private_use = true;
        state_->heap.mark_rebuilding();
    }

    void publish_ready() {
        std::lock_guard held(state_->mutex);
        state_->private_use = false;
        state_->heap.publish_ready();
    }

    void mark_replaced() {
        std::lock_guard held(state_->mutex);
        state_->heap.mark_replaced();
    }

    void refresh_seals(generations::AllocationMark mark) {
        state_->heap.refresh_seals(mark);
    }

    auto check_seal(generations::SegmentNumber number) const {
        std::lock_guard held(state_->mutex);
        return state_->heap.check_seal(number);
    }

    auto sealed_by(generations::SegmentNumber number) const {
        std::lock_guard held(state_->mutex);
        return state_->heap.sealed_by(number);
    }

    mapped::SealResult seal_next() {
        std::lock_guard held(state_->mutex);
        return {state_->heap.seal_next() ? mapped::SealProgress::completed
                                         : mapped::SealProgress::idle,
                {},
                {}};
    }

    mapped::RootIdentity root_identity() const {
        return identity(*state_);
    }

    mapped::RootSnapshot snapshot() const {
        std::lock_guard held(state_->mutex);
        // The actual publication release-store precedes the no-throw provider
        // notification. A concurrent observer must see that exact head even in
        // the small interval before the notification retires pending metadata.
        const auto published = publication(context_handle()).load(std::memory_order_acquire);
        const auto &head = state_->pending_head && word(state_->pending_head->address) == published
                               ? *state_->pending_head
                               : *state_->head;
        return {state_->common,
                state_->lineage,
                head,
                state_->heap.availability(),
                state_->heap.standing(),
                state_->boot,
                state_->spec.tier,
                state_->spec.capacity,
                {},
                state_->spec.tree_layout};
    }

    class ActivationToken {
        friend class HeapWorkingSpace;
        std::shared_ptr<State> owner_;
        mapped::RootHead head_;
        bool durable_ = false;
        bool predecessor_ = false;

        ActivationToken(std::shared_ptr<State> owner, mapped::RootHead head)
            : owner_(std::move(owner)), head_(std::move(head)),
              predecessor_(!owner_->spec.predecessor) {}

      public:
        ActivationToken(const ActivationToken &) = delete;
        ActivationToken &operator=(const ActivationToken &) = delete;
        ActivationToken(ActivationToken &&) noexcept = default;
        ActivationToken &operator=(ActivationToken &&) = delete;
    };

    ActivationToken prepare_activation(const mapped::RootHead &head) {
        std::lock_guard held(state_->mutex);
        if (head != state_->head) {
            throw mapped::DatabaseRefused(mapped::Refusal::activation_changed);
        }
        state_->lineage.intent = head;
        return ActivationToken(state_, head);
    }

    void make_candidate_durable(ActivationToken &token) {
        if (token.owner_ != state_ || token.head_ != snapshot().head()) {
            throw mapped::DatabaseRefused(mapped::Refusal::activation_changed);
        }
        token.durable_ = true;
    }

    void mark_replaced_durable(ActivationToken &successor) {
        if (!successor.durable_ || successor.owner_->spec.predecessor != root_identity()) {
            throw mapped::DatabaseRefused(mapped::Refusal::activation_changed);
        }
        std::lock_guard held(state_->mutex);
        state_->lineage.successor = mapped::SuccessorEvidence{
            identity(*successor.owner_), successor.owner_->spec.incarnation, successor.head_};
        state_->lineage.phase = mapped::RootPhase::replaced;
        state_->heap.mark_replaced();
        successor.predecessor_ = true;
    }

    void confirm_predecessor(ActivationToken &token, const HeapWorkingSpace &old) {
        const auto previous = old.snapshot();
        if (!previous.lineage().successor ||
            previous.lineage().successor->identity != root_identity() ||
            previous.lineage().successor->intent != token.head_) {
            throw DatabaseRefused(Refusal::lineage_mismatch);
        }
        token.predecessor_ = true;
    }

    Activation activate(ActivationToken &&token) noexcept {
        if (!token.owner_) {
            return Activation::consumed;
        }
        if (token.owner_ != state_) {
            return Activation::changed;
        }
        if (!token.durable_) {
            return Activation::not_durable;
        }
        if (!token.predecessor_) {
            return Activation::missing_predecessor;
        }
        std::lock_guard held(state_->mutex);
        if (state_->heap.standing() != mapped::Standing::current) {
            return Activation::replaced;
        }
        if (state_->head != token.head_) {
            return Activation::changed;
        }
        state_->lineage.phase = mapped::RootPhase::active;
        state_->private_use = false;
        state_->heap.publish_ready();
        token.owner_.reset();
        return Activation::ready;
    }

    class CurrentReplay {
        friend class HeapWorkingSpace;
        std::shared_ptr<State> owner_;

        explicit CurrentReplay(std::shared_ptr<State> owner) : owner_(std::move(owner)) {}

      public:
        CurrentReplay(const CurrentReplay &) = delete;
        CurrentReplay &operator=(const CurrentReplay &) = delete;
        CurrentReplay(CurrentReplay &&) noexcept = default;
    };

    class CurrentReplayReady {
        std::shared_ptr<State> owner_;

      public:
        explicit CurrentReplayReady(std::shared_ptr<State> owner) : owner_(std::move(owner)) {}

        Activation publish() && noexcept {
            if (!owner_) {
                return Activation::consumed;
            }
            std::lock_guard held(owner_->mutex);
            owner_->private_use = false;
            owner_->heap.publish_ready();
            return Activation::ready;
        }
    };

    CurrentReplay begin_current_replay(const mapped::RootSnapshot &observed) {
        if (observed.head() != snapshot().head()) {
            throw mapped::DatabaseRefused(mapped::Refusal::activation_changed);
        }
        mark_rebuilding();
        return CurrentReplay(state_);
    }

    CurrentReplayReady prepare_current_ready(CurrentReplay &&replay,
                                             const mapped::RootHead &final_head) {
        if (replay.owner_ != state_ || final_head != snapshot().head()) {
            throw mapped::DatabaseRefused(mapped::Refusal::activation_changed);
        }
        return CurrentReplayReady(std::move(replay.owner_));
    }
};

static_assert(UnitSpace<HeapWorkingSpace>);

template <class Boot> class HeapWorkingCatalog {
    files::MemoryFolder folder_;
    DatabaseId database_;
    Boot boot_;

  public:
    struct Inspection {
        DiscoverySelection<files::MemoryFolder> selection;
        std::vector<mapped::RootSnapshot> snapshots;
        std::vector<NativeWorkingSetObservation> observations;
        WorkingSetDecision choice;

        const mapped::RootSnapshot &selected() const {
            const auto found = std::ranges::find_if(
                snapshots, [&](const auto &item) { return item.identity().file == choice.root; });
            if (found == snapshots.end()) {
                throw DatabaseRefused(Refusal::not_trusted);
            }
            return *found;
        }
    };

    HeapWorkingCatalog(files::MemoryFolder folder, DatabaseId database, Boot boot)
        : folder_(std::move(folder)), database_(database), boot_(std::move(boot)) {}

    Inspection inspect(UnitId unit, Access access = Access::read_write,
                       const catalog::KnownFile *admitted_root = nullptr) const {
        auto selection =
            Discovery(folder_).select(DatabaseSelector::by_id(database_), access, admitted_root);
        static_cast<void>(selection.journal_chain(unit));
        std::vector<mapped::RootSnapshot> snapshots;
        std::vector<NativeWorkingSetObservation> observations;
        for (auto &space : HeapWorkingSpace::all(folder_, database_, unit)) {
            auto captured = space.snapshot();
            observations.push_back(observation(captured, WorkingMembers::complete, boot_.current(),
                                               MappedEvidence::validated_durable));
            snapshots.push_back(std::move(captured));
        }
        const auto choice = select_working_set(
            std::span<const NativeWorkingSetObservation>(observations), database_, unit, access);
        return {std::move(selection), std::move(snapshots), std::move(observations), choice};
    }

    UnitAdmission current(UnitId unit, Access access = Access::read_write) const;
};

struct HeapWorkingSetBinding {
    using Space = HeapWorkingSpace;
    template <class Boot> using Catalog = HeapWorkingCatalog<Boot>;

    static UnitAdmission admission(const DiscoverySelection<files::MemoryFolder> &selection,
                                   const mapped::RootSnapshot &snapshot,
                                   const WorkingSetDecision &choice,
                                   const files::BootIdentity &boot,
                                   Opened opened = Opened::as_found) {
        working_set_mapped_detail::validate_identity(snapshot);
        if (choice.action != WorkingAction::use_current || choice.need != WorkingNeed::none ||
            choice.root != snapshot.identity().file || choice.set != snapshot.identity().set ||
            snapshot.availability() != mapped::Availability::ready ||
            snapshot.boot_trust(boot) != mapped::Trust::trusted) {
            throw DatabaseRefused(Refusal::not_trusted, snapshot.common().unit);
        }
        const auto chain = selection.journal_chain(snapshot.common().unit);
        if (chain.front().journal.header.parents != snapshot.common().parents) {
            throw DatabaseRefused(Refusal::lineage_mismatch);
        }
        return {snapshot.unit_spec({selection.naming_stem(),
                                    {snapshot.common().database, snapshot.common().unit,
                                     snapshot.common().parents}}),
                chain.front().journal, opened};
    }

    template <class... Args> static void verify_checkpoint(Args &&...args) {
        verify_mapped_checkpoint(std::forward<Args>(args)...);
    }

    template <class... Args> static auto journal_state(Args &&...args) {
        return mapped_journal_state(std::forward<Args>(args)...);
    }

    template <class Naming, class Selection, class Boot, class Uuids>
    static Space open_predecessor(files::MemoryFolder folder, const mapped::RootSnapshot &old,
                                  const Naming &naming, const Selection &, Boot boot, Uuids uuids) {
        return Space::open(std::move(folder), old.unit_spec(naming), mapped::Access::rebuilding,
                           std::move(boot), std::move(uuids));
    }

    template <class Activation, class Selection>
    static void confirm_predecessor(Space &candidate, Activation &activation,
                                    files::MemoryFolder folder, const Selection &,
                                    const mapped::RootIdentity &predecessor) {
        for (auto &old : Space::all(folder, predecessor.database, predecessor.unit)) {
            if (old.root_identity() == predecessor) {
                candidate.confirm_predecessor(activation, old);
                return;
            }
        }
        throw DatabaseRefused(Refusal::files_replaced, predecessor.unit, predecessor.file);
    }
};

template <class Boot>
UnitAdmission HeapWorkingCatalog<Boot>::current(UnitId unit, Access access) const {
    const auto inspected = inspect(unit, access);
    return HeapWorkingSetBinding::admission(inspected.selection, inspected.selected(),
                                            inspected.choice, boot_.current());
}
} // namespace gyldan::shared::test_support
