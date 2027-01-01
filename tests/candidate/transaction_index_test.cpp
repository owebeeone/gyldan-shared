#include "transaction_index.h"
#include <filesystem>
#include <iostream>
#include <map>
#include <random>
#include <string>

namespace {
namespace b = gyldan::base;
namespace f = gyldan::files;
namespace c = gyldan::shared::candidate;
using Count = b::ByteCount;

void require(bool ok) {
    if (!ok) {
        throw std::runtime_error("index invariant failed");
    }
}

std::string text(const auto &range) {
    std::string value;
    range.visit([&](b::ByteView bytes) { value.append(bytes.begin(), bytes.end()); });
    return value;
}

auto build(auto &folder) {
    auto scratch = c::private_scratch(folder, {Count::mebibytes(32), Count::bytes(512)});
    c::TransactionIndex tree(scratch);
    std::map<std::string, std::string> oracle;
    auto put = [&](std::string key, std::string value) {
        tree.put(b::view_of(key), b::view_of(value));
        oracle[key] = value;
    };
    put("", "");
    put(std::string(1200, 'a'), "old");
    const auto old = tree.snapshot();
    put(std::string(1200, 'a'), std::string(1700, 'x'));
    put(std::string(1200, 'a') + "b", "longer");
    put(std::string("a\0x", 3), "binary");
    std::mt19937 rng(173);
    for (unsigned i = 0; i < 2048; ++i) {
        put(std::to_string(rng() % 1024), std::to_string(i));
    }
    auto compact = c::private_scratch(folder, {Count::mebibytes(4), Count::bytes(512)});
    c::TransactionIndex output(compact);
    const auto empty = output.snapshot();
    const auto source = tree.snapshot();
    output.merge(empty, source);
    require(compact.end() < scratch.end());
    const auto previous = output.snapshot();
    output.merge(old, previous);
    const auto final = output.snapshot();
    auto it = oracle.begin();
    final.visit([&](const auto &key, const auto &value) {
        require(it != oracle.end() && text(key) == it->first && text(value) == it->second);
        const auto found = final.find(b::view_of(it->first));
        require(found && text(*found) == it->second);
        ++it;
    });
    require(it == oracle.end() && !final.find(b::view_of("missing")));
    output.merge(empty, empty);
    require(!output.snapshot().find(b::view_of("")));
    require(text(previous.find(b::view_of("")).value()).empty());
    return old;
}

void test() {
    const auto path = std::filesystem::temp_directory_path() /
                      ("gyldan-index-" + f::SystemUuidSource{}.next().text());
    require(std::filesystem::create_directory(path));
    {
        f::DiskFolders folders;
        auto folder = folders.open(f::FolderPath::from_native(path));
        const auto old = build(folder);
        const std::string key(1200, 'a');
        require(text(old.find(b::view_of(key)).value()) == "old");
        require(!old.find(b::view_of("0")));
        auto scratch = c::private_scratch(folder, {Count::bytes(600), Count::bytes(512)});
        c::TransactionIndex tree(scratch);
        tree.put(b::view_of("a"), b::view_of("kept"));
        try {
            tree.put(b::view_of("a"), b::view_of("refused"));
            throw std::runtime_error("expected page write refusal");
        } catch (const c::ScratchFull &) {
            require(text(tree.snapshot().find(b::view_of("a")).value()) == "kept");
        }
        try {
            tree.merge(tree.snapshot(), old);
            throw std::runtime_error("expected merge quota refusal");
        } catch (const c::ScratchFull &) {
            require(text(tree.snapshot().find(b::view_of("a")).value()) == "kept");
        }
    }
    require(std::filesystem::remove(path));
}
} // namespace

int main() {
    try {
        test();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
