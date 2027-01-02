// Encoding 6 ordinary changes. The caller owns catalog identity, exclusive
// writer authority and the private model until activation.
#pragma once
#include <gyldan/shared/stream_attempt.h>
#include <gyldan/shared/stream_scan.h>

namespace gyldan::shared::stream {
template <class Traits> class WriteSession {
    using Writer = journal::JournalWriter<Traits>;
    JournalPublication before_;
    std::unique_ptr<engine::stream::Workspace> workspace_;
    JournalAttempt<Traits> attempt_;

    static JournalPublication boundary(Writer &writer, core::Uuid owner) {
        if (writer.header().records != journal::RecordEncoding::of(6)) {
            throw DatabaseRefused(Refusal::unsupported_format, UnitId::from_uuid(owner));
        }
        // Opening a writer only verifies the checkpoint slots. Preparation
        // can advance them if a prior terminal reached disk before its slot.
        writer.prepare();
        return {writer.position(), writer.last_commit()};
    }

  public:
    WriteSession(Writer &writer, engine::stream::Admission &admission,
                 core::Uuid owner, core::Uuid id, const core::Record &opening)
        : before_(boundary(writer, owner)),
          workspace_(admission.acquire(engine::stream::Purpose::writer, owner, id)),
          attempt_(writer, owner, id, opening) {}

    const JournalPublication &before() const noexcept { return before_; }
    engine::stream::Workspace &workspace() { return *workspace_; }
    engine::stream::Attempt<journal::JournalPosition> &attempt() { return attempt_; }

    // The caller retains the publication for reconciliation on storage errors.
    engine::JournalResult commit(const engine::stream::Resolved &change,
                                 engine::stream::Publication &prepared) {
        return commit_change(attempt(), change, prepared);
    }

    void rollback() noexcept { attempt_.rollback(); }
};

// Run after torn-tail handling. Keep one captured end across both passes.
// Check framing before synchronization. Resolve one change at a time.
// The consumer validates the current base before each private application.
// Discard private state on exception. Only a successful return permits
// handoff to a reader. Lifecycle and structural scheduling belong upstream.
template <files::File File, class Sync, class Apply>
JournalPublication recover_private(File file, engine::stream::Admission &admission,
                                   UnitId owner, Sync &&sync, Apply &&apply,
                                   std::optional<JournalPublication> start = {},
                                   journal::PendingLimits limits = {}) {
    namespace es = engine::stream;
    using Reader = journal::JournalReader<File>;
    auto reader = start ? Reader::open_from(std::move(file), start->before, limits)
                        : Reader::open(std::move(file), limits);
    if (reader.header().records != journal::RecordEncoding::of(6)) {
        throw DatabaseRefused(Refusal::unsupported_format, owner);
    }
    auto before = start.value_or(JournalPublication{reader.beginning_position(), {}});
    reader.verify_position(before.before, before.previous);
    const auto require_clean = [](const journal::JournalEnded &scan) {
        if (scan.end != journal::JournalEnd::clean) {
            throw journal::JournalDamaged(scan.found, scan.good_end);
        }
    };
    bool any = false;
    require_clean(reader.for_each_commit_summary([&](const journal::CommitSummary &summary) {
        if (!summary.has_records) {
            throw DatabaseRefused(Refusal::journal_invalid, owner, {}, summary.end);
        }
        any = true;
    }));
    if (!any) {
        return before;
    }
    sync();
    require_clean(reader.for_each_record_stream([&](const journal::CommitSummary &summary,
                                                      const auto &records) {
        auto captured = capture_change(admission, owner.uuid(), summary, records);
        if (captured->opening().wire().kind != core::RecordKind::Begin) {
            throw DatabaseRefused(Refusal::journal_invalid, owner, {}, summary.end);
        }
        auto scratch = admission.acquire(es::Purpose::recovery, owner.uuid(), summary.id.uuid());
        es::WorkspaceReplayResolver resolver(captured, [&](const es::Resolved &change) {
            apply(before, change);
        });
        static_cast<void>(resolver.validate(*captured, *scratch));
        before = JournalPublication{summary.end, summary.id};
    }));
    return before;
}
} // namespace gyldan::shared::stream
