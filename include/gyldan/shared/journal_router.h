// Each Engine attempt receives a fresh native writer under the storage
// writer's existing unit lease. No stopped writer survives reacquisition.
#pragma once
#include <functional>
#include <memory>
#include <map>
#include <mutex>
#include <optional>
#include <type_traits>
#include <utility>
#include <gyldan/shared/authority.h>
#include <gyldan/shared/journal_adapter.h>
#include <gyldan/shared/session.h>
#include <gyldan/shared/structural_index.h>

namespace gyldan::shared {

// Owned by one storage writer. A clean publication may retain the file for
// the next writer, but every journal adapter still borrows its own lease.
template <class File> struct WriterJournal {
    std::optional<File> file;
    std::optional<journal::JournalPosition> committed;
};

template <class Folder, class Proof, class Process> struct JournalBinding {
    using folder_type = Folder;
    using proof_type = Proof;
    using process_type = Process;
    Folder folder;
    files::FileName filename;
    std::shared_ptr<Proof> proof;
    std::shared_ptr<const Process> process;
    std::shared_ptr<WriterJournal<typename Folder::file>> writer_journal{};
    std::function<void(core::Uuid, const core::Record &)> check_structure{};
};

// Diagnostics must be nonthrowing. Keeping this sink separate from the native
// adapter lets every independently written unit stale the same session.
template <class Control, class Diagnostics = IgnoreJournalFault> struct SessionJournalSink {
    std::shared_ptr<Control> session;
    Diagnostics diagnostics{};

    void operator()(const JournalFault &fault) const noexcept {
        static_assert(noexcept(diagnostics(fault)));
        if (fault.stale && session) {
            session->mark_stale();
        }
        diagnostics(fault);
    }
};

// Lookup(core::Uuid) returns JournalBinding for the selected opened location.
// It is called AFTER the Engine has started its NativeUnitStorage writer;
// the binding supplies that writer's active_proof(), not a newly acquired lock.
// Lookup owns database/location policy and must select an inventoried journal
// for the nominated unit. Folder, proof, process and reopener remain owned by
// the attempt even when temporary lookup results or the router are destroyed.
template <class Lookup, class FailureSink = IgnoreJournalFault, class Observer = NoWatch>
class JournalRouter {
    using Binding = std::remove_cvref_t<std::invoke_result_t<Lookup &, core::Uuid>>;
    using Folder = typename Binding::folder_type;
    using Proof = typename Binding::proof_type;
    using Process = typename Binding::process_type;

    struct Reopen {
        std::shared_ptr<Binding> binding;

        typename Folder::file operator()() const {
            return binding->folder.open(binding->filename, {files::FileAccess::read_write});
        }
    };

    using NativeTraits = journal::JournalTraits<typename Folder::file, Proof, Process, Reopen>;
    using Adapter = JournalAdapter<NativeTraits, FailureSink>;

    struct RecoverySlot {
        core::Uuid transaction;
        std::optional<Adapter> failed;

        explicit RecoverySlot(core::Uuid attempt) : transaction(attempt) {}
    };

    struct State {
        Lookup lookup;
        FailureSink failure;
        Observer observer;
        journal::WriterOptions options;
        std::mutex recovery_mutex;
        std::map<core::Uuid, std::shared_ptr<RecoverySlot>> recovery;

        State(Lookup source, FailureSink sink, Observer watch, journal::WriterOptions buffering)
            : lookup(std::move(source)), failure(std::move(sink)), observer(std::move(watch)),
              options(buffering) {}
    };

    std::shared_ptr<State> state_;

  public:
    class Attempt {
        friend class JournalRouter;
        std::shared_ptr<State> owner_;
        std::shared_ptr<Binding> binding_;
        Adapter adapter_;
        typename Adapter::Attempt native_;
        core::Uuid unit_;
        core::Uuid transaction_;
        std::shared_ptr<RecoverySlot> recovery_;

