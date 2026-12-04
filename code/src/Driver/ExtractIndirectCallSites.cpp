// src/Driver/ExtractIndirectCallSites.cpp
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <regex>
#include <set>
#include <thread>
#include <unordered_map>
#include <vector>

#include "boost/boost_serialization.hpp"
#include "xobo/Core/CodeInterval.hpp"
#include "xobo/Core/IndirectCallSite.hpp"
#include "xobo/Core/Runtime.hpp"
#include "xobo/Utils/CommandPattern.hpp"
#include "xobo/Utils/Utils.hpp"

// 定义线程数量常量
constexpr int N = 4;  // 可以根据需要调整线程数，通常设置为 CPU 核心数

namespace {

struct DecodedAsmLine {
    bool valid = false;
    uint64_t addr = 0;
    uint64_t end_addr = 0;
    std::string mnemonic;
    std::vector<uint8_t> bytes;
};

static std::ofstream g_log_ofs;
static std::mutex g_log_mutex;
static std::string trim_copy(const std::string &s);

// 一个函数基本块
struct FunctionAsmBlock {
    long start_addr;
    long length;
    std::vector<std::string> lines;
};

// 把objdump风格的反汇编文本按函数划分成若干块并返回
std::vector<FunctionAsmBlock> split_functions(const std::vector<std::string> &asm_lines) {
    std::vector<FunctionAsmBlock> blocks;
    std::regex func_header(R"(^([0-9a-fA-F]+) <.*>:$)");  // 正则匹配函数头
    FunctionAsmBlock current;
    bool in_func = false;
    for (const auto &line : asm_lines) {
        const std::string trimmed_line = trim_copy(line); //按照同样的道理来处理
        std::smatch m;
        if (std::regex_match(trimmed_line, m, func_header)) {  // 一旦遇到一个函数头就开启一个新的FunctionAsmBlock
            if (in_func && !current.lines.empty()) {
                blocks.push_back(current);
            }
            current = FunctionAsmBlock{};
            current.start_addr = std::stol(m[1], nullptr, 16);
            current.lines.clear();
            in_func = true;
        } else if (in_func) {
            if (!line.empty()) current.lines.push_back(line);
        }
    }
    if (in_func && !current.lines.empty()) {
        blocks.push_back(current);
    }
    return blocks;  // 每个FunctionAsmBlock含有函数起始地址和该函数的汇编行列表
}

// 把从机器码字节数组中读取的位移字段按小端序还原并做符号扩展，返回一个32位有符号位移值：指令字节的向量；位移字段在bytes中的起始索引；位移字节长度
static int32_t sign_extend_disp(const std::vector<uint8_t> &bytes, size_t pos, size_t byte_len) {
    int32_t val = 0;
    if (byte_len == 1) {
        int8_t v = static_cast<int8_t>(bytes[pos]);
        val = static_cast<int32_t>(v);
    } else if (byte_len == 4) {
        uint32_t v = 0;
        for (int i = 0; i < 4; ++i) v |= (static_cast<uint32_t>(bytes[pos + i]) << (8 * i));
        val = static_cast<int32_t>(v);
    }
    return val;
}

static std::string trim_copy(const std::string &s) {
    size_t l = 0, r = s.size();
    while (l < r && std::isspace(static_cast<unsigned char>(s[l]))) ++l;
    while (r > l && std::isspace(static_cast<unsigned char>(s[r - 1]))) --r;
    return s.substr(l, r - l);
}

static bool is_hex_byte_token(const std::string &s) {
    return s.size() == 2 && std::isxdigit(static_cast<unsigned char>(s[0])) &&
           std::isxdigit(static_cast<unsigned char>(s[1]));
}

static bool parse_instruction_interval_from_line(const std::string &line, uint64_t &addr, uint64_t &end_addr) {
    // 查找冒号位置
    size_t colon_pos = line.find(':');
    if (colon_pos == std::string::npos) return false;

    // 提取地址部分（从行首到冒号，去除空格）
    size_t addr_start = line.find_first_not_of(" \t");
    if (addr_start == std::string::npos || addr_start >= colon_pos) return false;

    std::string addr_str = line.substr(addr_start, colon_pos - addr_start);

    try {
        addr = static_cast<uint64_t>(std::stoull(addr_str, nullptr, 16));
    } catch (...) {
        return false;
    }

    // 从冒号后开始解析字节
    size_t pos = colon_pos + 1;

    // 跳过空格
    pos = line.find_first_not_of(" \t", pos);
    if (pos == std::string::npos) return false;

    size_t byte_count = 0;
    size_t current_pos = pos;

    while (current_pos < line.length()) {
        // 跳过空格
        current_pos = line.find_first_not_of(" \t", current_pos);
        if (current_pos == std::string::npos) break;

        // 检查是否是有效的十六进制字节（两个字符）
        if (current_pos + 2 <= line.length() && isxdigit(line[current_pos]) && isxdigit(line[current_pos + 1])) {
            // 检查后面是空格、制表符或行尾
            if (current_pos + 2 == line.length() || isspace(line[current_pos + 2]) || line[current_pos + 2] == '\t') {
                byte_count++;
                current_pos += 2;
                continue;
            }
        }

        // 遇到非字节内容，停止解析
        break;
    }

    if (byte_count == 0) return false;

    end_addr = addr + byte_count;
    return true;
}

static DecodedAsmLine decode_asm_line(const std::string &line) {
    DecodedAsmLine out;

    // 解析地址和区间
    if (!parse_instruction_interval_from_line(line, out.addr, out.end_addr)) {
        return out;
    }

    auto words = xobo::utils::split_line(line);
    if (words.empty()) return out;

    bool seen_non_hex = false;
    for (const auto &w : words) {
        // 跳过地址 token，比如 "2aaec2e:"
        if (!w.empty() && w.back() == ':') continue;

        if (!seen_non_hex && is_hex_byte_token(w)) {
            out.bytes.push_back(xobo::utils::convert_str_2_uint8(w));
            continue;
        }

        // 第一个非地址、非hex-byte token 当作 mnemonic
        if (!seen_non_hex) {
            out.mnemonic = trim_copy(w);
            seen_non_hex = true;
            break;
        }
    }

    if (out.mnemonic.empty()) return out;
    out.valid = true;
    return out;
}

static bool is_nop_mnemonic(const std::string &m) { return m == "nop" || m == "nopl" || m == "nopw" || m == "data16"; }

static bool is_call_mnemonic(const std::string &m) { return m == "call" || m == "callq"; }

// 从函数反汇编块中提取并收集有效的活代码区间（Live Code Intervals），
// 并对其进行特殊处理以保护那些紧跟在 call 类指令后的 nop 填充指令。
static void collect_code_intervals_from_function(const FunctionAsmBlock &block,
                                                 std::set<std::pair<uint64_t, uint64_t>> &interval_set) {
    std::vector<DecodedAsmLine> insns;
    insns.reserve(block.lines.size());

    for (const auto &line : block.lines) {
        auto d = decode_asm_line(line);
        if (d.valid) insns.push_back(std::move(d));
    }

    for (size_t i = 0; i < insns.size(); ++i) {
        const auto &cur = insns[i];
        const bool cur_is_nop = is_nop_mnemonic(cur.mnemonic);

        // 非 nop：一律视为 live code
        if (!cur_is_nop) {
            interval_set.emplace(cur.addr, cur.end_addr);
            continue;
        }

        // nop：默认宽松，不放入 interval
        bool protect_this_nop = false;

        // 规则1：若它紧跟在 call/callq 后面，则必须保护
        if (i > 0) {
            const auto &prev = insns[i - 1];
            if (prev.end_addr == cur.addr && is_call_mnemonic(prev.mnemonic)) {
                protect_this_nop = true;
            }
        }

        // 规则2：若它前面也是已被保护的 nop，并且那个 nop 链最前面来自 call
        if (!protect_this_nop && i > 0) {
            const auto &prev = insns[i - 1];
            if (prev.end_addr == cur.addr && is_nop_mnemonic(prev.mnemonic)) {
                // 向前追溯这一串连续 nop 的起点
                ssize_t j = static_cast<ssize_t>(i) - 1;
                while (j >= 0 && is_nop_mnemonic(insns[j].mnemonic)) {
                    --j;
                }
                if (j >= 0) {
                    const auto &leader = insns[j];
                    if (leader.end_addr == insns[j + 1].addr && is_call_mnemonic(leader.mnemonic)) {
                        protect_this_nop = true;
                    }
                }
            }
        }

        if (protect_this_nop) {
            interval_set.emplace(cur.addr, cur.end_addr);
        }
    }
}

// 解析一个函数的反汇编行，识别并解码所有x86_64的FF /2 间接call（即call *reg/call
// *mem），把每个站点的静态元信息填入到indirect_call_site_info并填入到call_sites哈希表中
void process_function_block(const FunctionAsmBlock &block,
                            std::unordered_map<long, indirect_call_site_info> &call_sites) {
    long start_addr = block.start_addr;
    const auto &assembly_lines = block.lines;
    for (size_t k = 0; k < assembly_lines.size(); ++k) {          // 遍历每一个汇编行
        auto words = xobo::utils::split_line(assembly_lines[k]);  // 把行分词
        if (words.empty()) continue;                              // 跳过空行
        // check if this line is a call instruction
        bool has_call_token = false;
        for (const auto &w : words)
            if (w == "call" || w == "callq") {
                has_call_token = true;
                break;
            }
        if (!has_call_token) continue;  // 只处理包含call或callq词的行

        // collect hex byte tokens (tokens of length 2 and hex)
        std::vector<uint8_t> bytes;  // 从分词中收集“机器码字节”标记，形成bytes向量
        for (const auto &word : words) {
            if (word.size() == 2 && xobo::utils::is_hex(word)) {
                bytes.push_back(xobo::utils::convert_str_2_uint8(word));
            }
        }
        if (bytes.empty()) continue;

        size_t pos = 0;
        uint8_t rex = 0;  // 可选解析REX前缀（0x40..0x4F）
        if (bytes[pos] >= 0x40 && bytes[pos] <= 0x4f) {
            rex = bytes[pos];
            pos++;
            if (pos >= bytes.size()) continue;
        }
        uint8_t opcode = bytes[pos++];  // 读取opcode，若不是0xFF则跳过
        if (opcode != 0xFF) continue;   // not an FF group opcode
        if (pos >= bytes.size()) continue;
        uint8_t modrm = bytes[pos++];  // 读取ModR/M，拆出mod/reg/rm
        uint8_t mod = (modrm >> 6) & 0x3;
        uint8_t reg = (modrm >> 3) & 0x7;
        uint8_t rm = (modrm >> 0) & 0x7;
        if (reg != 2) continue;  // not /2 (call)

        // skip RIP-relative and no-base cases for v1
        if (mod == 0 && rm == 5) continue;  // RIP-relative -> skip

        indirect_call_site_info info;  // 构造一个间接调用指令结构体
        // parse address of instruction
        try {
            info.addr = xobo::utils::convert_str_2_long(
                words[0].substr(0, words[0].size() - 1));  // 第一个word对应的就是该指令的起始地址
        } catch (...) {
            continue;
        }
        info.belonged_func = start_addr;

        // compute rex bits
        uint8_t rex_b = 0, rex_x = 0, rex_r = 0;
        if (rex) {
            rex_b = rex & 0x1;
            rex_x = (rex >> 1) & 0x1;
            rex_r = (rex >> 2) & 0x1;
        }

        info.rex = rex;
        info.opcode = opcode;
        info.modrm = modrm;
        info.has_sib = 0;
        info.sib = 0;
        info.insn_len = static_cast<uint8_t>(bytes.size());

        if (mod == 3) {  // 若mod==3，寄存器间接 call *%reg
            // register indirect: call *%reg
            info.kind = indirect_call_kind::REG;
            uint8_t target_reg = rm + (rex_b ? 8 : 0);  // 计算目标寄存器编号
            info.target_reg = target_reg;
            // next_addr estimation: addr + insn_len
            info.next_addr = info.addr + info.insn_len;
            {
                std::lock_guard<std::mutex> lg(g_log_mutex);
                if (g_log_ofs.is_open()) {
                    g_log_ofs << std::hex << "addr=0x" << info.addr << " belonged_func=0x" << info.belonged_func
                              << " next_addr=0x" << info.next_addr << std::dec << " raw=\"" << assembly_lines[k]
                              << "\"\n";
                    g_log_ofs << "  kind=" << static_cast<int>(info.kind) << " rex=0x" << std::hex
                              << static_cast<int>(info.rex) << std::dec << " modrm=0x" << std::hex
                              << static_cast<int>(info.modrm) << std::dec
                              << " has_sib=" << static_cast<int>(info.has_sib) << " sib=0x" << std::hex
                              << static_cast<int>(info.sib) << std::dec
                              << " insn_len=" << static_cast<int>(info.insn_len)
                              << " target_reg=" << static_cast<int>(info.target_reg)
                              << " base_reg=" << static_cast<int>(info.base_reg)
                              << " index_reg=" << static_cast<int>(info.index_reg)
                              << " scale=" << static_cast<int>(info.scale) << " disp=" << info.disp << "\n\n";
                }
            }
            call_sites.emplace(info.addr, info);
            continue;
        }

        // memory indirect
        bool has_sib = false;
        uint8_t sib = 0;
        if (rm == 4) {  // 否则为内存间接，若rm==4解析SIB
            // SIB present
            if (pos >= bytes.size()) continue;
            has_sib = true;
            sib = bytes[pos++];
            info.has_sib = 1;
            info.sib = sib;
            uint8_t scale = (sib >> 6) & 0x3;
            uint8_t index = (sib >> 3) & 0x7;
            uint8_t base = (sib >> 0) & 0x7;
            uint8_t base_reg = base + (rex_b ? 8 : 0);
            uint8_t index_reg = 0xFF;
            // SIB index=4 means "no index" only when REX.X is clear.
            // With REX.X set, the same encoding selects r12.
            if (index != 4 || rex_x) index_reg = index + (rex_x ? 8 : 0);
            info.base_reg = base_reg;
            info.index_reg = index_reg;
            info.scale = scale;
            // special case: mod==0 && base==5 -> no-base (v1 skip)
            if (mod == 0 && base == 5) continue;
        } else {
            // no SIB
            uint8_t base_reg = rm + (rex_b ? 8 : 0);
            info.base_reg = base_reg;
            info.index_reg = 0xFF;
            info.scale = 0;
        }

        // displacement：根据mode读取disp8或disp32，并作符号扩展，填入disp字段
        if (mod == 1) {
            // disp8
            if (pos >= bytes.size()) continue;
            int32_t disp = sign_extend_disp(bytes, pos, 1);
            info.disp = disp;
            pos += 1;
        } else if (mod == 2) {
            // disp32
            if (pos + 4 > bytes.size()) continue;
            int32_t disp = sign_extend_disp(bytes, pos, 4);
            info.disp = disp;
            pos += 4;
        } else {
            // mod==0 and rm !=5 handled above: disp = 0
            info.disp = 0;
        }

        info.kind = (info.index_reg == 0xFF) ? indirect_call_kind::MEM_BASE : indirect_call_kind::MEM_BASE_INDEX;
        info.next_addr = info.addr + info.insn_len;

        {
            std::lock_guard<std::mutex> lg(g_log_mutex);
            if (g_log_ofs.is_open()) {
                g_log_ofs << std::hex << "addr=0x" << info.addr << " belonged_func=0x" << info.belonged_func
                          << " next_addr=0x" << info.next_addr << std::dec << " raw=\"" << assembly_lines[k] << "\"\n";
                g_log_ofs << "  kind=" << static_cast<int>(info.kind) << " rex=0x" << std::hex
                          << static_cast<int>(info.rex) << std::dec << " modrm=0x" << std::hex
                          << static_cast<int>(info.modrm) << std::dec << " has_sib=" << static_cast<int>(info.has_sib)
                          << " sib=0x" << std::hex << static_cast<int>(info.sib) << std::dec
                          << " insn_len=" << static_cast<int>(info.insn_len)
                          << " target_reg=" << static_cast<int>(info.target_reg)
                          << " base_reg=" << static_cast<int>(info.base_reg)
                          << " index_reg=" << static_cast<int>(info.index_reg)
                          << " scale=" << static_cast<int>(info.scale) << " disp=" << info.disp << "\n\n";
            }
        }

        call_sites.emplace(info.addr, info);
    }
}

}  // namespace

