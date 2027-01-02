// Engine's real indexed storage over mapped segments and caller-owned native
// writer authority. File formats and model operations stay with their owners.
#pragma once
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>
#include <gyldan/engine/configured_storage.h>
#include <gyldan/mapped/mapped.h>
#include <gyldan/shared/authority.h>
#include <gyldan/shared/native_capacity.h>
#include <gyldan/shared/stream_limits.h>
#include <gyldan/shared/journal_router.h>
#include <gyldan/shared/working_set_binding.h>

namespace gyldan::shared {

class NativePublicationFailure : public std::runtime_error {
    std::exception_ptr cause_;

  public:
    explicit NativePublicationFailure(std::exception_ptr cause)
        : std::runtime_error("native publication completed before its return path failed"),
          cause_(std::move(cause)) {}

    std::exception_ptr cause() const noexcept {
        return cause_;
    }
};

template <class MappedTraits = mapped::MappedTraits<>,
          files::ProcessSource Process = files::SystemProcess,
          class WorkingBinding = NativeWorkingSetBinding<MappedTraits>>
class NativeUnitStorage {
  public:
    using Folder = typename MappedTraits::folder;
    using Space = typename WorkingBinding::Space;
    using AuthorityType = Authority<Folder, Process>;
    using Lease = typename AuthorityType::Lease;
    using Proof = typename AuthorityType::Proof;

  private:
    struct BorrowedProof {
        std::shared_ptr<Proof> proof;

        void check() const {
            if (!proof) {
                throw AuthorityRefused(AuthorityFault::released);
            }
            proof->check_exclusive();
        }
    };

  public:
    using Base = generations::GenerationStore<Space, BorrowedProof>;
    using Backend = engine::ConfiguredUnitStorage<Base>;
    using InternId = typename Backend::InternId;
    using InternResult = typename Backend::InternResult;
    using KeyView = typename Backend::KeyView;
    using Bytes = typename Backend::Bytes;
    using FreshRow = typename Backend::FreshRow;
    using Row = typename Backend::Row;
    using Record = typename Backend::Record;

  private:
    using CheckedBase =
        generations::GenerationStore<Space, BorrowedProof, store::Checking::checked>;
    using CheckedBackend = engine::ConfiguredUnitStorage<CheckedBase, store::Checking::checked>;

  public:
    // Admission snapshots retain their checked provider through history traversal.
    class View {
        friend class NativeUnitStorage;
        std::variant<typename Backend::View, typename CheckedBackend::View> view_;

        template <std::size_t Index, class Captured>
        View(std::in_place_index_t<Index> index, Captured captured)
            : view_(index, std::move(captured)) {}

        template <class Read> decltype(auto) read(Read &&action) const {
            return std::visit(std::forward<Read>(action), view_);
        }

      public:
        explicit View(typename Backend::View captured)
            : View(std::in_place_index<0>, std::move(captured)) {}

        bool empty() const noexcept {
            return read([](const auto &view) { return view.empty(); });
        }

        View empty_model() const {
            if (const auto *checked = std::get_if<1>(&view_)) {
                return View(std::in_place_index<1>, checked->empty_model());
            }
            return View(std::get<0>(view_).empty_model());
        }

        base::ByteCount payload_limit() const noexcept {
            return read([](const auto &view) { return view.payload_limit(); });
        }

        auto generation() const {
            return read([](const auto &view) { return view.generation(); });
        }

        std::optional<View> previous() const {
            if (const auto *checked = std::get_if<1>(&view_)) {
                auto previous = checked->previous();
                return previous ? std::optional(View(std::in_place_index<1>, std::move(*previous)))
                                : std::nullopt;
            }
            auto previous = std::get<0>(view_).previous();
            return previous ? std::optional(View(std::move(*previous))) : std::nullopt;
        }

        std::optional<InternId> find_intern(KeyView key) const {
            return read([key](const auto &view) { return view.find_intern(key); });
        }

        KeyView interned(InternId id) const {
            return read([id](const auto &view) { return view.interned(id); });
        }

        std::optional<Bytes> get(KeyView key) const {
            return read([key](const auto &view) { return view.get(key); });
        }

        std::optional<Row> first_at_or_after(KeyView key) const {
            return read([key](const auto &view) -> std::optional<Row> {
                const auto row = view.first_at_or_after(key);
                return row ? std::optional(Row{row->key, row->value}) : std::nullopt;
            });
        }

        template <class Visit> void for_prefix(KeyView key, Visit &&visit) const {
            read([&](const auto &view) { view.for_prefix(key, std::forward<Visit>(visit)); });
        }

        std::optional<Record> history_at_or_before(engine::RecordNumber cutoff) const {
            return read([cutoff](const auto &view) -> std::optional<Record> {
                const auto record = view.history_at_or_before(cutoff);
                return record ? std::optional(Record{record->number, record->value}) : std::nullopt;
            });
        }
    };

    static bool layout_fits(base::TreeLayout layout, generations::SegmentSize capacity) {
        return mapped::tree_layout_fits_segment(layout, capacity) &&
               Backend::layout_fits(layout, base::ByteCount::bytes(
                                                base::NumberAccess::raw(capacity.bytes()) - 8192));
    }

