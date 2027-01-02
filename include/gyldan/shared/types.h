// Public assembly vocabulary; private provider bytes remain with their owners.
#pragma once
#include <concepts>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
#include <gyldan/catalog/inventory.h>
#include <gyldan/core/identities.h>
#include <gyldan/core/record_codec.h>
#include <gyldan/journal/types.h>
#include <gyldan/mapped/types.h>
#include <gyldan/shared/stream_limits.h>

namespace gyldan::shared {
using DatabaseId = catalog::DatabaseId;
using DatabaseStem = catalog::DatabaseStem;
using DatabaseInfo = catalog::DatabaseInfo;
using UnitId = catalog::UnitId;
using FileId = catalog::FileId;
using WorkingSetId = catalog::WorkingSetId;
using JournalPosition = journal::JournalPosition;
using ByteCount = base::ByteCount;
using IoError = files::IoError;
using IoFault = files::IoFault;
using IoSubject = files::IoSubject;
using IoFailure = files::IoFailure;
using SubjectKind = files::SubjectKind;
using SystemResource = files::SystemResource;
using WorkingCopyError = mapped::DatabaseRefused;
using WorkingCopyFault = mapped::Refusal;
using Uuid = base::Uuid;
using ChangeNumber = core::ChangeNumber;
using TransactionOutcome = core::TransactionOutcome;
using TransactionStatus = core::TransactionStatus;
using FolderPath = files::FolderPath;
using FileName = files::FileName;
using DirectoryCreationPolicy = files::DirectoryCreationPolicy;

enum class Access { read_write, read_only };
enum class Opened { as_found, brought_up_to_date, rebuilt, as_published };

struct Options {
    std::optional<ByteCount> segment_size;
    DirectoryCreationPolicy directory_durability = DirectoryCreationPolicy::required;
    base::TreeLayout tree_layout{};
    std::map<UnitId, base::TreeLayout> replay_tree_layouts{};
    std::optional<base::TreeLayout> default_tree_layout{};
    core::DecodeLimits replay_decode_limits{};
    journal::PendingLimits journal_pending_limits{};
    // Tail per streamed workspace. Zero spills on the first scratch write.
    ByteCount transaction_memory_bytes = stream::default_transaction_memory;

    stream::ScratchLimits transaction_scratch_limits(ByteCount quota, ByteCount window) const {
        return {quota, window, transaction_memory_bytes};
    }
};

enum class CreationWarningCode { refs_directory_durability_unconfirmed };

struct CreationWarning {
    CreationWarningCode code;
    FolderPath path;
};

class CreationSyncError : public IoError {
    DatabaseId database_;
    std::string message_;

  public:
    CreationSyncError(const IoError &cause, DatabaseId database)
        : IoError(cause), database_(database),
          message_(std::string(cause.what()) +
                   ". Database files were published before the final directory flush. "
                   "Check the catalog before retrying.") {}

    DatabaseId database() const noexcept {
        return database_;
    }

    const char *what() const noexcept override {
        return message_.c_str();
    }
};

struct UnitOpened {
    UnitId unit;
    Opened opened;
};

enum class SelectorKind { only_database, database_id, stem, root_journal };

class DatabaseSelector {
    SelectorKind kind_;
    std::optional<DatabaseId> database_;
    std::optional<DatabaseStem> stem_;
    std::optional<files::FileName> journal_;

    explicit DatabaseSelector(SelectorKind kind) : kind_(kind) {}

  public:
    static DatabaseSelector only_database() {
        return DatabaseSelector(SelectorKind::only_database);
    }

    static DatabaseSelector by_id(DatabaseId database) {
        auto result = DatabaseSelector(SelectorKind::database_id);
        result.database_ = database;
        return result;
    }

    static DatabaseSelector by_stem(DatabaseStem stem) {
        auto result = DatabaseSelector(SelectorKind::stem);
        result.stem_ = std::move(stem);
        return result;
    }

