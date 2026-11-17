// POSIX process scaffolding is confined to this native test source.
#include <filesystem>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <sys/wait.h>
#include <unistd.h>
#include <gyldan/shared/shared.h>

int shared_native_process_fork(const std::filesystem::path &at) {
    namespace s = gyldan::shared;
    namespace core = gyldan::core;
    std::optional<s::OpenedDatabase> opened(s::open(at));
    std::optional<core::Handle> root(opened->storage->get_handle("main"));
    root->start_transaction();
    root->set_store("value", core::Key::none(), core::Value::string("fork private"));
    const auto child = ::fork();
    if (child < 0) {
        throw std::runtime_error("fork failed");
    }
    if (child == 0) {
        int status = 0;
        try {
            bool inherited = false;
            try {
                static_cast<void>(root->uuid());
            } catch (const core::StateError &error) {
                inherited = error.reason() == core::StateFault::forked_session;
            }
            if (!inherited) {
                status = 10;
            }
            bool rollback_refused = false;
            try {
                root->rollback();
            } catch (const core::StateError &error) {
                rollback_refused = error.reason() == core::StateFault::forked_session;
            }
            if (!rollback_refused) {
                status = 11;
            }
            bool conversion_refused = false;
            try {
                static_cast<void>(std::move(*opened->storage).into_core());
            } catch (const s::StateError &error) {
                conversion_refused = error.reason() == s::StateFault::forked_session;
            }
            if (!conversion_refused) {
                status = 14;
            }
            // Exercise inherited destruction before trying a new child-owned
            // public session. It must not abort/unlock the parent's attempt.
            root.reset();
            opened.reset();
            auto fresh = s::open(at);
            auto rival = fresh.storage->get_handle("main");
            bool busy = false;
            try {
                rival.start_transaction();
            } catch (const core::WriterBusy &) {
                busy = true;
            }
            if (!busy || rival.try_get_store("value") != core::Value::string("published")) {
                status = 12;
            }
        } catch (const std::exception &error) {
            std::cerr << "fork child: " << error.what() << '\n';
            status = 13;
        }
        ::_exit(status);
    }
    int status = 0;
    if (::waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        throw std::runtime_error("forked Shared child failed process/cleanup isolation");
    }
    root->rollback();
    if (root->try_get_store("value") != core::Value::string("published")) {
        throw std::runtime_error("child cleanup changed parent state");
    }
    return 0;
}
