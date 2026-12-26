// Read-only source-forest preflight and causal merge. Committed Child records
// or admitted checkpoint definitions grant adoption; unrelated children never
// require their journals merely because a parent adopted them.
#pragma once
#include <algorithm>
#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>
#include <gyldan/engine/capture/graph.h>
#include <gyldan/engine/unit_metadata.h>
#include <gyldan/shared/native_replay.h>
#include <gyldan/shared/recovery.h>

namespace gyldan::shared {
template <files::File File> struct NativeReplayInput {
    using file_type = File;
    catalog::KnownFile journal;
    File file;
    core::DecodeLimits limits{};
    journal::PendingLimits pending_limits{};
};

struct NativeChildProof {
    UnitId child;
    UnitId parent;
    std::vector<core::ParentLink> links;
    journal::TransactionId transaction;
    JournalPublication before;
};

// Supplied only after the caller admits the checkpoint's physical/root,
// publication and durable native boundary. This is authority for already
// represented model history, not an instruction to reconstruct that history.
struct NativeReplaySeed {
    UnitId owner;
    JournalPublication before;
    core::Version base;
    bool initial_root = false;
};

struct NativeReplaySeeds {
    std::vector<NativeReplaySeed> units;
    // A lazy lookup against that admitted checkpoint model. A definition is
    // distinct from a streamed Child proof: it invents no native attempt ID.
    std::function<std::optional<engine::UnitDefinition>(UnitId)> adopted;
    // An older revision of a seeded unit is witnessed by retained checkpoints.
    std::function<std::optional<core::Version>(UnitId, core::ChangeNumber)> checkpoint{};
    std::function<std::optional<engine::capture::Frontier>(UnitId, core::ChangeNumber)>
        observations{};
    std::shared_ptr<const detail::StructuralIndex> structural{};
    // Publications whose causal frontiers the caller will read after
    // validation. With no other request, only their own history is read.
    std::set<std::pair<UnitId, core::ChangeNumber>> observe{};
};
enum class NativeReplayCut { full_tail, required_prefix };

struct NativeReplayPrefix {
    JournalPublication before;
    journal::TransactionId own;
    journal::JournalPosition end;
    core::ChangeNumber change;
};

// Lookup(UnitId) -> NativeReplayInput<File> is backed by Catalog's read-only
// identity/ancestry validation at this opened location. Dependencies(header)
// delegates to Engine's public required_dependencies. No model is supplied or
// mutated here. One captured reader and at most one next owning plan per
// required source unit are retained; Journal owns its own outcome bookkeeping.
template <files::File File, class Lookup, class Dependencies> class NativeReplayPlan {
    using Stream = NativeReplayStream<File>;
    using Plan = engine::ValidatedChange<NativeReplayTraits>;
    using Header = typename Plan::header_type;

    struct Entry {
        catalog::KnownFile file;
        Stream stream;
        bool parsed = false;
        NativeReplayCut cut = NativeReplayCut::required_prefix;
        std::optional<core::ChangeNumber> required_change;
        std::set<UnitId> required_births;
        std::size_t prefix_count = 0;
        std::optional<NativeReplayPrefix> prefix;
        std::optional<journal::JournalEnded> ended;
        std::optional<NativeChildProof> child;
        std::optional<NativeReplaySeed> seed;
        std::size_t consumed = 0;
        std::optional<Plan> next;
        std::optional<journal::JournalPosition> next_end;

        Entry(catalog::KnownFile observed, Stream captured)
            : file(std::move(observed)), stream(std::move(captured)) {}
    };

    struct Adoption {
        UnitId parent;
        std::vector<core::ParentLink> links;
        journal::TransactionId transaction;
    };

    struct Progress {
        core::ChangeNumber latest;
        bool closed = false;
    };
    enum class State { fresh, validating, validated, failed };
    UnitId root_;
    std::shared_ptr<const detail::StructuralIndex> structural_;
    std::vector<UnitId> requested_;
    Lookup lookup_;
    Dependencies dependencies_;
    std::map<UnitId, NativeReplaySeed> seeds_;
    std::function<std::optional<engine::UnitDefinition>(UnitId)> adopted_;
    std::function<std::optional<core::Version>(UnitId, core::ChangeNumber)> checkpoint_;
    // Pin only numbered, non-root publications named by recorded graphs. Their
    // own observed overlay bounds must survive later advances of the same unit.
    using Coordinate = std::pair<UnitId, core::ChangeNumber>;
    std::map<Coordinate, std::optional<core::Version>> bounds_;
    using Frontier = engine::capture::Frontier;
    std::function<std::optional<Frontier>(UnitId, core::ChangeNumber)> checkpoint_frontier_;
    std::set<Coordinate> observation_pins_;
    std::set<Coordinate> requested_observations_;
    std::map<Coordinate, Frontier> observed_;
    bool needs_observations_ = false;
    std::map<UnitId, engine::UnitDefinition> checkpoint_adoptions_;
    std::optional<DatabaseId> database_;
    std::map<UnitId, std::unique_ptr<Entry>> entries_;
    std::map<UnitId, Adoption> adoptions_;
    std::set<UnitId> opening_;
    State state_ = State::fresh;

    static void require_readable(const journal::JournalEnded &ended) {
        if (ended.end == journal::JournalEnd::damaged) {
            throw journal::JournalDamaged(ended.found, ended.good_end);
        }
        // A classified torn, uncommitted suffix contributes no transaction.
        // The controller may prepare it only after dependency preflight; this
        // plan never repairs/truncates it or treats a partial frame as a commit.
    }

    void require_validated() const {
        if (state_ != State::validated) {
            throw std::logic_error("native replay plan has not completed validation");
        }
    }

    bool rooted(const core::Version &capture) const {
        const auto &nodes = capture.graph().nodes;
        for (std::size_t i = 0; i < nodes.size(); ++i) {
            if (nodes[i].links.empty() != (capture.layer(i).handle == root_.uuid())) {
                return false;
            }
        }
        return true;
    }

    static bool same_parents(const std::vector<core::ParentLink> &links,
                             const std::vector<UnitId> &parents) {
        return std::ranges::equal(links, parents, {}, &core::ParentLink::parent, &UnitId::uuid);
    }

    // Main's lifecycle index replaces the journal of a deleted handle.
    const detail::HandleDeletion *deletion(core::Uuid unit) const {
        return structural_ ? structural_->deletion_of(unit) : nullptr;
    }

    // Deletion requires that no live handle was ever born from the deleted
    // one's ancestry. Its birth still adds an ordinal to its first parent.
    bool deleted_birth(const Header &header) const {
        return header.kind == engine::ReplayKind::child && deletion(header.handle);
    }

    // Even a zero-change secondary occurrence needs the owner's committed
    // adoption. Its own journal can still be absent for adoption-only replay.
    void require_capture(const core::Version &capture, UnitId reading) {
        if (!rooted(capture)) {
            throw DatabaseRefused(Refusal::lineage_mismatch, reading);
        }
        const auto &nodes = capture.graph().nodes;
        for (std::size_t i = 0; i < nodes.size(); ++i) {
            const auto point = capture.layer(i);
            const auto unit = UnitId::from_uuid(point.handle);
            if (deletion(point.handle)) {
                continue;
            }
            if (unit != reading || i + 1 < nodes.size()) {
                observation_pins_.emplace(unit, point.change);
            }
            if (unit != root_ && point.change != core::ChangeNumber::before_first()) {
                bounds_.try_emplace({unit, point.change});
            }
            if (unit == reading) {
                continue;
            }
            if (point.change != core::ChangeNumber::before_first() || unit == root_) {
                require_change(unit, point.change);
            } else {
                const auto parent = static_cast<std::size_t>(nodes[i].links.front().target);
                const auto owner = UnitId::from_uuid(capture.layer(parent).handle);
                if (!checkpoint_adoption(unit, owner)) {
                    require_birth(unit, owner);
                }
            }
        }
    }

    template <class Visit> static void captures(const Header &header, Visit &&visit) {
        if (header.kind == engine::ReplayKind::child) {
            for (const auto &link : header.links) {
                visit(link.capture);
            }
        } else if (header.base) {
            visit(*header.base);
        }
        if (header.source) {
            visit(*header.source);
        }
    }

    bool checkpoint_adoption(UnitId unit, std::optional<UnitId> expected_parent = {}) {
        if (unit == root_ || !adopted_) {
            return false;
        }
        auto found = checkpoint_adoptions_.find(unit);
        if (found != checkpoint_adoptions_.end()) {
            if (expected_parent && found->second.links.front().parent != expected_parent->uuid()) {
                throw DatabaseRefused(Refusal::lineage_mismatch, unit);
            }
            return true;
        }
        auto definition = std::invoke(adopted_, unit);
        if (!definition) {
            return false;
        }
        if (const auto initial = seeds_.find(root_);
            initial != seeds_.end() && initial->second.initial_root) {
            throw DatabaseRefused(Refusal::lineage_mismatch, unit);
        }
        if (definition->id != unit.uuid() || definition->links.empty() ||
            (expected_parent && definition->links.front().parent != expected_parent->uuid())) {
            throw DatabaseRefused(Refusal::lineage_mismatch, unit);
        }
        if (structural_) {
            structural_->require_birth(unit.uuid(), definition->links);
        }
        std::set<core::Uuid> parents;
        for (const auto &link : definition->links) {
            if (!parents.insert(link.parent).second ||
                link.capture.layers().front().handle != link.parent ||
                (link.mode != core::HandleMode::overlay && link.mode != core::HandleMode::cow) ||
                std::ranges::any_of(link.capture.layers(), [&](const auto point) {
                    return point.handle == unit.uuid();
                })) {
                throw DatabaseRefused(Refusal::lineage_mismatch, unit);
            }
        }
        const auto &adopted =
            checkpoint_adoptions_.emplace(unit, std::move(*definition)).first->second;
        for (const auto &link : adopted.links) {
            require_capture(link.capture, unit);
        }
        return true;
    }

    bool matches_checkpoint_adoption(const Header &header) const {
        const auto found = checkpoint_adoptions_.find(UnitId::from_uuid(header.handle));
        return found != checkpoint_adoptions_.end() && header.kind == engine::ReplayKind::child &&
               found->second.links == header.links;
    }

    Entry &ensure(UnitId unit) {
        if (opening_.contains(unit)) {
            throw DatabaseRefused(Refusal::lineage_cycle, unit);
        }
        if (const auto found = entries_.find(unit); found != entries_.end()) {
            return *found->second;
        }
        auto input = std::invoke(lookup_, unit);
        const auto &common = input.journal.header;
        if (common.unit != unit || common.kind != catalog::FileKind::journal() ||
            common.role != (unit == root_ ? catalog::FileRole::root_journal
                                          : catalog::FileRole::unit_journal) ||
            (unit == root_ ? !common.parents.empty() : common.parents.empty())) {
            throw DatabaseRefused(Refusal::lineage_mismatch, unit, common.file);
        }
        if (auto birth = adoptions_.find(unit);
            birth != adoptions_.end() && !same_parents(birth->second.links, common.parents)) {
            throw DatabaseRefused(Refusal::lineage_mismatch, unit, common.file);
        }
        if (database_ && *database_ != common.database) {
            throw DatabaseRefused(Refusal::journal_mismatch, unit, common.file);
        }
        if (!database_) {
            database_ = common.database;
        }
        if (input.file.physical() != input.journal.physical) {
            throw DatabaseRefused(Refusal::files_replaced, unit, common.file);
        }
        if (input.journal.metadata.check != catalog::KindCheck::good) {
            throw DatabaseRefused(input.journal.metadata.check == catalog::KindCheck::unsupported
                                      ? Refusal::unsupported_format
                                      : Refusal::journal_damaged,
                                  unit, common.file);
        }
        const auto seed = seeds_.find(unit);
        auto captured =
            Stream::open(std::move(input.file), unit,
                         seed == seeds_.end() ? std::nullopt : std::optional(seed->second.before),
                         input.limits, input.pending_limits, structural_, unit == root_);
        auto entry = std::make_unique<Entry>(std::move(input.journal), std::move(captured));
        if (seed != seeds_.end()) {
            entry->seed = seed->second;
        }
        auto *result = entry.get();
        entries_.emplace(unit, std::move(entry));
        opening_.insert(unit);
        const auto &parents = result->file.header.parents;
        if (!parents.empty() && !checkpoint_adoption(unit, parents.front())) {
            require_birth(unit, parents.front());
        }
        opening_.erase(unit);
        return *result;
    }

    void require_birth(UnitId child, UnitId owner) {
        auto &ancestor = ensure(owner);
        if (ancestor.required_births.insert(child).second &&
            ancestor.cut == NativeReplayCut::required_prefix) {
            ancestor.parsed = false;
        }
    }

    void require_full(UnitId unit) {
        auto &entry = ensure(unit);
        if (entry.cut != NativeReplayCut::full_tail) {
            entry.cut = NativeReplayCut::full_tail;
            entry.parsed = false;
        }
    }

    void require_change(UnitId unit, core::ChangeNumber change) {
        auto &entry = ensure(unit);
        if (!entry.required_change || change > *entry.required_change) {
            entry.required_change = change;
            if (entry.cut == NativeReplayCut::required_prefix) {
                entry.parsed = false;
            }
        }
    }

    template <class Visit> journal::JournalEnded scan(Entry &entry, Visit &&visit) {
        return entry.cut == NativeReplayCut::full_tail
                   ? entry.stream.for_each(std::forward<Visit>(visit))
                   : entry.stream.for_each_prefix(std::forward<Visit>(visit));
    }

    struct RequiredPrefixReached {};

    void discover() {
        const bool only_observing =
            !requested_observations_.empty() && requested_.empty() && seeds_.empty();
        for (const auto &[unit, change] : requested_observations_) {
            needs_observations_ = true;
            observation_pins_.emplace(unit, change);
            if (change != core::ChangeNumber::before_first()) {
                require_change(unit, change);
            } else {
                static_cast<void>(ensure(unit));
            }
        }
        if (!only_observing && (seeds_.empty() || seeds_.contains(root_))) {
            require_full(root_);
        }
        for (const auto requested : requested_) {
            require_full(requested);
        }
        for (const auto &[unit, seed] : seeds_) {
            require_full(unit);
            require_capture(seed.base, unit);
        }
        for (;;) {
            const auto unparsed = std::ranges::find_if(
                entries_, [](const auto &item) { return !item.second->parsed; });
            if (unparsed == entries_.end()) {
                break;
            }
            auto &entry = *unparsed->second;
            entry.ended.reset();
            entry.prefix.reset();
            entry.prefix_count = 0;
            std::set<UnitId> births_seen;
            auto reached = entry.seed ? entry.seed->base.layers().front().change
                                      : core::ChangeNumber::before_first();
            try {
                entry.ended = scan(entry, [&](NativeChangeRecords change,
                                              const journal::JournalPosition &end) {
                    const auto plan = engine::validate_change(change);
                    const auto &header = plan.header();
                    ++entry.prefix_count;
                    reached = header.change.value_or(header.after_change);
                    entry.prefix = NativeReplayPrefix{
                        change.before, journal::TransactionId::from_uuid(change.transaction), end,
                        reached};
                    if (header.kind == engine::ReplayKind::child) {
                        const auto child = UnitId::from_uuid(header.handle);
                        const auto parent = UnitId::from_uuid(header.journal_handle);
                        const auto [position, added] = adoptions_.emplace(
                            child, Adoption{parent, header.links,
                                            journal::TransactionId::from_uuid(header.transaction)});
                        if (child == root_ || (!added && (position->second.parent != parent ||
                                                          position->second.transaction.uuid() !=
                                                              header.transaction))) {
                            throw DatabaseRefused(Refusal::lineage_mismatch, child);
                        }
                        if (checkpoint_adoptions_.contains(child) &&
                            !matches_checkpoint_adoption(header)) {
                            throw DatabaseRefused(Refusal::lineage_mismatch, child);
                        }
                        if (auto opened = entries_.find(child);
                            opened != entries_.end() &&
                            !same_parents(header.links, opened->second->file.header.parents)) {
                            throw DatabaseRefused(Refusal::lineage_mismatch, child);
                        }
                        births_seen.insert(child);
                    }
                    const bool gone = deleted_birth(header);
                    if (!gone) {
                        if (header.source && !header.legacy_no_source_evidence) {
                            needs_observations_ = true;
                            for (const auto point : header.source->layers()) {
                                observation_pins_.emplace(UnitId::from_uuid(point.handle),
                                                          point.change);
                            }
                        }
                        captures(header, [&](const auto &capture) {
                            require_capture(capture, entry.file.header.unit);
                        });
                        for (const auto coordinate : std::invoke(dependencies_, header)) {
                            const auto dependency = UnitId::from_uuid(coordinate.handle);
                            if (deletion(coordinate.handle)) {
                                continue;
                            }
                            // A child's zero state is established by its parent's
                            // committed creation, not by reading an empty child file.
                            if (dependency != entry.file.header.unit &&
                                coordinate.change != core::ChangeNumber::before_first()) {
                                require_change(dependency, coordinate.change);
                            } else if (dependency != entry.file.header.unit) {
                                static_cast<void>(checkpoint_adoption(dependency));
                            }
                        }
                    }
                    if (entry.cut == NativeReplayCut::required_prefix &&
                        (!entry.required_change || reached >= *entry.required_change) &&
                        std::ranges::all_of(entry.required_births, [&](UnitId child) {
                            return births_seen.contains(child);
                        })) {
                        throw RequiredPrefixReached{};
                    }
                });
                require_readable(*entry.ended);
                if (entry.cut == NativeReplayCut::required_prefix &&
                    ((entry.required_change && reached < *entry.required_change) ||
                     !std::ranges::all_of(entry.required_births, [&](UnitId child) {
                         return births_seen.contains(child);
                     }))) {
                    throw RecoveryRefused(RecoveryFault::missing_dependencies);
                }
            } catch (const RequiredPrefixReached &) {
            }
            entry.parsed = true;
        }
        for (auto &[unit, entry] : entries_) {
            if (unit == root_) {
                continue;
            }
            if (checkpoint_adoptions_.contains(unit)) {
                if (!same_parents(checkpoint_adoptions_.at(unit).links,
                                  entry->file.header.parents)) {
                    throw DatabaseRefused(Refusal::lineage_mismatch, unit, entry->file.header.file);
                }
                continue;
            }
            const auto adoption = adoptions_.find(unit);
            if (adoption == adoptions_.end() ||
                !same_parents(adoption->second.links, entry->file.header.parents)) {
                throw DatabaseRefused(Refusal::lineage_mismatch, unit, entry->file.header.file);
            }
            auto &parent = *entries_.at(adoption->second.parent);
            try {
                const auto ended =
                    scan(parent, [&](const NativeChangeRecords &change, const auto &) {
                        if (change.transaction != adoption->second.transaction.uuid()) {
                            return;
                        }
                        const auto plan = engine::validate_change(change);
                        const auto &header = plan.header();
                        if (header.kind != engine::ReplayKind::child ||
                            header.handle != unit.uuid() || header.links.empty()) {
                            throw DatabaseRefused(Refusal::lineage_mismatch, unit);
                        }
                        entry->child =
                            NativeChildProof{unit, adoption->second.parent, header.links,
                                             adoption->second.transaction, change.before};
                        throw RequiredPrefixReached{};
                    });
                require_readable(ended);
            } catch (const RequiredPrefixReached &) {
            }
            if (!entry->child) {
                throw DatabaseRefused(Refusal::lineage_mismatch, unit);
            }
        }
    }

    struct PrefixComplete {};

    // Journal exposes a push visitor. Continue the same scan while this unit
    // wins the causal selection. Keep only the first blocked plan for later.
    // The duplicate check is local to this scan, including its skipped prefix.
    template <class Consume> void load_run(Entry &entry, Consume &&consume) {
        entry.next.reset();
        entry.next_end.reset();
        if (entry.consumed == entry.prefix_count) {
            return;
        }
        std::set<core::Uuid> attempts;
        std::size_t index = 0;
        try {
            const auto ended = scan(
                entry, [&](const NativeChangeRecords &change, const journal::JournalPosition &end) {
                    if (!attempts.insert(change.transaction).second) {
                        throw DatabaseRefused(Refusal::journal_invalid, entry.file.header.unit);
                    }
                    if (index++ < entry.consumed) {
                        return;
                    }
                    entry.next = engine::validate_change(change);
                    entry.next_end = end;
                    if (!consume() || entry.consumed == entry.prefix_count) {
                        throw PrefixComplete{};
                    }
                });
            require_readable(ended);
            throw RecoveryRefused(RecoveryFault::missing_dependencies);
        } catch (const PrefixComplete &) {
            // Do not read beyond a historical dependency's required boundary.
        }
    }

    void capture_publication_bounds() {
        for (const auto &[id, entry] : entries_) {
            const auto first = bounds_.lower_bound({id, core::ChangeNumber::before_first()});
            if (first == bounds_.end() || first->first.first != id) {
                continue;
            }
            if (entry->seed) {
                const auto change = entry->seed->base.layers().front().change;
                for (auto it = first;
                     it != bounds_.end() && it->first.first == id && it->first.second <= change;
                     ++it) {
                    if (it->first.second == change) {
                        it->second = entry->seed->base;
                    } else if (checkpoint_) {
                        it->second = checkpoint_(id, it->first.second);
                    }
                }
            }
            if (entry->prefix_count == 0) {
                continue;
            }
            std::size_t seen = 0;
            try {
                const auto ended =
                    scan(*entry, [&](const NativeChangeRecords &change, const auto &) {
                        const auto plan = engine::validate_change(change);
                        const auto &header = plan.header();
                        if (header.change && header.base) {
                            const auto point = bounds_.find({id, *header.change});
                            if (point != bounds_.end()) {
                                point->second =
                                    engine::capture::at_change(*header.base, *header.change);
                            }
                        }
                        if (++seen == entry->prefix_count) {
                            throw RequiredPrefixReached{};
                        }
                    });
                require_readable(ended);
            } catch (const RequiredPrefixReached &) {
            }
        }
        for (const auto &[coordinate, bound] : bounds_) {
            if (!bound || bound->layers().front() !=
                              core::LayerChange{coordinate.first.uuid(), coordinate.second}) {
                throw RecoveryRefused(RecoveryFault::missing_dependencies);
            }
        }
    }

    void verify_topology(const core::Version &capture) const {
        const auto &nodes = capture.graph().nodes;
        for (std::size_t i = 0; i < nodes.size(); ++i) {
            const auto unit = UnitId::from_uuid(capture.layer(i).handle);
            if (unit == root_) {
                if (!nodes[i].links.empty()) {
                    throw DatabaseRefused(Refusal::lineage_mismatch, unit);
                }
                continue;
            }
            const auto *gone = deletion(unit.uuid());
            const auto adopted = adoptions_.find(unit);
            const auto checkpoint = checkpoint_adoptions_.find(unit);
            if (!gone && adopted == adoptions_.end() && checkpoint == checkpoint_adoptions_.end()) {
                throw RecoveryRefused(RecoveryFault::missing_dependencies);
            }
            const auto &links =
                gone                          ? gone->links
                : adopted != adoptions_.end() ? adopted->second.links : checkpoint->second.links;
            const auto coordinate = capture.layer(i);
            if (!gone && coordinate.change != core::ChangeNumber::before_first()) {
                const auto &lower = bounds_.at({unit, coordinate.change});
                if (!engine::capture::at_least(capture.subview(i), *lower)) {
                    throw DatabaseRefused(Refusal::lineage_mismatch, unit);
                }
            }
            if (links.size() != nodes[i].links.size()) {
                throw DatabaseRefused(Refusal::lineage_mismatch, unit);
            }
            for (std::size_t j = 0; j < links.size(); ++j) {
                const auto edge = nodes[i].links[j];
                const auto target = static_cast<std::size_t>(edge.target);
                const auto parent = capture.layer(target);
                if (parent.handle != links[j].parent ||
                    edge.mode != static_cast<long long>(links[j].mode) ||
                    (links[j].mode == core::HandleMode::cow
                         ? capture.subview(target) != links[j].capture
                         : !engine::capture::at_least(capture.subview(target), links[j].capture))) {
                    throw DatabaseRefused(Refusal::lineage_mismatch, unit);
                }
            }
        }
    }

    bool eligible(const Header &header, const std::map<core::Uuid, Progress> &progress) const {
        const auto existing = progress.find(header.handle);
        if (header.kind == engine::ReplayKind::root) {
            if (header.handle != root_.uuid() || existing != progress.end()) {
                throw DatabaseRefused(Refusal::journal_mismatch, root_);
            }
        } else {
            const auto owner = progress.find(header.journal_handle);
            if (owner == progress.end()) {
                return false;
            }
            if (owner->second.closed || owner->second.latest != header.after_change) {
                throw DatabaseRefused(Refusal::journal_mismatch,
                                      UnitId::from_uuid(header.journal_handle));
            }
            if (header.kind == engine::ReplayKind::child && existing != progress.end() &&
                !matches_checkpoint_adoption(header)) {
                throw DatabaseRefused(Refusal::lineage_mismatch, UnitId::from_uuid(header.handle));
            }
        }
        if (header.kind == engine::ReplayKind::merge) {
            const auto &source = *header.source;
            const auto &links = source.graph().nodes.back().links;
            if (std::ranges::none_of(links, [&](const auto &edge) {
                    return source.layer(static_cast<std::size_t>(edge.target)).handle ==
                           header.journal_handle;
                })) {
                throw DatabaseRefused(Refusal::lineage_mismatch,
                                      UnitId::from_uuid(header.journal_handle));
            }
        }
        if (deleted_birth(header)) {
            return true;
        }
        const auto available = [&](const auto point) {
            if (deletion(point.handle)) {
                return true;
            }
            const auto found = progress.find(point.handle);
            return found != progress.end() && point.change <= found->second.latest;
        };
        if (!std::ranges::all_of(std::invoke(dependencies_, header), available)) {
            return false;
        }
        bool ready = true;
        captures(header, [&](const auto &capture) {
            ready = ready && std::ranges::all_of(capture.layers(), available);
            verify_topology(capture);
        });
        if (!ready) {
            return false;
        }
        return true;
    }

    void admit_checkpoint_children(std::map<core::Uuid, Progress> &progress) const {
        bool added;
        do {
            added = false;
            for (const auto &[unit, definition] : checkpoint_adoptions_) {
                if (progress.contains(unit.uuid())) {
                    continue;
                }
                if (std::ranges::all_of(definition.links, [&](const auto &link) {
                        return std::ranges::all_of(link.capture.layers(), [&](const auto point) {
                            const auto found = progress.find(point.handle);
                            return found != progress.end() && point.change <= found->second.latest;
                        });
                    })) {
                    progress.emplace(unit.uuid(), Progress{core::ChangeNumber::before_first()});
                    added = true;
                }
            }
        } while (added);
    }

    using Latest = std::map<UnitId, std::pair<core::ChangeNumber, Frontier>>;

    Frontier layer_observations(const Coordinate &point, const Latest &latest) const {
        if (const auto prior = observed_.find(point); prior != observed_.end()) {
            return prior->second;
        }
        const auto &[unit, revision] = point;
        if (const auto *gone = deletion(unit.uuid())) {
            const auto found = gone->observations.find(revision);
            if (found == gone->observations.end()) {
                throw RecoveryRefused(RecoveryFault::missing_dependencies);
            }
            return found->second;
        }
        if (const auto found = latest.find(unit);
            found != latest.end() && found->second.first == revision) {
            return found->second.second;
        }
        if (checkpoint_frontier_) {
            if (auto stored = checkpoint_frontier_(unit, revision)) {
                return *stored;
            }
        }
        if (revision == core::ChangeNumber::before_first()) {
            if (unit == root_) {
                return {};
            }
            if (const auto adopted = checkpoint_adoptions_.find(unit);
                adopted != checkpoint_adoptions_.end()) {
                Frontier result;
                for (const auto &link : adopted->second.links) {
                    include_observations(result, link.capture, latest);
                }
                return result;
            }
        }
        throw RecoveryRefused(RecoveryFault::missing_dependencies);
    }

    void include_observations(Frontier &result, const core::Version &capture,
                              const Latest &latest) const {
        for (const auto point : capture.layers()) {
            engine::capture::observe(result, point);
            engine::capture::observe(
                result,
                layer_observations({UnitId::from_uuid(point.handle), point.change}, latest));
        }
    }

    void publication_observations(const Header &header, Latest &latest) {
        if (!needs_observations_ || header.kind == engine::ReplayKind::close ||
            deleted_birth(header)) {
            return;
        }
        const auto unit = UnitId::from_uuid(header.handle);
        Frontier result;
        if (header.kind == engine::ReplayKind::child) {
            for (const auto &link : header.links) {
                include_observations(result, link.capture, latest);
            }
        } else if (header.base) {
            include_observations(result, *header.base, latest);
        }
        if (header.source && !header.legacy_no_source_evidence) {
            include_observations(result, *header.source, latest);
        }
        const auto revision = header.change.value_or(core::ChangeNumber::before_first());
        if (observation_pins_.contains({unit, revision})) {
            observed_.emplace(Coordinate{unit, revision}, result);
        }
        latest.insert_or_assign(unit, std::pair{revision, std::move(result)});
    }

    template <class Visit> void schedule(Visit &&visit) {
        for (auto &[unit, entry] : entries_) {
            static_cast<void>(unit);
            entry->consumed = 0;
            load_run(*entry, [] { return false; });
        }
        std::map<core::Uuid, Progress> progress;
        for (const auto &[unit, seed] : seeds_) {
            if (!seed.initial_root) {
                progress.emplace(unit.uuid(), Progress{seed.base.layers().front().change});
            }
        }
        const auto select = [&]() -> Entry * {
            admit_checkpoint_children(progress);
            bool remaining = false;
            for (auto &[unit, entry] : entries_) {
                static_cast<void>(unit);
                if (entry->next) {
                    remaining = true;
                    if (eligible(entry->next->header(), progress)) {
                        return entry.get();
                    }
                }
            }
            if (remaining) {
                throw RecoveryRefused(RecoveryFault::missing_dependencies);
            }
            return nullptr;
        };
        const auto deliver = [&](Entry *selected) {
            const auto &header = selected->next->header();
            std::invoke(visit, header, selected->next->recorded_change(), *selected->next_end);
            if (header.kind == engine::ReplayKind::root ||
                header.kind == engine::ReplayKind::child) {
                progress.emplace(header.handle, Progress{core::ChangeNumber::before_first()});
            } else {
                auto &current = progress.at(header.handle);
                if (header.change) {
                    current.latest = *header.change;
                }
                if (header.kind == engine::ReplayKind::close) {
                    current.closed = true;
                }
            }
            ++selected->consumed;
            selected->next.reset();
            selected->next_end.reset();
        };
        while (auto *selected = select()) {
            deliver(selected);
            load_run(*selected, [&] {
                // An earlier unit may have become eligible after the last
                // delivery. Never batch across a change in deterministic order.
                if (select() != selected) {
                    return false;
                }
                deliver(selected);
                return true;
            });
        }
    }

  public:
    NativeReplayPlan(UnitId root, std::span<const UnitId> requested, Lookup lookup,
                     Dependencies dependencies)
        : root_(root), requested_(requested.begin(), requested.end()), lookup_(std::move(lookup)),
          dependencies_(std::move(dependencies)) {}

    NativeReplayPlan(UnitId root, std::span<const UnitId> requested, Lookup lookup,
                     Dependencies dependencies, NativeReplaySeeds seeds)
        : NativeReplayPlan(root, requested, std::move(lookup), std::move(dependencies)) {
        if (seeds.units.empty() && seeds.adopted) {
            throw DatabaseRefused(Refusal::lineage_mismatch, root);
        }
        structural_ = std::move(seeds.structural);
        adopted_ = std::move(seeds.adopted);
        checkpoint_ = std::move(seeds.checkpoint);
        checkpoint_frontier_ = std::move(seeds.observations);
        requested_observations_ = std::move(seeds.observe);
        for (auto &seed : seeds.units) {
            if (seed.base.layers().front().handle != seed.owner.uuid() || !rooted(seed.base) ||
                (seed.initial_root &&
                 (seed.owner != root_ || seed.base.layers().size() != 1 || seed.before.previous ||
                  seed.base.layers().front().change != core::ChangeNumber::before_first())) ||
                !seeds_.emplace(seed.owner, std::move(seed)).second) {
                throw DatabaseRefused(Refusal::lineage_mismatch, seed.owner);
            }
        }
        if (const auto initial = seeds_.find(root_);
            initial != seeds_.end() && initial->second.initial_root && seeds_.size() != 1) {
            throw DatabaseRefused(Refusal::lineage_mismatch, root_);
        }
    }

    NativeReplayPlan(UnitId root, Lookup lookup, Dependencies dependencies)
        : NativeReplayPlan(root, std::span<const UnitId>{}, std::move(lookup),
                           std::move(dependencies)) {}

    NativeReplayPlan(UnitId root, Lookup lookup, Dependencies dependencies, NativeReplaySeeds seeds)
        : NativeReplayPlan(root, std::span<const UnitId>{}, std::move(lookup),
                           std::move(dependencies), std::move(seeds)) {}

    void validate() {
        if (state_ == State::validated) {
            return;
        }
        if (state_ != State::fresh) {
            throw std::logic_error("failed native replay input must be captured again");
        }
        state_ = State::validating;
        try {
            discover();
            capture_publication_bounds();
            for (const auto &[unit, seed] : seeds_) {
                verify_topology(seed.base);
            }
            for (const auto &[unit, definition] : checkpoint_adoptions_) {
                for (const auto &link : definition.links) {
                    verify_topology(link.capture);
                }
            }
            Latest latest;
            schedule([&](const Header &header, const auto &, const auto &) {
                publication_observations(header, latest);
            });
            state_ = State::validated;
        } catch (...) {
            state_ = State::failed;
            throw;
        }
    }

    std::vector<UnitId> units() const {
        require_validated();
        std::vector<UnitId> result;
        result.reserve(entries_.size());
        for (const auto &[unit, entry] : entries_) {
            static_cast<void>(entry);
            result.push_back(unit);
        }
        return result;
    }

    DatabaseId database() const {
        require_validated();
        return *database_;
    }

    const catalog::KnownFile &known_file(UnitId unit) const {
        require_validated();
        return entries_.at(unit)->file;
    }

    NativeReplayCut cut(UnitId unit) const {
        require_validated();
        return entries_.at(unit)->cut;
    }

    const std::optional<NativeReplayPrefix> &prefix(UnitId unit) const {
        require_validated();
        return entries_.at(unit)->prefix;
    }

    const journal::JournalEnded &journal_end(UnitId unit) const {
        require_validated();
        const auto &ended = entries_.at(unit)->ended;
        if (!ended) {
            throw std::logic_error("historical replay input was bounded before its journal end");
        }
        return *ended;
    }

    const std::optional<NativeChildProof> &child_proof(UnitId unit) const {
        require_validated();
        return entries_.at(unit)->child;
    }

    std::optional<engine::UnitDefinition> checkpoint_definition(UnitId unit) const {
        require_validated();
        const auto found = checkpoint_adoptions_.find(unit);
        return found == checkpoint_adoptions_.end() ? std::nullopt : std::optional(found->second);
    }

    Frontier replay_frontier(const core::Version &capture) const {
        require_validated();
        Frontier result;
        include_observations(result, capture, {});
        return result;
    }

    Frontier observations(UnitId unit, core::ChangeNumber change) const {
        require_validated();
        return layer_observations({unit, change}, {});
    }

    template <class Visit> void for_each(Visit &&visit) {
        require_validated();
        schedule([&](const Header &, const auto &change, const auto &end) {
            std::invoke(visit, change, end);
        });
    }
};
template <class Lookup, class Dependencies>
NativeReplayPlan(UnitId, Lookup, Dependencies) -> NativeReplayPlan<
    typename std::remove_cvref_t<std::invoke_result_t<Lookup &, UnitId>>::file_type, Lookup,
    Dependencies>;
template <class Lookup, class Dependencies>
NativeReplayPlan(UnitId, std::span<const UnitId>, Lookup, Dependencies) -> NativeReplayPlan<
    typename std::remove_cvref_t<std::invoke_result_t<Lookup &, UnitId>>::file_type, Lookup,
    Dependencies>;
template <class Lookup, class Dependencies>
NativeReplayPlan(UnitId, Lookup, Dependencies, NativeReplaySeeds) -> NativeReplayPlan<
    typename std::remove_cvref_t<std::invoke_result_t<Lookup &, UnitId>>::file_type, Lookup,
    Dependencies>;
template <class Lookup, class Dependencies>
NativeReplayPlan(UnitId, std::span<const UnitId>, Lookup, Dependencies, NativeReplaySeeds)
    -> NativeReplayPlan<
        typename std::remove_cvref_t<std::invoke_result_t<Lookup &, UnitId>>::file_type, Lookup,
        Dependencies>;
} // namespace gyldan::shared
