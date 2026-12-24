"""只操作暫存紀錄及模擬執行器，不改動本工作目錄的計時。"""
from contextlib import redirect_stdout
import io
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import main


class Retry(unittest.TestCase):
    def retry(self, *bad):
        calls = []
        groups = {d: {f"{d}.inc": ["a", "b"]} for d in main.DAYS}

        def fake(day, files, cache):
            calls.append(day)
            if day == 1 and bad:
                return main.verify(next(iter(files.values())), *bad)
            return True

        with tempfile.TemporaryDirectory() as tmp, patch.object(main, "inventory", return_value=groups), \
                patch.object(main, "execute", fake), redirect_stdout(io.StringIO()):
            cache = Path(tmp)
            state = cache / "state.json"
            state.write_text('{"1_tests": 123}')
            self.assertFalse(main.run(cache))
            self.assertEqual(json.loads(state.read_text())["1_tests"], 123)
            self.assertEqual(calls, [0, 1, 3, 7])
            bad = None
            calls.clear()
            self.assertTrue(main.run(cache))
            self.assertEqual(calls, [0, 1])
            calls.clear()
            self.assertTrue(main.run(cache))
            self.assertEqual(calls, [0])

    def test_failure(self):
        self.retry(["a"], [], ["b"])

    def test_skip(self):
        self.retry(["a"], ["b"])

    def test_partial(self):
        self.retry(["a"])

    def test_zero_results(self):
        self.retry([])

    def test_duplicate(self):
        self.retry(["a", "a"])


class SourceLocations(unittest.TestCase):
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

    def test_cpp_locations(self):
        path = self.root / "example.cpp"
        path.write_text('void f() {\n FJ_CASE("bad", {return true;});\n}\nTEST(Foo,Bar) {}\n')
        self.blocked("example.cpp:2.*example.cpp:4")
        (self.tests / "0_tests/cases.inc").write_text(path.read_text())
        path.write_text(r'''#include "tests/0_tests/cases.inc"
// TEST(Foo,Bar) {}
/* FJ_CASE("comment", {}); */
auto s = LR"tag(FJ_CASE("raw", {});)tag";
auto t = "check(\"text\", ok);";
''')
        main.check_layout(self.tests)

    def test_python_locations(self):
        path = self.root / "example.py"
        path.write_text("def test_bad(): pass\n")
        self.blocked("example.py:1")
        path.write_text("s = 'def test_bad(): pass'\n# def test_bad(): pass\n")
        main.check_layout(self.tests)

    def test_powershell_locations(self):
        path = self.root / "example.ps1"
        path.write_text("Describe 'bad' { It 'here' { } }")
        self.blocked("example.ps1:1")
        path.write_text("# It 'comment' {}\n<#\nDescribe 'comment' {}\n#>\n@'\nIt 'string' {}\n'@\n")
        main.check_layout(self.tests)
