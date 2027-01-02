// The public Shared value owns a normal Core storage. A provider wrapper keeps
// diagnostics and native session lifetime when a caller takes its Core value.
#pragma once
#include <functional>
#include <memory>
#include <map>
#include <string_view>
#include <utility>
#include <vector>
#include <gyldan/core/storage.h>
#include <gyldan/engine/journal.h>
#include <gyldan/engine/read_index.h>
#include <gyldan/engine/structural_audit.h>
#include <gyldan/shared/sealing_failure.h>
#include <gyldan/shared/logging.h>
#include <gyldan/shared/types.h>

namespace gyldan::shared {
using Handle = core::Handle;
using KeyError = core::KeyError;
using KeyFault = core::KeyFault;
using ValueError = core::ValueError;
using ValueFault = core::ValueFault;
using StateError = core::StateError;
using StateFault = core::StateFault;
using WriterBusy = core::WriterBusy;
using CommitOutcomeUnknown = core::CommitOutcomeUnknown;
using JournalError = engine::JournalError;
using JournalErrorPhase = engine::JournalPhase;
using JournalResult = engine::JournalResult;
using Durability = engine::Durability;
using JournalFailure = engine::JournalFailure;
using CreationFailed = files::CreationFailed;
using TemporaryFileFailed = files::TemporaryFileFailed;
using ReplacementFailed = files::ReplacementFailed;
using CleanupFailed = files::CleanupFailed;
using CreationObservation = files::CreationObservation;
using TemporaryFileObservation = files::TemporaryFileObservation;
using ReplacementObservation = files::ReplacementObservation;
using EntryObservation = files::EntryObservation;
using EntryPresence = files::EntryPresence;
using EntryDurability = files::EntryDurability;
using PhysicalFile = files::PhysicalFile;
using CatalogReplacementRefused = catalog::ReplacementRefused;
using CatalogLookupState = catalog::LookupState;

enum class HandleState { active, waiting, deleted, unknown };

// Waiting means that the handle is permanently refused everywhere, but an
// open reader or writer still holds its files. Writable sessions finish it.
struct Deletion {
    Uuid operation;
    HandleState state;
};

// A navigation hint, never a lease on a unit. The first parent owns the
// registration. Other parents are dependencies, not alternate open paths.
struct HandleRelationship {
    Uuid id;
    std::vector<Uuid> parents;
};

class Storage {
  public:
    struct Services {
        std::function<void()> check;
        std::function<void()> check_new_handle;
        std::function<std::vector<UnitOpened>()> opened;
        std::function<TransactionOutcome(const Uuid &, const Uuid &)> outcome;
        std::function<std::vector<SealingFailure>()> sealing_failures{};
        std::shared_ptr<DatabaseLogging> logging{};
        // The engine's process-private read index for this open database
        // (ENG-48): its switch and counters.
        std::shared_ptr<engine::read_index::ReadIndex> read_index{};
        std::function<engine::StructuralAudit(const std::vector<Uuid> &)> audit{};
        std::function<Deletion(Uuid)> delete_handle{};
        std::function<HandleState(Uuid)> handle_state{};
        std::function<std::map<Uuid, Uuid>()> pending_deletions{};
        std::function<std::vector<Uuid>()> unused_handles{};
        std::shared_ptr<void> reconciliation{};
        std::function<std::vector<HandleRelationship>()> relationships{};
        ByteCount transaction_memory_bytes = stream::default_transaction_memory;
    };

  private:
    struct HandleLogContext {
        Handle handle;

        auto log_context() const {
            return [this](log::RecordBuilder &entry) { entry.add("handle", handle.uuid().text()); };
        }
    };

    class Provider final : public core::StorageProvider<> {
        std::unique_ptr<core::Storage> engine_;
        std::shared_ptr<const Services> services_;

      public:
        Provider(std::unique_ptr<core::Storage> engine, std::shared_ptr<const Services> services)
            : engine_(std::move(engine)), services_(std::move(services)) {
            if (!engine_ || !services_) {
                throw StateError(core::StateFault::no_provider);
            }
        }

        Handle get_handle(std::string_view name) override {
            if (services_->check_new_handle) {
                services_->check_new_handle();
            }
            return engine_->get_handle(name);
        }

        TransactionOutcome transaction_outcome(const Uuid &handle,
                                               const Uuid &attempt) const override {
            if (services_->check) {
                services_->check();
            }
            return services_->outcome ? services_->outcome(handle, attempt)
                                      : engine_->transaction_outcome(handle, attempt);
        }
    };

    std::shared_ptr<const Services> services_;
    std::unique_ptr<core::Storage> core_;

    void require_owner() const {
        if (!core_) {
            throw StateError(core::StateFault::closed_handle);
        }
    }

    void check_access() const {
        require_owner();
        if (services_->check) {
            services_->check();
        }
    }

