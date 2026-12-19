// Internal first-milestone protocol. No normal catalog accepts this experimental
// encoding. The release converter and lifecycle reader must land together.
#pragma once
#include <algorithm>
#include <array>
#include <map>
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
                   core::RecordFields::uuid(wire.merge->destination) == publisher &&
                   !wire.merge->legacy_no_source_evidence.value_or(false)) {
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

    void apply(base::ByteView bytes) {
        if (bytes.empty()) {
            throw base::Damaged(base::Damage::missing);
        }
        const auto state = static_cast<IntentState>(bytes.front());
        bytes = bytes.subspan(1);
        const auto publisher = read_id(bytes);
        const auto attempt = read_id(bytes);
        auto intent = StructuralIntent::from(publisher, attempt, core::Record::decode(bytes));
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

inline journal::JournalHeader structural_test_header() {
    journal::JournalHeader header;
    header.records = journal::RecordEncoding::of(0x7fff0001U);
    return header;
}

} // namespace gyldan::shared::detail
