"""
Turn a scene file into console scripts that both ioquakelive and Quake Live
can `exec`.

Output is a folder named `rendercompare/` of small .cfg files (the command
buffer of the original client is small, so nothing is put in one big file),
started with `exec rendercompare/run.cfg`. Each scene writes
`screenshots/rc_<scene>.tga` in the game's home folder, plus the frames
around it (`rc_<scene>.f-1.tga`, `rc_<scene>.f+1.tga`, ...) when the scene
file asks for a burst.

Scene files are executable: what they contain ends up in the console of the
game they are run in. load_scenes() keeps each value to one short command
(no separators, no line breaks, at most MAX_TEXT characters, so no line can
reach the console's line limit and spill into a second command), but a scene's
`commands` and `cvars` can still run any single command or set any cvar. Only
run scene files you trust.

    python gen.py scenes.json --out <dir> [--variant ql|ioql] [--res 1280x720]
"""
import argparse
import datetime
import json
import math
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
SHOT_PREFIX = "rc_"
CFG_DIR = "rendercompare"
# Both clients cut a command line at 1023 characters and run the rest as a
# new command. Values are capped well below that, and every emitted line is
# checked.
MAX_TEXT = 200
MAX_LINE = 1000

RUN_MARKER = "rendercompare: run"
MAX_WAIT = 200000  # passes; generated waits reach at most this too
USED_PREFIX = "rendercompare: this script set"
# Kept short (cvar values may be capped at 255 characters) and free of ';'.
USED_MESSAGE = (USED_PREFIX + " (%s) already ran. If that run stopped early, first enter "
                "/set con_noprint 0 then /exec %s then /vid_restart (else make a new set with gen.py)")

# `wait N` counts command-buffer passes, and the engine runs two per frame.
WAITS_PER_FRAME = 2

# Quake Live 1069's r_mode / r_windowedMode table (ioquakelive's is the same).
QL_MODES = [(320, 240), (400, 300), (512, 384), (640, 360), (640, 400), (640, 480),
            (800, 450), (852, 480), (800, 500), (800, 600), (1024, 640), (1024, 576),
            (1024, 768), (1152, 864), (1280, 720), (1280, 768), (1280, 800), (1280, 1024),
            (1440, 900), (1600, 900), (1600, 1000), (1680, 1050), (1600, 1200), (1920, 1080),
            (1920, 1200), (1920, 1440), (2048, 1536), (2560, 1600)]

DEFAULTS = {"frame_msec": 8, "load_frames": 200, "settle_frames": 150, "menu_frames": 60,
            "burst_frames": 1}

CONSOLE_TEXT = [
    "rendercompare console test",
    "^1red ^2green ^3yellow ^4blue ^5cyan ^6magenta ^7white ^0black",
    "ABCDEFGHIJKLMNOPQRSTUVWXYZ abcdefghijklmnopqrstuvwxyz 0123456789",
    "!#$%&'()*+,-.:<=>?@[]^_`{|}~",
]

NAME_RE = re.compile(r"^[A-Za-z0-9_-]+$")
CVAR_RE = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*$")
MAP_RE = re.compile(r"^[A-Za-z0-9_-]+(/[A-Za-z0-9_-]+)*$")
# Printable ASCII without the characters that end or chain a console command.
SAFE_TEXT_RE = re.compile(r'^[\x20-\x7e]*$')
SCENE_KEYS = {"name", "description", "map", "viewpos", "commands", "cvars", "vid_restart",
              "console", "ignore", "settle_frames"}
TOP_KEYS = {"description", "frame_msec", "baseline", "scenes"} | set(DEFAULTS)
FRAME_KEYS = ("load_frames", "settle_frames", "menu_frames", "burst_frames")


class SceneError(Exception):
    pass


def safe_text(value, what):
    """Text that becomes part of one console command line: no way to start another."""
    if not isinstance(value, str) or not SAFE_TEXT_RE.match(value):
        raise SceneError("%s must be printable ASCII text: %r" % (what, value))
    if len(value) > MAX_TEXT:
        raise SceneError("%s is longer than %d characters" % (what, MAX_TEXT))
    if any(c in value for c in '";') or "//" in value or "/*" in value:
        raise SceneError("%s may not contain \", ;, // or /*: %r" % (what, value))
    return value


def cvar_value(value, what):
    if isinstance(value, bool) or not isinstance(value, (str, int, float)):
        raise SceneError("%s must be a string or a number: %r" % (what, value))
    if isinstance(value, float) and not math.isfinite(value):
        raise SceneError("%s must be finite: %r" % (what, value))
    return safe_text(str(value), what)


