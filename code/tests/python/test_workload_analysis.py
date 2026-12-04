import math
import unittest

from scripts.workloads.analysis import (
    analyze_benchmark,
    analyze_lbr_profile,
    compare_runs,
    parse_xobo_log,
)


class WorkloadAnalysisTest(unittest.TestCase):
    def test_sysbench_summary_and_samples(self):
        text = """
[ 1s ] thds: 16 tps: 100.00 qps: 1600.00 lat (ms,95%): 2.00 err/s: 0.00 reconn/s: 0.00
[ 2s ] thds: 16 tps: 110.00 qps: 1760.00 lat (ms,95%): 1.90 err/s: 0.00 reconn/s: 0.00
transactions: 210 (105.00 per sec.)
ignored errors: 0 (0.00 per sec.)
reconnects: 0 (0.00 per sec.)
avg: 1.50
95th percentile: 1.90
"""
        result = analyze_benchmark(text, "sysbench")
        self.assertEqual(result["throughput"], 105.0)
        self.assertEqual(result["sample_median"], 105.0)
        self.assertAlmostEqual(result["sample_stddev"], 5.0)
        self.assertEqual(result["latency_avg_ms"], 1.5)
        self.assertEqual(result["latency_p95_ms"], 1.9)
        self.assertEqual(result["errors"], 0)

    def test_pgbench_summary(self):
        text = """
progress: 1.0 s, 120.0 tps, lat 2.0 ms stddev 0.4
progress: 2.0 s, 140.0 tps, lat 1.8 ms stddev 0.3
latency average = 1.900 ms
tps = 130.000000 (without initial connection time)
"""
        result = analyze_benchmark(text, "pgbench")
        self.assertEqual(result["throughput"], 130.0)
        self.assertEqual(result["sample_mean"], 130.0)
        self.assertEqual(result["latency_avg_ms"], 1.9)
        self.assertIsNone(result["latency_p95_ms"])

    def test_ycsb_summary_converts_microseconds(self):
        text = """
[OVERALL], Throughput(ops/sec), 25000
[READ], AverageLatency(us), 800
[READ], 95thPercentileLatency(us), 1200
[READ], 99thPercentileLatency(us), 1800
[READ], Return=ERROR, 3
"""
        result = analyze_benchmark(text, "ycsb")
        self.assertEqual(result["throughput"], 25000.0)
        self.assertEqual(result["latency_avg_ms"], 0.8)
        self.assertEqual(result["latency_p95_ms"], 1.2)
        self.assertEqual(result["latency_p99_ms"], 1.8)
        self.assertEqual(result["errors"], 3)

    def test_redis_summary_extracts_throughput_and_latency(self):
        text = """
====== SET ======
  100000 requests completed in 1.25 seconds
  throughput summary: 80000.00 requests per second
  latency summary (msec):
    avg: 0.42
    p95: 0.70
    p99: 1.10
"""
        result = analyze_benchmark(text, "redis")
        self.assertEqual(result["throughput"], 80000.0)
        self.assertEqual(result["latency_avg_ms"], 0.42)
        self.assertEqual(result["latency_p95_ms"], 0.70)
        self.assertEqual(result["latency_p99_ms"], 1.10)

    def test_xobo_counters(self):
        log = """
target_profile_eligible_sites=100 skipped_no_target_profile=40000
profiled_sites_total=200 profiled_sites_tried=100 profiled_sites_installed=100
indirect-call trampoline installed=100 (long: 100, short: 0), skipped=0
direct_rel32_targets_patched=120 direct_rel32_targets_out_of_range=2
tramp_pool_total=2 tramp_pool_near=2
target_profile_eligible_sites=473 skipped_no_target_profile=39808
profiled_sites_total=666 profiled_sites_tried=473 profiled_sites_installed=473
indirect-call trampoline installed=473 (long: 473, short: 0), skipped=0
direct_rel32_targets_patched=526 direct_rel32_targets_out_of_range=0
tramp_pool_total=1 tramp_pool_near=1
"""
        counters = parse_xobo_log(log)
        self.assertEqual(counters["eligible_sites"], 473)
        self.assertEqual(counters["selected_sites"], 473)
        self.assertEqual(counters["installed_sites"], 473)
        self.assertEqual(counters["direct_rel32_targets_patched"], 526)
        self.assertEqual(counters["trampoline_pools"], 1)

    def test_comparison_uses_independent_run_medians(self):
        result = compare_runs([100.0, 110.0, 105.0], [105.0, 120.0, 115.0])
        self.assertEqual(result["base_median"], 105.0)
        self.assertEqual(result["xobo_median"], 115.0)
        self.assertAlmostEqual(result["improvement_percent"], 1000.0 / 105.0)
        self.assertTrue(math.isfinite(result["improvement_percent"]))

    def test_lbr_target_concentration_uses_all_targets(self):
        profile = """
site=0x1000 orig=0x2000 hits=70 rank=1
site=0x1000 orig=0x3000 hits=20 rank=2
site=0x1000 orig=0x4000 hits=10 rank=3
site=0x1100 orig=0x5000 hits=100 rank=1
summary pairs=4 sites=2 samples=200
"""
        result = analyze_lbr_profile(profile)
        self.assertEqual(result["profiled_target_sites"], 2)
        self.assertEqual(result["site_target_pairs"], 4)
        self.assertAlmostEqual(result["top1_hit_concentration"], 0.85)
        self.assertAlmostEqual(result["top2_hit_concentration"], 0.95)


if __name__ == "__main__":
    unittest.main()
