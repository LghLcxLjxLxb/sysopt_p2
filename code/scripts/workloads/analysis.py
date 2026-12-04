"""Normalize benchmark output and XOBO installation evidence."""

from __future__ import annotations

import math
import re
import statistics
from typing import Any, Iterable


def _sample_statistics(samples: list[float]) -> dict[str, float | int | None]:
    if not samples:
        return {"sample_count": 0, "sample_mean": None,
                "sample_median": None, "sample_stddev": None}
    return {
        "sample_count": len(samples),
        "sample_mean": statistics.fmean(samples),
        "sample_median": statistics.median(samples),
        "sample_stddev": statistics.pstdev(samples),
    }


def _first_float(pattern: str, text: str) -> float | None:
    match = re.search(pattern, text, re.MULTILINE | re.IGNORECASE)
    return float(match.group(1)) if match else None


def _first_int(pattern: str, text: str) -> int | None:
    match = re.search(pattern, text, re.MULTILINE | re.IGNORECASE)
    return int(match.group(1)) if match else None


def _last_int(pattern: str, text: str) -> int | None:
    matches = re.findall(pattern, text, re.MULTILINE | re.IGNORECASE)
    return int(matches[-1]) if matches else None


def _analyze_sysbench(text: str) -> dict[str, Any]:
    samples = [float(value) for value in re.findall(
        r"^\[\s*\d+s\s*\].*?\btps:\s*([0-9.]+)", text, re.MULTILINE)]
    result: dict[str, Any] = {
        "throughput": _first_float(r"^\s*transactions:\s*\d+\s*\(([0-9.]+) per sec\.\)", text),
        "latency_avg_ms": _first_float(r"^\s*avg:\s*([0-9.]+)\s*$", text),
        "latency_p95_ms": _first_float(r"^\s*95th percentile:\s*([0-9.]+)\s*$", text),
        "latency_p99_ms": None,
        "errors": _first_int(r"^\s*ignored errors:\s*(\d+)", text),
        "reconnects": _first_int(r"^\s*reconnects:\s*(\d+)", text),
    }
    result.update(_sample_statistics(samples))
    return result


def _analyze_pgbench(text: str) -> dict[str, Any]:
    samples = [float(value) for value in re.findall(
        r"^progress:.*?\b([0-9.]+)\s+tps\b", text, re.MULTILINE)]
    result: dict[str, Any] = {
        "throughput": _first_float(r"^tps\s*=\s*([0-9.]+)", text),
        "latency_avg_ms": _first_float(r"^latency average\s*=\s*([0-9.]+)\s*ms", text),
        "latency_p95_ms": None,
        "latency_p99_ms": None,
        "errors": _first_int(r"^number of failed transactions:\s*(\d+)", text),
        "reconnects": None,
    }
    result.update(_sample_statistics(samples))
    return result


def _analyze_ycsb(text: str) -> dict[str, Any]:
    records: dict[str, dict[str, float]] = {}
    errors = 0
    for line in text.splitlines():
        match = re.match(r"^\[([^]]+)\],\s*([^,]+),\s*([0-9.]+)\s*$", line)
        if not match:
            continue
        operation, metric, value_text = match.groups()
        value = float(value_text)
        records.setdefault(operation, {})[metric] = value
        if metric == "Return=ERROR":
            errors += int(value)

    operation_records = [metrics for operation, metrics in records.items()
                         if operation != "OVERALL"]
    total_operations = sum(metrics.get("Operations", 0.0) for metrics in operation_records)

    def aggregate_latency(metric: str) -> float | None:
        values = [(metrics.get("Operations", 0.0), metrics[metric])
                  for metrics in operation_records if metric in metrics]
        if not values:
            return None
        if total_operations > 0 and sum(weight for weight, _ in values) > 0:
            denominator = sum(weight for weight, _ in values)
            return sum(weight * value for weight, value in values) / denominator / 1000.0
        return statistics.fmean(value for _, value in values) / 1000.0

    def conservative_percentile(metric: str) -> float | None:
        values = [metrics[metric] for metrics in operation_records if metric in metrics]
        return max(values) / 1000.0 if values else None

    return {
        "throughput": records.get("OVERALL", {}).get("Throughput(ops/sec)"),
        "latency_avg_ms": aggregate_latency("AverageLatency(us)"),
        "latency_p95_ms": conservative_percentile("95thPercentileLatency(us)"),
        "latency_p99_ms": conservative_percentile("99thPercentileLatency(us)"),
        "errors": errors,
        "reconnects": None,
        **_sample_statistics([]),
    }


