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
#include <gyldan/engine/capture/graph.h>
#include <gyldan/journal/journal.h>

namespace gyldan::shared::detail {
using StructuralId = core::Uuid;
using StructuralSet = std::set<StructuralId>;

struct StructuralIntent {
    StructuralId publisher;
    StructuralId attempt;
    base::Bytes header;
    StructuralSet dependencies;
    // Set for a birth. A merge creates no handle.
    std::optional<StructuralId> child{};

    static StructuralIntent from(StructuralId publisher, StructuralId attempt,
                                 const core::Record &record) {
        StructuralSet dependencies;
        std::optional<StructuralId> child;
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
            child = core::RecordFields::uuid(wire.child->handle);
        } else if (wire.kind == core::RecordKind::Merge &&
                   core::RecordFields::uuid(wire.merge->destination) == publisher) {
            capture(wire.merge->source_version, core::RecordFields::uuid(wire.merge->source));
            capture(wire.merge->destination_version, publisher);
        } else {
            throw base::Damaged(base::Damage::inconsistent);
        }
        const auto bytes = record.encoded();
        return {publisher, attempt, {bytes.begin(), bytes.end()}, std::move(dependencies),
                child};
    }

    friend bool operator==(const StructuralIntent &, const StructuralIntent &) = default;
};

enum class IntentState : std::uint8_t { pending = 1, committed = 2, aborted = 3 };
enum class IntentPoint { registered, prepared, protected_commit, resolved };

// Causal frontier of each publication that a surviving merge still names.
using DeletedObservations = std::map<core::ChangeNumber, engine::capture::Frontier>;

struct HandleDeletion {
    StructuralId operation;
    std::vector<core::ParentLink> links;
    // Main keeps this in place of the deleted journal.
    DeletedObservations observations;
};

class StructuralIndex {
    struct Entry {
        StructuralIntent intent;
        IntentState state;
    };
    std::map<StructuralId, Entry> entries_;
    // Attempts grouped by the units that they still depend on or publish from.
    // Deleting a unit drops its own birth and everything that it published.
    std::map<StructuralId, StructuralSet> users_;
    std::map<StructuralId, StructuralSet> published_;
    std::map<StructuralId, StructuralId> births_;

    static constexpr std::uint8_t deletion_tag = 4;
    std::map<StructuralId, HandleDeletion> deletions_;
    StructuralSet operations_;

    static StructuralId read_id(base::ByteView &input) {
        StructuralId::Bytes bytes{};
        if (input.size() < bytes.size()) {
            throw base::Damaged(base::Damage::missing);
        }
        std::copy_n(input.begin(), bytes.size(), bytes.begin());
        input = input.subspan(bytes.size());
        return StructuralId::from_bytes(bytes);
    }

    static void append_word(base::Bytes &output, std::uint64_t value) {
        for (unsigned i = 0; i < 8; ++i) {
            output.push_back(static_cast<std::uint8_t>(value >> (8 * i)));
        }
    }

    static std::uint64_t read_word(base::ByteView &input) {
        if (input.size() < 8) {
            throw base::Damaged(base::Damage::missing);
        }
        std::uint64_t result = 0;
        for (unsigned i = 0; i < 8; ++i) {
            result |= static_cast<std::uint64_t>(input[i]) << (8 * i);
        }
        input = input.subspan(8);
        return result;
    }

    void forget(StructuralId attempt) {
        for (const auto unit : entries_.at(attempt).intent.dependencies) {
            if (const auto found = users_.find(unit); found != users_.end()) {
                found->second.erase(attempt);
                if (found->second.empty()) {
                    users_.erase(found);
                }
            }
        }
    }

    static std::vector<core::ParentLink> links_of(const StructuralIntent &birth) {
        const auto record = core::Record::decode(birth.header);
        std::vector<core::ParentLink> result;
        for (const auto &link : record.wire().child->links) {
            result.push_back({core::RecordFields::uuid(link.parent),
                              link.mode == 0 ? core::HandleMode::overlay : core::HandleMode::cow,
                              core::RecordFields::version(link.capture)});
        }
        return result;
    }