def _frame_count(doc, key, where, minimum=1):
    v = doc[key]
    if isinstance(v, bool) or not isinstance(v, int) or not minimum <= v <= 100000:
        raise SceneError("%s: %s must be a whole number from %d to 100000" % (where, key, minimum))
    return v


def _name(value, regex, what):
    if not isinstance(value, str) or len(value) > MAX_TEXT or not regex.match(value):
        raise SceneError("bad %s %r" % (what, value if not isinstance(value, str) or len(value) < 60 else value[:60] + "..."))
    return value


def _check_scene(s):
    if not isinstance(s, dict):
        raise SceneError("each scene must be an object: %r" % (s,))
    name = _name(s.get("name", ""), NAME_RE, "scene name")
    unknown = set(s) - SCENE_KEYS
    if unknown:
        raise SceneError("%s: unknown key(s) %s" % (name, ", ".join(sorted(unknown))))
    safe_text(s.get("description", ""), "%s: description" % name)
    if s.get("map") is not None:
        _name(s["map"], MAP_RE, "%s: map name" % name)
    for key in ("vid_restart", "console"):
        if key in s and not isinstance(s[key], bool):
            raise SceneError("%s: %s must be true or false" % (name, key))
    vp = s.get("viewpos")
    if vp is not None:
        if not s.get("map"):
            raise SceneError("%s: viewpos needs a map" % name)
        if (not isinstance(vp, list) or len(vp) != 4
                or not all(isinstance(v, (int, float)) and not isinstance(v, bool) and abs(v) <= 1e6
                           for v in vp)):
            raise SceneError("%s: viewpos is [x, y, z, yaw], four numbers within +-1000000" % name)
    commands = s.get("commands", [])
    if not isinstance(commands, list):
        raise SceneError("%s: commands must be a list" % name)
    for c in commands:
        words = safe_text(c, "%s: command" % name).split()
        if not words:
            raise SceneError("%s: empty command" % name)
        # Quake Live stores a `wait` count as given: a negative one stops its
        # command buffer for good, and a huge one (atoi saturates) for weeks.
        count_ok = len(words) == 1 or (len(words) == 2 and words[1].isdigit()
                                       and 1 <= int(words[1]) <= MAX_WAIT)
        if words[0].lower() == "wait" and not count_ok:
            raise SceneError("%s: %r: wait takes a whole number from 1 to %d" % (name, c, MAX_WAIT))
    if commands and not s.get("map"):
        raise SceneError("%s: commands need a map" % name)
    ignore = s.get("ignore", [])
    if not isinstance(ignore, list):
        raise SceneError("%s: ignore must be a list" % name)
    for rect in ignore:
        if (not isinstance(rect, list) or len(rect) != 4
                or not all(isinstance(v, (int, float)) and not isinstance(v, bool) and 0 <= v <= 1
                           for v in rect)):
            raise SceneError("%s: ignore regions are [x, y, w, h] fractions of the image" % name)
    if s.get("console") and not s.get("map"):
        raise SceneError("%s: console scenes need a map (fixedtime only holds there)" % name)
    cvars = s.get("cvars", {})
    if not isinstance(cvars, dict):
        raise SceneError("%s: cvars must be an object" % name)
    for k, v in cvars.items():
        _name(k, CVAR_RE, "%s: cvar name" % name)
        cvar_value(v, "%s: cvar %s" % (name, k))
    if "settle_frames" in s:
        _frame_count(s, "settle_frames", name)


def settle_frames(doc, scene):
    return scene.get("settle_frames", doc["settle_frames"] if scene.get("map") else doc["menu_frames"])


