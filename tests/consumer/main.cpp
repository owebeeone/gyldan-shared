#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <gyldan/shared/shared.h>

bool other(const std::filesystem::path &missing);

int main() {
    namespace s = gyldan::shared;
    try {
        // This consumer owns no fixture directories. Both installed and source
        // builds exercise native exports without requiring durable creation.
        const auto missing = std::filesystem::temp_directory_path() /
                             ("gyldan-shared-consumer-" + s::SystemUuidSource{}.next().text());
        if (std::filesystem::exists(missing)) {
            throw std::runtime_error("consumer path already exists");
        }
        if (!s::list(missing).empty()) {
            throw std::runtime_error("missing folder listed a database");
        }
        bool refused = false;
        try {
            static_cast<void>(s::open(missing, s::Access::read_only));
        } catch (const s::DatabaseRefused &error) {
            refused = error.reason() == s::Refusal::no_database;
        }
        if (!refused || !other(missing) || std::filesystem::exists(missing)) {
            throw std::runtime_error(
                "public consumer refusal changed the filesystem or its named error");
        }
        return 0;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
