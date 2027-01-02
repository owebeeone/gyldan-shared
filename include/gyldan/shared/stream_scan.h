// Candidate physical capture. The caller binds the catalog identity and
// provides the fixed input. As with NativeReplayStream, no callback
// authorizes publication until structural and model validation, successful
// scan completion and synchronization of the captured input.
#pragma once
#include <gyldan/shared/journal_adapter.h>
#include <gyldan/shared/stream_pipeline.h>
#include <gyldan/journal/reader.h>

namespace gyldan::shared::stream {
using Captured = engine::stream::Captured<JournalPublication>;

// Preserve exact marks even for controls and reused transaction UUIDs.
// Verify a supplied resume point once on this journal before enumerating.
template <files::File File, class Visit>
journal::JournalEnded scan_changes(File file,
                                  engine::stream::Admission &admission, UnitId owner,
                                  bool main, Visit &&visit,
                                  std::optional<JournalPublication> start = {},
                                  journal::PendingLimits limits = {}) {
    using Reader = journal::JournalReader<File>;
    auto reader = start ? Reader::open_from(std::move(file), start->before, limits)
                        : Reader::open(std::move(file), limits);
    if (reader.header().records != journal::RecordEncoding::of(6)) {
        throw DatabaseRefused(Refusal::unsupported_format, owner);
    }
    auto before = start.value_or(JournalPublication{reader.beginning_position(), {}});
    reader.verify_position(before.before, before.previous);
    return reader.for_each_record_stream([&](const journal::CommitSummary &summary,
                                               const auto &records) {
        const JournalPublication end{summary.end, summary.id};
        if (summary.has_records) {
            visit(Captured{before, end, capture_change(admission, owner.uuid(), summary, records)});
        } else {
            if (!main) {
                throw DatabaseRefused(Refusal::journal_invalid, owner, {}, summary.end);
            }
            visit(Captured{before, end, engine::stream::Control{
                owner.uuid(), summary.id.uuid(), summary.commit_body}});
        }
        before = end;
    });
}
} // namespace gyldan::shared::stream
