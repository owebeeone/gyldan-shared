#include <filesystem>
#include <iostream>

int shared_native_process_fork(const std::filesystem::path &) {
    std::cerr << "POSIX fork is not available on this test platform\n";
    return 77;
}