    void apply_deletion(StructuralId unit, StructuralId operation, base::ByteView input) {
        const auto birth = births_.find(unit);
        if (birth == births_.end() || operation.is_nil() || deletions_.contains(unit) ||
            blocks(unit) || !operations_.insert(operation).second) {
            throw base::Damaged(base::Damage::inconsistent);
        }
        HandleDeletion result{operation, links_of(entries_.at(birth->second).intent), {}};
        const auto named = named_changes(unit);
        if (read_word(input) != named.size()) {
            throw base::Damaged(base::Damage::inconsistent);
        }
        for (const auto expected : named) {
            const auto change = core::ChangeNumberCodec::from_external(read_word(input));
            if (change != expected) {
                throw base::Damaged(base::Damage::inconsistent);
            }
            auto &frontier = result.observations[change];
            for (auto left = read_word(input); left != 0; --left) {
                const auto id = read_id(input);
                if (!frontier.emplace(id, core::ChangeNumberCodec::from_external(read_word(input)))
                         .second) {
                    throw base::Damaged(base::Damage::inconsistent);
                }
            }
        }
        if (!input.empty()) {
            throw base::Damaged(base::Damage::inconsistent);
        }
        forget(birth->second);
        if (const auto own = published_.find(unit); own != published_.end()) {
            for (const auto attempt : own->second) {
                forget(attempt);
            }
        }
        deletions_.emplace(unit, std::move(result));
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

    // Tag 4 permanently fences a child and makes its files garbage. It
    // carries the evidence that later replays of surviving merges need.
    static base::Bytes deletion(StructuralId unit, StructuralId operation,
                                const DeletedObservations &observations) {
        base::Bytes result{deletion_tag};
        base::append(result, unit.bytes());
        base::append(result, operation.bytes());
        append_word(result, observations.size());
        for (const auto &[change, frontier] : observations) {
            append_word(result, core::ChangeNumberCodec::to_external(change));
            append_word(result, frontier.size());
            for (const auto &[id, latest] : frontier) {
                base::append(result, id.bytes());
                append_word(result, core::ChangeNumberCodec::to_external(latest));
            }
        }
        return result;
    }

    const std::map<StructuralId, HandleDeletion> &deletions() const noexcept {
        return deletions_;
    }

    const HandleDeletion *deletion_of(StructuralId unit) const {
        const auto found = deletions_.find(unit);
        return found == deletions_.end() ? nullptr : &found->second;
    }

    bool deleted(StructuralId unit) const {
        return deletions_.contains(unit);
    }

    std::optional<StructuralIntent> birth(StructuralId unit) const {
        const auto found = births_.find(unit);
        return found == births_.end() ? std::nullopt
                                      : std::optional(entries_.at(found->second).intent);
    }

    // Changes of this unit that merges into surviving units still name.
    std::set<core::ChangeNumber> named_changes(StructuralId unit) const {
        std::set<core::ChangeNumber> result;
        const auto found = users_.find(unit);
        if (found == users_.end()) {
            return result;
        }
        for (const auto attempt : found->second) {
            const auto &intent = entries_.at(attempt).intent;
            if (intent.publisher == unit || intent.child) {
                continue;
            }
            const auto record = core::Record::decode(intent.header);
            const auto source = core::RecordFields::version(record.wire().merge->source_version);
            for (std::size_t i = 0; i < source.graph().nodes.size(); ++i) {
                if (const auto point = source.layer(i); point.handle == unit) {
                    result.insert(point.change);
                }
            }
        }
        return result;
    }

    // Undeleted handles whose captured ancestry contains this unit.
    StructuralSet dependents(StructuralId unit) const {
        StructuralSet result;
        if (const auto found = users_.find(unit); found != users_.end()) {
            for (const auto attempt : found->second) {
                if (const auto &child = entries_.at(attempt).intent.child) {
                    result.insert(*child);
                }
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
        if (static_cast<unsigned>(state) == deletion_tag) {
            apply_deletion(publisher, attempt, bytes);
            return;
        }
        const auto header = core::Record::decode(bytes);
        auto intent = StructuralIntent::from(publisher, attempt, header);
        if ((intent.child && deletions_.contains(*intent.child)) ||
            std::ranges::any_of(intent.dependencies,
                                [&](auto id) { return deletions_.contains(id); })) {
            throw base::Damaged(base::Damage::inconsistent);
        }
        if (state == IntentState::pending) {
            const auto [position, added] =
                entries_.emplace(attempt, Entry{std::move(intent), state});
            if (added) {
                for (const auto unit : position->second.intent.dependencies) {
                    users_[unit].insert(attempt);
                }
                published_[publisher].insert(attempt);
                return;
            }
        } else if (state == IntentState::committed || state == IntentState::aborted) {
            const auto found = entries_.find(attempt);
            if (found != entries_.end() && found->second.state == IntentState::pending &&
                found->second.intent == intent) {
                if (state == IntentState::aborted) {
                    forget(attempt);
                    published_.at(publisher).erase(attempt);
                } else if (intent.child && !births_.emplace(*intent.child, attempt).second) {
                    throw base::Damaged(base::Damage::inconsistent);
                }
                found->second.state = state;
                return;
            }
        }
        throw base::Damaged(base::Damage::inconsistent);
    }

    void verify_publications(const StructuralSet &published) const {
        for (const auto &[attempt, entry] : entries_) {
            // Main retains the decision after a deleted publisher's journal.
            if (deletions_.contains(entry.intent.publisher)) {
                continue;
            }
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

    // A live child or an unresolved operation needs the unit's own files.
    // A resolved merge copied its effects and needs only the evidence above.
    bool blocks(StructuralId unit) const {
        const auto found = users_.find(unit);
        return found != users_.end() && std::ranges::any_of(found->second, [&](auto attempt) {
            const auto &entry = entries_.at(attempt);
            return entry.state == IntentState::pending || entry.intent.child.has_value();
        });
    }

    void require_control(base::ByteView bytes) const {
        if (bytes.empty()) {
            throw base::Damaged(base::Damage::missing);
        }
        const auto whole = bytes;
        const auto phase = static_cast<IntentState>(bytes.front());
        bytes = bytes.subspan(1);
        const auto publisher = read_id(bytes);
        const auto attempt = read_id(bytes);
        if (static_cast<unsigned>(phase) == deletion_tag) {
            const auto found = deletions_.find(publisher);
            if (found == deletions_.end() ||
                !std::ranges::equal(whole, deletion(publisher, found->second.operation,
                                                    found->second.observations))) {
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
