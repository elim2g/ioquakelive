"""
Capture the scenes of a scene file with ioquakelive.

Runs the client with an isolated home folder (so neither the player's own
config nor this run's settings leak either way), executes the generated
scripts, waits for the client to quit, checks its console log, and copies each
scene's screenshots to <out>/<scene>.tga (plus <scene>.f-1.tga ... for a burst).

    python capture.py --renderer opengl2
    python capture.py --renderer vulkan --set r_picmip 1
    python capture.py --check-log <Quake Live home>/baseq3/qconsole.log

A scene whose log shows that something went wrong (an unknown command, a
missing map, a refused cheat cvar, a missing screenshot) is not copied, and
the exit code is 1. So is every scene when the client did not load the
requested renderer. --check-log runs the same checks on the log of a Quake Live
run (except the one for the client being in the game, which needs a
developer-only line).
"""
import argparse
import datetime
import json
import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time

import gen

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", "..", ".."))
HOME_MARKER = ".rendercompare-home"

# Console lines that mean a scene did not show what it was meant to.
FAILURE_MARKERS = ("Unknown command", "Can't find map", "is cheat protected", "is write protected",
                   "is read only", "Not connected to a server", "Cheats are not enabled",
                   "couldn't exec", "Couldn't write", "ERROR: couldn't open", "usage: setviewpos", "Cbuf_AddText: overflow",
                   "Cbuf_InsertText overflowed")
# Lines inside a renderer start-up that mean the requested renderer was not the one that ran.
RENDERER_FAILURES = ("Falling back to the", "Couldn't load renderer", "can't run on this system",
                     "Invalid cl_renderer")
# <renderer><ARCH_STRING><extension>; anything after the name that starts with
# a digit belongs to another renderer's name (opengl vs opengl2).
RENDERER_SUFFIX = re.compile(r"^(?![0-9])[a-z0-9_]+\.(dll|so|dylib)$")
SHOT_FILE_RE = re.compile(r"^([A-Za-z0-9_-]+)(\.f[+-]\d+)?\.tga$")


def default_exe():
    if sys.platform == "win32":
        return os.path.join(REPO, "build", "Release", "x64", "quakelive.x86_64.exe")
    arch = {"x86_64": "x86_64", "AMD64": "x86_64", "arm64": "arm64", "aarch64": "arm64"}
    machine = os.uname().machine
    osname = "darwin" if sys.platform == "darwin" else "linux"
    return os.path.join(REPO, "build", "release-%s-%s" % (osname, arch.get(machine, machine)),
                        "quakelive.%s" % arch.get(machine, machine))


# --- Display gamma ---
#
# The client loads r_gamma and its overbright bits into the display's hardware
# gamma ramp, and only puts the old ramp back when it shuts down cleanly. On
# Windows the ramps are saved before every run and written back after it; on
# macOS the ColorSync settings are restored after a client had to be killed.
# Linux has no restore.

