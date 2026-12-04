#include "xobo/Core/ConfigPath.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <unistd.h>

namespace fs = std::filesystem;

int main() {
    const fs::path root = fs::temp_directory_path() /
                          ("xobo-config-path-test-" + std::to_string(getpid()));
    fs::create_directories(root / "cwd");
    fs::create_directories(root / "source");
    const fs::path explicit_config = root / "explicit.json";
    const fs::path cwd_config = root / "cwd" / "config.json";
    const fs::path source_config = root / "source" / "config.json";
    std::ofstream(explicit_config) << "{}\n";
    std::ofstream(cwd_config) << "{}\n";
    std::ofstream(source_config) << "{}\n";

    if (xobo::select_config_path(explicit_config.c_str(), cwd_config, source_config) !=
        explicit_config) {
        std::cerr << "explicit XOBO_CONFIG must take precedence\n";
        return EXIT_FAILURE;
    }
    if (xobo::select_config_path(nullptr, cwd_config, source_config) != cwd_config) {
        std::cerr << "current-directory config must remain the first fallback\n";
        return EXIT_FAILURE;
    }
    fs::remove(cwd_config);
    if (xobo::select_config_path("", cwd_config, source_config) != source_config) {
        std::cerr << "source config must remain the final fallback\n";
        return EXIT_FAILURE;
    }

    bool rejected_missing_explicit = false;
    try {
        (void)xobo::select_config_path((root / "missing.json").c_str(),
                                       cwd_config,
                                       source_config);
    } catch (const std::runtime_error &error) {
        rejected_missing_explicit =
            std::string(error.what()).find("missing.json") != std::string::npos;
    }
    fs::remove_all(root);
    if (!rejected_missing_explicit) {
        std::cerr << "missing explicit config must fail with its path\n";
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}
