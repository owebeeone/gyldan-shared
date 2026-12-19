// Main control transactions share the application encoding with model records.
#pragma once
#include <algorithm>
#include <array>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <utility>
#include <vector>
#include <gyldan/shared/authority.h>
#include <gyldan/core/records.h>
#include <gyldan/journal/journal.h>

namespace gyldan::shared::detail {
using StructuralId = core::Uuid;
using StructuralSet = std::set<StructuralId>;

struct StructuralIntent {
    StructuralId publisher;
    StructuralId attempt;
    base::Bytes header;
    StructuralSet dependencies;

    static StructuralIntent from(StructuralId publisher, StructuralId attempt,
                                 const core::Record &record) {
        StructuralSet dependencies;
        const auto capture = [&](const auto &wire, StructuralId owner) {
            const auto version = core::RecordFields::version(wire);
            if (version.layers().front().handle != owner) {
                throw base::Damaged(base::Damage::inconsistent);
            }
            for (std::size_t i = 0; i < version.graph().nodes.size(); ++i) {
                dependencies.insert(version.layer(i).handle);
            }
        };
        const auto &wire = record.wire();
        if (wire.kind == core::RecordKind::Child && !wire.child->links.empty() &&
            core::RecordFields::uuid(wire.child->links.front().parent) == publisher) {
            for (const auto &link : wire.child->links) {
                capture(link.capture, core::RecordFields::uuid(link.parent));
            }
        } else if (wire.kind == core::RecordKind::Merge &&
                   core::RecordFields::uuid(wire.merge->destination) == publisher) {
            capture(wire.merge->source_version, core::RecordFields::uuid(wire.merge->source));
            capture(wire.merge->destination_version, publisher);
        } else {
            throw base::Damaged(base::Damage::inconsistent);
        }
        const auto bytes = record.encoded();
        return {publisher, attempt, {bytes.begin(), bytes.end()}, std::move(dependencies)};
    }

    friend bool operator==(const StructuralIntent &, const StructuralIntent &) = default;
};

enum class IntentState : std::uint8_t { pending = 1, committed = 2, aborted = 3 };
enum class IntentPoint { registered, prepared, protected_commit, resolved };

class StructuralIndex {
    struct Entry {
        StructuralIntent intent;
        IntentState state;
    };
    std::map<StructuralId, Entry> entries_;

    static constexpr std::uint8_t retirement_tag = 4;
    std::map<StructuralId, StructuralId> retiring_;

    static StructuralId read_id(base::ByteView &input) {
        StructuralId::Bytes bytes{};
        if (input.size() < bytes.size()) {
            throw base::Damaged(base::Damage::missing);
        }
        std::copy_n(input.begin(), bytes.size(), bytes.begin());
        input = input.subspan(bytes.size());
        return StructuralId::from_bytes(bytes);
    }

  public:
    // The captured header is canonical evidence for both dependency UUIDs
    // and exact coordinates. Never reconstruct it from the current live view.
    static base::Bytes encode(const StructuralIntent &intent, IntentState state) {
        base::Bytes bytes{static_cast<std::uint8_t>(state)};
        base::append(bytes, intent.publisher.bytes());
        base::append(bytes, intent.attempt.bytes());
        base::append(bytes, intent.header);
        return bytes;
    }

    // Tag 4 permanently fences a child. No physical removal is authorized.
    static base::Bytes retirement(StructuralId unit, StructuralId operation) {
        base::Bytes result{retirement_tag};
        base::append(result, unit.bytes());
        base::append(result, operation.bytes());
        return result;
    }

    const auto &retiring() const noexcept {
        return retiring_;
    }

    std::optional<StructuralIntent> birth(StructuralId unit) const {
        std::optional<StructuralIntent> result;
        for (const auto &[id, entry] : entries_) {
            if (entry.state != IntentState::committed) {
                continue;
            }
            const auto header = core::Record::decode(entry.intent.header);
            if (header.wire().child && core::RecordFields::uuid(header.wire().child->handle) == unit) {
                if (result) {
                    throw base::Damaged(base::Damage::inconsistent);
                }
                result = entry.intent;
            }
        }
        return result;
    }