class GammaRamps:
    def __init__(self):
        self.saved = []
        if sys.platform == "win32":
            try:
                self._save_windows()
            except (OSError, AttributeError) as e:
                print("capture: could not save the display gamma ramps: %s" % e)

    def _save_windows(self):
        import ctypes
        from ctypes import wintypes

        class DisplayDevice(ctypes.Structure):
            _fields_ = [("cb", wintypes.DWORD), ("DeviceName", wintypes.WCHAR * 32),
                        ("DeviceString", wintypes.WCHAR * 128), ("StateFlags", wintypes.DWORD),
                        ("DeviceID", wintypes.WCHAR * 128), ("DeviceKey", wintypes.WCHAR * 128)]

        user32, gdi32 = ctypes.windll.user32, ctypes.windll.gdi32
        gdi32.CreateDCW.restype = wintypes.HDC
        gdi32.CreateDCW.argtypes = [wintypes.LPCWSTR, wintypes.LPCWSTR, wintypes.LPCWSTR, ctypes.c_void_p]
        gdi32.GetDeviceGammaRamp.argtypes = [wintypes.HDC, ctypes.c_void_p]
        gdi32.SetDeviceGammaRamp.argtypes = [wintypes.HDC, ctypes.c_void_p]
        gdi32.DeleteDC.argtypes = [wintypes.HDC]
        self._gdi32 = gdi32
        attached = 0x1
        i = 0
        while True:
            dev = DisplayDevice()
            dev.cb = ctypes.sizeof(dev)
            if not user32.EnumDisplayDevicesW(None, i, ctypes.byref(dev), 0):
                break
            i += 1
            if not dev.StateFlags & attached:
                continue
            dc = gdi32.CreateDCW(None, dev.DeviceName, None, None)
            ramp = (ctypes.c_ushort * 768)()
            if dc and gdi32.GetDeviceGammaRamp(dc, ramp):
                self.saved.append((dev.DeviceName, ramp))
            else:
                print("capture: could not read the gamma ramp of %s; it is not protected" % dev.DeviceName)
            if dc:
                gdi32.DeleteDC(dc)

    def restore(self, client_died):
        if sys.platform == "win32":
            for name, ramp in self.saved:
                dc = self._gdi32.CreateDCW(None, name, None, None)
                if not dc or not self._gdi32.SetDeviceGammaRamp(dc, ramp):
                    print("capture: could not restore the gamma ramp of %s" % name)
                if dc:
                    self._gdi32.DeleteDC(dc)
        elif sys.platform == "darwin" and client_died:
            # Resets every display's transfer table, not just the client's change.
            try:
                import ctypes
                import ctypes.util
                cg = ctypes.cdll.LoadLibrary(ctypes.util.find_library("CoreGraphics")
                                             or ctypes.util.find_library("ApplicationServices"))
                cg.CGDisplayRestoreColorSyncSettings()
            except (OSError, AttributeError, TypeError) as e:
                print("capture: could not restore the display colour settings: %s" % e)


# --- Process control ---

def start_client(cmd, cwd):
    if sys.platform == "win32":
        return subprocess.Popen(cmd, cwd=cwd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                                creationflags=subprocess.CREATE_NEW_PROCESS_GROUP)
    return subprocess.Popen(cmd, cwd=cwd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                            start_new_session=True)


def wait_client(proc, timeout):
    """The exit code, or None on timeout. Waits in short slices so Ctrl+C gets through."""
    deadline = time.monotonic() + timeout
    while True:
        try:
            return proc.wait(timeout=0.5)
        except subprocess.TimeoutExpired:
            if time.monotonic() >= deadline:
                return None


def kill_client(proc):
    """Kill the client if it still runs. Returns True if it had to be killed."""
    if proc.poll() is not None:
        return False
    if sys.platform == "win32":
        proc.kill()  # the client starts no processes of its own
    else:
        try:
            os.killpg(proc.pid, signal.SIGKILL)
        except OSError:
            proc.kill()
    try:
        proc.wait(timeout=10)
    except subprocess.TimeoutExpired:
        print("capture: the client (pid %d) did not exit after being killed" % proc.pid)
    return True


# --- Console log checks ---

def read_log(path):
    if not os.path.exists(path):
        return []
    with open(path, "r", encoding="latin-1") as f:
        return f.read().splitlines()


def renderer_problem(lines, renderer):
    """None if every renderer load in the log was the requested one and worked."""
    renderer = renderer.lower()
    blocks = 0
    in_block, tried = False, False
    for line in lines:
        if line.startswith("----- Initializing Renderer"):
            in_block, tried, blocks = True, False, blocks + 1
            continue
        if not in_block:
            continue
        if line.startswith("-------------------------------") or line.startswith("----- R_Init"):
            if not tried:
                return "a renderer start-up without a renderer library load (built-in renderer?)"
            in_block = False
            continue
        m = re.match(r'Trying to load "([^"]+)"', line)
        if m:
            dll = m.group(1).lower()
            if not (dll.startswith(renderer) and RENDERER_SUFFIX.match(dll[len(renderer):])):
                return "the client loaded %s, not %s" % (m.group(1), renderer)
            tried = True
        if (line.strip() == "failed:" or any(line.lstrip("^0123456789").startswith(f) for f in RENDERER_FAILURES)
                or (line.startswith('Loading "') and line.endswith('" failed'))):
            return line.strip()
    if not blocks:
        return ("no renderer start-up in the console log (did the client stop at a dialog, such as "
                "its first-time setup? Run it once by hand)")
    return None