    // Recovery-only injection. These spaces have no public namespace entry;
    // the owner validates their checkpoint provenance before constructing us.
    struct PrivateSpaces {
        std::function<Space()> latest;
        std::function<Space()> begin;
        std::function<std::optional<generations::Checkpoint>(const Space &)> checkpoint;
    };

  private:
    using File = typename Folder::file;
    using RetainedJournal = WriterJournal<File>;
    static constexpr bool can_retain_writer = files::PinnableFile<File> && requires(Space &space) {
        { Space::current_head(space.context_handle()) } -> std::same_as<mapped::RootHead>;
    };

    struct RetainedWriter {
        Space space;
        std::shared_ptr<RetainedJournal> journal;
        mapped::RootHead head;
        base::ByteCount journal_length;
    };

    struct WriterPresence {
        std::shared_ptr<Proof> proof;
        std::shared_ptr<RetainedJournal> journal{};
    };

    struct Context {
        Folder folder;
        mapped::UnitSpec spec;
        Process process;
        files::ProcessIdentity born;
        typename MappedTraits::boot boot;
        typename MappedTraits::uuids uuids;
        std::atomic<mapped::Access> access;
        AuthorityType authority;
        std::shared_ptr<Lease> access_lease;
        std::optional<PrivateSpaces> private_spaces;
        Space reader_space;
        std::shared_ptr<BorrowedProof> reader_proof;

        struct Reader {
            std::shared_ptr<Base> base;
            Backend backend;

            Reader(Space space, std::shared_ptr<BorrowedProof> proof, base::TreeLayout layout)
                : base(make_base(std::move(space), std::move(proof))), backend(base, layout) {}
        };

        // Protect only the cached pointer. Mapping work stays outside this lock.
        mutable std::mutex reader_mutex;
        std::shared_ptr<Reader> reader;
        std::mutex active_mutex;
        std::weak_ptr<WriterPresence> active_writer;
        std::optional<RetainedWriter> retained_writer;
        // A fresh private rebuild holds the same writer proof across
        // publications. Never reuse a candidate after an abort or proof change.
        std::weak_ptr<Proof> rebuild_proof;
        std::optional<Space> rebuild_space;

        Context(Folder owner, mapped::UnitSpec selected, Process probe,
                typename MappedTraits::boot boot_source, typename MappedTraits::uuids uuid_source,
                mapped::Access use, std::optional<PrivateSpaces> overrides,
                std::shared_ptr<Lease> access_owner, const mapped::ReadInventory *observed)
            : folder(std::move(owner)), spec(std::move(selected)), process(std::move(probe)),
              born(process.current()), boot(std::move(boot_source)), uuids(std::move(uuid_source)),
              access(use), authority(folder, process), access_lease(std::move(access_owner)),
              private_spaces(std::move(overrides)),
              reader_space(private_spaces ? private_spaces->latest() : open_space(use, observed)),
              reader_proof(std::make_shared<BorrowedProof>()),
              reader(std::make_shared<Reader>(reader_space, reader_proof, spec.tree_layout)) {}

        Space open_space(mapped::Access use, const mapped::ReadInventory *observed = nullptr) {
            if constexpr (requires {
                              Space::open(folder, spec, use, boot, uuids, access_lease, observed);
                          }) {
                return Space::open(folder, spec, use, boot, uuids, access_lease, observed);
            } else if constexpr (requires {
                                     Space::open(folder, spec, use, boot, uuids, access_lease);
                                 }) {
                return Space::open(folder, spec, use, boot, uuids, access_lease);
            } else {
                if (access_lease) {
                    throw DatabaseRefused(Refusal::unsupported_format, spec.naming.handle.unit);
                }
                return Space::open(folder, spec, use, boot, uuids);
            }
        }

        Space reopen_space(mapped::Access use) {
            if constexpr (requires { reader_space.private_rebuild_peer(); }) {
                if (use == mapped::Access::rebuilding && !private_spaces &&
                    spec.initial_availability == mapped::Availability::rebuilding) {
                    return reader_space.private_rebuild_peer();
                }
            }
            return open_space(use);
        }

        std::shared_ptr<Reader> capture_reader() {
            {
                std::lock_guard held(reader_mutex);
                if (reader) {
                    return reader;
                }
            }
            auto fresh =
                std::make_shared<Reader>(reopen_space(access.load(std::memory_order_acquire)),
                                         reader_proof, spec.tree_layout);
            std::lock_guard held(reader_mutex);
            if (!reader) {
                reader = std::move(fresh);
            }
            return reader;
        }

        void retire_reader(std::shared_ptr<Reader> selected) noexcept {
            // A failed candidate may have populated holder indexes beyond the
            // published frontier. Those bytes can be reused with another layout.
            // Older captures only access the immutable prefix and remain valid.
            std::lock_guard held(reader_mutex);
            if (reader == selected) {
                // selected pins the reader until after the lock is released.
                reader.reset();
            }
        }

        bool current_reader(const std::shared_ptr<Reader> &selected) const noexcept {
            std::lock_guard held(reader_mutex);
            return reader == selected;
        }

        void check_process() const {
            if (process.current() != born) {
                throw core::StateError(core::StateFault::forked_session);
            }
        }

