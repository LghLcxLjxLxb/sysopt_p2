import subprocess
import sys
import tempfile
import unittest
import importlib
import importlib.util
from pathlib import Path

import scripts.workloads.runner as workload_runner
from scripts.workloads.runner import (
    ExperimentPaths,
    affinity_prefix,
    build_xobo_environment,
    command_without_redirection,
    validate_dependencies,
)


class WorkloadRunnerTest(unittest.TestCase):
    def config(self, root: Path):
        return {
            "workload_name": "postgres",
            "workload": {
                "name": "postgres",
                "benchmark_format": "pgbench",
                "ready_cmd": "/bin/true",
                "startup_timeout_seconds": 10,
            },
            "binaries": {
                "server": "/bin/true",
                "taskset": "/usr/bin/taskset",
                "numactl": "/usr/bin/numactl",
            },
            "directories": {
                "tmp_data_dir": str(root / "xobo_data" / "postgres"),
                "results_dir": str(root / "results" / "postgres"),
                "lib": str(root / "build" / "lib"),
            },
            "commands": {
                "server_cmd": "/bin/true",
                "init_benchmark_cmd": "/bin/true",
                "run_benchmark_cmd": "/bin/true",
            },
            "generals": {"bind_core": "0-3", "bind_numa": "--membind=0"},
            "_meta": {"path": str(root / "postgres.json")},
        }

    def test_archive_paths_are_deterministic(self):
        paths = ExperimentPaths.create(Path("results"), "postgres", "xobo", 2)
        self.assertEqual(paths.benchmark.name, "benchmark_postgres_xobo_run2.txt")
        self.assertEqual(paths.server_log.name, "server_postgres_xobo_run2.log")
        self.assertEqual(paths.metadata.name, "metadata_postgres_xobo_run2.json")

    def test_affinity_prefix_matches_runtime_order(self):
        with tempfile.TemporaryDirectory() as directory:
            config = self.config(Path(directory))
            self.assertEqual(
                affinity_prefix(config),
                ["/usr/bin/numactl", "--membind=0", "/usr/bin/taskset", "-c", "0-3"],
            )

    def test_xobo_environment_is_canonical(self):
        environment = build_xobo_environment(Path("/tmp/postgres.json"), topk=1000)
        self.assertEqual(environment["XOBO_CONFIG"], "/tmp/postgres.json")
        self.assertEqual(environment["XOBO_REUSE_BOLT"], "1")
        self.assertEqual(environment["XOBO_ICALL_TOPK"], "1000")
        self.assertNotIn("XOBO_ICALL_SHORT_ONLY", environment)

    def test_metadata_records_canonical_xobo_environment(self):
        self.assertTrue(hasattr(workload_runner, "metadata_optimization_settings"))
        self.assertEqual(
            workload_runner.metadata_optimization_settings("xobo", 1000),
            {"XOBO_REUSE_BOLT": "1", "XOBO_ICALL_TOPK": "1000"},
        )
        self.assertEqual(workload_runner.metadata_optimization_settings("base", 1000), {})

    def test_readonly_pgbench_wrapper_builds_warmup_and_measured_commands(self):
        module_name = "scripts.run_pgbench_readonly"
        self.assertIsNotNone(importlib.util.find_spec(module_name))
        wrapper = importlib.import_module(module_name)
        common = wrapper.PgbenchOptions(
            pgbench="/opt/pgsql/bin/pgbench",
            host="127.0.0.1",
            port=5433,
            user="xobo",
            clients=16,
            threads=16,
            database="xobo_ro_db",
        )
        self.assertEqual(
            wrapper.build_command(common, duration=60),
            [
                "/opt/pgsql/bin/pgbench", "-h", "127.0.0.1", "-p", "5433",
                "-U", "xobo", "-S", "-c", "16", "-j", "16", "-T", "60",
                "xobo_ro_db",
            ],
        )
        self.assertEqual(
            wrapper.build_command(common, duration=300, progress=1),
            [
                "/opt/pgsql/bin/pgbench", "-h", "127.0.0.1", "-p", "5433",
                "-U", "xobo", "-S", "-c", "16", "-j", "16", "-T", "300",
                "-P", "1", "xobo_ro_db",
            ],
        )

    def test_runner_captures_configured_shell_redirection_itself(self):
        self.assertEqual(
            command_without_redirection("/bin/server --flag > /tmp/server.log 2>&1"),
            ["/bin/server", "--flag"],
        )

    def test_check_only_reports_missing_xobo_artifacts(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            config = self.config(root)
            tracer = root / "Tracer"
            tracer.write_text("", encoding="utf-8")
            tracer.chmod(0o755)
            errors = validate_dependencies(config, "xobo", tracer)
            self.assertTrue(any("lbr_indirect_call_site_targets.txt" in error for error in errors))

    def test_cli_entrypoints_run_directly_from_repository_root(self):
        repository = Path(__file__).resolve().parents[2]
        for script in (
            "run_workload_experiment.py",
            "analyze_workloads.py",
            "run_postgres_lbr_profile.py",
            "merge_postgres_lbr_profiles.py",
        ):
            completed = subprocess.run(
                [sys.executable, str(repository / "scripts" / script), "--help"],
                cwd=repository,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
                check=False,
            )
            self.assertEqual(completed.returncode, 0, completed.stdout)


if __name__ == "__main__":
    unittest.main()
