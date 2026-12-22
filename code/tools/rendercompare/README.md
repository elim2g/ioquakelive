# rendercompare

Screenshot comparison for the renderers. It renders the same scenes, with the
same settings and viewpoints, in two clients and reports the pixels that differ:

- real Quake Live (the reference) against ioquakelive, or
- one ioquakelive renderer against another (`opengl2` against `vulkan`, on
  branches that have the Vulkan renderer).

| File | Purpose |
|---|---|
| `scenes.json` | The scenes: map, viewpoint, cvars, frame counts |
| `gen.py` | Turns a scene file into console scripts both clients can `exec` |
| `capture.py` | Runs ioquakelive over the scenes, checks its log, collects the screenshots |
| `compare.py` | Compares two folders of screenshots, writes heatmaps and a report |
| `rcimage.py` | TGA/PNG reading and PNG writing (standard library only) |
| `reset_cvars.txt` | Cvars reset to their defaults before the scenes run |

Needs Python 3.8 or later and nothing else, except Pillow (`pip install Pillow`)
for comparing JPEG screenshots. The scripts write TGA (`screenshot`), so JPEG
only comes up for screenshots taken some other way.

A full run of the starter set takes about 30 seconds per renderer; comparing
two runs takes about 8 seconds.

Scene files are executable: their maps, commands and cvar values end up in the
game console, in Quake Live with your real config. `gen.py` keeps every value to
a single short command (no `;`, quotes, comments or line breaks, at most 200
characters, so no line reaches the console's 1023-character limit and spills
over). But a scene's `commands` and `cvars` can run any one command or set any
cvar (`bind`, `writeconfig`, ...), so only use scene files you trust.

## Capturing with ioquakelive

```
python code/tools/rendercompare/capture.py --renderer opengl2
python code/tools/rendercompare/capture.py --renderer vulkan
```

The client starts in a window, runs every scene, and quits. The screenshots go
to `build/rendercompare/<renderer>/` (change it with `--out`; the screenshots,
log and notes of an earlier capture there are removed first, and a non-empty
folder that holds no earlier capture is refused): `<scene>.tga` and the frames
around it (see "Frame offsets" below), with the console log (`qconsole.log`),
a copy of the scene file, and `capture.json` (settings, start time, failed
scenes, run time). Do not use the mouse or keyboard on the game window while
it runs.

Options:

- `--res 1280x720`: resolution, the same in both clients.
- `--set CVAR VALUE`: change a setting for every scene, e.g. `--set r_picmip 1`.
  Repeatable.
- `--only SCENE ...`: run some scenes only.
- `--exe PATH`: the client. Defaults to `build/Release/x64/quakelive.x86_64.exe`
  on Windows and `build/release-<os>-<arch>/quakelive.<arch>` elsewhere.
- `--home DIR` / `--keep-home`: the client's home folder. By default a new one
  under `build/rendercompare/`, deleted afterwards, so neither your config nor
  this run's settings carry over in either direction. `DIR` must be a scratch
  folder, since the client overwrites the configs in it: capture.py accepts
  only a new or empty folder or one it made before, and never one inside a
  Quake Live install.
- `--workshop`: mount subscribed Steam Workshop items. Skipped by default so
  that runs are the same on every machine.
- `--timeout SECONDS`: kill the client after this long (default 60 + 20 per
  scene).

capture.py checks the console log. A scene is failed, and its screenshots are
not kept, when its part of the log shows an unknown command, a missing map, a
refused cheat cvar, a view placed before the client was in the game, or a
missing screenshot file. Every scene fails when the client did not run the
requested renderer (it quietly falls back to another one when the requested
renderer will not load). The exit code is 1 then, and when the client had to
be killed. The client's own exit code is only recorded.

The client loads `r_gamma` and its overbright bits into the display's gamma
ramp and only restores it when it quits cleanly. On Windows capture.py saves
the ramps of all displays before the run and writes them back afterwards, also
when the client had to be killed or capture.py is interrupted (Ctrl+C); on
macOS it restores the ColorSync settings after a killed client; on Linux
nothing is restored. It can only put back what it found: if an earlier crash
already left a display brightened, sign out and back in, or restart the
graphics driver (Win+Ctrl+Shift+B), to get the normal ramp back.

## Comparing

```
python code/tools/rendercompare/compare.py build/rendercompare/opengl2 build/rendercompare/vulkan
```

`A` is the reference. For each scene it prints the largest and mean
per-channel difference and the share of pixels where any channel differs by
more than the tolerance, and writes, to `build/rendercompare/report/` (or
`--out`):

- `report.html`: the table, with A, B and the heatmap side by side;
- `report.md`: the same table as Markdown;
- `<scene>_a.png`, `<scene>_b.png`, `<scene>_diff.png`. In the heatmap, pixels
  within the tolerance are a dimmed grey copy of A; differences run from red
  (small) to white (large), on a log scale; ignored regions are blue.