        void check_current() const {
            check_process();
            if (access.load(std::memory_order_acquire) == mapped::Access::rebuilding) {
                return;
            }
            if (reader_space.standing() == mapped::Standing::replaced) {
                throw mapped::DatabaseRefused(mapped::Refusal::replaced);
            }
            if (reader_space.availability() != mapped::Availability::ready) {
                throw mapped::DatabaseRefused(mapped::Refusal::rebuilding);
            }
        }

        template <class Provider = Base>
        static std::shared_ptr<Provider> make_base(Space space,
                                                   std::shared_ptr<BorrowedProof> proof) {
            // Base borrows a stable proof object. Captured views pin Base and
            // therefore this object even after its actual Files lease is gone.
            auto *value = new Provider(std::move(space), *proof);
            return std::shared_ptr<Provider>(value, [proof](Provider *owned) { delete owned; });
        }
    };

    std::shared_ptr<Context> context_;

  public:
    class Writer {
        friend class NativeUnitStorage;
        enum class OperationKind { intern, intern_batch, put, put_fresh, erase, record };

        struct Operation {
            OperationKind kind;
            std::vector<std::byte> key;
            std::vector<std::byte> value;
            std::optional<InternId> intern;
            std::optional<engine::RecordNumber> record;
            std::unique_ptr<std::vector<FreshRow>> rows{};
            std::unique_ptr<std::vector<std::vector<std::byte>>> intern_keys{};
            std::unique_ptr<std::vector<InternId>> intern_results{};
        };

        struct InternKeyHash {
            using is_transparent = void;

            std::size_t operator()(std::string_view key) const noexcept {
                return std::hash<std::string_view>{}(key);
            }
        };

        using InternIds = std::unordered_map<std::string, std::optional<InternId>, InternKeyHash,
                                             std::equal_to<>>;

        std::shared_ptr<Context> context_;
        std::shared_ptr<WriterPresence> presence_;
        std::unique_ptr<Lease> lease_;
        std::shared_ptr<BorrowedProof> proof_;
        std::optional<Space> space_;
        std::shared_ptr<Base> base_;
        std::optional<Backend> backend_;
        std::unique_ptr<typename Backend::Writer> writer_;
        // Replay log capacity after its first growth; each later growth doubles it.
        static constexpr std::size_t first_operation_capacity = 16;
        std::vector<Operation> operations_;
        std::optional<InternIds> intern_ids_;
        // Outer optional distinguishes no explicit staging from an explicit
        // empty anchor (the adopted empty-child publication).
        std::optional<std::optional<mapped::ReplayAnchor>> pending_anchor_;
        std::optional<generations::AllocationMark> start_;
        bool closed_ = false;
        bool published_ = false;
        bool hook_started_ = false;
        std::optional<generations::Checkpoint> checkpoint_;
        // Keep the mapped shadow out of storage bindings with no mapping type.
        std::function<void(const generations::Checkpoint &)> verify_stream_;

        Writer(std::shared_ptr<Context> context, std::shared_ptr<WriterPresence> presence,
               std::unique_ptr<Lease> owned, std::optional<Space> retained)
            : context_(std::move(context)), presence_(std::move(presence)),
              lease_(std::move(owned)),
              proof_(std::make_shared<BorrowedProof>(BorrowedProof{presence_->proof})) {
            proof_->check();
            open_candidate({}, std::move(retained));
        }

        void require_open() const {
            context_->check_process();
            if (closed_) {
                throw store::InvalidTransaction(store::TransactionFault::not_open);
            }
            proof_->check();
        }

        bool changed_publication() const noexcept {
            if (!space_ || !start_) {
                return false;
            }
            // Comparing an opaque owner-controlled publication value does not
            // decode it. No cold mapping or body validation occurs here.
            return Space::publication(space_->context_handle()).load(std::memory_order_acquire) !=
                   starting_publication_;
        }

        std::uint64_t starting_publication_ = 0;

        void close_writer() noexcept {
            closed_ = true;
            verify_stream_ = {};
            intern_ids_.reset();
        }

        void drop_candidate() noexcept {
            if (writer_) {
                if (!published_ && !changed_publication()) {
                    try {
                        writer_->abort();
                    } catch (...) { /* Preserve the primary failure. */
                    }
                }
                writer_.reset();
            }
            backend_.reset();
            base_.reset();
            space_.reset();
        }

        std::optional<Space> retry_source() const {
            if constexpr (requires(const Space &space) { space.writer_retry_peer(); }) {
                if (space_ && !context_->private_spaces &&
                    context_->access.load(std::memory_order_acquire) !=
                        mapped::Access::rebuilding) {
                    proof_->check();
                    return *space_;
                }
            }
            return {};
        }

        static std::optional<Space> retry_peer(const std::optional<Space> &source) {
            if constexpr (requires(const Space &space) { space.writer_retry_peer(); }) {
                if (source) {
                    return source->writer_retry_peer();
                }
            }
            return {};
        }

        void close_failed_hook() noexcept {
            if (hook_started_) {
                drop_candidate();
                close_writer();
                lease_.reset();
                presence_.reset();
            }
        }

