// Candidate writer only. The assembly selects the journal encoding and owns
// the exclusive writer for the lifetime of the attempt.
#pragma once
#include <exception>
#include <optional>
#include <span>
#include <gyldan/core/transaction_stream_codec.h>
#include <gyldan/engine/transaction_workspace.h>
#include <gyldan/shared/journal_adapter.h>

namespace gyldan::shared::stream {
template <class Traits>
class JournalAttempt final : public engine::stream::Attempt<journal::JournalPosition> {
    using Writer = journal::JournalWriter<Traits>;
    using Native = journal::JournalTransaction<Traits>;
    using Operation = core::stream::Operation;
    using Metadata = core::stream::Metadata;

    Writer &writer_;
    core::Uuid owner_, attempt_;
    std::optional<Native> native_;
    journal::JournalPosition before_;
    bool poisoned_ = false;

    [[noreturn]] void staging_error() const {
        throw engine::JournalError(
            engine::JournalPhase::staging,
            {engine::Durability::refused, engine::JournalFailure::io, std::current_exception()},
            owner_, attempt_);
    }

    Native begin() {
        try {
            return writer_.begin(journal::TransactionId::from_uuid(attempt_));
        } catch (const files::IoError &) {
            staging_error();
        }
    }

    void require_open() const {
        if (!native_) {
            throw JournalAdapterStateError(JournalMisuse::attempt_ended);
        }
        if (poisoned_) {
            throw JournalAdapterStateError(JournalMisuse::attempt_failed);
        }
    }

    void append(base::ByteView bytes) {
        try {
            // Single-record batch preflights allocation before changing even
            // the buffered prefix. Never retain a call-sized list of views.
            native_->add_batch(std::span<const base::ByteView>(&bytes, 1));
        } catch (const files::IoError &) {
            poisoned_ = true;
            staging_error();
        } catch (...) {
            poisoned_ = writer_.health() == journal::WriterHealth::stopped;
            throw;
        }
    }

    void record(const core::Record &row) {
        try {
            row.require_decode_limits();
        } catch (const core::DecodeBudgetExceeded &) {
            throw core::ValueError(core::ValueFault::value_too_large);
        }
        append(row.encoded());
    }

  public:
    JournalAttempt(journal::JournalWriter<Traits> &writer, core::Uuid owner, core::Uuid attempt,
                   const core::Record &opening)
        : writer_(writer), owner_(owner), attempt_(attempt), native_(begin()),
          before_(writer.position()) {
        record(opening);
    }

    JournalAttempt(const JournalAttempt &) = delete;
    JournalAttempt &operator=(const JournalAttempt &) = delete;

    const journal::JournalPosition &before() const noexcept override {
        return before_;
    }

    bool poisoned() const noexcept override {
        return poisoned_;
    }

    void stage(const core::stream::Sequence<Operation> &call) override {
        require_open();
        auto cursor = call.open();
        bool emitted = false;
        try {
            while (auto row = cursor->next()) {
                record(row->record);
                emitted = true;
            }
        } catch (...) {
            poisoned_ = poisoned_ || emitted;
            throw;
        }
    }

    engine::JournalResult make_durable(const core::stream::Commit &terminal,
                                       const core::stream::Sequence<Metadata> &metadata) override {
        require_open();
        base::Bytes body;
        try {
            body = core::stream::encode_metadata(terminal, metadata,
                                                 [&](base::ByteView page) { append(page); });
        } catch (...) {
            poisoned_ = true;
            throw;
        }
        // Consume the transaction exactly once. The native destructor rolls
        // back a definite refusal and never rolls back an uncertain commit.
        auto transaction = std::move(*native_);
        native_.reset();
        try {
            transaction.commit(body);
            return engine::JournalResult::confirmed();
        } catch (const journal::CommitOutcomeUnknown &error) {
            return {engine::Durability::unknown,
                    journal_adapter_detail::cause(error.primary_error()), error.primary_error(),
                    error.cleanup_error()};
        } catch (...) {
            const auto error = std::current_exception();
            return {engine::Durability::refused, journal_adapter_detail::cause(error), error};
        }
    }

    void rollback() noexcept override {
        native_.reset();
    }
};
} // namespace gyldan::shared::stream
