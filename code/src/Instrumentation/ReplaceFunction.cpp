#include <iomanip>
#include "xobo/Instrumentation/ReplaceFunction.hpp"

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "boost/boost_serialization.hpp"
#include "xobo/Core/BoltedDirectCallSite.hpp"
#include "xobo/Core/CodeInterval.hpp"
#include "xobo/Core/IndirectCallSite.hpp"
#include "xobo/Instrumentation/FastMapConfig.hpp"
#include "xobo/Instrumentation/FastMapLayout.hpp"
#include "xobo/Instrumentation/GuardedNopIsland.hpp"
#include "xobo/Instrumentation/HotInlineEmitter.hpp"
#include "xobo/Instrumentation/IcallLbrReuseMode.hpp"
#include "xobo/Instrumentation/IcallProfiledSiteSelection.hpp"
#include "xobo/Instrumentation/IcallTrampolineMapExclusion.hpp"
#include "xobo/Utils/Utils.hpp"

// 间接调用改动开始

struct StableAddrHash {
    size_t operator()(uint64_t x) const noexcept {
        // 针对“函数地址型 key”做一个固定、轻量的地址哈希
        x >>= 4;                       // 去掉常见对齐噪声
        x ^= x >> 16;                  // 折叠中高位
        x *= 11400714819323198485ull;  // 黄金比例常数扩散
        return static_cast<size_t>(x);
    }
};

static absl::flat_hash_map<uint64_t, uint64_t, StableAddrHash> g_bolted_func_map;
static std::unordered_map<long, indirect_call_site_info> g_indirect_call_sites;
static std::unordered_map<long, bolted_direct_call_site_info> g_bolted_direct_call_sites;
static std::unordered_map<uint64_t, uint64_t> g_inserted_bolted_func_runtime;
static std::unordered_set<uint64_t> g_moved_func_runtime_set;
static uint64_t g_moved_func_runtime_min = std::numeric_limits<uint64_t>::max();
static uint64_t g_moved_func_runtime_max = 0;
static std::vector<code_interval> g_code_intervals;

static inline bool is_moved_func_runtime_entry(uint64_t target) {
    if (target == 0) return false;
    if (g_moved_func_runtime_min > g_moved_func_runtime_max) return false;

    // 快速过滤，避免每次都查 unordered_set
    if (target < g_moved_func_runtime_min || target > g_moved_func_runtime_max) {
        return false;
    }

    return g_moved_func_runtime_set.find(target) != g_moved_func_runtime_set.end();
}
///// profile版新增开始

static size_t next_pow2_size(size_t v) {
    size_t n = 1;
    while (n < v) n <<= 1;
    return n;
}

struct IcallSiteHitEntry {
    uint64_t key;   // site_addr，0 表示空槽
    uint64_t hits;  // 只通过 atomic 方式更新
};

static std::unique_ptr<IcallSiteHitEntry[]> g_icall_site_hits;
static size_t g_icall_site_hits_capacity = 0;
static size_t g_icall_site_hits_mask = 0;

static std::string g_icall_profile_hits_output_path;
static bool g_icall_profile_dump_registered = false;

// 后台周期性 dump 线程
static std::atomic<bool> g_icall_profile_dump_thread_started{false};
static std::atomic<bool> g_icall_profile_dump_thread_stop{false};
static std::thread g_icall_profile_dump_thread;

struct IcallTargetCoverageStats {
    std::atomic<uint64_t> total_calls{0};
    std::atomic<uint64_t> mapped_calls{0};
    std::atomic<uint64_t> in_range_calls{0};
    std::atomic<uint64_t> probe_steps{0};
    std::atomic<uint64_t> out_of_range_moved_entry_calls{0};
};

static IcallTargetCoverageStats g_icall_target_coverage;
static std::string g_icall_target_coverage_output_path;
static bool g_icall_target_coverage_dump_registered = false;
static std::atomic<bool> g_icall_target_coverage_dumping{false};

// PostgreSQL forks one process per client connection. Ordinary globals become
// private COW copies, so keep a small process-indexed summary in shared memory.
// The detailed site-target table below is shared for the same reason.
struct alignas(64) SharedBackendIcallStats {
    int64_t pid;
    int64_t ppid;
    uint64_t total_calls;
    uint64_t mapped_calls;
    uint64_t in_range_calls;
    uint64_t probe_steps;
    uint64_t reserved[2];
};

static constexpr size_t ICALL_SHARED_BACKEND_CAPACITY = 256;
static SharedBackendIcallStats *g_icall_shared_backend_stats = nullptr;
static std::string g_icall_backend_calls_output_path;
static bool g_icall_backend_calls_dump_registered = false;

static void init_shared_backend_icall_stats(const std::string &data_path) {
    if (g_icall_shared_backend_stats != nullptr) return;

    const size_t bytes = sizeof(SharedBackendIcallStats) * ICALL_SHARED_BACKEND_CAPACITY;
    void *mem = mmap(nullptr,
                     bytes,
                     PROT_READ | PROT_WRITE,
                     MAP_SHARED | MAP_ANONYMOUS,
                     -1,
                     0);
    if (mem == MAP_FAILED) {
        XOBO_ERROR("failed to allocate shared indirect-call backend counters");
        return;
    }
    std::memset(mem, 0, bytes);
    g_icall_shared_backend_stats = static_cast<SharedBackendIcallStats *>(mem);
    g_icall_backend_calls_output_path = data_path + "/indirect_call_backend_calls.txt";
    XOBO_INFO("initialized shared indirect-call backend counters: capacity=" +
              std::to_string(ICALL_SHARED_BACKEND_CAPACITY) +
              " output=" + g_icall_backend_calls_output_path);
}

static SharedBackendIcallStats *get_shared_backend_icall_slot() {
    if (g_icall_shared_backend_stats == nullptr) return nullptr;

    static thread_local pid_t cached_pid = 0;
    static thread_local SharedBackendIcallStats *cached_slot = nullptr;
    const pid_t pid = getpid();
    if (cached_pid == pid && cached_slot != nullptr) return cached_slot;

    size_t index = static_cast<size_t>(pid) % ICALL_SHARED_BACKEND_CAPACITY;
    for (size_t probe = 0; probe < ICALL_SHARED_BACKEND_CAPACITY; ++probe) {
        SharedBackendIcallStats *slot =
            &g_icall_shared_backend_stats[(index + probe) % ICALL_SHARED_BACKEND_CAPACITY];
        int64_t owner = __atomic_load_n(&slot->pid, __ATOMIC_ACQUIRE);
        if (owner == pid) {
            cached_pid = pid;
            cached_slot = slot;
            return slot;
        }
        if (owner != 0) continue;

        int64_t expected = 0;
        if (__atomic_compare_exchange_n(&slot->pid,
                                        &expected,
                                        static_cast<int64_t>(pid),
                                        false,
                                        __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&slot->ppid, static_cast<int64_t>(getppid()), __ATOMIC_RELEASE);
            cached_pid = pid;
            cached_slot = slot;
            return slot;
        }
    }
    return nullptr;
}

static void record_shared_backend_icall(bool mapped,
                                        bool in_range,
                                        uint64_t probe_steps) {
    SharedBackendIcallStats *slot = get_shared_backend_icall_slot();
    if (slot == nullptr) return;
    __atomic_fetch_add(&slot->total_calls, 1ull, __ATOMIC_RELAXED);
    if (mapped) __atomic_fetch_add(&slot->mapped_calls, 1ull, __ATOMIC_RELAXED);
    if (in_range) __atomic_fetch_add(&slot->in_range_calls, 1ull, __ATOMIC_RELAXED);
    __atomic_fetch_add(&slot->probe_steps, probe_steps, __ATOMIC_RELAXED);
}

static void dump_shared_backend_icall_stats() {
    if (g_icall_shared_backend_stats == nullptr || g_icall_backend_calls_output_path.empty()) return;

    struct Snapshot {
        int64_t pid;
        int64_t ppid;
        uint64_t total;
        uint64_t mapped;
        uint64_t in_range;
        uint64_t probes;
    };
    std::vector<Snapshot> snapshots;
    snapshots.reserve(32);
    for (size_t i = 0; i < ICALL_SHARED_BACKEND_CAPACITY; ++i) {
        const SharedBackendIcallStats &slot = g_icall_shared_backend_stats[i];
        const int64_t pid = __atomic_load_n(&slot.pid, __ATOMIC_ACQUIRE);
        if (pid == 0) continue;
        const uint64_t total = __atomic_load_n(&slot.total_calls, __ATOMIC_RELAXED);
        if (total == 0) continue;
        snapshots.push_back(Snapshot{
            pid,
            __atomic_load_n(&slot.ppid, __ATOMIC_RELAXED),
            total,
            __atomic_load_n(&slot.mapped_calls, __ATOMIC_RELAXED),
            __atomic_load_n(&slot.in_range_calls, __ATOMIC_RELAXED),
            __atomic_load_n(&slot.probe_steps, __ATOMIC_RELAXED)});
    }
    std::sort(snapshots.begin(), snapshots.end(), [](const Snapshot &a, const Snapshot &b) {
        return a.pid < b.pid;
    });

    const std::string tmp_path =
        g_icall_backend_calls_output_path + ".tmp." + std::to_string(static_cast<long long>(getpid()));
    std::ofstream ofs(tmp_path, std::ios::trunc);
    if (!ofs) return;

    uint64_t sum_total = 0;
    uint64_t sum_mapped = 0;
    uint64_t sum_in_range = 0;
    uint64_t sum_probes = 0;
    for (const Snapshot &item : snapshots) {
        ofs << "pid=" << item.pid
            << " ppid=" << item.ppid
            << " total_calls=" << item.total
            << " mapped_calls=" << item.mapped
            << " in_range_calls=" << item.in_range
            << " probe_steps=" << item.probes << "\n";
        sum_total += item.total;
        sum_mapped += item.mapped;
        sum_in_range += item.in_range;
        sum_probes += item.probes;
    }
    ofs << "summary processes=" << snapshots.size()
        << " total_calls=" << sum_total
        << " mapped_calls=" << sum_mapped
        << " in_range_calls=" << sum_in_range
        << " probe_steps=" << sum_probes << "\n";
    ofs.close();
    if (std::rename(tmp_path.c_str(), g_icall_backend_calls_output_path.c_str()) != 0) {
        std::remove(tmp_path.c_str());
    }
}

static void dump_shared_backend_icall_stats_at_exit() {
    dump_shared_backend_icall_stats();
}

struct IcallMappedTargetHitEntry {
    uint64_t key;
    uint64_t hits;
};

static std::unique_ptr<IcallMappedTargetHitEntry[]> g_icall_mapped_target_hits;
static size_t g_icall_mapped_target_hits_capacity = 0;
static size_t g_icall_mapped_target_hits_mask = 0;

struct IcallSiteTargetHitEntry {
    uint64_t state;  // 0 empty, 1 being initialized, 2 ready
    uint64_t site;
    uint64_t orig_target;
    uint64_t hits;
};

struct alignas(64) SharedIcallSiteTargetHeader {
    uint64_t dropped_pairs;
    uint64_t reserved[7];
};

static void *g_icall_site_target_mapping = nullptr;
static SharedIcallSiteTargetHeader *g_icall_site_target_header = nullptr;
static IcallSiteTargetHitEntry *g_icall_site_target_hits = nullptr;
static size_t g_icall_site_target_hits_capacity = 0;
static size_t g_icall_site_target_hits_mask = 0;
static std::string g_icall_site_target_output_path;
static bool g_icall_site_target_dump_registered = false;
static std::atomic<bool> g_icall_site_target_dumping{false};

struct IcallRuntimeSiteProfile {
    uint8_t kind = 0;
    uint8_t insn_len = 0;
    uint8_t target_reg = 0xff;
    uint8_t base_reg = 0xff;
    uint8_t index_reg = 0xff;
    uint8_t scale = 0;
    int32_t disp = 0;
    uint64_t site = 0;
    uint64_t owner = 0;
    uint64_t next_site = 0;
    std::atomic<uint64_t> total{0};
    std::atomic<uint64_t> mapped{0};
    std::atomic<uint64_t> in_range{0};
    std::atomic<uint64_t> out_of_range_moved_entry{0};
};

static std::unordered_map<uint64_t, std::unique_ptr<IcallRuntimeSiteProfile>> g_icall_runtime_site_profiles;
static std::string g_icall_site_summary_output_path;
static bool g_icall_site_summary_dump_registered = false;
static std::atomic<bool> g_icall_site_summary_dumping{false};

using IcallSiteCacheTarget = xobo::HotInlineTarget;
static std::unordered_map<uint64_t, std::vector<IcallSiteCacheTarget>> g_icall_site_cache;
static bool g_icall_site_cache_enabled = false;
static bool g_icall_hot_inline_enabled = false;
static bool g_icall_direct_rel32_enabled = false;
static bool g_icall_target_profiled_only_enabled = false;
static size_t g_icall_site_cache_topn = 2;
static bool g_icall_lbr_reuse_mode = false;
static bool g_icall_lbr_reuse_error = false;
static size_t g_icall_lbr_reuse_topk = 0;
static size_t g_icall_lbr_reuse_max_targets = 0;
static bool g_icall_lbr_reuse_long_only = false;
static bool g_icall_lbr_reuse_hash_fallback = true;

static inline const char *icall_kind_name(uint8_t kind) {
    switch (static_cast<indirect_call_kind>(kind)) {
        case indirect_call_kind::REG:
            return "reg";
        case indirect_call_kind::MEM_BASE:
            return "mem_base";
        case indirect_call_kind::MEM_BASE_INDEX:
            return "mem_base_index";
        default:
            return "other";
    }
}

///// profile版新增结束

// 映射表中 orig_target 的全局边界
static uint64_t g_bolted_min_orig = std::numeric_limits<uint64_t>::max();
static uint64_t g_bolted_max_orig = 0;

// 扁平哈希表
struct FastMapEntry {
    uint64_t key = 0;    // orig, 0 表示空槽
    uint64_t value = 0;  // moved
};
static_assert(sizeof(FastMapEntry) == 16, "generated lookup assumes 16-byte FastMapEntry");

static std::vector<FastMapEntry> g_fast_map;
static size_t g_fast_map_mask = 0;
static size_t g_fast_map_capacity = 0;
static size_t g_fast_map_probe_limit = 0;
static bool g_fast_map_direct_only = false;
static uint8_t g_fast_map_hash_shift = 4;

static inline uint64_t hash_addr_stable(uint64_t x) {
    // Keep this exactly aligned with `imul r64, r64, imm32` emitted below:
    // x86-64 sign-extends the imm32 before multiplication.
    constexpr int64_t kAsmHashMultiplier = static_cast<int32_t>(0x9E3779B9u);
    return (x >> g_fast_map_hash_shift) * static_cast<uint64_t>(kAsmHashMultiplier);
}

static inline uint64_t hash_addr_stable_with_shift(uint64_t x, uint8_t shift) {
    constexpr int64_t kAsmHashMultiplier = static_cast<int32_t>(0x9E3779B9u);
    return (x >> shift) * static_cast<uint64_t>(kAsmHashMultiplier);
}

static size_t env_power2_cap(const char *name, size_t default_cap, size_t min_cap, size_t max_cap) {
    const char *env = std::getenv(name);
    if (!env || *env == '\0') return default_cap;
    char *end = nullptr;
    unsigned long long log2_cap = std::strtoull(env, &end, 10);
    if (end == env || *end != '\0' || log2_cap >= sizeof(size_t) * 8) return default_cap;
    size_t cap = size_t{1} << log2_cap;
    if (cap < min_cap) return min_cap;
    if (cap > max_cap) return max_cap;
    return cap;
}

static void build_mapped_target_hit_table(const std::vector<std::pair<uint64_t, uint64_t>> &entries) {
    if (entries.empty()) {
        g_icall_mapped_target_hits.reset();
        g_icall_mapped_target_hits_capacity = 0;
        g_icall_mapped_target_hits_mask = 0;
        return;
    }

    size_t cap = next_pow2_size(entries.size() * 2);
    if (cap < 16) cap = 16;
    g_icall_mapped_target_hits.reset(new IcallMappedTargetHitEntry[cap]());
    g_icall_mapped_target_hits_capacity = cap;
    g_icall_mapped_target_hits_mask = cap - 1;

    for (const auto &[orig, moved] : entries) {
        (void)orig;
        size_t idx = static_cast<size_t>(hash_addr_stable(moved)) & g_icall_mapped_target_hits_mask;
        while (g_icall_mapped_target_hits[idx].key != 0 && g_icall_mapped_target_hits[idx].key != moved) {
            idx = (idx + 1) & g_icall_mapped_target_hits_mask;
        }
        if (g_icall_mapped_target_hits[idx].key == 0) {
            g_icall_mapped_target_hits[idx].key = moved;
            g_icall_mapped_target_hits[idx].hits = 0;
        }
    }
}

static inline void record_mapped_target_hit(uint64_t moved_target) {
    if (!g_icall_mapped_target_hits || g_icall_mapped_target_hits_mask == 0 || moved_target == 0) return;
    size_t idx = static_cast<size_t>(hash_addr_stable(moved_target)) & g_icall_mapped_target_hits_mask;
    while (g_icall_mapped_target_hits[idx].key != 0) {
        if (g_icall_mapped_target_hits[idx].key == moved_target) {
            auto *p = reinterpret_cast<std::atomic<uint64_t> *>(&g_icall_mapped_target_hits[idx].hits);
            p->fetch_add(1, std::memory_order_relaxed);
            return;
        }
        idx = (idx + 1) & g_icall_mapped_target_hits_mask;
    }
}

static inline uint64_t hash_site_target_pair(uint64_t site_addr, uint64_t orig_target) {
    uint64_t x = 0x9e3779b97f4a7c15ull;
    x ^= site_addr + 0x9e3779b97f4a7c15ull + (x << 6) + (x >> 2);
    x ^= orig_target + 0x9e3779b97f4a7c15ull + (x << 6) + (x >> 2);
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdull;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ull;
    x ^= x >> 33;
    return x;
}

static void build_icall_site_target_hit_table(size_t expected_pairs, const std::string &data_path) {
    g_icall_site_target_output_path = data_path + "/indirect_call_site_targets.txt";

    size_t cap = next_pow2_size(std::max<size_t>(expected_pairs * 4, 1024));
    if (cap < 1024) cap = 1024;
    if (cap > (size_t{1} << 24)) cap = size_t{1} << 24;

    const size_t bytes = sizeof(SharedIcallSiteTargetHeader) +
                         sizeof(IcallSiteTargetHitEntry) * cap;
    void *mem = mmap(nullptr,
                     bytes,
                     PROT_READ | PROT_WRITE,
                     MAP_SHARED | MAP_ANONYMOUS,
                     -1,
                     0);
    if (mem == MAP_FAILED) {
        XOBO_ERROR("failed to allocate shared icall site-target profile table");
        return;
    }
    std::memset(mem, 0, bytes);
    g_icall_site_target_mapping = mem;
    g_icall_site_target_header = static_cast<SharedIcallSiteTargetHeader *>(mem);
    g_icall_site_target_hits = reinterpret_cast<IcallSiteTargetHitEntry *>(
        static_cast<uint8_t *>(mem) + sizeof(SharedIcallSiteTargetHeader));
    g_icall_site_target_hits_capacity = cap;
    g_icall_site_target_hits_mask = cap - 1;

    XOBO_INFO("built shared icall site-target profile table: capacity=" + std::to_string(cap) +
              " output=" + g_icall_site_target_output_path);
}

static inline void record_icall_site_target_hit(uint64_t site_addr, uint64_t orig_target) {
    if (!g_icall_site_target_hits || g_icall_site_target_hits_mask == 0 || site_addr == 0 || orig_target == 0) {
        return;
    }

    size_t idx = static_cast<size_t>(hash_site_target_pair(site_addr, orig_target)) & g_icall_site_target_hits_mask;
    for (size_t probe = 0; probe < 32; ++probe) {
        IcallSiteTargetHitEntry &entry = g_icall_site_target_hits[idx];
        uint64_t state = __atomic_load_n(&entry.state, __ATOMIC_ACQUIRE);
        if (state == 1) {
            do {
                state = __atomic_load_n(&entry.state, __ATOMIC_ACQUIRE);
            } while (state == 1);
        }
        if (state == 2) {
            if (entry.site == site_addr && entry.orig_target == orig_target) {
                __atomic_fetch_add(&entry.hits, 1ull, __ATOMIC_RELAXED);
                return;
            }
        } else {
            uint64_t expected = 0;
            if (__atomic_compare_exchange_n(&entry.state,
                                            &expected,
                                            1ull,
                                            false,
                                            __ATOMIC_ACQ_REL,
                                            __ATOMIC_ACQUIRE)) {
                entry.site = site_addr;
                entry.orig_target = orig_target;
                entry.hits = 1;
                __atomic_store_n(&entry.state, 2ull, __ATOMIC_RELEASE);
                return;
            }
            uint64_t observed = expected;
            while (observed == 1) {
                observed = __atomic_load_n(&entry.state, __ATOMIC_ACQUIRE);
            }
            if (observed == 2 && entry.site == site_addr && entry.orig_target == orig_target) {
                __atomic_fetch_add(&entry.hits, 1ull, __ATOMIC_RELAXED);
                return;
            }
        }
        idx = (idx + 1) & g_icall_site_target_hits_mask;
    }
    if (g_icall_site_target_header != nullptr) {
        __atomic_fetch_add(&g_icall_site_target_header->dropped_pairs, 1ull, __ATOMIC_RELAXED);
    }
}

static bool fast_map_layout_valid() {
    if (g_fast_map_capacity < 16 || (g_fast_map_capacity & (g_fast_map_capacity - 1)) != 0) return false;
    if (g_fast_map_capacity > (size_t{1} << 31)) return false;  // emitted `and rax, imm32` requires a positive mask
    if (g_fast_map_mask != g_fast_map_capacity - 1) return false;
    if (g_fast_map_probe_limit == 0 || g_fast_map_probe_limit > 4) return false;
    return g_fast_map.size() >= g_fast_map_capacity + g_fast_map_probe_limit;
}