        void open_candidate(std::optional<mapped::SegmentNumber> prepare = {},
                            std::optional<Space> retained = {}) {
            for (;;) {
                context_->check_process();
                proof_->check();
                const auto use =
                    context_->access.load(std::memory_order_acquire) == mapped::Access::rebuilding
                        ? mapped::Access::rebuilding
                        : mapped::Access::writer;
                if (retained) {
                    space_.emplace(std::move(*retained));
                    retained.reset();
                } else {
                    space_.emplace(context_->private_spaces ? context_->private_spaces->begin()
                                                            : context_->reopen_space(use));
                }
                const auto checkpoint = context_->private_spaces
                                            ? context_->private_spaces->checkpoint(*space_)
                                            : std::optional<generations::Checkpoint>{};
                const auto snapshot =
                    checkpoint ? generations::Snapshot<Space>::from_checkpoint(*space_, *checkpoint)
                               : generations::Snapshot<Space>::latest(*space_);
                if (start_ && snapshot.allocation_mark() != *start_) {
                    throw generations::InvalidUse(generations::UsageFault::publication_moved);
                }
                start_ = snapshot.allocation_mark();
                checkpoint_ = snapshot.checkpoint();
                starting_publication_ =
                    Space::publication(space_->context_handle()).load(std::memory_order_acquire);
                space_->refresh_seals(*start_);
                // Prepare only the current tail, not a scan through historical
                // segments. Further demand is admitted explicitly on retry.
                space_->prepare_segment(start_->segment());
                if (prepare && *prepare != start_->segment()) {
                    space_->prepare_segment(*prepare);
                }
                base_ = Context::make_base(*space_, proof_);
                backend_.emplace(base_, context_->spec.tree_layout);
                try {
                    writer_ = checkpoint ? backend_->begin_from_checkpoint(*checkpoint)
                                         : backend_->begin();
                    if (pending_anchor_) {
                        space_->stage_replay_anchor(*pending_anchor_);
                    }
                    return;
                } catch (const mapped::DatabaseRefused &error) {
                    if (error.reason() != mapped::Refusal::preparation_required ||
                        !error.segment()) {
                        throw;
                    }
                    prepare = error.segment();
                    auto retry = retry_source();
                    drop_candidate();
                    retained = retry_peer(retry);
                }
            }
        }

        void retain_after_publication() noexcept {
            if (!lease_ && !context_->private_spaces &&
                context_->access.load(std::memory_order_acquire) == mapped::Access::rebuilding) {
                std::lock_guard held(context_->active_mutex);
                context_->rebuild_space.emplace(*space_);
                context_->rebuild_proof = presence_->proof;
                return;
            }
            if constexpr (can_retain_writer) {
                const auto &journal = presence_->journal;
                if (!journal || !journal->committed || !journal->file) {
                    return;
                }
                try {
                    auto head = Space::current_head(space_->context_handle());
                    if (head.anchor) {
                        const auto length = journal->file->length();
                        std::lock_guard held(context_->active_mutex);
                        context_->retained_writer.emplace(*space_, journal, std::move(head),
                                                          length);
                    }
                } catch (...) {
                    // Retention is optional. The commit has already succeeded.
                }
            }
        }

        std::optional<InternId> invoke(const Operation &operation) {
            switch (operation.kind) {
            case OperationKind::intern: {
                return writer_->intern(operation.key);
            }
            case OperationKind::intern_batch: {
                std::vector<KeyView> views;
                views.reserve(operation.intern_keys->size());
                for (const auto &item : *operation.intern_keys) {
                    views.emplace_back(item);
                }
                const auto replayed = writer_->intern_batch(views);
                if (!operation.intern_results ||
                    replayed.size() != operation.intern_results->size()) {
                    throw base::Damaged(base::Damage::inconsistent,
                                        "native retry changed intern identity");
                }
                for (std::size_t i = 0; i < replayed.size(); ++i) {
                    if (replayed[i].id != (*operation.intern_results)[i]) {
                        throw base::Damaged(base::Damage::inconsistent,
                                            "native retry changed intern identity");
                    }
                }
                return {};
            }
            case OperationKind::put: {
                writer_->put(operation.key, operation.value);
                return {};
            }
            case OperationKind::put_fresh: {
                writer_->put_fresh(*operation.rows);
                return {};
            }
            case OperationKind::erase: {
                static_cast<void>(writer_->erase(operation.key));
                return {};
            }
            case OperationKind::record: {
                writer_->record(*operation.record, operation.value);
                return {};
            }
            }
            throw base::Damaged(base::Damage::unknown_kind);
        }

        void restore(std::optional<mapped::SegmentNumber> prepare) {
            auto retry = retry_source();
            drop_candidate();
            try {
                for (;;) {
                    open_candidate(prepare, retry_peer(retry));
                    retry.reset();
                    if constexpr (requires { MappedTraits::observe_restore(); }) {
                        static_assert(noexcept(MappedTraits::observe_restore()));
                        MappedTraits::observe_restore();
                    }
                    try {
                        // Resolve directly on the replacement writer. The log
                        // verifies all cached IDs before the writer resumes.
                        for (const auto &operation : operations_) {
                            const auto result = invoke(operation);
                            if constexpr (requires { MappedTraits::observe_replay(operation); }) {
                                static_assert(noexcept(MappedTraits::observe_replay(operation)));
                                MappedTraits::observe_replay(operation);
                            }
                            if (operation.intern && result != operation.intern) {
                                throw base::Damaged(base::Damage::inconsistent,
                                                    "native retry changed intern identity");
                            }
                        }
                        return;
                    } catch (const mapped::DatabaseRefused &error) {
                        if (error.reason() != mapped::Refusal::preparation_required ||
                            !error.segment()) {
                            throw;
                        }
                        prepare = error.segment();
                        retry = retry_source();
                        drop_candidate();
                    }
                }
            } catch (...) {
                // Admission/replay failure leaves no usable private candidate.
                // Close it explicitly so a caller cannot access a null writer.
                drop_candidate();
                close_writer();
                lease_.reset();
                presence_.reset();
                throw;
            }
        }

