#pragma once
#include "transaction_ranges.h"

namespace gyldan::shared::candidate {
// Physical evidence only. Caller holds a stable catalog observation and
// quiescent source through return. The visitor validates the selected
// semantic envelope privately. No consumer effects before success.
struct DuplicateCommit {};

struct AttemptEvidence {
    journal::TransactionId target;
    journal::Outcome latest = journal::Outcome::unknown;
    std::optional<base::ByteOffset> committed_start{};

    void insert_or_assign(journal::TransactionId id, journal::Outcome status) {
        if (id == target) {
            latest = status;
        }
    }

    void erase(journal::TransactionId id) {
        insert_or_assign(id, journal::Outcome::unknown);
    }
};

template <files::File File, class Record, class Terminal>
journal::Outcome inspect_attempt(File source, files::PhysicalFile binding,
                                 const catalog::CommonHeader &owner, journal::TransactionId id,
                                 Record &&record, Terminal &&terminal,
                                 journal::PendingLimits limits = range_limits) {
    namespace d = journal::detail;
    const auto check = [](bool valid) {
        if (!valid) {
            throw journal::JournalRecoveryRefused(journal::RecoveryFault::recovery_input_changed);
        }
    };
    check(source.physical() == binding);
    const auto headers = d::read_headers(source);
    check(headers.common == owner);
    const auto end = base::ByteOffset::zero() + source.length();
    const auto digest = d::recovery_checksum(source, end);
    const auto checkpoints = d::read_checkpoints(source, headers);
    const auto scan = [&](std::optional<base::ByteOffset> selected) {
        AttemptEvidence evidence{id};
        auto result = d::scan(
            source, headers, checkpoints, end, {}, evidence,
            [](const journal::CommittedTransaction &) {}, limits, d::ScanMode::discard_payloads,
            [&](auto first, auto, const auto &, const auto &chunk) {
                if (chunk.transaction != id) {
                    return;
                }
                if (chunk.kind == journal::ChunkKind::commit) {
                    if (evidence.committed_start) {
                        throw DuplicateCommit{};
                    }
                    evidence.committed_start = first;
                    if (selected == first) {
                        terminal(chunk.body);
                    }
                } else if (selected == first) {
                    chunk.visit_records(record);
                }
            });
        if (result.ended.end == journal::JournalEnd::damaged) {
            throw journal::JournalDamaged(result.ended.found, result.ended.good_end);
        }
        check(source.physical() == binding && base::ByteOffset::zero() + source.length() == end &&
              d::recovery_checksum(source, end) == digest);
        if (result.ended.end != journal::JournalEnd::clean) {
            evidence.latest = journal::Outcome::unknown;
        }
        return evidence;
    };
    const auto found = scan({});
    if (!found.committed_start) {
        return checkpoints.trusted && found.latest == journal::Outcome::aborted
                   ? journal::Outcome::aborted
                   : journal::Outcome::unknown;
    }
    if (found.latest != journal::Outcome::committed) {
        return journal::Outcome::unknown;
    }
    const auto confirmed = scan(found.committed_start);
    check(confirmed.committed_start == found.committed_start && confirmed.latest == found.latest);
    return journal::Outcome::committed;
}
} // namespace gyldan::shared::candidate
