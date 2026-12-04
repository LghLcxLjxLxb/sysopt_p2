import json
import tempfile
import unittest
from pathlib import Path

from scripts.workloads.config import ConfigError, load_workload_config


class WorkloadConfigTest(unittest.TestCase):
    def write_config(self, root: Path, **overrides) -> Path:
        config = {
            "workload_name": "postgres",
            "workload": {
                "benchmark_format": "pgbench",
                "ready_cmd": "/bin/true",
                "startup_timeout_seconds": 30,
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
                "run_benchmark_cmd": "/bin/true",
                "init_benchmark_cmd": "/bin/true",
            },
            "generals": {"bind_core": "0-3", "bind_numa": "--membind=0"},
        }
        for dotted_key, value in overrides.items():
            section, key = dotted_key.split("__", 1)
            config[section][key] = value
        path = root / "config.json"
        path.write_text(json.dumps(config), encoding="utf-8")
        return path

    def test_valid_config_is_loaded(self):
        with tempfile.TemporaryDirectory() as directory:
            path = self.write_config(Path(directory))
            loaded = load_workload_config(path)
            self.assertEqual(loaded["workload"]["name"], "postgres")

    def test_shell_redirection_is_not_treated_as_a_placeholder(self):
        with tempfile.TemporaryDirectory() as directory:
            path = self.write_config(
                Path(directory),
                commands__server_cmd="/bin/true > /tmp/server.log 2>&1",
            )
            loaded = load_workload_config(path)
            self.assertIn("> /tmp/server.log", loaded["commands"]["server_cmd"])

    def test_rejects_missing_required_field(self):
        with tempfile.TemporaryDirectory() as directory:
            path = self.write_config(Path(directory), commands__run_benchmark_cmd="")
            with self.assertRaisesRegex(ConfigError, "commands.run_benchmark_cmd"):
                load_workload_config(path)

    def test_rejects_non_positive_timeout(self):
        with tempfile.TemporaryDirectory() as directory:
            path = self.write_config(Path(directory), workload__startup_timeout_seconds=0)
            with self.assertRaisesRegex(ConfigError, "startup_timeout_seconds"):
                load_workload_config(path)

    def test_rejects_unedited_placeholders(self):
        with tempfile.TemporaryDirectory() as directory:
            path = self.write_config(Path(directory), binaries__server="<POSTGRES_BINARY>")
            with self.assertRaisesRegex(ConfigError, "placeholder"):
                load_workload_config(path)

    def test_requires_namespaced_artifact_directory(self):
        with tempfile.TemporaryDirectory() as directory:
            path = self.write_config(Path(directory), directories__tmp_data_dir="/tmp/xobo_data/mysql")
            with self.assertRaisesRegex(ConfigError, "workload name"):
                load_workload_config(path)

    def test_requires_namespaced_result_directory(self):
        with tempfile.TemporaryDirectory() as directory:
            path = self.write_config(Path(directory), directories__results_dir="/tmp/results/mysql")
            with self.assertRaisesRegex(ConfigError, "workload name"):
                load_workload_config(path)


if __name__ == "__main__":
    unittest.main()
