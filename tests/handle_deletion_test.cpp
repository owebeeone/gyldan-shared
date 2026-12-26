// Deletion removes a handle's own files. Every surviving handle must then
// open, and rebuild from journals alone, exactly as it would have before.
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <optional>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>
#include <gyldan/shared/shared.h>

namespace {
namespace s = gyldan::shared;
namespace c = gyldan::catalog;
namespace e = gyldan::engine;
namespace f = gyldan::files;
namespace m = gyldan::mapped;
namespace core = gyldan::core;
using Open = s::NativeOpen<m::MappedTraits<>, f::SystemProcess, s::NoWatch>;
using Native = Open::Factory::Native;
const char *fixture_phase = "starting";
const auto none = core::Key::none();
constexpr auto overlay_mode = core::HandleMode::overlay;
constexpr auto copy_mode = core::HandleMode::cow;

void require(bool accepted, const char *message) {
    if (!accepted) {
        throw std::runtime_error(message);
    }
}

struct Place {
    std::filesystem::path parent = std::filesystem::temp_directory_path();
    std::filesystem::path path = parent / ("shared-deletion-" + s::SystemUuidSource{}.next().text());

    Place() {
        std::filesystem::create_directories(path / ".gyldan");
    }

    Place(const Place &) = delete;
    Place &operator=(const Place &) = delete;

    ~Place() {
        if (path.parent_path() == parent &&
            path.filename().string().starts_with("shared-deletion-")) {
            std::error_code error;
            std::filesystem::remove_all(path, error);
        }
    }

    auto folder() const {
        return f::DiskFolders{}.open(f::FolderPath::from_native(path / ".gyldan"));
    }

    auto selection() const {
        return s::Discovery(folder()).select();
    }

    std::size_t files(core::Uuid unit) const {
        const auto selected = selection();
        return static_cast<std::size_t>(
            std::ranges::count_if(selected.database().files(), [&](const auto &file) {
                return file.header.unit.uuid() == unit;
            }));
    }

    // Leave the journals as the only evidence.
    void drop_derived() const {
        auto at = folder();
        const auto selected = selection();
        for (const auto &file : selected.database().files()) {
            if (file.header.role == c::FileRole::unit_root ||
                file.header.role == c::FileRole::unit_segment) {
                at.remove(file.name);
            }
        }
    }
};

struct State {
    core::Version version;
    std::map<core::Uuid, core::Value> items;
    std::optional<core::Value> store;
    e::capture::Frontier frontier;

    friend bool operator==(const State &, const State &) = default;
};

using States = std::map<core::Uuid, State>;

// The causal frontier is invisible to ordinary reads, yet later merges use it.
States states(const Place &place, core::Uuid kind) {
    States result;
    auto opened = s::open(place.path);
    auto root = opened.storage->get_handle("main");
    std::vector<core::Handle> pending{root};
    while (!pending.empty()) {
        auto handle = pending.back();
        pending.pop_back();
        State state{handle.version(), {}, handle.try_get_store("value"), {}};
        auto found = handle.instances_of(kind);
        while (const auto item = found.next()) {
            state.items.emplace(item->instance_uuid(), handle.get(item->instance_uuid(), "payload", none));
        }
        result.emplace(handle.uuid(), std::move(state));
        for (auto &child : handle.children()) {
            pending.push_back(child);
        }
    }
    const auto process = std::make_shared<const f::SystemProcess>();
    const auto selected = place.selection();
    const auto main = selected.root_journal().header;
    auto native = Open::open({place.folder(), main.database, selected.naming_stem(), main.unit,
                              process, {}, {}, s::Access::read_only, {}, {}, {}});
    for (auto &[id, state] : result) {
        auto view = native.factory.open(id).latest_checked();
        state.frontier = e::UnitMetadata<Native>::frontier(view);
    }
    return result;
}

struct Model {
    s::OpenedDatabase opened;
    core::Handle root;
    core::Uuid kind;

    explicit Model(const Place &place)
        : opened(s::create(place.path, c::DatabaseStem::from_text("deletion"))),
          root(opened.storage->get_handle("main")) {
        root.start_transaction();
        const auto property = root.create_instance(
            core::builtins::property_id, "payload",
            {{"property_type", none, core::Value::string("unknown")},
             {"required", none, core::Value::boolean(false)}});
        kind = root.create_instance(core::builtins::concept_id, "Thing");
        root.set(kind, "properties", core::Key::text("payload"), core::Value::reference(property));
        root.commit();
    }