def scene_problems(lines, names, burst, map_scenes, check_ready=True):
    """{scene: [problem, ...]} from the console log, plus problems outside any scene under ''."""
    problems = dict((n, []) for n in names)
    problems[""] = []
    wrote = dict((n, set()) for n in names)
    placed = set()
    current, active, prev = "", False, ""
    for line in lines:
        last, prev = prev, line
        m = re.match(r"rendercompare: scene (\S+)", line)
        if m:
            current = m.group(1) if m.group(1) in problems else ""
            active = False
            continue
        if line.startswith("rendercompare: all scenes done"):
            current = ""
            continue
        if line.startswith("----- Server Shutdown") and current in placed:
            problems[current].append("the server shut down after the view was placed: %s" % line.strip("- "))
            continue
        if "Server Initialization" in line:
            active = False
            continue
        if line.startswith("CL_FirstSnapshot: SUCCESS"):  # developer only; gen.py turns it on
            active = True
            continue
        m = re.match(r"rendercompare: place (\S+)", line)
        if m and m.group(1) == current:
            placed.add(current)
            if check_ready and not active:
                problems[current].append("the view was placed before the client was in the game "
                                         "(raise load_frames)")
            continue
        m = re.match(r"Wrote screenshots[/\\]%s(.+)\.tga" % gen.SHOT_PREFIX, line)
        if m:
            for n in names:
                for off in range(-burst, burst + 1):
                    if gen.shot_name(n, off) == gen.SHOT_PREFIX + m.group(1):
                        wrote[n].add(off)
            continue
        # Quake Live (unlike ioquakelive) prints the Com_Error banner for every
        # disconnect, the scripts' own included.
        com_error = (line.startswith("ERROR:") and last.startswith("********")
                     and line.strip() != "ERROR: Disconnected from server")
        if com_error or any(marker in line for marker in FAILURE_MARKERS):
            problems[current].append(line.strip())
    for n in map_scenes:
        if n not in placed:
            problems[n].append("the scene never got to placing its view")
    for n in names:
        missing = [off for off in range(-burst, burst + 1) if off not in wrote[n]]
        if missing:
            problems[n].append("no screenshot written for frame(s) %s" % ", ".join("%+d" % o for o in missing))
    return problems


def print_problems(problems, names):
    for name in [""] + names:
        for p in problems[name]:
            print("capture: %s: %s" % (name or "(setup)", p))


# --- Folders ---

def check_home(home, created):
    """Refuse a home folder that could be a player's real one."""
    if created:
        return None
    parts = [p.lower() for p in os.path.normpath(home).split(os.sep)]
    if "quake live" in parts or os.path.exists(os.path.join(home, "baseq3", "pak00.pk3")):
        return "%s is inside a Quake Live install; --home must be a scratch folder" % home
    if os.path.exists(home) and not os.path.isdir(home):
        return "%s is not a folder" % home
    if not os.path.exists(home) or not os.listdir(home):
        return None
    marker = os.path.join(home, HOME_MARKER)
    if not os.path.exists(marker):
        return ("%s is not empty and was not made by this tool. --home must be a new or empty scratch "
                "folder: the client overwrites the configs in it." % home)
    # capture.py touches the marker after every run, so configs newer than it
    # were written by something else: the folder has become a real home.
    if os.path.exists(os.path.join(home, "baseq3", "autoexec.cfg")):
        return "%s holds an autoexec.cfg this tool did not write; it is not a scratch folder" % home
    for cfg in ("qzconfig.cfg", "repconfig.cfg"):
        p = os.path.join(home, "baseq3", cfg)
        if os.path.exists(p) and os.path.getmtime(p) > os.path.getmtime(marker) + 2:
            return "%s holds a %s written after its last capture; it is not a scratch folder" % (home, cfg)
    return None