`--tolerance N` (default 2) is the per-channel difference still counted as
equal, and `--fail-percent P` (default 0.1) the share of pixels allowed over
it. The exit code is 1 if any scene fails, is unreadable, differs in size, or
exists on one side only.

Files are matched by name without extension, and a leading `rc_` is ignored:
when a folder holds any `rc_*` files, only those are used. So Quake Live's own
`screenshots` folder can be passed as it is.

Ignore regions come from `--scenes`, else from the scene file a capture copied
into A or B, else from the `scenes.json` next to the script.

### Frame offsets

The renderers do not all read back the same frame for a `screenshot`. Measured
on Windows with an RTX 3090: `vulkan` saves the frame one later than `opengl2`
does, at any frame rate and with or without vsync. Both run the screenshot
before drawing the new frame. vulkan reads its render target, which still
holds the last frame; opengl2 reads the window's back buffer after the buffer
swap, which by all appearances holds the frame before that. Animated textures
and spinning items then differ between the two by one frame's worth of time.

So each scene is captured as a burst: the nominal frame plus `burst_frames`
frames either side (`<scene>.f-1.tga`, `<scene>.f+1.tga`). compare.py tries
every frame offset the bursts allow and uses, for all scenes, the one with the
fewest differing pixels overall (scenes the scene file lists without a map,
which run on wall-clock time, do not vote). The report header shows the offset, the totals, and any
offset left out because a scene lacks the frames for it; the `frames` column
shows which frames each scene was compared at, and a scene's own best offset
when it differs. `--offset N` sets the offset instead (`--offset 0`: nominal
frames only).

This cannot tell a readback difference from a real one-frame timing change in
the game or a renderer. When both captures name the same renderer, a chosen
offset other than 0 is reported as a warning and counted as a failure (on
another machine, a different driver or present mode can also move opengl2's
readback). When a side has no `capture.json`, as with Quake Live's own
screenshots, a non-zero offset only gets a note: compare again with
`--offset 0` to see what the nominal frames look like.

## Capturing the Quake Live side

Quake Live has to be run by hand. Its home folder, where it reads configs and
writes screenshots, is the Steam account folder inside the install:

```
C:\Program Files (x86)\Steam\steamapps\common\Quake Live\<steam id>\baseq3\
```

(`<steam id>` is a long number; use the folder of the account you play on.)

The scripts change many settings, and Quake Live writes its config whenever a
saved setting changes, not only when it quits; Steam may also sync that file.
The scripts therefore save your settings (`writeconfig`) before changing
anything and load them back at the end, but keep a backup of your own too.

1. Quit Quake Live. Copy `qzconfig.cfg`, `repconfig.cfg` and `qconsole.log`
   (if any) from the folder above to a new, dated folder; never copy over an
   earlier backup, which may be the only good one after an interrupted run.
   Delete any `rc_*.tga` in its `screenshots` folder, so that a run that stops
   early cannot leave older shots to be compared.
2. Generate the scripts and copy them over:

   ```
   python code/tools/rendercompare/gen.py --variant ql --out build/rendercompare/ql-scripts
   ```

   then copy the folder `build\rendercompare\ql-scripts\rendercompare` into the
   `baseq3` folder above (giving `...\baseq3\rendercompare\run.cfg`). Use the
   same `--res` and `--set` options as for the ioquakelive capture. gen.py
   prints the name of the file your settings will be saved to,
   `rendercompare/saved-<date>-<time>.cfg`; note it.

   A generated set runs once. When it starts it saves your settings and marks
   itself as used (`rendercompare/used-<date>-<time>.cfg`); running it again
   only prints a message, which also gives that set's recovery command.
   Generate and copy a new set for every run. If a run stopped early, recover
   your settings first, as below, and only then run the new set: otherwise the
   new set would save the scripts' settings as yours.
3. For this session, clear Quake Live's launch options in Steam (Properties,
   General) and move `autoexec.cfg` out of the `baseq3` folder: both run before
   the scripts and could change settings the scripts do not reset. To keep
   Workshop items out of the picture as ioquakelive does, set the launch
   options to `+set fs_skipWorkshop 1`; otherwise capture ioquakelive with
   `--workshop`.
