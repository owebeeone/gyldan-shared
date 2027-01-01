#include "transaction_evidence.h"
#include "transaction_journal_fixture.h"
#include <iostream>

namespace {
using namespace gyldan;
namespace s = shared::candidate;
namespace j = journal;
namespace f = files;
namespace b = base;
namespace d = journal::detail;
using O = j::Outcome;

void require(bool valid) {
    if (!valid) {
        throw std::runtime_error("unexpected attempt evidence");
    }
}

template <class Failure> void refused(auto run) {
    try {
        run();
    } catch (const Failure &) {
        return;
    }
    throw std::runtime_error("expected lookup refusal");
}

void evidence() {
    f::MemoryFolders folders;
    auto dir = folders.make(f::FolderPath::from_native("attempts"));
    s::test::Fixture fixture(dir);
    auto copy = folders.make(f::FolderPath::from_native("copied"));
    s::test::Fixture other(copy);
    const auto next = [&] { return j::TransactionId::from_uuid(fixture.ids.next()); };
    const auto id = next(), cancelled = next(), lifecycle = next(), reused = next();
    auto source = fixture.file();
    const auto binding = source.physical();
    const auto header = d::read_headers(source);
    auto writer = fixture.writer(b::ByteCount::bytes(1));
    unsigned unexpected = 0;
    const auto never = [&](auto) { ++unexpected; };
    const auto inspect = [&](auto target) {
        return s::inspect_attempt(fixture.file(), binding, header.common, target, never, never);
    };
    require(inspect(id) == O::unknown);
    const auto abort = [&](auto target) {
        auto tx = writer.begin(target);
        tx.add(b::view_of("aborted"));
        tx.rollback();
    };
    abort(cancelled);
    abort(id);
    require(inspect(cancelled) == O::aborted);
    auto x = writer.begin(id);
    x.add(b::view_of("one"));
    auto unfinished = writer.begin(cancelled);
    unfinished.add(b::view_of("pending"));
    auto y = writer.begin(reused);
    y.add(b::view_of("ignored"));
    y.commit();
    require(inspect(cancelled) == O::unknown && inspect(id) == O::unknown);
    x.add(b::view_of("two"));
    x.commit(b::view_of("numbered"));
    writer.begin(lifecycle).commit(b::view_of("lifecycle"));
    unsigned seen = 0;
    auto visit = [&](auto bytes) {
        const auto expected = seen == 0 ? "one" : seen == 1 ? "two" : "numbered";
        require(std::ranges::equal(bytes, b::view_of(expected)));
        ++seen;
    };
    const auto end = b::ByteOffset::zero() + source.length();
    const auto checksum = d::recovery_checksum(source, end);
    require(s::inspect_attempt(fixture.file(), binding, header.common, id, visit, visit) ==
                O::committed &&
            seen == 3);
    require(s::inspect_attempt(fixture.file(), binding, header.common, lifecycle, never,
                               [&](auto bytes) {
                                   require(std::ranges::equal(bytes, b::view_of("lifecycle")));
                                   ++seen;
                               }) == O::committed &&
            seen == 4);
    require(end == b::ByteOffset::zero() + source.length() &&
            checksum == d::recovery_checksum(source, end));
    const auto slots = source.read(header.layout.body, b::ByteCount::bytes(d::slots_size));
    refused<j::JournalRecoveryRefused>([&] {
        s::inspect_attempt(fixture.file(), binding, header.common, lifecycle, never, [&](auto) {
            source.write_at(header.layout.body, b::Bytes(d::slots_size, 0));
        });
    });
    source.write_at(header.layout.body, slots);
    // Same stored UUIDs and content, different physical location.
    auto replica = other.file();
    replica.truncate(b::ByteCount::zero());
    replica.append(source.read(b::ByteOffset::zero(), source.length()));
    require(replica.physical() != binding && d::recovery_checksum(replica, end) == checksum);
    refused<j::JournalRecoveryRefused>(
        [&] { s::inspect_attempt(other.file(), binding, header.common, id, never, never); });
    refused<j::JournalRecoveryRefused>(
        [&] { s::inspect_attempt(fixture.file(), binding, other.header, id, never, never); });
    refused<j::JournalLimit>([&] {
        s::inspect_attempt(fixture.file(), binding, header.common, id, never, never, {1, 1024});
    });
    writer.begin(reused).commit();
    refused<s::DuplicateCommit>([&] { inspect(reused); });
    auto pending = writer.begin(id);
    pending.add(b::view_of("reuse"));
    require(inspect(id) == O::unknown);
    pending.rollback();
    require(inspect(id) == O::unknown);
    unfinished.rollback();
    require(inspect(cancelled) == O::aborted);
    const auto first = source.read(header.data, b::ByteCount::bytes(4));
    source.write_at(header.data, b::view_of("bad!"));
    refused<j::JournalDamaged>([&] { inspect(cancelled); });
    source.write_at(header.data, first);
    source.write_at(header.layout.body, b::Bytes(d::slots_size, 0));
    require(inspect(cancelled) == O::unknown);
    require(unexpected == 0);
}
} // namespace

int main() {
    try {
        evidence();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