def _analyze_redis(text: str) -> dict[str, Any]:
    throughput = _first_float(r"throughput summary:\s*([0-9.]+)\s+requests per second", text)
    avg = _first_float(r"\bavg:?\s*([0-9.]+)", text)
    p95 = _first_float(r"(?:^|\n)\s*95(?:\.000)?%\s*<=\s*([0-9.]+)\s+milliseconds", text)
    if p95 is None:
        p95 = _first_float(r"\bp95:?\s*([0-9.]+)", text)
    p99 = _first_float(r"(?:^|\n)\s*99(?:\.000)?%\s*<=\s*([0-9.]+)\s+milliseconds", text)
    if p99 is None:
        p99 = _first_float(r"\bp99:?\s*([0-9.]+)", text)
    table = re.search(
        r"^\s*([0-9.]+)\s+[0-9.]+\s+[0-9.]+\s+([0-9.]+)\s+([0-9.]+)\s+[0-9.]+\s*$",
        text, re.MULTILINE,
    )
    if table:
        avg = avg or float(table.group(1))
        p95 = p95 or float(table.group(2))
        p99 = p99 or float(table.group(3))
    return {
        "throughput": throughput,
        "latency_avg_ms": avg,
        "latency_p95_ms": p95,
        "latency_p99_ms": p99,
        "errors": _first_int(r"\berrors?:\s*(\d+)", text),
        "reconnects": None,
        **_sample_statistics([]),
    }


def analyze_benchmark(text: str, benchmark_format: str) -> dict[str, Any]:
    parsers = {
        "sysbench": _analyze_sysbench,
        "pgbench": _analyze_pgbench,
        "ycsb": _analyze_ycsb,
        "redis": _analyze_redis,
    }
    if benchmark_format not in parsers:
        raise ValueError(f"unsupported benchmark format: {benchmark_format}")
    result = parsers[benchmark_format](text)
    result["format"] = benchmark_format
    return result


def parse_xobo_log(text: str) -> dict[str, int | None]:
    fields = {
        "eligible_sites": r"target_profile_eligible_sites=(\d+)",
        "selected_sites": r"profiled_sites_tried=(\d+)",
        "installed_sites": r"indirect-call trampoline installed=(\d+)",
        "direct_rel32_targets_patched": r"direct_rel32_targets_patched=(\d+)",
        "direct_rel32_targets_out_of_range": r"direct_rel32_targets_out_of_range=(\d+)",
        "trampoline_pools": r"tramp_pool_total=(\d+)",
        "total_indirect_sites": r"indirect-call detail: total=(\d+)",
        "hot_indirect_sites": r"profiled_sites_total=(\d+)",
    }
    return {name: _last_int(pattern, text) for name, pattern in fields.items()}


def analyze_lbr_profile(text: str) -> dict[str, int | float | None]:
    sites: dict[int, dict[int, int]] = {}
    pairs = 0
    for line in text.splitlines():
        match = re.match(
            r"^site=(0x[0-9a-fA-F]+)\s+orig=(0x[0-9a-fA-F]+)\s+hits=(\d+)\s+rank=(\d+)$",
            line.strip(),
        )
        if not match:
            continue
        site = int(match.group(1), 16)
        hits = int(match.group(3))
        rank = int(match.group(4))
        sites.setdefault(site, {})[rank] = hits
        pairs += 1
    total_hits = sum(sum(targets.values()) for targets in sites.values())
    top1_hits = sum(targets.get(1, 0) for targets in sites.values())
    top2_hits = sum(targets.get(1, 0) + targets.get(2, 0)
                    for targets in sites.values())
    return {
        "profiled_target_sites": len(sites),
        "site_target_pairs": pairs,
        "target_hits": total_hits,
        "top1_hit_concentration": top1_hits / total_hits if total_hits else None,
        "top2_hit_concentration": top2_hits / total_hits if total_hits else None,
    }


def compare_runs(base_throughputs: Iterable[float],
                 xobo_throughputs: Iterable[float]) -> dict[str, float]:
    base = list(base_throughputs)
    xobo = list(xobo_throughputs)
    if not base or not xobo:
        raise ValueError("at least one BASE and one XOBO run are required")
    base_median = statistics.median(base)
    xobo_median = statistics.median(xobo)
    if base_median == 0:
        raise ValueError("BASE median throughput must be non-zero")
    improvement = (xobo_median - base_median) / base_median * 100.0
    if not math.isfinite(improvement):
        raise ValueError("throughput improvement is not finite")
    return {
        "base_median": base_median,
        "xobo_median": xobo_median,
        "improvement_percent": improvement,
    }
