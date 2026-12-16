"""Exercise the learning tools without reading or changing the learner's answers."""

import contextlib
import csv
import importlib.util
import io
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "learn"))

import coach
from checks import Feedback, check_python, check_torch
from collect import FIELDS, TEST_SEEDS, TRAIN_SEEDS, WINDOW
from scenes import get_scene


def run(*args):
    output = io.StringIO()
    with contextlib.redirect_stdout(output):
        code = coach.main(list(args))
    return code, output.getvalue()


class LessonTests(unittest.TestCase):
    def setUp(self):
        # Exercise the same loader as an editor run, with disposable student files.
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.first = Path(tmp.name) / "01_rate.py"
        self.second = Path(tmp.name) / "02_select.py"
        self.first.write_text('"""01  频率"""\ndef rate(results):\n    return None\n', encoding="utf-8")
        self.second.write_text("def select(groups, results, wanted):\n    pass\n", encoding="utf-8")
        replace = patch.object(coach, "STEPS", [self.first, self.second])
        replace.start()
        self.addCleanup(replace.stop)

    def test_hints_are_optional_and_never_edit_the_file(self):
        original = self.first.read_bytes()
        for hints in range(3):
            code, text = run(*(["--hint"] * hints))
            self.assertEqual(code, 0)
            self.assertIn(self.first.name, text)
            for i, hint in enumerate(coach.HINTS[0]):
                self.assertEqual(hint in text, i < hints)
        self.assertEqual(self.first.read_bytes(), original)

    def test_jump_to_an_unfinished_later_task(self):
        code, text = run("2", "--hint")
        self.assertEqual(code, 0)
        self.assertIn("02_select.py", text)
        self.assertIn(coach.HINTS[1][0], text)
        self.assertNotIn(coach.HINTS[0][0], text)

    def test_bad_result_and_syntax_give_actionable_feedback(self):
        self.first.write_text("def rate(results):\n    return 9\n", encoding="utf-8")
        code, text = run()
        self.assertEqual(code, 1)
        self.assertIn("0.75", text)
        self.assertIn("9", text)
        self.first.write_text('"""unfinished', encoding="utf-8")
        code, text = run()
        self.assertEqual(code, 1)
        self.assertIn(self.first.name, text)
        self.assertIn("第 1 行", text)
        self.assertEqual(run("--list")[0], 0)

    def test_progress_is_recomputed_and_passed_function_receives_real_data(self):
        self.first.write_text("from statistics import mean as rate\n", encoding="utf-8")
        code, text = run("--scene", "eco")
        self.assertEqual(code, 0)
        self.assertIn("388 条训练记录", text)
        self.assertIn(self.second.name, text)
        self.first.write_text("def rate(results):\n    return None\n", encoding="utf-8")
        self.assertIn(self.first.name, run()[1])

    def test_python_checks_reject_constant_or_wrong_sign_predictions(self):
        for number in (1, 3, 4, 5, 6, 7):
            with self.subTest(number=number), self.assertRaises(Feedback):
                check_python(number, lambda *args: 0)
        with self.assertRaises(Feedback):
            check_python(8, lambda w, b, *args: (w, b))

    @unittest.skipUnless(importlib.util.find_spec("torch"), "PyTorch is optional")
    def test_neural_checks_reject_detached_or_linear_only_models(self):
        import torch
        from torch import nn

        with self.assertRaises(Feedback):
            check_torch(9, lambda *args: torch.zeros(3))
        with self.assertRaises(Feedback):
            check_torch(10, lambda *args: 0.25)
        with self.assertRaises(Feedback):
            check_torch(11, lambda size: nn.Sequential(nn.Linear(size, 8), nn.Linear(8, 1), nn.Sigmoid()))


class SceneTests(unittest.TestCase):
    def test_intro_can_be_played_from_another_folder_without_packages(self):
        result = subprocess.run([sys.executable, "-S", "-X", "utf8", ROOT / "learn", "--play"],
                                input="2\nnot-a-number\n" + "0.5\n" * 5,
                                cwd=ROOT / "tests", timeout=10, capture_output=True, encoding="utf-8")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout.count("请输入小数"), 2)
        self.assertEqual(result.stdout.count("这次的平方误差 0.250"), 5)
        self.assertIn("平均平方误差是 0.250", result.stdout)

    def test_changing_validation_seed_preserves_training_worlds(self):
        a, b = get_scene("bags"), get_scene("bags", 91)
        self.assertEqual(a, get_scene("bags"))
        self.assertEqual(a.train, b.train)
        self.assertNotEqual(a.test, b.test)
        for name, seed in (("bags", 42), ("eco", 11)):
            with self.assertRaises(ValueError):
                get_scene(name, seed)

    def test_switch_question_is_balanced_in_each_group(self):
        scene = get_scene("switches")
        for rows in (scene.train, scene.test):
            for group in (0, 1):
                results = [y for x, y in rows if x[0] == group]
                self.assertEqual(results.count(0), results.count(1))
            self.assertEqual(len(set(rows)), 4)

    def test_snapshot_uses_disjoint_worlds_and_unique_observations(self):
        scene = get_scene("eco")
        self.assertEqual((len(scene.train), len(scene.test)), (388, 256))
        self.assertTrue(set(TRAIN_SEEDS).isdisjoint(TEST_SEEDS))
        with (ROOT / "learn/foraging.csv").open(encoding="utf-8") as file:
            records = csv.DictReader(file)
            self.assertEqual(tuple(records.fieldnames), FIELDS)
            rows = list(records)
        self.assertEqual({int(r["seed"]) for r in rows}, set(TRAIN_SEEDS + TEST_SEEDS))
        self.assertEqual(len({(r["seed"], r["tick"], r["id"]) for r in rows}), 644)
        for r in rows:
            self.assertEqual(int(r["tick"]) % WINDOW, 0)
            self.assertLessEqual(int(r["near"]), int(r["visible"]))


if __name__ == "__main__":
    unittest.main()
