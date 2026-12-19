#!/usr/bin/env python3
"""devbridge: the Mac-side half of SW2Tide's test harness.

Runs on a computer on the same network as the Switch 2. It watches a queue
folder for small command files, so a build can be made, sent to the console
and tested without anyone opening Netloader:

    devq/<name>.cmd   one command per line (see below); processed in name order
    devout/<name>.out what each command printed
    devout/console.log  the app's log, appended as it arrives
    devout/bridge.json  heartbeat: time, console address, app version, last result

Commands:
    build                 make (with $DEVKITPRO, default /opt/devkitpro)
    deploy                build, then send the .nro: straight into the running app
                          (it restarts itself into the new build), or, if the app isn't
                          running, onto the SD card through the SW2Transfer plugin
    push                  send the existing .nro without building
    press KEYS [MS]       e.g. "press DOWN,DOWN,A" or "press L+R 200"
    text STRING           answer the app's next text prompt (search) with STRING
    shot NAME             screenshot -> devout/NAME.png
    wait SECONDS
    exit                  close the app (back to hbmenu)
    upload LOCAL REMOTE   any file to the SD card through SW2Transfer

Start:  python3 tools/devbridge.py [--console 192.168.x.y]
"""
import argparse
import datetime
import glob
import json
import os
import shutil
import socket
import subprocess
import sys
import threading
import time
import urllib.error
import urllib.parse
import urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
QDIR = os.path.join(ROOT, "devq")
ODIR = os.path.join(ROOT, "devout")
TEST_TARGET = "sw2tide-account-test"
TEST_BUILD = "build-account-test"
NRO = os.path.join(ROOT, TEST_TARGET + ".nro")
APP_PORT = 28300
BEACON_PORT = 28301
SD_DIR = "/switch/sw2tide"

state = {"console": None, "version": None, "log_end": 0, "last": "", "beacon_at": 0}
lock = threading.Lock()


def now():
    return datetime.datetime.now().strftime("%H:%M:%S")


def http(method, path, body=None, timeout=10):
    host = state["console"]
    if not host:
        raise OSError("console address unknown (no beacon yet; pass --console)")
    req = urllib.request.Request(f"http://{host}:{APP_PORT}{path}", data=body, method=method)
    if body is not None:
        req.add_header("Content-Type", "application/octet-stream")
    with urllib.request.urlopen(req, timeout=timeout) as r:
        return r.read(), dict(r.headers)


def ping():
    try:
        data, _ = http("GET", "/ping", timeout=3)
        v = data.decode(errors="replace").strip()
        state["version"] = v
        return v
    except Exception:
        return None


def beacon_thread():
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    try:
        s.bind(("", BEACON_PORT))
    except OSError as e:
        print(f"[{now()}] beacon port busy: {e}", flush=True)
        return
    while True:
        data, addr = s.recvfrom(512)
        if data.startswith(b"SW2TIDE"):
            with lock:
                if state["console"] != addr[0]:
                    print(f"[{now()}] console found at {addr[0]}", flush=True)
                state["console"] = addr[0]
                state["beacon_at"] = time.time()


def log_thread():
    path = os.path.join(ODIR, "console.log")
    last_version = None
    while True:
        time.sleep(1.5)
        if not state["console"]:
            continue
        try:
            data, headers = http("GET", f"/log?from={state['log_end']}", timeout=4)
        except Exception:
            continue
        end = int(headers.get("X-Log-End", "0"))
        v = state.get("version")
        if end < state["log_end"] or v != last_version:
            # The app restarted: its log starts from 0 again.
            if end < state["log_end"]:
                state["log_end"] = 0
                try:
                    data, headers = http("GET", "/log?from=0", timeout=4)
                    end = int(headers.get("X-Log-End", "0"))
                except Exception:
                    continue
            last_version = v
        if data:
            with open(path, "ab") as f:
                f.write(data)
        state["log_end"] = end


