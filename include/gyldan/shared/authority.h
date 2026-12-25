// Shared owns authority; Generations and Journal borrow a stable proof and do
// not acquire another unit lock beneath it.
#pragma once
#include <algorithm>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>
#include <gyldan/catalog/file_access.h>
#include <gyldan/core/errors.h>
#include <gyldan/shared/types.h>

namespace gyldan::shared {

enum class AuthorityPurpose { unit_writer, seal_job, maintenance, database_open, database_format,
                              unit_access, admission_gate, structural };
enum class AuthorityFault { released, wrong_purpose };

class AuthorityRefused : public std::logic_error {
    AuthorityFault fault_;

  public:
    explicit AuthorityRefused(AuthorityFault fault)
        : std::logic_error("Shared authority refused"), fault_(fault) {}

    AuthorityFault fault() const noexcept {
        return fault_;
    }
};

template <files::Folder Folder, files::ProcessSource Process = files::SystemProcess>
class Authority {
    using Lock = typename Folder::lock;

    struct State {
        mutable std::mutex mutex;
        std::unique_ptr<Lock> lock;
        Process process;
        files::ProcessIdentity owner;
        catalog::DatabaseId database;
        std::optional<catalog::UnitId> unit;
        AuthorityPurpose purpose;

        State(Process source, catalog::DatabaseId database_id,
              std::optional<catalog::UnitId> unit_id, AuthorityPurpose use)
            : process(std::move(source)), owner(process.current()), database(database_id),
              unit(unit_id), purpose(use) {}

        bool inherited() const {
            return process.current() != owner;
        }

        ~State() {
            // Files also detaches native inherited handles. Do not run a custom
            // lock collaborator's destructor against an inherited authority.
            try {
                if (inherited()) {
                    static_cast<void>(lock.release());
                }
            } catch (...) {
                static_cast<void>(lock.release());
            }
        }

        void release_if_current() noexcept {
            try {
                if (!inherited()) {
                    std::lock_guard guard(mutex);
                    lock.reset();
                }
            } catch (...) { /* No process identity means no authority to clean up. */
            }
        }
    };

  public:
    class Lease;

    class Proof {
        friend class Authority;
        friend class Lease;
        std::shared_ptr<State> state_;

        explicit Proof(std::shared_ptr<State> state) : state_(std::move(state)) {}

      public:
        files::LockStatus status() const {
            if (!state_) {
                return files::LockStatus::released;
            }
            if (state_->inherited()) {
                return files::LockStatus::inherited;
            }
            std::lock_guard guard(state_->mutex);
            return state_->lock ? state_->lock->status() : files::LockStatus::released;
        }

        files::LockHold hold() const {
            if (!state_) {
                throw AuthorityRefused(AuthorityFault::released);
            }
            if (state_->inherited()) {
                throw core::StateError(core::StateFault::forked_session);
            }
            std::lock_guard guard(state_->mutex);
            if (!state_->lock) {
                throw AuthorityRefused(AuthorityFault::released);
            }
            return state_->lock->hold();
        }

        void check() const {
            if (status() == files::LockStatus::inherited) {
                throw core::StateError(core::StateFault::forked_session);
            }
            if (status() != files::LockStatus::held) {
                throw AuthorityRefused(AuthorityFault::released);
            }
        }

        void check_exclusive() const {
            check();
            if (hold() != files::LockHold::alone) {
                throw AuthorityRefused(AuthorityFault::wrong_purpose);
            }
        }

        catalog::DatabaseId database() const noexcept {
            return state_->database;
        }

        const auto &unit() const noexcept {
            return state_->unit;
        }

        AuthorityPurpose purpose() const noexcept {
            return state_->purpose;
        }
    };

    class Lease {
        friend class Authority;
        std::shared_ptr<State> state_;
        std::shared_ptr<Proof> proof_;

