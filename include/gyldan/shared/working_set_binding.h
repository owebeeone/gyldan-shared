// Provider boundary for the shared opening policy. The default delegates to
// Mapped; a heap binding supplies the same observations without mapped bytes.
#pragma once
#include <utility>
#include <gyldan/mapped/mapped.h>
#include <gyldan/shared/types.h>

namespace gyldan::shared {
template <files::Folder Folder, files::BootSource Boot, class Mapping> class UnitCatalog;

template <class MappedTraits> struct NativeWorkingSetBinding {
    using Space = mapped::SegmentFiles<MappedTraits>;
    template <class Boot>
    using Catalog =
        UnitCatalog<typename MappedTraits::folder, Boot, typename MappedTraits::mapping>;

    // These dependent calls deliberately leave the public observation adapter
    // with UnitCatalog. There is no dependency from the indexed store back to
    // the opening controller or its Engine assembly.
    template <class... Args> static auto admission(Args &&...args) {
        return assemble_unit_admission(std::forward<Args>(args)...);
    }

    template <class... Args> static void verify_checkpoint(Args &&...args) {
        verify_mapped_checkpoint(std::forward<Args>(args)...);
    }

    template <class... Args> static auto journal_state(Args &&...args) {
        return mapped_journal_state(std::forward<Args>(args)...);
    }

    template <class Folder, class Snapshot, class Naming, class Selection, class Boot, class Uuids>
    static Space open_predecessor(Folder folder, const Snapshot &old, const Naming &naming,
                                  const Selection &selection, Boot boot, Uuids uuids) {
        const auto found = selection.lookup(old.identity().file);
        if (found.state != catalog::LookupState::found || !found.metadata) {
            throw DatabaseRefused(Refusal::files_replaced, old.identity().unit,
                                  old.identity().file);
        }
        return Space::open_control(std::move(folder), old.unit_spec(naming), *found.metadata,
                                   mapped::Access::rebuilding, std::move(boot), std::move(uuids));
    }

    template <class Activation, class Folder, class Selection, class Identity>
    static void confirm_predecessor(Space &candidate, Activation &activation, Folder folder,
                                    const Selection &selection, const Identity &identity) {
        auto predecessor = selection.lookup(identity.file);
        if (predecessor.state != catalog::LookupState::found || !predecessor.metadata) {
            throw DatabaseRefused(Refusal::files_replaced, identity.unit, identity.file);
        }
        auto file = folder.open(predecessor.metadata->name, {files::FileAccess::read_write});
        candidate.confirm_predecessor(activation, file, *predecessor.metadata);
    }
};
} // namespace gyldan::shared