        std::optional<InternId> execute(Operation operation) {
            require_open();
            // Grow the replay log geometrically, so a long transaction moves each
            // operation a bounded number of times. Reserving before invoke keeps the
            // strong guarantee: push_back after a successful invoke cannot throw.
            if (operations_.size() == operations_.capacity()) {
                const auto capacity = operations_.capacity();
                const auto grown = capacity > operations_.max_size() / 2
                                       ? operations_.max_size()
                                       : std::max(first_operation_capacity, capacity * 2);
                operations_.reserve(std::max(capacity + 1, grown));
            }
            for (;;) {
                try {
                    const auto result = invoke(operation);
                    operation.intern = result;
                    operations_.push_back(std::move(operation));
                    return result;
                } catch (const mapped::DatabaseRefused &error) {
                    if (error.reason() != mapped::Refusal::preparation_required ||
                        !error.segment()) {
                        throw;
                    }
                    restore(error.segment());
                }
            }
        }

        std::vector<InternResult>
        execute_intern_batch(std::unique_ptr<std::vector<std::vector<std::byte>>> keys) {
            require_open();
            if (operations_.size() == operations_.capacity()) {
                const auto capacity = operations_.capacity();
                const auto grown = capacity > operations_.max_size() / 2
                                       ? operations_.max_size()
                                       : std::max(first_operation_capacity, capacity * 2);
                operations_.reserve(std::max(capacity + 1, grown));
            }
            std::vector<KeyView> views;
            views.reserve(keys->size());
            for (const auto &item : *keys) {
                views.emplace_back(item);
            }
            auto recorded_ids = std::make_unique<std::vector<InternId>>();
            recorded_ids->reserve(views.size());
            for (;;) {
                try {
                    auto results = writer_->intern_batch(views);
                    recorded_ids->clear();
                    for (const auto &item : results) {
                        recorded_ids->push_back(item.id);
                    }
                    operations_.push_back(Operation{OperationKind::intern_batch,
                                                    {},
                                                    {},
                                                    {},
                                                    {},
                                                    {},
                                                    std::move(keys),
                                                    std::move(recorded_ids)});
                    return results;
                } catch (const mapped::DatabaseRefused &error) {
                    if (error.reason() != mapped::Refusal::preparation_required ||
                        !error.segment()) {
                        throw;
                    }
                    restore(error.segment());
                }
            }
        }

      public:
        Writer(const Writer &) = delete;
        Writer &operator=(const Writer &) = delete;

        ~Writer() {
            try {
                context_->check_process();
                drop_candidate();
            } catch (...) {
                // An inherited writer must not run ordinary abandon/unlock
                // against its parent's capabilities. Its child-only ownership
                // is intentionally detached, as in Files' fork protocol.
                static_cast<void>(writer_.release());
                static_cast<void>(lease_.release());
            }
        }

        std::shared_ptr<Proof> proof_handle() const {
            require_open();
            return proof_->proof;
        }

        Space &space() {
            require_open();
            return *space_;
        }

        // An exclusive, newly opened writer. The repeatable projection supplies
        // already resolved operations in deterministic physical order. Bypass
        // the legacy retry log and intern memo on both passes.
        template <class Apply>
        void prepare_stream(Apply &&apply, base::ByteCount memory = stream::default_transaction_memory) {
            require_open();
            try {
                auto plan = std::make_shared<capacity_detail::Shadow<MappedTraits, Space>>(
                    *space_, context_->folder, *checkpoint_, memory);
                plan->measure(context_->spec.tree_layout, apply);
                proof_->check();
                if (changed_publication()) {
                    throw generations::InvalidUse(generations::UsageFault::publication_moved);
                }
                plan->provision();
                verify_stream_ = [plan](const auto &after) { plan->verify(after); };
                apply(*writer_);
            } catch (...) {
                abort();
                throw;
            }
        }

        void stage_replay_anchor(std::optional<mapped::ReplayAnchor> anchor) {
            require_open();
            space_->stage_replay_anchor(anchor);
            pending_anchor_.emplace(std::move(anchor));
        }

        auto allocation_mark() const {
            require_open();
            return *start_;
        }

        std::optional<InternId> find_intern(KeyView key) {
            require_open();
            return writer_->find_intern(key);
        }

        KeyView interned(InternId id) {
            require_open();
            return writer_->interned(id);
        }

        std::optional<Bytes> get(KeyView key) {
            require_open();
            return writer_->get(key);
        }

        std::optional<Row> first_at_or_after(KeyView key) {
            require_open();
            return writer_->first_at_or_after(key);
        }

        template <class Visit> void for_prefix(KeyView key, Visit &&visit) {
            require_open();
            writer_->for_prefix(key, std::forward<Visit>(visit));
        }