def load_scenes(path, data=None):
    """Read and validate a scene file (or its bytes, `data`). Raises SceneError (or OSError)."""
    try:
        if data is None:
            with open(path, "rb") as f:
                data = f.read()
        doc = json.loads(data.decode("utf-8"))
    except ValueError as e:
        raise SceneError("%s: not valid JSON: %s" % (path, e))
    if not isinstance(doc, dict):
        raise SceneError("%s: the top level must be an object" % path)
    unknown = set(doc) - TOP_KEYS
    if unknown:
        raise SceneError("%s: unknown key(s) %s" % (path, ", ".join(sorted(unknown))))
    safe_text(doc.get("description", ""), "description")
    for key, val in DEFAULTS.items():
        doc.setdefault(key, val)
    fm = doc["frame_msec"]
    if isinstance(fm, bool) or not isinstance(fm, int) or fm < 1 or 1000 % fm:
        raise SceneError("frame_msec must be a whole number that divides 1000 (it sets sv_fps)")
    for key in FRAME_KEYS:
        _frame_count(doc, key, path, 0 if key == "burst_frames" else 1)
    doc.setdefault("baseline", {})
    if not isinstance(doc["baseline"], dict):
        raise SceneError("baseline must be an object")
    for k, v in doc["baseline"].items():
        _name(k, CVAR_RE, "baseline cvar name")
        cvar_value(v, "baseline: %s" % k)
    scenes = doc.get("scenes")
    if not isinstance(scenes, list) or not scenes:
        raise SceneError("no scenes in %s" % path)
    seen = set()
    for s in scenes:
        _check_scene(s)
        # The burst starts burst_frames before the nominal frame, at least one
        # frame after the view is placed.
        if settle_frames(doc, s) <= doc["burst_frames"]:
            raise SceneError("%s: its settle frames must be more than burst_frames" % s["name"])
        if s["name"].lower() in seen:
            raise SceneError("duplicate scene name %r" % s["name"])
        seen.add(s["name"].lower())
    return doc


def load_reset_list():
    names = []
    with open(os.path.join(HERE, "reset_cvars.txt"), "r", encoding="utf-8") as f:
        for line in f:
            line = line.strip()
            if line and not line.startswith("#"):
                names.append(line)
    return names


def parse_res(text):
    m = re.match(r"^(\d+)x(\d+)$", text)
    if not m or not (64 <= int(m.group(1)) <= 16384 and 64 <= int(m.group(2)) <= 16384):
        raise SceneError("resolution must look like 1280x720")
    return int(m.group(1)), int(m.group(2))


def shot_name(scene, offset=0):
    """Screenshot name (no extension) of a scene's frame at `offset` from the nominal one."""
    if offset == 0:
        return SHOT_PREFIX + scene
    return "%s%s.f%+d" % (SHOT_PREFIX, scene, offset)


def _video_lines(variant, width, height):
    if variant == "ioql":
        return ["set r_fullscreen 0", "set r_mode -1",
                "set r_customwidth %d" % width, "set r_customheight %d" % height]
    # Quake Live sizes a window with r_windowedMode alone; r_mode and
    # r_customWidth/Height only apply to fullscreen.
    mode = QL_MODES.index((width, height)) if (width, height) in QL_MODES else -1
    return ["set r_fullscreen 0", "set r_windowedMode %d" % mode,
            "set r_windowedWidth %d" % width, "set r_windowedHeight %d" % height]


def _num(v):
    return ("%.3f" % float(v)).rstrip("0").rstrip(".")


def _wait(frames):
    # Quake Live does not clamp `wait`: a negative count stops its command
    # buffer for good (and 0 waits for nothing).
    if not isinstance(frames, int) or not 1 <= frames * WAITS_PER_FRAME <= MAX_WAIT:
        raise SceneError("internal: wait of %r frames" % (frames,))
    return "wait %d" % (frames * WAITS_PER_FRAME)


def _prime_lines(doc, scene):
    # fixedtime makes every frame advance game time by exactly frame_msec. A
    # timescale other than 1 switches off the client's +1/-2 ms drift of its
    # server time offset, whose phase would otherwise depend on the frame the
    # first snapshot arrived in; 1.0001 still truncates to whole-msec server
    # frames. Both are cheat cvars: ioquakelive allows them while disconnected,
    # but a devmap first makes sure Quake Live does too.
    return ["devmap %s" % scene["map"], _wait(doc["load_frames"]),
            "fixedtime %d" % doc["frame_msec"], "timescale 1.0001", _wait(5)]


