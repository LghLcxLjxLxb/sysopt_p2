#include <cstdlib>
#include <exception>
#include <string>

#include "xobo/Analysis/Benchmark.hpp"
#include "xobo/Core/Runtime.hpp"
#include "xobo/Utils/Utils.hpp"

int main() {
    try {
        const auto &env = xobo::RuntimeEnvironment::instance();
        Optimizer(env).run_perf_script();
    } catch (const std::exception &e) {
        XOBO_ERROR("Error: " + std::string(e.what()));
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}
