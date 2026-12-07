#!/usr/bin/env python3
import argparse
import json
import os
from pathlib import Path
import subprocess
import tempfile
import time


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--daemon", required=True)
    ap.add_argument("--output")
    args = ap.parse_args()
    root = Path(tempfile.mkdtemp(prefix="lifox-negative-"))
    base = os.environ.copy()
    checks = []

    def expect(name, extra, argv, returncode):
        env = base.copy()
        env.update(extra)
        p = subprocess.run([args.daemon] + argv, env=env, text=True,
                           capture_output=True, timeout=5)
        if p.returncode != returncode:
            raise RuntimeError(f"{name}: rc={p.returncode}: {p.stdout}{p.stderr}")
        checks.append({"name": name, "returncode": p.returncode,
                       "stderr": p.stderr.strip()})

    for value in ("-1", "1001", "junk", "1x"):
        expect(f"invalid respawn {value}", {"LIFOX_RESPAWN_MS": value}, ["--check"], 2)
    expect("socket outside run directory", {"LIFOX_BUS_SOCKET": "/tmp/lifox-outside"},
           ["--check"], 2)
    expect("overlong run path", {"LIFOX_RUN_DIR": "x" * 5000}, ["--check"], 2)
    expect("missing bus executable", {"LIFOX_DBUS_DAEMON": "/no/such/dbus-daemon"},
           ["--bus-only", "--check"], 1)
    env_display = base.copy()
    env_display.pop("DISPLAY", None)
    p = subprocess.run([args.daemon], env=env_display, text=True, capture_output=True, timeout=5)
    if p.returncode != 2 or "DISPLAY is required" not in p.stderr:
        raise RuntimeError(f"missing DISPLAY: rc={p.returncode}: {p.stdout}{p.stderr}")
    checks.append({"name": "missing DISPLAY", "returncode": p.returncode})

    env = base.copy()
    env.update(LIFOX_DBUS_DAEMON="/bin/false", LIFOX_RESPAWN_MS="50",
               LIFOX_RUN_DIR=str(root / "backoff"))
    with (root / "console.log").open("w") as console:
        proc = subprocess.Popen([args.daemon, "--bus-only"], env=env,
                                stdout=console, stderr=subprocess.STDOUT,
                                start_new_session=True)
        time.sleep(0.36)
        proc.terminate()
        proc.wait(timeout=3)
    starts = (root / "backoff/supervisor.log").read_text().count("START bus ")
    if not 2 <= starts <= 5:
        raise RuntimeError(f"restart backoff failed: {starts} starts in 360ms")
    checks.append({"name": "bounded exponential backoff", "starts_in_360ms": starts})
    result = {"status": "PASS", "checks": checks}
    text = json.dumps(result, indent=2) + "\n"
    if args.output:
        Path(args.output).write_text(text)
    print(text, end="")


if __name__ == "__main__":
    main()
