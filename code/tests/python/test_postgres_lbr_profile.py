import importlib
import unittest


class PostgresLbrProfileTest(unittest.TestCase):
    def module(self):
        return importlib.import_module("scripts.workloads.postgres_lbr_profile")

    def test_profile_commands_attach_perf_before_new_pgbench_backends(self):
        profile = self.module()
        options = profile.PgbenchProfileOptions(
            pgbench="/opt/postgres/bin/pgbench",
            host="127.0.0.1",
            port=5433,
            user="xobo",
            database="xobo_ro_db",
            clients=16,
            threads=16,
            read_only=True,
        )
        plan = profile.build_profile_plan(
            options=options,
            perf="/usr/bin/perf",
            postmaster_pid=4321,
            perf_output="/tmp/lbr.data",
            warmup_seconds=60,
            profile_seconds=80,
            sample_period=128,
        )

        self.assertEqual([stage.name for stage in plan], [
            "warmup", "start_perf", "profile_workload",
        ])
        self.assertEqual(plan[0].command[-3:], ["-T", "60", "xobo_ro_db"])
        self.assertIn("-S", plan[0].command)
        self.assertEqual(plan[1].command, [
            "/usr/bin/perf", "record", "-e", "br_inst_retired.indirect:u",
            "-c", "128", "-j", "ind_call,u", "-p", "4321", "-o",
            "/tmp/lbr.data", "--", "sleep", "82",
        ])
        self.assertEqual(plan[2].command[-3:], ["-T", "80", "xobo_ro_db"])

    def test_merge_profiles_sums_weights_and_reranks_targets(self):
        profile = self.module()
        weights = profile.merge_weight_profiles([
            "0x20 4\n0x10 8\n",
            "0x10 3\n0x30 9\n",
        ])
        self.assertEqual(weights, [(0x10, 11), (0x30, 9), (0x20, 4)])

        targets = profile.merge_target_profiles([
            "site=0x10 orig=0x200 hits=7 rank=1\n"
            "site=0x10 orig=0x300 hits=2 rank=2\n"
            "summary pairs=2 sites=1 samples=9\n",
            "site=0x10 orig=0x300 hits=9 rank=1\n"
            "site=0x20 orig=0x400 hits=5 rank=1\n"
            "summary pairs=2 sites=2 samples=14\n",
        ])
        self.assertEqual(
            [(row.site, row.target, row.hits, row.rank) for row in targets],
            [
                (0x10, 0x300, 11, 1),
                (0x10, 0x200, 7, 2),
                (0x20, 0x400, 5, 1),
            ],
        )

    def test_merge_rejects_malformed_profile_lines(self):
        profile = self.module()
        with self.assertRaisesRegex(ValueError, "malformed weight profile"):
            profile.merge_weight_profiles(["not-a-profile\n"])
        with self.assertRaisesRegex(ValueError, "malformed target profile"):
            profile.merge_target_profiles(["site=0x10 bad\n"])

    def test_render_merged_profiles_preserves_canonical_text_format(self):
        profile = self.module()
        weights = [(0x10, 11), (0x20, 4)]
        targets = [
            profile.TargetRecord(0x10, 0x300, 11, 1),
            profile.TargetRecord(0x10, 0x200, 7, 2),
        ]
        self.assertEqual(profile.render_weight_profile(weights), "0x10 11\n0x20 4\n")
        self.assertEqual(
            profile.render_target_profile(targets),
            "site=0x10 orig=0x300 hits=11 rank=1\n"
            "site=0x10 orig=0x200 hits=7 rank=2\n"
            "summary pairs=2 sites=1 samples=18\n",
        )


if __name__ == "__main__":
    unittest.main()
