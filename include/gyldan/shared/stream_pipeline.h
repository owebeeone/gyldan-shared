// Candidate assembly only. The catalog must select the encoding separately.
#pragma once
#include <gyldan/core/transaction_stream_codec.h>
#include <gyldan/engine/stream_recovery.h>
#include <gyldan/engine/stream_writer.h>
#include <gyldan/journal/types.h>

namespace gyldan::shared::stream {
namespace pipeline_detail {
namespace es = engine::stream;
namespace cs = core::stream;

class Pages final : public cs::Sequence<cs::Metadata> {
    std::shared_ptr<const es::Snapshot> snapshot_;
    base::Bytes terminal_;
    struct Reader final : cs::Cursor<cs::Metadata> {
        std::unique_ptr<cs::Cursor<es::Cell>> pages;
        cs::MetadataDecoder decoder;
        bool failed = false;
        bool done = false;

        explicit Reader(const Pages &source)
            : pages(source.snapshot_->scan(es::Table::payloads, {})), decoder(source.terminal_) {}

        std::optional<cs::Metadata> next() override {
            if (failed) {
                throw std::logic_error("abandoned metadata cursor");
            }
            if (done) {
                return {};
            }
            failed = true;
            for (;;) {
                if (auto item = decoder.next()) {
                    failed = false;
                    return item;
                }
                auto page = pages->next();
                if (!page) {
                    decoder.finish();
                    done = true;
                    failed = false;
                    return {};
                }
                decoder.load(std::move(page->value));
            }
        }
    };
  public:
    Pages(std::shared_ptr<const es::Snapshot> root, base::Bytes terminal)
        : snapshot_(std::move(root)), terminal_(std::move(terminal)) {}
    std::unique_ptr<cs::Cursor<cs::Metadata>> open() const override {
        return std::make_unique<Reader>(*this);
    }
};

class CapturedChange final : public cs::Change {
    core::Record opening_;
    cs::Commit commit_;
    std::shared_ptr<const es::Snapshot> root_;
    Pages pages_;
  public:
    CapturedChange(core::Record opening, cs::Commit terminal,
                   std::shared_ptr<const es::Snapshot> root, base::Bytes body)
        : opening_(std::move(opening)), commit_(terminal), root_(std::move(root)),
          pages_(root_, std::move(body)) {}
    const core::Record &opening() const override { return opening_; }
    const cs::Commit &commit() const override { return commit_; }
    const cs::Sequence<cs::Operation> &operations() const override { return root_->operations(); }
    const cs::Sequence<cs::Metadata> &metadata() const override { return pages_; }
};
} // namespace pipeline_detail

// Use within the physical reader's callback. No range or reader survives it.
// Keep capture separate from semantic validation against the selected base.
template <class Range>
std::shared_ptr<const core::stream::Change> capture_change(
    engine::stream::Admission &admission, core::Uuid owner,
    const journal::CommitSummary &summary, const Range &range) {
    namespace es = engine::stream;
    core::stream::MetadataDecoder decoder(summary.commit_body);
    const auto terminal = decoder.commit();
    if (terminal.journal_owner != owner || terminal.attempt != summary.id.uuid()) {
        throw base::Damaged(base::Damage::inconsistent, "stream identity mismatch");
    }
    auto workspace = admission.acquire(es::Purpose::recovery, owner, terminal.attempt);
    auto batch = workspace->begin();
    std::optional<core::Record> opening;
    std::uint64_t operations = 0, pages = 0;
    range([&](base::ByteView bytes) {
        if (!opening) {
            opening.emplace(core::decode_record(bytes));
        } else if (operations < terminal.totals.operations) {
            batch->append({core::NumericCodec::from_external<core::OperationNumber>(++operations),
                           core::decode_record(bytes)});
        } else {
            decoder.consume(bytes, [](const auto &) {});
            batch->put(es::Table::payloads, es::writer_detail::ordinal(++pages), bytes);
        }
    });
    if (!opening || operations != terminal.totals.operations) {
        throw base::Damaged(base::Damage::inconsistent, "incomplete change");
    }
    decoder.finish();
    static_cast<void>(batch->seal({core::RevisionNumber::initial(), operations}));
    batch->install();
    return std::make_shared<pipeline_detail::CapturedChange>(
        std::move(*opening), terminal, workspace->snapshot(), summary.commit_body);
}

// Keep publication in caller ownership through reconciliation on exception.
// A returned unknown outcome must be resolved before any further work.
template <class Mark>
engine::JournalResult commit_change(engine::stream::Attempt<Mark> &attempt,
                                    const engine::stream::Resolved &change,
                                    engine::stream::Publication &prepared) {
    auto result = attempt.make_durable(change.commit(), change.metadata());
    if (result.durability == engine::Durability::confirmed) {
        prepared.publish_storage();
        prepared.install();
    }
    return result;
}
} // namespace gyldan::shared::stream