        InternId intern(KeyView key) {
            require_open();
            if (!intern_ids_) {
                intern_ids_.emplace();
            }
            auto &ids = *intern_ids_;
            const auto encoded =
                key.empty()
                    ? std::string_view{}
                    : std::string_view(reinterpret_cast<const char *>(key.data()), key.size());
            if (const auto found = ids.find(encoded); found != ids.end()) {
                return found->second.value();
            }
            // Allocate the entry before resolving and logging the first ID.
            // Recording the successful result then needs no allocation.
            const auto entry = ids.try_emplace(std::string(encoded), std::nullopt).first;
            try {
                const auto id =
                    *execute({OperationKind::intern, {key.begin(), key.end()}, {}, {}, {}});
                entry->second = id;
                return id;
            } catch (...) {
                if (!closed_) {
                    ids.erase(entry);
                }
                throw;
            }
        }

        std::vector<InternResult> intern_batch(std::span<const KeyView> keys) {
            require_open();
            std::vector<InternResult> results;
            results.reserve(keys.size());
            if (keys.empty()) {
                return results;
            }
            if (!intern_ids_) {
                intern_ids_.emplace();
            }
            auto &ids = *intern_ids_;
            const auto as_text = [](KeyView key) noexcept -> std::string_view {
                return key.empty() ? std::string_view{}
                                   : std::string_view(reinterpret_cast<const char *>(key.data()),
                                                      key.size());
            };
            auto miss_keys = std::make_unique<std::vector<std::vector<std::byte>>>();
            std::unordered_map<std::string_view, std::size_t, InternKeyHash, std::equal_to<>>
                batch_index;

            struct PendingSlot {
                std::size_t result_index;
                std::size_t miss_index;
                bool first_in_batch;
            };

            std::vector<PendingSlot> pending_slots;
            const auto placeholder = engine::InternIdCodec::from_external(1);
            for (std::size_t i = 0; i < keys.size(); ++i) {
                const auto key = keys[i];
                const auto encoded = as_text(key);
                if (const auto found = ids.find(encoded); found != ids.end()) {
                    results.push_back({found->second.value(), false});
                    continue;
                }
                results.push_back({placeholder, false});
                if (const auto dup = batch_index.find(encoded); dup != batch_index.end()) {
                    pending_slots.push_back({i, dup->second, false});
                    continue;
                }
                const auto miss_idx = miss_keys->size();
                miss_keys->emplace_back(key.begin(), key.end());
                batch_index.emplace(encoded, miss_idx);
                pending_slots.push_back({i, miss_idx, true});
            }
            if (miss_keys->empty()) {
                return results;
            }
            if (miss_keys->size() > ids.max_size() - ids.size()) {
                throw std::length_error("intern cache capacity exhausted");
            }
            // Keep saved iterators valid through all placeholder insertions.
            ids.reserve(ids.size() + miss_keys->size());
            std::vector<typename InternIds::iterator> inserted;
            inserted.reserve(miss_keys->size());
            try {
                for (const auto &item : *miss_keys) {
                    const auto encoded = as_text(item);
                    inserted.push_back(ids.try_emplace(std::string(encoded), std::nullopt).first);
                }
                const auto resolved = execute_intern_batch(std::move(miss_keys));
                for (std::size_t k = 0; k < inserted.size(); ++k) {
                    inserted[k]->second = resolved[k].id;
                }
                for (const auto &slot : pending_slots) {
                    const auto &res = resolved[slot.miss_index];
                    results[slot.result_index] = {res.id, slot.first_in_batch && res.created};
                }
                return results;
            } catch (...) {
                if (!closed_) {
                    for (const auto &entry : inserted) {
                        ids.erase(entry);
                    }
                }
                throw;
            }
        }

        void put(KeyView key, Bytes bytes) {
            static_cast<void>(execute({OperationKind::put,
                                       {key.begin(), key.end()},
                                       {bytes.begin(), bytes.end()},
                                       {},
                                       {}}));
        }

        void put_fresh(std::vector<FreshRow> rows) {
            // Compare the key spans directly to avoid GCC's vector comparison warning.
            std::ranges::sort(
                rows,
                [](KeyView left, KeyView right) {
                    return std::ranges::lexicographical_compare(left, right,
                                                                std::less<std::byte>{});
                },
                &FreshRow::first);
            auto retained = std::make_unique<std::vector<FreshRow>>(std::move(rows));
            static_cast<void>(
                execute({OperationKind::put_fresh, {}, {}, {}, {}, std::move(retained)}));
        }

        bool erase(KeyView key) {
            require_open();
            const bool existed = writer_->get(key).has_value();
            static_cast<void>(
                execute({OperationKind::erase, {key.begin(), key.end()}, {}, {}, {}}));
            return existed;
        }

        void record(engine::RecordNumber number, Bytes bytes) {
            static_cast<void>(
                execute({OperationKind::record, {}, {bytes.begin(), bytes.end()}, {}, number}));
        }

        void abort() {
            context_->check_process();
            if (closed_) {
                return;
            }
            drop_candidate();
            close_writer();
            lease_.reset();
            presence_.reset();
        }