def heartbeat():
    info = {
        "time": datetime.datetime.now().isoformat(timespec="seconds"),
        "console": state["console"],
        "app": state["version"],
        "beacon_age_s": round(time.time() - state["beacon_at"], 1) if state["beacon_at"] else None,
        "last": state["last"],
    }
    tmp = os.path.join(ODIR, "bridge.json.tmp")
    with open(tmp, "w") as f:
        json.dump(info, f, indent=1)
    os.replace(tmp, os.path.join(ODIR, "bridge.json"))


def sw2xfer(args, out):
    tool = os.environ.get("SW2XFER") or os.path.expanduser("~/SW2Transfer/tools/sw2xfer.py")
    host = os.environ.get("SW2XFER_HOST") or state["console"]
    if not host:
        out.append("no console address for SW2Transfer")
        return False
    cmd = [sys.executable, tool, "--host", host, *args]
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=300, stdin=subprocess.DEVNULL)
    out.append(f"$ sw2xfer {' '.join(args)}\n{r.stdout}{r.stderr}".rstrip())
    return r.returncode == 0


def do_build(out):
    env = dict(os.environ)
    env.setdefault("DEVKITPRO", "/opt/devkitpro")
    env["PATH"] = f"{env['DEVKITPRO']}/tools/bin:{env['DEVKITPRO']}/devkitA64/bin:" + env.get("PATH", "")
    t = time.time()
    # A fresh build stamp (main.c's __TIME__), so a reload can be told apart. Only the
    # object file goes: the source stays untouched.
    for o in ("main.o", "main.d"):
        try:
            os.remove(os.path.join(ROOT, TEST_BUILD, o))
        except OSError:
            pass
    r = subprocess.run(["make", "-j8", "DEV=1", f"BUILD={TEST_BUILD}", f"TARGET={TEST_TARGET}"], cwd=ROOT, env=env, capture_output=True, text=True, timeout=900)
    text = (r.stdout + r.stderr).splitlines()
    errors = [l for l in text if "error" in l.lower() or "warning" in l.lower()]
    out.append(f"build exit {r.returncode} in {time.time() - t:.0f}s")
    out.extend(errors[:80])
    if r.returncode != 0:
        out.extend(text[-40:])
    return r.returncode == 0


def do_push(out):
    if not os.path.exists(NRO):
        out.append(f"no {TEST_TARGET}.nro to send")
        return False
    data = open(NRO, "rb").read()
    old = ping()
    if old:
        try:
            body, _ = http("POST", "/reload", body=data, timeout=120)
            out.append(f"sent {len(data)} bytes to the running app ({old}): {body.decode().strip()}")
        except urllib.error.HTTPError as e:
            out.append(f"reload failed: HTTP {e.code}: {e.read().decode(errors='replace').strip()}")
            return False
        except Exception as e:
            out.append(f"reload failed: {e}")
            return False
        # Wait for the new build to answer.
        state["log_end"] = 0
        for _ in range(40):
            time.sleep(0.5)
            v = ping()
            if v and v != old:
                out.append(f"new build running: {v}")
                return True
        out.append("the app did not come back within 20 s (crashed at start? check console.log / ask for a relaunch)")
        return False
    out.append("app not answering: copying the build to the SD card through SW2Transfer instead")
    ok = sw2xfer(["mkdir", SD_DIR], out) or True
    ok = sw2xfer(["upload", NRO, SD_DIR, "--overwrite-existing"], out)
    if ok:
        out.append(f"On SD card. Launch {TEST_TARGET}.nro from hbmenu once for hot reloads.")
    return ok