    core::Uuid add(core::Handle &handle, const char *text) {
        handle.start_transaction();
        const auto item = handle.create_instance(kind, "");
        handle.set(item, "payload", none, core::Value::string(text));
        handle.commit();
        return item;
    }

    void remove(core::Uuid id) {
        const auto result = opened.storage->delete_handle(id);
        require(result.state == s::HandleState::deleted, "an unused handle kept waiting");
        const auto again = opened.storage->delete_handle(id);
        require(again.operation == result.operation && again.state == s::HandleState::deleted,
                "a repeated deletion changed its outcome");
    }
};

// Build the same catalog twice from one script. The first copy records what
// survivors hold; removal, reopening and a journal rebuild must not change it.
void survives(const Place &place, core::Uuid kind, States expected,
              const std::vector<core::Uuid> &deleted) {
    for (const auto id : deleted) {
        require(place.files(id) == 0, "a deleted handle left files behind");
        expected.erase(id);
    }
    fixture_phase = "reopen survivors";
    require(states(place, kind) == expected, "deletion changed a survivor");
    fixture_phase = "rebuild survivors from journals";
    place.drop_derived();
    require(states(place, kind) == expected, "rebuild after deletion changed a survivor");
    auto reader = s::open(place.path, s::Access::read_only);
    for (const auto id : deleted) {
        require(reader.storage->handle_state(id) == s::HandleState::deleted,
                "Main forgot a deleted handle");
        try {
            static_cast<void>(reader.storage->get_handle("main").child_by_id(id));
            throw std::runtime_error("a deleted handle was admitted");
        } catch (const s::DatabaseRefused &error) {
            require(error.reason() == s::Refusal::handle_deleted, "wrong lookup refusal");
        } catch (const core::KeyError &) {
            // Main never had this handle as its own child.
        }
    }
    require(reader.storage->pending_deletions().empty(), "a finished deletion is still pending");
    require(reader.storage->audit_structural_bindings().missing.empty(),
            "the audit needs a deleted handle");
}

void remove_unused() {
    Place place;
    core::Uuid gone, kept, kind;
    States before;
    {
        Model model(place);
        kind = model.kind;
        auto first = std::optional(model.root.create_handle(overlay_mode));
        auto second = std::optional(model.root.create_handle(copy_mode));
        gone = first->uuid();
        kept = second->uuid();
        model.add(*first, "discarded");
        model.add(*second, "kept");
        require(model.opened.storage->handle_state(gone) == s::HandleState::active &&
                    model.opened.storage->handle_state(model.root.uuid()) ==
                        s::HandleState::active &&
                    model.opened.storage->handle_state(s::SystemUuidSource{}.next()) ==
                        s::HandleState::unknown,
                "wrong state before deletion");
        require(model.opened.storage->unused_handles().empty(), "an open handle looked unused");
    }
    before = states(place, kind);
    {
        auto opened = s::open(place.path);
        auto unused = opened.storage->unused_handles();
        std::ranges::sort(unused);
        std::vector wanted{gone, kept};
        std::ranges::sort(wanted);
        require(unused == wanted, "closed children were not reported as unused");
        require(place.files(gone) > 1, "fixture has no files to remove");
        require(opened.storage->delete_handle(gone).state == s::HandleState::deleted,
                "an unused handle kept waiting");
        require(opened.storage->unused_handles() == std::vector{kept},
                "a deleted handle was reported as unused");
        // Labels come from birth order, which deletion must not reuse.
        auto root = opened.storage->get_handle("main");
        require(root.children().size() == 1, "wrong children after deletion");
    }
    survives(place, kind, before, {gone});
    auto opened = s::open(place.path);
    auto root = opened.storage->get_handle("main");
    static_cast<void>(root.create_handle(overlay_mode));
    require(root.children().size() == 2, "Main cannot create after a deletion");
}

void remove_merged() {
    Place place;
    core::Uuid child_id, kind;
    States before;
    {
        Model model(place);
        kind = model.kind;
        auto child = std::optional(model.root.create_handle(overlay_mode));
        child_id = child->uuid();
        model.add(*child, "merged once");
        child->merge_all_to_parent();
        model.add(model.root, "between");
        model.add(*child, "merged twice");
        child->merge_all_to_parent();
        model.add(*child, "never merged");
    }
    before = states(place, kind);
    require(before.at(before.begin()->first).items.size() >= 3, "fixture merged nothing");
    {
        auto opened = s::open(place.path);
        require(opened.storage->delete_handle(child_id).state == s::HandleState::deleted,
                "a merged handle kept waiting");
    }
    survives(place, kind, before, {child_id});
}

// A leaf is merged up two levels, so Main's evidence for the middle handle
// includes what that handle had already learned from the leaf.
void remove_emptied_parent() {
    Place place;
    core::Uuid middle_id, leaf_id, kind;
    States before;
    {
        Model model(place);
        kind = model.kind;
        auto middle = std::optional(model.root.create_handle(overlay_mode));
        auto leaf = std::optional(middle->create_handle(overlay_mode));
        middle_id = middle->uuid();
        leaf_id = leaf->uuid();
        model.add(*leaf, "from the leaf");
        leaf->merge_all_to_parent();
        model.add(*middle, "from the middle");
        middle->merge_all_to_parent();
    }
    before = states(place, kind);
    {
        auto opened = s::open(place.path);
        try {
            opened.storage->delete_handle(middle_id);
            throw std::runtime_error("deleted a handle with a live child");
        } catch (const s::HandleHasChildren &error) {
            require(error.children() == std::vector{leaf_id} &&
                        error.reason() == s::Refusal::handle_has_children,
                    "refusal did not name the child");
        }
        require(opened.storage->delete_handle(leaf_id).state == s::HandleState::deleted,
                "the leaf kept waiting");
    }
    auto expected = before;
    expected.erase(leaf_id);
    fixture_phase = "rebuild the middle without its leaf";
    place.drop_derived();
    require(states(place, kind) == expected, "the middle needed its deleted leaf");
    {
        auto opened = s::open(place.path);
        require(opened.storage->delete_handle(middle_id).state == s::HandleState::deleted,
                "the emptied parent kept waiting");
    }
    survives(place, kind, before, {leaf_id, middle_id});
}

// The child has two parents. The survivor's journal still holds the child's
// birth and a merge, and both name the second, deleted parent.
void remove_second_parent() {
    Place place;
    core::Uuid kept_id, second_id, child_id, kind;
    States before;
    {
        Model model(place);
        kind = model.kind;
        auto kept = std::optional(model.root.create_handle(overlay_mode));
        auto second = std::optional(model.root.create_handle(overlay_mode));
        model.add(*second, "known to the second parent");
        auto child = std::optional(kept->create_handle({{*kept, overlay_mode}, {*second, overlay_mode}}));
        kept_id = kept->uuid();
        second_id = second->uuid();
        child_id = child->uuid();
        model.add(*child, "merged into the survivor");
        child->merge_all_to_parent(*kept);
        model.add(*second, "later");
        model.add(*child, "merged again");
        child->merge_all_to_parent(*kept);
    }
    before = states(place, kind);
    {
        auto opened = s::open(place.path);
        auto &storage = *opened.storage;
        try {
            storage.delete_handle(second_id);
            throw std::runtime_error("deleted a secondary parent in use");
        } catch (const s::HandleHasChildren &) {
        }
        require(storage.delete_handle(child_id).state == s::HandleState::deleted &&
                    storage.delete_handle(second_id).state == s::HandleState::deleted,
                "an unused handle kept waiting");
    }
    survives(place, kind, before, {child_id, second_id});
}

void wait_for_readers() {
    Place place;
    Model model(place);
    auto child = std::optional(model.root.create_handle(overlay_mode));
    const auto id = child->uuid();
    model.add(*child, "held");
    child->merge_all_to_parent();
    auto other = s::open(place.path);
    auto held = std::optional(other.storage->get_handle("main").child_by_id(id).snapshot());
    child.reset();
    fixture_phase = "wait for a snapshot in another session";
    auto &storage = *model.opened.storage;
    const auto result = storage.delete_handle(id);
    require(result.state == s::HandleState::waiting && place.files(id) > 1,
            "removed files under a reader");
    require(storage.handle_state(id) == s::HandleState::waiting &&
                storage.pending_deletions() == std::map{std::pair{id, result.operation}},
            "a waiting deletion was not reported");
    fixture_phase = "finish without another request";
    held.reset();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (storage.handle_state(id) != s::HandleState::deleted) {
        require(std::chrono::steady_clock::now() < deadline, "the session never finished");
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    require(place.files(id) == 0, "a finished deletion left files behind");
}

// Files can be restored by a crash, a sync tool or an interrupted removal.
void sweep_leftovers() {
    Place place;
    core::Uuid id, kind;
    States before;
    {
        Model model(place);
        kind = model.kind;
        auto child = std::optional(model.root.create_handle(overlay_mode));
        id = child->uuid();
        model.add(*child, "merged");
        child->merge_all_to_parent();
    }
    before = states(place, kind);
    Place saved;
    std::filesystem::copy(place.path, saved.path,
                          std::filesystem::copy_options::recursive |
                              std::filesystem::copy_options::overwrite_existing);
    {
        auto opened = s::open(place.path);
        require(opened.storage->delete_handle(id).state == s::HandleState::deleted,
                "an unused handle kept waiting");
    }
    const auto selected = saved.selection();
    for (const auto role : {c::FileRole::unit_segment, c::FileRole::unit_journal}) {
        fixture_phase = "ignore and sweep one kind of leftover";
        for (const auto &file : selected.database().files()) {
            if (file.header.unit.uuid() == id && file.header.role == role) {
                const auto name = std::filesystem::path(file.name.native());
                std::filesystem::copy_file(saved.path / ".gyldan" / name,
                                           place.path / ".gyldan" / name);
            }
        }
        require(place.files(id) != 0, "fixture restored nothing");
        {
            auto reader = s::open(place.path, s::Access::read_only);
            require(reader.storage->handle_state(id) == s::HandleState::waiting &&
                        reader.storage->get_handle("main").children().empty(),
                    "a leftover revived a deleted handle");
        }
        static_cast<void>(s::open(place.path));
        require(place.files(id) == 0, "a writable open kept a leftover");
    }
    survives(place, kind, before, {id});
}

void continue_after_deletion() {
    Place place;
    core::Uuid kind;
    States before;
    std::vector<core::Uuid> deleted;
    {
        Model model(place);
        kind = model.kind;
        for (int round = 0; round < 4; ++round) {
            auto child = std::optional(model.root.create_handle(round % 2 ? copy_mode : overlay_mode));
            deleted.push_back(child->uuid());
            model.add(*child, "merged and discarded");
            child->merge_all_to_parent();
            child.reset();
            model.remove(deleted.back());
        }
        auto last = model.root.create_handle(overlay_mode);
        model.add(last, "after the deletions");
        last.merge_all_to_parent();
    }
    before = states(place, kind);
    survives(place, kind, before, deleted);
}
// Takes the structural lock as soon as a publication becomes visible, so the
// publisher cannot record its outcome in Main.
struct Interrupt {
    struct State {
        std::function<void()> action;
    };
    std::shared_ptr<State> state = std::make_shared<State>();

    void reached(s::Point point, s::UnitId) const {
        if (point == s::Point::state_visible && state->action) {
            std::exchange(state->action, {})();
        }
    }
};

void unsettled_publications() {
    using Watched = s::NativeOpen<m::MappedTraits<>, f::SystemProcess, Interrupt>;
    Place place;
    core::Uuid kind, merged, born;
    {
        Model model(place);
        kind = model.kind;
        auto child = model.root.create_handle(overlay_mode);
        merged = child.uuid();
        model.add(child, "kept");
    }
    {
        const auto process = std::make_shared<const f::SystemProcess>();
        const auto selected = place.selection();
        const auto main = selected.root_journal().header;
        Interrupt interrupt;
        Watched::Context context{place.folder(), main.database, selected.naming_stem(), main.unit,
                                 process, {}, {}, s::Access::read_write, {}, {}, {}};
        context.observer = interrupt;
        auto native = Watched::open(std::move(context));
        auto session = native.engine.open(
            f::SystemUuidSource{},
            s::JournalRouter(
                [factory = native.factory](core::Uuid unit) { return factory.journal_binding(unit); },
                s::SessionJournalSink{native.factory.control()}));
        const Watched::AuthorityType authority(place.folder(), *process);
        const auto interrupted = [&](auto action) {
            std::optional<Watched::AuthorityType::Lease> held;
            interrupt.state->action = [&] { held = authority.structural(main.database); };
            action();
            require(held && native.factory.structural_journal().inspect().pending().size() == 1,
                    "the publication was not interrupted");
        };
        auto root = session->get_handle("main");
        fixture_phase = "delete after an interrupted merge";
        interrupted([&] { root.child_by_id(merged).merge_all_to_parent(); });
        static_cast<void>(native.factory.mark_deleted(merged));
        fixture_phase = "delete after an interrupted birth";
        interrupted([&] { born = root.create_handle(overlay_mode).uuid(); });
        static_cast<void>(native.factory.mark_deleted(born));
        require(native.factory.structural_journal().inspect().pending().empty(),
                "deletion left a publication unsettled");
    }
    // The next writable open finishes both.
    static_cast<void>(s::open(place.path));
    const auto after = states(place, kind);
    require(after.size() == 1 && after.begin()->second.items.size() == 1,
            "an interrupted merge lost its value");
    survives(place, kind, after, {merged, born});
}

// Another operation can hold a needed lock for a moment. That refusal is
// ordinary contention, and the caller tries again.
template <class Action> bool settles(Action action) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    for (;;) {
        try {
            action();
            return true;
        } catch (const core::WriterBusy &) {
        } catch (const s::HandleHasChildren &) {
            return false;
        } catch (const s::DatabaseRefused &error) {
            if (error.reason() == s::Refusal::handle_deleted) {
                return false;
            }
            if (error.reason() != s::Refusal::busy) {
                throw;
            }
        }
        require(std::chrono::steady_clock::now() < deadline, "contention never ended");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

void competing_sessions() {
    Place place;
    core::Uuid kind;
    std::vector<core::Uuid> deleted;
    {
        Model model(place);
        kind = model.kind;
        for (int round = 0; round < 9; ++round) {
            fixture_phase = round % 3 == 0   ? "two sessions delete one handle"
                            : round % 3 == 1 ? "delete against merge"
                                             : "delete against birth";
            auto child = std::optional(model.root.create_handle(overlay_mode));
            const auto id = child->uuid();
            model.add(*child, "contended");
            child.reset();
            auto rival = s::open(place.path);
            std::optional<core::Uuid> first, second;
            std::exception_ptr failure;
            bool acted = false;
            std::thread other([&] {
                try {
                    if (round % 3 == 0) {
                        settles([&] { second = rival.storage->delete_handle(id).operation; });
                        return;
                    }
                    acted = settles([&] {
                        auto target = rival.storage->get_handle("main").child_by_id(id);
                        if (round % 3 == 1) {
                            target.merge_all_to_parent();
                        } else {
                            static_cast<void>(target.create_handle(overlay_mode));
                        }
                    });
                } catch (...) {
                    failure = std::current_exception();
                }
            });
            std::exception_ptr own;
            try {
                settles([&] { first = model.opened.storage->delete_handle(id).operation; });
            } catch (...) {
                own = std::current_exception();
            }
            other.join();
            for (const auto &error : {failure, own}) {
                if (error) {
                    std::rethrow_exception(error);
                }
            }
            if (round % 3 == 0) {
                require(first && first == second, "two deletions of one handle disagreed");
            }
            if (round % 3 == 2) {
                require(first.has_value() != acted, "a deleted handle gained a child");
            }
            if (first) {
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
                while (model.opened.storage->handle_state(id) != s::HandleState::deleted) {
                    require(std::chrono::steady_clock::now() < deadline, "the race never finished");
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                }
                deleted.push_back(id);
            }
        }
    }
    require(deleted.size() >= 3, "no contended deletion succeeded");
    const auto before = states(place, kind);
    survives(place, kind, before, deleted);
}
} // namespace

int main() {
    struct Case {
        const char *name;
        void (*run)();
    };

    const Case cases[]{{"unused child", remove_unused},
                       {"merged child", remove_merged},
                       {"emptied parent", remove_emptied_parent},
                       {"second parent", remove_second_parent},
                       {"open reader", wait_for_readers},
                       {"leftover files", sweep_leftovers},
                       {"repeated use", continue_after_deletion},
                       {"unsettled publications", unsettled_publications},
                       {"competing sessions", competing_sessions}};
    int failures = 0;
    for (const auto &item : cases) {
        fixture_phase = "starting";
        try {
            item.run();
        } catch (const std::exception &error) {
            std::cerr << item.name << " (" << fixture_phase << "): " << error.what() << '\n';
            ++failures;
        }
    }
    return failures == 0 ? 0 : 1;
}
