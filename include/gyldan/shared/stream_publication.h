// Ordinary encoding-6 changes on an already bootstrapped, captured model.
#pragma once
#include <gyldan/engine/migration_store.h>
#include <gyldan/engine/model_view.h>
#include <gyldan/engine/stream_live.h>
#include <gyldan/engine/transaction_workspace.h>
#include <gyldan/engine/unit_metadata.h>
#include <gyldan/shared/journal_adapter.h>
#include <gyldan/shared/native_store.h>
#include <gyldan/shared/working_set_mapped.h>

namespace gyldan::shared::stream {
// A receiver owns one admitted writer. The assembly supplies the exact base
// and a resolved stream, and keeps both until prepare ends.
template <class Storage>
class ModelReceiver final : public engine::stream::Receiver<JournalPublication> {
    using Writer = typename Storage::Writer;
    using View = typename Storage::View;
    using Base = engine::ModelView<Storage>;
    using Resolved = engine::stream::Resolved;
    using Fields = core::RecordFields;

    struct Pending final : engine::stream::Publication {
        std::unique_ptr<Writer> writer;
        std::shared_ptr<std::optional<View>> installed;
        std::optional<View> published;
        bool visible_ = false;

        Pending(std::unique_ptr<Writer> target, std::shared_ptr<std::optional<View>> result)
            : writer(std::move(target)), installed(std::move(result)) {}

        void publish_storage(const BeforeVisible &before_visible) override {
            try {
                published.emplace(writer->commit(before_visible));
                visible_ = true;
            } catch (const NativePublicationFailure &) {
                visible_ = true;
                throw;
            }
        }
        bool visible() const noexcept override { return visible_; }
        void install() noexcept override {
            static_assert(std::is_nothrow_move_constructible_v<View>);
            installed->emplace(std::move(*published));
        }
    };

    std::unique_ptr<Writer> writer_;
    const Base &base_;
    base::ByteCount memory_;
    std::shared_ptr<std::optional<View>> installed_ = std::make_shared<std::optional<View>>();

    // The shadow and physical target provide the same indexed operations.
    template <class Target> struct Projection {
        using Writer = Target;
        using View = typename Storage::View;
        using InternId = typename Storage::InternId;
        using KeyView = typename Storage::KeyView;
        using Bytes = typename Storage::Bytes;
    };

    template <class Target>
    void project(Target &writer, const JournalPublication &before, const Resolved &change,
                 const engine::UnitDescriptor &previous) const {
        using Layout = engine::ModelLayout<Projection<Target>>;
        using Metadata = engine::UnitMetadata<Projection<Target>>;
        if (Metadata::require(writer) != previous) {
            throw base::Damaged(base::Damage::inconsistent, "transaction base changed");
        }
        auto next = previous;
        next.change = *change.commit().change;
        next.checkpoint = engine::capture::at_change(base_.version(), next.change);
        engine::capture::Frontier observed;
        for (const auto &layer : base_.layers()) {
            engine::capture::observe(observed, {layer.handle, layer.change});
            if (layer.handle != previous.definition.id) {
                engine::capture::observe(observed, engine::UnitMetadata<Storage>::frontier(layer.storage));
            }
        }
        Metadata::write_frontier(writer, observed);
        Metadata::write_streamed(writer, next, [&](auto created, auto touched) {
            // One scan per target. Rank-ordered creations precede all writes.
            auto rows = change.physical_effects().open();
            while (auto row = rows->next()) {
                const auto &wire = row->record.wire();
                if (wire.kind == core::RecordKind::Create) {
                    const auto id = Fields::uuid(wire.create->instance);
                    Layout::create(writer, id, Fields::uuid(wire.create->concept_id));
                    created(id);
                } else if (wire.kind == core::RecordKind::SetStore) {
                    const auto &store = *wire.set_store;
                    if (store.property == engine::migration::applied_store_property) {
                        throw base::Damaged(base::Damage::inconsistent, "unexpected migration receipt");
                    }
                    Layout::write_store(writer, store.property, Fields::key(store.key),
                                        Fields::value(store.value));
                } else {
                    const auto write = [&](const auto &op, const std::optional<core::Value> &value) {
                        core::PropertyRef slot{Fields::uuid(op.instance), std::string(op.property),
                                               Fields::key(op.key)};
                        if (!slot.key.is_none()) {
                            throw base::Damaged(base::Damage::inconsistent, "expected scalar slot");
                        }
                        Layout::write(writer, slot, value, {}, next.change,
                                      base_.continued_link_binding(slot, value));
                        touched(slot);
                    };
                    if (wire.kind == core::RecordKind::Set) {
                        write(*wire.set, Fields::value(wire.set->value));
                    } else if (wire.kind == core::RecordKind::Remove) {
                        write(*wire.remove, std::nullopt);
                    } else {
                        throw base::Damaged(base::Damage::inconsistent, "unexpected effect");
                    }
                }
            }
        });
        Layout::publication(writer, change.commit().attempt, before.encode());
    }

  public:
    ModelReceiver(std::unique_ptr<Writer> writer, const Base &view, const Options &options)
        : writer_(std::move(writer)), base_(view), memory_(options.transaction_memory_bytes) {}

    const std::optional<View> &installed() const noexcept { return *installed_; }

    std::unique_ptr<engine::stream::Publication>
    prepare(const JournalPublication &before, const Resolved &change) override {
        const auto &commit = change.commit();
        const auto &head = base_.layers().front();
        const auto previous = engine::UnitMetadata<Storage>::require(head.storage);
        const auto &opening = change.opening().wire();
        if (opening.kind != core::RecordKind::Begin || commit.totals.activations ||
            previous.closed || previous.definition.id != head.handle ||
            previous.change != head.change || commit.journal_owner != head.handle ||
            commit.after_change != head.change || commit.change != head.change.next() ||
            Fields::uuid(opening.begin->handle) != head.handle ||
            Fields::version(opening.begin->version) != base_.version()) {
            throw base::Damaged(base::Damage::inconsistent, "ordinary publication base");
        }
        engine::stream::validate_fixed_effects(change, base_);
        auto pending = std::make_unique<Pending>(std::move(writer_), installed_);
        auto &writer = *pending->writer;
        auto apply = [&](auto &target) { project(target, before, change, previous); };
        if constexpr (requires { writer.stage_replay_anchor(std::nullopt); }) {
            writer.stage_replay_anchor(mapped_replay_anchor(
                {before.before, before.previous, journal::TransactionId::from_uuid(commit.attempt)}));
            writer.prepare_stream(apply, memory_);
        } else {
            // Factory writers supply the session threshold and derive the
            // mapped anchor from the publication link at commit.
            writer.prepare_stream(apply);
        }
        return pending;
    }
};
} // namespace gyldan::shared::stream