def clear_out(out):
    """Remove what an earlier capture left in --out, so it cannot be mistaken for this one's.
    A non-empty folder that is not a capture folder is left alone and refused."""
    entries = os.listdir(out)
    if entries and "capture.json" not in entries:
        raise OSError("%s is not empty and holds no earlier capture; use another --out" % out)
    scenes = set()
    if entries:
        try:
            with open(os.path.join(out, "capture.json"), "r", encoding="utf-8") as f:
                listed = json.load(f)["scenes"]
            if not isinstance(listed, list) or not all(isinstance(n, str) for n in listed):
                raise ValueError("scenes is not a list of names")
            scenes = set(listed)
        except (OSError, ValueError, KeyError, TypeError) as e:
            raise OSError("%s holds a capture.json that cannot be read (%s); clear the folder by hand "
                          "or use another --out" % (out, e))
    for name in entries:
        m = SHOT_FILE_RE.match(name)
        ours = m and m.group(1) in scenes
        if ours or name in ("capture.json", "qconsole.log", "scenes.json"):
            os.remove(os.path.join(out, name))


# --- Main ---

def check_log_main(args, doc):
    names = [s["name"] for s in doc["scenes"]]
    if args.only:
        wanted = set(n.lower() for n in args.only)
        names = [n for n in names if n.lower() in wanted]
    map_scenes = [s["name"] for s in doc["scenes"] if s["name"] in names and s.get("map")]
    lines = read_log(args.check_log)
    starts = [i for i, line in enumerate(lines) if line.startswith(gen.RUN_MARKER + " ")]
    if not starts:
        print("capture: no '%s' line in %s: the scripts did not start, or the log is from "
              "something else" % (gen.RUN_MARKER, args.check_log), file=sys.stderr)
        return 2
    lines = lines[starts[-1]:]  # the log may hold earlier runs of the session
    print("capture: checking %s" % lines[0])
    problems = scene_problems(lines, names, doc["burst_frames"], map_scenes, check_ready=False)
    if not any("rendercompare: all scenes done" in line for line in lines):
        problems[""].append("the run did not finish")
    # Quake Live prints "Dumped console text" before it opens the file
    dumped = [i for i, line in enumerate(lines) if line.startswith("Dumped console text")]
    if not dumped or any(line.startswith("ERROR: couldn't open") for line in lines[dumped[0] + 1:dumped[0] + 3]):
        problems[""].append("the script set could not mark itself as used (condump); do not run it again")
    print_problems(problems, names)
    for line in lines:
        if line.startswith(gen.USED_PREFIX):  # not this run's problem
            print("capture: note: a later attempt was refused: %s" % line.split(" already ran")[0])
    bad = [n for n in [""] + names if problems[n]]
    print("capture: %s" % ("%d scene(s) with problems" % len(bad) if bad else "no problems in the log"))
    return 1 if bad else 0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--renderer", default="opengl2", help="cl_renderer value (opengl2, vulkan)")
    ap.add_argument("--out", help="folder for the screenshots, emptied of an earlier capture's files "
                    "(default: build/rendercompare/<renderer> in the repository)")
    ap.add_argument("--scenes", default=os.path.join(HERE, "scenes.json"))
    ap.add_argument("--only", nargs="+", metavar="SCENE")
    ap.add_argument("--res", default="1280x720")
    ap.add_argument("--set", nargs=2, action="append", metavar=("CVAR", "VALUE"), default=[],
                    help="override or add a baseline cvar for every scene (repeatable)")
    ap.add_argument("--exe", default=default_exe())
    ap.add_argument("--home", help="scratch fs_homepath to use (default: a new folder under "
                    "build/rendercompare, removed afterwards). Must be new, empty or made by this "
                    "tool: the client overwrites the configs in it")
    ap.add_argument("--keep-home", action="store_true", help="keep the home folder")
    ap.add_argument("--workshop", action="store_true",
                    help="mount subscribed Steam Workshop items (skipped by default)")
    ap.add_argument("--timeout", type=float, help="seconds before the client is killed "
                    "(default 60 + 20 per scene)")
    ap.add_argument("--check-log", metavar="QCONSOLE_LOG",
                    help="only check the console log of a Quake Live run against the scene file")
    args = ap.parse_args()

    try:
        with open(args.scenes, "rb") as f:
            scene_bytes = f.read()  # kept: --scenes may be the copy in --out that gets cleared
        doc = gen.load_scenes(args.scenes, scene_bytes)
        width, height = gen.parse_res(args.res)
    except (gen.SceneError, OSError) as e:
        print("capture: %s" % e, file=sys.stderr)
        return 2
    if args.check_log:
        return check_log_main(args, doc)

    exe = os.path.abspath(args.exe)
    out = os.path.abspath(args.out or os.path.join(REPO, "build", "rendercompare", args.renderer))
    if not os.path.isfile(exe):
        print("capture: client not found: %s (use --exe)" % exe, file=sys.stderr)
        return 2
    if not re.match(r"^[A-Za-z0-9_]+$", args.renderer):
        print("capture: bad renderer name %r" % args.renderer, file=sys.stderr)
        return 2

    created = args.home is None
    if created:
        base = os.path.join(REPO, "build", "rendercompare")
        os.makedirs(base, exist_ok=True)
        home = tempfile.mkdtemp(prefix="home-", dir=base)
    else:
        home = os.path.abspath(args.home)
    # The engine splits its command line on '+' and ';'.
    if any(c in home for c in '+;"'):
        print("capture: the home path may not contain +, ; or \": %s" % home, file=sys.stderr)
        return 2
    problem = check_home(home, created)
    if problem:
        print("capture: %s" % problem, file=sys.stderr)
        return 2
    try:
        return run(args, doc, scene_bytes, exe, out, home, width, height)
    finally:
        if created and not args.keep_home:
            try:
                shutil.rmtree(home)
            except OSError as e:
                print("capture: could not remove the home folder %s: %s" % (home, e))


