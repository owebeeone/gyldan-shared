#include <iostream>
#include <stdexcept>
#include <vector>
#include <gyldan/shared/working_set.h>

namespace {
namespace s = gyldan::shared;
namespace m = gyldan::mapped;
namespace b = gyldan::base;
namespace g = gyldan::generations;
namespace j = gyldan::journal;
using Observation = s::WorkingSetObservation<g::GenerationNumber, b::ByteOffset, j::TransactionId>;

void require(bool value, const char *message) {
    if (!value) {
        throw std::runtime_error(message);
    }
}

b::Uuid uuid(unsigned value) {
    b::Uuid::Bytes result{};
    result.back() = static_cast<std::uint8_t>(value);
    return b::Uuid::from_bytes(result);
}

auto database() {
    return s::DatabaseId::from_uuid(uuid(1));
}

auto unit() {
    return s::UnitId::from_uuid(uuid(1));
}

auto file(unsigned value) {
    return s::FileId::from_uuid(uuid(value));
}

Observation initial(unsigned value = 10) {
    return {database(),
            unit(),
            s::WorkingSetId::from_uuid(uuid(value)),
            file(value),
            s::WorkingRoot::valid,
            g::GenerationNumber::first(),
            {},
            s::WorkingPhase::active,
            m::Availability::ready,
            m::Trust::trusted,
            s::WorkingMembers::complete,
            s::WorkingActivation::initial,
            b::ByteOffset::at(5000),
            {},
            {}};
}

Observation candidate(const Observation &old, unsigned value = 20) {
    auto next = initial(value);
    next.incarnation = old.incarnation->next();
    next.predecessor = old.root;
    next.phase = s::WorkingPhase::prepared;
    next.availability = m::Availability::rebuilding;
    next.activation = s::WorkingActivation::unproven;
    next.head = b::ByteOffset::at(6000);
    next.final = s::WorkingFinal{*next.head, j::TransactionId::from_uuid(uuid(100))};
    return next;
}

void replace(Observation &old, const Observation &next) {
    old.phase = s::WorkingPhase::replaced;
    old.availability = m::Availability::rebuilding;
    old.successor = s::WorkingSuccessor{*next.root, *next.incarnation, *next.final};
}

auto choose(const std::vector<Observation> &values, s::Access access = s::Access::read_write) {
    return s::select_working_set(std::span<const Observation>(values), database(), unit(), access);
}

template <class Call> void refused(s::Refusal expected, Call &&call) {
    try {
        call();
    } catch (const s::DatabaseRefused &failure) {
        require(failure.reason() == expected, "wrong working-set refusal");
        return;
    }
    throw std::runtime_error("expected working-set refusal");
}

void interrupted_replacement_never_exposes_prepared_state() {
    auto old = initial();
    auto next = candidate(old);
    require(choose({old, next}).set == old.set, "orphan prepared candidate replaced current state");
    old.availability = m::Availability::rebuilding;
    auto decision = choose({next, old});
    require(decision.action == s::WorkingAction::rebuild && decision.set == old.set,
            "unavailable predecessor exposed partial replay");
    refused(s::Refusal::rebuilding,
            [&] { static_cast<void>(choose({old, next}, s::Access::read_only)); });
    const auto orphan = choose({next});
    require(orphan.action == s::WorkingAction::rebuild && !orphan.set,
            "prepared candidate with no durable predecessor became selectable");
    replace(old, next);
    decision = choose({next, old});
    require(decision.action == s::WorkingAction::resume_activation && decision.set == next.set,
            "exact durable replacement was not resumable");
    refused(s::Refusal::rebuilding,
            [&] { static_cast<void>(choose({next, old}, s::Access::read_only)); });
    auto unfinished = next;
    unfinished.final.reset();
    require(choose({old, unfinished}).action == s::WorkingAction::rebuild,
            "candidate without durable final proof resumed activation");
    auto missing = next;
    missing.members = s::WorkingMembers::missing;
    require(choose({old, missing}).action == s::WorkingAction::rebuild,
            "candidate with missing segments resumed activation");
    auto bad_head = next;
    bad_head.head = b::ByteOffset::at(6008);
    refused(s::Refusal::journal_mismatch, [&] { static_cast<void>(choose({old, bad_head})); });
    auto bad_intent = old;
    bad_intent.successor->final.replay = j::TransactionId::from_uuid(uuid(101));
    refused(s::Refusal::journal_mismatch, [&] { static_cast<void>(choose({bad_intent, next})); });
}

void active_evidence_survives_cleanup_and_later_commits() {
    auto old = initial();
    auto next = candidate(old);
    replace(old, next);
    next.phase = s::WorkingPhase::active;
    next.availability = m::Availability::ready;
    next.activation = s::WorkingActivation::validated_replacement;
    // Later commits advance the current head without rewriting activation
    // history. Matching the predecessor against this moving head is wrong.
    next.head = b::ByteOffset::at(9000);
    require(choose({old, next}).set == next.set, "active replacement was not selected");
    require(choose({next}).action == s::WorkingAction::use_current,
            "cleaned predecessor made a validated active replacement unusable");
    auto unknown_candidate = candidate(initial(70), 71);
    require(choose({next, unknown_candidate}).need == s::WorkingNeed::incomplete_activation,
            "active root masked a prepared candidate whose commit status was not provable");
    auto removed = old;
    removed.control = s::WorkingRoot::missing;
    removed.incarnation.reset();
    removed.head.reset();
    require(choose({removed, next}).action == s::WorkingAction::use_current,
            "known cleaned predecessor was treated as current control damage");
    auto unproven = next;
    unproven.activation = s::WorkingActivation::unproven;
    refused(s::Refusal::lineage_mismatch, [&] { static_cast<void>(choose({unproven})); });
    auto not_replaced = old;
    not_replaced.phase = s::WorkingPhase::active;
    not_replaced.successor.reset();
    refused(s::Refusal::lineage_mismatch, [&] { static_cast<void>(choose({not_replaced, next})); });
}

void ambiguity_cycles_and_exact_lineage() {
    auto old = initial();
    auto next = candidate(old);
    auto spare = candidate(old, 21);
    replace(old, next);
    require(choose({spare, old, next}).set == next.set,
            "uncommitted spare candidate displaced named successor");
    auto rival = initial(30);
    auto rival_next = candidate(rival, 31);
    replace(rival, rival_next);
    refused(s::Refusal::lineage_mismatch,
            [&] { static_cast<void>(choose({old, next, rival, rival_next})); });
    refused(s::Refusal::lineage_mismatch,
            [&] { static_cast<void>(choose({initial(), initial(30)})); });
    auto cycle_old = old;
    cycle_old.predecessor = next.root;
    refused(s::Refusal::lineage_cycle, [&] { static_cast<void>(choose({cycle_old, next})); });
    auto cycle_next = next;
    cycle_next.phase = s::WorkingPhase::replaced;
    cycle_next.successor =
        s::WorkingSuccessor{*old.root, old.incarnation->next().next(), *next.final};
    refused(s::Refusal::lineage_cycle, [&] { static_cast<void>(choose({old, cycle_next})); });
    auto wrong_parent = next;
    wrong_parent.predecessor = file(99);
    refused(s::Refusal::lineage_mismatch, [&] { static_cast<void>(choose({old, wrong_parent})); });
    auto wrong_number = next;
    wrong_number.incarnation = old.incarnation;
    refused(s::Refusal::lineage_mismatch, [&] { static_cast<void>(choose({old, wrong_number})); });
    auto duplicate = old;
    duplicate.set = s::WorkingSetId::from_uuid(uuid(80));
    refused(s::Refusal::duplicate_file, [&] { static_cast<void>(choose({old, duplicate})); });
    auto later = candidate(next, 22);
    next.phase = s::WorkingPhase::replaced;
    next.activation = s::WorkingActivation::validated_replacement;
    replace(next, later);
    require(choose({old, next, later}).set == later.set,
            "multi-replacement resume failed to follow final chain");
}

void missing_damage_and_other_unit_scope() {
    auto current = initial();
    auto missing = initial(50);
    missing.control = s::WorkingRoot::missing;
    missing.root.reset();
    missing.incarnation.reset();
    missing.head.reset();
    require(choose({missing}).need == s::WorkingNeed::missing_control,
            "missing control did not request rebuild");
    auto damaged = missing;
    damaged.control = s::WorkingRoot::damaged;
    require(choose({current, damaged}).need == s::WorkingNeed::damaged_control,
            "active root masked unresolved competing control damage");
    refused(s::Refusal::not_trusted,
            [&] { static_cast<void>(choose({current, damaged}, s::Access::read_only)); });
    damaged.retirement = s::WorkingRetirement::proved_retired;
    require(choose({current, damaged}).action == s::WorkingAction::use_current,
            "proved retired files prevented healthy selection");
    auto other = initial(60);
    other.unit = s::UnitId::from_uuid(uuid(9));
    other.control = s::WorkingRoot::unsupported;
    require(choose({current, other}).action == s::WorkingAction::use_current,
            "unrelated unit damage affected selected unit");
    other.unit = unit();
    refused(s::Refusal::unsupported_format, [&] { static_cast<void>(choose({current, other})); });
    current.members = s::WorkingMembers::damaged;
    require(choose({current}).need == s::WorkingNeed::damaged_members,
            "damaged segment did not request rebuild");
    current.members = s::WorkingMembers::complete;
    current.trust = m::Trust::not_trusted;
    require(choose({current}).need == s::WorkingNeed::not_trusted,
            "untrusted active root was exposed");
}
} // namespace

int main() {
    try {
        interrupted_replacement_never_exposes_prepared_state();
        active_evidence_survives_cleanup_and_later_commits();
        ambiguity_cycles_and_exact_lineage();
        missing_damage_and_other_unit_scope();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
