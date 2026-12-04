#pragma once

#include <filesystem>
#include <stdexcept>
#include <string>

namespace xobo {

inline std::filesystem::path select_config_path(
    const char *explicit_config,
    const std::filesystem::path &current_directory_config,
    const std::filesystem::path &source_config) {
    if (explicit_config != nullptr && explicit_config[0] != '\0') {
        const std::filesystem::path selected(explicit_config);
        if (!std::filesystem::is_regular_file(selected)) {
            throw std::runtime_error("XOBO_CONFIG does not name a readable configuration file: " +
                                     selected.string());
        }
        return selected;
    }
    if (std::filesystem::is_regular_file(current_directory_config)) {
        return current_directory_config;
    }
    if (std::filesystem::is_regular_file(source_config)) {
        return source_config;
    }
    throw std::runtime_error("cannot find config.json");
}

}  // namespace xobo
