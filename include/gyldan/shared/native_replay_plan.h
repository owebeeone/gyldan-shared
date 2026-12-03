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
    core::HandleMode mode;
    core::Version birth;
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
        journal::TransactionId transaction;
    };

    struct Progress {
        core::ChangeNumber latest;
        bool closed = false;
    };
    enum class State { fresh, validating, validated, failed };
    UnitId root_;
    std::vector<UnitId> requested_;
    Lookup lookup_;
    Dependencies dependencies_;
    std::map<UnitId, NativeReplaySeed> seeds_;
    std::function<std::optional<engine::UnitDefinition>(UnitId)> adopted_;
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

    bool checkpoint_adoption(UnitId unit, std::optional<UnitId> expected_parent = {}) {
        if (unit == root_ || !adopted_) {
            return false;
        }
        auto found = checkpoint_adoptions_.find(unit);
        if (found != checkpoint_adoptions_.end()) {
            if (expected_parent && found->second.parent != expected_parent->uuid()) {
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
        if (definition->id != unit.uuid() || !definition->parent ||
            *definition->parent == unit.uuid() ||
            (expected_parent && *definition->parent != expected_parent->uuid()) ||
            (definition->mode != core::HandleMode::overlay &&
             definition->mode != core::HandleMode::cow) ||
            definition->creation_version.empty() ||
            definition->creation_version.front().handle != *definition->parent ||
            definition->creation_version.back().handle != root_.uuid() ||
            std::ranges::any_of(definition->creation_version,
                                [&](const auto point) { return point.handle == unit.uuid(); })) {
            throw DatabaseRefused(Refusal::lineage_mismatch, unit);
        }
        static_cast<void>(core::Version(definition->creation_version));
        const auto birth = definition->creation_version;
        checkpoint_adoptions_.emplace(unit, std::move(*definition));
        std::set<UnitId> walked;
        auto current = unit;
        for (;;) {
            if (!walked.insert(current).second) {
                throw DatabaseRefused(Refusal::lineage_cycle, unit);
            }
            const auto known = checkpoint_adoptions_.find(current);
            if (known == checkpoint_adoptions_.end()) {
                break;
            }
            current = UnitId::from_uuid(*known->second.parent);
        }
        for (const auto point : birth) {
            const auto dependency = UnitId::from_uuid(point.handle);
            if (point.change != core::ChangeNumber::before_first()) {
                require_change(dependency, point.change);
            } else {
                static_cast<void>(checkpoint_adoption(dependency));
            }
        }
        return true;
    }

    bool matches_checkpoint_adoption(const Header &header) const {
        const auto found = checkpoint_adoptions_.find(UnitId::from_uuid(header.handle));
        return found != checkpoint_adoptions_.end() && header.kind == engine::ReplayKind::child &&
               found->second.parent == header.journal_handle &&
               header.child_mode == found->second.mode && header.base &&
               header.base->layers() == found->second.creation_version;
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
            (unit == root_ ? !common.parents.empty() : common.parents.size() != 1)) {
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
                         input.limits, input.pending_limits);
        auto entry = std::make_unique<Entry>(std::move(input.journal), std::move(captured));
        if (seed != seeds_.end()) {
            entry->seed = seed->second;
        }
        auto *result = entry.get();
        entries_.emplace(unit, std::move(entry));
        opening_.insert(unit);
        for (const auto parent : result->file.header.parents) {
            const bool proved = checkpoint_adoption(unit, parent);
            auto &ancestor = ensure(parent);
            if (!proved && ancestor.required_births.insert(unit).second &&
                ancestor.cut == NativeReplayCut::required_prefix) {
                ancestor.parsed = false;
            }
        }
        opening_.erase(unit);
        return *result;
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
        if (seeds_.empty() || seeds_.contains(root_)) {
            require_full(root_);
        }
        for (const auto requested : requested_) {
            require_full(requested);
        }
        for (const auto &[unit, seed] : seeds_) {
            require_full(unit);
            for (const auto point : seed.base.layers()) {
                if (point.handle == unit.uuid()) {
                    continue;
                }
                if (point.change != core::ChangeNumber::before_first()) {
                    require_change(UnitId::from_uuid(point.handle), point.change);
                } else {
                    static_cast<void>(checkpoint_adoption(UnitId::from_uuid(point.handle)));
                }
            }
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
                            child, Adoption{parent,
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
                        births_seen.insert(child);
                    }
                    for (const auto coordinate : std::invoke(dependencies_, header)) {
                        const auto dependency = UnitId::from_uuid(coordinate.handle);
                        // A child's zero state is established by its parent's
                        // committed creation, not by reading an empty child file.
                        if (dependency != entry.file.header.unit &&
                            coordinate.change != core::ChangeNumber::before_first()) {
                            require_change(dependency, coordinate.change);
                        } else if (dependency != entry.file.header.unit) {
                            static_cast<void>(checkpoint_adoption(dependency));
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
                if (checkpoint_adoptions_.at(unit).parent !=
                    entry->file.header.parents.front().uuid()) {
                    throw DatabaseRefused(Refusal::lineage_mismatch, unit, entry->file.header.file);
                }
                continue;
            }
            const auto adoption = adoptions_.find(unit);
            if (adoption == adoptions_.end() ||
                adoption->second.parent != entry->file.header.parents.front()) {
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
                            header.handle != unit.uuid() || !header.base || !header.child_mode) {
                            throw DatabaseRefused(Refusal::lineage_mismatch, unit);
                        }
                        entry->child = NativeChildProof{
                            unit,         adoption->second.parent,      *header.child_mode,
                            *header.base, adoption->second.transaction, change.before};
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

    struct NextFound {
        Plan plan;
        journal::JournalPosition end;
    };

    struct PrefixComplete {};

    void load_next(Entry &entry) {
        entry.next.reset();
        entry.next_end.reset();
        if (entry.consumed >= entry.prefix_count) {
            return;
        }
        std::size_t index = 0;
        try {
            const auto ended = scan(
                entry, [&](const NativeChangeRecords &change, const journal::JournalPosition &end) {
                    if (index++ == entry.consumed) {
                        throw NextFound{engine::validate_change(change), end};
                    }
                });
            require_readable(ended);
        } catch (NextFound &found) {
            entry.next = std::move(found.plan);
            entry.next_end = std::move(found.end);
        }
        if (entry.next && entry.consumed != 0) {
            const auto identity = entry.next->recorded_change().transaction;
            index = 0;
            try {
                const auto ended =
                    scan(entry, [&](const NativeChangeRecords &change, const auto &) {
                        if (index++ == entry.consumed) {
                            throw PrefixComplete{};
                        }
                        if (change.transaction == identity) {
                            throw DatabaseRefused(Refusal::journal_invalid, entry.file.header.unit);
                        }
                    });
                require_readable(ended);
            } catch (const PrefixComplete &) {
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
        for (const auto point : std::invoke(dependencies_, header)) {
            const auto found = progress.find(point.handle);
            if (found == progress.end() || point.change > found->second.latest) {
                return false;
            }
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
                if (std::ranges::all_of(definition.creation_version, [&](const auto point) {
                        const auto found = progress.find(point.handle);
                        return found != progress.end() && point.change <= found->second.latest;
                    })) {
                    progress.emplace(unit.uuid(), Progress{core::ChangeNumber::before_first()});
                    added = true;
                }
            }
        } while (added);
    }

    template <class Visit> void schedule(Visit &&visit) {
        for (auto &[unit, entry] : entries_) {
            static_cast<void>(unit);
            entry->consumed = 0;
            load_next(*entry);
        }
        std::map<core::Uuid, Progress> progress;
        for (const auto &[unit, seed] : seeds_) {
            if (!seed.initial_root) {
                progress.emplace(unit.uuid(), Progress{seed.base.layers().front().change});
            }
        }
        for (;;) {
            admit_checkpoint_children(progress);
            Entry *selected = nullptr;
            bool remaining = false;
            for (auto &[unit, entry] : entries_) {
                static_cast<void>(unit);
                if (!entry->next) {
                    continue;
                }
                remaining = true;
                if (eligible(entry->next->header(), progress)) {
                    selected = entry.get();
                    break;
                }
            }
            if (!remaining) {
                return;
            }
            if (!selected) {
                throw RecoveryRefused(RecoveryFault::missing_dependencies);
            }
            const auto &header = selected->next->header();
            std::invoke(visit, selected->next->recorded_change(), *selected->next_end);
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
            load_next(*selected);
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
        adopted_ = std::move(seeds.adopted);
        for (auto &seed : seeds.units) {
            if (seed.base.layers().front().handle != seed.owner.uuid() ||
                seed.base.layers().back().handle != root_.uuid() ||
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
            schedule([](const auto &, const auto &) {});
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

    template <class Visit> void for_each(Visit &&visit) {
        require_validated();
        schedule(std::forward<Visit>(visit));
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
