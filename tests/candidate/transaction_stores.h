#pragma once
#include "transaction_workspace.h"
#include "transaction_decisions.h"
#include <gyldan/engine/model_view.h>

namespace gyldan::shared::candidate {
// Test sink for non-reference SetStore records. Baseline is a pinned
// immutable reader. It provides the original value without copying it
// into every assignment. Store equality differs from owned-slot equality.
template <class Traits, files::TemporaryFolder Folder, class Baseline> class StoreStream {
    using Workspace = TransactionWorkspace<Traits, Folder>;
    using Root = typename Workspace::Snapshot;
    using Number = core::OperationNumber;
    using Codec = core::NumericCodec;
    static constexpr auto zero = Codec::from_external<Number>(0);
    static constexpr std::size_t record_limit = 64 * 1024;

    static base::Bytes order_key(Number n) {
        base::Bytes key(9, 0);
        auto value = Codec::to_external(n);
        for (std::size_t i = 8; i > 0; --i) {
            key[i] = static_cast<std::uint8_t>(value & 255);
            value >>= 8;
        }
        return key;
    }

    static base::Bytes store_key(std::string_view property, const core::Key &key) {
        core::require_property_name(property);
        auto result = engine::model_detail::pending_store_key(property, key);
        result.insert(result.begin(), 1);
        return result;
    }

    static std::optional<base::Bytes> read(const Root &root, base::ByteView key,
                                           std::size_t limit) {
        std::optional<base::Bytes> result;
        root.lookup(key, [&](auto bytes) {
            if (bytes) {
                if (!result) {
                    result.emplace();
                }
                if (bytes->size() > limit - result->size()) {
                    throw base::Damaged(base::Damage::inconsistent, "scratch store size");
                }
                base::append(*result, *bytes);
            }
        });
        return result;
    }

    static auto record(const Root &root, base::ByteView key) {
        const auto bytes = read(root, key, record_limit);
        if (!bytes) {
            throw base::Damaged(base::Damage::inconsistent, "missing scratch operation");
        }
        auto document = core::decode_record(*bytes);
        if (document.wire().kind != core::RecordKind::SetStore || !document.wire().set_store) {
            throw base::Damaged(base::Damage::inconsistent, "expected store");
        }
        return document;
    }

    Workspace workspace_;
    Baseline base_;
    Number count_ = zero;
    std::exception_ptr failure_;
    bool busy_ = false;
    bool ended_ = false;

    struct Guard {
        bool &flag;

        explicit Guard(bool &state) : flag(state) {
            if (std::exchange(flag, true)) {
                throw std::logic_error("nested store mutation");
            }
        }

        ~Guard() {
            flag = false;
        }
    };

    void require_open() const {
        if (ended_) {
            throw std::logic_error("closed store stream");
        }
        if (failure_) {
            std::rethrow_exception(failure_);
        }
    }

  public:
    class View {
        friend class StoreStream;
        Root root_;
        Baseline base_;
        Number count_;

        View(const StoreStream &stream)
            : root_(stream.workspace_.snapshot()), base_(stream.base_),
              count_(stream.failure_ ? zero : stream.count_) {}

      public:
        Number count() const {
            return count_;
        }

        auto get(std::string_view property, const core::Key &key) const
            -> std::optional<core::Value> {
            const auto encoded = store_key(property, key);
            if (count_ != zero) {
                if (const auto last = read(root_, encoded, 9)) {
                    const auto document = record(root_, *last);
                    const auto &wire = *document.wire().set_store;
                    if (wire.property != property || core::RecordFields::key(wire.key) != key) {
                        throw base::Damaged(base::Damage::inconsistent, "wrong store locator");
                    }
                    return core::RecordFields::value(wire.value);
                }
            }
            return base_(property, key);
        }

        // Ordered, provisional effects. A fresh pass can be made after
        // receipt edits without mutating a previously captured view.
        template <class Visit> bool resolve(Visit &&visit) const {
            bool changed = false;
            for (auto n = zero; n < count_;) {
                n = n.next();
                const auto position = order_key(n);
                const auto document = record(root_, position);
                const auto &wire = *document.wire().set_store;
                const auto entry = core::RecordFields::key(wire.key);
                const auto last = read(root_, store_key(wire.property, entry), 9);
                if (!last || last->size() != 9 || *last < position) {
                    throw base::Damaged(base::Damage::inconsistent, "invalid store locator");
                }
                const auto value = core::RecordFields::value(wire.value);
                const bool effective = *last == position && base_(wire.property, entry) != value;
                changed |= effective;
                visit(core::ReplayDecision{n, effective ? core::ReplayEffect::effective
                                                        : core::ReplayEffect::dropped},
                      wire.property, entry, value);
            }
            return changed;
        }
    };

    StoreStream(TransactionBudget<Traits> &pool, const ScratchVolume &storage, Folder &folder,
                ScratchLimits limits, Baseline base)
        : workspace_(pool, storage, folder, limits), base_(std::move(base)) {}

    View view() const {
        return View(*this);
    }

    // The producer calls set synchronously. Never retain either borrowed sink.
    template <class Produce, class Stage> void accept(Produce &&produce, Stage &&stage) {
        Guard guard(busy_);
        require_open();
        auto next = count_;
        std::exception_ptr rejected;
        workspace_.stage_then(
            [&](auto put) {
                produce([&](std::string_view name, const core::Key &key, const core::Value &value) {
                    if (rejected) {
                        std::rethrow_exception(rejected);
                    }
                    try {
                        if (value.is_reference()) {
                            throw std::invalid_argument("references require the model resolver");
                        }
                        const auto entry = store_key(name, key);
                        const auto document = core::Records::set_store(name, key, value);
                        if (document.encoded().size() > record_limit) {
                            throw std::length_error("candidate record window");
                        }
                        next = next.next();
                        const auto position = order_key(next);
                        put(position, document.encoded());
                        put(entry, position);
                    } catch (...) {
                        rejected = std::current_exception();
                        throw;
                    }
                });
                if (rejected) {
                    std::rethrow_exception(rejected);
                }
            },
            [&](const Root &root) {
                bool started = false;
                try {
                    for (auto n = count_; n < next;) {
                        n = n.next();
                        const auto document = record(root, order_key(n));
                        started = true;
                        stage(document);
                    }
                } catch (...) {
                    if (started) {
                        failure_ = std::current_exception();
                    }
                    throw;
                }
            });
        count_ = next;
    }

    View freeze() {
        Guard guard(busy_);
        require_open();
        auto captured = view();
        ended_ = true;
        return captured;
    }

    void abort() {
        Guard guard(busy_);
        if (ended_) {
            throw std::logic_error("closed store stream");
        }
        ended_ = true;
        count_ = zero;
        if (failure_) {
            std::rethrow_exception(failure_);
        }
    }
};
} // namespace gyldan::shared::candidate