        template <class Hook, class ObserveSpace>
        View commit_with_space(Hook &&before_visible, ObserveSpace &&observe_space) {
            require_open();
            for (;;) {
                std::shared_ptr<typename Context::Reader> retained_reader;
                try {
                    // Retention/queue allocation belongs before the journal
                    // durability hook, and repeats if capacity replaces this
                    // mapped context. The observer never runs after visibility.
                    std::invoke(observe_space, *space_);
                    std::optional<View> retained;
                    auto result = writer_->commit([&](const typename Base::published &candidate) {
                        if (verify_stream_) {
                            verify_stream_(candidate.snapshot().checkpoint());
                        }
                        if (!context_->private_spaces) {
                            // History needs immutable roots, not a fresh set of
                            // segment indexes and mappings for every commit.
                            // Prepare against the same incarnation while writer
                            // authority is held, before making the journal durable.
                            context_->check_current();
                            retained_reader = context_->capture_reader();
                            retained.emplace(retained_reader->backend.latest_from_checkpoint(
                                candidate.snapshot().checkpoint()));
                            context_->check_current();
                        }
                        hook_started_ = true;
                        proof_->check();
                        std::invoke(before_visible);
                    });
                    published_ = true;
                    retain_after_publication();
                    close_writer();
                    writer_.reset();
                    lease_.reset();
                    presence_.reset();
                    return retained ? std::move(*retained) : View(std::move(result));
                } catch (const mapped::DatabaseRefused &error) {
                    if (retained_reader) {
                        context_->retire_reader(retained_reader);
                    }
                    if (changed_publication()) {
                        published_ = true;
                        close_writer();
                        writer_.reset();
                        lease_.reset();
                        presence_.reset();
                        throw NativePublicationFailure(std::current_exception());
                    }
                    if (!verify_stream_ && !hook_started_ &&
                        error.reason() == mapped::Refusal::preparation_required && error.segment()) {
                        restore(error.segment());
                        continue;
                    }
                    close_failed_hook();
                    throw;
                } catch (...) {
                    if (retained_reader) {
                        context_->retire_reader(retained_reader);
                    }
                    if (changed_publication()) {
                        published_ = true;
                        close_writer();
                        writer_.reset();
                        lease_.reset();
                        presence_.reset();
                        throw NativePublicationFailure(std::current_exception());
                    }
                    close_failed_hook();
                    throw;
                }
            }
        }

        template <class Hook> View commit(Hook &&before_visible) {
            return commit_with_space(std::forward<Hook>(before_visible), [](Space &) {});
        }

        View commit() {
            return commit([] {});
        }
    };

    NativeUnitStorage(Folder folder, mapped::UnitSpec selected, Process process = {},
                      typename MappedTraits::boot boot = {},
                      typename MappedTraits::uuids uuids = {},
                      mapped::Access access = mapped::Access::reader,
                      std::optional<PrivateSpaces> overrides = {},
                      std::shared_ptr<Lease> access_owner = {},
                      const mapped::ReadInventory *observed = nullptr)
        : context_(std::make_shared<Context>(
              std::move(folder), std::move(selected), std::move(process), std::move(boot),
              std::move(uuids), access, std::move(overrides), std::move(access_owner),
              observed)) {}

  private:
    template <bool Checked> View capture_latest() const {
        const auto checked_view = [&](Space space,
                                      const std::optional<generations::Checkpoint> &checkpoint) {
            CheckedBackend reader(
                Context::template make_base<CheckedBase>(std::move(space), context_->reader_proof),
                context_->spec.tree_layout);
            return View(std::in_place_index<1>,
                        checkpoint ? reader.latest_from_checkpoint(*checkpoint) : reader.latest());
        };
        context_->check_current();
        if (context_->private_spaces) {
            auto space = context_->private_spaces->latest();
            const auto checkpoint = context_->private_spaces->checkpoint(space);
            auto view = [&] {
                if constexpr (Checked) {
                    return checked_view(std::move(space), checkpoint);
                } else {
                    Backend reader(Context::make_base(std::move(space), context_->reader_proof),
                                   context_->spec.tree_layout);
                    return View(checkpoint ? reader.latest_from_checkpoint(*checkpoint)
                                           : reader.latest());
                }
            }();
            context_->check_current();
            return view;
        }
        for (;;) {
            context_->check_current();
            const auto before = Space::publication(context_->reader_space.context_handle())
                                    .load(std::memory_order_acquire);
            const auto reader = context_->capture_reader();
            try {
                auto view = [&] {
                    if constexpr (Checked) {
                        return checked_view(reader->base->space(), std::nullopt);
                    } else {
                        return View(reader->backend.latest());
                    }
                }();
                context_->check_current();
                const auto after = Space::publication(context_->reader_space.context_handle())
                                       .load(std::memory_order_acquire);
                // Replay or candidate retirement may span this capture. Only
                // a current reader with a stable publication may escape.
                if (before == after && context_->current_reader(reader)) {
                    return view;
                }
            } catch (...) {
                if (context_->current_reader(reader)) {
                    throw;
                }
                // A retired candidate's cache may cover bytes already reused
                // by another writer. Retry through the fresh reader instead.
            }
        }
    }

  public:
    View latest() const {
        return capture_latest<false>();
    }

    View latest_checked() const {
        return capture_latest<store::default_check != store::Checking::checked>();
    }

    // The controller calls this only at its final no-throw activation boundary.
    // Existing captured views retain their original provider context and roots.
    void make_current() noexcept {
        {
            std::lock_guard held(context_->active_mutex);
            context_->rebuild_space.reset();
            context_->rebuild_proof.reset();
        }
        if (context_->private_spaces) {
            context_->private_spaces.reset();
        }
        context_->access.store(mapped::Access::reader, std::memory_order_release);
    }

