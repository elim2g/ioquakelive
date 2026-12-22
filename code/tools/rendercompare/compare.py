"""
Compare two folders of screenshots scene by scene.

Files are matched by name without extension; a leading "rc_" is ignored, so
a game's own screenshots folder can be passed directly (only its rc_* files
are used then). For each scene: max and mean absolute difference per channel,
and the share of pixels where any channel differs by more than --tolerance.
Rectangles listed under a scene's "ignore" in the scene file (fractions of
the image: [x, y, width, height]) are left out and drawn blue in the heatmap.

Captures may hold a burst of frames around each scene's nominal one
(<scene>.f-1, <scene>.f+1, ...). Renderers do not all read back the same
frame for a screenshot, so by default one frame offset is chosen for the whole
comparison, the one with the fewest differing pixels over all scenes, and every
scene is compared at that offset. --offset fixes it instead. A chosen offset
other than 0 between two captures of the same renderer is a timing change,
and fails the comparison.

Writes a heatmap per scene plus report.html and report.md to --out, and exits
1 when any scene is missing, unreadable, differs in size, or has more than
--fail-percent of its pixels over the tolerance.

    python compare.py build/rendercompare/opengl2 build/rendercompare/vulkan
"""
import argparse
import html
import json
import math
import operator
import os
import re
import sys
import urllib.parse

import gen
import rcimage

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", "..", ".."))
PREFERENCE = {".tga": 0, ".png": 1, ".jpg": 2, ".jpeg": 2}
FRAME_RE = re.compile(r"^(.+)\.f([+-]\d+)$")


def collect(folder):
    """{scene: {frame offset: path}} for the screenshots in a folder."""
    entries = {}
    files = [f for f in os.listdir(folder) if os.path.splitext(f)[1].lower() in rcimage.IMAGE_EXTS]
    if any(f.lower().startswith("rc_") for f in files):
        files = [f for f in files if f.lower().startswith("rc_")]
    for f in files:
        stem, ext = os.path.splitext(f)
        if stem.lower().startswith("rc_"):
            stem = stem[3:]
        m = FRAME_RE.match(stem)
        name, offset = (m.group(1), int(m.group(2))) if m else (stem, 0)
        frames = entries.setdefault(name.lower(), {})
        old = frames.get(offset)
        if old is None or PREFERENCE[ext.lower()] < PREFERENCE[os.path.splitext(old)[1].lower()]:
            frames[offset] = os.path.join(folder, f)
    return entries


# Heat ramp for differences over the tolerance: red -> yellow -> white, on a
# log scale so a difference of a few levels is already plainly red.
def _heat_tables():
    r, g, b = bytearray(256), bytearray(256), bytearray(256)
    for v in range(1, 256):
        t = math.log(v) / math.log(255)
        r[v] = 255
        g[v] = min(255, int(510 * t))
        b[v] = max(0, min(255, int(510 * t) - 255))
    return bytes(r), bytes(g), bytes(b)


