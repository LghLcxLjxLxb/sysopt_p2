#include "xobo/Instrumentation/IcallLbrReuseMode.hpp"

#include <cstdlib>
#include <iostream>
#include <limits>
#include <string>

namespace {

bool expect(bool condition, const char *message) {
    if (condition) return true;
    std::cerr << message << '\n';
    return false;
}

}  // namespace

int main() {
    const std::string profile = "/tmp/lbr_indirect_call_site_targets.txt";

    const xobo::IcallTopKSetting absent = xobo::parse_icall_topk(nullptr);
    if (!expect(!absent.specified && absent.valid,
                "an absent TOPK must not request automatic LBR reuse")) {
        return EXIT_FAILURE;
    }

    const xobo::IcallTopKSetting zero = xobo::parse_icall_topk("0");
    const xobo::IcallLbrReuseDecision baseline =
        xobo::decide_icall_lbr_reuse(true, zero, profile, true);
    if (!expect(baseline.status == xobo::IcallLbrReuseStatus::Disabled,
                "TOPK=0 must remain a no-trampoline baseline")) {
        return EXIT_FAILURE;
    }

    const xobo::IcallTopKSetting top100 = xobo::parse_icall_topk("100");
    const xobo::IcallLbrReuseDecision enabled =
        xobo::decide_icall_lbr_reuse(true, top100, profile, true);
    if (!expect(enabled.status == xobo::IcallLbrReuseStatus::Enabled &&
                    enabled.profile_path == profile &&
                    enabled.topk == 100 &&
                    enabled.max_targets_per_site == 2 &&
                    !enabled.long_sites_only &&
                    !enabled.use_global_hash_fallback,
                "reuse + positive TOPK + LBR profile must enable the simplified mode")) {
        return EXIT_FAILURE;
    }

    const xobo::IcallLbrReuseDecision fresh_run =
        xobo::decide_icall_lbr_reuse(false, top100, profile, true);
    if (!expect(fresh_run.status == xobo::IcallLbrReuseStatus::Disabled,
                "a fresh profiling/BOLT run must not auto-install the reuse cache")) {
        return EXIT_FAILURE;
    }

    const xobo::IcallLbrReuseDecision missing =
        xobo::decide_icall_lbr_reuse(true, top100, profile, false);
    if (!expect(missing.status == xobo::IcallLbrReuseStatus::MissingProfile,
                "a requested reuse optimization must reject a missing LBR profile")) {
        return EXIT_FAILURE;
    }

    for (const char *invalid : {"", "-1", "12x"}) {
        const xobo::IcallTopKSetting parsed = xobo::parse_icall_topk(invalid);
        if (!expect(parsed.specified && !parsed.valid,
                    "malformed TOPK must not silently become unlimited")) {
            return EXIT_FAILURE;
        }
    }

    const std::string overflow =
        std::to_string(std::numeric_limits<size_t>::max()) + "0";
    if (!expect(!xobo::parse_icall_topk(overflow.c_str()).valid,
                "overflowing TOPK must be rejected")) {
        return EXIT_FAILURE;
    }

    if (!expect(xobo::icall_lbr_reuse_site_eligible(2, true) &&
                    xobo::icall_lbr_reuse_site_eligible(4, true) &&
                    xobo::icall_lbr_reuse_site_eligible(5, true) &&
                    !xobo::icall_lbr_reuse_site_eligible(1, true) &&
                    !xobo::icall_lbr_reuse_site_eligible(6, false),
                "automatic reuse must select mapped long or short sites with at least 2 bytes")) {
        return EXIT_FAILURE;
    }

    return EXIT_SUCCESS;
}
