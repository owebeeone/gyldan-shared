// The native Journal protocol bound to Engine's owning logical documents.
// The caller retains exclusive unit authority and serializes adapter calls.
#pragma once
#include <algorithm>
#include <concepts>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>
#include <gyldan/core/records.h>
#include <gyldan/engine/journal.h>
#include <gyldan/journal/journal.h>
#include <gyldan/shared/types.h>

namespace gyldan::shared {

enum class JournalPhase { preparing, staging, committing, rolling_back, recovery_sync };
enum class JournalMisuse { wrong_unit, attempt_ended, attempt_failed };

class JournalAdapterStateError : public std::logic_error {
    JournalMisuse reason_;

  public:
    explicit JournalAdapterStateError(JournalMisuse reason)
        : std::logic_error("shared journal adapter state does not permit operation"),
          reason_(reason) {}

    JournalMisuse reason() const noexcept {
        return reason_;
    }
};

struct JournalFault {
    JournalPhase phase;
    core::Uuid handle;
    std::optional<core::Uuid> transaction;
    engine::JournalResult outcome;
    std::exception_ptr error;
    std::exception_ptr primary_error;
    std::optional<journal::CommitStage> commit_stage;
    journal::Cleanup cleanup = journal::Cleanup::not_attempted;
    std::exception_ptr cleanup_error;
    bool stale = false;
};

struct IgnoreJournalFault {
    void operator()(const JournalFault &) const noexcept {}
};

// Engine persists these opaque assembly bytes. Only Shared interprets them;
// JournalPosition still owns its own encoding. The state's own attempt UUID is
// a separate Engine publication field, not a guessed post-commit endpoint.
struct JournalPublication {
    journal::JournalPosition before;
    std::optional<journal::TransactionId> previous;
    friend bool operator==(const JournalPublication &, const JournalPublication &) = default;

    base::Bytes encode() const {
        const auto encoded = before.encode();
        base::Bytes result;
        const auto length = static_cast<std::uint64_t>(encoded.size());
        for (unsigned count = 8; count != 0; --count) {
            result.push_back(static_cast<std::uint8_t>(length >> ((count - 1) * 8)));
        }
        base::append(result, encoded);
        result.push_back(previous ? 1 : 0);
        if (previous) {
            base::append(result, previous->uuid().bytes());
        }
        return result;
    }

    static JournalPublication decode(base::ByteView bytes) {
        if (bytes.size() < 9) {
            throw base::Damaged(base::Damage::cut_short);
        }
        std::uint64_t length = 0;
        for (const auto byte : bytes.first(8)) {
            length = (length << 8) | byte;
        }
        bytes = bytes.subspan(8);
        if (length > bytes.size() - 1) {
            throw base::Damaged(base::Damage::cut_short);
        }
        const auto before =
            journal::JournalPosition::decode(bytes.first(static_cast<std::size_t>(length)));
        bytes = bytes.subspan(static_cast<std::size_t>(length));
        const auto present = bytes.front();
        bytes = bytes.subspan(1);
        if (present == 0 && bytes.empty()) {
            return {before, std::nullopt};
        }
        core::Uuid::Bytes identity{};
        if (present != 1 || bytes.size() != identity.size()) {
            throw base::Damaged(base::Damage::invalid_value);
        }
        std::copy(bytes.begin(), bytes.end(), identity.begin());
        return {before, journal::TransactionId::from_uuid(core::Uuid::from_bytes(identity))};
    }
};

namespace journal_adapter_detail {
inline engine::JournalFailure cause(std::exception_ptr error) noexcept {
    try {
        if (error) {
            std::rethrow_exception(error);
        }
    } catch (const files::IoError &) {
        return engine::JournalFailure::io;
    } catch (...) {
        return engine::JournalFailure::ordinary;
    }
    return engine::JournalFailure::none;
}
} // namespace journal_adapter_detail

// NativeTraits is Journal's public JournalTraits<File, Lock, Process, Reopen>.
// The borrowed lock/process and the reopener's backing folder must outlive all
// adapters, attempts and recovery sources. FailureSink is a nonthrowing session
// notification: it must retain logical reads and retire writable capability
// when fault.stale is true. The exact provider error remains available here.
template <class NativeTraits, class FailureSink = IgnoreJournalFault,
          class ModelTraits = engine::CoreJournalTraits>
class JournalAdapter {
  public:
    using uuid_type = typename ModelTraits::uuid_type;
    using record_type = typename ModelTraits::record_type;
    using commit_type = typename ModelTraits::commit_type;
    using mark_type = journal::JournalPosition;
    using native_writer = journal::JournalWriter<NativeTraits>;
    using native_transaction = journal::JournalTransaction<NativeTraits>;
    using file = typename NativeTraits::file;

