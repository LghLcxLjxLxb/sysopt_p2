#!/usr/bin/env python3
"""Run repeated Redis BASE/XOBO experiments and summarize throughput."""
from __future__ import annotations
import argparse, json, subprocess, sys
from pathlib import Path

from scripts.workloads.analysis import analyze_benchmark, compare_runs


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument('--config', type=Path, default=Path('config/redis.json'))
    parser.add_argument('--runs', type=int, default=3)
    parser.add_argument('--topk', type=int, default=1000)
    parser.add_argument('--results-dir', type=Path)
    parser.add_argument('--tracer', type=Path, default=Path('build/bin/Tracer'))
    args = parser.parse_args()
    if args.runs <= 0:
        parser.error('--runs must be positive')
    config = json.loads(args.config.read_text())
    results = args.results_dir or Path(config['directories']['results_dir'])
    values = {'base': [], 'xobo': []}
    for run in range(1, args.runs + 1):
        for mode in ('base', 'xobo'):
            command = [sys.executable, 'scripts/run_workload_experiment.py',
                       '--config', str(args.config), '--mode', mode,
                       '--run', str(run), '--topk', str(args.topk),
                       '--tracer', str(args.tracer)]
            if args.results_dir:
                command += ['--results-dir', str(results)]
            subprocess.run(command, check=True)
            path = results / f'benchmark_redis_{mode}_run{run}.txt'
            parsed = analyze_benchmark(path.read_text(), config['workload']['benchmark_format'])
            if parsed['throughput'] is None:
                raise RuntimeError(f'cannot parse throughput from {path}')
            values[mode].append(parsed['throughput'])
            print(f'{mode} run{run}: {parsed["throughput"]:.2f} req/s, '
                  f'p95={parsed["latency_p95_ms"]} ms')
    comparison = compare_runs(values['base'], values['xobo'])
    print(json.dumps({'base': values['base'], 'xobo': values['xobo'],
                      'comparison': comparison}, indent=2))
    return 0

if __name__ == '__main__':
    raise SystemExit(main())