int main() {
    auto &env = xobo::RuntimeEnvironment::instance();

    try {
        std::string tmp_data_dir = env.getValue<std::string>("directories.tmp_data_dir", "");
        if (!std::filesystem::exists(tmp_data_dir)) {
            std::filesystem::create_directories(tmp_data_dir);
        }

        const auto tmp_binary = std::filesystem::path(tmp_data_dir) /
                                std::filesystem::path(env.getValue<std::string>("binaries.server", "")).filename();

        auto copy_cmd = xobo::Command::create_system_command("cp " + env.getValue<std::string>("binaries.server", "") +
                                                             " " + tmp_binary.string());
        if (copy_cmd->execute() != 0) {
            throw std::runtime_error("Failed to copy target binary");
        }

        std::vector<std::string> asm_lines;
        {
            auto cmd = xobo::Command::create_system_command(env.getValue<std::string>("binaries.objdump", "") + " -d " +
                                                            tmp_binary.string());
            auto pipe = xobo::Command::open_command_pipe(cmd->description().substr(8));
            char buffer[1024];
            while (fgets(buffer, sizeof(buffer), pipe.get())) {
                asm_lines.emplace_back(buffer);  // 反汇编二进制，逐行把输出读入asm_lines中
            }
        }

        auto function_blocks = split_functions(asm_lines);  // 先分函数

        std::set<std::pair<uint64_t, uint64_t>> interval_set;
        for (const auto &block : function_blocks) {
            collect_code_intervals_from_function(block, interval_set);
        }

        // open log file for retained indirect calls
        std::string log_path = tmp_data_dir + "indirect_call_sites.log";
        g_log_ofs.open(log_path, std::ios::out);

        std::vector<std::unordered_map<long, indirect_call_site_info>> call_sites(N);
        std::vector<std::thread> workers;
        size_t chunk_size = (function_blocks.size() + N - 1) / N;
        for (int i = 0; i < N; ++i) {
            size_t begin = i * chunk_size;
            size_t end = std::min(function_blocks.size(), (i + 1) * chunk_size);
            workers.emplace_back([begin, end, &function_blocks, &call_sites, i]() {
                for (size_t j = begin; j < end; ++j) {
                    process_function_block(function_blocks[j], call_sites[i]);
                }
            });
        }
        for (auto &t : workers) {
            if (t.joinable()) t.join();
        }

        {
            std::unordered_map<long, indirect_call_site_info> merged_call_sites;
            for (const auto& sites : call_sites) {
                for (const auto& kv : sites) {
                    merged_call_sites.emplace(kv.first, kv.second);
                }
            }

            std::ofstream ofs(tmp_data_dir + "indirect_call_sites_all.bin", std::ios::binary);
            boost::archive::binary_oarchive oa(ofs);
            oa << merged_call_sites;

            std::ostringstream oss;
            oss << "dumped indirect_call_sites_all.bin count=" << merged_call_sites.size();
            XOBO_INFO(oss.str());
        }

        {
            std::vector<code_interval> intervals;
            intervals.reserve(interval_set.size());
            for (const auto &p : interval_set) {
                intervals.emplace_back(p.first, p.second);
            }

            std::ofstream ofs(tmp_data_dir + "code_intervals.bin", std::ios::binary);
            boost::archive::binary_oarchive oa(ofs);
            oa << intervals;

            std::ostringstream oss;
            oss << "dumped code_intervals.bin count=" << intervals.size();
            XOBO_INFO(oss.str());
        }

        std::filesystem::remove(tmp_binary);

    } catch (const std::exception &e) {
        XOBO_ERROR("Fatal error: " + std::string(e.what()));
        return EXIT_FAILURE;
    }

    return EXIT_SUCCESS;
}