    void apply(base::ByteView bytes) {
        if (bytes.empty()) {
            throw base::Damaged(base::Damage::missing);
        }
        const auto state = static_cast<IntentState>(bytes.front());
        bytes = bytes.subspan(1);
        const auto publisher = read_id(bytes);
        const auto attempt = read_id(bytes);
        if (static_cast<unsigned>(state) == retirement_tag) {
            if (!bytes.empty() || blocks(publisher) || retiring_.contains(publisher) ||
                std::ranges::any_of(retiring_, [&](const auto &item) { return item.second == attempt; })) {
                throw base::Damaged(base::Damage::inconsistent);
            }
            if (!birth(publisher) || attempt.is_nil()) {
                throw base::Damaged(base::Damage::inconsistent);
            }
            retiring_.emplace(publisher, attempt);
            return;
        }
        const auto header = core::Record::decode(bytes);
        auto intent = StructuralIntent::from(publisher, attempt, header);
        if ((header.wire().child &&
             retiring_.contains(core::RecordFields::uuid(header.wire().child->handle))) ||
            std::ranges::any_of(intent.dependencies, [&](auto id) { return retiring_.contains(id); })) {
            throw base::Damaged(base::Damage::inconsistent);
        }
        if (state == IntentState::pending) {
            if (entries_.emplace(attempt, Entry{std::move(intent), state}).second) {
                return;
            }
        } else if (state == IntentState::committed || state == IntentState::aborted) {
            const auto found = entries_.find(attempt);
            if (found != entries_.end() && found->second.state == IntentState::pending &&
                found->second.intent == intent) {
                found->second.state = state;
                return;
            }
        }
        throw base::Damaged(base::Damage::inconsistent);
    }

    void verify_publications(const StructuralSet &published) const {
        for (const auto &[attempt, entry] : entries_) {
            if (published.contains(attempt) != (entry.state == IntentState::committed)) {
                throw base::Damaged(base::Damage::inconsistent);
            }
        }
    }

    bool used(StructuralId attempt) const {
        return entries_.contains(attempt);
    }

    IntentState state(const StructuralIntent &intent) const {
        const auto found = entries_.find(intent.attempt);
        if (found == entries_.end() || found->second.intent != intent) {
            throw base::Damaged(base::Damage::inconsistent);
        }
        return found->second.state;
    }

    std::vector<StructuralIntent> pending() const {
        std::vector<StructuralIntent> result;
        for (const auto &[id, entry] : entries_) {
            if (entry.state == IntentState::pending) {
                result.push_back(entry.intent);
            }
        }
        return result;
    }

    bool blocks(StructuralId unit) const {
        return std::ranges::any_of(entries_, [&](const auto &item) {
            const auto &entry = item.second;
            return entry.state != IntentState::aborted &&
                   entry.intent.dependencies.contains(unit);
        });
    }

    void require_control(base::ByteView bytes) const {
        if (bytes.empty()) {
            throw base::Damaged(base::Damage::missing);
        }
        const auto phase = static_cast<IntentState>(bytes.front());
        bytes = bytes.subspan(1);
        const auto publisher = read_id(bytes);
        const auto attempt = read_id(bytes);
        if (static_cast<unsigned>(phase) == retirement_tag) {
            const auto found = retiring_.find(publisher);
            if (found == retiring_.end() || found->second != attempt || !bytes.empty()) {
                throw base::Damaged(base::Damage::inconsistent);
            }
            return;
        }
        const auto current = state(StructuralIntent::from(publisher, attempt,
                                                          core::Record::decode(bytes)));
        if (phase != IntentState::pending && phase != current) {
            throw base::Damaged(base::Damage::inconsistent);
        }
    }

    void require_birth(StructuralId child, const std::vector<core::ParentLink> &links) const {
        const auto header = core::Records::child(child, links);
        const auto count = std::ranges::count_if(entries_, [&](const auto &item) {
            const auto &entry = item.second;
            return entry.state == IntentState::committed &&
                   entry.intent.publisher == links.front().parent &&
                   std::ranges::equal(header.encoded(), entry.intent.header);
        });
        if (count != 1) {
            throw base::Damaged(base::Damage::inconsistent);
        }
    }

    void require_adoptable(const StructuralIntent &intent) const {
        if (state(intent) != IntentState::committed) {
            throw base::Damaged(base::Damage::inconsistent);
        }
    }
};

} // namespace gyldan::shared::detail
