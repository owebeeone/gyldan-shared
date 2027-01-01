#pragma once
// Disposable, fixed-schema model fixture. The generic Journal payloads here
// are private to this test, never a catalog that Shared may open.
#include "transaction_capacity_fixture.h"
#include "transaction_decisions.h"
#include "transaction_journal_fixture.h"
#include <gyldan/base/uuid_source.h>
#include <gyldan/engine/model_layout.h>

namespace {
using namespace gyldan;
namespace p = shared::candidate::physical;
namespace sc = shared::candidate;
namespace d = journal::detail;
namespace b = base;
namespace k = core;

using Codec = core::NumericCodec;
using Fields = k::RecordFields;
using p::require;
constexpr auto columns = 128U;
constexpr unsigned ids_per_range = 128;
const auto sample_handle = b::Uuid::parse("00000000-0000-4000-8000-000000000001");
const auto sample = b::Uuid::parse("30000000-0000-4000-8000-000000000003");
const auto attempt =
    journal::TransactionId::from_uuid(b::Uuid::parse("40000000-0000-4000-8000-000000000004"));
const auto model_change = k::ChangeNumber::first();

auto opening() {
    return k::Records::begin(sample_handle,
                             k::Version::compose({sample_handle, k::ChangeNumber::before_first()}));
}

auto property(unsigned index) {
    return "field" + std::to_string(index);
}

// ModelLayout::create issues several independent tree operations. All keys
// and input values are owned temporaries, and each get result has gone out
// of scope before the next call. Evict only at those boundaries.
template <class Backend> struct CreationStorage {
    using InternId = typename Backend::InternId;
    using View = typename Backend::View;
    using KeyView = typename Backend::KeyView;
    using Bytes = typename Backend::Bytes;

    struct Writer {
        typename Backend::Writer &target;
        p::Space &space;
        unsigned row;

        void prepare(std::string_view phase) {
            space.reserve_tree();
            p::MeasuredMapping::mark(phase, row);
        }

        auto intern(KeyView key) {
            prepare("create.intern");
            return target.intern(key);
        }

        auto get(KeyView key) {
            prepare("create.get");
            return target.get(key);
        }

        void put(KeyView key, Bytes value) {
            prepare("create.put");
            target.put(key, value);
        }
    };
};

// This fixture's only accepted grammar is Create followed by exactly 128
// consecutive fresh string fields in schema order. No overwritten slots.
template <class Backend> struct Fresh {
    using Layout = engine::ModelLayout<Backend>;
    typename Backend::Writer &writer;
    bool batch;
    p::Space &space;
    std::vector<typename Backend::FreshRow> pending{};
    unsigned fields = columns;
    unsigned rows = 0;
    k::Uuid current{};
    using Id = typename Backend::InternId;
    std::optional<Id> current_id{};
    std::array<std::optional<Id>, columns> names{};

    void apply(const k::Record &document) {
        const auto &wire = document.wire();
        if (wire.kind == k::RecordKind::Create) {
            require(wire.create && fields == columns, "incomplete initializers");
            fields = 0;
            current = Fields::uuid(wire.create->instance);
            require(Fields::uuid(wire.create->concept_id) == sample, "incorrect concept");
            if (p::Space::hot) {
                using Target = CreationStorage<Backend>;
                typename Target::Writer proxy{writer, space, rows};
                engine::ModelLayout<Target>::create(proxy, current, sample);
            } else {
                Layout::create(writer, current, sample);
            }
            ++rows;
            return;
        }
        require(wire.kind == k::RecordKind::Set && wire.set && rows && fields < columns,
                "unexpected operation");
        const auto &set = *wire.set;
        const auto key = Fields::key(set.key);
        const auto value = Fields::value(set.value);
        const auto name = property(fields);
        require(Fields::uuid(set.instance) == current && set.property == name && key.is_none() &&
                    !Fields::keyed_placement(set) && value.kind() == k::ValueKind::text,
                "invalid scalar");
        if (batch) {
            p::MeasuredMapping::mark("intern", rows);
            if (!fields || !p::Space::hot) {
                current_id = Layout::intern_uuid(writer, current);
            }
            if (!names[fields] || !p::Space::hot) {
                names[fields] = Layout::intern_name(writer, name);
            }
            const auto instance = *current_id;
            const auto field = *names[fields];
            const auto row = Layout::slot_key(instance, field, key);
            const auto cell = Layout::encode_slot(writer, instance, field, key, value, {},
                                                  model_change, {}, true);
            const auto a = engine::model_detail::storage_bytes(row);
            const auto v = engine::model_detail::storage_bytes(cell);
            pending.emplace_back(std::vector<std::byte>(a.begin(), a.end()),
                                 std::vector<std::byte>(v.begin(), v.end()));
            if (fields + 1 == columns) {
                space.reserve_tree();
                p::MeasuredMapping::mark("put", rows);
                writer.put_fresh(pending);
                pending.clear();
            }
        } else {
            Layout::write(writer, {current, name, key}, value, {}, model_change, {}, true);
        }
        ++fields;
        if (fields == columns || (p::Space::hot && fields % 8 == 0)) {
            space.boundary(rows);
        }
    }
};

void generate(unsigned rows, auto &&consume) {
    auto ids = b::CountingUuidSource::continuing_after(attempt.uuid());
    for (unsigned i = 0; i < rows; ++i) {
        const auto id = ids.next();
        consume(k::Records::create(id, sample));
        for (unsigned n = 0; n < columns; ++n) {
            consume(k::Records::set({id, property(n), k::Key::none()},
                                    k::Value::string(std::to_string(i))));
        }
    }
}

auto terminal(sc::DecisionTotals totals, unsigned rows) {
    b::Bytes bytes(80);
    d::put_uuid(bytes, 0, attempt.uuid());
    d::put_uuid(bytes, 16, sample_handle);
    d::put(bytes, 32, 8, 0);
    d::put(bytes, 40, 8, 1);
    d::put(bytes, 48, 8, Codec::to_external(totals.operations));
    d::put(bytes, 56, 8, Codec::to_external(totals.ranges));
    d::put(bytes, 64, 8, rows);
    d::put(bytes, 72, 8, (rows + ids_per_range - 1) / ids_per_range);
    return bytes;
}

auto metadata(auto &tx, unsigned rows) {
    sc::DecisionPacker pack;
    const auto send = [&](sc::DecisionRange page) {
        b::Bytes body(17, 1);
        d::put(body, 1, 8, Codec::to_external(page.first));
        d::put(body, 9, 8, Codec::to_external(page.count));
        b::append(body, page.packed);
        tx.add(body);
    };
    for (unsigned i = 1; i <= rows * (columns + 1); ++i) {
        pack.append({Codec::from_external<k::OperationNumber>(i), k::ReplayEffect::effective},
                    send);
    }
    const auto totals = pack.finish(send);
    auto ids = b::CountingUuidSource::continuing_after(attempt.uuid());
    for (unsigned first = 0; first < rows; first += ids_per_range) {
        const auto count = std::min(ids_per_range, rows - first);
        b::Bytes body(17 + 16 * count, 2);
        d::put(body, 1, 8, first + 1);
        d::put(body, 9, 8, count);
        for (unsigned i = 0; i < count; ++i) {
            d::put_uuid(body, 17 + 16 * i, ids.next());
        }
        tx.add(body);
    }
    return terminal(totals, rows);
}

template <class Backend> void replay(auto &capture, Fresh<Backend> &model, unsigned rows) {
    using Layout = engine::ModelLayout<Backend>;
    sc::DecisionValidator validator;
    std::uint64_t operations = 0, pages = 0, rank = 0;
    bool opened = false, finished = false;
    const auto required = opening();
    capture.replay(
        [&](auto id, auto, b::ByteView record) {
            require(!finished && id == attempt && !record.empty(), "unexpected frame");
            if (!opened) {
                require(std::ranges::equal(record, required.encoded()), "wrong beginning");
                opened = true;
            } else if (record.front() == 1) {
                require(!rank && record.size() >= 17 && operations == rows * (columns + 1),
                        "misplaced decisions");
                validator.range({Codec::from_external<k::OperationNumber>(d::get(record, 1, 8)),
                                 Codec::from_external<sc::DecisionCount>(d::get(record, 9, 8)),
                                 record.subspan(17)},
                                [](auto decision) {
                                    require(decision.effect == k::ReplayEffect::effective,
                                            "dropped fresh input");
                                });
                ++pages;
            } else if (record.front() == 2) {
                require(pages && record.size() >= 17 && d::get(record, 1, 8) == rank + 1,
                        "invalid creation rank");
                const auto count = d::get(record, 9, 8);
                require(count && count == std::min<std::uint64_t>(ids_per_range, rows - rank) &&
                            record.size() == 17 + count * 16,
                        "invalid creation count");
                for (unsigned i = 0; i < count; ++i) {
                    model.space.reserve_tree();
                    p::MeasuredMapping::mark("rank", static_cast<unsigned>(rank));
                    const auto entry =
                        Layout::instance(model.writer, d::uuid_at(record, 17 + i * 16));
                    ++rank;
                    require(entry && entry->concept_id == sample &&
                                engine::CreationNumberCodec::to_external(entry->order) == rank,
                            "wrong creation order");
                    model.space.boundary(rank);
                }
            } else {
                require(!pages && operations < rows * (columns + 1), "late operation");
                model.apply(k::decode_record(record));
                validator.operation(Codec::from_external<k::OperationNumber>(++operations));
            }
        },
        [&](auto id, auto, b::ByteView body) {
            const sc::DecisionTotals totals{Codec::from_external<sc::DecisionCount>(operations),
                                            Codec::from_external<sc::DecisionRangeCount>(pages)};
            require(!finished && opened && id == attempt && model.rows == rows &&
                        model.fields == columns && rank == rows &&
                        std::ranges::equal(body, terminal(totals, rows)) &&
                        validator.finish(totals) == sc::DecisionSummary::effective,
                    "invalid terminal");
            finished = true;
        });
    require(finished, "missing terminal");
}

// These point reads return owned values. A mapping refusal leaves no
// mutation or borrowed address. Retry just that lookup once with a cold
// cache after unwinding the tree traversal, never a transaction prefix.
template <class Lookup> auto point_read(p::Space &space, Lookup &&lookup) {
    try {
        return lookup();
    } catch (const p::MappingLimit &) {
        if (!p::Space::hot) {
            throw;
        }
    }
    space.trim();
    ++p::Space::read_retries;
    return lookup();
}

template <class Layout> void check_values(auto &read, unsigned rows, p::Space &space) {
    auto ids = b::CountingUuidSource::continuing_after(attempt.uuid());
    std::array<std::optional<typename Layout::InternId>, columns> names{};
    for (unsigned i = 0; i < rows; ++i) {
        p::MeasuredMapping::mark("read", i);
        const auto instance = ids.next();
        const auto expected = k::Value::string(std::to_string(i));
        const auto created = point_read(space, [&] { return Layout::instance(read, instance); });
        require(created && created->concept_id == sample &&
                    engine::CreationNumberCodec::to_external(created->order) == i + 1,
                "missing creation");
        p::MeasuredMapping::mark("uuid", i);
        const auto local =
            p::Space::hot ? point_read(space, [&] { return Layout::find_uuid(read, instance); })
                          : std::nullopt;
        for (unsigned n = 0; n < columns; ++n) {
            if (p::Space::hot && !names[n]) {
                names[n] = point_read(space, [&] { return Layout::find_name(read, property(n)); });
            }
            p::MeasuredMapping::mark("slot", i);
            const auto slot = point_read(space, [&] {
                return p::Space::hot
                           ? Layout::slot(read, local.value(), names[n].value(), k::Key::none())
                           : Layout::slot(read, {instance, property(n), k::Key::none()});
            });
            require(slot.value == expected && slot.last_write == model_change,
                    "wrong recovered value");
        }
        if (!p::Space::hot) {
            space.boundary(i + 1);
        }
    }
    if (p::Space::hot) {
        space.trim();
    }
}

auto frontier(auto &unit) {
    return unit.store->latest().snapshot().checkpoint();
}

template <class Unit> void rebuild_fresh(Unit &rebuilt, auto &capture, unsigned rows, bool batch) {
    using Backend = typename Unit::BackendType;
    using Layout = engine::ModelLayout<Backend>;
    const auto size = rebuilt.config.capacity;
    Unit shadow(size);
    {
        p::Scope scope(shadow.space);
        auto writer = shadow.backend.begin();
        Fresh<Backend> model{*writer, batch, shadow.space};
        replay(capture, model, rows);
        static_cast<void>(writer->commit());
    }
    const auto plan = frontier(shadow);
    shadow.space.trim();
    rebuilt.space.provision(plan.allocation_mark().segment());
    auto writer = rebuilt.backend.begin();
    Fresh<Backend> model{*writer, batch, rebuilt.space};
    replay(capture, model, rows);
    auto view = writer->commit([&](const auto &pending) {
        p::compare(shadow, rebuilt, plan, pending.snapshot().checkpoint());
    });
    check_values<Layout>(view, rows, rebuilt.space);
}

template <class Unit> unsigned activate_fresh(Unit &rebuilt) {
    using Layout = engine::ModelLayout<typename Unit::BackendType>;
    const auto plan = frontier(rebuilt);
    auto &space = rebuilt.space;
    using Progress = mapped::SealProgress;
    unsigned sealed = 0;
    for (;;) {
        const auto job = space.seal_next();
        if (job.progress == Progress::idle) {
            break;
        }
        require(job.progress == Progress::completed && job.durable_seal, "seal failed");
        ++sealed;
    }
    require(sealed + 1 == d::raw(plan.allocation_mark().segment()), "incomplete seals");
    auto token = space.prepare_activation(space.snapshot().head());
    space.make_candidate_durable(token);
    require(space.activate(std::move(token)) == p::Space::Activation::ready, "not ready");
    auto current = rebuilt.backend.latest();
    auto id = b::CountingUuidSource::continuing_after(attempt.uuid());
    const auto slot = Layout::slot(current, {id.next(), property(0), k::Key::none()});
    require(slot.value == k::Value::string("0") && slot.last_write == model_change,
            "first ready read mismatch");
    return sealed;
}

template <class Unit> void exercise(unsigned rows, bool batch) {
    using Backend = typename Unit::BackendType;
    using Layout = engine::ModelLayout<Backend>;
    const auto size = p::Space::capacity_hint;
    p::Fixture directory(size);
    sc::test::Fixture journal_fixture(directory.folder);
    Unit live(size);
    const auto old = live.backend.latest();
    unsigned hooks = 0;
    {
        Unit shadow(size);
        auto journal_writer = journal_fixture.writer(b::ByteCount::kibibytes(64));
        auto tx = journal_writer.begin(attempt);
        const auto begin = opening();
        tx.add(begin.encoded());
        {
            p::Scope scope(shadow.space);
            auto writer = shadow.backend.begin();
            Fresh<Backend> model{*writer, batch, shadow.space};
            generate(rows, [&](const k::Record &document) {
                model.apply(document);
                tx.add(document.encoded());
            });
            require(model.fields == columns && model.rows == rows, "incomplete shadow");
            static_cast<void>(writer->commit());
        }
        const auto plan = frontier(shadow);
        shadow.space.trim();
        live.space.provision(plan.allocation_mark().segment());
        auto writer = live.backend.begin();
        Fresh<Backend> model{*writer, batch, live.space};
        generate(rows, [&](const auto &document) { model.apply(document); });
        const auto body = metadata(tx, rows);
        auto view = writer->commit([&](const auto &pending) {
            live.lease.proof_handle()->check_exclusive();
            p::compare(shadow, live, plan, pending.snapshot().checkpoint());
            tx.commit(body);
            ++hooks;
        });
        require(hooks == 1, "expected single hook");
        check_values<Layout>(view, rows, live.space);
        live.space.trim();
    }
    auto first = b::CountingUuidSource::continuing_after(attempt.uuid());
    require(!Layout::instance(old, first.next()), "previous reader changed");
    // Derive capacity from the journal again. No live plan, writer state,
    // scratch ranges or old segment bytes feed the new private generation.
    Unit rebuilt(size);
    {
        auto temp = journal_fixture.temp();
        sc::TransactionRanges capture(journal_fixture.file(), temp);
        rebuild_fresh(rebuilt, capture, rows, batch);
    }
    const auto plan = frontier(live);
    p::compare(live, rebuilt, plan, frontier(rebuilt));
    if (p::Space::activate_cold) {
        const auto sealed = activate_fresh(rebuilt);
        std::cout << "verified_seals=" << sealed << ' ';
    }
    std::cout << "batch=" << batch << " accesses=" << p::Space::accesses
              << " access_bytes=" << p::Space::access_bytes
              << " address_bytes=" << p::Space::address_bytes << " rows=" << rows
              << " operations=" << rows * (columns + 1)
              << " segments=" << d::raw(plan.allocation_mark().segment())
              << " journal=" << d::raw(journal_fixture.file().length()) << " hooks=" << hooks
              << '\n';
}
} // namespace

template <class Unit> int run_fresh(int argc, char **argv) {
    try {
        if (argc == 1) {
            exercise<Unit>(4, false);
            exercise<Unit>(4, true);
        } else {
            const std::string_view mode(argv[1]);
            require(mode == "wide" || mode == "batch", "choose wide or batch");
            exercise<Unit>(1024, mode == "batch");
        }
        return 0;
    } catch (const p::Difference &) {
        std::cerr << "physical divergence\n";
        return 1;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
