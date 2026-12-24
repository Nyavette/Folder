"""只操作暫存紀錄及模擬執行器，不改動本工作目錄的計時。"""
from contextlib import redirect_stdout
import io
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import main


class Schedule(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.cache = Path(tmp.name)
        self.state = self.cache / "state.json"
        self.groups = {d: {f"{d}.inc": ["a", "b"]} for d in main.DAYS}
        self.now = 1_900_000_000
        self.calls = []

    def simulate(self, expected, success=True):
        def fake(day, files, cache):
            self.assertEqual(cache, self.cache)
            self.calls.append(day)
            return True

        self.calls.clear()
        with patch.object(main, "inventory", return_value=self.groups), patch.object(main, "execute", fake), \
                patch.object(main.time, "time", return_value=self.now), redirect_stdout(io.StringIO()):
            self.assertEqual(main.run(self.cache), success)
        self.assertEqual(self.calls, expected)

    def test_first_and_immediate(self):
        self.simulate([0, 1, 3, 7])
        self.simulate([0])

    def boundary(self, day):
        seconds = 86400 * day
        records = {f"{d}_tests": self.now for d in main.DAYS if d}
        records[f"{day}_tests"] -= seconds - 1
        self.state.write_text(json.dumps(records))
        self.simulate([0])
        self.now += 1
        self.simulate([0, day])

    def test_24h(self):
        self.boundary(1)

    def test_72h(self):
        self.boundary(3)

    def test_168h(self):
        self.boundary(7)

    def test_clock_rollback_and_changes(self):
        self.simulate([0, 1, 3, 7])
        self.now -= 60
        self.groups[1] = {"changed.py": ["new"]}
        (self.cache / "failed.json").write_text('["new"]')
        self.simulate([0])

    def test_invalid_times(self):
        for last in [None, False, -1, "0", [], float("nan"), float("inf")]:
            self.assertTrue(main.due(1, last, self.now))

    def test_completion_time(self):
        with patch.object(main, "inventory", return_value=self.groups), patch.object(main, "execute", return_value=True), \
                patch.object(main.time, "time", side_effect=[10, 11, 13, 17]), redirect_stdout(io.StringIO()):
            self.assertTrue(main.run(self.cache))
        self.assertEqual(json.loads(self.state.read_text()), {"1_tests": 11, "3_tests": 13, "7_tests": 17})

    def test_empty_group(self):
        self.groups[1] = {}
        self.groups[3] = {"no_cases.py": []}
        self.simulate([0, 7], False)
        self.assertEqual(set(json.loads(self.state.read_text())), {"7_tests"})

    def test_interrupted(self):
        self.state.write_text('{"1_tests": 123}')
        with patch.object(main, "inventory", return_value=self.groups), patch.object(main, "execute", side_effect=KeyboardInterrupt), \
                self.assertRaises(KeyboardInterrupt), redirect_stdout(io.StringIO()):
            main.run(self.cache)
        self.assertEqual(json.loads(self.state.read_text()), {"1_tests": 123})

    def test_native_report(self):
        report = self.cache / "selftest.txt"
        with redirect_stdout(io.StringIO()):
            for data, code in [("PASS  a\nALL PASS", 0), ("PASS  a\nSKIP  b\nALL PASS", 0),
                               ("PASS  a\nFAIL  b\nALL PASS", 0), ("PASS  a\nPASS  b", 0),
                               ("PASS  a\nPASS  b\nALL PASS", 1), ("ALL PASS", 0)]:
                report.write_text(data)
                self.assertFalse(main.verify_report(["a", "b"], report, code, native=True))


class Layout(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.tests = self.root / "tests"
        self.tests.mkdir()
        for d in main.DAYS:
            (self.tests / f"{d}_tests").mkdir()
        for name in ("main.py", "RunTests.bat"):
            (self.tests / name).touch()

    def blocked(self, name):
        with self.assertRaisesRegex(ValueError, name):
            main.check_layout(self.tests)

    def test_extra_file(self):
        path = self.tests / ".hidden"
        path.touch()
        self.blocked("hidden")
        self.assertTrue(path.exists())

    def test_extra_empty_folder(self):
        (self.tests / "__pycache__").mkdir()
        self.blocked("__pycache__")

    def test_missing(self):
        (self.tests / "7_tests").rmdir()
        self.blocked("7_tests")

    def test_wrong_types(self):
        (self.tests / "0_tests").rmdir()
        (self.tests / "0_tests").touch()
        (self.tests / "RunTests.bat").unlink()
        (self.tests / "RunTests.bat").mkdir()
        self.blocked("0_tests.*RunTests.bat")

    def test_illegal_file_preserves_time(self):
        state = self.root / "state.json"
        state.write_text('{"1_tests": 123}')
        (self.tests / "extra").touch()
        with patch.object(main, "TESTS", self.tests), patch.object(main, "execute") as execute, \
                self.assertRaisesRegex(ValueError, "extra"):
            main.run(self.root)
        execute.assert_not_called()
        self.assertEqual(json.loads(state.read_text()), {"1_tests": 123})