// swiss table版本
static void load_bolted_func_map(const std::string &path,
                                 const std::string &target_heat_path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        XOBO_INFO(std::string("bolted_func_map not found: ") + path);
        return;
    }

    uint64_t count = 0;
    ifs.read(reinterpret_cast<char *>(&count), sizeof(count));
    if (!ifs) {
        XOBO_ERROR("failed to read bolted_func_map count: " + path);
        return;
    }

    // reset
    g_bolted_func_map.clear();
    g_fast_map.clear();
    g_fast_map_mask = 0;
    g_fast_map_capacity = 0;
    g_fast_map_probe_limit = 0;
    g_fast_map_direct_only = (std::getenv("XOBO_ICALL_DIRECT_ONLY") != nullptr);
    g_fast_map_hash_shift = g_fast_map_direct_only ? 3 : 4;
    g_bolted_min_orig = std::numeric_limits<uint64_t>::max();
    g_bolted_max_orig = 0;

    // Swiss table 预留容量，避免反复 rehash
    g_bolted_func_map.reserve(static_cast<size_t>(count));

    uint64_t fast_map_direct_hits = 0;
    uint64_t fast_map_collisions = 0;
    uint64_t fast_map_total_probes = 0;
    std::vector<std::pair<uint64_t, uint64_t>> entries;
    entries.reserve(static_cast<size_t>(count));

    for (uint64_t i = 0; i < count; ++i) {
        uint64_t orig = 0;
        uint64_t moved = 0;

        ifs.read(reinterpret_cast<char *>(&orig), sizeof(orig));
        ifs.read(reinterpret_cast<char *>(&moved), sizeof(moved));
        if (!ifs) {
            XOBO_ERROR("failed to read bolted_func_map entry: " + path);
            g_bolted_func_map.clear();
            g_fast_map.clear();
            g_fast_map_mask = 0;
            g_fast_map_capacity = 0;
            g_fast_map_probe_limit = 0;
            g_bolted_min_orig = std::numeric_limits<uint64_t>::max();
            g_bolted_max_orig = 0;
            return;
        }
        if (orig == 0 || moved == 0) {
            XOBO_ERROR("bolted_func_map contains a zero address: " + path);
            g_bolted_func_map.clear();
            g_fast_map.clear();
            g_fast_map_mask = 0;
            g_fast_map_capacity = 0;
            g_fast_map_probe_limit = 0;
            return;
        }

        // 1) Swiss table
        g_bolted_func_map[orig] = moved;

        // 2) 边界
        if (orig < g_bolted_min_orig) g_bolted_min_orig = orig;
        if (orig > g_bolted_max_orig) g_bolted_max_orig = orig;

        entries.emplace_back(orig, moved);
    }

    ifs.close();
    if (entries.empty()) {
        XOBO_INFO("bolted_func_map is empty; inline lookup disabled: " + path);
        return;
    }

    const bool hot_first_layout = (std::getenv("XOBO_ICALL_HOT_FIRST") != nullptr);
    xobo::IcallTargetHeat target_heat;
    uint64_t matched_target_heat_calls = 0;
    size_t matched_target_heat_keys = 0;
    if (hot_first_layout) {
        std::ifstream heat_input(target_heat_path);
        if (!heat_input) {
            XOBO_WARNING("XOBO_ICALL_HOT_FIRST requested but target profile was not found: " +
                         target_heat_path + "; retaining file order");
        } else {
            target_heat = xobo::load_icall_target_heat(heat_input);
            if (target_heat.empty()) {
                XOBO_WARNING("XOBO_ICALL_HOT_FIRST target profile contained no usable entries: " +
                             target_heat_path + "; retaining file order");
            }
            for (const auto &[orig, _moved] : entries) {
                const auto heat_it = target_heat.find(orig);
                if (heat_it == target_heat.end()) continue;
                ++matched_target_heat_keys;
                matched_target_heat_calls += heat_it->second;
            }
            xobo::order_fast_map_entries_by_heat(entries, target_heat);
        }
    }

    // Keep load <= 25% and cap generated lookups at four probes. A rare entry
    // beyond that limit safely falls back to its original function; growing
    // the whole table is cheap here and improves first-probe hit rate.
    //
    // XOBO_ICALL_DIRECT_ONLY=1 switches to a zero-initial-collision layout:
    // the generated finder performs exactly one key comparison and falls back
    // on miss. Since BOLT output can change between runs, search the current
    // map for a shift/capacity pair instead of assuming one fixed layout.
    constexpr size_t MAX_INLINE_PROBES = 4;
    constexpr size_t LOAD_NUMERATOR = 4;
    constexpr size_t LOAD_DENOMINATOR = 1;
    if (entries.size() > (size_t{1} << 30)) {
        XOBO_ERROR("bolted_func_map is too large for inline lookup: " + path);
        g_fast_map.clear();
        return;
    }

    size_t cap = 16;
    const size_t target_slots = (entries.size() * LOAD_NUMERATOR + LOAD_DENOMINATOR - 1) / LOAD_DENOMINATOR;
    while (cap < std::max<size_t>(16, target_slots)) cap <<= 1;
    uint64_t direct_only_dropped_collisions = 0;
    if (g_fast_map_direct_only) {
        bool zero_direct_collisions = false;
        size_t best_cap = 0;
        uint8_t best_shift = 4;
        uint64_t best_collisions = std::numeric_limits<uint64_t>::max();
        constexpr size_t DIRECT_ONLY_DEFAULT_MAX_CAP = size_t{1} << 20;  // 16 MiB table.
        constexpr size_t DIRECT_ONLY_HARD_MAX_CAP = size_t{1} << 24;     // 256 MiB emergency ceiling.
        const size_t direct_only_max_cap = env_power2_cap("XOBO_ICALL_DIRECT_ONLY_MAX_CAP_LOG2",
                                                          DIRECT_ONLY_DEFAULT_MAX_CAP,
                                                          std::max<size_t>(16, target_slots),
                                                          DIRECT_ONLY_HARD_MAX_CAP);
        constexpr uint8_t SHIFT_CANDIDATES[] = {4, 3, 2, 1, 0};
        for (uint8_t shift : SHIFT_CANDIDATES) {
            size_t candidate_cap = 16;
            while (candidate_cap < std::max<size_t>(16, target_slots)) candidate_cap <<= 1;
            while (candidate_cap <= direct_only_max_cap) {
                std::unordered_set<size_t> used;
                used.reserve(entries.size() * 2);
                uint64_t collisions = 0;
                for (const auto &[orig, _moved] : entries) {
                    size_t idx = static_cast<size_t>(hash_addr_stable_with_shift(orig, shift)) & (candidate_cap - 1);
                    if (!used.insert(idx).second) ++collisions;
                }
                if (collisions < best_collisions ||
                    (collisions == best_collisions &&
                     (best_cap == 0 || candidate_cap < best_cap ||
                      (candidate_cap == best_cap && shift > best_shift)))) {
                    best_collisions = collisions;
                    best_cap = candidate_cap;
                    best_shift = shift;
                }
                if (collisions == 0) {
                    if (!zero_direct_collisions || candidate_cap < best_cap ||
                        (candidate_cap == best_cap && shift > best_shift)) {
                        zero_direct_collisions = true;
                        best_cap = candidate_cap;
                        best_shift = shift;
                    }
                    break;
                }
                candidate_cap <<= 1;
            }
        }
        if (best_cap != 0) {
            cap = best_cap;
            g_fast_map_hash_shift = best_shift;
            if (!zero_direct_collisions) {
                XOBO_INFO("XOBO_ICALL_DIRECT_ONLY using best one-probe layout with " +
                          std::to_string(best_collisions) +
                          " construction collisions; colliding entries will safely fall back");
            }
        }
    } else {
        constexpr size_t FAST_MAP_HARD_MAX_CAP = size_t{1} << 24;  // 256 MiB table.
        cap = xobo::resolve_fast_map_capacity(std::getenv("XOBO_ICALL_FAST_MAP_CAP_LOG2"),
                                              cap,
                                              FAST_MAP_HARD_MAX_CAP);
    }

    g_fast_map.assign(cap, FastMapEntry{});
    size_t max_probe_count = 1;
    uint64_t inline_reachable = 0;
    uint64_t weighted_first_probe_calls = 0;
    uint64_t weighted_probe_steps = 0;
    uint64_t weighted_inline_reachable_calls = 0;
    for (const auto &[orig, moved] : entries) {
        size_t idx = static_cast<size_t>(hash_addr_stable(orig)) & (cap - 1);
        size_t probes = 0;
        while (!g_fast_map_direct_only && g_fast_map[idx].key != 0 && g_fast_map[idx].key != orig) {
            idx = (idx + 1) & (cap - 1);
            ++probes;
        }
        if (g_fast_map_direct_only && g_fast_map[idx].key != 0 && g_fast_map[idx].key != orig) {
            ++direct_only_dropped_collisions;
            ++fast_map_collisions;
            continue;
        }
        g_fast_map[idx].key = orig;
        g_fast_map[idx].value = moved;
        max_probe_count = std::max(max_probe_count, probes + 1);
        if (probes == 0) {
            ++fast_map_direct_hits;
        } else {
            ++fast_map_collisions;
            fast_map_total_probes += probes;
        }
        if (probes < MAX_INLINE_PROBES) ++inline_reachable;

        const auto heat_it = target_heat.find(orig);
        if (heat_it != target_heat.end()) {
            const uint64_t hits = heat_it->second;
            weighted_probe_steps += hits * static_cast<uint64_t>(probes + 1);
            if (probes == 0) weighted_first_probe_calls += hits;
            if (probes < MAX_INLINE_PROBES) weighted_inline_reachable_calls += hits;
        }
    }
    g_fast_map_capacity = cap;
    g_fast_map_mask = cap - 1;
    g_fast_map_probe_limit = g_fast_map_direct_only ? 1 : std::min(max_probe_count, MAX_INLINE_PROBES);
    build_mapped_target_hit_table(entries);

    // Mirror the first probe-limit entries so an unrolled pointer walk can
    // cross the end of the power-of-two table without an extra wrap branch.
    for (size_t i = 0; i < g_fast_map_probe_limit; ++i) {
        g_fast_map.push_back(g_fast_map[i]);
    }
    if (!fast_map_layout_valid()) {
        XOBO_ERROR("invalid inline bolted_func_map layout after construction: " + path);
        g_fast_map.clear();
        g_fast_map_mask = 0;
        g_fast_map_capacity = 0;
        g_fast_map_probe_limit = 0;
        return;
    }

    try {
        std::ostringstream oss;
        oss << "loaded bolted_func_map: " << path << " count=" << count << " swiss_size=" << g_bolted_func_map.size()
            << " fast_capacity=" << g_fast_map_capacity
            << " fast_bytes=" << (g_fast_map.size() * sizeof(FastMapEntry))
            << " probe_limit=" << g_fast_map_probe_limit
            << " direct_only=" << (g_fast_map_direct_only ? 1 : 0)
            << " hash_shift=" << static_cast<int>(g_fast_map_hash_shift)
            << " max_probe=" << max_probe_count
            << " inline_reachable=" << inline_reachable << "/" << entries.size()
            << " L1 direct_hits=" << fast_map_direct_hits << " (" << std::fixed << std::setprecision(2) << (count > 0 ? (fast_map_direct_hits * 100.0 / count) : 0) << "%)"
            << " collision_inserts=" << fast_map_collisions << " total_probes=" << fast_map_total_probes
            << " direct_only_dropped=" << direct_only_dropped_collisions
            << " layout=" << (hot_first_layout ? "hot_first" : "file_order");
        if (hot_first_layout) {
            oss << " target_heat_keys=" << target_heat.size()
                << " matched_target_heat_keys=" << matched_target_heat_keys
                << " matched_target_heat_calls=" << matched_target_heat_calls
                << " weighted_first_hit_pct=" << std::fixed << std::setprecision(4)
                << (matched_target_heat_calls == 0
                        ? 0.0
                        : weighted_first_probe_calls * 100.0 / matched_target_heat_calls)
                << " weighted_avg_probe="
                << (matched_target_heat_calls == 0
                        ? 0.0
                        : static_cast<double>(weighted_probe_steps) / matched_target_heat_calls)
                << " weighted_inline_reachable_pct="
                << (matched_target_heat_calls == 0
                        ? 0.0
                        : weighted_inline_reachable_calls * 100.0 / matched_target_heat_calls);
        }
        oss
            << " min_orig=0x" << std::hex << g_bolted_min_orig
            << " max_orig=0x" << std::hex << g_bolted_max_orig;
        XOBO_INFO(oss.str());
    } catch (...) {
    }
}

static void load_indirect_call_sites(const std::string &path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        XOBO_INFO(std::string("indirect_call_sites not found: ") + path);
        return;
    }
    try {  // 打印日志检查从tracer端读取到的间接调用站点信息表是否正确，前10个样例，当前指令地址，所属函数地址，下一条指令地址
        boost::archive::binary_iarchive ia(ifs);
        ia >> g_indirect_call_sites;
        std::ostringstream oss;
        oss << "loaded indirect_call_sites: " << path << " count=" << g_indirect_call_sites.size();
        XOBO_INFO(oss.str());
    } catch (const std::exception &e) {
        XOBO_ERROR(std::string("failed to load indirect_call_sites: ") + e.what());
    }
}

static void load_bolted_direct_call_sites(const std::string &path) {
    g_bolted_direct_call_sites.clear();
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        XOBO_INFO(std::string("bolted direct_call_sites not found: ") + path);
        return;
    }
    try {
        boost::archive::binary_iarchive ia(ifs);
        ia >> g_bolted_direct_call_sites;
        XOBO_INFO("loaded bolted direct_call_sites: " + path +
                  " count=" + std::to_string(g_bolted_direct_call_sites.size()));
    } catch (const std::exception &e) {
        g_bolted_direct_call_sites.clear();
        XOBO_ERROR(std::string("failed to load bolted direct_call_sites: ") + e.what());
    }
}

static void load_indirect_call_site_weights_text(const std::string &path) {
    std::ifstream ifs(path);
    if (!ifs) {
        XOBO_INFO(std::string("indirect_call text site weights not found: ") + path);
        return;
    }

    size_t entries = 0;
    size_t matched = 0;
    std::string addr_text;
    uint64_t weight = 0;
    while (ifs >> addr_text >> weight) {
        char *end = nullptr;
        unsigned long long parsed = std::strtoull(addr_text.c_str(), &end, 0);
        if (end == addr_text.c_str() || *end != '\0') continue;

        ++entries;
        auto it = g_indirect_call_sites.find(static_cast<long>(parsed));
        if (it == g_indirect_call_sites.end()) continue;
        it->second.profile_weight = weight;
        ++matched;
    }

    XOBO_INFO("loaded indirect_call text site weights: " + path + " entries=" + std::to_string(entries) +
              " matched=" + std::to_string(matched));
}

static uint64_t parse_hex_field_value(const std::string &token, const char *prefix) {
    const size_t prefix_len = std::strlen(prefix);
    if (token.compare(0, prefix_len, prefix) != 0) return 0;
    char *end = nullptr;
    unsigned long long value = std::strtoull(token.c_str() + prefix_len, &end, 0);
    if (end == token.c_str() + prefix_len || *end != '\0') return 0;
    return static_cast<uint64_t>(value);
}

static uint64_t parse_dec_field_value(const std::string &token, const char *prefix) {
    const size_t prefix_len = std::strlen(prefix);
    if (token.compare(0, prefix_len, prefix) != 0) return 0;
    char *end = nullptr;
    unsigned long long value = std::strtoull(token.c_str() + prefix_len, &end, 10);
    if (end == token.c_str() + prefix_len || *end != '\0') return 0;
    return static_cast<uint64_t>(value);
}

static void load_icall_site_cache_profile(const std::string &path,
                                          bool automatic_lbr_reuse) {
    g_icall_site_cache.clear();
    if (automatic_lbr_reuse) {
        // Canonical conditional-direct mode: at most two immediate compares.
        // Reachable hits become `je rel32 moved_target`; an out-of-range hit
        // retains the compact `jne rel8 + mov/jmp` compatibility path. Misses
        // keep the original target and never enter the global hash backend.
        g_icall_site_cache_enabled = true;
        g_icall_hot_inline_enabled = true;
        g_icall_direct_rel32_enabled = true;
        g_icall_target_profiled_only_enabled =
            !g_icall_lbr_reuse_hash_fallback;
        g_icall_site_cache_topn = g_icall_lbr_reuse_max_targets;
    } else {
        g_icall_site_cache_enabled = (std::getenv("XOBO_ICALL_SITE_CACHE") != nullptr);
        g_icall_hot_inline_enabled = (std::getenv("XOBO_ICALL_HOT_INLINE") != nullptr);
        const bool target_profiled_only_requested =
            (std::getenv("XOBO_ICALL_TARGET_PROFILED_ONLY") != nullptr);
        g_icall_target_profiled_only_enabled =
            target_profiled_only_requested && g_icall_hot_inline_enabled;
        if (target_profiled_only_requested && !g_icall_hot_inline_enabled) {
            XOBO_WARNING("XOBO_ICALL_TARGET_PROFILED_ONLY requires XOBO_ICALL_HOT_INLINE=1; profiled-only mode disabled");
        }
        const bool direct_rel32_requested =
            (std::getenv("XOBO_ICALL_DIRECT_REL32") != nullptr);
        g_icall_direct_rel32_enabled =
            direct_rel32_requested && g_icall_hot_inline_enabled;
        if (direct_rel32_requested && !g_icall_hot_inline_enabled) {
            XOBO_WARNING("XOBO_ICALL_DIRECT_REL32 requires XOBO_ICALL_HOT_INLINE=1; direct rel32 disabled");
        }
        g_icall_site_cache_topn = 2;
    }
    if (!automatic_lbr_reuse && !g_icall_hot_inline_enabled) {
        const char *env = std::getenv("XOBO_ICALL_SITE_CACHE_TOPN");
        if (env != nullptr) {
            char *end = nullptr;
            unsigned long v = std::strtoul(env, &end, 10);
            if (end != env && *end == '\0' && v > 0) {
                g_icall_site_cache_topn = std::min<size_t>(static_cast<size_t>(v), 4);
            }
        }
    }

    if (!g_icall_site_cache_enabled && !g_icall_hot_inline_enabled) {
        XOBO_INFO("icall per-site inline cache disabled; set XOBO_ICALL_HOT_INLINE=1 to enable hot-inline mode");
        return;
    }

    std::ifstream ifs(path);
    if (!ifs) {
        XOBO_INFO(std::string("icall site-target profile not found: ") + path);
        return;
    }

    size_t lines = 0;
    size_t usable = 0;
    size_t unresolved = 0;
    uint64_t profile_calls = 0;
    uint64_t usable_calls = 0;
    std::string line;
    while (std::getline(ifs, line)) {
        if (line.empty()) continue;
        ++lines;

        std::istringstream iss(line);
        std::string token;
        uint64_t site = 0;
        uint64_t orig = 0;
        uint64_t hits = 0;
        uint64_t rank = 0;
        while (iss >> token) {
            if (token.rfind("site=0x", 0) == 0) {
                site = parse_hex_field_value(token, "site=");
            } else if (token.rfind("orig=0x", 0) == 0) {
                orig = parse_hex_field_value(token, "orig=");
            } else if (token.rfind("hits=", 0) == 0) {
                hits = parse_dec_field_value(token, "hits=");
            } else if (token.rfind("rank=", 0) == 0) {
                rank = parse_dec_field_value(token, "rank=");
            }
        }

        if (site == 0 || orig == 0 || hits == 0) continue;
        profile_calls += hits;
        if (rank == 0 || rank > g_icall_site_cache_topn) continue;

        auto map_it = g_bolted_func_map.find(orig);
        if (map_it == g_bolted_func_map.end() || map_it->second == 0) {
            ++unresolved;
            continue;
        }

        auto &targets = g_icall_site_cache[site];
        if (targets.size() >= g_icall_site_cache_topn) continue;
        targets.push_back(IcallSiteCacheTarget{orig, map_it->second, hits});
        ++usable;
        usable_calls += hits;
    }

    const char *cache_mode = automatic_lbr_reuse
                                 ? "lbr_reuse_je_rel32_orig_fallback"
                                 : (g_icall_target_profiled_only_enabled
                                 ? "hot_inline_orig_fallback"
                                 : (g_icall_hot_inline_enabled ? "hot_inline_hash_fallback"
                                                               : "orig_fallback"));
    XOBO_INFO("loaded icall site inline-cache profile: " + path +
              " mode=" + std::string(cache_mode) +
              " topn=" + std::to_string(g_icall_site_cache_topn) +
              " lines=" + std::to_string(lines) +
              " usable_targets=" + std::to_string(usable) +
              " unresolved_orig_targets=" + std::to_string(unresolved) +
              " cached_sites=" + std::to_string(g_icall_site_cache.size()) +
              " profile_calls=" + std::to_string(profile_calls) +
              " usable_calls=" + std::to_string(usable_calls));

    if (automatic_lbr_reuse && g_icall_site_cache.empty()) {
        g_icall_lbr_reuse_error = true;
        XOBO_ERROR("LBR reuse profile contains no target that resolves through bolted_func_map: " +
                   path);
    }
}

// 收集所有已分配的指令地址区间
static void load_code_intervals(const std::string &path) {
    g_code_intervals.clear();

    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        XOBO_WARNING(std::string("code_intervals not found: ") + path);
        return;
    }

    try {
        boost::archive::binary_iarchive ia(ifs);
        ia >> g_code_intervals;

        std::sort(g_code_intervals.begin(), g_code_intervals.end(), [](const code_interval &a, const code_interval &b) {
            if (a.begin != b.begin) return a.begin < b.begin;
            return a.end < b.end;
        });

        std::ostringstream oss;
        oss << "loaded code_intervals: " << path << " count=" << g_code_intervals.size();
        XOBO_INFO(oss.str());

    } catch (const std::exception &e) {
        XOBO_ERROR(std::string("failed to load code_intervals: ") + e.what());
    }
}

// 候选区间是否与已有的区间集合重合
static bool overlaps_live_code(uint64_t begin, uint64_t end) {
    if (begin >= end) return false;
    if (g_code_intervals.empty()) return false;

    auto it = std::lower_bound(g_code_intervals.begin(),
                               g_code_intervals.end(),
                               begin,
                               [](const code_interval &ci, uint64_t addr) { return ci.end <= addr; });

    if (it != g_code_intervals.end()) {
        if (!(end <= it->begin || begin >= it->end)) {
            return true;
        }
    }

    // 防御性检查前一个区间（通常 lower_bound 已足够，但这里更稳）
    if (it != g_code_intervals.begin()) {
        auto prev = std::prev(it);
        if (!(end <= prev->begin || begin >= prev->end)) {
            return true;
        }
    }

    return false;
}

// v1 直接返回，作为对照组
// extern "C" uint64_t indirect_call_finder(uint64_t orig_target) {
//     return orig_target;
// }

// v2 扁平化哈希，统计站点通过该哈希函数得到的热度信息
extern "C" inline uint64_t indirect_call_finder(uint64_t orig_target) {
    if (!fast_map_layout_valid()) return orig_target;
    size_t idx = static_cast<size_t>(hash_addr_stable(orig_target)) & g_fast_map_mask;

    for (size_t probe = 0; probe < g_fast_map_probe_limit && g_fast_map[idx].key != 0; ++probe) {
        if (g_fast_map[idx].key == orig_target) {
            return g_fast_map[idx].value;
        }
        if (g_fast_map_direct_only) break;
        idx = (idx + 1) & g_fast_map_mask;
    }

    return orig_target;
}

//     return orig_target;
// }

// v3 扁平化unordered_map
// extern "C" inline uint64_t indirect_call_finder(uint64_t orig_target) {
//     auto it = g_bolted_func_map.find(orig_target);
//     if (it != g_bolted_func_map.end()) {
//         return it->second;
//     }
//     return orig_target;
// }

// v3 扁平化哈希的调试版本
// extern "C" inline uint64_t indirect_call_finder(uint64_t orig_target,
//                                          uint64_t site_addr,
//                                          uint64_t next_site,
//                                          uint64_t reserved) {
//     (void)reserved;  // 预留参数，后续可扩展

//     static std::atomic<uint64_t> s_total_hits{0};
//     static std::atomic<uint64_t> s_mapped_hits{0};

//     static const bool s_log_enabled =
//         (std::getenv("XOBO_ICALL_FINDER_LOG") != nullptr);

//     const uint64_t hit =
//         s_total_hits.fetch_add(1, std::memory_order_relaxed) + 1;

