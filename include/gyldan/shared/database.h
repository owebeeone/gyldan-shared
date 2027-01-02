// File-backed Core assembly. Model operations are supplied unchanged by Engine.
#pragma once
#include <filesystem>
#include <chrono>
#include <condition_variable>
#include <thread>
#include <set>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <type_traits>
#include <gyldan/engine/database.h>
#include <gyldan/shared/native_factory.h>
#include <gyldan/shared/native_open.h>
#include <gyldan/shared/outcome.h>
#include <gyldan/shared/storage.h>
#include <gyldan/shared/traits.h>

namespace gyldan::shared {
template <DatabaseTraits Traits> struct Sources {
    typename Traits::boot boot;
    typename Traits::process process;
    typename Traits::uuid_source uuids;
    typename Traits::watch watch;
    std::optional<LoggingSettings> logging{};
};

namespace database_detail {
template <class Traits, class = void> struct WorkingBindingSelection {
    using type = NativeWorkingSetBinding<typename Traits::mapped_traits>;
};

template <class Traits>
struct WorkingBindingSelection<Traits, std::void_t<typename Traits::working_set_binding>> {
    using type = typename Traits::working_set_binding;
};

template <class Lease> class OpenAuthority {
    std::mutex mutex_;
    std::optional<Lease> lease_;

  public:
    explicit OpenAuthority(Lease lease) : lease_(std::move(lease)) {}

    void retire() noexcept {
        std::lock_guard guard(mutex_);
        lease_.reset();
    }
};
// Polling is a fallback for missed or coalesced cross-process wakeups.
// The services object joins this worker before releasing the native controller.
template <class Process> class Reconciliation {
    struct Worker {
        std::mutex mutex;
        std::condition_variable wake;
        bool stop = false;
        std::thread thread;

        explicit Worker(std::function<void()> poll)
            : thread([this, poll = std::move(poll)] {
                  std::unique_lock lock(mutex);
                  while (!wake.wait_for(lock, std::chrono::milliseconds(500), [&] { return stop; })) {
                      lock.unlock();
                      try {
                          poll();
                      } catch (...) {
                          // Keep ownership on uncertainty and retry from Main.
                      }
                      lock.lock();
                  }
              }) {}
    };
    std::shared_ptr<const Process> process_;
    files::ProcessIdentity born_;
    std::unique_ptr<Worker> worker_;

  public:
    Reconciliation(std::shared_ptr<const Process> process, std::function<void()> poll)
        : process_(std::move(process)), born_(process_->current()),
          worker_(std::make_unique<Worker>(std::move(poll))) {}

    ~Reconciliation() {
        try {
            if (process_->current() != born_) {
                // The fork child has no thread to join or mutex to acquire.
                static_cast<void>(worker_.release());
                return;
            }
            {
                std::lock_guard lock(worker_->mutex);
                worker_->stop = true;
            }
            worker_->wake.notify_one();
            worker_->thread.join();
        } catch (...) {
            static_cast<void>(worker_.release());
        }
    }
};
} // namespace database_detail

template <DatabaseTraits Traits = DiskTraits> class Database {
  public:
    using Folders = typename Traits::folders;
    using Folder = typename Folders::folder;
    using Process = typename Traits::process;
    using Boot = typename Traits::boot;
    using Uuids = typename Traits::uuid_source;
    using Observer = typename Traits::watch;
    using Space = typename Traits::space;
    using WorkingBinding = typename database_detail::WorkingBindingSelection<Traits>::type;
    static_assert(std::same_as<Space, typename WorkingBinding::Space>,
                  "Shared traits and working-set binding must select the same space");
    using Factory =
        NativeFactory<typename Traits::mapped_traits, Process, Observer, WorkingBinding>;
    using Engine = engine::BasicDatabase<Factory>;
    using Controller =
        NativeOpen<typename Traits::mapped_traits, Process, Observer, WorkingBinding>;
    using Control = SessionControl<Process>;
    using AuthorityType = Authority<Folder, Process>;
    using OpenAuthority = database_detail::OpenAuthority<typename AuthorityType::Lease>;

  private:
    // Catalog headers identify possible publishers. Only the committed registry
    // of a reachable parent can add a child. Never admit leaves, walk historic
    // publications or turn a stray journal into a visible handle.
    static std::vector<HandleRelationship> relationships(const Factory &factory,
                                                         const Folder &folder,
                                                         DatabaseId database) {
        using Metadata = engine::UnitMetadata<typename Factory::Native>;
        const auto root = factory.root_uuid();
        const auto inventory = Discovery(folder).select(DatabaseSelector::by_id(database),
                                                         factory.control()->access());
        std::set<Uuid> publishers{root};
        for (const auto &file : inventory.database().files()) {
            if (!file.header.parents.empty()) {
                publishers.insert(file.header.parents.front().uuid());
            }
        }

        const auto deleted = factory.structural_journal().inspect().deletions();
        std::vector<HandleRelationship> result{{root, {}}};
        std::set<Uuid> seen{root};
        for (std::size_t i = 0; i < result.size(); ++i) {
            const auto id = result[i].id;
            if (!publishers.contains(id)) {
                continue;
            }
            auto view = factory.open(id).latest_checked();
            for (const auto child : Metadata::children_metadata(view).children) {
                if (deleted.contains(child)) {
                    continue;
                }
                auto definition = Metadata::child_definition(view, child);
                if (!definition || definition->owner() != id || !seen.insert(child).second) {
                    throw DatabaseRefused(Refusal::lineage_mismatch, UnitId::from_uuid(child));
                }
                auto &row = result.emplace_back(HandleRelationship{child, {}});
                for (const auto &link : definition->links) {
                    row.parents.push_back(link.parent);
                }
            }
        }
        return result;
    }

    static Storage::Services services(Factory factory, Folder folder, DatabaseId database,
                                      std::shared_ptr<void> authority,
                                      std::shared_ptr<const Process> process,
                                      std::function<std::vector<SealingFailure>()> sealing,
                                      std::shared_ptr<DatabaseLogging> logging,
                                      std::shared_ptr<engine::read_index::ReadIndex> read_index,
                                      const Options &options) {
        auto control = factory.control();
        return {
            [control, authority] {
                static_cast<void>(authority);
                control->check_read(ViewUse::retained);
            },
            [control, authority] {
                static_cast<void>(authority);
                control->check_new_handle();
            },
            [factory, authority] {
                static_cast<void>(authority);
                return factory.opened();
            },
            [folder, database, control, authority, process,
             limits = options.replay_decode_limits,
             pending_limits = options.journal_pending_limits](const Uuid &unit,
                                                              const Uuid &attempt) {
                static_cast<void>(authority);
                // New child journals require a new inventory. Lookup remains
                // local to this opened folder and performs no repair or lock.
                Discovery discovery(folder);
                auto selected =
                    discovery.select(DatabaseSelector::by_id(database), control->access());
                OutcomeResolver<Folder, Process> resolver(std::move(selected), process,
                                                          control->guard(ViewUse::retained), limits,
                                                          pending_limits);
                return resolver.transaction_outcome(unit, attempt);
            },
            std::move(sealing),
            std::move(logging),
            std::move(read_index)};
    }

    static OpenedDatabase assemble(Factory factory, Uuids uuids, Observer observer, Folder folder,
                                   DatabaseId database, Opened disposition,
                                   std::shared_ptr<void> authority,
                                   std::shared_ptr<const Process> process,
                                   std::optional<Engine> admitted = {},
                                   std::function<std::vector<SealingFailure>()> sealing = {},
                                   std::shared_ptr<DatabaseLogging> logging = {},
                                   const Options &options = {}) {
        auto engine = admitted ? std::move(*admitted) : Engine(database.uuid(), factory);
        auto router = JournalRouter([factory](Uuid unit) { return factory.journal_binding(unit); },
                                    SessionJournalSink{factory.control()}, std::move(observer),
                                    {.pending_limits = options.journal_pending_limits});
        auto read_index = engine.read_index_owner();
        auto core = engine.open(std::move(uuids), std::move(router),
                                factory.control()->guard(ViewUse::retained));
        auto drain = [factory, engine](Uuid id) mutable {
            engine.drain_unit(id);
        };
        // Marked handles whose files this process has not yet seen gone. Both
        // the caller and the worker finish them, so one pass runs at a time.
        struct Unfinished {
            std::mutex mutex;
            std::set<Uuid> units;
            std::set<Uuid> finished;
        };
        auto unfinished = std::make_shared<Unfinished>();
        const bool writable = factory.control()->access() == Access::read_write;
        auto finish = [factory, drain, unfinished](Uuid id) mutable {
            std::lock_guard held(unfinished->mutex);
            if (unfinished->finished.contains(id)) {
                return true;
            }
            unfinished->units.insert(id);
            try {
                drain(id);
                if (factory.remove_deleted(id)) {
                    unfinished->units.erase(id);
                    unfinished->finished.insert(id);
                    return true;
                }
            } catch (...) {
                // The mark is durable. No later failure may relabel it as
                // refused, and every later pass starts again from Main.
            }
            return false;
        };
        auto resume = [factory, unfinished, finish](const auto &deletions) mutable {
            std::set<Uuid> units;
            {
                std::lock_guard held(unfinished->mutex);
                for (const auto &[id, deletion] : deletions) {
                    if (!unfinished->finished.contains(id)) {
                        units.insert(id);
                    }
                }
            }
            if (units.empty()) {
                return;
            }
            const auto selected = factory.structural_journal().select();
            for (const auto id : units) {
                if (Factory::Protocol::has_files(selected, id)) {
                    finish(id);
                } else {
                    std::lock_guard held(unfinished->mutex);
                    unfinished->units.erase(id);
                    unfinished->finished.insert(id);
                }
            }
        };
        auto poll = [factory, drain, writable, unfinished, resume]() mutable {
            const auto opened = factory.opened();
            const bool waiting = writable && [&] {
                std::lock_guard held(unfinished->mutex);
                return !unfinished->units.empty();
            }();
            if (opened.size() <= 1 && !waiting) {
                return;
            }
            auto journal = factory.structural_journal();
            const auto index = journal.inspect(decltype(journal)::Evidence::checkpointed);
            for (const auto &entry : opened) {
                if (index.deleted(entry.unit.uuid())) {
                    try {
                        drain(entry.unit.uuid());
                    } catch (const core::WriterBusy &) {
                        // The admitted writer owns its outcome until release.
                    }
                }
            }
            if (writable) {
                resume(index.deletions());
            }
        };
        if (writable) {
            try {
                // Finish what an earlier process left behind.
                auto journal = factory.structural_journal();
                resume(journal.inspect(decltype(journal)::Evidence::checkpointed).deletions());
            } catch (...) {
                // Leftover garbage never prevents an open.
            }
        }
        auto worker = std::make_shared<database_detail::Reconciliation<Process>>(process,
                                                                                std::move(poll));
        auto remove = [factory, finish](Uuid id) mutable {
            const auto operation = factory.mark_deleted(id);
            return Deletion{operation, finish(id) ? HandleState::deleted : HandleState::waiting};
        };
        auto pending = [factory] {
            std::map<Uuid, Uuid> result;
            const auto journal = factory.structural_journal();
            const auto index = factory.structural_journal().inspect();
            if (index.deletions().empty()) {
                return result;
            }
            const auto selected = journal.select(factory.control()->access());
            for (const auto &[id, deletion] : index.deletions()) {
                if (Factory::Protocol::has_files(selected, id)) {
                    result.emplace(id, deletion.operation);
                }
            }
            return result;
        };
        auto state = [factory](Uuid id) {
            auto journal = factory.structural_journal();
            const auto index = journal.inspect();
            if (index.deleted(id)) {
                return Factory::Protocol::has_files(
                           journal.select(factory.control()->access()), id)
                           ? HandleState::waiting
                           : HandleState::deleted;
            }
            return id == factory.root_uuid() || index.birth(id) ? HandleState::active
                                                                : HandleState::unknown;
        };
        auto unused = [factory, folder, process, database] {
            const auto rows = relationships(factory, folder, database);
            std::set<Uuid> parents{factory.root_uuid()};
            for (const auto &row : rows) {
                parents.insert(row.parents.begin(), row.parents.end());
            }
            AuthorityType locks(folder, *process);
            std::vector<Uuid> result;
            for (const auto &row : rows) {
                if (parents.contains(row.id)) {
                    continue;
                }
                try {
                    const auto unit = UnitId::from_uuid(row.id);
                    static_cast<void>(locks.access(database, unit, files::LockHold::alone));
                    result.push_back(row.id);
                } catch (const core::WriterBusy &) {
                } catch (const DatabaseRefused &error) {
                    if (error.reason() != Refusal::busy) {
                        throw;
                    }
                }
            }
            return result;
        };
        auto list = [factory, folder, database] {
            return relationships(factory, folder, database);
        };
        auto supported =
            services(factory, std::move(folder), database, std::move(authority), std::move(process),
                     std::move(sealing), std::move(logging), std::move(read_index), options);
        if (writable) {
            supported.unused_handles = std::move(unused);
        }
        supported.transaction_memory_bytes = options.transaction_memory_bytes;
        supported.delete_handle = std::move(remove);
        supported.handle_state = std::move(state);
        supported.pending_deletions = std::move(pending);
        supported.reconciliation = std::move(worker);
        supported.relationships = std::move(list);
        supported.audit = [engine = std::move(engine)](const std::vector<Uuid> &scope) {
            return engine.audit_structural_bindings(scope);
        };
        auto storage = std::make_unique<Storage>(std::move(core), std::move(supported));
        return {std::move(storage), disposition, database};
    }

  public:
    static OpenedDatabase create(Folders &folders, const FolderPath &at, DatabaseStem stem,
                                 Options options = {}, Sources<Traits> sources = {}) {
        core::require_outside_migration_callback();
        // Capacity and boot refusal precede even durable directory creation.
        if (!Factory::Native::layout_fits(options.tree_layout, segment_size(options))) {
            throw core::ValueError(core::ValueFault::invalid_tree_layout);
        }
        Location location(folders, sources.boot);
        auto prepared = location.prepare(at, options);
        auto folder = std::move(prepared.folder);
        auto process = std::make_shared<const Process>(std::move(sources.process));
        auto control = std::make_shared<Control>(Access::read_write, process);
        const auto database = DatabaseId::from_uuid(sources.uuids.next());
        const auto root = UnitId::from_uuid(database.uuid());
        AuthorityType authority(folder, *process);
        auto opened = std::make_shared<OpenAuthority>(authority.open(database));
        auto creation = authority.unit(database, root);
        UnitFiles<Space, Folder, Boot, Uuids, Observer> files(folder, sources.boot, sources.uuids,
                                                              sources.watch);
        auto made = files.create({stem, {database, root, {}}}, creation.proof(), options);
        std::vector<CreationWarning> warnings;
        if (prepared.finish_best_effort) {
            try {
                prepared.finish_best_effort();
            } catch (const files::NotFound &error) {
                throw CreationSyncError(
                    IoError(IoFault::sync_folder,
                            std::make_error_code(std::errc::no_such_file_or_directory),
                            error.subject()),
                    database);
            } catch (const IoError &error) {
                throw CreationSyncError(error, database);
            }
            warnings.push_back(
                {CreationWarningCode::refs_directory_durability_unconfirmed, database_folder(at)});
        }
        creation.release();
        static_cast<void>(made);
        opened->retire();
        auto selection =
            Discovery(folder).select(DatabaseSelector::by_id(database), Access::read_write);
        auto logging = std::make_shared<DatabaseLogging>(database_folder(at),
                                                         selection.root_journal().name, database);
        folder = files::logged_folder(std::move(folder), logging->logger("files"));
        if (sources.logging) {
            if (sources.logging->directory) {
                logging->enable_in(*sources.logging->directory, sources.logging->level);
            } else {
                logging->enable(sources.logging->level);
            }
        }
        GYLDAN_LOG_INFO(logging->logger("shared"), "database.open_started", "access",
                        Access::read_write);
        auto native = [&] {
            try {
                return Controller::open({.folder = folder,
                                         .database = database,
                                         .stem = std::move(stem),
                                         .root = root,
                                         .process = process,
                                         .boot = sources.boot,
                                         .uuids = sources.uuids,
                                         .access = Access::read_write,
                                         .options = options,
                                         .observer = sources.watch,
                                         .control = control});
            } catch (const files::IoError &error) {
                GYLDAN_LOG_ERROR(logging->logger("shared"), "database.open_failed", "phase",
                                 "native_open", "operation", error.fault(), "os_error",
                                 error.code().value(), "error_category",
                                 error.code().category().name());
                throw;
            } catch (...) {
                GYLDAN_LOG_ERROR(logging->logger("shared"), "database.open_failed", "phase",
                                 "native_open");
                throw;
            }
        }();
        GYLDAN_LOG_INFO(logging->logger("shared"), "database.open_completed", "disposition",
                        native.opened);
        const auto diagnostics = native.resources;
        auto result = assemble(
            std::move(native.factory), std::move(sources.uuids), std::move(sources.watch),
            std::move(folder), database, native.opened, std::move(native.resources),
            std::move(process), std::move(native.engine),
            [diagnostics] { return diagnostics->sealing_failures(); }, std::move(logging),
            options);
        result.creation_warnings = std::move(warnings);
        return result;
    }

    static OpenedDatabase open(Folders &folders, const FolderPath &at, DatabaseSelector selector,
                               Access access = Access::read_write, Options options = {},
                               Sources<Traits> sources = {}) {
        if (access == Access::read_write) {
            core::require_outside_migration_callback();
            static_cast<void>(segment_size(options));
        }
        Location location(folders, sources.boot);
        auto folder = location.open(at);
        auto selection = Discovery(folder).select(selector, access);
        // Classify the journal before opening older segment files, acquiring
        // a writable session, or setting up catalog logging.
        verify_journal_header(folder, selection.root_journal());
        const auto info = selection.database().info();
        const auto stem = selection.naming_stem();
        auto logging = std::make_shared<DatabaseLogging>(
            database_folder(at), selection.root_journal().name, info.database);
        folder = files::logged_folder(std::move(folder), logging->logger("files"));
        if (sources.logging) {
            if (sources.logging->directory) {
                logging->enable_in(*sources.logging->directory, sources.logging->level);
            } else {
                logging->enable(sources.logging->level);
            }
        }
        GYLDAN_LOG_INFO(logging->logger("shared"), "database.open_started", "access", access);
        auto process = std::make_shared<const Process>(std::move(sources.process));
        auto control = std::make_shared<Control>(access, process);
        auto native = [&] {
            try {
                return Controller::open({.folder = folder,
                                         .database = info.database,
                                         .stem = stem,
                                         .root = selection.root_journal().header.unit,
                                         .process = process,
                                         .boot = sources.boot,
                                         .uuids = sources.uuids,
                                         .access = access,
                                         .options = options,
                                         .observer = sources.watch,
                                         .control = control});
            } catch (const files::IoError &error) {
                GYLDAN_LOG_ERROR(logging->logger("shared"), "database.open_failed", "phase",
                                 "native_open", "operation", error.fault(), "os_error",
                                 error.code().value(), "error_category",
                                 error.code().category().name());
                throw;
            } catch (...) {
                GYLDAN_LOG_ERROR(logging->logger("shared"), "database.open_failed", "phase",
                                 "native_open");
                throw;
            }
        }();
        GYLDAN_LOG_INFO(logging->logger("shared"), "database.open_completed", "disposition",
                        native.opened);
        const auto diagnostics = native.resources;
        return assemble(
            std::move(native.factory), std::move(sources.uuids), std::move(sources.watch),
            std::move(folder), info.database, native.opened, std::move(native.resources),
            std::move(process), std::move(native.engine),
            [diagnostics] { return diagnostics->sealing_failures(); }, std::move(logging),
            options);
    }

    static OpenedDatabase open(Folders &folders, const FolderPath &at,
                               Access access = Access::read_write, Options options = {},
                               Sources<Traits> sources = {}) {
        return open(folders, at, DatabaseSelector::only_database(), access, options,
                    std::move(sources));
    }

    static OpenedDatabase open(Folders &folders, const FolderPath &at, DatabaseId database,
                               Access access = Access::read_write, Options options = {},
                               Sources<Traits> sources = {}) {
        return open(folders, at, DatabaseSelector::by_id(database), access, options,
                    std::move(sources));
    }

    static std::vector<DatabaseInfo> list(Folders &folders, const FolderPath &at,
                                          Sources<Traits> sources = {}) {
        Location location(folders, std::move(sources.boot));
        auto folder = location.observe(at);
        return folder ? Discovery(std::move(*folder)).list() : std::vector<DatabaseInfo>{};
    }
};

inline OpenedDatabase create(const std::filesystem::path &at, DatabaseStem stem,
                             Options options = {}) {
    files::DiskFolders folders;
    return Database<>::create(folders, FolderPath::from_native(at), std::move(stem), options);
}

inline std::vector<DatabaseInfo> list(const std::filesystem::path &at) {
    files::DiskFolders folders;
    return Database<>::list(folders, FolderPath::from_native(at));
}

inline OpenedDatabase open(const std::filesystem::path &at, DatabaseSelector selector,
                           Access access = Access::read_write, Options options = {}) {
    files::DiskFolders folders;
    return Database<>::open(folders, FolderPath::from_native(at), std::move(selector), access,
                            options);
}

inline OpenedDatabase open(const std::filesystem::path &at, Access access = Access::read_write,
                           Options options = {}) {
    return open(at, DatabaseSelector::only_database(), access, options);
}

inline OpenedDatabase open(const std::filesystem::path &at, DatabaseId database,
                           Access access = Access::read_write, Options options = {}) {
    return open(at, DatabaseSelector::by_id(database), access, options);
}
} // namespace gyldan::shared
