// The production bridge from Shared's two-pass native catch-up protocol to
// Engine's unchanged model receiver. No journal write or model planner runs.
#pragma once
#include <map>
#include <optional>
#include <utility>
#include <gyldan/engine/database.h>
#include <gyldan/shared/native_factory.h>
#include <gyldan/shared/native_replay.h>
#include <gyldan/shared/recovery.h>

namespace gyldan::shared {
template <class Factory> class EngineRecoveryReceiver {
  public:
    using Database = engine::BasicDatabase<Factory>;
    using Storage = typename Factory::Storage;
    using View = typename Storage::View;
    using EngineReceiver = typename Database::template BasicReplayReceiver<NativeMarkEncoding>;
    using StreamRecords = void;
    using Plan = NativeReplayEffects;
    using Header = engine::BasicReplayHeader<JournalPublication>;

    struct Candidate {
        Plan plan;
        RecoveryAnchor anchor;
        View owner_before;
        std::optional<typename EngineReceiver::Candidate> engine;
        bool visible = false;
        bool aborted = false;
    };

  private:
    Storage storage_;
    View captured_;
    UnitId unit_;
    core::Uuid database_;
    typename Database::ReplayMode mode_;
    EngineReceiver receiver_;
    std::optional<engine::UnitDescriptor> descriptor_;
    std::optional<RecoveryAnchor> represented_;
    JournalPublication cursor_;
    core::DecodeLimits limits_;
    detail::ReplayPaging paging_;
    std::shared_ptr<const detail::StructuralIndex> lifecycle_;
    std::optional<journal::TransactionId> represented_input_;
    std::optional<journal::TransactionId> last_preflight_;

    // One contiguous, validated coordinate interval per source-created unit.
    // The journal's sequential numbered changes prove every interior point;
    // no transaction documents or whole-history UUID index are retained.
    struct Frontier {
        core::ChangeNumber first;
        core::ChangeNumber last;
        bool closed = false;
    };

    std::map<core::Uuid, Frontier> frontiers_;

    template <class Provider> static View recovery_view(const Provider &provider) {
        if constexpr (requires { provider.latest_checked(); }) {
            return provider.latest_checked();
        } else {
            return provider.latest();
        }
    }

    [[noreturn]] void mismatch() const {
        throw RecoveryRefused(RecoveryFault::journal_mismatch, cursor_.before);
    }

    bool witnessed(core::LayerChange point) const {
        // The replay plan checked Main's evidence for a deleted source.
        if (lifecycle_ && lifecycle_->deleted(point.handle)) {
            return true;
        }
        const auto found = frontiers_.find(point.handle);
        return found != frontiers_.end() && point.change >= found->second.first &&
               point.change <= found->second.last;
    }

    void advance(const Header &header) {
        const auto zero = core::ChangeNumber::before_first();
        if (header.kind == engine::ReplayKind::root) {
            if (!frontiers_.emplace(header.handle, Frontier{zero, zero}).second) {
                mismatch();
            }
            return;
        }
        const auto journal_owner = frontiers_.find(header.journal_handle);
        if (journal_owner != frontiers_.end() &&
            (journal_owner->second.closed || journal_owner->second.last != header.after_change)) {
            mismatch();
        }
        if (header.kind == engine::ReplayKind::child) {
            if (!frontiers_.emplace(header.handle, Frontier{zero, zero}).second) {
                mismatch();
            }
            return;
        }
        auto [position, inserted] = frontiers_.try_emplace(
            header.handle, Frontier{header.after_change, header.after_change});
        static_cast<void>(inserted);
        if (position->second.closed || position->second.last != header.after_change) {
            mismatch();
        }
        if (header.change) {
            position->second.last = *header.change;
        }
        if (header.kind == engine::ReplayKind::close) {
            position->second.closed = true;
        }
    }

    bool owner_visible(const Candidate &candidate) const noexcept {
        try {
            auto current = [&] {
                // Internal publication classification uses the already-owned
                // native reader even if its facade just became stale.
                if constexpr (requires { storage_.native().latest(); }) {
                    return recovery_view(storage_.native());
                } else {
                    return recovery_view(storage_);
                }
            }();
            const auto link = engine::ModelLayout<Storage>::publication(current);
            if (link && link->attempt == candidate.anchor.own.uuid() &&
                JournalPublication::decode(link->prior) ==
                    JournalPublication{candidate.anchor.before, candidate.anchor.previous}) {
                return true;
            }
            // Child storage may have published its initial checkpoint while
            // its parent's attempt has not. That is not parent visibility.
            return current.generation() != candidate.owner_before.generation();
        } catch (...) {
            // A fallible confirmation cannot authorize rollback of a native
            // publication already reported visible by its provider.
            return true;
        }
    }

    struct Applying {
        EngineRecoveryReceiver &owner;
        Candidate &candidate;

        struct Token {};

        Token prepare(const Header &header) {
            candidate.engine.emplace(owner.receiver_.prepare(header));
            return {};
        }

        void apply(Token &, const core::Record &record,
                   std::optional<core::OperationNumber> operation) {
            owner.receiver_.apply(*candidate.engine, record, operation);
        }

        void defer_stores(Token &, std::shared_ptr<const engine::replay_detail::EffectDirectory> stores) {
            owner.receiver_.defer_stores(*candidate.engine, std::move(stores));
        }

        void publish(Token &) {
            try {
                owner.receiver_.publish(*candidate.engine);
                candidate.visible = true;
            } catch (const NativePublicationFailure &) {
                candidate.visible = owner.owner_visible(candidate);
                throw;
            }
        }

        void abort(Token &) noexcept {
            owner.abort(candidate);
        }
    };

  public:
    // The controller supplies a validated/adopted Engine owner and this exact
    // captured journal-owner view under its retained authority. Initial child
    // adoption and native Mapped trust/lineage remain controller obligations.
    EngineRecoveryReceiver(
        Database database, Storage storage, View captured, UnitId unit, JournalPublication initial,
        typename Database::ReplayMode mode,
        typename Database::ChildReplayPolicy children = Database::ChildReplayPolicy::adoption_only,
        core::DecodeLimits limits = {},
        std::shared_ptr<const detail::StructuralIndex> lifecycle = {},
        detail::ReplayPaging paging = {})
        : storage_(std::move(storage)), captured_(std::move(captured)), unit_(unit),
          database_(database.uuid()), mode_(mode),
          receiver_(std::move(database), NativeMarkEncoding{}, mode, children),
          cursor_(std::move(initial)), limits_(limits), paging_(std::move(paging)),
          lifecycle_(std::move(lifecycle)) {
        if (!captured_.empty()) {
            descriptor_ = engine::UnitMetadata<Storage>::require(captured_);
            if (descriptor_->database_uuid != database_ ||
                descriptor_->definition.id != unit_.uuid()) {
                mismatch();
            }
            if (const auto link = engine::ModelLayout<Storage>::publication(captured_)) {
                const auto prior = JournalPublication::decode(link->prior);
                represented_ = RecoveryAnchor{prior.before, prior.previous,
                                              journal::TransactionId::from_uuid(link->attempt)};
                cursor_ = prior;
            }
            frontiers_.emplace(unit_.uuid(), Frontier{descriptor_->change, descriptor_->change,
                                                      descriptor_->closed});
        }
    }

    const std::optional<RecoveryAnchor> &represented() const noexcept {
        return represented_;
    }

    void verify_initial() const {
        if (represented_) {
            mismatch();
        }
        if (captured_.empty() && mode_ == Database::ReplayMode::fresh) {
            return;
        }
        if (descriptor_ && !descriptor_->definition.links.empty() &&
            descriptor_->change == core::ChangeNumber::before_first() &&
            mode_ == Database::ReplayMode::catch_up) {
            return;
        }
        throw DatabaseRefused(Refusal::not_trusted, unit_);
    }

    void verify_current(const RecoveryAnchor &anchor) const {
        if (!represented_ || *represented_ != anchor || !descriptor_) {
            mismatch();
        }
        const auto current = recovery_view(storage_);
        if (current.generation() != captured_.generation()) {
            mismatch();
        }
        auto copy = captured_;
        const auto link = engine::ModelLayout<Storage>::publication(copy);
        if (!link || link->attempt != anchor.own.uuid() ||
            JournalPublication::decode(link->prior) !=
                JournalPublication{anchor.before, anchor.previous}) {
            mismatch();
        }
    }

    void verify_represented(const auto &transaction) {
        if (!represented_ || transaction.id != represented_->own) {
            mismatch();
        }
        verify_current(*represented_);
        const auto plan = decode_effects(transaction, transaction.records, unit_,
                                         {represented_->before, represented_->previous}, limits_, paging_);
        const auto &header = plan.header();
        if (header.change.value_or(header.after_change) != descriptor_->change) {
            mismatch();
        }
        represented_input_ = transaction.id;
    }

    void validate_dependencies(const auto &transaction) {
        const auto plan = decode_effects(transaction, transaction.records, unit_, cursor_, limits_, paging_);
        const auto &header = plan.header();
        try {
            // Engine enumerates dependencies; the witness authorizes only
            // coordinates established by eligible earlier source units.
            static_cast<void>(receiver_.required_dependencies(header));
            receiver_.validate_dependencies(
                header, [&](core::LayerChange point) { return witnessed(point); });
        } catch (const base::Damaged &) {
            throw RecoveryRefused(RecoveryFault::missing_dependencies, cursor_.before);
        }
        if (represented_input_ != transaction.id) {
            advance(header);
        }
        represented_input_.reset();
        last_preflight_ = transaction.id;
        cursor_ = {transaction.end, transaction.id};
    }

    void preflight(const auto &transaction) const {
        if (last_preflight_ != transaction.id) {
            mismatch();
        }
    }

    Candidate prepare(const auto &transaction,
                      const RecoveryAnchor &anchor) {
        return {decode_effects(transaction, transaction.records, unit_,
                               {anchor.before, anchor.previous}, limits_, paging_),
                anchor, recovery_view(storage_), {}, false, false};
    }

    void apply(Candidate &candidate, const auto &transaction) {
        if (candidate.anchor.own != transaction.id) {
            mismatch();
        }
        Applying adapter{*this, candidate};
        candidate.plan.apply(adapter);
    }

    void publish(Candidate &candidate) const {
        if (!candidate.visible) {
            mismatch();
        }
    }

    bool published(const Candidate &candidate) const noexcept {
        return candidate.visible;
    }

    void abort(Candidate &candidate) noexcept {
        if (!candidate.visible && !candidate.aborted && candidate.engine) {
            receiver_.abort(*candidate.engine);
            candidate.aborted = true;
        }
    }

    // Only the controller calls finish, after catch_up has validated/applied
    // the complete captured input. A failed/partial receiver is never exposed.
    Database finish() {
        return receiver_.finish();
    }
};
} // namespace gyldan::shared