//     bool mapped = false;
//     uint64_t resolved_target = orig_target;

//     if (!g_fast_map.empty() && g_fast_map_mask != 0) {
//         size_t idx =
//             static_cast<size_t>(hash_addr_stable(orig_target)) & g_fast_map_mask;

//         while (g_fast_map[idx].key != 0) {
//             if (g_fast_map[idx].key == orig_target) {
//                 resolved_target = g_fast_map[idx].value;
//                 mapped = true;
//                 break;
//             }
//             idx = (idx + 1) & g_fast_map_mask;
//         }
//     }

//     if (mapped) {
//         s_mapped_hits.fetch_add(1, std::memory_order_relaxed);
//     }

//     if (s_log_enabled) {
//         const uint64_t mapped_cnt =
//             s_mapped_hits.load(std::memory_order_relaxed);

//         std::ostringstream oss;
//         oss << "icall_finder"
//             << " hit=" << hit
//             << " site=0x" << std::hex << site_addr
//             << " orig=0x" << std::hex << orig_target
//             << " resolved=0x" << std::hex << resolved_target
//             << " next=0x" << std::hex << next_site
//             << " mapped=" << std::dec << (mapped ? 1 : 0)
//             << " mapped_hits=" << mapped_cnt;
//         XOBO_INFO(oss.str());
//     }

//     return resolved_target;
// }

static void emit_u8(std::vector<uint8_t> &code, uint8_t v) { code.push_back(v); }
static void emit_u32(std::vector<uint8_t> &code, uint32_t v) {
    for (int i = 0; i < 4; ++i) code.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFF));
}
static void emit_u64(std::vector<uint8_t> &code, uint64_t v) {
    for (int i = 0; i < 8; ++i) code.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFF));
}
static void patch_u32(std::vector<uint8_t> &code, size_t pos, uint32_t v) {
    for (int i = 0; i < 4; ++i) code[pos + i] = static_cast<uint8_t>((v >> (8 * i)) & 0xFF);
}
static bool fits_push_imm32_return(uint64_t addr) {
    const int64_t sx = static_cast<int64_t>(static_cast<int32_t>(addr));
    return static_cast<uint64_t>(sx) == addr;
}
static bool fits_signed_imm32_u64(uint64_t value) {
    const int64_t sx = static_cast<int64_t>(static_cast<int32_t>(value));
    return static_cast<uint64_t>(sx) == value;
}
static bool fits_signed_imm32_i64(int64_t value) {
    return value >= std::numeric_limits<int32_t>::min() &&
           value <= std::numeric_limits<int32_t>::max();
}
static void emit_push_imm32(std::vector<uint8_t> &code, uint64_t addr) {
    emit_u8(code, 0x68);
    emit_u32(code, static_cast<uint32_t>(static_cast<int32_t>(addr)));
}

// mov [rsp+0x  ], reg
static void emit_store_rsp_disp8_from_reg(std::vector<uint8_t> &code, uint8_t disp8, uint8_t src_reg) {
    uint8_t rex = 0x48;
    if (src_reg & 0x8) rex |= 0x04;
    emit_u8(code, rex);
    emit_u8(code, 0x89);
    uint8_t modrm = static_cast<uint8_t>(0x44 | ((src_reg & 0x7) << 3));
    emit_u8(code, modrm);
    emit_u8(code, 0x24);
    emit_u8(code, disp8);
}
// mov reg, [rsp+0x  ]
static void emit_load_reg_from_rsp_disp8(std::vector<uint8_t> &code, uint8_t dst_reg, uint8_t disp8) {
    uint8_t rex = 0x48;
    if (dst_reg & 0x8) rex |= 0x04;
    emit_u8(code, rex);
    emit_u8(code, 0x8B);
    uint8_t modrm = static_cast<uint8_t>(0x44 | ((dst_reg & 0x7) << 3));
    emit_u8(code, modrm);
    emit_u8(code, 0x24);
    emit_u8(code, disp8);
}

// mov dst_reg, src_reg (64-bit)
static void emit_mov_reg_reg(std::vector<uint8_t> &code, uint8_t dst_reg, uint8_t src_reg) {
    uint8_t rex = 0x48;
    if (src_reg & 0x8) rex |= 0x04;  // R
    if (dst_reg & 0x8) rex |= 0x01;  // B
    emit_u8(code, rex);
    emit_u8(code, 0x89);
    uint8_t modrm = static_cast<uint8_t>(0xC0 | ((src_reg & 0x7) << 3) | (dst_reg & 0x7));
    emit_u8(code, modrm);
}

// mov dst_reg, [base + index*scale + disp32] (64-bit)
// index_reg == 0xFF means no index.
static bool emit_load_reg_from_mem_addr(std::vector<uint8_t> &code,
                                        uint8_t dst_reg,
                                        uint8_t base_reg,
                                        uint8_t index_reg,
                                        uint8_t scale,
                                        int32_t disp) {
    if (base_reg >= 16 || dst_reg >= 16) return false;
    if (scale > 3) return false;

    const bool has_index = (index_reg != 0xFF);
    if (has_index && index_reg >= 16) return false;
    // rsp cannot be encoded as a SIB index. r12 uses the same low bits with
    // REX.X set and is valid.
    if (has_index && index_reg == 4) return false;

    // Always encode with disp32 (mod=10) to keep encoding simple and robust.
    const bool need_sib = has_index || ((base_reg & 0x7) == 4);

    uint8_t rex = 0x48;                               // REX.W
    if (dst_reg & 0x8) rex |= 0x04;                   // R
    if ((base_reg & 0x8) != 0) rex |= 0x01;           // B
    if (has_index && (index_reg & 0x8)) rex |= 0x02;  // X
    emit_u8(code, rex);

    emit_u8(code, 0x8B);  // mov r64, r/m64

    if (!need_sib) {
        uint8_t modrm = static_cast<uint8_t>(0x80 | ((dst_reg & 0x7) << 3) | (base_reg & 0x7));
        emit_u8(code, modrm);
        emit_u32(code, static_cast<uint32_t>(disp));
        return true;
    }

    uint8_t modrm = static_cast<uint8_t>(0x80 | ((dst_reg & 0x7) << 3) | 0x04);  // r/m = 100 -> SIB
    emit_u8(code, modrm);

    uint8_t sib_index = has_index ? (index_reg & 0x7) : 0x4;  // 100 -> no index
    uint8_t sib = static_cast<uint8_t>(((scale & 0x3) << 6) | (sib_index << 3) | (base_reg & 0x7));
    emit_u8(code, sib);
    emit_u32(code, static_cast<uint32_t>(disp));
    return true;
}

// mov reg, imm64 (64-bit)
static void emit_movabs_reg_imm64(std::vector<uint8_t> &code, uint8_t dst_reg, uint64_t imm) {
    uint8_t rex = 0x48;
    if (dst_reg & 0x8) rex |= 0x01;  // B
    emit_u8(code, rex);
    emit_u8(code, static_cast<uint8_t>(0xB8 + (dst_reg & 0x7)));
    emit_u64(code, imm);
}

// mov r64, imm32 (sign-extended). Only use when fits_signed_imm32_u64().
static void emit_mov_reg_imm32(std::vector<uint8_t> &code, uint8_t dst_reg, uint64_t imm) {
    uint8_t rex = 0x48;
    if (dst_reg & 0x8) rex |= 0x01;  // B
    emit_u8(code, rex);
    emit_u8(code, 0xC7);
    emit_u8(code, static_cast<uint8_t>(0xC0 | (dst_reg & 0x7)));  // /0, register form
    emit_u32(code, static_cast<uint32_t>(static_cast<int32_t>(imm)));
}

// cmp r64, imm32 (sign-extended). Only use when fits_signed_imm32_u64().
static void emit_cmp_reg_imm32(std::vector<uint8_t> &code, uint8_t reg, uint64_t imm) {
    uint8_t rex = 0x48;
    if (reg & 0x8) rex |= 0x01;  // B
    emit_u8(code, rex);
    emit_u8(code, 0x81);
    emit_u8(code, static_cast<uint8_t>(0xF8 | (reg & 0x7)));  // /7 cmp, register form
    emit_u32(code, static_cast<uint32_t>(static_cast<int32_t>(imm)));
}

// cmp lhs_reg, rhs_reg (64-bit). Equality checks are insensitive to operand order,
// but keep the mnemonic intent readable for generated inline-cache probes.
static void emit_cmp_reg_reg(std::vector<uint8_t> &code, uint8_t lhs_reg, uint8_t rhs_reg) {
    uint8_t rex = 0x48;
    if (rhs_reg & 0x8) rex |= 0x04;  // R
    if (lhs_reg & 0x8) rex |= 0x01;  // B
    emit_u8(code, rex);
    emit_u8(code, 0x39);  // cmp r/m64, r64
    emit_u8(code, static_cast<uint8_t>(0xC0 | ((rhs_reg & 0x7) << 3) | (lhs_reg & 0x7)));
}

static size_t emit_jmp_rel32_placeholder(std::vector<uint8_t> &code) {
    emit_u8(code, 0xE9);
    size_t rel_pos = code.size();
    emit_u32(code, 0);
    return rel_pos;
}

static size_t emit_jne_rel32_placeholder(std::vector<uint8_t> &code) {
    emit_u8(code, 0x0F);
    emit_u8(code, 0x85);  // jne rel32
    size_t rel_pos = code.size();
    emit_u32(code, 0);
    return rel_pos;
}

// call rax
static void emit_call_rax(std::vector<uint8_t> &code) {
    emit_u8(code, 0xFF);
    emit_u8(code, 0xD0);
}

static void emit_sub_rsp_imm32(std::vector<uint8_t> &code, uint32_t imm) {
    emit_u8(code, 0x48);
    emit_u8(code, 0x81);
    emit_u8(code, 0xEC);
    emit_u32(code, imm);
}

static void emit_add_rsp_imm32(std::vector<uint8_t> &code, uint32_t imm) {
    emit_u8(code, 0x48);
    emit_u8(code, 0x81);
    emit_u8(code, 0xC4);
    emit_u32(code, imm);
}

static void emit_jmp_reg(std::vector<uint8_t> &code, uint8_t reg) {
    uint8_t rex = 0x40;
    if (reg & 0x8) rex |= 0x01;  // REX.B
    emit_u8(code, rex);
    emit_u8(code, 0xFF);
    emit_u8(code, static_cast<uint8_t>(0xE0 | (reg & 0x7)));  // /4 jmp r/m64
}

///// profile新增helper开始

static void build_indirect_call_site_hit_table(const std::vector<uint64_t> &installed_sites,
                                               const std::string &data_path) {
    g_icall_profile_hits_output_path = data_path + "/indirect_call_profile_hits.txt";

    if (installed_sites.empty()) {
        g_icall_site_hits.reset();
        g_icall_site_hits_capacity = 0;
        g_icall_site_hits_mask = 0;
        XOBO_WARNING("build_indirect_call_site_hit_table: installed_sites is empty");
        return;
    }

    size_t cap = next_pow2_size(installed_sites.size() * 2);
    if (cap < 16) cap = 16;

    g_icall_site_hits.reset(new IcallSiteHitEntry[cap]());
    g_icall_site_hits_capacity = cap;
    g_icall_site_hits_mask = cap - 1;

    for (uint64_t site_addr : installed_sites) {
        size_t idx = static_cast<size_t>(hash_addr_stable(site_addr)) & g_icall_site_hits_mask;

        while (g_icall_site_hits[idx].key != 0 && g_icall_site_hits[idx].key != site_addr) {
            idx = (idx + 1) & g_icall_site_hits_mask;
        }

        if (g_icall_site_hits[idx].key == 0) {
            g_icall_site_hits[idx].key = site_addr;
            g_icall_site_hits[idx].hits = 0;
        }
    }

    XOBO_INFO("built indirect_call_site_hit_table: installed_sites=" + std::to_string(installed_sites.size()) +
              " capacity=" + std::to_string(cap));
}

static inline void record_indirect_call_site_hit(uint64_t site_addr) {
    if (!g_icall_site_hits || g_icall_site_hits_mask == 0) return;

    size_t idx = static_cast<size_t>(hash_addr_stable(site_addr)) & g_icall_site_hits_mask;

    while (g_icall_site_hits[idx].key != 0) {
        if (g_icall_site_hits[idx].key == site_addr) {
            auto *p = reinterpret_cast<std::atomic<uint64_t> *>(&g_icall_site_hits[idx].hits);
            p->fetch_add(1, std::memory_order_relaxed);
            return;
        }
        idx = (idx + 1) & g_icall_site_hits_mask;
    }
}

static void dump_indirect_call_profile_hits(const std::string &out_path) {
    std::vector<std::pair<uint64_t, uint64_t>> items;
    items.reserve(1024);

    if (g_icall_site_hits && g_icall_site_hits_capacity > 0) {
        for (size_t i = 0; i < g_icall_site_hits_capacity; ++i) {
            uint64_t site = g_icall_site_hits[i].key;
            if (site == 0) continue;

            const auto *p = reinterpret_cast<const std::atomic<uint64_t> *>(&g_icall_site_hits[i].hits);
            uint64_t cnt = p->load(std::memory_order_relaxed);
            if (cnt == 0) continue;

            items.emplace_back(site, cnt);
        }
    }

    std::sort(items.begin(), items.end(), [](const auto &a, const auto &b) {
        if (a.second != b.second) return a.second > b.second;
        return a.first < b.first;
    });

    const std::string tmp_path = out_path + ".tmp";
    std::ofstream ofs(tmp_path, std::ios::trunc);
    if (!ofs) {
        XOBO_ERROR("failed to open icall profile tmp output: " + tmp_path);
        return;
    }

    for (const auto &[site, cnt] : items) {
        ofs << "0x" << std::hex << site << std::dec << " " << cnt << "\n";
    }
    ofs.close();

    if (std::rename(tmp_path.c_str(), out_path.c_str()) != 0) {
        XOBO_ERROR("failed to rename tmp profile file to final output: " + out_path);
        return;
    }

    uint64_t sum_hits = 0;
    uint64_t max_hit = 0;
    for (const auto &[site, cnt] : items) {
        (void)site;
        sum_hits += cnt;
        if (cnt > max_hit) max_hit = cnt;
    }

    XOBO_INFO("dumped indirect_call_profile_hits: " + out_path + " count=" + std::to_string(items.size()));

    XOBO_INFO("indirect_call_profile_hits summary: nonzero_sites=" + std::to_string(items.size()) +
              " sum_hits=" + std::to_string(sum_hits) + " max_hit=" + std::to_string(max_hit));
}

static void dump_indirect_call_profile_hits_at_exit() {
    if (g_icall_profile_hits_output_path.empty()) return;
    dump_indirect_call_profile_hits(g_icall_profile_hits_output_path);
}

static void dump_icall_site_target_profile() {
    if (g_icall_site_target_output_path.empty()) return;
    bool expected = false;
    if (!g_icall_site_target_dumping.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return;
    }

    struct Item {
        uint64_t site;
        uint64_t orig;
        uint64_t hits;
    };
    std::vector<Item> items;
    if (g_icall_site_target_hits && g_icall_site_target_hits_capacity > 0) {
        items.reserve(1024);
        for (size_t i = 0; i < g_icall_site_target_hits_capacity; ++i) {
            const IcallSiteTargetHitEntry &entry = g_icall_site_target_hits[i];
            if (__atomic_load_n(&entry.state, __ATOMIC_ACQUIRE) != 2 ||
                entry.site == 0 || entry.orig_target == 0) {
                continue;
            }
            uint64_t hits = __atomic_load_n(&entry.hits, __ATOMIC_RELAXED);
            if (hits == 0) continue;
            items.push_back(Item{entry.site, entry.orig_target, hits});
        }
    }

    std::sort(items.begin(), items.end(), [](const Item &a, const Item &b) {
        if (a.site != b.site) return a.site < b.site;
        if (a.hits != b.hits) return a.hits > b.hits;
        return a.orig < b.orig;
    });

    const std::string tmp_path = g_icall_site_target_output_path + ".tmp." +
                                 std::to_string(static_cast<long long>(getpid()));
    std::ofstream ofs(tmp_path, std::ios::trunc);
    if (!ofs) {
        XOBO_ERROR("failed to open site-target profile tmp output: " + tmp_path);
        g_icall_site_target_dumping.store(false, std::memory_order_release);
        return;
    }

    uint64_t current_site = 0;
    uint64_t rank = 0;
    uint64_t nonzero_sites = 0;
    uint64_t sum_hits = 0;
    for (const Item &item : items) {
        if (item.site != current_site) {
            current_site = item.site;
            rank = 0;
            ++nonzero_sites;
        }
        ++rank;
        sum_hits += item.hits;
        ofs << "site=0x" << std::hex << item.site
            << " orig=0x" << item.orig
            << std::dec << " hits=" << item.hits
            << " rank=" << rank << "\n";
    }
    ofs << "summary pairs=" << items.size()
        << " sites=" << nonzero_sites
        << " calls=" << sum_hits
        << " dropped_pairs="
        << (g_icall_site_target_header == nullptr
                ? 0
                : __atomic_load_n(&g_icall_site_target_header->dropped_pairs, __ATOMIC_RELAXED))
        << "\n";
    ofs.close();

    if (std::rename(tmp_path.c_str(), g_icall_site_target_output_path.c_str()) != 0) {
        XOBO_ERROR("failed to rename site-target profile output: " + g_icall_site_target_output_path);
        g_icall_site_target_dumping.store(false, std::memory_order_release);
        return;
    }

    // XOBO_INFO("dumped icall site-target profile: " + g_icall_site_target_output_path +
    //           " pairs=" + std::to_string(items.size()) +
    //           " sites=" + std::to_string(nonzero_sites) +
    //           " sum_hits=" + std::to_string(sum_hits));
    g_icall_site_target_dumping.store(false, std::memory_order_release);
}

static void dump_icall_site_target_profile_at_exit() {
    dump_icall_site_target_profile();
}

static void register_icall_runtime_site_profile(uint64_t site_addr,
                                                uint64_t next_site,
                                                const indirect_call_site_info &info) {
    if (site_addr == 0) return;
    if (g_icall_runtime_site_profiles.find(site_addr) != g_icall_runtime_site_profiles.end()) return;

    auto profile = std::make_unique<IcallRuntimeSiteProfile>();
    profile->kind = static_cast<uint8_t>(info.kind);
    profile->insn_len = info.insn_len;
    profile->target_reg = info.target_reg;
    profile->base_reg = info.base_reg;
    profile->index_reg = info.index_reg;
    profile->scale = info.scale;
    profile->disp = info.disp;
    profile->site = site_addr;
    profile->owner = static_cast<uint64_t>(info.belonged_func);
    profile->next_site = next_site;
    g_icall_runtime_site_profiles.emplace(site_addr, std::move(profile));
}

static inline void record_icall_runtime_site_profile(uint64_t site_addr,
                                                     bool mapped,
                                                     bool in_range,
                                                     bool out_of_range_moved_entry) {
    auto it = g_icall_runtime_site_profiles.find(site_addr);
    if (it == g_icall_runtime_site_profiles.end()) return;
    IcallRuntimeSiteProfile *profile = it->second.get();
    profile->total.fetch_add(1, std::memory_order_relaxed);
    if (mapped) profile->mapped.fetch_add(1, std::memory_order_relaxed);
    if (in_range) profile->in_range.fetch_add(1, std::memory_order_relaxed);
    if (out_of_range_moved_entry) {
        profile->out_of_range_moved_entry.fetch_add(1, std::memory_order_relaxed);
    }
}

static void dump_icall_site_summary_profile() {
    if (g_icall_site_summary_output_path.empty()) return;
    bool expected = false;
    if (!g_icall_site_summary_dumping.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return;
    }

    struct Item {
        uint8_t kind;
        uint8_t insn_len;
        uint8_t target_reg;
        uint8_t base_reg;
        uint8_t index_reg;
        uint8_t scale;
        int32_t disp;
        uint64_t site;
        uint64_t owner;
        uint64_t next_site;
        uint64_t total;
        uint64_t mapped;
        uint64_t in_range;
        uint64_t out_of_range_moved_entry;
        uint64_t probe_steps;
        uint64_t unique_targets;
        uint64_t target_min;
        uint64_t target_max;
    };
    std::unordered_map<uint64_t, Item> aggregate;
    aggregate.reserve(g_icall_runtime_site_profiles.size());
    for (const auto &kv : g_icall_runtime_site_profiles) {
        const IcallRuntimeSiteProfile &p = *kv.second;
        aggregate.emplace(kv.first,
                          Item{p.kind,
                               p.insn_len,
                               p.target_reg,
                               p.base_reg,
                               p.index_reg,
                               p.scale,
                               p.disp,
                               p.site,
                               p.owner,
                               p.next_site,
                               0,
                               0,
                               0,
                               0,
                               0,
                               0,
                               std::numeric_limits<uint64_t>::max(),
                               0});
    }

    // The site-target table is MAP_SHARED, so this snapshot aggregates every
    // PostgreSQL backend. Classification is intentionally repeated here using
    // the same map/range rules as the runtime finder, avoiding more hot-path
    // counters for each category.
    if (g_icall_site_target_hits != nullptr) {
        for (size_t i = 0; i < g_icall_site_target_hits_capacity; ++i) {
            const IcallSiteTargetHitEntry &entry = g_icall_site_target_hits[i];
            if (__atomic_load_n(&entry.state, __ATOMIC_ACQUIRE) != 2) continue;
            const uint64_t hits = __atomic_load_n(&entry.hits, __ATOMIC_RELAXED);
            if (hits == 0) continue;
            auto it = aggregate.find(entry.site);
            if (it == aggregate.end()) continue;
            Item &item = it->second;
            item.total += hits;
            ++item.unique_targets;
            item.target_min = std::min(item.target_min, entry.orig_target);
            item.target_max = std::max(item.target_max, entry.orig_target);

            const bool in_range = g_bolted_min_orig <= g_bolted_max_orig &&
                                  entry.orig_target >= g_bolted_min_orig &&
                                  entry.orig_target <= g_bolted_max_orig;
            if (in_range) item.in_range += hits;
            if (!in_range && is_moved_func_runtime_entry(entry.orig_target)) {
                item.out_of_range_moved_entry += hits;
            }

            if (g_fast_map_mask != 0) {
                size_t idx = static_cast<size_t>(hash_addr_stable(entry.orig_target)) & g_fast_map_mask;
                for (size_t probe = 0;
                     probe < g_fast_map_probe_limit && g_fast_map[idx].key != 0;
                     ++probe) {
                    item.probe_steps += hits;
                    if (g_fast_map[idx].key == entry.orig_target) {
                        item.mapped += hits;
                        break;
                    }
                    if (g_fast_map_direct_only) break;
                    idx = (idx + 1) & g_fast_map_mask;
                }
            }
        }
    }

    std::vector<Item> items;
    items.reserve(aggregate.size());
    for (const auto &kv : aggregate) {
        if (kv.second.total != 0) items.push_back(kv.second);
    }

    std::sort(items.begin(), items.end(), [](const Item &a, const Item &b) {
        if (a.total != b.total) return a.total > b.total;
        return a.site < b.site;
    });

    const std::string tmp_path = g_icall_site_summary_output_path + ".tmp." +
                                 std::to_string(static_cast<long long>(getpid()));
    std::ofstream ofs(tmp_path, std::ios::trunc);
    if (!ofs) {
        XOBO_ERROR("failed to open icall site summary tmp output: " + tmp_path);
        g_icall_site_summary_dumping.store(false, std::memory_order_release);
        return;
    }

    uint64_t total_calls = 0;
    for (const Item &item : items) {
        const uint64_t out_of_range =
            (item.total >= item.in_range) ? (item.total - item.in_range) : 0;
        const uint64_t out_of_range_other =
            (out_of_range >= item.out_of_range_moved_entry)
                ? (out_of_range - item.out_of_range_moved_entry)
                : 0;
        total_calls += item.total;

        ofs << "site=0x" << std::hex << item.site
            << " owner=0x" << item.owner
            << " next=0x" << item.next_site
            << std::dec
            << " total=" << item.total
            << " unique_targets=" << item.unique_targets
            << " target_min=0x" << std::hex
            << (item.target_min == std::numeric_limits<uint64_t>::max() ? 0 : item.target_min)
            << " target_max=0x" << item.target_max
            << std::dec
            << " mapped=" << item.mapped
            << " in_range_original_target=" << item.in_range
            << " in_range_unmapped=" << (item.in_range >= item.mapped ? item.in_range - item.mapped : 0)
            << " out_of_range_moved_entry=" << item.out_of_range_moved_entry
            << " out_of_range_other=" << out_of_range_other
            << " mapped_pct=" << std::fixed << std::setprecision(4)
            << (item.total == 0 ? 0.0 : item.mapped * 100.0 / item.total)
            << " in_range_pct="
            << (item.total == 0 ? 0.0 : item.in_range * 100.0 / item.total)
            << " moved_entry_pct="
            << (item.total == 0 ? 0.0 : item.out_of_range_moved_entry * 100.0 / item.total)
            << " avg_probe_steps="
            << (item.total == 0 ? 0.0 : static_cast<double>(item.probe_steps) / item.total)
            << std::defaultfloat
            << " kind=" << icall_kind_name(item.kind)
            << " insn_len=" << static_cast<int>(item.insn_len)
            << " target_reg=" << static_cast<int>(item.target_reg)
            << " base_reg=" << static_cast<int>(item.base_reg)
            << " index_reg=" << static_cast<int>(item.index_reg)
            << " scale=" << static_cast<int>(item.scale)
            << " disp=" << item.disp
            << "\n";
    }
    ofs << "summary sites=" << items.size()
        << " calls=" << total_calls << "\n";
    ofs.close();

    if (std::rename(tmp_path.c_str(), g_icall_site_summary_output_path.c_str()) != 0) {
        XOBO_ERROR("failed to rename icall site summary output: " + g_icall_site_summary_output_path);
        g_icall_site_summary_dumping.store(false, std::memory_order_release);
        return;
    }
    g_icall_site_summary_dumping.store(false, std::memory_order_release);
}

