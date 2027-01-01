#pragma once
#include "transaction_index.h"
#include <gyldan/journal/journal.h>

namespace gyldan::shared::candidate {
// Candidate ceiling only. Both isolated writer and reader use the same limit.
inline constexpr journal::PendingLimits range_limits{journal::PendingLimits{}.transactions,
                                                     std::numeric_limits<std::int64_t>::max()};

struct TornRange {
    journal::JournalEnded ended;
};

// One private directory per pinned, quiescent physical journal. It cannot be
// imported, reopened or attached to another file. The lease owner must keep
// this source immutable until the final visitor returns.
template <files::File Source, files::File Temp> class TransactionRanges {
    using Index = TransactionIndex<Temp>;
    using Offset = base::ByteOffset;
    using Count = base::ByteCount;
    using Access = journal::detail::PositionAccess;
    Source pin_;
    files::PhysicalFile physical_;
    Offset limit_;
    std::optional<typename Index::Snapshot> frames_;
    std::optional<typename Index::Snapshot> commits_;
    base::Checksum32 checksum_;
    bool historical_;

    static void verify(bool condition) {
        if (!condition) {
            throw journal::JournalRecoveryRefused(journal::RecoveryFault::recovery_input_changed);
        }
    }

    static auto key(Offset first, journal::ChunkIndex index) {
        base::Bytes bytes(12);
        journal::detail::put(bytes, 0, 8, journal::detail::raw(first));
        journal::detail::put(bytes, 8, 4, journal::detail::raw(index));
        return bytes;
    }

    static void capture(Index &frames, Index &commits, Offset first, Offset at,
                        const journal::FrameRead &frame, const journal::detail::ChunkView &chunk) {
        namespace d = journal::detail;
        base::Bytes location(28);
        d::put(location, 0, 8, d::raw(at));
        d::put(location, 8, 8, d::raw(frame.next));
        d::put(location, 16, 8, d::raw(*frame.number));
        d::put(location, 24, 4, d::raw(base::Crc32c::of(frame.payload)));
        frames.put(key(first, chunk.index), location);
        if (chunk.kind == journal::ChunkKind::commit) {
            auto entry = key(first, chunk.index);
            entry.resize(28);
            d::put_uuid(entry, 12, chunk.transaction.uuid());
            commits.put(key(at, chunk.index), entry);
        }
    }

    void unchanged() const {
        const auto current = Offset::zero() + pin_.length();
        verify(pin_.physical() == physical_ &&
               (historical_ ? current >= limit_ : current == limit_) &&
               journal::detail::recovery_checksum(pin_, limit_) == checksum_);
    }

  public:
    TransactionRanges(const TransactionRanges &) = delete;
    TransactionRanges &operator=(const TransactionRanges &) = delete;

    // after must be a previously proven checkpoint. A historical cut must
    // itself be reproven as the precise end of a commit in this scan.
    TransactionRanges(Source pin, Scratch<Temp> &scratch,
                      journal::PendingLimits limits = range_limits,
                      std::optional<journal::JournalPosition> after = {},
                      std::optional<journal::JournalPosition> through = {})
        : pin_(std::move(pin)), physical_(pin_.physical()),
          limit_(through ? Access::end(*through) : Offset::zero() + pin_.length()),
          checksum_(journal::detail::recovery_checksum(pin_, limit_)),
          historical_(through.has_value()) {
        namespace d = journal::detail;
        Index frames(scratch), commits(scratch);
        const auto headers = d::read_headers(pin_);
        if (through) {
            d::validate_position(headers, *through);
        }
        const auto checkpoints =
            through ? d::Checkpoints{{}, false} : d::read_checkpoints(pin_, headers);
        if (limit_ < headers.data) {
            throw journal::JournalRefused(journal::HeaderFault::cut_short);
        }
        if (after) {
            d::validate_position(headers, *after);
            if (Access::end(*after) > limit_) {
                throw journal::InvalidPosition(journal::PositionFault::outside_file);
            }
        }
        d::DiscardOutcomes ignored;
        const auto result = d::scan(
            pin_, headers, checkpoints, limit_, after, ignored,
            [](const journal::CommittedTransaction &) {}, limits, d::ScanMode::discard_payloads,
            [&](auto first, auto at, const auto &frame, const auto &chunk) {
                capture(frames, commits, first, at, frame, chunk);
            });
        if (result.ended.end == journal::JournalEnd::torn) {
            throw TornRange{result.ended};
        }
        if (result.ended.end != journal::JournalEnd::clean) {
            throw journal::JournalDamaged(result.ended.found, result.ended.good_end);
        }
        if (through && result.last_commit != through) {
            throw journal::InvalidPosition(journal::PositionFault::invalid_coordinate);
        }
        unchanged();
        frames_.emplace(frames.snapshot());
        commits_.emplace(commits.snapshot());
    }

    // Consumers stage privately. No irreversible effects until replay returns.
    template <class Record, class Terminal>
    void replay(Record &&record, Terminal &&terminal) const {
        namespace d = journal::detail;
        unchanged();
        const auto index = *frames_;
        const auto directory = *commits_;
        directory.visit([&](const auto &position, const auto &entry) {
            const auto end_key = position.read(Offset::zero(), Count::bytes(12));
            const auto info = entry.read(Offset::zero(), Count::bytes(28));
            const auto first = Offset::at(d::get(info, 0, 8));
            const auto last = d::get(info, 8, 4);
            const auto id = journal::TransactionId::from_uuid(d::uuid_at(info, 12));
            auto minimum = first;
            for (std::uint64_t ordinal = 0; ordinal <= last; ++ordinal) {
                const auto number = journal::ChunkIndex::of(static_cast<std::uint32_t>(ordinal));
                const auto stored = index.find(key(first, number));
                verify(stored.has_value());
                const auto location = stored->read(Offset::zero(), Count::bytes(28));
                const auto at = Offset::at(d::get(location, 0, 8));
                verify(at >= minimum && (ordinal != 0 || at == first));
                const auto frame = journal::read_frame(pin_, at, limit_);
                verify(frame.number && d::raw(*frame.number) == d::get(location, 16, 8) &&
                       d::raw(frame.next) == d::get(location, 8, 8) &&
                       d::raw(base::Crc32c::of(frame.payload)) == d::get(location, 24, 4));
                minimum = frame.next;
                const auto chunk = d::decode_chunk_view(frame.payload);
                verify(chunk && chunk->transaction == id && chunk->index == number);
                if (ordinal == last) {
                    verify(chunk->kind == journal::ChunkKind::commit &&
                           d::raw(chunk->records_chunks) == last && key(at, number) == end_key);
                    terminal(id, first, chunk->body);
                } else {
                    verify(chunk->kind == journal::ChunkKind::records);
                    chunk->visit_records([&](base::ByteView bytes) { record(id, first, bytes); });
                }
            }
        });
        unchanged();
    }
};
} // namespace gyldan::shared::candidate
