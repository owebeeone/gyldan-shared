#include <iostream>
#include <stdexcept>
#include <gyldan/shared/session.h>

namespace {
using namespace gyldan;

void require(bool accepted, const char *message) {
    if (!accepted) {
        throw std::runtime_error(message);
    }
}

template <class Error, class Call> void refuses(Call &&call) {
    try {
        call();
    } catch (const Error &) {
        return;
    }
    throw std::runtime_error("expected named refusal");
}

void retained_reads_and_permanent_staleness() {
    auto process = std::make_shared<files::FixedProcess>(files::FixedProcess::identified_by(
        base::Uuid::parse("00000000-0000-4000-8000-000000000001")));
    auto control = std::make_shared<shared::SessionControl<files::FixedProcess>>(
        shared::Access::read_write, process);
    const auto retained = control->guard(shared::ViewUse::retained);
    const auto current = control->guard(shared::ViewUse::current);
    control->check_write();
    control->mark_stale();
    retained->check();
    refuses<core::StateError>([&] { current->check(); });
    refuses<core::StateError>([&] { control->check_write(); });
    refuses<core::StateError>([&] { control->check_new_handle(); });
    control->mark_replaced();
    require(control->phase() == shared::SessionPhase::stale_after_io_failure,
            "replacement revived stale state");
    control->close();
    control->mark_stale();
    require(control->phase() == shared::SessionPhase::closed, "late failure revived closed state");
    refuses<core::StateError>([&] { retained->check(); });
}

void readonly_replacement_and_fork() {
    auto process = std::make_shared<files::FixedProcess>(files::FixedProcess::identified_by(
        base::Uuid::parse("00000000-0000-4000-8000-000000000001")));
    auto control = std::make_shared<shared::SessionControl<files::FixedProcess>>(
        shared::Access::read_only, process);
    control->check_read();
    refuses<core::StateError>([&] { control->check_write(); });
    const auto retained = control->guard();
    control->mark_replaced();
    refuses<shared::DatabaseRefused>([&] { control->check_read(); });
    retained->check();
    process->set(files::FixedProcess::identified_by(
                     base::Uuid::parse("00000000-0000-4000-8000-000000000002"))
                     .current());
    refuses<core::StateError>([&] { retained->check(); });
    refuses<core::StateError>([&] { static_cast<void>(control->phase()); });
    refuses<core::StateError>([&] { control->close(); });
}
} // namespace

int main() {
    try {
        retained_reads_and_permanent_staleness();
        readonly_replacement_and_fork();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