        Attempt(std::shared_ptr<State> owner, std::shared_ptr<Binding> binding, Adapter adapter,
                typename Adapter::Attempt source, core::Uuid handle, core::Uuid transaction,
                std::shared_ptr<RecoverySlot> recovery)
            : owner_(std::move(owner)), binding_(std::move(binding)), adapter_(std::move(adapter)),
              native_(std::move(source)), unit_(handle), transaction_(transaction),
              recovery_(std::move(recovery)) {}

        void remember(const engine::JournalError &error) noexcept {
            if (error.phase() == engine::JournalPhase::staging &&
                error.result().failure == engine::JournalFailure::io &&
                error.result().durability == engine::Durability::refused) {
                try {
                    std::lock_guard held(owner_->recovery_mutex);
                    recovery_->failed = adapter_;
                } catch (...) { /* Preserve the original native failure. */
                }
            }
        }

      public:
        using mark_type = journal::JournalPosition;
        Attempt(const Attempt &) = delete;
        Attempt &operator=(const Attempt &) = delete;
        Attempt(Attempt &&) noexcept = default;
        Attempt &operator=(Attempt &&) = delete;

        mark_type before() const {
            return native_.before();
        }

        std::optional<journal::TransactionId> previous_transaction() const noexcept {
            return native_.previous_transaction();
        }

        base::Bytes publication_bytes() const {
            return native_.publication_bytes();
        }

        void add(const core::Record &record) {
            add_batch(std::span<const core::Record>(&record, 1));
        }

        void check_batch(std::span<const core::Record> records) {
            if (!binding_->check_structure) {
                return;
            }
            for (const auto &record : records) {
                const auto kind = record.wire().kind;
                if (kind == core::RecordKind::Child || kind == core::RecordKind::Merge) {
                    binding_->check_structure(transaction_, record);
                }
            }
        }

        void add_batch(std::span<const core::Record> records) {
            try {
                check_batch(records);
                native_.add_batch(records);
            } catch (const engine::JournalError &error) {
                remember(error);
                throw;
            }
        }

        engine::JournalResult make_durable(const core::CommitBody &body) {
            const auto result = native_.make_durable(body);
            if (result.durability == engine::Durability::confirmed) {
                try {
                    owner_->observer.reached(Point::record_durable,
                                             catalog::UnitId::from_uuid(unit_));
                } catch (...) {
                    // The observer runs after confirmed durability. Preserve
                    // that fact and retire writing; never relabel it an abort.
                    const auto error = std::current_exception();
                    const engine::JournalResult confirmed{engine::Durability::confirmed,
                                                          engine::JournalFailure::ordinary, error};
                    owner_->failure({JournalPhase::committing,
                                     unit_,
                                     transaction_,
                                     confirmed,
                                     error,
                                     error,
                                     {},
                                     journal::Cleanup::not_attempted,
                                     {},
                                     true});
                    throw engine::JournalError(engine::JournalPhase::commit, confirmed);
                }
                if (binding_->writer_journal) {
                    try {
                        binding_->writer_journal->committed = adapter_.position();
                    } catch (...) {
                        // Recording an optional receipt cannot fail a durable commit.
                    }
                }
            }
            return result;
        }

        void rollback() noexcept {
            native_.rollback();
        }

        const Adapter &adapter() const noexcept {
            return adapter_;
        }
    };

    JournalRouter(Lookup lookup, FailureSink failure = {}, Observer observer = {},
                  journal::WriterOptions options = {})
        : state_(std::make_shared<State>(std::move(lookup), std::move(failure), std::move(observer),
                                         options)) {}

    // Engine acquires the selected Native writer authority before calling this
    // hook, and calls it before drawing a new attempt UUID. A stopped writer is
    // replaced through Journal's owner-issued definite-noncommit proof.
    void recover_after_staging_failure(core::Uuid unit, core::Uuid transaction) const {
        try {
            recover_staging(unit, transaction);
        } catch (const files::IoError &) {
            const auto error = std::current_exception();
            const engine::JournalResult result{engine::Durability::refused,
                                               engine::JournalFailure::io, error};
            state_->failure({JournalPhase::preparing,
                             unit,
                             transaction,
                             result,
                             error,
                             error,
                             {},
                             journal::Cleanup::not_attempted,
                             {},
                             false});
            throw engine::JournalError(engine::JournalPhase::staging, result);
        }
    }

