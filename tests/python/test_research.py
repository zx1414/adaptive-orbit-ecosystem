"""End-to-end research tests against a real build, with no mock world."""

import argparse
import http.client
import importlib.util
import json
import socket
import struct
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
from agentsim_batch import AgentSimBatchEnv
from agentsim_env import AgentSimEnv

EXE = ROOT / "build" / "agentsim.exe"


class ResearchTests(unittest.TestCase):
    def test_serve_keeps_an_explicit_port_without_extra_game_flags(self):
        with socket.socket() as probe:
            probe.bind(("127.0.0.1", 0))
            port = probe.getsockname()[1]
        with subprocess.Popen([EXE, "--serve", str(port), "--no-open"],
                              stdout=subprocess.DEVNULL) as server:
            try:
                deadline = time.monotonic() + 10
                while time.monotonic() < deadline:
                    self.assertIsNone(server.poll(), "The requested server exited early.")
                    client = http.client.HTTPConnection("127.0.0.1", port, timeout=1)
                    try:
                        client.request("GET", "/status")
                        status = json.loads(client.getresponse().read())
                        self.assertTrue(status["ok"])
                        self.assertEqual(status["version"], (ROOT / "VERSION").read_text().strip())
                        return
                    except (ConnectionRefusedError, TimeoutError):
                        time.sleep(0.05)
                    finally:
                        client.close()
                self.fail(f"Game did not answer on the requested port {port}.")
            finally:
                if server.poll() is None:
                    server.terminate()

    def test_learning_snapshot_replays_with_the_original_simulator(self):
        with tempfile.TemporaryDirectory() as tmp:
            output = Path(tmp) / "fresh.csv"
            subprocess.run([sys.executable, ROOT / "learn/collect.py", "--exe", EXE, "--out", output],
                           check=True, timeout=30)
            expected = (ROOT / "learn/foraging.csv").read_text(encoding="utf-8")
            self.assertEqual(output.read_text(encoding="utf-8"), expected)

    def test_json_and_batch_agree_frame_by_frame(self):
        with AgentSimEnv(EXE, ROOT) as text, AgentSimBatchEnv(EXE, ROOT) as dense:
            settings = dict(seed=777, scenario="nutrient_diffusion", ticks=120, audit=True)
            ref = text.reset(**settings)
            f = dense.reset(**settings)
            rng = np.random.default_rng(10)
            while True:
                self.assertTrue(f.audit_ok)
                self.assertEqual(ref["tick"], f.tick)
                self.assertEqual(ref["world"], f.world)
                self.assertEqual(ref["terminated"], f.terminated)
                self.assertEqual(ref["truncated"], f.truncated)
                self.assertEqual(ref["birth_ids"], list(map(str, f.birth_ids)))
                for old, row in zip(ref["outcomes"], f.outcomes, strict=True):
                    self.assertEqual(old["id"], str(row["id"]))
                    for key in old.keys() - {"id"}:
                        self.assertEqual(old[key], row[key])
                if f.terminated or f.truncated:
                    self.assertEqual(ref["observations"], [])
                    break
                for old, row in zip(ref["observations"], f.observations, strict=True):
                    self.assertEqual(old["id"], str(row["id"]))
                    self.assertEqual(old["food_ids"], [str(i) if i else None for i in row["food_ids"]])
                    for key in old.keys() - {"id", "food_ids"}:
                        self.assertEqual(old[key], row[key].tolist())
                actions = rng.uniform([-1, -1, 0, 0], 1, size=(len(f.ids), 4))
                ref = text.step(dict(reversed(list(zip(map(str, f.ids), actions)))))
                f = dense.step(actions)

    def test_truncation_keeps_next_observation_and_reset_is_independent(self):
        with AgentSimBatchEnv(EXE) as env:
            def run(ticks):
                f = env.reset(42, ticks=ticks, nuclei=5)
                for _ in range(3):
                    f = env.step(np.ones((5, 4), dtype=np.float32))
                return f

            first = run(3)
            self.assertTrue(first.truncated)
            self.assertFalse(first.terminated)
            self.assertEqual(first.sensors.shape, (5, 24))
            self.assertEqual(first.sensors.dtype, np.float32)
            self.assertTrue(first.sensors.flags.c_contiguous)
            with self.assertRaises(RuntimeError):
                env.step(np.ones((5, 4)))
            second = run(10)
            self.assertFalse(second.truncated)
            np.testing.assert_array_equal(first.observations, second.observations)
            np.testing.assert_array_equal(first.outcomes, second.outcomes)
            self.assertEqual(first.world, second.world)
            self.assertTrue(env.reset(1, ticks=0).truncated)
            self.assertTrue(env.reset(1, nuclei=0).terminated)
            process = env.process
        self.assertIsNotNone(process.poll())

    def test_previous_actions_stay_aligned_across_births_and_deaths(self):
        births = deaths = 0
        with AgentSimBatchEnv(EXE) as env:
            f = env.reset(42, ticks=800, nuclei=32, cyano=256, audit=True)
            while not (f.terminated or f.truncated):
                ids = f.ids
                angle = (ids * 1.23456 + (f.tick // 80)) * 2.34
                actions = np.zeros((len(ids), 4))
                actions[:, 0], actions[:, 1] = np.cos(angle), np.sin(angle)
                visible = f.observations["food_ids"][:, 0] > 0
                actions[visible, :2] = f.sensors[visible, :2]
                close = f.observations["food_distances"][:, 0] <= 0.85 * f.observations["bite_radius"]
                actions[:, 2] = np.where(close & visible, 0, 0.65)
                f = env.step(actions)
                self.assertTrue(f.audit_ok)
                alive = f.outcomes["alive"]
                np.testing.assert_array_equal(f.outcomes["id"], ids)
                np.testing.assert_array_equal(f.ids[f.next_indices[alive]], ids[alive])
                self.assertTrue(np.all(f.next_indices[~alive] == -1))
                np.testing.assert_array_equal(f.birth_ids, np.setdiff1d(f.ids, ids))
                births += len(f.birth_ids)
                deaths += np.count_nonzero(~alive)
            self.assertGreater(births, 0)
            self.assertGreater(deaths, 0)

    def test_extinction_carries_last_outcomes(self):
        with AgentSimBatchEnv(EXE) as env:
            f = env.reset(42, nuclei=3, cyano=0, ticks=3000)
            while not (f.terminated or f.truncated):
                f = env.step(np.ones((len(f.ids), 4)))
            self.assertTrue(f.terminated)
            self.assertFalse(f.truncated)
            self.assertEqual(f.sensors.shape, (0, 24))
            self.assertGreater(len(f.outcomes), 0)
            self.assertFalse(f.outcomes["alive"].any())

    def test_invalid_actions_do_not_consume_a_step(self):
        with AgentSimBatchEnv(EXE) as env:
            env.reset(1, nuclei=1)
            for bad in ([], [[0, 1]], [[0, 0, -0.01, 0]], [[0, 0, 0, 1.1]],
                        [[1.1, 0, 0, 0]], [[np.nan, 0, 0, 0]], [[0, np.inf, 0, 0]],
                        np.array([[1j, 0, 0, 0]])):
                with self.assertRaises(ValueError):
                    env.step(bad)
            self.assertEqual(env.step([[0, 0, 0, 0]]).tick, 1)
        with AgentSimEnv(EXE) as env:
            env.reset(1, nuclei=1)
            with self.assertRaises(ValueError):
                env.step({"unknown": (0, 0, 0, 0)})
            self.assertEqual(env.step({})["tick"], 1)

    def test_server_rejects_bad_binary_batches(self):
        for data in (b"x", struct.pack("<I", 2), struct.pack("<I", 1),
                     struct.pack("<I4d", 1, 0, 0, 1.5, 0),
                     struct.pack("<I4d", 1, 0, np.nan, 0, 0)):
            result = subprocess.run([EXE, "--research-binary", "--nuclei", "1"], input=data,
                                    capture_output=True, timeout=10)
            self.assertEqual(result.returncode, 2)
            self.assertEqual(result.stdout[:4], b"ASB1")
            self.assertEqual(len(result.stdout), 88 + 272)

    @unittest.skipUnless(importlib.util.find_spec("torch"), "PyTorch is optional")
    def test_training_reloads_weights_and_replays_the_same_evaluation(self):
        with tempfile.TemporaryDirectory() as tmp:
            output = Path(tmp) / "nav.pt"
            cmd = [sys.executable, ROOT / "tools/train_torch.py", "--exe", EXE,
                   "--ticks", "80", "--epochs", "3", "--train-seeds", "42", "43",
                   "--eval-seeds", "400", "--output", output]
            subprocess.run(cmd, check=True, timeout=90)
            report = output.with_suffix(".json")
            before = json.loads(report.read_text(encoding="utf-8"))
            self.assertGreater(before["training"]["samples"], 0)
            mse = before["training"]["mse"]
            self.assertLess(mse[-1], mse[0])
            subprocess.run([*cmd, "--eval-only"], check=True, timeout=90)
            self.assertEqual(json.loads(report.read_text(encoding="utf-8")), before)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument("--exe", type=Path, default=EXE)
    options, rest = parser.parse_known_args()
    EXE = options.exe.resolve()
    unittest.main(argv=[sys.argv[0], *rest])
