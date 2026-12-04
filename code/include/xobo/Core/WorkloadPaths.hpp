#pragma once

#include <filesystem>

namespace xobo {

inline std::filesystem::path benchmark_output_path(
    const std::filesystem::path &results_dir) {
    return results_dir.empty() ? std::filesystem::path("benchmark_output.txt")
                               : results_dir / "benchmark_output.txt";
}

inline std::filesystem::path debug_log_path(
    const std::filesystem::path &results_dir) {
    return results_dir.empty() ? std::filesystem::path("debug.log")
                               : results_dir / "debug.log";
}

}  // namespace xobo