HEAT_R, HEAT_G, HEAT_B = _heat_tables()
DIM = bytes(v * 3 // 10 for v in range(256))


def pixel_rects(width, height, regions):
    """Scene-file ignore regions (fractions) as clipped pixel rectangles."""
    rects = []
    eps = 1e-6
    for x, y, w, h in regions:
        x0, y0 = max(0, int(x * width + eps)), max(0, int(y * height + eps))
        x1 = min(width, int(math.ceil((x + w) * width - eps)))
        y1 = min(height, int(math.ceil((y + h) * height - eps)))
        if x1 > x0 and y1 > y0:
            rects.append((x0, y0, x1, y1))
    return rects


def diff(a, b, width, tolerance, rects=()):
    """Per-channel and per-pixel differences of two equal-sized RGB buffers."""
    chan = bytearray(map(abs, map(operator.sub, a, b)))
    masked = bytearray(len(chan) // 3)
    for x0, y0, x1, y1 in rects:
        for y in range(y0, y1):
            chan[(y * width + x0) * 3:(y * width + x1) * 3] = bytes((x1 - x0) * 3)
            masked[y * width + x0:y * width + x1] = b"\x01" * (x1 - x0)
    pix = bytes(map(max, chan[0::3], chan[1::3], chan[2::3]))
    over = len(pix) - sum(pix.count(v) for v in range(tolerance + 1))
    n_masked = masked.count(1)
    counted = len(pix) - n_masked
    return {
        "max": max(chan) if chan else 0,
        "mean": sum(chan) / (counted * 3) if counted else 0.0,
        "over": over,
        "over_pct": 100.0 * over / counted if counted else 0.0,
        "masked": n_masked,
        "pix": pix,
    }


def heatmap(a, pix, width, tolerance, rects=()):
    """Dimmed grey copy of `a`, with pixels over the tolerance coloured by size."""
    grey = bytes(map(max, a[0::3], a[1::3], a[2::3])).translate(DIM)
    out = bytearray(len(a))
    for chan, table in ((0, HEAT_R), (1, HEAT_G), (2, HEAT_B)):
        out[chan::3] = bytes(table[d] if d > tolerance else g for d, g in zip(pix, grey))
    for x0, y0, x1, y1 in rects:
        for y in range(y0, y1):
            out[(y * width + x0) * 3:(y * width + x1) * 3] = b"\x20\x40\xa0" * (x1 - x0)
    return bytes(out)


def load_scene_info(path):
    """Ignore regions per scene, and the scenes that run without fixedtime (no map)."""
    doc = gen.load_scenes(path)
    ignores = dict((s["name"].lower(), s.get("ignore", [])) for s in doc["scenes"])
    untimed = set(s["name"].lower() for s in doc["scenes"] if not s.get("map"))
    return ignores, untimed


def find_scene_file(explicit, dir_a, dir_b):
    """The scene file to take ignore regions from: --scenes, else the copy a
    capture left next to its screenshots, else the tool's own."""
    if explicit:
        if not os.path.isfile(explicit):
            raise gen.SceneError("scene file not found: %s" % explicit)
        return explicit
    for d in (dir_a, dir_b):
        p = os.path.join(d, "scenes.json")
        if os.path.isfile(p):
            return p
    p = os.path.join(HERE, "scenes.json")
    return p if os.path.isfile(p) else None


class Loader:
    """Reads each image once."""

    def __init__(self):
        self.cache = {}

    def get(self, path):
        if path not in self.cache:
            try:
                self.cache[path] = rcimage.read_image(path)
            except (rcimage.ImageError, OSError) as e:
                self.cache[path] = e
        return self.cache[path]


def _pair(a_frames, b_frames, d):
    """Frames (a, b) with b - a == d, preferring one of them nominal."""
    if 0 in a_frames and d in b_frames:
        return 0, d
    if -d in a_frames and 0 in b_frames:
        return -d, 0
    return None


def survey_offsets(names, a_files, b_files, loader, tolerance, ignores):
    """{scene: {offset: pixels over tolerance}} for every offset the bursts allow."""
    survey = {}
    for n in names:
        if n not in a_files or n not in b_files:
            continue
        survey[n] = {}
        for d in sorted(set(b - a for a in a_files[n] for b in b_files[n])):
            pair = _pair(a_files[n], b_files[n], d)
            if pair is None:
                continue
            ia, ib = loader.get(a_files[n][pair[0]]), loader.get(b_files[n][pair[1]])
            if isinstance(ia, Exception) or isinstance(ib, Exception) or ia[:2] != ib[:2]:
                continue
            rects = pixel_rects(ia[0], ia[1], ignores.get(n, []))
            survey[n][d] = diff(ia[2], ib[2], ia[0], tolerance, rects)["over"]
    return survey


def choose_offset(survey, voters):
    """The offset with the fewest pixels over tolerance summed over the voting
    scenes, among offsets every voting scene has. Returns (offset, totals, excluded)."""
    voting = [n for n in survey if n in voters and survey[n]]
    candidates = set(d for n in voting for d in survey[n])
    totals, excluded = {}, {}
    for d in candidates:
        lacking = [n for n in voting if d not in survey[n]]
        if lacking:
            excluded[d] = lacking[0]
        else:
            totals[d] = sum(survey[n][d] for n in voting)
    if not totals:
        return 0, totals, excluded
    return min(totals, key=lambda d: (totals[d], abs(d))), totals, excluded


def compare(dir_a, dir_b, out_dir, tolerance, fail_pct, write_images=True, ignores=None, offset=None,
            untimed=()):
    """Returns (results, alignment) where alignment describes the frame offset used."""
    a_files, b_files = collect(dir_a), collect(dir_b)
    names = sorted(set(a_files) | set(b_files))
    ignores = ignores or {}
    loader = Loader()
    survey = survey_offsets(names, a_files, b_files, loader, tolerance, ignores)
    # Scenes the scene file names without a map (the menu) run on wall-clock
    # time; they do not vote. Scenes it does not know do.
    voters = set(survey) - set(untimed)
    auto_offset, totals, excluded = choose_offset(survey, voters)
    alignment = {"auto": offset is None, "offset": auto_offset if offset is None else offset,
                 "totals": totals, "excluded": excluded,
                 "voters": sorted(n for n in voters if survey[n])}
    offset = alignment["offset"]
    os.makedirs(out_dir, exist_ok=True)
    results = []
    for name in names:
        r = {"name": name}
        results.append(r)
        if survey.get(name):
            best = min(survey[name], key=lambda d: (survey[name][d], d != offset, abs(d)))
            if survey[name][best] < survey[name].get(offset, float("inf")):
                r["best"] = best
        if name not in a_files or name not in b_files:
            r["status"] = "missing in " + ("A" if name not in a_files else "B")
            continue
        pair = _pair(a_files[name], b_files[name], offset)
        if pair is None:
            r["status"] = "no frame pair at offset %+d" % offset
            continue
        r["frames"] = pair
        r["a"], r["b"] = a_files[name][pair[0]], b_files[name][pair[1]]
        ia, ib = loader.get(r["a"]), loader.get(r["b"])
        if isinstance(ia, Exception) or isinstance(ib, Exception):
            bad = r["a"] if isinstance(ia, Exception) else r["b"]
            r["status"] = "unreadable: %s: %s" % (os.path.basename(bad), ia if isinstance(ia, Exception) else ib)
            continue
        (wa, ha, pa), (wb, hb, pb) = ia, ib
        r["size_a"], r["size_b"] = (wa, ha), (wb, hb)
        if write_images:
            rcimage.write_png(os.path.join(out_dir, "%s_a.png" % name), wa, ha, pa)
            rcimage.write_png(os.path.join(out_dir, "%s_b.png" % name), wb, hb, pb)
        if (wa, ha) != (wb, hb):
            r["status"] = "size mismatch"
            continue
        rects = pixel_rects(wa, ha, ignores.get(name, []))
        d = diff(pa, pb, wa, tolerance, rects)
        r.update((k, d[k]) for k in ("max", "mean", "over", "over_pct", "masked"))
        if write_images:
            rcimage.write_png(os.path.join(out_dir, "%s_diff.png" % name), wa, ha,
                              heatmap(pa, d["pix"], wa, tolerance, rects))
        if d["max"] == 0:
            r["status"] = "identical"
        elif d["over_pct"] <= fail_pct:
            r["status"] = "pass"
        else:
            r["status"] = "FAIL"
    return results, alignment


def is_failure(r):
    return r["status"] not in ("identical", "pass")


def _fmt(r):
    if "max" not in r:
        return "-", "-", "-"
    over = "%.3f%% (%d)" % (r["over_pct"], r["over"])
    if r["masked"]:
        over += ", %d px ignored" % r["masked"]
    return "%d" % r["max"], "%.3f" % r["mean"], over


def _frames(r):
    """Which frames were compared, and the scene's own best offset when it differs."""
    text = "-"
    if "frames" in r:
        text = "A %+d, B %+d" % r["frames"] if r["frames"] != (0, 0) else "nominal"
    if "best" in r:
        text += " (best %+d)" % r["best"]
    return text


def capture_meta(folder):
    p = os.path.join(folder, "capture.json")
    if not os.path.isfile(p):
        return None
    try:
        with open(p, "r", encoding="utf-8") as f:
            m = json.load(f)
        return m if isinstance(m, dict) else None
    except (OSError, ValueError):
        return None


def capture_info(folder):
    m = capture_meta(folder)
    if m is None:
        return "no readable capture.json"
    info = "%s, %s, captured %s" % (m.get("renderer"), "x".join(map(str, m.get("res", []))),
                                     m.get("started", "?"))
    if m.get("failed"):
        info += ", FAILED scenes: %s" % ", ".join(map(str, m["failed"]))
    return info


def offset_notes(alignment, dir_a, dir_b):
    """(warning that fails the comparison or None, [notes])."""
    notes = []
    if alignment["auto"] and not alignment["voters"]:
        notes.append("NOTE: no scene could vote on the frame offset, so nominal frames were compared.")
    if not alignment["auto"] or alignment["offset"] == 0:
        return None, notes
    ma, mb = capture_meta(dir_a), capture_meta(dir_b)
    ra = str((ma or {}).get("renderer") or "").lower()
    rb = str((mb or {}).get("renderer") or "").lower()
    if ra and ra == rb:
        return ("WARNING: both captures are %s, yet frame offset %+d matches best. Captures of one "
                "renderer should line up at 0: animation timing or frame readback has changed (another "
                "driver or present mode can change the readback). Counted as a failure; rerun with "
                "--offset to choose the offset yourself." % (ra, alignment["offset"])), notes
    if not ma or not mb:
        notes.append("NOTE: frame offset %+d was chosen, and %s has no capture.json to say which renderer "
                     "took it. A readback difference cannot be told from a one-frame timing difference; "
                     "against Quake Live, also compare with --offset 0." % (
                         alignment["offset"], "A" if not ma else "B"))
    return None, notes


def write_reports(results, out_dir, dir_a, dir_b, tolerance, fail_pct, alignment, scene_file, warning, notes):
    failing = sum(1 for r in results if is_failure(r))
    failed = failing + (1 if warning else 0)
    align = "frame offset B-A %+d (%s)" % (alignment["offset"], "chosen" if alignment["auto"] else "--offset")
    if alignment["totals"]:
        align += "; pixels over tolerance per offset: %s" % ", ".join(
            "%+d: %d" % (d, alignment["totals"][d]) for d in sorted(alignment["totals"]))
    if alignment["excluded"]:
        align += "; not considered: %s" % ", ".join(
            "%+d (no frame pair for %s)" % (d, n) for d, n in sorted(alignment["excluded"].items()))
    head = ("A: %s (%s)\nB: %s (%s)\n%s\nignore regions from %s\n"
            "tolerance %d per channel, fail above %.3f%% of pixels\n%d scenes, %d failing" % (
                os.path.abspath(dir_a), capture_info(dir_a), os.path.abspath(dir_b), capture_info(dir_b),
                align, scene_file or "(none)", tolerance, fail_pct, len(results), failing))
    if warning:
        head += " (and the frame offset warning below fails the comparison)\n" + warning
    for note in notes:
        head += "\n" + note

    md = ["# Render comparison", "", "```", head, "```", "",
          "| scene | status | frames | max | mean | pixels over tolerance | size A | size B |",
          "|---|---|---|---|---|---|---|---|"]
    for r in results:
        mx, mean, over = _fmt(r)
        md.append("| %s | %s | %s | %s | %s | %s | %s | %s |" % (
            r["name"].replace("|", "\\|"), r["status"].replace("|", "\\|"), _frames(r), mx, mean, over,
            "%dx%d" % r["size_a"] if "size_a" in r else "-",
            "%dx%d" % r["size_b"] if "size_b" in r else "-"))
    md.append("")
    md.append("frames: which burst frames were compared (nominal, or A/B offsets), and a scene's own "
              "best offset when it differs from the one used.")
    md.append("Heatmaps: `<scene>_diff.png` (grey: within tolerance; red to white: larger "
              "differences; blue: ignored).")
    with open(os.path.join(out_dir, "report.md"), "w", encoding="utf-8") as f:
        f.write("\n".join(md) + "\n")

    rows = []
    for r in results:
        mx, mean, over = _fmt(r)
        imgs = ""
        n = r["name"]
        if "size_a" in r:
            cells = ["%s_a.png" % n, "%s_b.png" % n]
            if "max" in r:
                cells.append("%s_diff.png" % n)
            imgs = "".join('<a href="%s"><img src="%s"></a>' % ((html.escape(urllib.parse.quote(c)),) * 2)
                           for c in cells)
        cls = "bad" if is_failure(r) else "ok"
        rows.append('<tr class="%s"><td>%s</td><td>%s</td><td>%s</td><td>%s</td><td>%s</td><td>%s</td>'
                    '<td class="imgs">%s</td></tr>' % (cls, html.escape(n), html.escape(r["status"]),
                                                     html.escape(_frames(r)), mx, mean, over, imgs))
    page = """<!DOCTYPE html>
<html><head><meta charset="utf-8"><title>Render comparison</title><style>
body {{ font-family: sans-serif; background: #1d1d1d; color: #ddd; }}
pre {{ background: #2a2a2a; padding: 8px; white-space: pre-wrap; }}
table {{ border-collapse: collapse; }}
td, th {{ border: 1px solid #444; padding: 4px 8px; vertical-align: top; }}
tr.bad td:nth-child(2) {{ color: #ff6a5a; font-weight: bold; }}
tr.ok td:nth-child(2) {{ color: #7fd67f; }}
td.imgs img {{ width: 320px; margin-right: 4px; }}
</style></head><body>
<h1>Render comparison</h1>
<pre>{head}</pre>
<p>Images: A, B, and the difference (grey: within tolerance; red to white: larger differences; blue: ignored).
Click for full size. Frames: which burst frames were compared, and a scene's own best offset when it differs.</p>
<table><tr><th>scene</th><th>status</th><th>frames</th><th>max</th><th>mean</th><th>pixels over tolerance</th>
<th>A / B / diff</th></tr>
{rows}
</table></body></html>
""".format(head=html.escape(head), rows="\n".join(rows))
    with open(os.path.join(out_dir, "report.html"), "w", encoding="utf-8") as f:
        f.write(page)
    return failed, head


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("a", help="first folder of screenshots (the reference)")
    ap.add_argument("b", help="second folder of screenshots")
    ap.add_argument("--out", default=os.path.join(REPO, "build", "rendercompare", "report"),
                    help="report folder (default: build/rendercompare/report in the repository)")
    ap.add_argument("--tolerance", type=int, default=2,
                    help="per-channel difference treated as equal (0-255, default 2)")
    ap.add_argument("--fail-percent", type=float, default=0.1,
                    help="a scene fails when more than this %% of pixels exceed the tolerance "
                    "(default 0.1)")
    ap.add_argument("--offset", type=int,
                    help="compare A's frame n with B's frame n+OFFSET instead of choosing the "
                    "offset with the fewest differences (0: nominal frames only)")
    ap.add_argument("--no-images", action="store_true", help="numbers only, no PNGs")
    ap.add_argument("--scenes", help="scene file to read ignore regions from (default: the "
                    "scenes.json a capture left in A or B, else the one next to this script)")
    args = ap.parse_args()
    if not 0 <= args.tolerance <= 255:
        ap.error("--tolerance must be 0-255")
    if not 0 <= args.fail_percent <= 100:
        ap.error("--fail-percent must be 0-100")
    for d in (args.a, args.b):
        if not os.path.isdir(d):
            ap.error("not a folder: %s" % d)
    out = os.path.abspath(args.out)
    if out in (os.path.abspath(args.a), os.path.abspath(args.b)):
        ap.error("--out must not be one of the folders being compared")

    try:
        scene_file = find_scene_file(args.scenes, args.a, args.b)
        ignores, untimed = load_scene_info(scene_file) if scene_file else ({}, set())
    except (gen.SceneError, OSError) as e:
        print("compare: %s" % e, file=sys.stderr)
        return 2

    results, alignment = compare(args.a, args.b, out, args.tolerance, args.fail_percent,
                                 not args.no_images, ignores, args.offset, untimed)
    if not results:
        print("compare: no screenshots found", file=sys.stderr)
        return 2
    warning, notes = offset_notes(alignment, args.a, args.b)
    failed, head = write_reports(results, out, args.a, args.b, args.tolerance, args.fail_percent,
                                 alignment, scene_file, warning, notes)

    print(head)
    width = max(len(r["name"]) for r in results)
    print("%-*s  %-16s %-22s %5s %9s  %s" % (width, "scene", "status", "frames", "max", "mean", "over tolerance"))
    for r in results:
        mx, mean, over = _fmt(r)
        print("%-*s  %-16s %-22s %5s %9s  %s" % (width, r["name"], r["status"], _frames(r), mx, mean, over))
    print("report: %s" % os.path.join(out, "report.html"))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
