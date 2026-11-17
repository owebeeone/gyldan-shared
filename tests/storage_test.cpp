#include <iostream>
#include <stdexcept>
#include <gyldan/shared/storage.h>

namespace {
namespace s = gyldan::shared;
namespace core = gyldan::core;

void require(bool value, const char *message) {
    if (!value) {
        throw std::runtime_error(message);
    }
}

struct State {
    bool dead = false;
    unsigned lookups = 0;
};

class Provider final : public core::StorageProvider<> {
    std::shared_ptr<State> state_;

  public:
    explicit Provider(std::shared_ptr<State> state) : state_(std::move(state)) {}

    ~Provider() override {
        state_->dead = true;
    }

    core::Handle get_handle(std::string_view) override {
        ++state_->lookups;
        throw core::KeyError(core::KeyFault::unknown_instance);
    }

    core::TransactionOutcome transaction_outcome(const core::Uuid &,
                                                 const core::Uuid &) const override {
        return core::TransactionOutcome::unknown();
    }
};

void provider_ownership_and_diagnostics() {
    const auto id = core::Uuid::parse("00000000-0000-4000-8000-000000000001");
    auto state = std::make_shared<State>();
    auto lifetime = std::make_shared<unsigned>(0);
    std::weak_ptr<unsigned> weak = lifetime;
    s::Storage::Services services;
    services.check = [lifetime] { ++*lifetime; };
    services.opened = [id] {
        return std::vector{s::UnitOpened{s::UnitId::from_uuid(id), s::Opened::as_found}};
    };
    services.outcome = [](const auto &, const auto &) {
        return core::TransactionOutcome::committed(core::ChangeNumber::first());
    };
    const auto background = std::make_exception_ptr(std::runtime_error("background seal failure"));
    services.sealing_failures = [id, background] {
        return std::vector{s::SealingFailure{s::UnitId::from_uuid(id),
                                             s::SealingStage::file_protection, background}};
    };
    auto storage = std::make_unique<s::Storage>(
        std::make_unique<core::Storage>(std::make_shared<Provider>(state)), std::move(services));
    // A moved-from std::function may retain its target on some standard
    // libraries. Remove this fixture's own callbacks before checking that
    // the extracted Core value is the only remaining services owner.
    services = {};
    lifetime.reset();
    require(storage->opened().size() == 1 && !weak.expired(),
            "public facade lost diagnostics lifetime");
    require(storage->transaction_outcome(id, id).change() == core::ChangeNumber::first(),
            "native outcome service was bypassed");
    const auto failures = storage->sealing_failures();
    require(failures.size() == 1 && failures.front().cause == background &&
                failures.front().stage == s::SealingStage::file_protection,
            "background diagnostics changed the committed outcome service");
    auto core_storage = std::move(*storage).into_core();
    storage.reset();
    require(!state->dead && !weak.expired(),
            "taking Core storage dropped native session resources");
    require(core_storage->transaction_outcome(id, id).status() ==
                core::TransactionStatus::committed,
            "Core facade lost native outcome service");
    core_storage.reset();
    require(state->dead && weak.expired(), "Core facade retained resources after its owner ended");
}

void refusal_precedes_engine_entry() {
    auto state = std::make_shared<State>();
    s::Storage::Services services;
    services.check_new_handle = [] {
        throw core::StateError(core::StateFault::stale_after_io_failure);
    };
    s::Storage storage(std::make_unique<core::Storage>(std::make_shared<Provider>(state)),
                       std::move(services));
    bool refused = false;
    try {
        static_cast<void>(storage.get_handle("main"));
    } catch (const core::StateError &error) {
        refused = error.reason() == core::StateFault::stale_after_io_failure;
    }
    require(refused && state->lookups == 0, "stale factory entered Engine before refusal");
    auto core_storage = std::move(storage).into_core();
    refused = false;
    try {
        static_cast<void>(storage.opened());
    } catch (const core::StateError &error) {
        refused = error.reason() == core::StateFault::closed_handle;
    }
    require(refused, "moved-from facade remained usable");
}

void core_conversions_check_process_before_transferring_ownership() {
    auto state = std::make_shared<State>();
    bool inherited = true;
    s::Storage::Services services;
    services.check = [&] {
        if (inherited) {
            throw s::StateError(s::StateFault::forked_session);
        }
    };
    s::Storage storage(std::make_unique<core::Storage>(std::make_shared<Provider>(state)),
                       std::move(services));
    const auto refuses = [](auto &&call) {
        try {
            call();
        } catch (const s::StateError &error) {
            return error.reason() == s::StateFault::forked_session;
        }
        return false;
    };
    require(refuses([&] { static_cast<void>(storage.as_core()); }) &&
                refuses([&] { static_cast<void>(std::as_const(storage).as_core()); }) &&
                refuses([&] { static_cast<void>(std::move(storage).into_core()); }),
            "inherited facade converted or transferred its Core storage");
    require(!state->dead && state->lookups == 0, "refused conversion entered or destroyed Engine");
    inherited = false;
    auto *original = &storage.as_core();
    auto retained = std::move(storage).into_core();
    require(retained.get() == original, "refused ownership transfer lost the original Core value");
}
} // namespace

int main() {
    try {
        provider_ownership_and_diagnostics();
        refusal_precedes_engine_entry();
        core_conversions_check_process_before_transferring_ownership();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
