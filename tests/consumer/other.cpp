#include <filesystem>
#include <exception>
#include <optional>
#include <span>
#include <system_error>
#include <type_traits>
#include <utility>
#include <gyldan/shared/shared.h>

namespace s = gyldan::shared;
static_assert(std::is_same_v<decltype(std::declval<const s::JournalError &>().phase()),
                             s::JournalErrorPhase>);
static_assert(std::is_same_v<decltype(std::declval<const s::JournalError &>().result()),
                             const s::JournalResult &>);
static_assert(std::is_same_v<decltype(std::declval<const s::KeyError &>().reason()), s::KeyFault>);
static_assert(
    std::is_same_v<decltype(std::declval<const s::StateError &>().reason()), s::StateFault>);
static_assert(std::is_same_v<decltype(std::declval<const s::IoError &>().fault()), s::IoFault>);
static_assert(
    std::is_same_v<decltype(std::declval<const s::IoError &>().failure()), const s::IoFailure &>);
static_assert(
    std::is_same_v<decltype(std::declval<const s::IoSubject &>().kind()), s::SubjectKind>);
static_assert(std::is_same_v<decltype(std::declval<const s::CreationFailed &>().observation()),
                             const s::CreationObservation &>);
static_assert(std::is_same_v<decltype(std::declval<const s::TemporaryFileFailed &>().observation()),
                             const s::TemporaryFileObservation &>);
static_assert(std::is_same_v<decltype(std::declval<const s::ReplacementFailed &>().observation()),
                             const s::ReplacementObservation &>);
static_assert(std::is_same_v<decltype(std::declval<const s::CleanupFailed &>().observation()),
                             const s::EntryObservation &>);
static_assert(std::is_same_v<decltype(std::declval<const s::CreationFailed &>().cleanup_failures()),
                             std::span<const s::IoFailure>>);
static_assert(std::is_same_v<decltype(std::declval<s::EntryObservation>().observed_identity),
                             std::optional<s::PhysicalFile>>);
static_assert(
    std::is_same_v<decltype(std::declval<s::EntryObservation>().presence), s::EntryPresence>);
static_assert(
    std::is_same_v<decltype(std::declval<s::EntryObservation>().durability), s::EntryDurability>);
static_assert(
    std::is_same_v<decltype(std::declval<const s::CatalogReplacementRefused &>().reason()),
                   s::CatalogLookupState>);

bool compound_error_names(const std::filesystem::path &missing) {
    // Exercise the public names and their payloads without filesystem effects.
    // Real provider failure behavior belongs to the Files conformance tests.
    const auto subject = s::IoSubject::file(missing);
    const auto primary = std::make_exception_ptr(
        s::IoError(s::IoFault::sync_file, std::make_error_code(std::errc::io_error), subject));
    const s::PhysicalFile physical;
    const s::EntryObservation unknown{s::EntryPresence::unknown, s::EntryDurability::unknown,
                                      physical};
    bool created = false, temporary = false, replaced = false, cleaned = false,
         catalog_refused = false;
    try {
        throw s::CreationFailed(primary, {}, {subject, physical, unknown, unknown});
    } catch (const s::CreationFailed &error) {
        created = error.primary() == primary && error.cleanup_failures().empty() &&
                  error.observation().final_name.presence == s::EntryPresence::unknown;
    }
    try {
        throw s::TemporaryFileFailed(primary, {}, {subject, physical, unknown});
    } catch (const s::TemporaryFileFailed &error) {
        temporary =
            error.primary() == primary && error.observation().attempted_identity == physical;
    }
    try {
        throw s::ReplacementFailed(primary, {}, {subject, physical, physical, unknown, unknown});
    } catch (const s::ReplacementFailed &error) {
        replaced = error.primary() == primary && error.observation().expected == physical;
    }
    try {
        throw s::CleanupFailed(primary, {}, subject, unknown);
    } catch (const s::CleanupFailed &error) {
        cleaned = error.primary() == primary && error.subject().kind() == s::SubjectKind::file &&
                  error.observation().durability == s::EntryDurability::unknown;
    }
    try {
        throw s::CatalogReplacementRefused(s::CatalogLookupState::changed);
    } catch (const s::CatalogReplacementRefused &error) {
        catalog_refused = error.reason() == s::CatalogLookupState::changed;
    }
    return created && temporary && replaced && cleaned && catalog_refused;
}

bool other(const std::filesystem::path &missing) {
    // Force the full native create factory through compilation and linking,
    // while exercising validation that must precede any directory operation.
    bool refused = false;
    try {
        static_cast<void>(s::create(missing, s::DatabaseStem::from_text("consumer"),
                                    s::Options{s::ByteCount::bytes(1)}));
    } catch (const s::ValueError &error) {
        refused = error.reason() == s::ValueFault::invalid_segment_size;
    }
    const s::JournalResult failed{s::Durability::refused, s::JournalFailure::io};
    const s::JournalError failure(s::JournalErrorPhase::staging, failed);
    return refused && compound_error_names(missing) && failure.known_noncommit() &&
           failure.phase() == s::JournalErrorPhase::staging &&
           failure.result().failure == s::JournalFailure::io;
}