def _scene_lines(doc, scene, map_loaded, baseline, variant):
    name = scene["name"]
    lines = ["// %s" % scene.get("description", name),
             "echo rendercompare: scene %s" % name]
    if scene.get("map") and not map_loaded:
        lines += _prime_lines(doc, scene)
        map_loaded = True
    if scene.get("map"):
        # Every scene starts a new server so it is independent of the scenes
        # run before it. Disconnecting first matters: a client still connected
        # across a map change gets its first snapshots stamped with the old
        # map's time, which leaks into its clock.
        if map_loaded:
            lines += ["disconnect", _wait(5)]
        # capture.py checks that the client was in the game (a developer-only
        # log line) before the view is placed. Developer prints after that
        # would show on screen.
        if variant == "ioql":
            lines.append("set developer 1")
        lines += ["devmap %s" % scene["map"], _wait(doc["load_frames"]),
                  "echo rendercompare: place %s" % name]
        if variant == "ioql":
            lines.append("set developer 0")
        if scene.get("commands"):
            lines += list(scene["commands"]) + [_wait(15)]
        if scene.get("viewpos") is not None:
            # No centerview: it reads delta_angles from the last snapshot, which
            # still predates the teleport, and would tilt the view.
            x, y, z, yaw = scene["viewpos"]
            lines.append("setviewpos %s %s %s %s" % (_num(x), _num(y), _num(z), _num(yaw)))
    elif map_loaded:
        lines += ["disconnect", _wait(doc["load_frames"])]

    cvars = scene.get("cvars", {})
    for k, v in cvars.items():
        lines.append("set %s \"%s\"" % (k, cvar_value(v, k)))
    if scene.get("vid_restart"):
        lines += ["vid_restart", _wait(15)]

    lines.append("clear")  # notify lines would otherwise show in the shot
    if scene.get("console"):
        lines += ["echo %s" % t for t in CONSOLE_TEXT]
        lines.append("toggleconsole")

    # A burst of shots one frame apart around the nominal frame, so compare.py
    # can line up renderers that read back a different frame. Each screenshot
    # command prints "Wrote ..." as soon as it runs, which would show as a
    # notify line in the following frames; con_noprint keeps it out of the
    # console (the log still gets it) without clearing the console scene's text.
    burst = doc["burst_frames"]
    lines += [_wait(settle_frames(doc, scene) - burst), "set con_noprint 1"]
    for offset in range(-burst, burst + 1):
        lines += ["screenshot %s" % shot_name(name, offset), _wait(1)]
    lines += [_wait(2), "set con_noprint 0"]

    if scene.get("console"):
        lines.append("toggleconsole")
    for k in cvars:
        lines.append("reset %s" % k)
        if k.lower() in baseline:
            lines.append("set %s \"%s\"" % baseline[k.lower()])
    if scene.get("vid_restart"):
        lines += ["vid_restart", _wait(15)]
    return lines


