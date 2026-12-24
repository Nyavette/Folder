"""Folder 測試入口。Python 3.10+，Windows / MSVC / Windows PowerShell。"""
import argparse
import ast
from collections import Counter, defaultdict
from contextlib import contextmanager
import ctypes
import hashlib
import importlib.util
import json
import math
import multiprocessing
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
import uuid

sys.dont_write_bytecode = True
if os.name == "nt" and __name__ in ("__main__", "__mp_main__"):
    for stream in (sys.stdout, sys.stderr):
        stream.reconfigure(encoding="utf-8")
ROOT = Path(__file__).resolve().parents[2]
TESTS = ROOT / "app/tests"
EXE = ROOT / "bin/dev/fm.exe"
DAYS = (0, 1, 3, 7)
WATCH_PATHS = ("app/src", "app/tests", "app/assets", "app/scripts/build.bat")
POWERSHELL = ["powershell.exe", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass"]
FIXTURES = {"bench-dirs.local.txt", "bench-terms.local.txt", "bench-dirs.txt", "bench-terms.txt", "bench-results.tsv"}


def group_files(folder):
    for path in sorted(folder.rglob("*")):
        if path.resolve() != path or path.is_dir():
            raise ValueError(f"不支援的測試路徑 {path}")
        if path.name == ".gitkeep":
            continue
        if path.name in FIXTURES and (folder / "bench.ps1").is_file():
            continue
        if (path.suffix == ".inc" or path.name == "bench.ps1"
                or (path.match("test_*.py") and path.stem.isidentifier())):
            yield path
        else:
            raise ValueError(f"未分類的檔案 {path}")


def load_suite(path):
    # 不用一般 import，避免同名快取讓本次盤點看見舊版。
    spec = importlib.util.spec_from_file_location(path.stem, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return unittest.TestLoader().loadTestsFromModule(module)


def case_ids(suite):
    for test in suite:
        if isinstance(test, unittest.TestSuite):
            yield from case_ids(test)
        else:
            yield test.id()


def build_dev(cache, sources):
    # check/list 也要看本次原始碼編出的登記表。輸入與 exe 都相同時省略重編。
    digest = hashlib.sha256()
    for path in sorted([ROOT / "app/scripts/build.bat", *sources, ROOT / "app/assets/fm.ico",
                        ROOT / "app/assets/fm.rc", *(ROOT / "app/src").rglob("*")]):
        if path.is_file():
            digest.update(str(path.relative_to(ROOT)).encode() + b"\0" + hashlib.sha256(path.read_bytes()).digest())
    stamp = cache / "build.txt"

    def signature():
        return digest.hexdigest() + " " + hashlib.sha256(EXE.read_bytes()).hexdigest()

    if EXE.is_file() and stamp.is_file() and stamp.read_text() == signature():
        return
    subprocess.run(["cmd.exe", "/d", "/c", r"app\scripts\build.bat", "dev"], cwd=ROOT, check=True)
    stamp.write_text(signature())


def native_cases(paths, cache):
    build_dev(cache, paths)
    with tempfile.TemporaryDirectory(dir=cache) as tmp:
        report = Path(tmp, "cases.tsv")
        subprocess.run([EXE, "--demo", "--list-selftests", report], cwd=ROOT, check=True, timeout=30)
        actual = defaultdict(list)
        for line in report.read_text(encoding="utf-8").splitlines():
            file, name = line.split("\t", 1)
            path = (ROOT / file).resolve()
            if path not in paths:
                raise ValueError(f"原生案例位於分組外或未收集 {file} / {name}")
            actual[path].append(name)
    for path in paths:
        source = path.read_text(encoding="utf-8-sig")
        # 只比對真正的巨集呼叫，略過註解、原始字串和一般字串。
        labels = []
        for match in re.finditer(r'\bFJ_CASE\s*\(', mask_cpp(source)):
            literal = re.match(r'\s*"([^"\n]+)"', source[match.end():])
            if literal:
                labels.append(literal[1])
        if Counter(labels) != Counter(actual[path]):
            raise ValueError(f"{path} 的 FJ_CASE 與 --list-selftests 不符 {labels} / {actual[path]}")
    return actual


def bench_cases(script, cache):
    with tempfile.TemporaryDirectory(dir=cache) as tmp:
        report = Path(tmp, "bench.txt")
        subprocess.run([*POWERSHELL, "-File", script, "-List", "-Report", report], check=True, cwd=ROOT)
        return report.read_text(encoding="utf-8").splitlines()


def inventory(cache):
    check_layout(TESTS)
    groups = {day: {p: [] for p in group_files(TESTS / f"{day}_tests")} for day in DAYS}
    paths = [p for files in groups.values() for p in files if p.suffix == ".inc"]
    native = native_cases(paths, cache) if paths or (ROOT / "app/src/fm.cpp").exists() else {}
    seen = set()
    for files in groups.values():
        for path in files:
            if path.suffix == ".inc":
                names = native[path]
            elif path.suffix == ".py":
                names = list(case_ids(load_suite(path)))
            else:
                names = bench_cases(path, cache)
            for name in names:
                if name in seen or not name.strip():
                    raise ValueError(f"案例為空或重複 {path} / {name}")
                seen.add(name)
            files[path] = names
    return groups


def missing_cases(day, files):
    if not files:
        return f"{day}_tests 找不到預期的測試"
    empty = [str(path) for path, cases in files.items() if not cases]
    if empty:
        return f"{day}_tests 未收集到案例 " + "、".join(empty)


def verify(expected, passed, skipped=(), failed=()):
    expected = Counter(expected)
    actual = Counter(passed) + Counter(skipped) + Counter(failed)
    missing = expected - actual
    extra = actual - expected
    for label, names in (("未執行", missing), ("非預期或重複", extra), ("跳過", skipped), ("失敗", failed)):
        if names:
            print(label, list(names), flush=True)
    return bool(expected) and not (missing or extra or skipped or failed)


class Result(unittest.TextTestResult):
    def __init__(self, *args, **kwargs):
        super().__init__(*args, **kwargs)
        self.passed = []

    def addSuccess(self, test):
        self.passed.append(test.id())
        super().addSuccess(test)


def run_python(path, expected):
    suite = load_suite(path)
    if Counter(case_ids(suite)) != Counter(expected):
        raise ValueError(f"{path} 執行前後案例清單改變")
    result = unittest.TextTestRunner(resultclass=Result, verbosity=2).run(suite)
    skipped = [t.id() for t, _ in result.skipped]
    failed = [t.id() for t, _ in result.errors + result.failures + result.expectedFailures]
    failed.extend(t.id() for t in result.unexpectedSuccesses)
    return verify(expected, result.passed, skipped, failed) and result.testsRun == len(expected)


def verify_report(expected, report, code, native=False):
    lines = report.read_text(encoding="utf-8-sig").splitlines()
    summary = not native or (lines and lines.pop() == "ALL PASS")
    records = defaultdict(list)
    for line in lines:
        status, sep, name = line.partition("  ")
        if not sep or status not in ("PASS", "FAIL", "SKIP"):
            raise ValueError(f"無法辨識測試結果 {line}")
        records[status].append(name)
    ok = verify(expected, records["PASS"], records["SKIP"], records["FAIL"])
    print(f"{report.name}  {len(records['PASS'])}/{len(expected)} 通過", flush=True)
    return ok and code == 0 and bool(summary)


def run_native(day, expected, tmp):
    # Crawl 不會走進 .git，因此自測的真實檔案放在此工作目錄的 obj 下。
    with tempfile.TemporaryDirectory(dir=ROOT / "obj", prefix="fj-") as folder:
        env = dict(os.environ, FOLDER_FM_SELFTEST_GROUP=str(day), FOLDER_FM_DEMO_DIR=str(tmp / "native"))
        result = subprocess.run([EXE, "--demo", "--selftest", folder], env=env, cwd=ROOT)
        return verify_report(expected, Path(folder, "selftest.txt"), result.returncode, native=True)


def demo_window(name, process):
    user = ctypes.windll.user32
    user.FindWindowW.restype = ctypes.c_void_p
    hwnd = user.FindWindowW(name, None)
    owner = ctypes.c_ulong()
    if hwnd:
        user.GetWindowThreadProcessId(ctypes.c_void_p(hwnd), ctypes.byref(owner))
    if owner.value == process.pid and process.poll() is None:
        return ctypes.c_void_p(hwnd)
    return None


@contextmanager
def demo(*, cold=False):
    """量測使用私有視窗、索引和資料。只對這次建立且 PID 相符的 demo 送 WM_CLOSE。"""
    cache = Path(os.environ["TEST_WORK_DIR"])
    index = cache / "fm-index.bin"
    if not cold and not index.exists():
        with demo(cold=True):
            pass
    folder = Path(os.environ["TEST_RUN_DIR"], "demo-" + uuid.uuid4().hex)
    folder.mkdir()
    for name in ("fm-pins.txt", "fm-grid-drives.txt", "fm-sort.tsv"):
        source = Path(os.environ["LOCALAPPDATA"], "FolderDemo", name)
        if source.is_file():
            shutil.copyfile(source, folder / name)
    if not cold:
        shutil.copyfile(index, folder / index.name)
    env = dict(os.environ, FOLDER_FM_DEMO_DIR=str(folder))
    log = folder / "fm.log"
    name = "FolderFmDemo." + folder.name
    args = [EXE, "--demo"] if cold else [EXE, "--demo", "--resume"]
    proc = subprocess.Popen(args, env=env, cwd=ROOT)
    try:
        deadline = time.monotonic() + 120
        while time.monotonic() < deadline:
            if proc.poll() is not None:
                raise RuntimeError(f"demo 提早結束 {proc.returncode}")
            if demo_window(name, proc) and log.exists():
                lines = log.read_text(encoding="utf-8").splitlines()
                ready = "crawl\t" if cold else "index loaded\t"
                if any(s.startswith(ready) for s in lines) and any(s.startswith("nav\t") for s in lines):
                    break
                if not cold and any(s.startswith("crawl\t") for s in lines):
                    raise RuntimeError("demo 未能載入索引")
            time.sleep(0.1)
        else:
            raise TimeoutError("demo 未在 120 秒內完成索引和導覽")
        yield proc, env, lines
    finally:
        if hwnd := demo_window(name, proc):
            ctypes.windll.user32.PostMessageW(hwnd, 0x10, 0, 0)
        if proc.wait(timeout=30) != 0:
            raise RuntimeError(f"demo 結束失敗 {proc.returncode}")
    if cold:
        (folder / index.name).replace(index)


def run_bench(path, expected, tmp, cache):
    history = TESTS / "1_tests/bench-results.tsv"
    if history.exists() and not (cache / history.name).exists():
        shutil.copyfile(history, cache / history.name)
    with demo() as (proc, env, _):
        report = tmp / "bench.txt"
        result = subprocess.run([*POWERSHELL, "-File", path, "-Exe", EXE, "-DemoPid", str(proc.pid),
                                 "-Report", report], env=env, cwd=ROOT, encoding="utf-8", stdout=subprocess.PIPE)
        print(result.stdout, flush=True)
        return verify_report(expected, report, result.returncode)


def run_suite(day, files):
    tmp = Path(os.environ["TEST_RUN_DIR"])
    cache = Path(os.environ["TEST_WORK_DIR"])
    native = [case for path, cases in files.items() if path.suffix == ".inc" for case in cases]
    ok = True
    if native:
        ok &= run_native(day, native, tmp)
    for path, expected in files.items():
        if path.suffix == ".py":
            ok &= run_python(path, expected)
        elif path.suffix == ".ps1":
            ok &= run_bench(path, expected, tmp, cache)
    return ok


def private_dir():
    # Keep existing per-worktree state when upgrading the original Windows template.
    key = os.path.normcase(str(ROOT))
    try:
        result = subprocess.run(["git", "-C", str(ROOT), "rev-parse", "--absolute-git-dir"],
                                capture_output=True, encoding="utf-8",
                                env={k: v for k, v in os.environ.items() if not k.startswith("GIT_")})
    except FileNotFoundError:
        result = None
    if result and result.returncode == 0:
        base = Path(result.stdout.strip()).resolve() / "test-tiers"
    else:
        local = os.getenv("LOCALAPPDATA") or os.getenv("XDG_CACHE_HOME") or Path.home() / ".cache"
        base = Path(local) / "test-tiers" / "local"
    return base / hashlib.sha256(key.encode()).hexdigest()[:24]


@contextmanager
def lock(path, timeout=180):
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("a+b") as handle:
        deadline = time.monotonic() + timeout
        while True:
            try:
                if os.name == "nt":
                    import msvcrt
                    handle.seek(0)
                    msvcrt.locking(handle.fileno(), msvcrt.LK_NBLCK, 1)
                else:
                    import fcntl
                    fcntl.flock(handle, fcntl.LOCK_EX | fcntl.LOCK_NB)
                break
            except OSError:
                if time.monotonic() >= deadline:
                    raise TimeoutError(f"Busy: {path}")
                time.sleep(0.2)
        yield


def worker(day, files, tmp):
    os.chdir(ROOT)
    for key in list(os.environ):
        if key.startswith("GIT_"):
            del os.environ[key]
    os.environ.update(TMP=tmp, TEMP=tmp, TMPDIR=tmp, TEST_WORK_DIR=str(Path(tmp).parent),
                      TEST_RUN_DIR=tmp, TEST_GROUP=str(day), PYTHONDONTWRITEBYTECODE="1")
    tempfile.tempdir = tmp
    if run_suite(day, files):
        # exit(0) 或中途結束不可算通過。
        Path(tmp, "complete").touch()
    else:
        raise SystemExit(1)


def execute(day, files, cache):
    with tempfile.TemporaryDirectory(dir=cache) as tmp:
        child = multiprocessing.get_context("spawn").Process(target=worker, args=(day, files, tmp))
        child.start()
        child.join()
        return child.exitcode == 0 and Path(tmp, "complete").is_file()


def due(day, last, now):
    valid = type(last) in (int, float) and 0 <= last < math.inf
    return day == 0 or not valid or now - last >= day * 86400


SKIP_DIRS = {".git", ".hg", ".svn", ".venv", "__pycache__", "node_modules", "third_party", "vendor", "obj"}
CPP = {".c", ".cc", ".cpp", ".cxx", ".h", ".hpp", ".hxx", ".inl", ".inc", ".ixx", ".rc"}
CPP_TOKEN = re.compile(
    r'//(?:\\\n|[^\n])*|/\*.*?\*/|(?:u8|[LuU])?R"(?P<delim>[^\s()\\]{0,16})\(.*?\)(?P=delim)"'
    r'|"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\\n])*\'', re.S)
CPP_CASE = re.compile(
    r'\b(?:FJ_CASE|TEST(?:_F|_P|_CASE|_METHOD|_SUITE)?|TYPED_TEST(?:_P)?|SCENARIO|BENCHMARK|check)\s*\('
    r'|\b(?:bool|void|int|auto)\s+(?:[Tt]est_\w+|Test[A-Z]\w*|SelfTest[A-Z]\w*)\s*\([^;{}]*\)\s*\{')


def mask_cpp(source):
    # 保持所有偏移及換行，讓違規行號和原始碼一致。
    return CPP_TOKEN.sub(lambda m: re.sub(r"[^\n]", " ", m[0]), source)


def project_sources(root):
    for base, dirs, names in os.walk(root):
        dirs[:] = [d for d in dirs if d.lower() not in SKIP_DIRS]
        for name in names:
            path = Path(base, name)
            if path.suffix.lower() in CPP | {".py", ".pyw", ".ps1", ".psm1", ".bat", ".cmd"}:
                yield path


def powershell_lines(path):
    # 原生 AST 能分辨命令、區塊註解、範例字串和 here-string。
    script = r"""
    $tokens = $errors = $null
    $tree = [System.Management.Automation.Language.Parser]::ParseFile($env:FJ_SOURCE, [ref]$tokens, [ref]$errors)
    if ($errors) { throw $errors[0] }
    $tree.FindAll({param($n)
        ($n -is [System.Management.Automation.Language.CommandAst] -and
         $n.GetCommandName() -in 'Describe','Context','It','Invoke-Demo') -or
        ($n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -match '^test_')
    }, $true) | ForEach-Object { $_.Extent.StartLineNumber }
    """
    result = subprocess.run([*POWERSHELL, "-Command", script], env=dict(os.environ, FJ_SOURCE=str(path)),
                            stdout=subprocess.PIPE, check=True)
    return [int(i) for i in result.stdout.split()]


def check_locations(root, folder):
    groups = [folder / f"{day}_tests" for day in DAYS]
    errors = []
    for path in project_sources(root):
        if any(path.resolve().is_relative_to(group) for group in groups):
            continue
        text = path.read_text(encoding="utf-8-sig")
        suffix = path.suffix.lower()
        if suffix in CPP:
            clean = mask_cpp(text)
            lines = [clean.count("\n", 0, m.start()) + 1 for m in CPP_CASE.finditer(clean)
                     if not re.search(r'#\s*define\s+$', clean[clean.rfind("\n", 0, m.start())+1:m.start()])]
        elif suffix in (".py", ".pyw"):
            tree = ast.parse(text, filename=str(path))
            lines = [n.lineno for n in ast.walk(tree)
                     if isinstance(n, (ast.FunctionDef, ast.AsyncFunctionDef))
                     and n.name.startswith("test_")]
        elif suffix in (".ps1", ".psm1"):
            lines = powershell_lines(path)
        else:
            lines = [i for i, line in enumerate(text.splitlines(), 1)
                     if re.match(r"(?i)^\s*:test[_-]", line)]
        errors.extend(f"{path.relative_to(root).as_posix()}:{line}" for line in sorted(set(lines)))
    if errors:
        raise ValueError("測試只能放在 tests 下的四組，請移動 " + "、".join(sorted(errors)))


def check_layout(folder):
    folders = {f"{day}_tests" for day in DAYS}
    files = {"RunTests.bat", "main.py"}
    actual = {p.name: p for p in folder.iterdir()}
    required = folders | files
    errors = []
    for label, names in (("多出", actual.keys() - required), ("缺少", required - actual.keys())):
        if names:
            errors.append(label + " " + "、".join(sorted(names)))
    for name in sorted(required & actual.keys()):
        path = actual[name]
        correct = path.is_dir() if name in folders else path.is_file()
        if not correct or path.resolve() != path:
            errors.append(name + (" 必須是資料夾" if name in folders else " 必須是檔案"))
    if errors:
        raise ValueError("tests 頂層不符合規定，" + "，".join(errors))
    check_locations(ROOT if folder == ROOT / "app/tests" else folder.parent, folder)


def run(cache):
    def report(message):
        print(message, flush=True)
        with (cache / "history.log").open("a", encoding="utf-8") as log:
            print(time.strftime("%Y-%m-%d %H:%M:%S"), message, file=log)

    with lock(cache / "run.lock"):
        state = cache / "state.json"
        try:
            passed = json.loads(state.read_text(encoding="utf-8"))
            if not isinstance(passed, dict):
                passed = {}
        except (FileNotFoundError, ValueError):
            passed = {}
        success = True
        groups = inventory(cache)
        now = time.time()
        for day, files in groups.items():
            group = f"{day}_tests"
            if not due(day, passed.get(group), now):
                report(f"{group} 未到期，跳過")
                continue
            if problem := missing_cases(day, files):
                report(problem)
                success = False
                continue
            report(f"{group} 開始，共 {sum(map(len, files.values()))} 項")
            try:
                ok = execute(day, files, cache)
            except (OSError, RuntimeError) as error:
                report(f"{group} 無法啟動：{error}")
                ok = False
            if ok and day:
                passed[group] = time.time()
                temp = state.with_suffix(".tmp")
                temp.write_text(json.dumps(passed), encoding="utf-8")
                temp.replace(state)
            success &= ok
            report(f"{group} " + ("通過" if ok else "失敗，保留上次通過時間"))
        return success


def snapshot():
    files = {p.name: p.is_dir() for p in TESTS.iterdir()}
    for p in project_sources(ROOT):
        try:
            stat = p.stat()
            files[p] = (stat.st_mtime_ns, stat.st_size)
        except FileNotFoundError:
            pass
    for name in WATCH_PATHS:
        root = ROOT / name
        for path in root.rglob("*") if root.is_dir() else [root]:
            if path in files or "__pycache__" in path.parts or not path.is_file():
                continue
            try:
                stat = path.stat()
                files[path] = (stat.st_mtime_ns, stat.st_size)
            except FileNotFoundError:
                pass
    return files


def watch(cache):
    with lock(cache / "watch.lock", timeout=0):
        previous = snapshot()
        print("監看中，按 Ctrl+C 停止", flush=True)
        while True:
            time.sleep(1)
            current = snapshot()
            if current != previous:
                time.sleep(0.25)
                previous = snapshot()
                try:
                    run(cache)
                except (OSError, ValueError, SyntaxError, subprocess.SubprocessError) as error:
                    print(error, file=sys.stderr, flush=True)


def main():
    cli = argparse.ArgumentParser()
    cli.add_argument("action", nargs="?", choices=("check", "once", "list", "watch"), default="once")
    action = cli.parse_args().action
    cache = private_dir()
    if action == "once":
        return int(not run(cache))
    with lock(cache / "run.lock"):
        groups = inventory(cache)
    problems = [msg for day, files in groups.items() if (msg := missing_cases(day, files))]
    if problems:
        raise ValueError("\n".join(problems))
    if action == "watch":
        watch(cache)
        return 0
    for day, files in groups.items():
        print(f"{day}_tests 共 {sum(map(len, files.values()))} 項")
        if action == "list":
            for path, cases in files.items():
                for name in cases:
                    print(f"  {path.name}\t{name}")
    print("tests 頂層、測試位置和案例清單檢查通過。")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, ValueError, SyntaxError, subprocess.SubprocessError) as error:
        sys.exit(str(error))
