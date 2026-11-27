// Directory access is kept outside model and recovery code. Only create makes
// directories, and it uses Files' durable recursive operation.
#pragma once
#include <filesystem>
#include <optional>
#include <gyldan/core/errors.h>
#include <gyldan/files/files.h>
#include <gyldan/generations/types.h>
#include <gyldan/shared/types.h>

namespace gyldan::shared {
inline FolderPath database_folder(const FolderPath &at) {
    return FolderPath::from_native(at.native() / ".gyldan");
}

inline generations::SegmentSize segment_size(const Options &options) {
    if (!options.segment_size) {
        return generations::SegmentSize::standard();
    }
    if (!generations::SegmentSize::allows(*options.segment_size)) {
        throw core::ValueError(core::ValueFault::invalid_segment_size);
    }
    return generations::SegmentSize::of(*options.segment_size);
}

inline base::TreeLayout tree_layout(const Options &options) {
    if (!options.tree_layout.valid()) {
        throw core::ValueError(core::ValueFault::invalid_tree_layout);
    }
    return options.tree_layout;
}

template <files::Folders Folders, files::BootSource Boot> class Location {
    Folders folders_;
    Boot boot_;

    FolderPath creation_path(const FolderPath &at, const Options &options) {
        static_cast<void>(segment_size(options));
        static_cast<void>(tree_layout(options));
        if (boot_.current().is_none()) {
            throw DatabaseRefused(Refusal::boot_unknown);
        }
        return database_folder(at);
    }

  public:
    using Folder = typename Folders::folder;

    Location(Folders folders, Boot boot) : folders_(std::move(folders)), boot_(std::move(boot)) {}

    Folder create(const FolderPath &at, const Options &options = {}) {
        return folders_.make(creation_path(at, options));
    }

    files::PreparedFolder<Folder> prepare(const FolderPath &at, const Options &options) {
        const auto path = creation_path(at, options);
        if constexpr (requires { folders_.prepare(path, options.directory_durability); }) {
            return folders_.prepare(path, options.directory_durability);
        } else {
            return {folders_.make(path)};
        }
    }

    std::optional<Folder> observe(const FolderPath &at) {
        try {
            return folders_.open(database_folder(at));
        } catch (const files::NotFound &) {
            return std::nullopt;
        }
    }

    Folder open(const FolderPath &at) {
        if (boot_.current().is_none()) {
            throw DatabaseRefused(Refusal::boot_unknown);
        }
        auto result = observe(at);
        if (!result) {
            throw DatabaseRefused(Refusal::no_database);
        }
        return std::move(*result);
    }
};
} // namespace gyldan::shared
