#pragma once

#include <cstdint>

#include <boost/serialization/serialization.hpp>

struct bolted_direct_call_site_info {
    uint64_t owner_orig_func = 0;
    uint64_t owner_moved_func = 0;
    uint64_t offset_in_moved_func = 0;
    uint64_t moved_site_addr = 0;
    uint64_t orig_target = 0;
    uint64_t moved_target = 0;
    uint8_t insn_len = 5;

private:
    friend class boost::serialization::access;
    template <class Archive>
    void serialize(Archive &ar, const unsigned int /*version*/) {
        ar & owner_orig_func;
        ar & owner_moved_func;
        ar & offset_in_moved_func;
        ar & moved_site_addr;
        ar & orig_target;
        ar & moved_target;
        ar & insn_len;
    }
};
