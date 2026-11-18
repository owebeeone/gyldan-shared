// A captured native Journal reader remains the authority for framing/outcomes.
#pragma once
#include <optional>
#include <utility>
#include <gyldan/journal/journal.h>

namespace gyldan::shared {

// ReaderFactory returns a fresh File for the selected opened database location.
// Adapter owns/borrows the same unit's exclusive authority. Both collaborators
// must keep their backing folder, lock and process source alive. ReaderFactory
// can open read-only handles; this source's recovery operations are writable.
template <class Adapter, class ReaderFactory> class ReplaySource {
    Adapter adapter_;
    ReaderFactory read_;

  public:
    ReplaySource(Adapter adapter, ReaderFactory reader)
        : adapter_(std::move(adapter)), read_(std::move(reader)) {}

    void prepare() {
        adapter_.prepare();
    }

    void make_durable() {
        adapter_.sync_recovery_input();
    }

    journal::JournalPosition position() const {
        return adapter_.position();
    }

    auto capture(std::optional<journal::JournalPosition> after = {}) {
        using File = decltype(read_());
        auto file = read_();
        return after ? journal::JournalReader<File>::open_from(std::move(file), *after)
                     : journal::JournalReader<File>::open(std::move(file));
    }

    journal::JournalPosition beginning_position() {
        return capture().beginning_position();
    }

    void verify_boundary(const journal::JournalPosition &position,
                         std::optional<journal::TransactionId> preceding) {
        capture().verify_position(position, preceding);
    }

    bool latest_commit_follows(const journal::JournalPosition &before,
                               std::optional<journal::TransactionId> preceding,
                               journal::TransactionId latest) {
        return capture().latest_commit_follows(before, preceding, latest, position());
    }

    std::optional<journal::TransactionId> latest_transaction() {
        return adapter_.last_commit();
    }
};

template <class Adapter, class ReaderFactory>
ReplaySource(Adapter, ReaderFactory) -> ReplaySource<Adapter, ReaderFactory>;

} // namespace gyldan::shared