def run(cmdline, out):
    parts = cmdline.split(None, 1)
    if not parts:
        return True
    cmd, rest = parts[0], parts[1] if len(parts) > 1 else ""
    if cmd == "build":
        return do_build(out)
    if cmd == "deploy":
        return do_build(out) and do_push(out)
    if cmd == "push":
        return do_push(out)
    if cmd == "press":
        keys, _, ms = rest.partition(" ")
        q = urllib.parse.urlencode({"keys": keys, "ms": ms or "120"})
        body, _ = http("POST", f"/input?{q}")
        out.append(f"press {rest}: {body.decode().strip()}")
        # Let the presses play out (each ~ms plus a short gap).
        time.sleep(0.2 + (int(ms or 120) / 1000 + 0.06) * (keys.count(",") + 1))
        return True
    if cmd == "text":
        body, _ = http("POST", "/text?" + urllib.parse.urlencode({"s": rest}))
        out.append(f"text queued: {rest!r}")
        return True
    if cmd == "shot":
        name = rest.strip() or "shot"
        data, _ = http("GET", "/shot", timeout=10)
        bmp = os.path.join(ODIR, name + ".bmp")
        png = os.path.join(ODIR, name + ".png")
        with open(bmp, "wb") as f:
            f.write(data)
        if shutil.which("sips"):
            subprocess.run(["sips", "-s", "format", "png", bmp, "--out", png], capture_output=True)
            if os.path.exists(png):
                os.remove(bmp)
        out.append(f"screenshot saved: {os.path.basename(png if os.path.exists(png) else bmp)}")
        return True
    if cmd == "wait":
        time.sleep(float(rest or "1"))
        return True
    if cmd == "exit":
        http("POST", "/exit")
        out.append("asked the app to exit")
        return True
    if cmd == "upload":
        local, remote = rest.split(None, 1)
        return sw2xfer(["upload", os.path.join(ROOT, local), remote, "--overwrite-existing"], out)
    if cmd == "xfer":  # any sw2xfer command, e.g. "xfer ls /switch/sw2tide"
        return sw2xfer(rest.split(), out)
    if cmd == "ping":
        out.append(f"console {state['console']}: {ping()}")
        return True
    out.append(f"unknown command: {cmd}")
    return False


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--console", help="the Switch's IP address (found by itself once the app runs)")
    a = ap.parse_args()
    os.makedirs(QDIR, exist_ok=True)
    os.makedirs(ODIR, exist_ok=True)
    state["console"] = a.console or os.environ.get("SW2XFER_HOST")
    threading.Thread(target=beacon_thread, daemon=True).start()
    threading.Thread(target=log_thread, daemon=True).start()
    print(f"[{now()}] devbridge watching {QDIR}", flush=True)
    me = os.path.abspath(__file__)
    my_mtime = os.path.getmtime(me)
    while True:
        heartbeat()
        try:
            if os.path.getmtime(me) != my_mtime:
                print(f"[{now()}] devbridge.py changed: restarting", flush=True)
                os.execv(sys.executable, [sys.executable, me, *sys.argv[1:]])
        except OSError:
            pass
        jobs = sorted(glob.glob(os.path.join(QDIR, "*.cmd")))
        if not jobs:
            if state["console"] and int(time.time()) % 10 == 0:
                ping()
            time.sleep(0.5)
            continue
        job = jobs[0]
        name = os.path.splitext(os.path.basename(job))[0]
        try:
            lines = open(job).read().splitlines()
        except OSError:
            time.sleep(0.5)
            continue
        os.replace(job, job + ".running")
        out = [f"[{now()}] {name}"]
        ok = True
        for line in lines:
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            out.append(f"> {line}")
            try:
                ok = run(line, out)
            except Exception as e:
                out.append(f"error: {e}")
                ok = False
            if not ok:
                out.append("stopped: that command failed")
                break
        out.append(f"[{now()}] {'OK' if ok else 'FAILED'}")
        with open(os.path.join(ODIR, name + ".out"), "w") as f:
            f.write("\n".join(out) + "\n")
        os.replace(job + ".running", os.path.join(ODIR, name + ".cmd.done"))
        state["last"] = f"{name}: {'OK' if ok else 'FAILED'}"
        print(f"[{now()}] {state['last']}", flush=True)


if __name__ == "__main__":
    main()
