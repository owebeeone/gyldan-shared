#pragma once
#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>
#include <gyldan/files/files.h>

namespace native_fence {
namespace f = gyldan::files;
namespace b = gyldan::base;

struct State {
    std::optional<f::PhysicalFile> journal;
    b::ByteOffset first = b::ByteOffset::zero();
    b::ByteOffset last = b::ByteOffset::zero();
    std::atomic<unsigned> blocked{0};
    std::atomic<unsigned> scratch_files{0};
    std::atomic<unsigned> lifecycle_reads{0};
    std::atomic<bool> lifecycle{false};
};

class File : public f::DiskFile {
    std::shared_ptr<native_fence::State> fence_;

  public:
    File(f::DiskFile source, std::shared_ptr<native_fence::State> fence)
        : f::DiskFile(std::move(source)), fence_(std::move(fence)) {}

    b::Bytes read(b::ByteOffset at, b::ByteCount count) const {
        if (fence_ && fence_->journal && f::DiskFile::physical() == *fence_->journal &&
            at < fence_->last && at + count > fence_->first) {
            if (fence_->lifecycle.load()) {
                fence_->lifecycle_reads.fetch_add(1);
                return f::DiskFile::read(at, count);
            }
            fence_->blocked.fetch_add(1, std::memory_order_relaxed);
            throw std::runtime_error("Shared recovery read an earlier native record frame");
        }
        return f::DiskFile::read(at, count);
    }

    File pin() const {
        return {f::DiskFile::pin(), fence_};
    }
};

class Folder : public f::DiskFolder {
    std::shared_ptr<native_fence::State> fence_;

  public:
    using file = File;

    Folder(f::DiskFolder source, std::shared_ptr<native_fence::State> fence)
        : f::DiskFolder(std::move(source)), fence_(std::move(fence)) {}

    File open(const f::FileName &name, f::OpenOptions options = {}) {
        return {f::DiskFolder::open(name, options), fence_};
    }

    File open(const f::TemporaryName &name) {
        return {f::DiskFolder::open(name), fence_};
    }

    template <class Prepare> f::Creation create(const f::FileName &name, Prepare &&prepare) {
        return f::DiskFolder::create(name, [&](f::DiskFile &source) {
            File wrapped(source.pin(), fence_);
            std::invoke(prepare, wrapped);
        });
    }

    template <class Prepare>
    auto with_temporary_file(const f::FileName &target, Prepare &&prepare) {
        if (fence_ && target.native() == "txn-scratch") {
            fence_->scratch_files.fetch_add(1);
        }
        return f::DiskFolder::with_temporary_file(target, [&](f::DiskFile &source) {
            File wrapped(source.pin(), fence_);
            return std::invoke(prepare, wrapped);
        });
    }

    template <class Prepare>
    f::ReplacementReport replace(const f::FileName &target, f::PhysicalFile expected,
                                 Prepare &&prepare) {
        return f::DiskFolder::replace(target, expected, [&](f::DiskFile &source) {
            File wrapped(source.pin(), fence_);
            std::invoke(prepare, wrapped);
        });
    }
};

struct Mapping {
    f::Mapping value;

    static constexpr auto unit() noexcept {
        return f::Mapping::unit();
    }

    static Mapping map(File &source, b::Alignment alignment, f::MappingAccess access,
                       f::AddressLimit limit = f::AddressLimit::none()) {
        return {f::Mapping::map(static_cast<f::DiskFile &>(source), alignment, access, limit)};
    }

    auto base() const noexcept {
        return value.base();
    }

    auto length() const noexcept {
        return value.length();
    }

    auto access() const noexcept {
        return value.access();
    }

    void make_read_only() {
        value.make_read_only();
    }

    auto make_durable(b::ByteOffset at, b::ByteCount count) {
        return value.make_durable(at, count);
    }

    auto make_durable() {
        return value.make_durable();
    }
};

static_assert(f::PinnableFile<File>);
static_assert(f::ReplaceableFolder<Folder>);
static_assert(f::TemporaryFolder<Folder>);
} // namespace native_fence
