#include <cassert>
#include <filesystem>

#include "xobo/Core/WorkloadPaths.hpp"

int main() {
    const std::filesystem::path mysql_results = "/tmp/xobo-results/mysql";
    const std::filesystem::path postgres_results = "/tmp/xobo-results/postgres";

    assert(xobo::benchmark_output_path(mysql_results) ==
           mysql_results / "benchmark_output.txt");
    assert(xobo::debug_log_path(mysql_results) == mysql_results / "debug.log");
    assert(xobo::benchmark_output_path(mysql_results) !=
           xobo::benchmark_output_path(postgres_results));

    // An omitted results directory preserves the historical build-directory output.
    assert(xobo::benchmark_output_path({}) ==
           std::filesystem::path("benchmark_output.txt"));
    return 0;
}