4. Start Quake Live and wait for the main menu; do not join a game first (a
   menu scene before the first map would show the match). Run it in a window,
   or at a resolution, narrower than about 6000 pixels: Quake Live's `condump`,
   which marks the set as used, crashes the game with very wide consoles. Set
   `com_allowConsole 1` for the run (the scripts close the console with
   `toggleconsole`), open the console and enter the command below; with
   `cl_allowConsoleChat 1`, start it and the console commands further down
   with `/`:

   ```
   exec rendercompare/run.cfg
   ```

   The console closes, and the scripts turn on `logfile 2` (appending to
   `qconsole.log`), save your settings to the `saved-...cfg` file and mark the
   set as used. Then the scenes run: a resolution change, the menu, then a map
   load for each scene. Leave the mouse and
   keyboard alone until the game returns to the menu with your own settings
   back (about 40 seconds) and the console shows
   `rendercompare: your settings were loaded back from ...`.

   If a run stops early, first get your settings back: open the console and
   enter `/set con_noprint 0; exec rendercompare/saved-<date>-<time>.cfg;
   vid_restart`, which loads the settings saved when the run started (or put
   the backup from step 1 back while Quake Live is closed). Use it only after a
   run that stopped early: after a finished run it would undo later changes.
   If the console instead shows `rendercompare: this script set (...) already
   ran`, the set was used before and nothing was changed; it shows the same
   recovery command.
5. Check the run's log for problems:

   ```
   python code/tools/rendercompare/capture.py --check-log "C:\Program Files (x86)\Steam\steamapps\common\Quake Live\<steam id>\baseq3\qconsole.log"
   ```

   Pass the same `--scenes` and `--only` as to gen.py. It reads the log from
   the last run's start line on and prints that line: check that its
   `<date>-<time>` matches the `saved-...cfg` name gen.py printed (otherwise it
   is checking an older run). It lists unknown commands, missing maps,
   refused cvars, missing screenshots and settings that could not be saved or
   loaded back. If it reports `Couldn't write` or `couldn't exec` for the
   `saved-...cfg` file, your settings were not saved or not restored: quit
   Quake Live and put the step-1 backup back.
6. Quit Quake Live (`sv_fps`, `logfile` and `appendlogfile`, which are not
   saved, stay changed until then).
   Check your settings; if anything is off, put the backup back. Restore
   `autoexec.cfg` and the launch options. Once you are sure your settings are
   right, delete the `rendercompare` folder from `baseq3`; it holds the saved
   copy of your settings until then.
7. Compare, with Quake Live as the reference. Copy the `rc_*.tga` files from
   Quake Live's `screenshots` folder to, say, `build/rendercompare/ql`, then:

   ```
   python code/tools/rendercompare/compare.py build/rendercompare/ql build/rendercompare/opengl2
   ```

   (The Quake Live `screenshots` folder itself can also be passed as `A`.)

Quake Live's captures are always windowed, and Quake Live drops the overbright
bits in a window unless its colour correction is on, so they can look different
from Quake Live in fullscreen.

Expected differences against Quake Live, whatever the renderer: the mouse
pointer in the menu scene (Quake Live draws it wherever the mouse was).

## How the scenes are made repeatable

Two captures with the same renderer give identical images (checked with
`--tolerance 0` over several runs of each renderer). What makes that so:

- Every scene disconnects and starts a new server with `devmap`, so it comes
  out the same whichever scenes ran before it (or with `--only`). Staying
  connected across the map change would not do: the first snapshots of the new
  map carry the old map's time, and that leaks into the client's clock.
- `fixedtime` makes every frame advance game time by exactly `frame_msec`, so a
  screenshot taken a fixed number of frames after the load always shows the
  same game time, whatever the real frame rate.
- `sv_fps` is set to `1000 / frame_msec`, so the server also advances one
  frame per client frame. The client's clock is set from the first snapshot it
  gets; with server and client frames in step, that gives the same clock
  whichever frame the snapshot arrives in, as long as it takes the same number
  of frames to get there.
- `timescale 1.0001` turns off the client's ±1-2 ms drift of its server clock,
  whose phase would otherwise depend on that frame. It has a side effect:
  snapshots go out every second server frame, not every frame.
- Before the scenes run, every renderer, cgame and console cvar is `reset` to
  its default (`reset_cvars.txt`), and ioquakelive is started with `+safe`, so
  it reads no saved config or `autoexec.cfg` (it would otherwise find the ones
  in a Quake Live install). Then the scene file's `baseline` is applied. The
  baseline pins the image-affecting cvars whose defaults differ between the
  clients (`r_picmip`, `r_lodBias`, `r_gamma`, overbright bits, ...) and turns
  off opengl2's own lighting extras (`r_hdr`, `r_normalMapping`, ...), which
  Quake Live does not have.
- `clear` empties the console before the scene settles, so no notify lines
  show. During the burst, `con_noprint 1` keeps each screenshot's
  `Wrote ...` line out of the console (it still goes to the log) without
  wiping the console scene's text.