static void dump_icall_site_summary_profile_at_exit() {
    dump_icall_site_summary_profile();
}

static void dump_indirect_call_target_coverage() {
    if (g_icall_target_coverage_output_path.empty()) return;
    bool expected = false;
    if (!g_icall_target_coverage_dumping.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return;
    }

    const uint64_t total = g_icall_target_coverage.total_calls.load(std::memory_order_relaxed);
    const uint64_t mapped = g_icall_target_coverage.mapped_calls.load(std::memory_order_relaxed);
    const uint64_t in_range = g_icall_target_coverage.in_range_calls.load(std::memory_order_relaxed);
    const uint64_t probes = g_icall_target_coverage.probe_steps.load(std::memory_order_relaxed);

    const uint64_t all_out_of_range =
        (total >= in_range) ? (total - in_range) : 0;

    const uint64_t all_out_of_range_moved_entry =
        g_icall_target_coverage.out_of_range_moved_entry_calls.load(std::memory_order_relaxed);

    const std::string tmp_path = g_icall_target_coverage_output_path + ".tmp";
    std::ofstream ofs(tmp_path, std::ios::trunc);
    if (!ofs) {
        XOBO_ERROR("failed to open target coverage tmp output: " + tmp_path);
        g_icall_target_coverage_dumping.store(false, std::memory_order_release);
        return;
    }

    auto pct = [](uint64_t n, uint64_t d) -> double {
        return d == 0 ? 0.0 : (static_cast<double>(n) * 100.0 / static_cast<double>(d));
    };

    ofs << std::fixed << std::setprecision(4);
    ofs << "all_calls " << total << "\n";
    ofs << "all_mapped_calls " << mapped << "\n";
    ofs << "all_in_bolted_addr_range_calls " << in_range << "\n";
    ofs << "all_out_of_range_calls " << (total - in_range) << "\n";
    ofs << "all_out_of_range_moved_entry_calls "
        << all_out_of_range_moved_entry << "\n";
    ofs << "all_out_of_range_not_moved_entry_calls "
        << (all_out_of_range >= all_out_of_range_moved_entry
                ? all_out_of_range - all_out_of_range_moved_entry
                : 0)
        << "\n";
    ofs << "all_out_of_range_moved_entry_pct "
        << pct(all_out_of_range_moved_entry, all_out_of_range) << "\n";
    ofs << "all_in_range_unmapped_calls " << (in_range >= mapped ? in_range - mapped : 0) << "\n";
    ofs << "all_mapped_pct " << pct(mapped, total) << "\n";
    ofs << "all_in_range_pct " << pct(in_range, total) << "\n";
    ofs << "all_avg_probe_steps " << (total == 0 ? 0.0 : static_cast<double>(probes) / static_cast<double>(total)) << "\n";
    ofs << "map_min_orig 0x" << std::hex << g_bolted_min_orig << "\n";
    ofs << "map_max_orig 0x" << std::hex << g_bolted_max_orig << "\n";

    std::vector<std::pair<uint64_t, uint64_t>> mapped_targets;
    if (g_icall_mapped_target_hits && g_icall_mapped_target_hits_capacity > 0) {
        for (size_t i = 0; i < g_icall_mapped_target_hits_capacity; ++i) {
            uint64_t target = g_icall_mapped_target_hits[i].key;
            if (target == 0) continue;
            const auto *p = reinterpret_cast<const std::atomic<uint64_t> *>(&g_icall_mapped_target_hits[i].hits);
            uint64_t cnt = p->load(std::memory_order_relaxed);
            if (cnt == 0) continue;
            mapped_targets.emplace_back(target, cnt);
        }
    }
    std::sort(mapped_targets.begin(), mapped_targets.end(), [](const auto &a, const auto &b) {
        if (a.second != b.second) return a.second > b.second;
        return a.first < b.first;
    });

    ofs << std::dec;
    ofs << "mapped_target_unique " << mapped_targets.size() << "\n";
    ofs << "mapped_target_top";
    const size_t show_targets = std::min<size_t>(20, mapped_targets.size());
    for (size_t i = 0; i < show_targets; ++i) {
        const uint64_t target = mapped_targets[i].first;
        const uint64_t cnt = mapped_targets[i].second;
        ofs << " 0x" << std::hex << target << std::dec << ":" << cnt;
    }
    ofs << "\n";
    ofs.close();

    if (std::rename(tmp_path.c_str(), g_icall_target_coverage_output_path.c_str()) != 0) {
        XOBO_ERROR("failed to rename target coverage tmp output: " + g_icall_target_coverage_output_path);
        g_icall_target_coverage_dumping.store(false, std::memory_order_release);
        return;
    }

    // XOBO_INFO("dumped indirect_call_target_coverage: " + g_icall_target_coverage_output_path +
    //           " total_calls=" + std::to_string(total) +
    //           " mapped_calls=" + std::to_string(mapped));
    g_icall_target_coverage_dumping.store(false, std::memory_order_release);
}

static void dump_indirect_call_target_coverage_at_exit() {
    dump_indirect_call_target_coverage();
}

static void icall_profile_dump_thread_main() {
    const unsigned interval_sec = 10;

    XOBO_INFO("icall profile dump thread started, interval=" + std::to_string(interval_sec) + "s");

    while (!g_icall_profile_dump_thread_stop.load(std::memory_order_relaxed)) {
        sleep(interval_sec);

        if (g_icall_profile_dump_thread_stop.load(std::memory_order_relaxed)) {
            break;
        }

        if (!g_icall_profile_hits_output_path.empty()) {
            dump_indirect_call_profile_hits(g_icall_profile_hits_output_path);
        }
        if (!g_icall_target_coverage_output_path.empty()) {
            dump_indirect_call_target_coverage();
        }
        if (!g_icall_site_target_output_path.empty()) {
            dump_icall_site_target_profile();
        }
        if (!g_icall_site_summary_output_path.empty()) {
            dump_icall_site_summary_profile();
        }
        if (!g_icall_backend_calls_output_path.empty()) {
            dump_shared_backend_icall_stats();
        }
    }

    XOBO_INFO("icall profile dump thread exiting");
}

static void start_icall_profile_dump_thread_if_needed() {
    // Creating a helper thread lazily from the first instrumented call is not
    // safe for every target runtime (HAProxy can reject pthread_create after
    // startup). Exit handlers still provide the normal profile dump path.
    if (std::getenv("XOBO_ICALL_PROFILE_PERIODIC_DUMP") == nullptr) {
        return;
    }

    bool expected = false;
    if (!g_icall_profile_dump_thread_started.compare_exchange_strong(expected, true, std::memory_order_relaxed)) {
        return;
    }

    g_icall_profile_dump_thread_stop.store(false, std::memory_order_relaxed);
    try {
        g_icall_profile_dump_thread = std::thread(icall_profile_dump_thread_main);
        g_icall_profile_dump_thread.detach();
    } catch (const std::system_error &e) {
        g_icall_profile_dump_thread_started.store(false, std::memory_order_relaxed);
        XOBO_WARNING(std::string("failed to start periodic icall profile dump thread; "
                                 "continue with exit-time dumps: ") +
                     e.what());
        return;
    }

    XOBO_INFO("started background icall profile dump thread");
}

extern "C" uint64_t indirect_call_finder_profile(uint64_t orig_target,
                                                 uint64_t site_addr,
                                                 uint64_t next_site,
                                                 uint64_t flags) {
    static std::atomic<uint64_t> s_total_hits{0};
    static std::atomic<uint64_t> s_mapped_hits{0};

    static const bool s_log_enabled = (std::getenv("XOBO_ICALL_FINDER_LOG") != nullptr);
    const bool no_remap = (flags & 0x1) != 0;

    const uint64_t hit = s_total_hits.fetch_add(1, std::memory_order_relaxed) + 1;

    // 新增：按 site_addr 统计命中
    record_indirect_call_site_hit(site_addr);
    record_icall_site_target_hit(site_addr, orig_target);

    bool mapped = false;
    bool in_range = false;
    uint64_t resolved_target = orig_target;
    uint64_t probe_steps = 0;

    if (g_bolted_min_orig <= g_bolted_max_orig) {
        in_range = (orig_target >= g_bolted_min_orig && orig_target <= g_bolted_max_orig);
    }

    const bool out_of_range = !in_range;
    const bool out_of_range_moved_entry =
        out_of_range && is_moved_func_runtime_entry(orig_target);

    if (g_fast_map_mask != 0) {
        size_t idx = static_cast<size_t>(hash_addr_stable(orig_target)) & g_fast_map_mask;

        for (size_t probe = 0; probe < g_fast_map_probe_limit && g_fast_map[idx].key != 0; ++probe) {
            ++probe_steps;
            if (g_fast_map[idx].key == orig_target) {
                resolved_target = g_fast_map[idx].value;
                mapped = true;
                break;
            }
            if (g_fast_map_direct_only) break;
            idx = (idx + 1) & g_fast_map_mask;
        }
    }

    if (mapped) {
        s_mapped_hits.fetch_add(1, std::memory_order_relaxed);
        record_mapped_target_hit(resolved_target);
    }
    if (no_remap) {
        resolved_target = orig_target;
    }
    record_icall_runtime_site_profile(site_addr,
                                      mapped,
                                      in_range,
                                      out_of_range_moved_entry);
    record_shared_backend_icall(mapped, in_range, probe_steps);

    const uint64_t total_after = g_icall_target_coverage.total_calls.fetch_add(1, std::memory_order_relaxed) + 1;
    g_icall_target_coverage.probe_steps.fetch_add(probe_steps, std::memory_order_relaxed);
    if (mapped) g_icall_target_coverage.mapped_calls.fetch_add(1, std::memory_order_relaxed);
    if (in_range) g_icall_target_coverage.in_range_calls.fetch_add(1, std::memory_order_relaxed);
    if (out_of_range_moved_entry) {
        g_icall_target_coverage.out_of_range_moved_entry_calls.fetch_add(1, std::memory_order_relaxed);
    }
    if ((total_after & ((1ull << 20) - 1)) == 0) {
        dump_indirect_call_target_coverage();
        dump_icall_site_target_profile();
        dump_icall_site_summary_profile();
        dump_shared_backend_icall_stats();
        start_icall_profile_dump_thread_if_needed();
    }

    if (s_log_enabled) {
        const uint64_t mapped_cnt = s_mapped_hits.load(std::memory_order_relaxed);

        std::ostringstream oss;
        oss << "icall_finder"
            << " hit=" << hit << " site=0x" << std::hex << site_addr << " orig=0x" << std::hex << orig_target
            << " resolved=0x" << std::hex << resolved_target << " next=0x" << std::hex << next_site
            << " mapped=" << std::dec << (mapped ? 1 : 0)
            << " in_range=" << (in_range ? 1 : 0)
            << " probes=" << probe_steps
            << " mapped_hits=" << mapped_cnt;
        XOBO_INFO(oss.str());
    }

    return resolved_target;
}

///// profile新增helper结束

struct tramp_pool {
    uint64_t base;
    size_t capacity;
    size_t used;
    bool near_site;
};

static std::vector<tramp_pool> g_tramp_pools;

static inline size_t align_up_size(size_t v, size_t align) { return (v + align - 1) & ~(align - 1); }

static bool is_rel32_distance_ok(uint64_t source, uint64_t target, uint64_t insn_len = 5) {
    int64_t rel = static_cast<int64_t>(target) - static_cast<int64_t>(source + insn_len);
    return rel >= INT32_MIN && rel <= INT32_MAX;
}

static void *try_map_pool_at(uint64_t hint, size_t pool_size) {
#ifdef MAP_FIXED_NOREPLACE
    int flags = MAP_ANONYMOUS | MAP_PRIVATE | MAP_FIXED_NOREPLACE;
    return mmap(reinterpret_cast<void *>(hint), pool_size, PROT_READ | PROT_WRITE | PROT_EXEC, flags, -1, 0);
#else
    (void)hint;
    (void)pool_size;
    return MAP_FAILED;
#endif
}