    template <class Service> static const Service &required(const Service &service) {
        if (!service) {
            throw DatabaseRefused(Refusal::unsupported_format);
        }
        return service;
    }

  public:
    Storage(std::unique_ptr<core::Storage> engine, Services services)
        : services_(std::make_shared<const Services>(std::move(services))),
          core_(std::make_unique<core::Storage>(
              std::make_shared<Provider>(std::move(engine), services_))) {}

    ByteCount transaction_memory_bytes() const {
        require_owner();
        return services_->transaction_memory_bytes;
    }

    stream::ScratchLimits transaction_scratch_limits(ByteCount quota, ByteCount window) const {
        return {quota, window, transaction_memory_bytes()};
    }

    Storage(const Storage &) = delete;
    Storage &operator=(const Storage &) = delete;
    Storage(Storage &&) noexcept = default;
    Storage &operator=(Storage &&) noexcept = default;

    Handle get_handle(std::string_view name) {
        require_owner();
        return core_->get_handle(name);
    }

    DatabaseLogging &logging() const {
        check_access();
        if (!services_->logging) {
            throw StateError(core::StateFault::no_provider);
        }
        return *services_->logging;
    }

    engine::read_index::ReadIndex &read_index() const {
        check_access();
        if (!services_->read_index) {
            throw StateError(core::StateFault::no_provider);
        }
        return *services_->read_index;
    }

    std::shared_ptr<DatabaseLogging> logging_owner() const {
        static_cast<void>(logging());
        return services_->logging;
    }

    auto logger(const Handle &handle, std::string_view category) const {
        if (handle.database_uuid().text() != logging().database_identity()) {
            throw std::invalid_argument("logging handle belongs to a different database");
        }
        auto channel = logging().logger(category);
        // The stable adapter supplies a non-owning callback and retains a handle
        // copy. The returned view stays outside its owner, so there is no cycle.
        return log::with_context(std::move(channel),
                                 std::make_shared<HandleLogContext>(HandleLogContext{handle}));
    }

    TransactionOutcome transaction_outcome(const Uuid &handle, const Uuid &attempt) const {
        require_owner();
        return core_->transaction_outcome(handle, attempt);
    }

    engine::StructuralAudit audit_structural_bindings(const std::vector<Uuid> &scope = {}) const {
        check_access();
        if (!services_->audit) {
            throw StateError(core::StateFault::no_provider);
        }
        return services_->audit(scope);
    }

    // Irreversible. Deletes one handle and its files, never its children.
    // Repeat with the same UUID to finish, or to learn an uncertain outcome.
    Deletion delete_handle(Uuid handle) {
        check_access();
        return required(services_->delete_handle)(handle);
    }

    // Main answers this. It works after the handle's files are gone.
    HandleState handle_state(Uuid handle) const {
        check_access();
        return required(services_->handle_state)(handle);
    }

    // Deleted handles whose files are not all removed, by operation.
    std::map<Uuid, Uuid> pending_deletions() const {
        check_access();
        return required(services_->pending_deletions)();
    }

    // A hint for housekeeping: handles with no children that nothing has open
    // now, this session included. It reserves nothing.
    std::vector<Uuid> unused_handles() const {
        check_access();
        return required(services_->unused_handles)();
    }

    std::vector<HandleRelationship> handle_relationships() const {
        check_access();
        if (!services_->relationships) {
            throw StateError(core::StateFault::no_provider);
        }
        return services_->relationships();
    }

    std::vector<UnitOpened> opened() const {
        require_owner();
        if (services_->check) {
            services_->check();
        }
        return services_->opened ? services_->opened() : std::vector<UnitOpened>{};
    }

    std::vector<SealingFailure> sealing_failures() const {
        require_owner();
        if (services_->check) {
            services_->check();
        }
        return services_->sealing_failures ? services_->sealing_failures()
                                           : std::vector<SealingFailure>{};
    }

    core::Storage &as_core() {
        check_access();
        return *core_;
    }

    const core::Storage &as_core() const {
        check_access();
        return *core_;
    }

    std::unique_ptr<core::Storage> into_core() && {
        check_access();
        return std::move(core_);
    }
};

struct OpenedDatabase {
    std::unique_ptr<Storage> storage;
    Opened opened;
    DatabaseId database;
    std::vector<CreationWarning> creation_warnings{};
};

inline std::filesystem::path enable_logging(Storage &database,
                                            log::Level level = log::Level::warning) {
    return database.logging().enable(level);
}

inline std::filesystem::path enable_logging_in(Storage &database,
                                               const files::FolderPath &directory,
                                               log::Level level = log::Level::warning) {
    return database.logging().enable_in(directory, level);
}

inline void disable_logging(Storage &database) {
    database.logging().disable();
}

inline void set_log_level(Storage &database, log::Level level, std::string_view category = {}) {
    database.logging().set_level(level, category);
}
} // namespace gyldan::shared