  private:
    static_assert(std::copy_constructible<typename NativeTraits::reopener>);
    static_assert(noexcept(std::declval<FailureSink &>()(std::declval<const JournalFault &>())));

    struct State {
        native_writer writer;
        typename NativeTraits::reopener reopen;
        files::PhysicalFile physical;
        uuid_type unit;
        FailureSink sink;
        std::optional<uuid_type> active;
        std::optional<JournalFault> fault;
        std::optional<journal::JournalStagingFailure<NativeTraits>> staging_proof;
        std::optional<uuid_type> failed_attempt;
        bool stale = false;

        State(native_writer source, typename NativeTraits::reopener opener,
              files::PhysicalFile identity, uuid_type handle, FailureSink observer)
            : writer(std::move(source)), reopen(std::move(opener)), physical(identity),
              unit(handle), sink(std::move(observer)) {}

        void failed(JournalFault value) noexcept {
            stale = stale || value.stale;
            fault = value;
            sink(value);
        }

        void ordinary_failure(JournalPhase phase, std::optional<uuid_type> attempt,
                              std::exception_ptr error) noexcept {
            const auto why = journal_adapter_detail::cause(error);
            failed({phase,
                    unit,
                    attempt,
                    {engine::Durability::refused, why, error},
                    error,
                    error,
                    {},
                    journal::Cleanup::not_attempted,
                    {},
                    why == engine::JournalFailure::io && phase != JournalPhase::staging &&
                        phase != JournalPhase::preparing});
        }
    };

    std::shared_ptr<State> state_;

    explicit JournalAdapter(std::shared_ptr<State> state) : state_(std::move(state)) {}

  public:
    class Attempt {
      public:
        using mark_type = journal::JournalPosition;

      private:
        friend class JournalAdapter;
        std::shared_ptr<State> state_;
        std::optional<native_transaction> native_;
        uuid_type transaction_;
        mark_type before_;
        std::optional<journal::TransactionId> previous_;
        bool ended_ = false;
        bool failed_ = false;

        Attempt(std::shared_ptr<State> state, native_transaction source, uuid_type transaction,
                mark_type before, std::optional<journal::TransactionId> previous)
            : state_(std::move(state)), native_(std::move(source)), transaction_(transaction),
              before_(std::move(before)), previous_(previous) {}

        void require_open() const {
            if (ended_ || !native_) {
                throw JournalAdapterStateError(JournalMisuse::attempt_ended);
            }
            if (failed_) {
                throw JournalAdapterStateError(JournalMisuse::attempt_failed);
            }
            if (state_->stale) {
                throw core::StateError(core::StateFault::stale_after_io_failure);
            }
        }

        template <class Document> static void require_replayable(const Document &document) {
            // Reader overrides may admit historical data or impose a tighter local budget.
            // New writes must be replayable by a default open independent of either override.
            try {
                document.require_decode_limits();
            } catch (const core::DecodeBudgetExceeded &) {
                throw core::ValueError(core::ValueFault::value_too_large);
            }
        }

        void finish() noexcept {
            ended_ = true;
            if (state_->active && *state_->active == transaction_) {
                state_->active.reset();
            }
        }

      public:
        Attempt(const Attempt &) = delete;
        Attempt &operator=(const Attempt &) = delete;

        Attempt(Attempt &&other) noexcept
            : state_(std::move(other.state_)), native_(std::move(other.native_)),
              transaction_(other.transaction_), before_(other.before_), previous_(other.previous_),
              ended_(std::exchange(other.ended_, true)), failed_(other.failed_) {}

        Attempt &operator=(Attempt &&) = delete;

        ~Attempt() {
            rollback();
        }

        mark_type before() const {
            return before_;
        }

        base::Bytes publication_bytes() const {
            return JournalPublication{before_, previous_}.encode();
        }

        std::optional<journal::TransactionId> previous_transaction() const noexcept {
            return previous_;
        }

        uuid_type transaction_id() const noexcept {
            return transaction_;
        }