    const mapped::UnitSpec &spec() const noexcept {
        return context_->spec;
    }

    std::shared_ptr<Proof> active_proof() const {
        context_->check_process();
        std::lock_guard held(context_->active_mutex);
        auto active = context_->active_writer.lock();
        if (!active) {
            throw AuthorityRefused(AuthorityFault::released);
        }
        active->proof->check_exclusive();
        return active->proof;
    }

    std::shared_ptr<RetainedJournal> active_journal(const std::shared_ptr<Proof> &proof) const {
        context_->check_process();
        std::lock_guard held(context_->active_mutex);
        const auto active = context_->active_writer.lock();
        return active && active->proof == proof ? active->journal : nullptr;
    }

    void discard_retained_writer() {
        std::lock_guard held(context_->active_mutex);
        context_->retained_writer.reset();
    }

    std::optional<RetainedWriter> take_retained_writer(const Proof &proof,
                                                       journal::PendingLimits pending_limits = {}) {
        context_->check_process();
        proof.check_exclusive();
        if (proof.database() != context_->spec.naming.handle.database ||
            proof.unit() != context_->spec.naming.handle.unit ||
            proof.purpose() != AuthorityPurpose::unit_writer) {
            throw AuthorityRefused(AuthorityFault::wrong_purpose);
        }
        if constexpr (can_retain_writer) {
            auto retained = [&] {
                std::lock_guard held(context_->active_mutex);
                return std::exchange(context_->retained_writer, std::nullopt);
            }();
            if (retained) {
                try {
                    const auto &file = *retained->journal->file;
                    const auto &head = retained->head;
                    // The same published head alone can miss a writer that made
                    // its journal durable and died before mapped publication.
                    if (retained->space.standing() != mapped::Standing::current ||
                        retained->space.availability() != mapped::Availability::ready ||
                        Space::current_head(retained->space.context_handle()) != head ||
                        file.length() != retained->journal_length) {
                        return {};
                    }
                    const auto &anchor = *head.anchor;
                    const auto preceding = anchor.previous();
                    const auto previous =
                        preceding ? std::optional(journal::TransactionId::from_uuid(*preceding))
                                  : std::nullopt;
                    auto reader = journal::JournalReader<File>::open(file.pin(), pending_limits);
                    if (reader.latest_commit_follows(
                            journal::JournalPosition::decode(anchor.before()), previous,
                            journal::TransactionId::from_uuid(anchor.own()),
                            *retained->journal->committed)) {
                        return retained;
                    }
                } catch (...) {
                    // The ordinary admission path diagnoses and recovers a changed boundary.
                }
            }
        }
        return {};
    }

    std::unique_ptr<Writer> begin() {
        context_->check_current();
        return begin_with(context_->authority.unit(context_->spec.naming.handle.database,
                                                   context_->spec.naming.handle.unit));
    }

    std::unique_ptr<Writer> begin_with(Lease lease, bool retain = false,
                                       std::optional<RetainedWriter> retained = {}) {
        auto proof = lease.proof_handle();
        return make_writer(std::move(proof), std::make_unique<Lease>(std::move(lease)), retain,
                           std::move(retained));
    }

    std::unique_ptr<Writer> begin_borrowing(std::shared_ptr<Proof> proof) {
        return make_writer(std::move(proof), {});
    }

  private:
    std::unique_ptr<Writer> make_writer(std::shared_ptr<Proof> proof, std::unique_ptr<Lease> lease,
                                        bool retain = false,
                                        std::optional<RetainedWriter> retained = {}) {
        context_->check_current();
        if (!proof) {
            throw AuthorityRefused(AuthorityFault::released);
        }
        proof->check_exclusive();
        context_->check_current();
        if (proof->database() != context_->spec.naming.handle.database ||
            proof->unit() != context_->spec.naming.handle.unit ||
            proof->purpose() != AuthorityPurpose::unit_writer) {
            throw AuthorityRefused(AuthorityFault::wrong_purpose);
        }
        auto presence = std::make_shared<WriterPresence>(WriterPresence{std::move(proof)});
        if constexpr (can_retain_writer) {
            if (retain && !context_->private_spaces &&
                context_->access.load(std::memory_order_acquire) != mapped::Access::rebuilding) {
                presence->journal =
                    retained ? std::move(retained->journal) : std::make_shared<RetainedJournal>();
            }
        }
        std::optional<Space> space;
        if (retained) {
            space.emplace(std::move(retained->space));
        }
        {
            std::lock_guard held(context_->active_mutex);
            if (!context_->active_writer.expired()) {
                throw store::InvalidTransaction(store::TransactionFault::writer_active);
            }
            if (context_->rebuild_space) {
                if (!lease && context_->rebuild_proof.lock() == presence->proof) {
                    space.emplace(std::move(*context_->rebuild_space));
                }
                context_->rebuild_space.reset();
                context_->rebuild_proof.reset();
            }
            context_->active_writer = presence;
        }
        return std::unique_ptr<Writer>(
            new Writer(context_, std::move(presence), std::move(lease), std::move(space)));
    }
};

} // namespace gyldan::shared
