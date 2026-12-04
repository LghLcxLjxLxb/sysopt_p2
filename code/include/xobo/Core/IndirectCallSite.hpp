#pragma once

#include <cstdint>
#include <boost/serialization/serialization.hpp>
 
enum class indirect_call_kind : uint8_t {
    REG = 1,
    MEM_BASE = 2,
    MEM_BASE_INDEX = 3
};

struct indirect_call_site_info {
    long addr;
    long next_addr;
    long belonged_func;

    indirect_call_kind kind;

    uint8_t rex;      // 0 means no REX
    uint8_t opcode;   // expect 0xFF
    uint8_t modrm;
    uint8_t has_sib;  // 0/1
    uint8_t sib;      // if has_sib
    uint8_t insn_len; // total instruction length in bytes

    uint8_t target_reg; // for REG kind (0..15)

    uint8_t base_reg;  // for MEM kinds (0..15)
    uint8_t index_reg; // 0..15 or 0xFF for none
    uint8_t scale;     // 0..3
    int32_t disp;      // sign-extended displacement

    // profile 热度信息：
    // 可表示该间接调用站点的 perf sample 次数 / LBR 命中次数 / 综合权重
    uint64_t profile_weight;

    indirect_call_site_info() {
        addr = next_addr = belonged_func = 0;
        kind = indirect_call_kind::REG;
        rex = opcode = modrm = has_sib = sib = insn_len = 0;
        target_reg = 0;
        base_reg = 0; index_reg = 0xFF; scale = 0; disp = 0;
        profile_weight=0;
    }

private:
    friend class boost::serialization::access;
    template <class Archive>
    void serialize(Archive &ar, const unsigned int /*version*/) {
        ar & addr;
        ar & next_addr;
        ar & belonged_func;
        uint8_t kind_v = static_cast<uint8_t>(kind);
        ar & kind_v;
        if (Archive::is_loading::value) kind = static_cast<indirect_call_kind>(kind_v);
        ar & rex;
        ar & opcode;
        ar & modrm;
        ar & has_sib;
        ar & sib;
        ar & insn_len;
        ar & target_reg;
        ar & base_reg;
        ar & index_reg;
        ar & scale;
        ar & disp;

        // 新增：站点热度
        ar & profile_weight;
    }
};