    static DatabaseSelector by_root_journal(files::FileName journal) {
        auto result = DatabaseSelector(SelectorKind::root_journal);
        result.journal_ = std::move(journal);
        return result;
    }

    SelectorKind kind() const noexcept {
        return kind_;
    }

    const std::optional<DatabaseId> &database() const noexcept {
        return database_;
    }

    const std::optional<DatabaseStem> &stem() const noexcept {
        return stem_;
    }

    const std::optional<files::FileName> &root_journal() const noexcept {
        return journal_;
    }
};

enum class Refusal {
    no_database,
    several_databases,
    busy,
    rebuilding,
    journal_missing,
    journal_damaged,
    journal_invalid,
    journal_mismatch,
    not_trusted,
    files_replaced,
    duplicate_file,
    second_name,
    role_conflict,
    lineage_mismatch,
    lineage_cycle,
    journal_upgrade_required,
    journal_decode_limit,
    unsupported_format,
    handle_deleted,
    handle_has_children,
    main_handle,
    boot_unknown
};

class DeletionUncertain : public std::runtime_error {
  public:
    UnitId unit;
    Uuid operation;
    DeletionUncertain(UnitId target, Uuid attempt)
        : std::runtime_error("Deletion outcome uncertain. Retry on the original catalog."),
          unit(target), operation(attempt) {}
};

class DatabaseRefused : public std::runtime_error {
    Refusal reason_;
    std::optional<UnitId> unit_;
    std::optional<FileId> file_;
    std::optional<JournalPosition> position_;

  public:
    explicit DatabaseRefused(Refusal reason, std::optional<UnitId> unit = {},
                             std::optional<FileId> file = {},
                             std::optional<JournalPosition> position = {})
        : std::runtime_error(reason == Refusal::journal_upgrade_required
                                 ? "Journal record format requires an upgrade. Run gyldan-journal-upgrade."
                                 : "shared database refused"),
          reason_(reason), unit_(unit), file_(file),
          position_(std::move(position)) {}

    Refusal refusal() const noexcept {
        return reason_;
    }

    Refusal reason() const noexcept {
        return reason_;
    }

    const std::optional<UnitId> &unit() const noexcept {
        return unit_;
    }

    const std::optional<FileId> &file() const noexcept {
        return file_;
    }

    const std::optional<JournalPosition> &position() const noexcept {
        return position_;
    }
};

// Deletion never cascades. Delete the named handles first.
class HandleHasChildren : public DatabaseRefused {
    std::vector<Uuid> children_;
    std::string message_ = "Delete the child handles first:";

  public:
    HandleHasChildren(UnitId unit, std::vector<Uuid> children)
        : DatabaseRefused(Refusal::handle_has_children, unit), children_(std::move(children)) {
        for (const auto child : children_) {
            message_ += " " + child.text();
        }
    }

    const std::vector<Uuid> &children() const noexcept {
        return children_;
    }

    const char *what() const noexcept override {
        return message_.c_str();
    }
};

namespace detail {
// Physical identity changed after observation, independent of working-set lineage.
class StorageReplaced : public DatabaseRefused {
  public:
    explicit StorageReplaced(UnitId unit, std::optional<FileId> file = {})
        : DatabaseRefused(Refusal::files_replaced, unit, file) {}
};
} // namespace detail

enum class Point {
    deletion_durable,
    deletion_file_removed,
    lifecycle_scan_started,
    lifecycle_scan_finished,
    state_built,
    record_durable,
    state_visible,
    journal_made,
    working_copy_made,
    applying_change,
    rebuild_started,
    old_files_marked,
    new_files_in_place
};
template <class Observer>
concept Watch =
    requires(Observer &observer, Point point, UnitId unit) { observer.reached(point, unit); };

struct NoWatch {
    void reached(Point, UnitId) const noexcept {}
};

} // namespace gyldan::shared
