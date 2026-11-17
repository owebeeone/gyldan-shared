// Shared adds lifecycle and integrity capabilities to Generations' space
// protocol. Their actual representation stays with the chosen provider.
#pragma once
#include <gyldan/shared/sources.h>
#include <gyldan/shared/types.h>
#include <gyldan/mapped/mapped.h>

namespace gyldan::shared {
template <class Space>
concept UnitSpace = generations::DatabaseSpace<Space> &&
                    requires(Space &space, const Space &observed, generations::AllocationMark mark,
                             generations::SegmentNumber number) {
                        { observed.trust() } -> std::same_as<mapped::Trust>;
                        { observed.standing() } -> std::same_as<mapped::Standing>;
                        { observed.availability() } -> std::same_as<mapped::Availability>;
                        { observed.check_seal(number) } -> std::same_as<mapped::SealCheck>;
                        {
                            observed.sealed_by(number)
                        } -> std::same_as<std::optional<generations::GenerationNumber>>;
                        space.record_boot();
                        space.mark_replaced();
                        space.refresh_seals(mark);
                        space.mark_rebuilding();
                        space.publish_ready();
                    };

struct DiskTraits {
    using folders = files::DiskFolders;
    using boot = SystemBoot;
    using process = SystemProcess;
    using uuid_source = SharedUuidSource<>;
    using watch = NoWatch;
    using mapped_traits = mapped::MappedTraits<folders::folder, files::Mapping, files::Reservation,
                                               boot, uuid_source>;
    using space = mapped::SegmentFiles<mapped_traits>;
};

template <class Traits>
concept DatabaseTraits =
    requires {
        typename Traits::folders;
        typename Traits::mapped_traits;
        typename Traits::space;
        typename Traits::boot;
        typename Traits::process;
        typename Traits::uuid_source;
        typename Traits::watch;
    } && files::Folders<typename Traits::folders> && UnitSpace<typename Traits::space> &&
    files::BootSource<typename Traits::boot> && files::ProcessSource<typename Traits::process> &&
    base::UuidSource<typename Traits::uuid_source> && Watch<typename Traits::watch>;

static_assert(DatabaseTraits<DiskTraits>);
} // namespace gyldan::shared
