"""臨時 Git 專案只裝入記錄呼叫的模擬執行器，不啟動 Folder。"""
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time
import unittest

import main


MOCK = r'''
def execute(day, files, cache):
    # 兩邊同時進入才放行。共用鎖會逾時，同一工作目錄重入則 mkdir 失敗。
    active = cache / "active"
    active.mkdir()
    try:
        if day == 0 and "PEER" in os.environ:
            (ROOT / "ready").touch()
            deadline = time.monotonic() + 15
            while not Path(os.environ["PEER"], "ready").exists():
                if time.monotonic() >= deadline:
                    raise TimeoutError("另一份工作目錄未能並行")
                time.sleep(.05)
        (ROOT / "cache-path").write_text(str(cache), encoding="utf-8")
        with (cache / "calls").open("a") as log:
            print(day, file=log)
        return True
    finally:
        active.rmdir()

# 監看只觀察一次真正的存檔，並在測完後自行結束。
original_run = run
original_snapshot = snapshot
def snapshot():
    result = original_snapshot()
    (ROOT / "watching").touch()
    if time.monotonic() > deadline:
        raise TimeoutError("沒有收到存檔")
    return result

def run(cache):
    ok = original_run(cache)
    if sys.argv[-1] == "watch":
        sys.exit(int(not ok))
    return ok
deadline = time.monotonic() + 20
'''


class Worktrees(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.a = self.root / "work a"
        self.a.mkdir()
        tests = self.a / "app/tests"
        tests.mkdir(parents=True)
        text = (main.TESTS / "main.py").read_text(encoding="utf-8")
        guard = 'if __name__ == "__main__":'
        (tests / "main.py").write_text(text.replace(guard, MOCK + "\n" + guard), encoding="utf-8")
        shutil.copyfile(main.TESTS / "RunTests.bat", tests / "RunTests.bat")
        for d in main.DAYS:
            folder = tests / f"{d}_tests"
            folder.mkdir()
            (folder / f"test_mock{d}.py").write_text(
                "import unittest\nclass Mock(unittest.TestCase):\n    def test_case(self): raise AssertionError\n")

    def git(self, *args):
        subprocess.run(["git", "-c", "user.name=Fixture", "-c", "user.email=test@example.invalid",
                        "-c", "commit.gpgSign=false", "-c", "core.hooksPath=NUL", *args],
                       cwd=self.a, capture_output=True, check=True)

    def launch(self, root, *args, **env):
        return subprocess.Popen(args, cwd=root, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                env=dict(os.environ, TEST_TIERS_NO_PAUSE="1", **env))

    def wait_for(self, path, proc):
        deadline = time.monotonic() + 15
        while not path.exists():
            if proc.poll() is not None:
                self.fail(proc.communicate()[0].decode("utf8", "replace"))
            self.assertLess(time.monotonic(), deadline, str(path))
            time.sleep(.05)

    def finish(self, proc):
        output = proc.communicate(timeout=35)[0]
        self.assertEqual(proc.returncode, 0, output.decode("utf8", "replace"))

    def test_parallel_and_queued(self):
        self.git("init", "-q")
        self.git("add", "app/tests")
        self.git("commit", "-qm", "fixture")
        b = self.root / "work b"
        self.git("worktree", "add", "-q", "--detach", str(b))
        cli = [sys.executable, "-B", "-X", "utf8", "app/tests/main.py", "once"]
        a1 = self.launch(self.a, *cli, PEER=str(b))
        self.wait_for(self.a / "ready", a1)
        a2 = self.launch(self.a, *cli)
        time.sleep(.5)
        self.assertIsNone(a2.poll())
        b1 = self.launch(b, *cli, PEER=str(self.a))
        for proc in (a1, b1, a2):
            self.finish(proc)
        ca, cb = [Path((p / "cache-path").read_text(encoding="utf-8")) for p in (self.a, b)]
        self.assertNotEqual(ca, cb)
        for cache, calls in [(ca, "01370"), (cb, "0137")]:
            self.assertEqual("".join((cache / "calls").read_text().split()), calls)
            self.assertEqual(set(json.loads((cache / "state.json").read_text())), {"1_tests", "3_tests", "7_tests"})
            self.assertTrue((cache / "history.log").stat().st_size)

    def test_batch_and_watch_share_times(self):
        self.git("init", "-q")
        batch = ["cmd.exe", "/d", "/c", r"app\tests\RunTests.bat"]
        self.finish(self.launch(self.a, *batch))
        cache = Path((self.a / "cache-path").read_text(encoding="utf-8"))
        state = cache / "state.json"
        before = state.read_bytes()
        proc = self.launch(self.a, sys.executable, "-B", "-X", "utf8", "app/tests/main.py", "watch")
        self.wait_for(self.a / "watching", proc)
        with (self.a / "app/tests/1_tests/test_mock1.py").open("a") as f:
            f.write("# saved\n")
        self.finish(proc)
        self.finish(self.launch(self.a, *batch))
        self.assertEqual("".join((cache / "calls").read_text().split()), "013700")
        self.assertEqual(state.read_bytes(), before)