        explicit Lease(std::shared_ptr<State> state)
            : state_(std::move(state)), proof_(new Proof(state_)) {}

      public:
        Lease(const Lease &) = delete;
        Lease &operator=(const Lease &) = delete;

        Lease(Lease &&other) noexcept
            : state_(std::move(other.state_)), proof_(std::move(other.proof_)) {}

        Lease &operator=(Lease &&other) noexcept {
            if (this != &other) {
                if (state_) {
                    state_->release_if_current();
                }
                state_ = std::move(other.state_);
                proof_ = std::move(other.proof_);
            }
            return *this;
        }

        ~Lease() {
            if (state_) {
                state_->release_if_current();
            }
        }

        Proof proof() const {
            if (!state_) {
                throw AuthorityRefused(AuthorityFault::released);
            }
            return *proof_;
        }

        Proof &held_lock() const {
            proof().check();
            return *proof_;
        }

        std::shared_ptr<Proof> proof_handle() const {
            proof().check();
            return proof_;
        }

        void release() {
            proof().check();
            state_->release_if_current();
        }

        files::DowngradeReport make_shared() {
            proof().check();
            if (state_->purpose != AuthorityPurpose::database_open) {
                throw AuthorityRefused(AuthorityFault::wrong_purpose);
            }
            std::lock_guard guard(state_->mutex);
            // A non-atomic route requires the owner to recheck inventory and
            // current working-set/readiness facts after the authority gap.
            return state_->lock->make_shared();
        }
    };

    class OrderedLeases {
        friend class Authority;
        std::vector<Lease> leases_;

      public:
        OrderedLeases() = default;
        OrderedLeases(const OrderedLeases &) = delete;
        OrderedLeases &operator=(const OrderedLeases &) = delete;
        OrderedLeases(OrderedLeases &&) noexcept = default;
        OrderedLeases &operator=(OrderedLeases &&) noexcept = default;

        std::vector<Proof> proofs() const {
            std::vector<Proof> result;
            result.reserve(leases_.size());
            for (const auto &lease : leases_) {
                result.push_back(lease.proof());
            }
            return result;
        }

        std::optional<Proof> find(catalog::UnitId unit) const {
            for (const auto &lease : leases_) {
                auto proof = lease.proof();
                if (proof.unit() == unit) {
                    return proof;
                }
            }
            return std::nullopt;
        }

        Proof for_unit(catalog::UnitId unit) const {
            auto proof = find(unit);
            if (!proof) {
                throw AuthorityRefused(AuthorityFault::released);
            }
            return std::move(*proof);
        }

        Lease take(catalog::UnitId unit) {
            const auto found = std::ranges::find_if(
                leases_, [&](const Lease &lease) { return lease.proof().unit() == unit; });
            if (found == leases_.end()) {
                throw AuthorityRefused(AuthorityFault::wrong_purpose);
            }
            Lease result = std::move(*found);
            leases_.erase(found);
            return result;
        }

        void release() {
            for (auto at = leases_.rbegin(); at != leases_.rend(); ++at) {
                at->release();
            }
        }
    };

  private:
    Folder folder_;
    Process process_;

    Lease acquire(catalog::DatabaseId database, std::optional<catalog::UnitId> unit,
                  AuthorityPurpose purpose, catalog::GeneratedName name,
                  files::LockOptions options = {}) const {
        auto state = std::make_shared<State>(process_, database, unit, purpose);
        auto folder = folder_;
        const auto filename = catalog::FileAccess<Folder>::name_from_ascii(name.text());
        try {
            state->lock =
                std::make_unique<Lock>(typename Lock::name_type(folder, filename), options);
        } catch (const files::LockBusy &) {
            if (purpose == AuthorityPurpose::unit_writer) {
                throw core::WriterBusy(unit->uuid());
            }
            throw DatabaseRefused(Refusal::busy, unit);
        }
        if (state->inherited()) {
            throw core::StateError(core::StateFault::forked_session);
        }
        return Lease(std::move(state));
    }

