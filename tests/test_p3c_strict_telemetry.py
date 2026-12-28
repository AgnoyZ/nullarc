import json
import os
import pathlib
import subprocess
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
SRC = ROOT / "src" / "nmplugin" / "nvmtl_native_telemetry.c"
TEST = ROOT / "tests" / "test_p3c_strict_telemetry.c"

def run_build(flags, name):
    with tempfile.TemporaryDirectory(prefix="p3c-") as td:
        exe = pathlib.Path(td) / name
        cmd = ["clang", "-std=c11", "-I", str(ROOT / "src" / "nmplugin"), "-pthread", *flags, str(TEST), str(SRC), "-o", str(exe)]
        result = subprocess.run(cmd, cwd=ROOT, text=True, capture_output=True)
        assert result.returncode == 0, result.stderr
        assert "warning:" not in result.stderr.lower(), result.stderr
        env = os.environ.copy()
        if "sanitize" in name:
            env["ASAN_OPTIONS"] = "detect_leaks=0"
        result = subprocess.run([str(exe)], cwd=ROOT, text=True, capture_output=True, env=env)
        assert result.returncode == 0, result.stderr
        lines = [line for line in result.stdout.splitlines() if line.startswith("{")]
        assert lines
        payload = json.loads(lines[0])
        assert payload["silent_fallback_violations"] == 1
        assert payload["first_error"]["stage"] == "decode"
        assert payload["total_refusals"] == 1
        assert "P3C_STRICT_TELEMETRY_OK" in result.stdout

def main():
    run_build(["-O2", "-Wall", "-Wextra", "-Werror"], "normal")
    run_build(["-O1", "-g", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined", "-fno-sanitize-recover=all"], "sanitize")
    print("P3C Python harness: 0 failures, 0 skips")

if __name__ == "__main__":
    main()
