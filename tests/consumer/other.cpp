#include <filesystem>
#include <type_traits>
#include <utility>
#include <gyldan/shared/shared.h>

namespace s = gyldan::shared;
static_assert(std::is_same_v<decltype(std::declval<const s::JournalError&>().phase()), s::JournalErrorPhase>);
static_assert(std::is_same_v<decltype(std::declval<const s::JournalError&>().result()), const s::JournalResult&>);
static_assert(std::is_same_v<decltype(std::declval<const s::KeyError&>().reason()), s::KeyFault>);
static_assert(std::is_same_v<decltype(std::declval<const s::StateError&>().reason()), s::StateFault>);
static_assert(std::is_same_v<decltype(std::declval<const s::IoError&>().fault()), s::IoFault>);
static_assert(std::is_same_v<decltype(std::declval<const s::IoError&>().failure()), const s::IoFailure&>);
static_assert(std::is_same_v<decltype(std::declval<const s::IoSubject&>().kind()), s::SubjectKind>);

bool other(const std::filesystem::path& missing) {
    // Force the full native create factory through compilation and linking,
    // while exercising validation that must precede any directory operation.
    bool refused = false;
    try {
        static_cast<void>(s::create(missing, s::DatabaseStem::from_text("consumer"),
            s::Options{s::ByteCount::bytes(1)}));
    } catch (const s::ValueError& error) {
        refused = error.reason() == s::ValueFault::invalid_segment_size;
    }
    const s::JournalResult failed{s::Durability::refused, s::JournalFailure::io};
    const s::JournalError failure(s::JournalErrorPhase::staging, failed);
    return refused && failure.known_noncommit() && failure.phase() == s::JournalErrorPhase::staging
        && failure.result().failure == s::JournalFailure::io;
}
