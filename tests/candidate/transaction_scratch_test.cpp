#include "transaction_scratch.h"
#include <filesystem>
#include <iostream>
#include <string>

namespace {
namespace b = gyldan::base;
namespace f = gyldan::files;
namespace c = gyldan::shared::candidate;
using Count = b::ByteCount;
using Offset = b::ByteOffset;

void require(bool ok) {
    if (!ok) {
        throw std::runtime_error("scratch invariant failed");
    }
}

template <class Error> void refused(auto &&call) {
    try {
        call();
    } catch (const Error &) {
        return;
    }
    throw std::runtime_error("missing refusal");
}

void exercise(auto &folder) {
    const c::ScratchLimits limits{Count::bytes(10), Count::bytes(3)};
    const auto retained = [&] {
        auto writer = c::private_scratch(folder, limits);
        require(folder.leftovers().empty());
        const auto first = writer.append(b::view_of("first"));
        auto other = c::private_scratch(folder, limits);
        other.append(b::view_of("other"));
        require(first.read(Offset::at(1), Count::bytes(3)) == b::Bytes({'i', 'r', 's'}));
        refused<std::length_error>([&] { first.read(Offset::zero(), Count::bytes(4)); });
        refused<std::out_of_range>([&] { first.read(Offset::at(4), Count::bytes(2)); });
        refused<c::ScratchFull>([&] { writer.append(b::view_of("excess")); });
        require(writer.end() == Offset::at(5));
        writer.append(b::view_of("again"));
        return writer.range(Offset::zero(), Count::bytes(10));
    }();
    std::string result;
    retained.visit([&](b::ByteView bytes) {
        require(bytes.size() <= 3);
        result.append(bytes.begin(), bytes.end());
    });
    require(result == "firstagain" && folder.leftovers().empty());
}

void failed_append() {
    f::MemoryFolders folders;
    auto folder = folders.make(f::FolderPath::from_native("faults"));
    auto file = folder.with_temporary_file(f::FileName::from_native("test"),
                                           [](auto &value) { return std::move(value); });
    auto faults = file.pin();
    c::Scratch writer(std::move(file), {Count::bytes(100), Count::bytes(4)});
    const auto first = writer.append(b::view_of("good"));
    faults.faults().fail_after_bytes(f::IoFault::append, f::FailureOrdinal::at(1), Count::bytes(2),
                                     std::make_error_code(std::errc::no_space_on_device));
    refused<f::IoError>([&] { writer.append(b::view_of("bad")); });
    faults.heal();
    require(faults.length() == Count::bytes(6));
    require(first.read(Offset::zero(), Count::bytes(4)) == b::Bytes({'g', 'o', 'o', 'd'}));
    refused<std::runtime_error>([&] { writer.append(b::view_of("bad")); });
    require(writer.end() == Offset::at(4));
}

void disk() {
    const auto path = std::filesystem::temp_directory_path() /
                      ("gyldan-scratch-" + f::SystemUuidSource{}.next().text());
    require(std::filesystem::create_directory(path));
    {
        f::DiskFolders folders;
        auto folder = folders.open(f::FolderPath::from_native(path));
        exercise(folder);
        constexpr auto block_size = 64 * 1024;
        constexpr auto blocks = 2048;
        const auto quota = Count::bytes(block_size * blocks);
        auto writer = c::private_scratch(folder, {quota, Count::bytes(block_size)});
        b::Bytes block(block_size);
        for (unsigned i = 0; i < blocks; ++i) {
            std::fill(block.begin(), block.end(), static_cast<std::uint8_t>(i));
            writer.append(block);
        }
        unsigned seen = 0;
        writer.range(Offset::zero(), quota).visit([&](b::ByteView data) {
            require(data.size() == block_size && std::ranges::all_of(data, [&](auto byte) {
                        return byte == static_cast<std::uint8_t>(seen);
                    }));
            ++seen;
        });
        require(seen == blocks && folder.leftovers().empty());
    }
    require(std::filesystem::remove(path));
}
} // namespace

int main() {
    try {
        failed_append();
        disk();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
