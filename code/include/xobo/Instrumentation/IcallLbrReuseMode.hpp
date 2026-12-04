#pragma once

#include <charconv>
#include <cstddef>
#include <limits>
#include <string>

namespace xobo {

struct IcallTopKSetting {
    bool specified = false;
    bool valid = true;
    size_t value = std::numeric_limits<size_t>::max();
};

inline IcallTopKSetting parse_icall_topk(const char *text) {
    IcallTopKSetting setting;
    if (text == nullptr) return setting;

    setting.specified = true;
    if (*text == '\0' || *text == '-') {
        setting.valid = false;
        return setting;
    }

    size_t value = 0;
    const char *end = text;
    while (*end != '\0') ++end;
    const std::from_chars_result parsed = std::from_chars(text, end, value, 10);
    if (parsed.ec != std::errc{} || parsed.ptr != end) {
        setting.valid = false;
        return setting;
    }

    setting.value = value;
    return setting;
}

enum class IcallLbrReuseStatus {
    Disabled,
    Enabled,
    MissingProfile,
    InvalidTopK,
};

struct IcallLbrReuseDecision {
    IcallLbrReuseStatus status = IcallLbrReuseStatus::Disabled;
    std::string profile_path;
    size_t topk = 0;
    size_t max_targets_per_site = 0;
    bool long_sites_only = false;
    bool use_global_hash_fallback = true;
};

inline IcallLbrReuseDecision decide_icall_lbr_reuse(
    bool reuse_bolt,
    const IcallTopKSetting &topk,
    const std::string &profile_path,
    bool profile_exists) {
    IcallLbrReuseDecision decision;
    if (!reuse_bolt || !topk.specified) return decision;
    if (!topk.valid) {
        decision.status = IcallLbrReuseStatus::InvalidTopK;
        return decision;
    }
    if (topk.value == 0) return decision;
    if (!profile_exists) {
        decision.status = IcallLbrReuseStatus::MissingProfile;
        decision.profile_path = profile_path;
        decision.topk = topk.value;
        return decision;
    }

    decision.status = IcallLbrReuseStatus::Enabled;
    decision.profile_path = profile_path;
    decision.topk = topk.value;
    decision.max_targets_per_site = 2;
    decision.long_sites_only = false;
    decision.use_global_hash_fallback = false;
    return decision;
}

inline bool icall_lbr_reuse_site_eligible(size_t instruction_length,
                                          bool has_mapped_target) {
    return instruction_length >= 2 && has_mapped_target;
}

}  // namespace xobo
