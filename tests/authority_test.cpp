#include <iostream>
#include <optional>
#include <stdexcept>
#include <gyldan/files/memory.h>
#include <gyldan/generations/generations.h>
#include <gyldan/journal/journal.h>
#include <gyldan/shared/authority.h>

namespace {
namespace s = gyldan::shared;
namespace c = gyldan::catalog;
namespace f = gyldan::files;
namespace core = gyldan::core;
namespace b = gyldan::base;

void require(bool accepted, const char *message) {
    if (!accepted) {
        throw std::runtime_error(message);
    }
}

b::Uuid id(unsigned number) {
    b::Uuid::Bytes bytes{};
    bytes.back() = static_cast<std::uint8_t>(number);
    return b::Uuid::from_bytes(bytes);
}

auto db() {
    return c::DatabaseId::from_uuid(id(1));
}

auto unit(unsigned number) {
    return c::UnitId::from_uuid(id(number));
}

struct Process {
    std::shared_ptr<f::FixedProcess> source =
        std::make_shared<f::FixedProcess>(f::FixedProcess::identified_by(id(200)));

    auto current() const noexcept {
        return source->current();
    }
};

using Authority = s::Authority<f::MemoryFolder, Process>;

template <class Call> void busy(Call &&call) {
    try {
        call();
    } catch (const core::WriterBusy &) {
        return;
    }
    throw std::runtime_error("expected nonwaiting writer refusal");
}

template <class Call> void open_busy(Call &&call) {
    try {
        call();
    } catch (const s::DatabaseRefused &error) {
        require(error.reason() == s::Refusal::busy, "wrong open-lock refusal");
        return;
    }
    throw std::runtime_error("expected nonwaiting open refusal");
}

void same_unit_exclusion_and_proof_lifetime() {
    f::MemoryFolders folders;
    auto folder = folders.make(f::FolderPath::from_native("/authority"));
    Process process;
    Authority first(folder, process), other(folder, process);
    auto lease = first.unit(db(), unit(2));
    auto proof = lease.proof_handle();
    auto *stable_address = &lease.held_lock();
    busy([&] { static_cast<void>(other.unit(db(), unit(2))); });
    auto unrelated = other.unit(db(), unit(3));
    auto moved = std::move(lease);
    require(&moved.held_lock() == stable_address, "borrowed proof moved its address");
    proof->check_exclusive();
    moved.release();
    require(proof->status() == f::LockStatus::released, "released lease left borrowed proof valid");
    auto retry = other.unit(db(), unit(2));
    retry.proof().check_exclusive();
    bool wrong = false;
    try {
        unrelated.make_shared();
    } catch (const s::AuthorityRefused &error) {
        wrong = error.fault() == s::AuthorityFault::wrong_purpose;
    }
    require(wrong, "unit writer was downgraded to shared");
}

void ordered_all_or_release_and_open_downgrade() {
    f::MemoryFolders folders;
    auto folder = folders.make(f::FolderPath::from_native("/ordered"));
    Authority authority(folder, Process{});
    {
        auto high = authority.unit(db(), unit(9));
        const std::vector wanted{unit(9), unit(2), unit(9)};
        try {
            static_cast<void>(authority.units_ordered(db(), wanted));
            throw std::runtime_error("busy ancestor admitted");
        } catch (const core::WriterBusy &error) {
            require(error.unit() == unit(9).uuid(), "busy ancestor identity was lost");
        }
        auto low = authority.unit(db(), unit(2));
        low.proof().check();
    }
    {
        const std::vector wanted{unit(9), unit(2), unit(9)};
        auto held = authority.units_ordered(db(), wanted);
        const auto proofs = held.proofs();
        require(proofs.size() == 2 && proofs[0].unit() == unit(2) && proofs[1].unit() == unit(9),
                "multiunit order or dedup wrong");
        auto owner = held.take(unit(9));
        held.release();
        require(owner.proof().unit() == unit(9) && proofs.back().status() == f::LockStatus::held,
                "transferred creation writer lost its reserved lease");
        require(proofs.front().status() == f::LockStatus::released,
                "ordered release left proof valid");
    }
    auto exclusive = authority.open(db(), f::LockHold::alone);
    open_busy([&] { static_cast<void>(authority.open(db(), f::LockHold::shared)); });
    const auto report = exclusive.make_shared();
    require(report.route == f::DowngradeRoute::atomic, "memory downgrade route changed");
    require(exclusive.make_shared().route == f::DowngradeRoute::atomic,
            "shared open downgrade was not idempotent");
    auto peer = authority.open(db(), f::LockHold::shared);
    open_busy([&] { static_cast<void>(authority.open(db(), f::LockHold::alone)); });
    exclusive.release();
    peer.release();
    auto again = authority.open(db(), f::LockHold::alone);
    again.proof().check_exclusive();
}

void fork_checks_do_not_release_inherited_authority() {
    f::MemoryFolders folders;
    auto folder = folders.make(f::FolderPath::from_native("/fork"));
    Process process;
    const auto parent = process.current();
    Authority authority(folder, process);
    std::optional<Authority::Proof> retained;
    {
        auto lease = authority.unit(db(), unit(2));
        retained = lease.proof();
        process.source->simulate_fork();
        require(retained->status() == f::LockStatus::inherited, "fork was not detected");
        bool rejected = false;
        try {
            retained->check();
        } catch (const core::StateError &error) {
            rejected = error.reason() == core::StateFault::forked_session;
        }
        require(rejected, "inherited proof granted access");
    }
    busy([&] { static_cast<void>(authority.unit(db(), unit(2))); });
    process.source->set(parent);
    retained->check_exclusive();
    retained.reset();
    auto fresh = authority.unit(db(), unit(2));
    fresh.proof().check();
}

void borrowed_authority_is_shared_by_journal_and_generation_store() {
    namespace j = gyldan::journal;
    namespace g = gyldan::generations;
    f::MemoryFolders folders;
    auto folder = folders.make(f::FolderPath::from_native("/borrowed"));
    Process process;
    Authority authority(folder, process);
    auto lease = authority.unit(db(), unit(2));
    auto proof = lease.proof_handle();
    using Provider = g::GenerationStore<g::HeapSegments, Authority::Proof>;
    auto space = g::HeapSegments::database(g::SegmentSize::smallest());
    Provider provider(space, *proof);
    const auto before = provider.latest();
    auto tx = provider.begin();
    const auto published = provider.publish(std::move(tx));
    require(published.number() > before.number(), "borrowed Generations authority did not publish");
    const c::CommonHeader common{c::FileKind::journal(),
                                 gyldan::journal::format_version,
                                 c::CommonVersion::current(),
                                 db(),
                                 c::FileId::from_uuid(id(30)),
                                 unit(2),
                                 c::FileRole::root_journal,
                                 c::Coordinates::none(),
                                 {},
                                 {}};
    c::Catalog<c::CatalogTraits<f::MemoryFolder>> catalog(folder, j::kind_readers());
    const c::NamingContext naming{c::DatabaseStem::from_text("borrowed"), {db(), unit(2), {}}};
    const auto created = j::create_journal(catalog, naming, common, j::JournalHeader{});
    using Reopen = j::FileReopener<f::MemoryFolder>;
    using Journal =
        j::JournalWriter<j::JournalTraits<f::MemoryFile, Authority::Proof, Process, Reopen>>;
    auto journal =
        Journal::open(folder.open(created.name), *proof, process, Reopen{&folder, created.name});
    auto transaction = journal.begin(j::TransactionId::from_uuid(id(40)));
    transaction.add(b::view_of("payload"));
    transaction.commit(b::view_of("commit"));
    lease.release();
    bool rejected = false;
    try {
        static_cast<void>(journal.position());
    } catch (const j::JournalStateError &) {
        rejected = true;
    }
    require(rejected, "Journal kept using a released borrowed authority");
    auto another = authority.unit(db(), unit(2));
    another.proof().check();
}
} // namespace

int main() {
    try {
        same_unit_exclusion_and_proof_lifetime();
        ordered_all_or_release_and_open_downgrade();
        fork_checks_do_not_release_inherited_authority();
        borrowed_authority_is_shared_by_journal_and_generation_store();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