def generate(doc, out_dir, variant, width, height, overrides=None, only=None):
    """Write <out_dir>/rendercompare/*.cfg. Returns the scene names, in run order."""
    if variant not in ("ioql", "ql"):
        raise SceneError("variant must be ioql or ql")
    scenes = doc["scenes"]
    if only:
        wanted = set(n.lower() for n in only)
        unknown = wanted - set(s["name"].lower() for s in scenes)
        if unknown:
            raise SceneError("unknown scene(s): %s" % ", ".join(sorted(unknown)))
        scenes = [s for s in scenes if s["name"].lower() in wanted]

    # Keyed by lower-case name (cvars are case-insensitive), keeping the
    # spelling for output.
    baseline = dict((k.lower(), (k, cvar_value(v, k))) for k, v in doc["baseline"].items())
    for k, v in (overrides or []):
        _name(k, CVAR_RE, "cvar name")
        baseline[k.lower()] = (k, cvar_value(v, k))
    # Quake Live only: the player's settings are saved under a name unique to
    # this generation (writeconfig cuts file names at 63 characters; this one
    # is 39).
    stamp = datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
    saved_cfg = "%s/saved-%s.cfg" % (CFG_DIR, stamp)
    # Named per set, so a newly generated set is never refused. .cfg, not .txt:
    # on a pure server Quake Live only reads .cfg (and a few other) files from
    # folders, which would let the marker be skipped.
    used_cfg = "%s/used-%s.cfg" % (CFG_DIR, stamp)

    cfg_dir = os.path.join(out_dir, CFG_DIR)
    os.makedirs(cfg_dir, exist_ok=True)
    files = []

    def write(fname, header, lines):
        for line in lines:
            if len(line) >= MAX_LINE:
                raise SceneError("internal: a %d-character line for %s" % (len(line), fname))
        with open(os.path.join(cfg_dir, fname), "w", encoding="ascii", newline="\n") as f:
            f.write("// generated by code/tools/rendercompare/gen.py -- %s\n" % header)
            f.write("\n".join(lines) + "\n")

    def emit(fname, lines):
        write(fname, "do not edit", lines)
        files.append(fname)

    resets = load_reset_list()
    for i in range(0, len(resets), 200):
        emit("reset%d.cfg" % (i // 200 + 1), ["reset %s" % n for n in resets[i:i + 200]])

    setup = _video_lines(variant, width, height)
    # The local server's game settings: a player's saved gametype or bot count
    # would change items, teams and what moves in the shots.
    setup += ["set g_gametype 0", "set bot_minplayers 0", "reset fraglimit", "reset timelimit",
              "set cl_autoRecordDemo 0"]
    setup += ["set %s \"%s\"" % kv for kv in baseline.values()]
    # One server frame per client frame; takes effect at the next map load.
    setup.append("set sv_fps %d" % (1000 // doc["frame_msec"]))
    setup += ["vid_restart", _wait(30)]
    emit("setup.cfg", setup)

    map_loaded = False
    for idx, scene in enumerate(scenes, 1):
        lines = _scene_lines(doc, scene, map_loaded, baseline, variant)
        if scene.get("map"):
            map_loaded = True
        emit("s%02d_%s.cfg" % (idx, scene["name"]), lines)

    finish = ["echo rendercompare: all scenes done"]
    if variant == "ioql":
        finish.append("quit")
    else:
        # Put the player's own settings back (saved by body.cfg) and reopen the
        # window with them.
        # sv_fps stays at the scripts' value until the game restarts: the
        # client holds it read-only once a server has sent it. It is not saved.
        finish += ["fixedtime 0", "timescale 1", "disconnect", _wait(5),
                   "exec %s" % saved_cfg, "vid_restart",
                   "echo rendercompare: your settings were loaded back from %s" % saved_cfg]
    emit("finish.cfg", finish)

    # body.cfg is only a chain of execs, so the buffer never holds more than
    # one scene's commands at a time.
    body = ["echo %s %s" % (RUN_MARKER, stamp)]
    if variant == "ql":
        # The console, still open from typing `exec`, closes here; a refused
        # run never gets here and leaves the console open with its message.
        # Save the player's settings before anything changes, then mark this
        # script set as used: condump writes the console, which then holds just
        # one command, to used-<stamp>.cfg (con_noprint keeps condump's own
        # message out of it; con_timestamps 0 keeps a timestamp prefix off the
        # line, which would make it an unknown command), and run.cfg runs that
        # file first. So a second run of the same set refuses to start instead
        # of saving a stale copy of the settings over the good one.
        # appendlogfile keeps the player's own qconsole.log; capture.py
        # --check-log reads from the run marker on.
        body = ["toggleconsole", "set appendlogfile 1", "set logfile 2"] + body + [
            "writeconfig %s" % saved_cfg, "set con_timestamps 0", "clear",
            "echo set rc_go vstr rc_used", "set con_noprint 1", "condump %s" % used_cfg,
            "set con_noprint 0", "clear"]
    body += [_wait(10)] + ["exec %s/%s" % (CFG_DIR, f) for f in files]
    write("body.cfg", "do not edit", body)

    # run.cfg: in Quake Live it is typed into the console; ioquakelive gets it
    # on the command line.
    if variant == "ql":
        run = ["set con_noprint 0",
               "set rc_used \"echo %s\"" % (USED_MESSAGE % (stamp, saved_cfg)),
               "set rc_go \"exec %s/body.cfg\"" % CFG_DIR,
               "exec %s" % used_cfg, "vstr rc_go"]
    else:
        run = ["exec %s/body.cfg" % CFG_DIR]
    write("run.cfg", "exec rendercompare/run.cfg", run)
    return [s["name"] for s in scenes], (saved_cfg if variant == "ql" else None)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("scenes", nargs="?", default=os.path.join(HERE, "scenes.json"))
    ap.add_argument("--out", required=True, help="folder to write rendercompare/ into")
    ap.add_argument("--variant", choices=("ql", "ioql"), default="ql",
                    help="ql: saves and restores the player's config, stays in game; ioql: quits when done")
    ap.add_argument("--res", default="1280x720")
    ap.add_argument("--set", nargs=2, action="append", metavar=("CVAR", "VALUE"), default=[],
                    help="override or add a baseline cvar (repeatable)")
    ap.add_argument("--only", nargs="+", metavar="SCENE", help="generate just these scenes")
    args = ap.parse_args()
    try:
        doc = load_scenes(args.scenes)
        w, h = parse_res(args.res)
        names, saved_cfg = generate(doc, args.out, args.variant, w, h, args.set, args.only)
    except (SceneError, OSError) as e:
        print("gen: %s" % e, file=sys.stderr)
        return 2
    print("wrote %d scenes to %s" % (len(names), os.path.join(args.out, CFG_DIR)))
    for n in names:
        print("  screenshots/%s.tga" % shot_name(n))
    if saved_cfg:
        print("your Quake Live settings will be saved to %s; if a run stops early, enter" % saved_cfg)
        print("  /set con_noprint 0; exec %s; vid_restart" % saved_cfg)
    return 0


if __name__ == "__main__":
    sys.exit(main())
