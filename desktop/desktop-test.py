#!/usr/bin/env python3
"""Functional test for lifox-desktopd. No test-specific code in the daemon."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import signal
import subprocess
import tempfile
import time

COMPONENTS = ("xfsettingsd", "xfwm4", "xfce4-panel", "xfdesktop")


def alive(pid):
    try:
        state = Path(f"/proc/{pid}/stat").read_text().rsplit(") ", 1)[1][0]
        return state != "Z"
    except (FileNotFoundError, IndexError):
        return False


def run(cmd, env=None, timeout=8, check=True):
    p = subprocess.run(cmd, env=env, text=True, capture_output=True, timeout=timeout)
    if check and p.returncode:
        raise RuntimeError(f"{cmd[0]} rc={p.returncode}: {p.stdout}{p.stderr}")
    return p


def read_state(path):
    result = {}
    for line in path.read_text().splitlines():
        f = line.split()
        if f and f[0] == "SUPERVISOR":
            result["supervisor"] = int(f[1])
        elif len(f) >= 5 and f[0] == "COMPONENT":
            result[f[1]] = {"pid": int(f[2]), "generation": int(f[3]), "state": f[4]}
    return result


def wait_state(path, predicate, timeout):
    deadline = time.monotonic() + timeout
    last = None
    while time.monotonic() < deadline:
        try:
            last = read_state(path)
            if predicate(last):
                return last
        except (FileNotFoundError, ValueError):
            pass
        time.sleep(0.02)
    raise RuntimeError(f"state deadline ({timeout}s): {last}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--daemon", required=True)
    ap.add_argument("--display", default=":101")
    ap.add_argument("--output", default="/tmp/lifox-desktop-test")
    args = ap.parse_args()
    Path(args.output).mkdir(parents=True, exist_ok=True)
    root = Path(tempfile.mkdtemp(prefix="run-", dir=args.output))
    run_dir = root / "session"
    status_path = run_dir / "status"
    env = os.environ.copy()
    env.update(DISPLAY=args.display, NO_AT_BRIDGE="1", LIFOX_RUN_DIR=str(run_dir),
               XDG_CONFIG_HOME=str(root / "config"), XDG_CACHE_HOME=str(root / "cache"))
    bus_address = f"unix:path={run_dir / 'bus'}"
    bus_env = env.copy()
    bus_env["DBUS_SESSION_BUS_ADDRESS"] = bus_address
    xvfb = daemon = None
    child_pids = set()
    summary = {"status": "FAIL", "display": args.display, "run_dir": str(run_dir),
               "recoveries": {}, "checks": []}
    xvfb_log = (root / "xvfb.log").open("w")
    daemon_log = (root / "console.log").open("w")

    def cleanup_processes():
        nonlocal daemon, xvfb
        if daemon and daemon.poll() is None:
            daemon.terminate()
            try:
                daemon.wait(timeout=3)
            except subprocess.TimeoutExpired:
                daemon.kill()
                daemon.wait()
        for pid in child_pids:
            if alive(pid):
                try:
                    os.kill(pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
        if xvfb and xvfb.poll() is None:
            xvfb.terminate()
            try:
                xvfb.wait(timeout=3)
            except subprocess.TimeoutExpired:
                xvfb.kill()
                xvfb.wait()
        # dbus-daemon activation creates independent children; only clean those
        # carrying this test's unique bus address.
        for entry in Path("/proc").iterdir():
            if not entry.name.isdigit():
                continue
            pid = int(entry.name)
            try:
                data = (entry / "environ").read_bytes().split(b"\0")
                if bus_address.encode() in data and pid != os.getpid():
                    os.kill(pid, signal.SIGTERM)
            except (FileNotFoundError, PermissionError, ProcessLookupError):
                pass
        xvfb_log.close()
        daemon_log.close()

    try:
        Path(args.output).mkdir(parents=True, exist_ok=True)
        xvfb = subprocess.Popen(["Xvfb", args.display, "-screen", "0", "1280x720x24",
                                 "-nolisten", "tcp"], stdout=xvfb_log,
                                stderr=subprocess.STDOUT, start_new_session=True)
        deadline = time.monotonic() + 5
        while True:
            if run(["xdpyinfo", "-display", args.display], env=env, check=False).returncode == 0:
                break
            if time.monotonic() >= deadline:
                raise RuntimeError("Xvfb did not become ready")
            time.sleep(0.05)
        summary["checks"].append("Xvfb accepts X11 connections")
        xfconf_file = Path(env["XDG_CONFIG_HOME"]) / "xfce4/xfconf/xfce-perchannel-xml/lifox-desktop-test.xml"
        xfconf_file.parent.mkdir(parents=True, exist_ok=True)
        xfconf_file.write_text('<?xml version="1.0" encoding="UTF-8"?>\n'
                               '<channel name="lifox-desktop-test" version="1.0">\n'
                               '  <property name="state" type="string" value="before"/>\n'
                               '</channel>\n')

        daemon = subprocess.Popen([args.daemon], env=env,
                                  stdout=daemon_log, stderr=subprocess.STDOUT,
                                  start_new_session=True)
        state = wait_state(status_path, lambda s: s.get("supervisor") == daemon.pid and
                           all(s.get(n, {}).get("state") == "running" and
                               alive(s[n]["pid"]) for n in ("bus",) + COMPONENTS), 5)
        child_pids = {s["pid"] for n, s in state.items() if n != "supervisor"}
        summary["initial_state"] = state
        summary["checks"].append("one supervisor directly owns bus and four XFCE children")

        listing = run(["dbus-send", "--session", "--print-reply",
                       "--dest=org.freedesktop.DBus", "/", "org.freedesktop.DBus.ListNames"],
                      env=bus_env).stdout
        if "org.freedesktop.DBus" not in listing:
            raise RuntimeError("fixed D-Bus socket did not answer ListNames")
        value = run(["xfconf-query", "-c", "lifox-desktop-test", "-p", "/state"],
                    env=bus_env).stdout.strip()
        if value != "before":
            raise RuntimeError(f"pre-existing xfconf value not loaded: {value}")
        summary["checks"].append("fixed socket handles D-Bus session registration and persistent xfconf reads")

        for name in COMPONENTS:
            before = read_state(status_path)[name]
            old = before["pid"]
            started = time.monotonic()
            os.kill(old, signal.SIGKILL)
            after = wait_state(status_path, lambda s, n=name, o=old, g=before["generation"]:
                               n in s and s[n]["pid"] != o and s[n]["generation"] > g and
                               s[n]["state"] == "running" and alive(s[n]["pid"]), 1.0)
            elapsed = time.monotonic() - started
            child_pids.add(old)
            child_pids.add(after[name]["pid"])
            summary["recoveries"][name] = {"old_pid": old, "new_pid": after[name]["pid"],
                                           "generation": after[name]["generation"],
                                           "seconds": elapsed}
            value = run(["xfconf-query", "-c", "lifox-desktop-test", "-p", "/state"],
                        env=bus_env).stdout.strip()
            if value != "before":
                raise RuntimeError(f"xfconf failed after {name} recovery: {value}")
        summary["checks"].append("kill -9 recovery under one second for every XFCE component")

        before = read_state(status_path)
        socket_inode = (run_dir / "bus").stat().st_ino
        started = time.monotonic()
        os.kill(before["bus"]["pid"], signal.SIGKILL)
        after = wait_state(status_path, lambda s: s.get("bus", {}).get("generation", 0) >
                           before["bus"]["generation"] and
                           all(s.get(n, {}).get("generation", 0) > before[n]["generation"] and
                               s[n]["state"] == "running" and alive(s[n]["pid"])
                               for n in COMPONENTS), 2.0)
        summary["recoveries"]["bus"] = {"seconds": time.monotonic() - started,
                                       "socket_inode_unchanged":
                                       (run_dir / "bus").stat().st_ino == socket_inode}
        if not summary["recoveries"]["bus"]["socket_inode_unchanged"]:
            raise RuntimeError("fixed socket inode changed")
        recovery_log = (run_dir / "supervisor.log").read_text()
        bus_start = recovery_log.find(f"START bus pid={after['bus']['pid']} ")
        if bus_start < 0:
            raise RuntimeError("missing restarted bus record")
        for name in COMPONENTS:
            child_start = recovery_log.find(f"START {name} pid={after[name]['pid']} ")
            if child_start < bus_start:
                raise RuntimeError(f"{name} restarted before bus")
        summary["checks"].append("coordinated restart starts bus before dependent components")
        child_pids.update(s["pid"] for n, s in before.items() if n != "supervisor")
        child_pids.update(s["pid"] for n, s in after.items() if n != "supervisor")
        run(["dbus-send", "--session", "--print-reply", "--dest=org.freedesktop.DBus",
             "/", "org.freedesktop.DBus.ListNames"], env=bus_env)
        deadline = time.monotonic() + 2
        while True:
            value_result = run(["xfconf-query", "-c", "lifox-desktop-test", "-p", "/state"],
                               env=bus_env, check=False)
            if value_result.returncode == 0 and value_result.stdout.strip() == "before":
                break
            if time.monotonic() >= deadline:
                raise RuntimeError(f"xfconf state unavailable after bus recovery: "
                                   f"{value_result.stdout}{value_result.stderr}")
            time.sleep(0.03)
        summary["checks"].append("bus death rebuilds all components on same socket; existing data reopens")

        second = run([args.daemon], env=env, check=False, timeout=5)
        summary["single_instance"] = {"returncode": second.returncode,
                                      "stdout": second.stdout, "stderr": second.stderr}
        if second.returncode == 0:
            raise RuntimeError("single-instance lock failed")
        summary["checks"].append("second supervisor instance is rejected")

        ready_started = time.monotonic()
        deadline = time.monotonic() + 5
        while True:
            tree = run(["xwininfo", "-root", "-tree"], env=env).stdout
            if all(token in tree for token in ("Xfwm4", "xfce4-panel", "xfdesktop", "xfsettingsd")):
                break
            if time.monotonic() >= deadline:
                (root / "xwininfo.txt").write_text(tree)
                raise RuntimeError("X11 components did not become ready after bus recovery")
            time.sleep(0.05)
        summary["x11_ready_after_bus_seconds"] = time.monotonic() - ready_started
        (root / "xwininfo.txt").write_text(tree)
        summary["checks"].append("real X11 window tree contains all four components")
        settled = read_state(status_path)
        time.sleep(0.25)
        final = read_state(status_path)
        if daemon.poll() is not None or any(final[n]["pid"] != settled[n]["pid"] or
                                            not alive(final[n]["pid"])
                                            for n in ("bus",) + COMPONENTS):
            raise RuntimeError("component churn after recovery")
        summary["checks"].append("supervisor and all components remain stable after recovery")
        (root / "processes.txt").write_text(run(["ps", "-eo", "pid,ppid,pgid,stat,args"]).stdout)
        (root / "supervisor.log").write_bytes((run_dir / "supervisor.log").read_bytes())
        (root / "status.txt").write_bytes(status_path.read_bytes())
        summary["final_state"] = read_state(status_path)
        summary["status"] = "PASS"
    except Exception as exc:
        summary["error"] = f"{type(exc).__name__}: {exc}"
        raise
    finally:
        cleanup_processes()
        summary["daemon_sha256"] = hashlib.sha256(Path(args.daemon).read_bytes()).hexdigest()
        summary["versions"] = run(["dpkg-query", "-W", "-f=${Package}=${Version}\\n",
                                   "dbus-daemon", "xfwm4", "xfce4-panel", "xfdesktop4",
                                   "xfce4-settings", "xvfb"], check=False).stdout.splitlines()
        (root / "summary.json").write_text(json.dumps(summary, indent=2) + "\n")
        print(json.dumps(summary, indent=2))


if __name__ == "__main__":
    main()
