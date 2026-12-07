#!/usr/bin/env python3
"""LightDM + Xvfb greeter recovery test; no authentication bypass."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import signal
import subprocess
import tempfile
import time


def alive(pid):
    try:
        return Path(f"/proc/{pid}/stat").read_text().rsplit(") ", 1)[1][0] != "Z"
    except (FileNotFoundError, IndexError):
        return False


def run(cmd, env=None, check=True, timeout=8):
    p = subprocess.run(cmd, env=env, text=True, capture_output=True, timeout=timeout)
    if check and p.returncode:
        raise RuntimeError(f"{cmd[0]} rc={p.returncode}: {p.stdout}{p.stderr}")
    return p


def state(path):
    result = {}
    for line in path.read_text().splitlines():
        f = line.split()
        if len(f) >= 5 and f[0] == "COMPONENT":
            result[f[1]] = {"pid": int(f[2]), "generation": int(f[3]), "state": f[4]}
    return result


def descendants(root):
    parents = {}
    for entry in Path("/proc").iterdir():
        if not entry.name.isdigit():
            continue
        try:
            stat = (entry / "stat").read_text().rsplit(") ", 1)[1].split()
            parents[int(entry.name)] = int(stat[1])
        except (FileNotFoundError, IndexError, ValueError):
            pass
    found = {root}
    changed = True
    while changed:
        changed = False
        for pid, ppid in parents.items():
            if ppid in found and pid not in found:
                found.add(pid)
                changed = True
    return found


def wait_for(predicate, timeout, description):
    deadline = time.monotonic() + timeout
    last = None
    while time.monotonic() < deadline:
        try:
            last = predicate()
            if last:
                return last
        except (FileNotFoundError, ValueError):
            pass
        time.sleep(0.03)
    raise RuntimeError(f"timeout: {description}; last={last}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--daemon", required=True)
    ap.add_argument("--adapter", required=True)
    ap.add_argument("--display-number", type=int, default=110)
    ap.add_argument("--output", default="/tmp/lifox-lightdm-test")
    args = ap.parse_args()
    Path(args.output).mkdir(parents=True, exist_ok=True)
    root = Path(tempfile.mkdtemp(prefix="run-", dir=args.output))
    run_dir = root / "session"
    display = f":{args.display_number}"
    status_path = run_dir / "status"
    config = root / "lightdm.conf"
    config.write_text(f"[LightDM]\nminimum-display-number={args.display_number}\n\n"
                      f"[Seat:*]\nxserver-command={args.adapter} -screen 0 1280x720x24 -nolisten tcp\n"
                      "greeter-session=lightdm-gtk-greeter\nuser-session=xfce\n")
    env = os.environ.copy()
    env.update(LIFOX_RUN_DIR=str(run_dir), LIFOX_LIGHTDM_CONFIG=str(config),
               DBUS_SYSTEM_BUS_ADDRESS=f"unix:path={run_dir / 'bus'}")
    bus_env = env.copy()
    bus_env["DBUS_SESSION_BUS_ADDRESS"] = f"unix:path={run_dir / 'bus'}"
    xenv = env.copy()
    xenv.update(DISPLAY=display, XAUTHORITY=str(run_dir / "lightdm-run/root" / display))
    daemon = None
    managed = set()
    summary = {"status": "FAIL", "checks": [], "display": display, "run_dir": str(run_dir)}
    console = (root / "console.log").open("w")

    def cleanup():
        if daemon and daemon.poll() is None:
            daemon.terminate()
            try:
                daemon.wait(timeout=3)
            except subprocess.TimeoutExpired:
                daemon.kill()
                daemon.wait()
        for pid in managed:
            if alive(pid):
                try:
                    os.kill(pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
        console.close()

    def greeter_tree():
        p = run(["xwininfo", "-root", "-tree"], env=xenv, check=False)
        return p.stdout if p.returncode == 0 and "lightdm-gtk-greeter" in p.stdout else None

    def ready_state(previous=None):
        def check():
            s = state(status_path)
            for name in ("bus", "lightdm"):
                if s.get(name, {}).get("state") != "running" or not alive(s[name]["pid"]):
                    return None
                if previous and name in previous and s[name]["generation"] <= previous[name]["generation"]:
                    return None
            return s
        return wait_for(check, 3, "running state")

    try:
        daemon = subprocess.Popen([args.daemon, "--with-lightdm"], env=env,
                                  stdout=console, stderr=subprocess.STDOUT,
                                  start_new_session=True)
        initial = ready_state()
        tree = wait_for(greeter_tree, 5, "initial real greeter window")
        (root / "initial-xwininfo.txt").write_text(tree)
        managed |= descendants(initial["lightdm"]["pid"])
        run(["dbus-send", "--session", "--print-reply", "--dest=org.freedesktop.DBus",
             "/", "org.freedesktop.DBus.ListNames"], env=bus_env)
        summary["initial_state"] = initial
        summary["checks"].append("LightDM starts Xvfb and authenticated GTK greeter on fixed session bus")

        old_lightdm = initial["lightdm"]
        old_descendants = descendants(old_lightdm["pid"])
        started = time.monotonic()
        os.kill(old_lightdm["pid"], signal.SIGKILL)
        current = ready_state({"lightdm": initial["lightdm"]})
        tree = wait_for(greeter_tree, 5, "greeter after LightDM kill")
        managed |= descendants(current["lightdm"]["pid"])
        if any(alive(pid) for pid in old_descendants):
            raise RuntimeError("old LightDM descendants survived recovery")
        (root / "recovered-xwininfo.txt").write_text(tree)
        summary["lightdm_recovery"] = {"seconds": time.monotonic() - started,
                                       "old_descendants": sorted(old_descendants),
                                       "new_pid": current["lightdm"]["pid"]}
        summary["checks"].append("kill -9 LightDM removes old descendants and recreates Xvfb plus greeter")

        before_bus = current
        old_descendants = descendants(current["lightdm"]["pid"])
        inode = (run_dir / "bus").stat().st_ino
        started = time.monotonic()
        os.kill(before_bus["bus"]["pid"], signal.SIGKILL)
        current = ready_state(before_bus)
        tree = wait_for(greeter_tree, 5, "greeter after bus kill")
        managed |= descendants(current["lightdm"]["pid"])
        if any(alive(pid) for pid in old_descendants):
            raise RuntimeError("old LightDM descendants survived bus recovery")
        if (run_dir / "bus").stat().st_ino != inode:
            raise RuntimeError("fixed bus inode changed")
        run(["dbus-send", "--session", "--print-reply", "--dest=org.freedesktop.DBus",
             "/", "org.freedesktop.DBus.ListNames"], env=bus_env)
        (root / "bus-recovered-xwininfo.txt").write_text(tree)
        summary["bus_recovery"] = {"seconds": time.monotonic() - started,
                                   "socket_inode_unchanged": True}
        summary["final_state"] = current
        summary["checks"].append("bus death rebuilds LightDM and greeter on the unchanged socket")

        final_descendants = descendants(current["lightdm"]["pid"])
        daemon.terminate()
        daemon.wait(timeout=4)
        deadline = time.monotonic() + 2
        while time.monotonic() < deadline and any(alive(pid) for pid in final_descendants):
            time.sleep(0.03)
        if any(alive(pid) for pid in final_descendants):
            raise RuntimeError("normal supervisor stop leaked LightDM descendants")
        summary["checks"].append("normal supervisor stop leaves no managed display processes")
        summary["status"] = "PASS"
    except Exception as exc:
        summary["error"] = f"{type(exc).__name__}: {exc}"
        raise
    finally:
        cleanup()
        summary["daemon_sha256"] = hashlib.sha256(Path(args.daemon).read_bytes()).hexdigest()
        summary["adapter_sha256"] = hashlib.sha256(Path(args.adapter).read_bytes()).hexdigest()
        if (run_dir / "supervisor.log").exists():
            (root / "supervisor.log").write_bytes((run_dir / "supervisor.log").read_bytes())
        summary["versions"] = run(["dpkg-query", "-W", "-f=${Package}=${Version}\\n",
                                   "lightdm", "lightdm-gtk-greeter", "xvfb"], check=False).stdout.splitlines()
        (root / "summary.json").write_text(json.dumps(summary, indent=2) + "\n")
        print(json.dumps(summary, indent=2))


if __name__ == "__main__":
    main()
