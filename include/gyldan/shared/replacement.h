// Replacement is a private reconstruction followed by an explicit activation.
// Catalog/Mapped own names, wire formats and the durable lineage operations.
#pragma once
#include <exception>
#include <type_traits>
#include <utility>

namespace gyldan::shared {

enum class ReplacementPoint {
    source_validated,
    source_durable,
    old_unavailable,
    candidate_started,
    replay_complete,
    candidate_validated,
    activation_prepared,
    candidate_durable,
    predecessor_replaced,
    activated
};

struct NoReplacementWatch {
    void operator()(ReplacementPoint) const noexcept {}
};
enum class ReplacementOutcome { activated };

// Operations owns the already-held database-open exclusion, unit writer and
// seal-job leases. It supplies:
//   validate_source()        all required journals/dependencies before mutation
//   make_source_durable()    no replay from merely readable unsynced bytes
//   mark_old_rebuilding()    sticky unavailable for current/live access
//   begin_candidate() -> owned Candidate (initial availability rebuilding)
//   replay(candidate)        unchanged Engine; no journal writes/new model UUIDs
//   validate_candidate(candidate)
//   prepare_activation(candidate) -> owned, move-only no-throw Activation
//   make_candidate_durable(candidate)
//   mark_old_replaced(candidate)    includes the required durable predecessor step
//   activate(candidate, Activation&&) noexcept
//   quarantine(candidate) noexcept
//   completed(candidate) noexcept -> Result
//
// A failed candidate does not restore old ready status: the bytes may remain
// intact, but SHR-102 keeps the affected incarnation unavailable until a later
// successful rebuild. Old captured pins are never rebound or closed here.
template <class Operations, class Watch = NoReplacementWatch>
auto replace_unit(Operations &operations, Watch watch = {}) {
    operations.validate_source();
    watch(ReplacementPoint::source_validated);
    operations.make_source_durable();
    watch(ReplacementPoint::source_durable);
    operations.mark_old_rebuilding();
    watch(ReplacementPoint::old_unavailable);
    auto candidate = operations.begin_candidate();
    static_assert(noexcept(operations.quarantine(candidate)));
    try {
        watch(ReplacementPoint::candidate_started);
        operations.replay(candidate);
        watch(ReplacementPoint::replay_complete);
        operations.validate_candidate(candidate);
        watch(ReplacementPoint::candidate_validated);
        auto activation = operations.prepare_activation(candidate);
        static_assert(!std::is_copy_constructible_v<decltype(activation)>);
        static_assert(noexcept(operations.activate(candidate, std::move(activation))));
        static_assert(noexcept(operations.completed(candidate)));
        watch(ReplacementPoint::activation_prepared);
        operations.make_candidate_durable(candidate);
        watch(ReplacementPoint::candidate_durable);
        operations.mark_old_replaced(candidate);
        watch(ReplacementPoint::predecessor_replaced);
        operations.activate(candidate, std::move(activation));
        // This callback must not throw after visible activation. A crash watch
        // may terminate its process, but an ordinary callback cannot turn this
        // successful publication into a catchable aborted replacement.
        static_assert(noexcept(watch(ReplacementPoint::activated)));
        watch(ReplacementPoint::activated);
        return operations.completed(candidate);
    } catch (...) {
        operations.quarantine(candidate);
        throw;
    }
}

// The restart scheduler obtains these exact values from retained generation
// descriptors. A frontier/capacity does not determine a completed segment's
// used end, and refresh_seals() does not reconstruct lost seal jobs.
template <class Space, class Requests>
void replay_seal_requests(Space &space, const Requests &requests) {
    for (const auto &request : requests) {
        space.seal_segment(request.segment, request.generation, request.used_end);
    }
}

} // namespace gyldan::shared