// 建池：尽量在site附近准备一大片RX空间
static bool create_tramp_pool_near(uint64_t site, size_t min_capacity) {
    constexpr size_t DEFAULT_POOL_SIZE = 2 * 1024 * 1024;
    const size_t pool_size = align_up_size(std::max(min_capacity, DEFAULT_POOL_SIZE), MMAP_PAGE_SIZE);

    const uint64_t site_page = site & (~MMAP_PAGE_OFFSET);
    const int64_t offsets[] = {
        0,
        16LL * 1024 * 1024,
        -16LL * 1024 * 1024,
        64LL * 1024 * 1024,
        -64LL * 1024 * 1024,
        256LL * 1024 * 1024,
        -256LL * 1024 * 1024,
        512LL * 1024 * 1024,
        -512LL * 1024 * 1024,
        1024LL * 1024 * 1024,
        -1024LL * 1024 * 1024,
        1536LL * 1024 * 1024,
        -1536LL * 1024 * 1024,
    };

    for (int64_t off : offsets) {
        int64_t cand = static_cast<int64_t>(site_page) + off;
        if (cand <= 0) continue;
        uint64_t hint = static_cast<uint64_t>(cand) & (~MMAP_PAGE_OFFSET);
        if (!is_rel32_distance_ok(site, hint)) continue;

        void *mapped = try_map_pool_at(hint, pool_size);
        if (mapped != MAP_FAILED) {
            g_tramp_pools.push_back(tramp_pool{reinterpret_cast<uint64_t>(mapped), pool_size, 0, true});
            return true;
        }
    }

    void *mapped = mmap(reinterpret_cast<void *>(site_page),
                        pool_size,
                        PROT_READ | PROT_WRITE | PROT_EXEC,
                        MAP_ANONYMOUS | MAP_PRIVATE,
                        -1,
                        0);
    if (mapped == MAP_FAILED) {
        mapped = mmap(nullptr, pool_size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    }
    if (mapped == MAP_FAILED) {
        return false;
    }

    const uint64_t base = reinterpret_cast<uint64_t>(mapped);
    const bool near = is_rel32_distance_ok(site, base);
    g_tramp_pools.push_back(tramp_pool{base, pool_size, 0, near});
    return true;
}
// 从池里切片，优先保证对当前site的rel32可达性，并拿具体地址，按需触发建新池
static void *alloc_tramp_from_pool(uint64_t site, size_t code_size) {
    const size_t need = align_up_size(code_size, 16);

    for (auto &pool : g_tramp_pools) {
        if (pool.capacity - pool.used < need) continue;
        uint64_t cand = pool.base + pool.used;
        if (!is_rel32_distance_ok(site, cand)) continue;
        pool.used += need;
        return reinterpret_cast<void *>(cand);
    }

    if (!create_tramp_pool_near(site, need)) {
        return MAP_FAILED;
    }

    auto &pool = g_tramp_pools.back();
    if (pool.capacity < need) return MAP_FAILED;
    uint64_t cand = pool.base + pool.used;
    pool.used += need;
    return reinterpret_cast<void *>(cand);
}

// 把[addr,addr+len]覆盖到的所有内存页统一改成指定权限（prot），即先改成可写再补丁，补丁完再改回可执行
static bool set_page_prot_for_range(FILE *recordFile, uint64_t addr, size_t len, int prot) {
    if (len == 0) return true;
    uint64_t page_begin = addr & (~MMAP_PAGE_OFFSET);
    uint64_t page_end = (addr + len - 1) & (~MMAP_PAGE_OFFSET);
    for (uint64_t p = page_begin; p <= page_end; p += MMAP_PAGE_SIZE) {
        if (mprotect(reinterpret_cast<void *>(p), MMAP_PAGE_SIZE, prot) != 0) {
            print_err_and_exit(recordFile,
                               "mprotect",
                               static_cast<long>(addr),
                               static_cast<long>(len),
                               static_cast<long>(p));
            return false;
        }
    }
    return true;
}

// // Decode common x86-64 NOP encodings used as alignment padding.
// // Return consumed length on success, 0 otherwise.
// 协助代码空洞的判断
static size_t decode_nop_len_at(const uint8_t *p, size_t remain) {
    if (remain >= 1 && p[0] == 0x90) return 1;
    if (remain >= 2 && p[0] == 0x66 && p[1] == 0x90) return 2;

    if (remain >= 3 && p[0] == 0x0F && p[1] == 0x1F && p[2] == 0x00) return 3;
    if (remain >= 4 && p[0] == 0x0F && p[1] == 0x1F && p[2] == 0x40 && p[3] == 0x00) return 4;
    if (remain >= 5 && p[0] == 0x0F && p[1] == 0x1F && p[2] == 0x44 && p[3] == 0x00 && p[4] == 0x00) return 5;
    if (remain >= 6 && p[0] == 0x66 && p[1] == 0x0F && p[2] == 0x1F && p[3] == 0x44 && p[4] == 0x00 && p[5] == 0x00)
        return 6;
    if (remain >= 7 && p[0] == 0x0F && p[1] == 0x1F && p[2] == 0x80 && p[3] == 0x00 && p[4] == 0x00 && p[5] == 0x00 &&
        p[6] == 0x00)
        return 7;
    if (remain >= 8 && p[0] == 0x0F && p[1] == 0x1F && p[2] == 0x84 && p[3] == 0x00 && p[4] == 0x00 && p[5] == 0x00 &&
        p[6] == 0x00 && p[7] == 0x00)
        return 8;
    if (remain >= 9 && p[0] == 0x66 && p[1] == 0x0F && p[2] == 0x1F && p[3] == 0x84 && p[4] == 0x00 && p[5] == 0x00 &&
        p[6] == 0x00 && p[7] == 0x00 && p[8] == 0x00)
        return 9;

    return 0;
}

// 小岛是否被真的占用以及已占用的集合
struct used_island_range {
    uint64_t begin;
    uint64_t end;  // [begin, end)
};

static std::vector<used_island_range> g_used_islands;

static bool overlaps_used_island(uint64_t begin, uint64_t end) {
    for (const auto &r : g_used_islands) {
        if (!(end <= r.begin || begin >= r.end)) {
            return true;
        }
    }
    return false;
}

static void mark_used_island(uint64_t begin, uint64_t end) { g_used_islands.push_back({begin, end}); }

struct cave_range {
    uint64_t begin;
    uint64_t end;  // [begin, end)
};

static std::vector<cave_range> scan_padding_caves(uint64_t begin, uint64_t end) {
    std::vector<cave_range> caves;
    if (begin >= end) return caves;

    uint64_t cur = begin;
    while (cur < end) {
        const uint8_t *p = reinterpret_cast<const uint8_t *>(cur);
        size_t remain = static_cast<size_t>(end - cur);

        size_t tok_len = 0;
        if (*p == 0xCC) {
            tok_len = 1;
        } else {
            tok_len = decode_nop_len_at(p, remain);
        }

        if (tok_len == 0) {
            ++cur;
            continue;
        }

        uint64_t run_begin = cur;
        cur += tok_len;

        while (cur < end) {
            p = reinterpret_cast<const uint8_t *>(cur);
            remain = static_cast<size_t>(end - cur);

            if (*p == 0xCC) {
                ++cur;
                continue;
            }

            tok_len = decode_nop_len_at(p, remain);
            if (tok_len == 0) break;
            cur += tok_len;
        }

        caves.push_back({run_begin, cur});
    }

    return caves;
}

// 从一个连续洞里扣掉 [blk_begin, blk_end)
static std::vector<cave_range> subtract_blocked_range(const cave_range &src, uint64_t blk_begin, uint64_t blk_end) {
    std::vector<cave_range> out;

    // 不相交
    if (blk_end <= src.begin || blk_begin >= src.end) {
        out.push_back(src);
        return out;
    }

    // 左半段
    if (blk_begin > src.begin) {
        out.push_back({src.begin, blk_begin});
    }

    // 右半段
    if (blk_end < src.end) {
        out.push_back({blk_end, src.end});
    }

    return out;
}

// 在候选洞集合中扣掉“当前 site 指令范围”和“已占用岛”
static std::vector<cave_range> carve_available_subranges(const std::vector<cave_range> &raw_caves,
                                                         uint64_t site,
                                                         uint64_t site_end,
                                                         uint64_t next_site) {
    std::vector<cave_range> cur = raw_caves;

    // 1) 先扣掉当前 site 本身
    {
        std::vector<cave_range> next;
        for (const auto &c : cur) {
            auto parts = subtract_blocked_range(c, site, site_end);
            next.insert(next.end(), parts.begin(), parts.end());
        }
        cur.swap(next);
    }

    // 2) 扣掉 next_site 所在 cave 的 [next_site, cave.end)
    {
        std::vector<cave_range> next;
        for (const auto &c : cur) {
            if (c.begin <= next_site && next_site < c.end) {
                auto parts = subtract_blocked_range(c, next_site, c.end);
                next.insert(next.end(), parts.begin(), parts.end());
            } else {
                next.push_back(c);
            }
        }
        cur.swap(next);
    }

    // 3) 再扣掉已占用岛
    for (const auto &used : g_used_islands) {
        std::vector<cave_range> next;
        for (const auto &c : cur) {
            auto parts = subtract_blocked_range(c, used.begin, used.end);
            next.insert(next.end(), parts.begin(), parts.end());
        }
        cur.swap(next);
        if (cur.empty()) break;
    }

    return cur;
}

// 探测是否存在可占用的小岛
struct island_candidate {
    uint64_t addr = 0;
    bool found = false;
};

// 纯探测：只找，不占用
// 方案A：保留连续洞扫描，但只接受最保守的 padding 模式
static island_candidate probe_near_island_for_short_jmp(uint64_t site, uint8_t insn_len, size_t island_size) {
    island_candidate result{};

    const uint64_t jmp_from = site + 2;  // EB xx 的下一条地址
    const uint64_t search_begin = (jmp_from >= 128) ? (jmp_from - 128) : 0;
    const uint64_t search_end_inclusive = (jmp_from <= UINT64_MAX - 127) ? (jmp_from + 127) : UINT64_MAX;
    const uint64_t search_end =
        (search_end_inclusive == UINT64_MAX) ? UINT64_MAX : (search_end_inclusive + 1);  // 转成 [begin, end)

    const uint64_t site_end = site + insn_len;
    const uint64_t next_site = site_end;

    // 1) 扫描所有连续 cave 段
    std::vector<cave_range> raw_caves = scan_padding_caves(search_begin, search_end);
    if (raw_caves.empty()) return result;

    // 2) 扣掉 site 本身和已占用 islands
    std::vector<cave_range> free_caves = carve_available_subranges(raw_caves, site, site_end, next_site);
    if (free_caves.empty()) return result;

    // 3) 在可用区间里选“距离 jmp_from 最近”的起始位置
    bool best_found = false;
    uint64_t best_addr = 0;
    uint64_t best_dist = 0;

    for (const auto &c : free_caves) {
        if (c.end <= c.begin) continue;
        if (c.end - c.begin < island_size) continue;

        // 可放 island 的起始地址范围：[c.begin, c.end - island_size]
        const uint64_t start_min = c.begin;
        const uint64_t start_max = c.end - island_size;

        uint64_t cand = 0;
        if (jmp_from < start_min) {
            cand = start_min;
        } else if (jmp_from > start_max) {
            cand = start_max;
        } else {
            cand = jmp_from;
        }

        // short jmp rel8 再保险检查
        const int64_t rel8 = static_cast<int64_t>(cand) - static_cast<int64_t>(site + 2);
        if (rel8 < -128 || rel8 > 127) continue;

        // live-code veto：如果候选 island 落在已知指令区间，就拒绝
        if (overlaps_live_code(cand, cand + island_size)) {
            continue;
        }

        const uint64_t dist = (cand >= jmp_from) ? (cand - jmp_from) : (jmp_from - cand);

        if (!best_found || dist < best_dist || (dist == best_dist && cand < best_addr)) {
            best_found = true;
            best_addr = cand;
            best_dist = dist;
        }
    }

    if (best_found) {
        result.addr = best_addr;
        result.found = true;
    }
    return result;
}

// 真正分配：probe 成功后，才 mark used
static bool alloc_near_island_for_short_jmp(uint64_t site,
                                            uint8_t insn_len,
                                            size_t island_size,
                                            uint64_t &island_addr) {
    island_candidate cand = probe_near_island_for_short_jmp(site, insn_len, island_size);
    if (!cand.found) return false;

    // 二次保护：正常情况下 probe 已经过滤，但这里再兜底一次
    // if (overlaps_live_code(cand.addr, cand.addr + island_size)) {
    //     std::ostringstream oss;
    //     oss << "reject island by live-code veto: site=0x" << std::hex << site
    //         << " island=[0x" << cand.addr
    //         << ",0x" << (cand.addr + island_size) << ")";
    //     XOBO_ERROR(oss.str());
    //     return false;
    // }

    mark_used_island(cand.addr, cand.addr + island_size);
    island_addr = cand.addr;
    return true;
}

static bool alloc_guarded_nop_island_for_short_jmp(
    uint64_t site,
    uint8_t insn_len,
    xobo::GuardedNopIsland &island) {
    if (g_code_intervals.empty()) return false;

    uint64_t mapping_begin = 0;
    uint64_t mapping_end = 0;
    {
        std::ifstream maps("/proc/self/maps");
        std::string line;
        while (std::getline(maps, line)) {
            unsigned long long begin = 0;
            unsigned long long end = 0;
            char permissions[5] = {};
            if (std::sscanf(line.c_str(),
                            "%llx-%llx %4s",
                            &begin,
                            &end,
                            permissions) != 3) {
                continue;
            }
            if (site >= begin && site < end && permissions[0] == 'r' &&
                permissions[2] == 'x') {
                mapping_begin = static_cast<uint64_t>(begin);
                mapping_end = static_cast<uint64_t>(end);
                break;
            }
        }
    }
    if (mapping_begin >= mapping_end ||
        mapping_end - mapping_begin > std::numeric_limits<size_t>::max()) {
        return false;
    }

    const uint64_t short_jump_next = site + 2;
    const uint64_t search_begin = short_jump_next >= 128
                                      ? short_jump_next - 128
                                      : 0;
    const uint64_t search_end_inclusive =
        short_jump_next <= UINT64_MAX - 127
            ? short_jump_next + 127
            : UINT64_MAX;
    const uint64_t search_end = search_end_inclusive == UINT64_MAX
                                    ? UINT64_MAX
                                    : search_end_inclusive + 1;
    const uint64_t site_end = site + insn_len;

    const std::vector<xobo::DecodedNopInstruction> decoded_nops =
        xobo::scan_complete_nop_instructions(
            reinterpret_cast<const uint8_t *>(mapping_begin),
            mapping_begin,
            static_cast<size_t>(mapping_end - mapping_begin),
            search_begin,
            search_end);
    std::vector<xobo::DecodedNopInstruction> candidates;
    candidates.reserve(decoded_nops.size());
    for (const xobo::DecodedNopInstruction &nop : decoded_nops) {
        const uint64_t nop_end = nop.begin + nop.size;
        const bool overlaps_site = !(nop_end <= site || nop.begin >= site_end);
        if (!overlaps_site &&
            !overlaps_live_code(nop.begin, nop_end) &&
            !overlaps_used_island(nop.begin, nop_end)) {
            candidates.push_back(nop);
        }
    }

    island = xobo::select_guarded_nop_island(candidates,
                                              short_jump_next);
    return island.found;
}

// 调试：跳过某些可能会出错的站点
static std::set<uint64_t> skip_site_addrs;
static bool skip_addrs_initialized = false;

void init_skip_site_addrs() {
    if (skip_addrs_initialized) return;
    skip_addrs_initialized = true;
    if (const char *skip_env = std::getenv("XOBO_ICALL_SKIP_SITE")) {
        std::stringstream ss(skip_env);
        std::string item;
        while (std::getline(ss, item, ',')) {
            if (!item.empty()) {
                char *endptr = nullptr;
                unsigned long long v = std::strtoull(item.c_str(), &endptr, 0);
                if (endptr != item.c_str() && *endptr == '\0') {
                    skip_site_addrs.insert(static_cast<uint64_t>(v));
                }
            }
        }
    }
}

bool should_skip_site(uint64_t site_addr) {
    if (!skip_addrs_initialized) init_skip_site_addrs();
    return skip_site_addrs.count(site_addr) > 0;
}

static bool site_target_depends_on_rsp(const indirect_call_site_info &info) {
    constexpr uint8_t RSP = 4;
    if (info.kind == indirect_call_kind::REG) {
        return info.target_reg == RSP;
    }
    if (info.kind == indirect_call_kind::MEM_BASE || info.kind == indirect_call_kind::MEM_BASE_INDEX) {
        return info.base_reg == RSP || info.index_reg == RSP;
    }
    return false;
}

static bool runtime_site_matches_metadata(uint64_t site, const indirect_call_site_info &info) {
    if (info.insn_len < 2 || info.opcode != 0xFF) return false;

    const auto *p = reinterpret_cast<const uint8_t *>(site);
    size_t pos = 0;
    if (info.rex != 0) {
        if (pos >= info.insn_len || p[pos] != info.rex) return false;
        ++pos;
    }
    if (pos >= info.insn_len || p[pos++] != info.opcode) return false;
    if (pos >= info.insn_len || p[pos++] != info.modrm) return false;
    if (info.has_sib) {
        if (pos >= info.insn_len || p[pos++] != info.sib) return false;
    }

    const uint8_t mod = (info.modrm >> 6) & 0x3;
    if (mod == 1) {
        if (pos >= info.insn_len || p[pos++] != static_cast<uint8_t>(info.disp)) return false;
    } else if (mod == 2) {
        for (int i = 0; i < 4; ++i) {
            if (pos >= info.insn_len || p[pos++] != static_cast<uint8_t>((static_cast<uint32_t>(info.disp) >> (8 * i)) & 0xFF)) {
                return false;
            }
        }
    }
    return pos == info.insn_len;
}

static bool patch_indirect_call_site_with_trampoline(FILE *recordFile,
                                                     uint64_t site,
                                                     const indirect_call_site_info &info,
                                                     uint64_t trampoline_addr,
                                                     bool aggressive_short_return,
                                                     bool guarded_nop_island,
                                                     int *fail_reason = nullptr,
                                                     int *patch_mode = nullptr) {
    const uint8_t insn_len = info.insn_len;

    // 只支持三类已识别的间接调用站点
    const bool supported_kind = (info.kind == indirect_call_kind::REG || info.kind == indirect_call_kind::MEM_BASE ||
                                 info.kind == indirect_call_kind::MEM_BASE_INDEX);

    if (!supported_kind) {
        if (fail_reason) *fail_reason = 2;
        return false;
    }

    // =========================================================
    // CASE A: insn_len >= 5
    // 直接把原 site 改成 call rel32 trampoline，剩余字节补 NOP
    // =========================================================
    if (insn_len >= 5) {
        int64_t rel = static_cast<int64_t>(trampoline_addr) - static_cast<int64_t>(site + 5);
        if (rel < INT32_MIN || rel > INT32_MAX) {
            if (fail_reason) *fail_reason = 1;  // tramp 不在 rel32 范围内
            return false;
        }

        if (!set_page_prot_for_range(recordFile, site, insn_len, PROT_READ | PROT_WRITE | PROT_EXEC)) {
            return false;
        }

        uint8_t *p = reinterpret_cast<uint8_t *>(site);
        int32_t rel32 = static_cast<int32_t>(rel);
        memcpy(p + 1, &rel32, sizeof(rel32));

        for (uint8_t i = 5; i < insn_len; ++i) {
            p[i] = 0x90;  // NOP
        }
        std::atomic_thread_fence(std::memory_order_seq_cst);
        p[0] = 0xE8;  // publish call rel32 last
        __builtin___clear_cache(reinterpret_cast<char *>(p), reinterpret_cast<char *>(p + insn_len));

        if (!set_page_prot_for_range(recordFile, site, insn_len, PROT_READ | PROT_EXEC)) {
            return false;
        }

        if (patch_mode) *patch_mode = 1;  // direct call rel32
        return true;
    }

    // =========================================================
    // CASE B: 2 <= insn_len < 5
    // 必须走 short jmp 到 nearby island
    // =========================================================
    if (insn_len < 2) {
        if (fail_reason) *fail_reason = 2;  // 连 EB xx 都写不下
        return false;
    }

    // -------------------------
    // aggressive：5B relay island
    //   jmp rel32 trampoline
    // 大跳板入口用 push imm32 合成原 call 的返回地址。
    // 这个模式只适合低地址/非 PIE 场景；不维护 CET shadow stack。
    // -------------------------
    if (aggressive_short_return) {
        constexpr size_t AGGRESSIVE_RELAY_ISLAND_SIZE = 5;
        std::vector<uint8_t> relay;
        uint64_t island_storage_addr = 0;
        uint64_t island_entry_addr = 0;
        uint64_t island_occupied_end = 0;
        if (guarded_nop_island) {
            xobo::GuardedNopIsland island;
            if (!alloc_guarded_nop_island_for_short_jmp(site,
                                                        insn_len,
                                                        island)) {
                if (fail_reason) *fail_reason = 3;
                return false;
            }
            island_storage_addr = island.begin;
            island_entry_addr = island.entry;
            island_occupied_end = island.end;
            relay.reserve(AGGRESSIVE_RELAY_ISLAND_SIZE + 2);
            if (!xobo::emit_guarded_nop_relay(relay,
                                              island,
                                              trampoline_addr)) {
                if (fail_reason) *fail_reason = 1;
                return false;
            }
        } else {
            if (!alloc_near_island_for_short_jmp(site,
                                                 insn_len,
                                                 AGGRESSIVE_RELAY_ISLAND_SIZE,
                                                 island_storage_addr)) {
                if (fail_reason) *fail_reason = 3;
                return false;
            }
            island_entry_addr = island_storage_addr;
            const int64_t rel32_to_big =
                static_cast<int64_t>(trampoline_addr) -
                static_cast<int64_t>(island_storage_addr +
                                     AGGRESSIVE_RELAY_ISLAND_SIZE);
            if (rel32_to_big < INT32_MIN || rel32_to_big > INT32_MAX) {
                if (fail_reason) *fail_reason = 1;
                return false;
            }
            relay.reserve(AGGRESSIVE_RELAY_ISLAND_SIZE);
            emit_u8(relay, 0xE9);  // jmp rel32 trampoline
            emit_u32(relay,
                     static_cast<uint32_t>(static_cast<int32_t>(rel32_to_big)));
        }

        if (!set_page_prot_for_range(recordFile,
                                     island_storage_addr,
                                     relay.size(),
                                     PROT_READ | PROT_WRITE | PROT_EXEC)) {
            return false;
        }
        memcpy(reinterpret_cast<void *>(island_storage_addr),
               relay.data(),
               relay.size());
        if (guarded_nop_island) {
            mark_used_island(island_storage_addr, island_occupied_end);
        }
        if (!set_page_prot_for_range(recordFile,
                                     island_storage_addr,
                                     relay.size(),
                                     PROT_READ | PROT_EXEC)) {
            return false;
        }

        int64_t rel8 = static_cast<int64_t>(island_entry_addr) -
                       static_cast<int64_t>(site + 2);
        if (rel8 < -128 || rel8 > 127) {
            if (fail_reason) *fail_reason = 4;
            return false;
        }

        if (!set_page_prot_for_range(recordFile, site, insn_len, PROT_READ | PROT_WRITE | PROT_EXEC)) {
            return false;
        }

        uint8_t *p = reinterpret_cast<uint8_t *>(site);
        p[1] = static_cast<uint8_t>(static_cast<int8_t>(rel8));
        for (uint8_t i = 2; i < insn_len; ++i) {
            p[i] = 0x90;
        }
        std::atomic_thread_fence(std::memory_order_seq_cst);
        p[0] = 0xEB;  // publish short jump last
        __builtin___clear_cache(reinterpret_cast<char *>(p), reinterpret_cast<char *>(p + insn_len));

        if (!set_page_prot_for_range(recordFile, site, insn_len, PROT_READ | PROT_EXEC)) {
            return false;
        }

        if (patch_mode) *patch_mode = 4;
        return true;
    }

    // -------------------------
    // 优先方案：10B relay island
    //   call rel32 trampoline
    //   jmp  rel32 next_site
    // 真实 call 同时维护普通栈和 CET shadow stack；callee 返回到
    // island 后，再跳回原始 next_site。
    // -------------------------
    constexpr size_t RELAY_ISLAND_SIZE = 10;
    {
        island_candidate probe = probe_near_island_for_short_jmp(site, insn_len, RELAY_ISLAND_SIZE);
        if (probe.found) {
            uint64_t island_addr = 0;
            if (!alloc_near_island_for_short_jmp(site, insn_len, RELAY_ISLAND_SIZE, island_addr)) {
                // probe 之后被别人占用了，继续尝试 fallback
            } else {
                const uint64_t next_site = site + insn_len;
                int64_t rel32_to_big = static_cast<int64_t>(trampoline_addr) - static_cast<int64_t>(island_addr + 5);
                int64_t rel32_to_next =
                    static_cast<int64_t>(next_site) - static_cast<int64_t>(island_addr + RELAY_ISLAND_SIZE);
                if (rel32_to_big < INT32_MIN || rel32_to_big > INT32_MAX || rel32_to_next < INT32_MIN ||
                    rel32_to_next > INT32_MAX) {
                    if (fail_reason) *fail_reason = 1;
                    return false;
                }

                std::vector<uint8_t> relay;
                relay.reserve(RELAY_ISLAND_SIZE);
                emit_u8(relay, 0xE8);  // call rel32 trampoline
                emit_u32(relay, static_cast<uint32_t>(static_cast<int32_t>(rel32_to_big)));
                emit_u8(relay, 0xE9);  // jmp rel32 next_site
                emit_u32(relay, static_cast<uint32_t>(static_cast<int32_t>(rel32_to_next)));

                if (!set_page_prot_for_range(recordFile,
                                             island_addr,
                                             relay.size(),
                                             PROT_READ | PROT_WRITE | PROT_EXEC)) {
                    return false;
                }
                memcpy(reinterpret_cast<void *>(island_addr), relay.data(), relay.size());
                if (!set_page_prot_for_range(recordFile, island_addr, relay.size(), PROT_READ | PROT_EXEC)) {
                    return false;
                }

                int64_t rel8 = static_cast<int64_t>(island_addr) - static_cast<int64_t>(site + 2);
                if (rel8 < -128 || rel8 > 127) {
                    if (fail_reason) *fail_reason = 4;
                    return false;
                }

                if (!set_page_prot_for_range(recordFile, site, insn_len, PROT_READ | PROT_WRITE | PROT_EXEC)) {
                    return false;
                }

                uint8_t *p = reinterpret_cast<uint8_t *>(site);
                p[1] = static_cast<uint8_t>(static_cast<int8_t>(rel8));
                for (uint8_t i = 2; i < insn_len; ++i) {
                    p[i] = 0x90;
                }
                std::atomic_thread_fence(std::memory_order_seq_cst);
                p[0] = 0xEB;  // publish short jump last
                __builtin___clear_cache(reinterpret_cast<char *>(p), reinterpret_cast<char *>(p + insn_len));

                if (!set_page_prot_for_range(recordFile, site, insn_len, PROT_READ | PROT_EXEC)) {
                    return false;
                }

                if (patch_mode) *patch_mode = 2;
                return true;
            }
        }
    }

    // -------------------------
    // fallback：19B relay island，不覆盖 rax/r11 等调用现场寄存器
    //   call qword ptr [rip + 5]
    //   jmp  rel32 next_site
    //   .quad trampoline_addr
    // -------------------------
    constexpr size_t FALLBACK_ISLAND_SIZE = 19;
    {
        uint64_t island_addr = 0;
        if (!alloc_near_island_for_short_jmp(site, insn_len, FALLBACK_ISLAND_SIZE, island_addr)) {
            if (fail_reason) *fail_reason = 3;  // 找不到 nearby island
            return false;
        }

        std::vector<uint8_t> island;
        island.reserve(FALLBACK_ISLAND_SIZE);

        emit_u8(island, 0xFF);
        emit_u8(island, 0x15);
        emit_u32(island, 5);  // call qword ptr [rip + 5], pointer follows the jmp
        emit_u8(island, 0xE9);
        int64_t rel32_to_next =
            static_cast<int64_t>(site + insn_len) - static_cast<int64_t>(island_addr + 11);
        if (rel32_to_next < INT32_MIN || rel32_to_next > INT32_MAX) {
            if (fail_reason) *fail_reason = 1;
            return false;
        }
        emit_u32(island, static_cast<uint32_t>(static_cast<int32_t>(rel32_to_next)));
        emit_u64(island, trampoline_addr);

        if (!set_page_prot_for_range(recordFile, island_addr, island.size(), PROT_READ | PROT_WRITE | PROT_EXEC)) {
            return false;
        }
        memcpy(reinterpret_cast<void *>(island_addr), island.data(), island.size());
        if (!set_page_prot_for_range(recordFile, island_addr, island.size(), PROT_READ | PROT_EXEC)) {
            return false;
        }

        int64_t rel8 = static_cast<int64_t>(island_addr) - static_cast<int64_t>(site + 2);
        if (rel8 < -128 || rel8 > 127) {
            if (fail_reason) *fail_reason = 4;
            return false;
        }

        if (!set_page_prot_for_range(recordFile, site, insn_len, PROT_READ | PROT_WRITE | PROT_EXEC)) {
            return false;
        }

        uint8_t *p = reinterpret_cast<uint8_t *>(site);
        p[1] = static_cast<uint8_t>(static_cast<int8_t>(rel8));
        for (uint8_t i = 2; i < insn_len; ++i) {
            p[i] = 0x90;  // 补齐剩余字节
        }
        std::atomic_thread_fence(std::memory_order_seq_cst);
        p[0] = 0xEB;  // publish short jump last
        __builtin___clear_cache(reinterpret_cast<char *>(p), reinterpret_cast<char *>(p + insn_len));

        if (!set_page_prot_for_range(recordFile, site, insn_len, PROT_READ | PROT_EXEC)) {
            return false;
        }

        if (patch_mode) *patch_mode = 3;  // short jmp -> absolute relay island -> tramp
        return true;
    }
}

struct RankedIndirectSite {
    uint64_t site_addr;            // 运行时地址 = info.addr + base_n
    indirect_call_site_info info;  // 带 profile_weight 的静态信息
};

static void install_indirect_call_trampolines(const std::string &data_path,
                                             FILE *recordFile,
                                             long base_n) {
    // Build per-site trampolines and patch eligible indirect-call sites in-place.
    if (g_icall_lbr_reuse_error) {
        XOBO_ERROR("skip indirect-call trampoline installation because the requested LBR reuse profile is invalid");
        return;
    }
    if (g_indirect_call_sites.empty()) {
        XOBO_INFO("no indirect_call_sites loaded; skip trampoline install");
        return;
    }
    XOBO_INFO("indirect-call trampoline mode: performance, eflags_preserved=0, inline_probe_limit=" +
              std::to_string(g_fast_map_probe_limit));

    uint64_t installed = 0;
    uint64_t installed_long = 0;
    uint64_t installed_short = 0;
    uint64_t skipped = 0;

    // Detailed counters for triaging skip reasons.
    uint64_t kind_reg_total = 0;
    uint64_t kind_mem_total = 0;
    uint64_t kind_other_total = 0;
    uint64_t skipped_target_reg_oob = 0;
    uint64_t skipped_mmap_failed = 0;
    uint64_t skipped_patch_rel32_far = 0;
    uint64_t skipped_patch_unsupported = 0;
    uint64_t skipped_patch_no_island = 0;
    uint64_t skipped_patch_other = 0;
    uint64_t skipped_mem_addring_unsupported = 0;
    uint64_t skipped_rsp_dependent = 0;
    uint64_t skipped_runtime_mismatch = 0;
    uint64_t installed_mode_direct = 0;
    uint64_t installed_mode_small = 0;
    uint64_t installed_mode_fallback = 0;
    uint64_t installed_mode_aggressive5 = 0;
    uint64_t site_cache_sites_emitted = 0;
    uint64_t site_cache_targets_emitted = 0;
    uint64_t hot_inline_sites_emitted = 0;
    uint64_t hot_inline_targets_emitted = 0;
    uint64_t hot_inline_targets_skipped = 0;
    uint64_t direct_rel32_sites_patched = 0;
    uint64_t direct_rel32_targets_patched = 0;
    uint64_t direct_rel32_targets_out_of_range = 0;
    uint64_t tramp_pool_total = 0;
    uint64_t tramp_pool_near = 0;

    // 新增：profile / TopK 相关统计
    uint64_t profiled_sites_total = 0;
    uint64_t profiled_sites_tried = 0;
    uint64_t profiled_sites_installed = 0;

    // Default: no limit; XOBO_ICALL_LIMIT can cap installed sites when needed.
    size_t installed_limit = std::numeric_limits<size_t>::max();
    if (!g_icall_lbr_reuse_mode &&
        (std::getenv("XOBO_ICALL_LIMIT") != nullptr)) {
        const char *limit_env = std::getenv("XOBO_ICALL_LIMIT");
        char *endptr = nullptr;
        unsigned long v = std::strtoul(limit_env, &endptr, 10);
        if (endptr != limit_env && *endptr == '\0') {
            installed_limit = static_cast<size_t>(v);
        }
    }
    const bool disable_remap = !g_icall_lbr_reuse_mode &&
                               (std::getenv("XOBO_ICALL_NO_REMAP") != nullptr);
    const bool aggressive_short = !g_icall_lbr_reuse_mode &&
                                  (std::getenv("XOBO_ICALL_AGGRESSIVE_SHORT") != nullptr);
    const bool guarded_nop_island =
        !g_icall_lbr_reuse_mode &&
        (std::getenv("XOBO_ICALL_GUARDED_NOP_ISLAND") != nullptr);
    const bool target_profile = !g_icall_lbr_reuse_mode &&
                                (std::getenv("XOBO_ICALL_TARGET_PROFILE") != nullptr);
    const bool short_only = !g_icall_lbr_reuse_mode &&
                            (std::getenv("XOBO_ICALL_SHORT_ONLY") != nullptr);

    std::unordered_set<uint64_t> excluded_round_sites;
    std::string exclusion_map_path;
    size_t excluded_profiled_short_sites = 0;
    if (!g_icall_lbr_reuse_mode &&
        (std::getenv("XOBO_ICALL_EXCLUDE_TRAMPOLINE_MAP") != nullptr)) {
        const char *env = std::getenv("XOBO_ICALL_EXCLUDE_TRAMPOLINE_MAP");
        exclusion_map_path = env;
        if (!short_only) {
            XOBO_ERROR("XOBO_ICALL_EXCLUDE_TRAMPOLINE_MAP requires XOBO_ICALL_SHORT_ONLY=1");
            return;
        }
        const xobo::IcallTrampolineMapLoadResult loaded =
            xobo::load_icall_sites_from_trampoline_map(
                exclusion_map_path,
                g_indirect_call_sites.size());
        if (!loaded.ok) {
            XOBO_ERROR(loaded.error);
            return;
        }
        if (loaded.site_addresses.empty()) {
            XOBO_ERROR("trampoline exclusion map contains no installed sites: " +
                       exclusion_map_path);
            return;
        }
        excluded_round_sites = loaded.site_addresses;
        for (const auto &entry : g_indirect_call_sites) {
            const indirect_call_site_info &info = entry.second;
            const uint64_t runtime_site = static_cast<uint64_t>(info.addr + base_n);
            if (info.insn_len < 5 && info.profile_weight > 0 &&
                excluded_round_sites.find(runtime_site) != excluded_round_sites.end()) {
                ++excluded_profiled_short_sites;
            }
        }
        if (excluded_profiled_short_sites == 0) {
            XOBO_ERROR("trampoline exclusion map matched no profiled short sites: " +
                       exclusion_map_path);
            return;
        }
    }

    if (target_profile) {
        g_icall_target_coverage_output_path = data_path + "/indirect_call_target_coverage.txt";
        g_icall_site_summary_output_path = data_path + "/indirect_call_site_summary.txt";
        init_shared_backend_icall_stats(data_path);
        if (!g_icall_backend_calls_dump_registered) {
            std::atexit(dump_shared_backend_icall_stats_at_exit);
            g_icall_backend_calls_dump_registered = true;
            XOBO_INFO("registered atexit handler for shared indirect-call backend counters");
        }
        if (!g_icall_target_coverage_dump_registered) {
            std::atexit(dump_indirect_call_target_coverage_at_exit);
            g_icall_target_coverage_dump_registered = true;
            XOBO_INFO("registered atexit handler for indirect_call_target_coverage");
        }
        if (!g_icall_site_target_hits) {
            build_icall_site_target_hit_table(g_indirect_call_sites.size() * 4, data_path);
        }
        if (!g_icall_site_target_dump_registered) {
            std::atexit(dump_icall_site_target_profile_at_exit);
            g_icall_site_target_dump_registered = true;
            XOBO_INFO("registered atexit handler for indirect_call_site_targets");
        }
        if (!g_icall_site_summary_dump_registered) {
            std::atexit(dump_icall_site_summary_profile_at_exit);
            g_icall_site_summary_dump_registered = true;
            XOBO_INFO("registered atexit handler for indirect_call_site_summary");
        }
        dump_indirect_call_target_coverage();
        dump_icall_site_target_profile();
        dump_icall_site_summary_profile();
        dump_shared_backend_icall_stats();
    }

    // 新增：按热度排序后的 TopK 截断
    size_t topk_limit = std::numeric_limits<size_t>::max();
    const xobo::IcallTopKSetting topk_setting =
        xobo::parse_icall_topk(std::getenv("XOBO_ICALL_TOPK"));
    if (g_icall_lbr_reuse_mode) {
        topk_limit = g_icall_lbr_reuse_topk;
    } else if (topk_setting.specified && topk_setting.valid) {
        topk_limit = topk_setting.value;
    } else if (topk_setting.specified) {
        XOBO_ERROR("invalid XOBO_ICALL_TOPK; install no indirect-call trampolines");
        topk_limit = 0;
    }
    // 新增：独立的长短站点安装上限调试开关
    size_t long_limit = std::numeric_limits<size_t>::max();
    if (!g_icall_lbr_reuse_mode &&
        (std::getenv("XOBO_ICALL_LONG_LIMIT") != nullptr)) {
        const char *env = std::getenv("XOBO_ICALL_LONG_LIMIT");
        long_limit = std::strtoul(env, nullptr, 10);
    }
    size_t short_limit = std::numeric_limits<size_t>::max();
    if (!g_icall_lbr_reuse_mode &&
        (std::getenv("XOBO_ICALL_SHORT_LIMIT") != nullptr)) {
        const char *env = std::getenv("XOBO_ICALL_SHORT_LIMIT");
        short_limit = std::strtoul(env, nullptr, 10);
    }

    g_tramp_pools.clear();
    g_used_islands.clear();

    // profile版全局统计变量
    // std::vector<uint64_t> installed_site_addrs;
    // installed_site_addrs.reserve(g_indirect_call_sites.size());

    // =========================
    // STEP 0: map -> vector，并按 profile_weight 降序排序
    // =========================
    std::vector<RankedIndirectSite> ranked_sites;
    ranked_sites.reserve(g_indirect_call_sites.size());

    for (const auto &kv : g_indirect_call_sites) {

        const indirect_call_site_info &info = kv.second;

        // if(info.insn_len>=5) continue; // 仅优化短站点
        // if(info.insn_len<5) continue;  // 仅优化长站点

        RankedIndirectSite rs;
        rs.site_addr = static_cast<uint64_t>(info.addr + base_n);
        rs.info = info;

        ranked_sites.push_back(std::move(rs));

        if (info.profile_weight > 0) {
            profiled_sites_total++;
        }
    }

    std::sort(ranked_sites.begin(), ranked_sites.end(), [](const RankedIndirectSite &a, const RankedIndirectSite &b) {
        // Profile weight is the primary installation priority. For equal
        // weights, prefer long sites because they do not consume a code cave.
        if (a.info.profile_weight != b.info.profile_weight) {
            return a.info.profile_weight > b.info.profile_weight;
        }
        const bool a_is_long = (a.info.insn_len >= 5);
        const bool b_is_long = (b.info.insn_len >= 5);
        if (a_is_long != b_is_long) return a_is_long > b_is_long;
        return a.info.addr < b.info.addr;
    });

    const size_t all_ranked_sites = ranked_sites.size();
    size_t profiled_short_candidates = 0;
    size_t remaining_profiled_short_candidates = 0;
    size_t selected_profiled_short_sites = 0;
    if (short_only) {
        std::vector<uint64_t> heat_ranked_addresses;
        std::unordered_set<uint64_t> profiled_short_addresses;
        heat_ranked_addresses.reserve(ranked_sites.size());
        profiled_short_addresses.reserve(profiled_sites_total);
        for (const RankedIndirectSite &site : ranked_sites) {
            heat_ranked_addresses.push_back(site.site_addr);
            if (site.info.insn_len < 5 && site.info.profile_weight > 0) {
                profiled_short_addresses.insert(site.site_addr);
            }
        }
        profiled_short_candidates = profiled_short_addresses.size();
        remaining_profiled_short_candidates =
            profiled_short_candidates - excluded_profiled_short_sites;
        const std::vector<uint64_t> selected_addresses =
            xobo::select_profiled_short_icall_sites_excluding(
                heat_ranked_addresses,
                profiled_short_addresses,
                excluded_round_sites,
                topk_limit);
        std::unordered_set<uint64_t> selected_set(selected_addresses.begin(),
                                                  selected_addresses.end());
        ranked_sites.erase(
            std::remove_if(ranked_sites.begin(), ranked_sites.end(),
                           [&selected_set](const RankedIndirectSite &site) {
                               return selected_set.find(site.site_addr) ==
                                      selected_set.end();
                           }),
            ranked_sites.end());
        selected_profiled_short_sites = ranked_sites.size();
    }
    size_t target_profile_eligible_sites = 0;
    size_t skipped_no_target_profile = 0;
    if (g_icall_target_profiled_only_enabled) {
        std::unordered_set<uint64_t> eligible_sites;
        eligible_sites.reserve(g_icall_site_cache.size());
        for (const auto &[site, targets] : g_icall_site_cache) {
            const bool has_usable_runtime_target =
                std::any_of(targets.begin(), targets.end(), [](const IcallSiteCacheTarget &target) {
                    if (target.orig_target == 0 || target.moved_target == 0 ||
                        !is_moved_func_runtime_entry(target.moved_target)) {
                        return false;
                    }
                    // The current jne/mov/jmp cache has an rax-scratch form for
                    // 64-bit original addresses. Hot-inline still requires an
                    // immediate cmp encoding.
                    return g_icall_lbr_reuse_mode ||
                           xobo::hot_inline_fits_signed_imm32(target.orig_target);
                });
            if (has_usable_runtime_target) eligible_sites.insert(site);
        }

        if (g_icall_lbr_reuse_mode) {
            for (const RankedIndirectSite &site : ranked_sites) {
                if (g_icall_lbr_reuse_long_only &&
                    !xobo::icall_lbr_reuse_site_eligible(
                        site.info.insn_len,
                        eligible_sites.find(site.site_addr) != eligible_sites.end())) {
                    eligible_sites.erase(site.site_addr);
                }
            }
        }

        std::vector<uint64_t> heat_ranked_addresses;
        heat_ranked_addresses.reserve(ranked_sites.size());
        size_t eligible_ranked_sites = 0;
        for (const RankedIndirectSite &site : ranked_sites) {
            heat_ranked_addresses.push_back(site.site_addr);
            if (eligible_sites.find(site.site_addr) != eligible_sites.end()) {
                ++eligible_ranked_sites;
            }
        }
        const std::vector<uint64_t> selected_addresses =
            xobo::select_profiled_icall_sites(heat_ranked_addresses,
                                              eligible_sites,
                                              topk_limit);
        std::unordered_set<uint64_t> selected_set(selected_addresses.begin(),
                                                  selected_addresses.end());
        ranked_sites.erase(
            std::remove_if(ranked_sites.begin(), ranked_sites.end(),
                           [&selected_set](const RankedIndirectSite &site) {
                               return selected_set.find(site.site_addr) == selected_set.end();
                           }),
            ranked_sites.end());
        target_profile_eligible_sites = eligible_ranked_sites;
        skipped_no_target_profile = all_ranked_sites - eligible_ranked_sites;
    }

    const size_t sites_to_try = (short_only || g_icall_target_profiled_only_enabled)
                                    ? ranked_sites.size()
                                    : std::min(topk_limit, ranked_sites.size());

    XOBO_INFO("indirect-call profile detail: total_sites=" + std::to_string(all_ranked_sites) +
              " profiled_sites_total=" + std::to_string(profiled_sites_total));

    if (topk_limit == std::numeric_limits<size_t>::max()) {
        XOBO_INFO("indirect-call profile detail: topk_limit=unlimited");
    } else {
        XOBO_INFO("indirect-call profile detail: topk_limit=" + std::to_string(topk_limit));
    }
    XOBO_INFO("indirect-call profile detail: no_remap=" + std::to_string(disable_remap ? 1 : 0));
    XOBO_INFO("indirect-call profile detail: aggressive_short=" + std::to_string(aggressive_short ? 1 : 0));
    XOBO_INFO("indirect-call profile detail: guarded_nop_island=" +
              std::to_string(guarded_nop_island ? 1 : 0));
    XOBO_INFO("indirect-call profile detail: target_profile=" + std::to_string(target_profile ? 1 : 0));
    XOBO_INFO("indirect-call short-only detail: enabled=" +
              std::to_string(short_only ? 1 : 0) +
              " profiled_short_candidates=" +
              std::to_string(profiled_short_candidates) +
              " excluded_previous_round=" +
              std::to_string(excluded_profiled_short_sites) +
              " remaining_candidates=" +
              std::to_string(remaining_profiled_short_candidates) +
              " selected=" +
              std::to_string(selected_profiled_short_sites));
    if (!exclusion_map_path.empty()) {
        XOBO_INFO("indirect-call short-only exclusion map: path=" +
                  exclusion_map_path + " records=" +
                  std::to_string(excluded_round_sites.size()) + " matched=" +
                  std::to_string(excluded_profiled_short_sites));
    }
    XOBO_INFO("indirect-call profile detail: target_profiled_only=" +
              std::to_string(g_icall_target_profiled_only_enabled ? 1 : 0) +
              " target_profile_eligible_sites=" +
              std::to_string(target_profile_eligible_sites) +
              " skipped_no_target_profile=" +
              std::to_string(skipped_no_target_profile));
    XOBO_INFO("indirect-call profile detail: sites_to_try=" + std::to_string(sites_to_try));

    // 打印前若干个热点 site 供确认
    {
        const size_t show_n = std::min<size_t>(10, ranked_sites.size());
        for (size_t i = 0; i < show_n; ++i) {
            std::ostringstream oss;
            oss << "ranked_site[" << i << "]"
                << " addr=0x" << std::hex << ranked_sites[i].info.addr << " runtime_site=0x"
                << ranked_sites[i].site_addr << " belonged_func=0x" << ranked_sites[i].info.belonged_func << std::dec
                << " weight=" << ranked_sites[i].info.profile_weight
                << " kind=" << static_cast<int>(ranked_sites[i].info.kind)
                << " insn_len=" << static_cast<int>(ranked_sites[i].info.insn_len);
            XOBO_INFO(oss.str());
        }
    }

    // =========================
    // STEP 1: 按热度排序后，遍历前 Top K 个 site
    // =========================
    // 创建二进制映射文件，记录“原始间接调用站点地址->生成的trampoline地址”
    const std::string trampoline_map_path = data_path + "/indirect_call_trampoline_map.bin";
    FILE *mf = fopen(trampoline_map_path.c_str(), "wb");
    if (!mf) {
        XOBO_ERROR("cannot open " + trampoline_map_path + " for writing");
        return;
    }

    // Reserve header count; overwrite with final installed count at function end.
    uint64_t count_placeholder = 0;
    fwrite(&count_placeholder, sizeof(count_placeholder), 1, mf);

    for (size_t i = 0; i < sites_to_try; ++i) {
        if (installed >= installed_limit) break;

        const RankedIndirectSite &rs = ranked_sites[i];
        const indirect_call_site_info &info = rs.info;
        uint64_t site_addr = rs.site_addr;

        // 独立的长短站点上限拦截
        const bool is_short = (info.insn_len < 5);
        const uint64_t next_site = site_addr + info.insn_len;
        const bool aggressive_short_site = aggressive_short && is_short && fits_push_imm32_return(next_site);
        if (is_short && installed_short >= short_limit) continue;
        if (!is_short && installed_long >= long_limit) continue;

        if (info.profile_weight > 0) {
            profiled_sites_tried++;
        }

        if (should_skip_site(site_addr)) {
            skipped++;
            std::ostringstream oss;
            oss << "indirect_call_finder: skip site=0x" << std::hex << site_addr;
            XOBO_INFO(oss.str());
            continue;
        }

        // Both long sites and short relay islands enter the big trampoline
        // through a real call, so rsp is already lower by 8 bytes there.
        // Reconstructing an rsp-relative target would therefore be incorrect.
        if (site_target_depends_on_rsp(info)) {
            skipped_rsp_dependent++;
            skipped++;
            continue;
        }

        // Refuse to patch stale metadata or bytes already modified by another
        // rewriting pass.
        if (!runtime_site_matches_metadata(site_addr, info)) {
            skipped_runtime_mismatch++;
            skipped++;
            continue;
        }

        // if(info.insn_len>=5) continue; //只优化短站点
        // if(info.insn_len<5) continue; //只优化长站点

        if (info.kind == indirect_call_kind::REG) {
            kind_reg_total++;
        } else if (info.kind == indirect_call_kind::MEM_BASE || info.kind == indirect_call_kind::MEM_BASE_INDEX) {
            kind_mem_total++;
        } else {
            kind_other_total++;
        }

        std::vector<uint8_t> code;
        xobo::HotInlineEmission hot_inline_emission;
        xobo::HotInlineDirectPatchStats direct_rel32_patch_stats;
        // The absolute fallback relay reaches this trampoline indirectly.
        // ENDBR64 keeps that path valid when CET-IBT is enforced.
        const bool omit_endbr = (std::getenv("XOBO_ICALL_OMIT_ENDBR") != nullptr);
        if (!omit_endbr) {
            emit_u8(code, 0xF3);
            emit_u8(code, 0x0F);
            emit_u8(code, 0x1E);
            emit_u8(code, 0xFA);
        }
        if (aggressive_short_site) {
            // The 5B relay enters by jmp, so synthesize the return address
            // that the original indirect call would have pushed.
            emit_push_imm32(code, next_site);
        }

        /*
         * 简化设计：
         * 1. r11 保存 runtime orig_target
         * 2. 不再使用 cache，所有命中都直接调用 finder
         * 3. finder 返回 resolved_target 到 rax
         * 4. 恢复寄存器后直接 jmp r11
         *
         * 栈帧布局（FRAME_SIZE = 0x48）:
         * [rsp+0x00] saved rax
         * [rsp+0x08] saved rdi
         * [rsp+0x10] saved rsi
         * [rsp+0x18] saved rdx
         * [rsp+0x20] saved rcx
         * [rsp+0x28] saved r8
         * [rsp+0x30] saved r9
         * [rsp+0x38] padding / reserved
         * [rsp+0x40] padding
         */
        /* =========================
         * STEP 0: 计算 orig_target -> r11
         * ========================= */
        if (info.kind == indirect_call_kind::REG) {
            if (info.target_reg >= 16) {
                skipped_target_reg_oob++;
                skipped++;
                continue;
            }
            if (info.target_reg != 11) {
                emit_mov_reg_reg(code, 11, info.target_reg);  // r11 = orig_target
            }
        } else if (info.kind == indirect_call_kind::MEM_BASE || info.kind == indirect_call_kind::MEM_BASE_INDEX) {
            if (!emit_load_reg_from_mem_addr(code, 11, info.base_reg, info.index_reg, info.scale, info.disp)) {
                skipped_mem_addring_unsupported++;
                skipped++;
                continue;
            }
        } else {
            skipped++;
            continue;
        }

        // /* =========================
        //  * STEP 2: 保存寄存器
        //  * ========================= */
        // emit_sub_rsp_imm32(code, FRAME_SIZE);

        // emit_store_rsp_disp8_from_reg(code, 0x00, 0);  // save rax
        // emit_store_rsp_disp8_from_reg(code, 0x08, 7);  // save rdi
        // emit_store_rsp_disp8_from_reg(code, 0x10, 6);  // save rsi
        // emit_store_rsp_disp8_from_reg(code, 0x18, 2);  // save rdx
        // emit_store_rsp_disp8_from_reg(code, 0x20, 1);  // save rcx
        // emit_store_rsp_disp8_from_reg(code, 0x28, 8);  // save r8
        // emit_store_rsp_disp8_from_reg(code, 0x30, 9);  // save r9

        // /* =========================
        //  * STEP 3: 设置 finder 参数
        //  * finder(orig_target)
        //  * ========================= */
        // emit_mov_reg_reg(code, 7, 11);  // rdi = orig_target
        // // 调试版本需要的参数，目前不需要
        // // emit_movabs_reg_imm64(code, 6, site_addr);  // rsi = site_addr
        // // emit_movabs_reg_imm64(code, 2, next_site);  // rdx = next_site
        // // emit_movabs_reg_imm64(code, 1, 0);          // rcx = reserved = 0

        // /* =========================
        //  * STEP 4: call finder
        //  * rax = resolved_target
        //  * ========================= */
        // emit_movabs_reg_imm64(code, 0, reinterpret_cast<uint64_t>(&indirect_call_finder));
        // emit_call_rax(code);

        // /* =========================
        //  * STEP 5: 恢复寄存器
        //  * finder 返回值先转存到 r11
        //  * ========================= */
        // emit_mov_reg_reg(code, 11, 0);  // r11 = resolved_target

        // emit_load_reg_from_rsp_disp8(code, 9, 0x30);  // restore r9
        // emit_load_reg_from_rsp_disp8(code, 8, 0x28);  // restore r8
        // emit_load_reg_from_rsp_disp8(code, 1, 0x20);  // restore rcx
        // emit_load_reg_from_rsp_disp8(code, 2, 0x18);  // restore rdx
        // emit_load_reg_from_rsp_disp8(code, 6, 0x10);  // restore rsi
        // emit_load_reg_from_rsp_disp8(code, 7, 0x08);  // restore rdi
        // emit_load_reg_from_rsp_disp8(code, 0, 0x00);  // restore rax
        // emit_add_rsp_imm32(code, FRAME_SIZE);


        if (target_profile) { // 如果想要统计每个站点在运行时的目标地址以及查询映射成功的次数等日志信息
            constexpr uint32_t PROFILE_FRAME_SIZE = 0x58;
            const uint64_t flags = disable_remap ? 0x1ull : 0x0ull;

            emit_sub_rsp_imm32(code, PROFILE_FRAME_SIZE);
            emit_store_rsp_disp8_from_reg(code, 0x00, 0);   // save rax
            emit_store_rsp_disp8_from_reg(code, 0x08, 7);   // save rdi
            emit_store_rsp_disp8_from_reg(code, 0x10, 6);   // save rsi
            emit_store_rsp_disp8_from_reg(code, 0x18, 2);   // save rdx
            emit_store_rsp_disp8_from_reg(code, 0x20, 1);   // save rcx
            emit_store_rsp_disp8_from_reg(code, 0x28, 8);   // save r8
            emit_store_rsp_disp8_from_reg(code, 0x30, 9);   // save r9
            emit_store_rsp_disp8_from_reg(code, 0x38, 10);  // save r10

            emit_mov_reg_reg(code, 7, 11);  // rdi = orig_target
            emit_movabs_reg_imm64(code, 6, site_addr);
            emit_movabs_reg_imm64(code, 2, next_site);
            emit_movabs_reg_imm64(code, 1, flags);
            emit_movabs_reg_imm64(code, 0, reinterpret_cast<uint64_t>(&indirect_call_finder_profile));
            emit_call_rax(code);

            emit_mov_reg_reg(code, 11, 0);  // r11 = resolved_target
            emit_load_reg_from_rsp_disp8(code, 10, 0x38);
            emit_load_reg_from_rsp_disp8(code, 9, 0x30);
            emit_load_reg_from_rsp_disp8(code, 8, 0x28);
            emit_load_reg_from_rsp_disp8(code, 1, 0x20);
            emit_load_reg_from_rsp_disp8(code, 2, 0x18);
            emit_load_reg_from_rsp_disp8(code, 6, 0x10);
            emit_load_reg_from_rsp_disp8(code, 7, 0x08);
            emit_load_reg_from_rsp_disp8(code, 0, 0x00);
            emit_add_rsp_imm32(code, PROFILE_FRAME_SIZE);
        } else {
            std::vector<size_t> remap_done_rel32_positions;
            auto site_cache_it = g_icall_site_cache.find(site_addr);
            bool site_cache_emitted = false;
            if (!disable_remap && g_icall_hot_inline_enabled &&
                site_cache_it != g_icall_site_cache.end() && !site_cache_it->second.empty()) {
                hot_inline_emission =
                    xobo::emit_hot_inline_immediate_prefix(code, site_cache_it->second);
                if (hot_inline_emission.emitted_targets > 0) ++hot_inline_sites_emitted;
                hot_inline_targets_emitted += hot_inline_emission.emitted_targets;
                hot_inline_targets_skipped += hot_inline_emission.skipped_targets;
                // In profiled-only mode, a miss keeps r11 unchanged and falls
                // through to the common `jmp r11` tail. Marking the site cache
                // emitted suppresses the global hash backend entirely.
                if (!xobo::hot_inline_uses_global_hash_fallback(
                        g_icall_target_profiled_only_enabled,
                        hot_inline_emission.emitted_targets)) {
                    site_cache_emitted = true;
                }
            }

            if (!disable_remap &&
                (!g_icall_hot_inline_enabled ||
                 hot_inline_emission.emitted_targets == 0) &&
                g_icall_site_cache_enabled &&
                site_cache_it != g_icall_site_cache.end() &&
                !site_cache_it->second.empty()) {
                const std::vector<IcallSiteCacheTarget> &targets = site_cache_it->second;
                site_cache_emitted = true;
                ++site_cache_sites_emitted;
                site_cache_targets_emitted += targets.size();

                bool needs_rax_scratch = false;
                for (const IcallSiteCacheTarget &target : targets) {
                    if (!fits_signed_imm32_u64(target.orig_target)) {
                        needs_rax_scratch = true;
                        break;
                    }
                }

                if (needs_rax_scratch) {
                    // Rare address shape: preserve the older layout because it
                    // handles rax save/restore uniformly on all hit/miss paths.
                    emit_u8(code, 0x50);  // push rax
                    std::vector<size_t> site_cache_hit_rel32_positions;
                    site_cache_hit_rel32_positions.reserve(targets.size());
                    for (const IcallSiteCacheTarget &target : targets) {
                        emit_movabs_reg_imm64(code, 0, target.orig_target);
                        emit_cmp_reg_reg(code, 11, 0);
                        emit_u8(code, 0x0F);
                        emit_u8(code, 0x84);  // je .hitN
                        site_cache_hit_rel32_positions.push_back(code.size());
                        emit_u32(code, 0);
                    }
                    emit_u8(code, 0x58);  // miss: pop rax
                    remap_done_rel32_positions.push_back(emit_jmp_rel32_placeholder(code));

                    for (size_t target_idx = 0; target_idx < targets.size(); ++target_idx) {
                        const size_t hit_pos = code.size();
                        int64_t rel = static_cast<int64_t>(hit_pos) -
                                      static_cast<int64_t>(site_cache_hit_rel32_positions[target_idx] + 4);
                        patch_u32(code,
                                  site_cache_hit_rel32_positions[target_idx],
                                  static_cast<uint32_t>(static_cast<int32_t>(rel)));

                        if (fits_signed_imm32_u64(targets[target_idx].moved_target)) {
                            emit_mov_reg_imm32(code, 11, targets[target_idx].moved_target);
                        } else {
                            emit_movabs_reg_imm64(code, 11, targets[target_idx].moved_target);
                        }
                        emit_u8(code, 0x58);  // restore original rax
                        remap_done_rel32_positions.push_back(emit_jmp_rel32_placeholder(code));
                    }
                } else {
                    std::vector<size_t> site_cache_miss_rel32_positions;
                    site_cache_miss_rel32_positions.reserve(targets.size());
                    for (size_t target_idx = 0; target_idx < targets.size(); ++target_idx) {
                        const IcallSiteCacheTarget &target = targets[target_idx];
                        emit_cmp_reg_imm32(code, 11, target.orig_target);  // cmp r11, imm32
                        site_cache_miss_rel32_positions.push_back(emit_jne_rel32_placeholder(code));

                        // Hit path is fall-through. For the overwhelmingly
                        // common TOP1 case this removes one unconditional jump
                        // from the old je .hitN layout.
                        if (fits_signed_imm32_u64(target.moved_target)) {
                            emit_mov_reg_imm32(code, 11, target.moved_target);
                        } else {
                            emit_movabs_reg_imm64(code, 11, target.moved_target);
                        }

                        if (target_idx + 1 < targets.size()) {
                            remap_done_rel32_positions.push_back(emit_jmp_rel32_placeholder(code));
                        }

                        const size_t miss_pos = code.size();
                        int64_t miss_rel = static_cast<int64_t>(miss_pos) -
                                           static_cast<int64_t>(site_cache_miss_rel32_positions[target_idx] + 4);
                        patch_u32(code,
                                  site_cache_miss_rel32_positions[target_idx],
                                  static_cast<uint32_t>(static_cast<int32_t>(miss_rel)));
                    }
                }
            }

            /* =======================================================
             * 一级缓存快表查表汇编码 (L1 Inline Cache / Fast Path)
             * - 纯汇编实现 hash 和 flat hash table 的探测
             * - Zero ABI call, 无需保存 7 个 caller-saved
             * ======================================================= */
            if (!site_cache_emitted && !disable_remap && fast_map_layout_valid()) {
                uint64_t map_mask = g_fast_map_mask;
                uint64_t map_base = reinterpret_cast<uint64_t>(g_fast_map.data());

                // Performance mode: do not preserve EFLAGS. The target ABI does
                // not require ordinary callees to observe caller flags.
                // 50                      push   rax
                code.push_back(0x50);
                // 51                      push   rcx
                code.push_back(0x51);

            // 4C 89 D8                mov    rax, r11    ; rax = target
            code.push_back(0x4C); code.push_back(0x89); code.push_back(0xD8);

            // 48 C1 E8 imm8           shr    rax, hash_shift
            code.push_back(0x48); code.push_back(0xC1); code.push_back(0xE8); code.push_back(g_fast_map_hash_shift);

            // 48 69 C0 B9 79 37 9E    imul   rax, rax, 0x9E3779B9 (极其精简的 32位 哈希散列指令)
            code.push_back(0x48); code.push_back(0x69); code.push_back(0xC0);
            code.push_back(0xB9); code.push_back(0x79); code.push_back(0x37); code.push_back(0x9E);

            // 48 25 [4 bytes mask]    and    rax, mask (利用 32位立即数 AND 指令短化)
            code.push_back(0x48); code.push_back(0x25);
            uint32_t mask32 = static_cast<uint32_t>(map_mask);
            for (int j = 0; j < 4; ++j) code.push_back(reinterpret_cast<uint8_t*>(&mask32)[j]);

            // 48 C1 E0 04             shl    rax, 4      ; idx * 16 (sizeof(FastMapEntry) == 16)
            code.push_back(0x48); code.push_back(0xC1); code.push_back(0xE0); code.push_back(0x04);

            // 由于 base 可能 > 4GB，我们依然用 rcx 加载 base 进行运算
            // 48 B9 [8 bytes base]    movabs rcx, base_ptr
            code.push_back(0x48); code.push_back(0xB9);
            for (int j = 0; j < 8; ++j) code.push_back(reinterpret_cast<uint8_t*>(&map_base)[j]);

            // 48 01 C8                add    rax, rcx    ; rax = &g_fast_map[idx]
            code.push_back(0x48); code.push_back(0x01); code.push_back(0xC8);

            // Probe a construction-time bounded number of adjacent entries.
            // Each successful comparison jumps to the shared hit block.
            std::vector<size_t> hit_rel32_positions;
            for (size_t probe = 0; probe < g_fast_map_probe_limit; ++probe) {
                // 4C 3B 18             cmp r11, [rax]
                code.push_back(0x4C); code.push_back(0x3B); code.push_back(0x18);
                // 0F 84 rel32           je .HIT
                code.push_back(0x0F); code.push_back(0x84);
                hit_rel32_positions.push_back(code.size());
                emit_u32(code, 0);
                if (probe + 1 < g_fast_map_probe_limit) {
                    // 48 83 C0 10       add rax, 16
                    code.push_back(0x48); code.push_back(0x83); code.push_back(0xC0); code.push_back(0x10);
                }
            }

            // E9 rel32                 jmp .CLEANUP
            code.push_back(0xE9);
            const size_t miss_to_cleanup_rel32_pos = code.size();
            emit_u32(code, 0);

            const size_t hit_pos = code.size();
            // 4C 8B 58 08             mov r11, [rax+8]
            code.push_back(0x4C); code.push_back(0x8B); code.push_back(0x58); code.push_back(0x08);

            const size_t cleanup_pos = code.size();
            for (size_t rel_pos : hit_rel32_positions) {
                int64_t rel = static_cast<int64_t>(hit_pos) - static_cast<int64_t>(rel_pos + 4);
                patch_u32(code, rel_pos, static_cast<uint32_t>(static_cast<int32_t>(rel)));
            }
            {
                int64_t rel = static_cast<int64_t>(cleanup_pos) -
                              static_cast<int64_t>(miss_to_cleanup_rel32_pos + 4);
                patch_u32(code,
                          miss_to_cleanup_rel32_pos,
                          static_cast<uint32_t>(static_cast<int32_t>(rel)));
            }

                // .CLEANUP:
                // 59                      pop    rcx
                code.push_back(0x59);
                // 58                      pop    rax
                code.push_back(0x58);
            }

            const size_t remap_done_pos = code.size();
            for (size_t rel_pos : remap_done_rel32_positions) {
                int64_t rel = static_cast<int64_t>(remap_done_pos) - static_cast<int64_t>(rel_pos + 4);
                patch_u32(code, rel_pos, static_cast<uint32_t>(static_cast<int32_t>(rel)));
            }
        }


        /* =========================
         * STEP 6: 跳转到 resolved_target
         * ========================= */
        emit_jmp_reg(code, 11);  // jmp r11

        // Allocate big trampoline from a near-address pool first to maximize rel32 reachability.
        void *tramp = alloc_tramp_from_pool(site_addr, code.size());
        if (tramp == MAP_FAILED) {
            const size_t need = align_up_size(code.size(), 16);
            tramp = mmap(nullptr, need, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
            if (tramp == MAP_FAILED) {
                skipped_mmap_failed++;
                skipped++;
                continue;
            }
        }

        if (g_icall_direct_rel32_enabled &&
            !hot_inline_emission.direct_patches.empty()) {
            direct_rel32_patch_stats = xobo::patch_hot_inline_direct_rel32(
                code,
                reinterpret_cast<uint64_t>(tramp),
                hot_inline_emission);
        }

        memcpy(tramp, code.data(), code.size());

        // Patch original site to jump/call into this trampoline.
        int fail_reason = 0;
        int patch_mode = 0;
        bool ok = patch_indirect_call_site_with_trampoline(recordFile,
                                                           site_addr,
                                                           info,
                                                           reinterpret_cast<uint64_t>(tramp),
                                                           aggressive_short_site,
                                                           guarded_nop_island,
                                                           &fail_reason,
                                                           &patch_mode);
        if (!ok) {
            if (fail_reason == 1) {
                skipped_patch_rel32_far++;
            } else if (fail_reason == 2) {
                skipped_patch_unsupported++;
            } else if (fail_reason == 3) {
                skipped_patch_no_island++;
            } else {
                skipped_patch_other++;
            }
            skipped++;
            continue;
        }

        if (direct_rel32_patch_stats.patched_targets > 0) {
            ++direct_rel32_sites_patched;
        }
        direct_rel32_targets_patched += direct_rel32_patch_stats.patched_targets;
        direct_rel32_targets_out_of_range +=
            direct_rel32_patch_stats.out_of_range_targets;

        long orig = static_cast<long>(site_addr);
        long trmp = static_cast<long>(reinterpret_cast<uint64_t>(tramp));
        fwrite(&orig, sizeof(long), 1, mf);
        fwrite(&trmp, sizeof(long), 1, mf);

        if (patch_mode == 1) {
            installed_mode_direct++;
        } else if (patch_mode == 2) {
            installed_mode_small++;
        } else if (patch_mode == 3) {
            installed_mode_fallback++;
        } else if (patch_mode == 4) {
            installed_mode_aggressive5++;
        }

        if (info.profile_weight > 0) {
            profiled_sites_installed++;
        }
        if (target_profile) {
            register_icall_runtime_site_profile(site_addr, next_site, info);
        }

        // 安装的数目过多，一一输出影响性能，仅供调试时使用
        // const char *mode_str = (patch_mode == 1) ? "direct_call_rel32"
        //                         : (patch_mode == 2) ? "short_relay10"
        //                         : (patch_mode == 3) ? "short_fallback19"
        //                                             : "unknown";
        // std::ostringstream oss;
        // oss << "indirect-call installed: site=0x" << std::hex << site_addr
        //     << " tramp=0x" << std::hex << reinterpret_cast<uint64_t>(tramp)
        //     << " mode=" << mode_str
        //     << " kind=" << std::dec << static_cast<int>(info.kind)
        //     << " insn_len=" << static_cast<int>(info.insn_len);
        // XOBO_INFO(oss.str());

        installed++;
        if (is_short) {
            installed_short++;
        } else {
            installed_long++;
        }
        // installed_site_addrs.push_back(site_addr);  profile版本
    }

    // Backfill file header with actual number of installed entries.
    fseek(mf, 0, SEEK_SET);
    fwrite(&installed, sizeof(installed), 1, mf);
    fclose(mf);

    XOBO_INFO("indirect-call trampoline installed=" + std::to_string(installed) +
              " (long: " + std::to_string(installed_long) + ", short: " + std::to_string(installed_short) + ")" +
              ", skipped=" + std::to_string(skipped));

    if (installed_limit == std::numeric_limits<size_t>::max()) {
        XOBO_INFO("indirect-call detail: installed_limit=unlimited");
    } else {
        XOBO_INFO("indirect-call detail: installed_limit=" + std::to_string(installed_limit));
    }

    if (!skip_site_addrs.empty()) {
        std::ostringstream skip_oss;
        skip_oss << "indirect-call detail: skip_sites=";
        bool first = true;
        for (auto addr : skip_site_addrs) {
            if (!first) skip_oss << ",";
            skip_oss << "0x" << std::hex << addr;
            first = false;
        }
        XOBO_INFO(skip_oss.str());
    }

    XOBO_INFO("indirect-call detail: total=" + std::to_string(g_indirect_call_sites.size()) +
              " kind_reg=" + std::to_string(kind_reg_total) + " kind_mem=" + std::to_string(kind_mem_total) +
              " kind_other=" + std::to_string(kind_other_total));

    XOBO_INFO("indirect-call profile detail: profiled_sites_total=" + std::to_string(profiled_sites_total) +
              " profiled_sites_tried=" + std::to_string(profiled_sites_tried) +
              " profiled_sites_installed=" + std::to_string(profiled_sites_installed));

    XOBO_INFO("indirect-call detail: installed_mode_direct=" + std::to_string(installed_mode_direct) +
              " installed_mode_small=" + std::to_string(installed_mode_small) +
              " installed_mode_fallback=" + std::to_string(installed_mode_fallback) +
              " installed_mode_aggressive5=" + std::to_string(installed_mode_aggressive5));

    XOBO_INFO("indirect-call detail: site_cache_enabled=" +
              std::to_string(g_icall_site_cache_enabled ? 1 : 0) +
              " lbr_reuse_mode=" + std::to_string(g_icall_lbr_reuse_mode ? 1 : 0) +
              " hot_inline_enabled=" + std::to_string(g_icall_hot_inline_enabled ? 1 : 0) +
              " target_profiled_only=" +
              std::to_string(g_icall_target_profiled_only_enabled ? 1 : 0) +
              " site_cache_topn=" + std::to_string(g_icall_site_cache_topn) +
              " site_cache_sites_emitted=" + std::to_string(site_cache_sites_emitted) +
              " site_cache_targets_emitted=" + std::to_string(site_cache_targets_emitted) +
              " hot_inline_sites_emitted=" + std::to_string(hot_inline_sites_emitted) +
              " hot_inline_targets_emitted=" + std::to_string(hot_inline_targets_emitted) +
              " hot_inline_targets_skipped=" + std::to_string(hot_inline_targets_skipped) +
              " direct_rel32_enabled=" + std::to_string(g_icall_direct_rel32_enabled ? 1 : 0) +
              " direct_rel32_sites_patched=" + std::to_string(direct_rel32_sites_patched) +
              " direct_rel32_targets_patched=" + std::to_string(direct_rel32_targets_patched) +
              " direct_rel32_targets_out_of_range=" +
              std::to_string(direct_rel32_targets_out_of_range));

    XOBO_INFO("indirect-call detail: skipped_target_reg_oob=" + std::to_string(skipped_target_reg_oob) +
              " skipped_mem_addring_unsupported=" + std::to_string(skipped_mem_addring_unsupported) +
              " skipped_rsp_dependent=" + std::to_string(skipped_rsp_dependent) +
              " skipped_runtime_mismatch=" + std::to_string(skipped_runtime_mismatch) +
              " skipped_mmap_failed=" + std::to_string(skipped_mmap_failed) +
              " skipped_patch_rel32_far=" + std::to_string(skipped_patch_rel32_far) +
              " skipped_patch_unsupported=" + std::to_string(skipped_patch_unsupported) + " skipped_patch_no_island=" +
              std::to_string(skipped_patch_no_island) + " skipped_patch_other=" + std::to_string(skipped_patch_other));

    for (const auto &pool : g_tramp_pools) {
        tramp_pool_total++;
        if (pool.near_site) tramp_pool_near++;
    }
    XOBO_INFO("indirect-call detail: tramp_pool_total=" + std::to_string(tramp_pool_total) +
              " tramp_pool_near=" + std::to_string(tramp_pool_near));

    // profile版
    // build_indirect_call_site_hit_table(installed_site_addrs, data_path);
    // start_icall_profile_dump_thread_if_needed();

    // if (!g_icall_profile_dump_registered) {
    //     std::atexit(dump_indirect_call_profile_hits_at_exit);
    //     g_icall_profile_dump_registered = true;
    //     XOBO_INFO("registered atexit handler for indirect_call_profile_hits");
    // }
}

static bool patch_bolted_direct_call_site(FILE *recordFile,
                                          uint64_t runtime_site,
                                          uint64_t runtime_next,
                                          uint64_t expected_orig_target,
                                          uint64_t runtime_moved_target,
                                          int *fail_reason) {
    if (fail_reason) *fail_reason = 0;
    if (runtime_site == 0 || runtime_next <= runtime_site || runtime_moved_target == 0) {
        if (fail_reason) *fail_reason = 1;
        return false;
    }

    uint8_t *site_ptr = reinterpret_cast<uint8_t *>(runtime_site);
    if (site_ptr[0] != 0xE8) {
        if (fail_reason) *fail_reason = 2;
        return false;
    }

    uint32_t old_rel_u32 = 0;
    std::memcpy(&old_rel_u32, site_ptr + 1, sizeof(old_rel_u32));
    const int32_t old_rel = static_cast<int32_t>(old_rel_u32);
    const uint64_t current_target = static_cast<uint64_t>(static_cast<int64_t>(runtime_next) + old_rel);
    if (current_target != expected_orig_target) {
        if (current_target == runtime_moved_target) {
            if (fail_reason) *fail_reason = 3;  // already patched
        } else {
            if (fail_reason) *fail_reason = 4;  // stale metadata or BOLT already rewrote it
        }
        return false;
    }

    const int64_t new_rel = static_cast<int64_t>(runtime_moved_target) -
                            static_cast<int64_t>(runtime_next);
    if (!fits_signed_imm32_i64(new_rel)) {
        if (fail_reason) *fail_reason = 5;
        return false;
    }

    uint8_t patch[5];
    patch[0] = 0xE8;
    const int32_t rel32 = static_cast<int32_t>(new_rel);
    std::memcpy(patch + 1, &rel32, sizeof(rel32));

    if (!set_page_prot_for_range(recordFile, runtime_site, sizeof(patch), PROT_READ | PROT_WRITE | PROT_EXEC)) {
        if (fail_reason) *fail_reason = 6;
        return false;
    }
    std::memcpy(site_ptr, patch, sizeof(patch));
    if (!set_page_prot_for_range(recordFile, runtime_site, sizeof(patch), PROT_READ | PROT_EXEC)) {
        if (fail_reason) *fail_reason = 6;
        return false;
    }
    return true;
}

static void install_bolted_direct_call_patches(FILE *recordFile) {
    if (std::getenv("XOBO_BOLTED_DIRECT_CALL_DISABLE") != nullptr) {
        XOBO_INFO("bolted direct-call patch disabled by XOBO_BOLTED_DIRECT_CALL_DISABLE");
        return;
    }
    if (g_bolted_direct_call_sites.empty()) {
        XOBO_INFO("no bolted direct_call_sites loaded; skip bolted direct-call patch");
        return;
    }

    uint64_t tried = 0;
    uint64_t patched = 0;
    uint64_t skipped_missing_owner = 0;
    uint64_t skipped_missing_target = 0;
    uint64_t skipped_bad_site = 0;
    uint64_t skipped_already_patched = 0;
    uint64_t skipped_stale = 0;
    uint64_t skipped_rel32_far = 0;
    uint64_t skipped_mprotect = 0;
    uint64_t skipped_other = 0;

    const bool debug_bolted_dcall = (std::getenv("XOBO_DCALL_BOLTED_DEBUG") != nullptr);
    size_t debug_samples = 0;

    for (const auto &kv : g_bolted_direct_call_sites) {
        const bolted_direct_call_site_info &bs = kv.second;
        ++tried;

        auto owner_it = g_inserted_bolted_func_runtime.find(bs.owner_moved_func);
        if (owner_it == g_inserted_bolted_func_runtime.end()) {
            ++skipped_missing_owner;
            continue;
        }
        auto target_it = g_inserted_bolted_func_runtime.find(bs.moved_target);
        if (target_it == g_inserted_bolted_func_runtime.end()) {
            ++skipped_missing_target;
            continue;
        }

        const uint64_t runtime_site = owner_it->second + bs.offset_in_moved_func;
        const uint64_t runtime_next = runtime_site + bs.insn_len;
        int fail_reason = 0;
        const bool ok = patch_bolted_direct_call_site(recordFile,
                                                      runtime_site,
                                                      runtime_next,
                                                      bs.orig_target,
                                                      target_it->second,
                                                      &fail_reason);
        if (!ok) {
            switch (fail_reason) {
                case 2:
                    ++skipped_bad_site;
                    break;
                case 3:
                    ++skipped_already_patched;
                    break;
                case 4:
                    ++skipped_stale;
                    break;
                case 5:
                    ++skipped_rel32_far;
                    break;
                case 6:
                    ++skipped_mprotect;
                    break;
                default:
                    ++skipped_other;
                    break;
            }
            continue;
        }

        ++patched;
        if (debug_bolted_dcall && debug_samples < 20) {
            std::ostringstream oss;
            oss << "bolted_dcall_patch[" << debug_samples << "]"
                << " runtime_site=0x" << std::hex << runtime_site
                << " orig_target=0x" << bs.orig_target
                << " runtime_moved_target=0x" << target_it->second
                << " owner_runtime=0x" << owner_it->second;
            XOBO_INFO(oss.str());
            ++debug_samples;
        }
    }

    XOBO_INFO("bolted direct-call patch: tried=" + std::to_string(tried) +
              " patched=" + std::to_string(patched) +
              " skipped_missing_owner=" + std::to_string(skipped_missing_owner) +
              " skipped_missing_target=" + std::to_string(skipped_missing_target) +
              " skipped_bad_site=" + std::to_string(skipped_bad_site) +
              " skipped_already_patched=" + std::to_string(skipped_already_patched) +
              " skipped_stale=" + std::to_string(skipped_stale) +
              " skipped_rel32_far=" + std::to_string(skipped_rel32_far) +
              " skipped_mprotect=" + std::to_string(skipped_mprotect) +
              " skipped_other=" + std::to_string(skipped_other));
}

// 间接调用的相关改动结束

int __libc_start_main(void *orig_main,
                      int argc,
                      char *argv[],
                      void (*init_func)(void),
                      void (*fini_func)(void),
                      void (*rtld_fini_func)(void),
                      void *stack_end) {
    typedef void (*fnptr_type)(void);
    typedef int (*orig_func_type)(void *, int, char *[], fnptr_type, fnptr_type, fnptr_type, void *);
    orig_func_type orig_func;
    int ret = 0;
    orig_func = (orig_func_type)dlsym(RTLD_NEXT, "__libc_start_main");
    ret = orig_func(orig_main, argc, argv, (fnptr_type)init_func, (fnptr_type)fini_func, rtld_fini_func, stack_end);
    return ret;
}

void print_err_and_exit(FILE *recordFile, std::string func, long addr = 0, long len = 0, long page = 0) {
#ifdef DEBUG_INFO
    std::string command = "[tracee (lib)] " + func + " failed\n";
    fprintf(recordFile, "%s", command.c_str());
    fprintf(recordFile, "[tracee (lib)] error: %s\n", strerror(errno));
    fprintf(recordFile, "[tracee (lib)] target addr = 0x%lx, len=%ld, page_aligned=%lx\n", addr, len, page);
    fflush(recordFile);
#endif
    exit(-1);
}

void record_machine_code(FILE *recordFile, uint8_t *machine_code, unsigned int len) {
#ifdef DEBUG_INFO
    for (unsigned int i = 0; i < len; i++) {
        fprintf(recordFile, "%x ", (int)machine_code[i]);
    }
    fprintf(recordFile, "\n\n");
    fflush(recordFile);
#endif
}

void print_func_name(FILE *recordFile, std::string func) {
#ifdef DEBUG_INFO
    std::string func_name = "------------------------ " + func + " ------------------------\n";
    fprintf(recordFile, "%s", func_name.c_str());
    fflush(recordFile);
#endif
}

void insert_code_to_orig_text_sec(FILE *pFile, FILE *recordFile, long base_n) {
    std::unordered_set<long> allocated_pages;
    while (true) {
        long address;
        long len;
        if (fread(&address, sizeof(long), 1, pFile) == 0) break;
#ifdef DEBUG_INFO
        fprintf(recordFile, "function address: %lx\n", address);
#endif
        if (fread(&len, sizeof(long), 1, pFile) <= 0) print_err_and_exit(recordFile, "fread() len: ");
        uint8_t machine_code[len];
        if (fread(machine_code, sizeof(uint8_t), len, pFile) <= 0)
            print_err_and_exit(recordFile, "fread() machine code: ");
        address += base_n;
        // get the page aligned address of the function pointer
        void *page_aligned_addr = (void *)((long)address & (~MMAP_PAGE_OFFSET));
        for (long offset = 0; offset <= address + len - (long)page_aligned_addr + MMAP_PAGE_SIZE;
             offset += MMAP_PAGE_SIZE) {
            long new_addr = offset + (long)page_aligned_addr;
            if (allocated_pages.find(new_addr) == allocated_pages.end()) {
                allocated_pages.insert(new_addr);
                int err = mprotect((void *)new_addr, MMAP_PAGE_SIZE, PROT_READ | PROT_WRITE | PROT_EXEC);
                if (err < 0) print_err_and_exit(recordFile, "mprotect");
            }
        }
        // insert the machine code
        uint8_t *addr = (uint8_t *)address;
        memcpy(addr, machine_code, len);

        record_machine_code(recordFile, machine_code, len);
    }
}

void create_tcp_socket(int &listen_fd, struct sockaddr_in &servaddr) {
    bzero(&servaddr, sizeof(servaddr));
    servaddr.sin_family = AF_INET;
    servaddr.sin_addr.s_addr = htons(INADDR_ANY);
    servaddr.sin_port = htons(18000);
    if (bind(listen_fd, (struct sockaddr *)&servaddr, sizeof(servaddr)) < 0) {
        XOBO_ERROR("bind failed: " + std::string(strerror(errno)));
        exit(-1);
    }
    if (listen(listen_fd, 10) < 0) {
        XOBO_ERROR("listen failed: " + std::string(strerror(errno)));
        exit(-1);
    }
}

std::string get_data_path(int listen_fd) {
    struct sockaddr_in clientaddr;
    socklen_t clientaddrlen = sizeof(clientaddr);
    int comm_fd = accept(listen_fd, (struct sockaddr *)&clientaddr, &clientaddrlen);
    const int enable = 1;
    if (setsockopt(comm_fd, SOL_SOCKET, SO_REUSEADDR, &enable, sizeof(int)) < 0) {
        XOBO_ERROR("setsockopt(SO_REUSEADDR) failed");
        exit(-1);
    }

    XOBO_INFO("connection from " + std::string(inet_ntoa(clientaddr.sin_addr)));
    char *buf = (char *)malloc(500 * sizeof(char));
    memset(buf, 0, 500 * sizeof(char));
    int n = read(comm_fd, buf, 499);  // Read up to 499 bytes to leave room for null terminator
    if (n <= 0) {
        XOBO_ERROR("error in receiving msg from tracee.");
        free(buf);
        close(comm_fd);
        exit(-1);
    }
    buf[n] = '\0';  // Ensure null termination
    close(comm_fd);
    std::string path(buf);
    free(buf);
    return path;
}

void before_main() {
    // delete the ld_preload environment variable
    for (int i = 0; environ[i] != NULL; i++) {
        if (strcmp(environ[i], LD_PRELOAD_PATH) == 0) {
            int err = unsetenv("LD_PRELOAD");
            if (err != 0) {
                exit(-1);
            }
            break;
        }
    }

    XOBO_INFO("The virtual address of insert_machine_code() is: " + std::to_string((long)insert_machine_code));

    int sockfd = socket(PF_INET, SOCK_STREAM, 0);
    const int enable = 1;
    if (sockfd < 0) {
        XOBO_ERROR("cannot open socket (" + std::string(strerror(errno)) + ")");
        exit(-1);
    }
    if (setsockopt(sockfd, SOL_SOCKET, SO_REUSEADDR, &enable, sizeof(int)) < 0) {
        XOBO_ERROR("setsockopt(SO_REUSEADDR) failed");
        exit(-1);
    }

    // open a socket, connect to the tracer's parent process
    // and sends the address of insert_machine_code() to tracer
    struct sockaddr_in servaddr;
    bzero(&servaddr, sizeof(servaddr));
    servaddr.sin_family = AF_INET;
    servaddr.sin_port = htons(8100);
    inet_pton(AF_INET, "localhost", &(servaddr.sin_addr));
    if (connect(sockfd, (struct sockaddr *)&servaddr, sizeof(servaddr)) < 0) {
        XOBO_ERROR("connect failed: " + std::string(strerror(errno)));
        exit(-1);
    }

    // convert the virtual address of insert_machine_code()
    std::string addr = std::to_string((long)insert_machine_code);
    // char *buf = (char *)malloc(sizeof(char) * (addr.size() + 1));  // +1 for null terminator
    // strcpy(buf, addr.c_str());
    // allocate enough space for the string *plus* the null terminator to avoid
    // overflowing the buffer when using C-string APIs
    char *buf = static_cast<char *>(malloc(addr.size() + 1));
    if (!buf) {
        XOBO_FATAL("malloc failed when preparing address buffer");
        exit(-1);
    }

    // copy the characters and explicitly terminate
    memcpy(buf, addr.c_str(), addr.size());
    buf[addr.size()] = '\0';

    int n = write(sockfd, buf, addr.size());
    if (n <= 0) {
        free(buf);
        exit(-1);
    }
    free(buf);
    close(sockfd);
}

void insert_BOLTed_function(FILE *pFile, FILE *recordFile, long base_n) {
    print_func_name(recordFile, "BOLTed functions");
    std::unordered_set<long> allocated_pages;
    g_inserted_bolted_func_runtime.clear();

    // 新增：记录所有已插入 BOLTed function 的运行时入口地址
    g_moved_func_runtime_set.clear();
    g_moved_func_runtime_min = std::numeric_limits<uint64_t>::max();
    g_moved_func_runtime_max = 0;

    if (pFile != NULL) {
        while (true) {
            long address;
            long len;
            if (fread(&address, sizeof(long), 1, pFile) == 0) break;
            if (fread(&len, sizeof(long), 1, pFile) <= 0) print_err_and_exit(recordFile, "fread() len: ");
            uint8_t machine_code[len];
            if (fread(machine_code, sizeof(uint8_t), len, pFile) <= 0)
                print_err_and_exit(recordFile, "fread() machine code:");

            address += base_n;

#ifdef DEBUG_INFO
            fprintf(recordFile, "-------------\n");
            fprintf(recordFile, "[tracee (lib)] target addr = 0x%lx, len=%ld\n", address, len);
            fflush(recordFile);
#endif
            // get the page aligned address of the function pointer
            void *page_aligned_addr = (void *)((long)address & (~MMAP_PAGE_OFFSET));

            for (long offset = 0; offset <= address + len - (long)page_aligned_addr + MMAP_PAGE_SIZE;
                 offset += MMAP_PAGE_SIZE) {
                long new_addr = offset + (long)page_aligned_addr;
                if (allocated_pages.find(new_addr) == allocated_pages.end()) {
                    allocated_pages.insert(new_addr);
                    void *mapped = mmap((void *)new_addr,
                                        MMAP_PAGE_SIZE,
                                        PROT_READ | PROT_WRITE | PROT_EXEC,
                                        MAP_FIXED_NOREPLACE | MAP_ANONYMOUS | MAP_PRIVATE,
                                        0,
                                        0);
                    // if (mapped == MAP_FAILED) print_err_and_exit(recordFile, "mmap");
                    int err = mprotect((void *)new_addr, MMAP_PAGE_SIZE, PROT_READ | PROT_WRITE | PROT_EXEC);
                    if (err < 0) print_err_and_exit(recordFile, "mprotect");
                }
            }

            // insert the machine code
            uint8_t *addr = (uint8_t *)address;
            memcpy(addr, machine_code, len);
            // g_inserted_bolted_func_runtime[static_cast<uint64_t>(address - base_n)] = static_cast<uint64_t>(address);
            const uint64_t runtime_moved_addr = static_cast<uint64_t>(address);

            g_inserted_bolted_func_runtime[static_cast<uint64_t>(address - base_n)] = runtime_moved_addr;

            // 新增：moved/BOLTed function runtime entry set
            g_moved_func_runtime_set.insert(runtime_moved_addr);

            if (runtime_moved_addr < g_moved_func_runtime_min) {
                g_moved_func_runtime_min = runtime_moved_addr;
            }
            if (runtime_moved_addr > g_moved_func_runtime_max) {
                g_moved_func_runtime_max = runtime_moved_addr;
            }

#ifdef DEBUG_INFO
            fprintf(recordFile, "function address: %lx\n", address);
#endif
            record_machine_code(recordFile, machine_code, len);
        }

        for (auto itr : allocated_pages) {
            int err = mprotect((void *)itr, MMAP_PAGE_SIZE, PROT_READ | PROT_EXEC);
            if (err < 0) print_err_and_exit(recordFile, "mprotect");
        }
    } else {
        XOBO_ERROR("cannot open bolted_functions.bin");
        exit(-1);
    }
}

void insert_call_site(FILE *pFile, FILE *recordFile, long base_n) {
    print_func_name(recordFile, "call sites");
    std::unordered_set<long> allocated_pages;
    if (pFile != NULL) {
        insert_code_to_orig_text_sec(pFile, recordFile, base_n);
    } else {
        XOBO_ERROR("cannot open call_sites.bin");
        exit(-1);
    }
}

void insert_v_table(FILE *pFile, FILE *recordFile, long base_n) {
    print_func_name(recordFile, "vtable");
    std::unordered_set<long> allocated_pages;
    if (pFile != NULL) {
        insert_code_to_orig_text_sec(pFile, recordFile, base_n);
    } else {
        XOBO_ERROR("cannot open v_table.bin");
        exit(-1);
    }
    fflush(recordFile);
}

void insert_unmoved_func(FILE *pFile, FILE *recordFile, long base_n) {
    print_func_name(recordFile, "unmoved func");
    std::unordered_set<long> allocated_pages;
    if (pFile != NULL) {
        insert_code_to_orig_text_sec(pFile, recordFile, base_n);
    } else {
        XOBO_ERROR("cannot open unmoved_functions.bin");
        exit(-1);
    }
}

// 获取到mongodb运行时的进程ID号，以得到mao的基址地址
long get_module_base(const std::string& module_name)
{
    std::ifstream maps("/proc/self/maps");

    std::string line;

    while (std::getline(maps, line)) {

        if (line.find(module_name) == std::string::npos)
            continue;

        unsigned long start;
        unsigned long offset;

        sscanf(
            line.c_str(),
            "%lx-%*lx %*s %lx",
            &start,
            &offset
        );

        return static_cast<long>(start - offset);
    }

    return 0;
}

void insert_machine_code(void) {
    long base_n = 0;
    // base_n = get_module_base("/home/jxli/xobo-master/xobo_data/mongodb/tools/mongodb-linux-x86_64-ubuntu2404-8.0.24/bin/mongod");

    XOBO_INFO("mongod runtime base = 0x" +std::to_string(base_n));

    int listen_fd = socket(PF_INET, SOCK_STREAM, 0);
    const int enable = 1;
    if (setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &enable, sizeof(int)) < 0) {
        XOBO_ERROR("setsockopt(SO_REUSEADDR) failed");
        exit(-1);
    }
    struct sockaddr_in servaddr0;

    create_tcp_socket(listen_fd, servaddr0);

    // open a socket, connect to the tracer's parent process
    // and sends the address of insert_machine_code() to tracer
    int sockfd = socket(PF_INET, SOCK_STREAM, 0);
    if (setsockopt(sockfd, SOL_SOCKET, SO_REUSEADDR, &enable, sizeof(int)) < 0) {
        XOBO_ERROR("setsockopt(SO_REUSEADDR) failed");
        exit(-1);
    }

    struct sockaddr_in servaddr;
    bzero(&servaddr, sizeof(servaddr));
    servaddr.sin_family = AF_INET;
    servaddr.sin_port = htons(18080);
    inet_pton(AF_INET, "localhost", &(servaddr.sin_addr));
    if (connect(sockfd, (struct sockaddr *)&servaddr, sizeof(servaddr)) < 0) {
        XOBO_ERROR("connect failed: " + std::string(strerror(errno)));
        exit(-1);
    }

    std::string data_path = get_data_path(listen_fd);

    close(listen_fd);

    FILE *bolted_functions_file, *call_sites_file, *vtable_file, *unmoved_func_file, *log_file;
    std::string bolted_functions_path = data_path + "/bolted_functions.bin";
    std::string call_sites_path = data_path + "/call_sites.bin";
    std::string vtable_path = data_path + "/vtable.bin";
    std::string unmoved_func_path = data_path + "/unmoved_func.bin";
    std::string bolted_func_map_path = data_path + "/bolted_func_map.bin";              // TODO
    std::string indirect_call_sites_path = data_path + "/indirect_call_sites_all.bin";  // TODO
    std::string bolted_direct_call_sites_path = data_path + "/direct_call_sites_bolted.bin";
    std::string log_path = data_path + "/debug.log";
    const std::string legacy_icall_profile_path =
        data_path + "/indirect_call_site_targets.txt";
    const std::string lbr_icall_profile_path =
        data_path + "/lbr_indirect_call_site_targets.txt";

    bolted_functions_file = fopen(bolted_functions_path.c_str(), "r");
    call_sites_file = fopen(call_sites_path.c_str(), "r");
    vtable_file = fopen(vtable_path.c_str(), "r");
    unmoved_func_file = fopen(unmoved_func_path.c_str(), "r");

    g_icall_lbr_reuse_mode = false;
    g_icall_lbr_reuse_error = false;
    g_icall_lbr_reuse_topk = 0;
    g_icall_lbr_reuse_max_targets = 0;
    g_icall_lbr_reuse_long_only = false;
    g_icall_lbr_reuse_hash_fallback = true;

    std::ifstream lbr_profile_probe(lbr_icall_profile_path);
    const bool lbr_profile_available =
        lbr_profile_probe && lbr_profile_probe.peek() != std::ifstream::traits_type::eof();
    const xobo::IcallTopKSetting topk_setting =
        xobo::parse_icall_topk(std::getenv("XOBO_ICALL_TOPK"));
    const xobo::IcallLbrReuseDecision lbr_reuse =
        xobo::decide_icall_lbr_reuse(
            std::getenv("XOBO_REUSE_BOLT") != nullptr,
            topk_setting,
            lbr_icall_profile_path,
            lbr_profile_available);

    std::string selected_icall_profile_path = legacy_icall_profile_path;
    if (lbr_reuse.status == xobo::IcallLbrReuseStatus::Enabled) {
        g_icall_lbr_reuse_mode = true;
        g_icall_lbr_reuse_topk = lbr_reuse.topk;
        g_icall_lbr_reuse_max_targets = lbr_reuse.max_targets_per_site;
        g_icall_lbr_reuse_long_only = lbr_reuse.long_sites_only;
        g_icall_lbr_reuse_hash_fallback = lbr_reuse.use_global_hash_fallback;
        selected_icall_profile_path = lbr_reuse.profile_path;
        XOBO_INFO("automatic LBR inline-cache reuse enabled: profile=" +
                  selected_icall_profile_path + " topk=" +
                  std::to_string(g_icall_lbr_reuse_topk) +
                  " max_targets=2 long_only=" +
                  std::to_string(g_icall_lbr_reuse_long_only ? 1 : 0) +
                  " hash_fallback=0" +
                  " hit_branch=je_rel32 range_fallback=jne_rel8_mov_jmp");
    } else if (lbr_reuse.status == xobo::IcallLbrReuseStatus::MissingProfile) {
        g_icall_lbr_reuse_error = true;
        XOBO_ERROR("XOBO_REUSE_BOLT with positive XOBO_ICALL_TOPK requires a non-empty LBR profile: " +
                   lbr_icall_profile_path);
    } else if (lbr_reuse.status == xobo::IcallLbrReuseStatus::InvalidTopK) {
        g_icall_lbr_reuse_error = true;
        XOBO_ERROR("XOBO_REUSE_BOLT requires XOBO_ICALL_TOPK to be a non-negative integer");
    }

    // Load the BOLT map before resolving profile targets to moved addresses.
    // In automatic reuse mode both target heat and the per-site cache come
    // from the dedicated LBR profile produced by the acquisition run.
    load_bolted_func_map(bolted_func_map_path, selected_icall_profile_path);
    if (!g_icall_lbr_reuse_error) {
        load_icall_site_cache_profile(selected_icall_profile_path,
                                      g_icall_lbr_reuse_mode);
    } else {
        g_icall_site_cache.clear();
        g_icall_site_cache_enabled = false;
        g_icall_hot_inline_enabled = false;
        g_icall_direct_rel32_enabled = false;
        g_icall_target_profiled_only_enabled = false;
    }
    // load indirect call sites map for trampoline use
    load_indirect_call_sites(indirect_call_sites_path);  // TDOO
    load_bolted_direct_call_sites(bolted_direct_call_sites_path);
    load_indirect_call_site_weights_text(data_path + "/perf_script_sites.txt");
    load_code_intervals(data_path + "/code_intervals.bin");

    log_file = fopen(log_path.c_str(), "w");

    std::unordered_set<long> allocated_pages;

    if (log_file != NULL) {
        if (bolted_functions_file != NULL) {
            insert_BOLTed_function(bolted_functions_file, log_file, base_n);
            fclose(bolted_functions_file);
        }
        // if (call_sites_file != NULL) {
        //     insert_call_site(call_sites_file, log_file, base_n);
        //     fclose(call_sites_file);
        // }
        // if (vtable_file != NULL) {
        //     insert_v_table(vtable_file, log_file, base_n);
        //     fclose(vtable_file);
        // }
        if (unmoved_func_file != NULL) {
            insert_unmoved_func(unmoved_func_file, log_file, base_n);
            fclose(unmoved_func_file);
        }

        // install_bolted_direct_call_patches(log_file);

        // Only patch indirect-call sites in the original (non-BOLTed) code region.
        install_indirect_call_trampolines(data_path, log_file, base_n);
    }

    for (auto itr : allocated_pages) {
        int err = mprotect((void *)itr, MMAP_PAGE_SIZE, PROT_READ | PROT_EXEC);
        if (err < 0) print_err_and_exit(log_file, "mprotect", itr);
    }

    fclose(log_file);
    close(sockfd);
    close(listen_fd);

    XOBO_INFO("insert_machine_code() is done");
    raise(SIGSTOP);
}