        void add(const record_type &record) {
            add_batch(std::span<const record_type>(&record, 1));
        }

        void add_batch(std::span<const record_type> records) {
            require_open();
            // No borrowed Core bytes escape this call. Native Journal owns the
            // staged records and preflights the entire logical call atomically.
            std::vector<base::ByteView> bytes;
            bytes.reserve(records.size());
            for (const auto &record : records) {
                require_replayable(record);
                bytes.emplace_back(record.encoded());
            }
            try {
                native_->add_batch(bytes);
            } catch (...) {
                const auto error = std::current_exception();
                if (journal_adapter_detail::cause(error) == engine::JournalFailure::io) {
                    try {
                        state_->staging_proof = state_->writer.staging_failure(
                            journal::TransactionId::from_uuid(transaction_));
                        state_->failed_attempt = transaction_;
                    } catch (...) { /* The original staging error remains primary. */
                    }
                }
                state_->ordinary_failure(JournalPhase::staging, transaction_, error);
                if (journal_adapter_detail::cause(error) == engine::JournalFailure::io) {
                    failed_ = true;
                } else {
                    try {
                        failed_ = state_->writer.health() == journal::WriterHealth::stopped;
                    } catch (...) {
                        failed_ = true;
                    }
                }
                if (journal_adapter_detail::cause(error) == engine::JournalFailure::io) {
                    throw engine::JournalError(
                        engine::JournalPhase::staging,
                        {engine::Durability::refused, engine::JournalFailure::io, error});
                }
                std::rethrow_exception(error);
            }
        }

        engine::JournalResult make_durable(const commit_type &body) {
            require_open();
            require_replayable(body);
            try {
                static_cast<void>(native_->commit(body.encoded()));
                finish();
                return engine::JournalResult::confirmed();
            } catch (const journal::CommitOutcomeUnknown &error) {
                const auto original = std::current_exception();
                const auto why = journal_adapter_detail::cause(error.primary_error());
                const engine::JournalResult result{engine::Durability::unknown, why,
                                                   error.primary_error(), error.cleanup_error()};
                state_->failed({JournalPhase::committing, state_->unit, transaction_, result,
                                original, error.primary_error(), error.stage(), error.cleanup(),
                                error.cleanup_error(), true});
                finish();
                return result;
            } catch (...) {
                const auto error = std::current_exception();
                state_->ordinary_failure(JournalPhase::committing, transaction_, error);
                if (journal_adapter_detail::cause(error) == engine::JournalFailure::io) {
                    failed_ = true;
                }
                if (journal_adapter_detail::cause(error) == engine::JournalFailure::io) {
                    throw engine::JournalError(
                        engine::JournalPhase::commit,
                        {engine::Durability::refused, engine::JournalFailure::io, error});
                }
                std::rethrow_exception(error);
            }
        }

        void rollback() noexcept {
            if (!ended_ && native_) {
                // A child's destruction must not abort the parent's attempt or
                // notify its session through a borrowed observer.
                try {
                    static_cast<void>(state_->writer.health());
                } catch (const journal::JournalStateError &error) {
                    if (error.misuse() == journal::Misuse::opened_before_fork) {
                        ended_ = true;
                        return;
                    }
                } catch (...) {
                }
                try {
                    native_->rollback();
                } catch (...) {
                    state_->ordinary_failure(JournalPhase::rolling_back, transaction_,
                                             std::current_exception());
                }
                finish();
            }
        }

        const std::optional<JournalFault> &last_failure() const noexcept {
            return state_->fault;
        }
    };

    static JournalAdapter open(file source, const typename NativeTraits::lock &held,
                               const typename NativeTraits::process &process,
                               typename NativeTraits::reopener reopen, uuid_type owning_unit,
                               journal::WriterOptions options = {}, FailureSink sink = {},
                               std::optional<journal::RecordEncoding> encoding = {}) {
        const auto physical = source.physical();
        auto retained = reopen;
        auto writer =
            native_writer::open(std::move(source), held, process, std::move(reopen), options);
        constexpr auto supported = core::NumericCodec::to_external(core::record_encoding_version);
        static_assert(supported <= std::numeric_limits<std::uint32_t>::max());
        if (writer.header().records !=
            encoding.value_or(journal::RecordEncoding::of(static_cast<std::uint32_t>(supported)))) {
            throw DatabaseRefused(Refusal::unsupported_format,
                                  catalog::UnitId::from_uuid(owning_unit));
        }
        return JournalAdapter(std::make_shared<State>(std::move(writer), std::move(retained),
                                                      physical, owning_unit, std::move(sink)));
    }