    Attempt begin(core::Uuid nominated_unit, core::Uuid transaction) const {
        try {
            return begin_opened(nominated_unit, transaction);
        } catch (const files::IoError &) {
            const auto error = std::current_exception();
            const engine::JournalResult result{engine::Durability::refused,
                                               engine::JournalFailure::io, error};
            state_->failure({JournalPhase::preparing,
                             nominated_unit,
                             transaction,
                             result,
                             error,
                             error,
                             {},
                             journal::Cleanup::not_attempted,
                             {},
                             false});
            throw engine::JournalError(engine::JournalPhase::staging, result);
        }
    }

  private:
    void recover_staging(core::Uuid unit, core::Uuid transaction) const {
        std::shared_ptr<RecoverySlot> recovery;
        {
            std::lock_guard held(state_->recovery_mutex);
            const auto found = state_->recovery.find(unit);
            if (found == state_->recovery.end() || !found->second->failed) {
                return;
            }
            recovery = found->second;
            if (recovery->transaction != transaction) {
                throw JournalAdapterStateError(JournalMisuse::attempt_failed);
            }
        }
        auto binding = std::make_shared<Binding>(std::invoke(state_->lookup, unit));
        check_binding(*binding, unit);
        auto restored = recovery->failed->recover_after_staging_failure(
            transaction, *binding->proof, *binding->process, Reopen{binding}, state_->options);
        static_cast<void>(restored);
        std::lock_guard held(state_->recovery_mutex);
        recovery->failed.reset();
    }

    static void check_binding(const Binding &binding, core::Uuid nominated_unit) {
        if (!binding.proof || !binding.process) {
            throw core::StateError(core::StateFault::no_provider);
        }
        binding.proof->check_exclusive();
        if (binding.proof->unit() != catalog::UnitId::from_uuid(nominated_unit) ||
            binding.proof->purpose() != AuthorityPurpose::unit_writer) {
            throw AuthorityRefused(AuthorityFault::wrong_purpose);
        }
    }

    Attempt begin_opened(core::Uuid nominated_unit, core::Uuid transaction) const {
        auto binding = std::make_shared<Binding>(std::invoke(state_->lookup, nominated_unit));
        check_binding(*binding, nominated_unit);
        auto recovery = std::make_shared<RecoverySlot>(transaction);
        {
            std::lock_guard held(state_->recovery_mutex);
            const auto found = state_->recovery.find(nominated_unit);
            if (found != state_->recovery.end() && found->second->failed) {
                throw JournalAdapterStateError(JournalMisuse::attempt_failed);
            }
            state_->recovery.insert_or_assign(nominated_unit, recovery);
        }
        auto file = [&] {
            if constexpr (files::PinnableFile<typename Folder::file>) {
                if (auto &retained = binding->writer_journal) {
                    retained->committed.reset();
                    if (!retained->file) {
                        retained->file.emplace(Reopen{binding}());
                    }
                    return retained->file->pin();
                }
            }
            return Reopen{binding}();
        }();
        auto adapter = Adapter::open(std::move(file), *binding->proof, *binding->process,
                                     Reopen{binding}, nominated_unit, state_->options,
                                     state_->failure, binding->check_structure
                                         ? std::optional(detail::structural_test_header().records)
                                         : std::nullopt);
        auto native = adapter.begin(nominated_unit, transaction);
        return Attempt(state_, std::move(binding), std::move(adapter), std::move(native),
                       nominated_unit, transaction, std::move(recovery));
    }
};

template <class Lookup, class FailureSink = IgnoreJournalFault, class Observer = NoWatch>
JournalRouter(Lookup, FailureSink = {}, Observer = {}, journal::WriterOptions = {})
    -> JournalRouter<Lookup, FailureSink, Observer>;

} // namespace gyldan::shared