  public:
    explicit Authority(Folder folder, Process process = {})
        : folder_(std::move(folder)), process_(std::move(process)) {}

    Lease unit(catalog::DatabaseId database, catalog::UnitId unit,
               catalog::LockPurpose purpose = catalog::LockPurpose::writer) const {
        AuthorityPurpose use = AuthorityPurpose::unit_writer;
        if (purpose == catalog::LockPurpose::seal_job) {
            use = AuthorityPurpose::seal_job;
        }
        if (purpose == catalog::LockPurpose::maintenance) {
            use = AuthorityPurpose::maintenance;
        }
        return acquire(database, unit, use, catalog::lock_file_of(database, unit, purpose));
    }

    // Byte zero remains the original writer lock. All three regions survive
    // removal of the unit's journal and working files.
    Lease access(catalog::DatabaseId database, catalog::UnitId unit,
                 files::LockHold hold = files::LockHold::shared) const {
        return acquire(database, unit, AuthorityPurpose::unit_access,
                       catalog::lock_file_of(database, unit),
                       {.hold = hold, .offset = base::ByteOffset::at(1),
                        .access = hold == files::LockHold::shared ? files::FileAccess::read_only
                                                                 : files::FileAccess::read_write});
    }

    // A non-creating shared probe of byte zero, including on read-only opens.
    // A local writer can own the native lease before Engine marks it open.
    Lease idle_writer(catalog::DatabaseId database, catalog::UnitId unit) const {
        return acquire(database, unit, AuthorityPurpose::unit_writer,
                       catalog::lock_file_of(database, unit),
                       {.hold = files::LockHold::shared, .access = files::FileAccess::read_only});
    }

    Lease admission_reader(catalog::DatabaseId database, catalog::UnitId unit) const {
        return acquire(database, unit, AuthorityPurpose::admission_gate,
                       catalog::lock_file_of(database, unit),
                       {.hold = files::LockHold::shared, .offset = base::ByteOffset::at(2),
                        .access = files::FileAccess::read_only});
    }

    Lease admission(catalog::DatabaseId database, catalog::UnitId unit) const {
        return acquire(database, unit, AuthorityPurpose::admission_gate,
                       catalog::lock_file_of(database, unit), {.offset = base::ByteOffset::at(2)});
    }

    Lease structural(catalog::DatabaseId database) const {
        return acquire(database, {}, AuthorityPurpose::structural,
                       catalog::open_lock_file_of(database), {.offset = base::ByteOffset::at(2)});
    }

    Lease open(catalog::DatabaseId database, files::LockHold hold = files::LockHold::shared) const {
        return acquire(database, {}, AuthorityPurpose::database_open,
                       catalog::open_lock_file_of(database), {.hold = hold});
    }

    Lease format(catalog::DatabaseId database) const {
        return acquire(database, {}, AuthorityPurpose::database_format,
                       catalog::open_lock_file_of(database), {.offset = base::ByteOffset::at(1)});
    }

    Lease format_reader(catalog::DatabaseId database) const {
        return acquire(database, {}, AuthorityPurpose::database_format,
                       catalog::open_lock_file_of(database), {.hold = files::LockHold::shared,
                                                             .offset = base::ByteOffset::at(1),
                                                             .access = files::FileAccess::read_only});
    }

    OrderedLeases units_ordered(catalog::DatabaseId database,
                                std::span<const catalog::UnitId> units) const {
        std::vector<catalog::UnitId> ordered(units.begin(), units.end());
        std::ranges::sort(ordered);
        ordered.erase(std::unique(ordered.begin(), ordered.end()), ordered.end());
        OrderedLeases result;
        result.leases_.reserve(ordered.size());
        for (const auto id : ordered) {
            result.leases_.push_back(unit(database, id));
        }
        return result;
    }
};

} // namespace gyldan::shared