    template <files::File CapturedFile>
    static JournalAdapter recover_open(file source, const typename NativeTraits::lock &held,
                                       const typename NativeTraits::process &process,
                                       typename NativeTraits::reopener reopen,
                                       uuid_type owning_unit,
                                       journal::JournalRecoveryInput<CapturedFile> input,
                                       journal::WriterOptions options = {}, FailureSink sink = {}) {
        constexpr auto supported = core::NumericCodec::to_external(core::record_encoding_version);
        static_assert(supported <= std::numeric_limits<std::uint32_t>::max());
        if (input.header().records !=
            journal::RecordEncoding::of(static_cast<std::uint32_t>(supported))) {
            throw DatabaseRefused(Refusal::unsupported_format,
                                  catalog::UnitId::from_uuid(owning_unit));
        }
        const auto physical = source.physical();
        auto retained = reopen;
        auto writer = native_writer::recover_open(std::move(source), held, process,
                                                  std::move(reopen), std::move(input), options);
        return JournalAdapter(std::make_shared<State>(std::move(writer), std::move(retained),
                                                      physical, owning_unit, std::move(sink)));
    }

    void prepare() const {
        if (state_->stale) {
            throw core::StateError(core::StateFault::stale_after_io_failure);
        }
        try {
            state_->writer.prepare();
        } catch (...) {
            state_->ordinary_failure(JournalPhase::preparing, std::nullopt,
                                     std::current_exception());
            throw;
        }
    }

    JournalAdapter recover_after_staging_failure(uuid_type transaction,
                                                 const typename NativeTraits::lock &held,
                                                 const typename NativeTraits::process &process,
                                                 typename NativeTraits::reopener reopen,
                                                 journal::WriterOptions options = {}) const {
        if (state_->failed_attempt != transaction || !state_->staging_proof) {
            throw JournalAdapterStateError(JournalMisuse::attempt_failed);
        }
        auto retained = reopen;
        auto source = reopen();
        auto writer = native_writer::resume_after_staging_failure(
            std::move(source), held, process, std::move(reopen), *state_->staging_proof, options);
        return JournalAdapter(std::make_shared<State>(
            std::move(writer), std::move(retained), state_->physical, state_->unit, state_->sink));
    }

    Attempt begin(uuid_type nominated_unit, uuid_type transaction) const {
        if (nominated_unit != state_->unit) {
            throw JournalAdapterStateError(JournalMisuse::wrong_unit);
        }
        if (state_->active) {
            throw core::StateError(core::StateFault::transaction_open);
        }
        try {
            prepare();
        } catch (const files::IoError &) {
            throw engine::JournalError(engine::JournalPhase::staging,
                                       {engine::Durability::refused, engine::JournalFailure::io,
                                        std::current_exception()});
        }
        const auto before = state_->writer.position();
        const auto previous = state_->writer.last_commit();
        auto native = state_->writer.begin(journal::TransactionId::from_uuid(transaction));
        state_->active = transaction;
        return Attempt(state_, std::move(native), transaction, before, previous);
    }

    mark_type position() const {
        return state_->writer.position();
    }

    const journal::JournalHeader &header() const {
        return state_->writer.header();
    }

    std::optional<journal::TransactionId> last_commit() const {
        return state_->writer.last_commit();
    }

    journal::WriterHealth health() const {
        return state_->writer.health();
    }

    const std::optional<JournalFault> &last_failure() const noexcept {
        return state_->fault;
    }

    bool stale() const noexcept {
        return state_->stale;
    }

    // Recovery first validates its fixed input, then calls this explicit
    // durability barrier under the same exclusive unit authority before apply.
    void sync_recovery_input() const {
        static_cast<void>(state_->writer.health()); // checks borrowed process/authority
        try {
            auto fresh = state_->reopen();
            if (fresh.physical() != state_->physical) {
                throw journal::JournalRecoveryRefused(
                    journal::RecoveryFault::untrusted_commit_boundary);
            }
            fresh.sync();
        } catch (...) {
            state_->ordinary_failure(JournalPhase::recovery_sync, std::nullopt,
                                     std::current_exception());
            throw;
        }
    }
};

} // namespace gyldan::shared