Not covered: 2D shaders (HUD, console background, menu art) run on wall-clock
time, not game time, so an animated one can differ between runs. The menu
scene runs before `fixedtime` is set. The console's blinking cursor runs on
time spent before `fixedtime` took hold; the console scene ignores it, and the
build version string next to it. That second rectangle is sized for widths
from 640 pixels up; the console font has a fixed pixel size, so at a narrower
resolution the version string sticks out of it.

## Scene file

```json
{
  "frame_msec": 8,
  "load_frames": 200,
  "settle_frames": 150,
  "menu_frames": 60,
  "burst_frames": 1,
  "baseline": {"cg_draw2D": "0", "cg_drawGun": "0", "sensitivity": "0", "r_gamma": "1"},
  "scenes": [
    {"name": "menu"},
    {"name": "corridor", "map": "campgrounds", "viewpos": [-1600, -320, 152, 0]},
    {"name": "hud", "map": "campgrounds", "viewpos": [-1600, -320, 152, 0],
     "commands": ["team free"], "cvars": {"cg_draw2D": "1"}, "settle_frames": 450},
    {"name": "console", "map": "bloodrun", "viewpos": [96, -40, 24, 225],
     "console": true, "ignore": [[0.0, 0.47, 0.03, 0.03]]}
  ]
}
```

All `*_frames` values count client frames (the scripts emit `wait` twice that,
as the engine runs its command buffer twice per frame).

- `description`: a comment.
- `frame_msec`: game time per frame (must divide 1000).
- `load_frames`: frames to wait after a map load (or a `disconnect`) before the
  view is placed. capture.py fails the scene if the client was not in the game
  by then.
- `settle_frames`: frames between placing the view and the nominal screenshot.
  `menu_frames` is the same for scenes without a map.
- `burst_frames`: extra frames captured on each side of the nominal one. Every
  scene's settle frames must be more than this.
- `baseline`: cvars set for every scene. Keep `r_gamma` at 1.

Per scene:

- `name`: letters, digits, `_` and `-`. The screenshot is `rc_<name>.tga`.
- `description`: a comment in the generated script.
- `map`: a map from `pak00.pk3`. Without one, the scene shows the main menu.
- `viewpos`: `[x, y, z, yaw]`, passed to `setviewpos`. The pitch is always
  level. You join as a spectator, and the teleport pushes you forward a little
  before you stop, so the camera ends up slightly ahead of the point given (the
  same way in both clients). Spawn points (`info_player_deathmatch` in the
  map's entities) make good viewpoints.
- `commands`: console commands run after the load, before `setviewpos`
  (`team free` to join the game rather than spectate). A `wait` among them
  needs a count from 1 to 200000 (a bare `wait` is fine): Quake Live never
  resumes after a negative count, and a huge one waits for weeks.
- `cvars`: set for this scene only, after the map has loaded, and restored
  afterwards. Cvars only read at map load or cgame start (including server
  `g_*` cvars) do not take effect there; put those in `baseline`.
- `vid_restart`: `true` if the scene's renderer cvars only take effect after one.
- `console`: `true` to take the shot with the console open and fixed text in it.
- `ignore`: rectangles left out of the comparison, as `[x, y, width, height]`
  fractions of the image.
- `settle_frames`: overrides the file's value.

Unknown keys are refused, so a misspelt one does not silently fall back to a
default.

## Limitations

- Quake Live 1069's `condump` overflows a fixed buffer when the console line is
  more than about 1000 characters, which happens at a window or screen width of
  about 6156 pixels or more (at the default `con_scale` 0.5), and the game is
  terminated. The set is then already marked as used. Keep Quake Live narrower
  than that for the run.
- The Quake Live procedure rests on Quake Live 1069 having the same commands
  and cvars that ioquakelive reconstructs (`devmap`, `setviewpos`, `fixedtime`,
  `timescale`, `reset`, `clear`, `writeconfig`, `screenshot <name>`, `condump`,
  `toggleconsole`, `vstr`, `exec`, `con_noprint`, `con_timestamps`, `logfile`,
  `appendlogfile`, `r_windowedMode`). They are all in its binaries, but it has
  not been run end to end against Quake Live yet. If Quake Live ignores
  `sv_fps` or `timescale` for a listen server, its captures are still valid
  but may vary by a few milliseconds of animation from run to run.
- The window size in Quake Live is set with `r_windowedMode` (or
  `r_windowedWidth`/`r_windowedHeight` for sizes not in the mode list) plus a
  `vid_restart`. If its screenshots come out a different size, set the window
  size in its options by hand and run again; `compare.py` reports the sizes.
- Only static views: no moving players or projectiles. Fixed demo frames would
  be the way to cover those.
- A client that has never run from its folder may stop at its first-time setup
  dialog; capture.py then times out and says so. Run the client once by hand.
- capture.py checks that the client loaded the requested renderer library, so
  it does not work with a build that has its renderer built in.