def run(args, doc, scene_bytes, exe, out, home, width, height):
    gamedir = os.path.join(home, "baseq3")
    shots_dir = os.path.join(gamedir, "screenshots")
    log_path = os.path.join(gamedir, "qconsole.log")
    os.makedirs(gamedir, exist_ok=True)
    with open(os.path.join(home, HOME_MARKER), "w") as f:
        f.write("scratch home folder of code/tools/rendercompare/capture.py\n")
    if os.path.isdir(shots_dir):
        for name in os.listdir(shots_dir):
            if name.startswith(gen.SHOT_PREFIX):
                os.remove(os.path.join(shots_dir, name))
    if os.path.exists(log_path):
        os.remove(log_path)  # a stale log would hide a run that never started
    for name in os.listdir(gamedir):
        # A killed client leaves its pid file, and the next start would stop
        # at a "did not shut down properly" dialog.
        if name.lower().endswith(".pid"):
            try:
                os.remove(os.path.join(gamedir, name))
            except OSError as e:
                print("capture: can't remove %s: %s" % (name, e), file=sys.stderr)

    try:
        names, _ = gen.generate(doc, gamedir, "ioql", width, height, args.set, args.only)
        os.makedirs(out, exist_ok=True)
        clear_out(out)
    except (gen.SceneError, OSError) as e:
        print("capture: %s" % e, file=sys.stderr)
        return 2

    burst = doc["burst_frames"]
    timeout = args.timeout or 60 + 20 * len(names)
    # "safe" skips qzconfig/repconfig/autoexec, so a Quake Live install's
    # autoexec.cfg found through fs_steampath cannot change the baseline.
    cmd = [exe, "+safe",
           "+set", "fs_homepath", home,
           "+set", "logfile", "2",
           "+set", "fs_skipWorkshop", "0" if args.workshop else "1",
           "+set", "cl_renderer", args.renderer,
           "+set", "r_fullscreen", "0",
           "+set", "r_mode", "-1",
           "+set", "r_customwidth", str(width),
           "+set", "r_customheight", str(height),
           "+set", "r_gamma", "1",
           "+set", "in_mouse", "0",
           "+set", "s_volume", "0",
           "+set", "com_maxfps", "250",
           "+exec", "%s/run.cfg" % gen.CFG_DIR]

    print("capture: %d scenes with %s at %dx%d" % (len(names), args.renderer, width, height))
    print("capture: home %s" % home)
    started = datetime.datetime.now().isoformat(timespec="seconds")
    start = time.time()
    code = None
    killed = False
    ramps = GammaRamps()
    proc = None
    try:
        proc = start_client(cmd, os.path.dirname(exe))
        code = wait_client(proc, timeout)
    finally:
        try:
            if proc is not None:
                killed = kill_client(proc)
                if code is None:
                    code = proc.returncode
        finally:
            try:
                ramps.restore(killed or (code is not None and code < 0))
            finally:
                # Configs the client wrote during this run must not look newer
                # than the marker next time (check_home).
                os.utime(os.path.join(home, HOME_MARKER))
    elapsed = time.time() - start

    lines = read_log(log_path)
    bad_renderer = renderer_problem(lines, args.renderer)
    map_scenes = [s["name"] for s in doc["scenes"] if s["name"] in names and s.get("map")]
    problems = scene_problems(lines, names, burst, map_scenes)
    failed = []
    for name in names:
        if bad_renderer or problems[name]:
            failed.append(name)
            continue
        srcs = [os.path.join(shots_dir, gen.shot_name(name, off) + ".tga") for off in range(-burst, burst + 1)]
        missing = [os.path.basename(s) for s in srcs if not os.path.isfile(s)]
        if missing:  # "Wrote ..." is printed before the file is written
            problems[name].append("screenshot file(s) missing: %s" % ", ".join(missing))
            failed.append(name)
            continue
        for src in srcs:
            shutil.copyfile(src, os.path.join(out, os.path.basename(src)[len(gen.SHOT_PREFIX):]))
    if os.path.exists(log_path):
        shutil.copyfile(log_path, os.path.join(out, "qconsole.log"))
    with open(os.path.join(out, "scenes.json"), "wb") as f:
        f.write(scene_bytes)
    meta = {"renderer": args.renderer, "res": [width, height], "exe": exe, "started": started,
            "overrides": args.set, "scenes": names, "failed": failed,
            "problems": dict((k, v) for k, v in problems.items() if v),
            "renderer_problem": bad_renderer, "seconds": round(elapsed, 1), "exit_code": code,
            "killed": killed}
    with open(os.path.join(out, "capture.json"), "w") as f:
        json.dump(meta, f, indent=2)

    if bad_renderer:
        print("capture: renderer %s did not run, no screenshots kept: %s" % (args.renderer, bad_renderer))
    if killed:
        print("capture: client killed after the %.0f s timeout" % timeout)
    print_problems(problems, names)
    print("capture: %d/%d scenes in %s (%.1f s)" % (len(names) - len(failed), len(names), out, elapsed))
    if failed:
        print("capture: failed: %s" % ", ".join(failed))
    print("capture: console log %s" % os.path.join(out, "qconsole.log"))
    return 1 if (failed or killed or bad_renderer or problems[""]) else 0


if __name__ == "__main__":
    sys.exit(main())
