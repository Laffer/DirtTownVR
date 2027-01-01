# Dirt Town VR - development notes and changelog

(The user guide is README.md. This file is the history of the mod, oldest first.)

dirttown.exe statically links SDL3 with SDL's dynapi enabled, so SDL3_DYNAMIC_API
can point at a DLL that supplies the SDL function table. This build supplies the
real SDL (SDL3_real.dll) with logging wrappers around the SDL_GPU calls. The game
files are not modified and nothing is injected.

## Build (Windows, Visual Studio 2022 + CMake)
    cmake -S . -B build -A x64
    cmake --build build --config Release
Output: build\Release\vrprobe.dll and build\Release\SDL3_real.dll (keep together).
Copy both to a folder of your choice.

## Run
Steam launch options for Dirt Town (no space before &&):
    cmd /c "set SDL3_DYNAMIC_API=C:\path\to\vrprobe.dll&& %command%"
If a "Couldn't load an overriding SDL library" box appears, the path is wrong or
SDL3_real.dll is missing. If it says "Using a newer SDL build might help", the
game's SDL is newer than 3.4.0: bump GIT_TAG in CMakeLists.txt.

Optional: to compare D3D12 vs Vulkan, add  set SDL_GPU_DRIVER=vulkan&&  before %command%.

## What to do
1. Start the game, get into a ride/gameplay (not just menus), play ~20 seconds.
2. Press F9 once while in 3D gameplay (traces the next frame), and once more in a menu.
3. Quit. Send back, from the folder with vrprobe.dll:
     vrprobe.log
     vrprobe_frame_1.txt, vrprobe_frame_2.txt
That is enough to pick the scene pass, the depth target and the camera matrices.

## What stage 2 will do (not in this build)
Record each frame's SDL_GPU commands, replay the 3D scene pass twice with
per-eye view/projection patched into the uniform data, and hand the eye textures
to OpenXR (head tracking, stereo). Written against the log from stage 1.


## Stage 2a: stereo preview (side by side in the game window)
What the traces showed (Dirt Town Demo, D3D12, 3840x2160):
- Each pass starts by pushing a 1744-byte scene-constants block (vertex + fragment slot 0).
- floats 0..15  : camera-relative view-projection M (column-major, reversed-Z infinite, near 0.05,
                  vertical FOV 80 deg, aspect 16:9). Column 3 is the translation column.
- floats 48..63 : camera rotation (view); floats 64..66: camera world position.
- Geometry is camera-relative, so moving the eye only needs a translation change.
- Each draw also pushes a 240-byte block: floats 0..15 = a BAKED MVP (= M * Model, verified exactly on
  real trace data), floats 16..31 = the camera-relative model matrix. The vertex shader evidently uses
  the baked MVP, so the shim shifts column 3 of every per-draw MVP by the same clip-space delta as M
  (only when M * Model == MVP holds, otherwise the block is left alone).
- Patched: scene-sized colour passes only (not the shadow pass, not the 256x256 probe passes).
  The camera position in the 1744 block is shifted only in full-screen post passes (no depth target).
- Each game frame is rendered for one eye (even frames left, odd frames right). The final image is
  redirected into per-eye textures and both are blitted side by side into the swapchain.

Hotkeys (in game): F10 stereo on/off, F11 swap eyes, hold PgUp/PgDn to change IPD (doubles about every 0.4 s), 
F9 trace one frame. On a flat screen 64 mm is subtle: hold PgUp until ~400 mm to see clear left/right differences.
Check vrprobe.log: frame summaries should show "stereo: eye=N camera_blocks=~19 draw_blocks=~1000+".
If draw_blocks is 0, the per-draw relation did not validate; send a new log and F9 trace.

What to look for:
- Left and right halves should show the same scene with slight horizontal parallax (near objects shift more).
- No parallax on some objects (flat looking): they use another path (instancing or skinned meshes); tell me which.
- Shadows or lighting jumping between eyes, ghosting or smeared edges: temporal effects (TAA / motion blur)
  are fed alternating eyes. Tell me which and I will neutralise them.
- Because eyes alternate, each eye updates at half the game frame rate. This is a preview, not final VR.

Not in this build: head tracking, OpenXR output, asymmetric headset FOV, game-side culling for wide FOV.


## Stage 2b: OpenXR output with head tracking (SteamVR)
New in this build: vrxr.cpp (OpenXR + D3D12 bridge) and cmake/patch_sdl_vr.cmake (adds SDLVR_D3D12_GetDevice /
GetQueue / GetTextureResource exports to SDL3_real.dll so the shim can reach SDL_GPU's D3D12 objects).

Rebuild from a clean build folder (SDL must be re-fetched and patched, and the OpenXR loader is fetched):
    rmdir /s /q build
    cmake -S . -B build -A x64
    cmake --build build --config Release
Copy vrprobe.dll and SDL3_real.dll (both new) to your folder, run launch.bat as before.

Setup: SteamVR must be the active OpenXR runtime (SteamVR > Settings > OpenXR > "Set SteamVR as OpenXR runtime"),
headset running (SBoys3 driver as usual). Start the game with SteamVR already up. vrprobe.log should show:
    xr: OpenXR bridge initialised ...
    OpenXR runtime: SteamVR/OpenXR ...      OpenXR session running
    OpenXR eye 0 swapchain ... / eye 1 ...
Hotkeys with the headset on: F7 recenter, PgUp/PgDn world scale (head movement / IPD relative to the world). Everything else as before (the desktop window keeps showing the side-by-side preview).

How it works: each game frame renders one eye (alternating). The head pose for that eye replaces the game's camera
rotation (relative to the recentered pose) and shifts the eye position; a symmetric frustum covering the headset's
field of view replaces the game's projection (reversed-Z infinite, same near plane). The finished eye image is copied
on SDL's own D3D12 queue into the OpenXR swapchain; both latest eye images are submitted every frame with the poses
they were rendered at, so the compositor reprojects them.

Known limits: eyes update at half the headset rate (alternate-eye rendering); the game culls with its own forward
frustum, so turning your head far from the game's view direction shows missing objects; the UI/HUD is drawn into
the eye images; the game renders at your window/desktop resolution.
Send back vrprobe.log (and say what you see in the headset).

## Stage 3a: UI panel + mouse cursor in the headset
The game draws its menus/HUD (ImGui) in the final swapchain pass. In headset mode that pass is now redirected into
its own cleared texture and shown as a floating panel (world-fixed in front of the recentered head, premultiplied
alpha), instead of being stretched over the whole eye image. The OS mouse cursor is not part of the rendered image,
so a small arrow is drawn as a second panel at the cursor's position over the UI. Move the real mouse on your desktop
as usual; clicks go to the game window.
Hotkeys: F7 recenter (also repositions the panel), F5 / F6 make the UI panel smaller / larger.
Defaults: 1.5 m away, 1.8 m wide. The desktop mirror window still shows the side-by-side scene without the UI.
log: "xr ui: ui_passes=1" per frame summary; "OpenXR ui swapchain ..." and "OpenXR cursor swapchain ..." at start.

## Culling
The game culls on the CPU with its own forward camera, so objects outside that cone are missing when you look away.
The game has a "Cab field of view" setting; set it as wide as it allows (the headset frustum is applied on top).

## Settings, options panel and fixes (v3)

`vrprobe.ini` is created next to `vrprobe.dll` on first run (edit it, or use the in-VR panel).

| Key | Default | Meaning |
|---|---|---|
| `recenter_key` | `F7` | head-tracking recenter. Any `F1..F24`, a letter/digit, `Num0..Num9`, or a hex VK like `0x24` (Home). Can also be rebound in the panel. |
| `panel_key` | `F4` | opens/closes the VR options panel (closing saves) |
| `pitch_offset_deg` | `0` | extra pitch, + = look up |
| `height_offset_m` | `0` | raise/lower the eye |
| `dual_eye` | `1` | render BOTH eyes every game frame (right eye = replay of the recorded scene passes). 0 = old alternate-frame mode |
| `cursor_mode` | `0` | 0 = auto-hide (shown only while the mouse moves and the game is not capturing it), 1 = always, 2 = never |
| `cursor_hide_s` | `2.5` | idle seconds before the cursor hides in auto mode |
| `mirror` | `1` | desktop window while in the headset: 0 = nothing, 1 = current eye (cheap), 2 = side by side |
| `force_immediate` | `1` | present the desktop window without vsync (the headset already paces the game) |

Panel (F4): numpad 8/2 select, 4/6 change, 5 = action (NumLock on).

Performance notes: the game renders one eye per frame (alternate-frame), at the window's resolution per eye. The biggest lever is the
game's own resolution setting (e.g. 2560x1440 instead of 3840x2160). `vrprobe.log` prints `perf:` lines (game fps, headset wait).

Culling: the game culls with its own forward camera, so the headset can see areas it did not draw when you turn far from the car's heading.

### Both eyes every frame (v4)
The game's scene-sized render passes are recorded while the left eye renders, then replayed with the right-eye camera at the
game's final blit, so both eyes come from the same head pose each frame (no more per-eye one-frame mismatch). It roughly doubles
GPU work. If the right eye looks wrong, set `dual_eye=0` (or toggle "Both eyes every frame" in the F4 panel) and send `vrprobe.log`;
the `dual eye:` lines show what was recorded.

### v5: right eye replayed right after each pass
Each recorded scene pass is replayed for the right eye immediately after the left-eye pass ends (so dynamic buffers such as animation data
still hold what that pass used). The right eye renders into its own copies ("twins", ~150-250 MB GPU memory) of the render targets the
scene passes draw into. `pitch_level` now defaults to 0 (mouse up/down rotates the view); large (23 KB) lighting uniform blocks are recorded too.

### v6: first person on foot
Press the tilde key (`fp_key`, `0xC0` = backtick/tilde on a US layout; rebind it in the F4 panel, "First person key") to move the eye from the chase camera
to the character's head and hide the character mesh. Tune with `fp_head_m` (eye height above the character origin, default 1.6), `fp_forward_m`, `fp_pitch_deg`, `fp_hide_radius_m` (also in the panel).
It assumes the chase camera's distance to the character is stored at float 27 of the camera block; `vrprobe.log` prints `first person:` lines to check this.
There is no command-line FOV option in the game (that `-FoV` string in the exe is just instruction bytes).
`vrprobe.log` also logs `input:` lines showing how the game reads the mouse (needed for a possible head-coupled camera).

v6.1: the character is now found from the draw data (model origin on the camera's forward axis, then tracked) instead of the camera-distance guess; `fp detect:` log lines show what was found.

### v6.2: head-coupled camera (experimental, F4 panel item "Head-coupled camera", off by default)
The game culls with its own camera, so objects pop out when you turn your head. With this on, vrprobe feeds synthetic mouse movement to the game so its camera follows your head
(the headset then only renders the small remaining difference). The first time you enable it, it calibrates the mouse sensitivity (view wobbles ~1 s, keep the mouse still) and stores
`couple_k_yaw` / `couple_k_pitch` in vrprobe.ini (delete them to recalibrate). If the game ignores injected mouse movement the log says so and it switches itself off.
Turning it off unwinds the injected rotation. Watch for `couple:` lines in vrprobe.log.

### v6.3
- First person: the character is now found from its skinned draws (the ones that push a 5120-byte bone palette), tracked in world space so it no longer pops out when you move the mouse; only skinned parts are hidden (shadow stays). `fp detect:` log lines show the result.
- Head coupling has a dead zone (`couple_deadzone_deg`, default 25, also in the F4 panel): the game camera only follows head turns beyond it. Note that walking direction is relative to the game camera, so coupled turns also steer you.
- `cab_fov` in the game's settings does not affect culling here (confirmed by testing); `-FoV` does not exist.

### v7.0
- **Tabbed F4 panel:** numpad 1/3 switch tabs (View, First person, Head coupling, UI & input); 8/2 select, 4/6 change, 5 action. It reopens on the last tab used.
- **Auto-recenter at start:** when the headset first tracks, a large 5 s countdown is shown in front of you, then the view is recentered once. Pressing the recenter key during the countdown recenters at once. Option + countdown length in the "UI & input" tab (`auto_recenter`, `auto_recenter_s` in vrprobe.ini).
- **First person:** detection now looks at chest height above the model origin (so it works with a level view) and falls back to any skinned draw ahead of the camera. **Pitch overflow:** when the game's camera pitch limit stops you looking up, the extra mouse movement is added as extra pitch in the headset view (and used up first when you look back down).
- **Head coupling:** the mouse sensitivity is now kept per camera mode (on foot / mid / far) and corrected while you play, instead of one calibration. "Recalibrate mouse sensitivity" in the Head coupling tab redoes the calibration. `couple:` log lines now show the mode, sensitivities, injected rotation, and the game camera position (to check for sideways shift).

### v7.1
Build fix for MSVC (Windows `min` macro clash in the panel tab code). No other changes.

### v8.0
- **Head coupling no longer rolls the horizon in third person.** The injected game-camera rotation is now removed exactly as the game applies it (yaw about the world up axis, pitch about the camera's own right axis), and the game's turn is measured the same way. The mouse sensitivity for pitch is kept within +-15% of the calibrated value.
- **First person is suspended inside vehicles** (camera parameter f[27] above 6 for ~10 frames) and resumes by itself when you are back on foot, if it was on before. The log prints `first person: suspended/resumed`. The panel shows "PAUSED IN VEHICLE".
- **First person key default is now 0xDC** (`fp_key` in vrprobe.ini overrides it; existing ini files keep their value).
- **New panel look** to match the game's menus: paper sheet on a clipboard, ink rules, red stamp tabs, hand-circled selection, checkboxes, key caps, and a job-ticket countdown with an emptying ring. Drawn with GDI+ (links gdiplus). Uses Bahnschrift and Consolas if present (falls back to Segoe UI / Courier New).

### v8.1
- **Head coupling now only runs where it can work:** first person and the vehicle / cab cameras. On foot in third person the game camera orbits the character, so it is switched off there (the injected rotation is unwound when you leave a coupled view). The setting stays on in the panel.
- **Calibration** waits until a coupled view is active and retries every ~10 s if the game did not respond (menus, pause) instead of switching head coupling off.
- **First person vehicle detection is faster and more reliable.** It suspends on any of: camera parameter f[27] above 6 for 4 frames, camera more than 8 m from the tracked character for 4 frames, or the character not drawn for 30 frames. It resumes when you are on foot again and the character is found near the camera. Log lines: `vehicle: entered/left (reason ...)`.
- **First person default eye height is 1.80 m** (`fp_head_m`; an existing vrprobe.ini keeps its own value, change it in the panel).
- **Panel:** tab keys are numpad 7 / 9; new "SimHub" tab; the selection is a hand-drawn red box with a margin arrow (no overlap with the text); the countdown number is no longer clipped.
- **SimHub motion output.** vrprobe sends the Dirt Town external-sim packet (speed, yaw/pitch/roll, surge/sway/heave) to 127.0.0.1:30777 at ~100 Hz. Motion is only sent while you are in a vehicle (derived from the game camera pose, smoothed; ramps in/out over 0.5 s); on foot the packets carry zeros and "user not in control". The definition (`simhub/Dirt Town.simdef`, icon) is copied next to vrprobe.dll by the build and registered with SimHub at game start (`%LocalAppData%\SimHub\ExternalSims\Registrations\...simlink`). In SimHub choose the "Dirt Town" game. Options (SimHub tab, vrprobe.ini): `simhub_on`, `simhub_port`, `simhub_smooth_ms`. `simhub:` log lines show the values while driving.

### v8.2
- **SimHub motion in any vehicle view, including third person.** The character is now tracked all the time (detection only; it is hidden only in first person). You count as "in a vehicle" when the camera parameter f[27] is above 6, the camera is more than 8 m from the character, or the character has not been drawn for ~30 frames; you are back on foot when f[27] is normal and the character is found next to the camera. SimHub motion follows this, so it is off only while walking (first or third person). `vehicle:` log lines show which signal fired.
- **Head-coupling debug trace:** `vrprobe_couple_trace.csv` (next to vrprobe.log) records one line per frame while your head is near or past the dead zone and for ~1.5 s afterwards: head angles, target, injected pixels, injected rotation before/after, the rotation the game actually applied, real mouse pixels, sensitivities, and cumulative observed / injected / real-mouse rotation per segment. Turn your head past the dead zone a few times in yaw and in pitch (in first person and in a cab), then send the CSV and vrprobe.log.

### v8.3
- **Head coupling: fixed the jump past the dead zone.** The mouse sensitivity was saved to vrprobe.ini rounded to 3 decimals (0.0024 -> 0.002), so every session started ~20% off (and pitch could never adapt to the right value). It is now saved with 7 decimals, together with the per-mode values (`couple_k0/1/2_yaw/pitch`). Old rounded values are detected and discarded, so the first run recalibrates once (the view wobbles for a second, keep the mouse still).
- **Game delay compensated:** the game applies injected mouse movement ~0.8 frames late; the injected rotation is now removed with that delay (`couple_lag_frames`, default 0.8) and the live sensitivity tracking uses the same delay.
- **Countdown number is centred on the ring** (the digits are outlined and their bounding box is centred).
- The head-coupling debug trace (`vrprobe_couple_trace.csv`) stays on.

### v8.4
- **Head-coupling calibration made robust.** The v8.3 log showed a calibration where the game's pitch limit cut the 42 deg test pulse short (pitch measured 2.6x too small), which left the vertical head-coupling wrong for the whole session. Now: a small ~11 deg pulse, started only after the camera mode has been steady for ~2.5 s; discarded and retried if you move the mouse (>15 px) or the camera mode changes; implausible results are rejected; and a pitch value that disagrees with yaw (they are equal, opposite sign, in this game) is replaced by the yaw value. Pitch adaptation is clamped relative to yaw. Saved sensitivities whose pitch/yaw ratio is implausible are discarded on load (so your current ini recalibrates once).
- **Vehicle detection:** "camera far from the character" now needs 9 m for 6 frames, and the character search prefers closer candidates, to avoid false vehicle detections (which also switch SimHub motion on) when first person is off.

### v8.5
- **Head-coupling trace extended** (`vrprobe_couple_trace.csv`): new columns `game_heading/elev/roll_deg` (game camera including the injected rotation), `base_heading/elev/roll_deg` (the same with the injection removed, which is what the headset view is built from) and the game camera position `cam_x/y/z`. With a perfect compensation the base values stay constant while the vehicle stands still, whatever your head does, so any change in them (including roll) is the error. Test: stand still in a vehicle and look up, down, left and right a few times, then send the CSV and vrprobe.log.

## v8.6

- **Head-coupling timing fix (pitch "unwanted movement")**: logs show the game turns the camera ~2.0 frames after the injected mouse movement
  (yaw and pitch); the compensation assumed 0.8. It now keeps a history of the injected rotation and removes the value from 2.0 frames ago
  (interpolated), so the scene stays locked to the head during fast moves. The same delay is used when adapting the sensitivity.
  ini: `couple_delay_frames` (default 2.0; replaces the old `couple_lag_frames`, which is ignored).
- **Loading screen**: when the game stops delivering frames for 250 ms (level load, hitch) a watchdog thread keeps the headset alive with a
  head-locked "JOB TICKET - LOADING" panel on black and hands over when the game renders again. It never touches the headset while the game
  is inside its own frame calls. Switch: View tab -> "Loading screen" (ini `loading_screen`). It cannot cover the time before the OpenXR
  session exists (the very first start-up seconds).

## v8.7

- **Head coupling axes** (Head coupling tab, ini `couple_axes`): "Both" (default) or "Horizontal only". Horizontal only keeps the game camera
  from ever pitching, so the vertical jolt past the dead zone is gone; the cost is possible culling when looking far up/down.
- Trace (`vrprobe_couple_trace.csv`) gains `nblk` and per camera block (up to 4, last complete frame): FOV term f[5], chase parameter f[27],
  raw heading and elevation, to check whether all camera blocks of a frame agree.

## v8.8

- Defaults: head coupling axes = Horizontal only, world scale = 1.0. A one-time `settings_rev` migration resets both once, so values saved
  by earlier versions do not override the new defaults (change them afterwards as usual).
- Head coupling dead zone is fixed at 0 degrees; the panel row and the `couple_deadzone_deg` ini key are gone.
- Loading screen: large "LOADING..." with a small "DIRT TOWN" label and the turning ring, readable at a glance in the headset.

## v0.8.9 (version numbering is now 0.x.y)

- **Head coupling in third person** (on foot and vehicle chase). The game camera orbits a pivot when turned, so the mod learns the orbit
  radius per camera mode from how far the camera swings sideways per radian of injected turn (log: `couple: camera orbit radius ...`) and swings
  the eye back around the pivot. On-foot third person is horizontal only whatever the axes setting says. It needs a second of turning to learn the
  radius; expect some slide until then. The same correction also removes the few-cm camera shift seen in the cab.
- **Vehicle camera smoothing** (SimHub tab: "Vehicle camera smoothing" + "Camera smoothing amount", ini `cam_smooth` default off, `cam_smooth_ms`
  default 120): low-pass on pitch, roll and camera height of the game camera inside vehicles; heading stays direct. SimHub still gets the raw motion.
- Recenter screen: "JOB TICKET" header and "NO. 01" removed.

## v0.8.10

- Fix: with the game's menu open (cursor visible, no camera-look mode) head coupling no longer injects mouse movement, so the menu cursor stays put
  and options can be selected in the cockpit (and now in third person). Coupling pauses with the camera rotation held, and resumes when the menu
  closes (log: `couple: menu open, head coupling paused`). Injected mouse events also carry the real cursor position now.

## v0.8.11

  Inside a vehicle the mod looks for a rigid, uniformly scaled cab part near the camera (dominant orientation among near draws, then tracks it
  frame to frame) and uses its pose as the vehicle pose: the camera is moved to follow the vehicle exactly (orientation and position), relative to a
  ~1.5 s average of where the camera sits in the vehicle, so fast camera shake is removed while slow drift stays. The part's pose comes from the
  previous frames (linear prediction), because its draws come after the camera. If no stable part is found it falls back to the game camera.
  Log lines: `cab lock: reference part found ...` / `reference part lost`. Experimental; the reference pick is a heuristic.
- Vehicle camera smoothing removed.
- Head-coupled camera is on by default (one-time `settings_rev` reset).

## v0.8.12

- Cockpit lock: the older orbit swing-back is faded out as the lock takes over (it was applied on top of the lock, double-correcting horizontal head turns);
  the reference part's position is no longer extrapolated; part tracking is stricter (position within 6 cm, scale within 0.5 %).
- Cockpit lock row moved to the First person tab.
- Trace gains `lock_use, lock_ang_deg, lock_dx/dy/dz` (correction the lock applied) and `ref_tx/ty/tz` (tracked part, camera-relative).

## v0.8.13

- Cockpit lock is orientation only now (the reference part's position is one frame old, its 1-3 mm noise showed as wobble at cab distances); the orbit
  swing-back is back at full strength with it.
- On-foot third person: the eye is swung back around the tracked character (exact pivot) instead of the learned orbit radius, which wandered between
  5 and 14 m. The learned radius (vehicle views) is clamped to 0-15 m.

## v0.8.14

- **Render scale** (View tab, 50-150 %, 5 % steps, `render_scale_pct`): the mod reports a scaled swapchain / pixel size to the game, so the game
  renders at that size (the game runs at 3840x2160 per eye by default, so 70-80 % saves a lot of GPU time). Press numpad 5 on the row to apply it
  live (the mod sends the game a window pixel-size event); a `*` after the value means "saved, not applied yet". If the game does not react (the
  scene is still rendered at the old size) the mod falls back to 100 % and logs why. Above 100 % is experimental. 100 % behaves exactly as before.
- **Motion controls (Valve Index)**: squeeze the grip inside a vehicle and tilt the controller: forward/back tilt = stick Y, roll = stick X
  (left hand = left stick, right hand = right stick); releasing the grip centres the stick. The neutral pose is where you squeezed. The mod attaches a
  virtual SDL gamepad ("Dirt Town VR controllers") when the controllers first track, so the game sees a normal pad. Triggers = LT/RT, right A/B =
  pad A/B, left A/B = pad X/Y, thumbsticks = pad sticks (when not tilting), stick click = pad stick click (sent as a short pulse after a quick press,
  never during a hold gesture), grip = shoulder button when not driving. Motion tab: on/off, tilt for full stick, dead zone, invert, swap hands.
- **Hold gestures** (controllers or gamepad): both stick clicks for `gesture_hold_s` (2 s) toggle the VR menu, the left stick click alone recenters.
  With the menu open the controllers navigate it (stick = select/change, triggers = previous/next tab, A = action).
  (A physical gamepad's stick clicks still also reach the game; only the Index clicks are held back.)
- **Bindings tab**: recenter key, VR panel key, first person key, gesture hold time, keybind hint. **Motion tab**: the motion controls.
- **Keybind hint**: a floating panel listing the bindings for 20 s (`keybind_hint_s`) after the start-up countdown (`keybind_hint`).
- Recenter key default is F8 (a saved F7 is moved to F8 once); F8 world-scale reset and F12 IPD reset are gone. The countdown is 8 s (saved 5 s moved once).
- World scale changes in 0.05 steps (it was a 5 % multiplication, which never came back to exactly 1.00).
- Log lines: `game: SDL_OpenGamepad`, `gamepad: the game read N axes ...` (shows whether the game polls the pad), `controllers: ...`.
- First person key moved to the Bindings tab; UI & input tab lost the recenter key row (also on Bindings).

### Launching from Steam instead of launch.bat

launch.bat only sets `SDL3_DYNAMIC_API` and starts the game. The same works as a Steam launch option (Properties > Launch options):

    cmd /c "set SDL3_DYNAMIC_API=C:\path\to\build\Release\vrprobe.dll&& %command%"

No space before `&&`. `SDL3_real.dll` must stay next to `vrprobe.dll`. A wrong path just starts the game flat (launch.bat checks and tells you).

## v0.8.15

- Removed: the Index motion controls (tilt-to-stick, virtual gamepad, Motion tab) and the keybind hint after the countdown (settings `motion_*`, `pad_sticks`, `keybind_hint*` are gone; the v0.8.14 notes about them no longer apply).
- **Gamepad navigation of the VR menu**: hold both stick clicks (`gesture_hold_s`, 2 s) to open it; D-pad or left stick = select / change, A = action, LB / RB = previous / next tab, B = close and save.
  While the menu is open the game gets no gamepad input. Holding the left stick click alone recenters.
- Recenter key default is F7 again (a saved F8 from v0.8.14 is moved back once). The 8 s countdown and the other v0.8.14 changes stay.

## v0.8.16

- **Gamepad gestures changed**: hold LB + RB for `gesture_hold_s` (2 s) to open / close the VR menu, hold LB alone to recenter (not while the menu is open).
  Stick clicks are no longer used. (A real gamepad's LB / RB still also reach the game while you hold them with the menu closed.)
- **Look-down assist** (Head tab, `look_down_assist`, `look_down_deg`): in vehicles the game camera follows your head pitch, but only the part of
  a downward pitch beyond the threshold (default 20 deg), starting smoothly from zero, so the area behind the vehicle is no longer culled when you look down.
  Normal head movement is untouched and the head coupling axes setting stays "horizontal only". Not used on foot or in on-foot first person.

## v0.8.17

- Look-down assist fix: it was limited to the mid / far chase cameras, but the vehicle third-person view is camera mode 0 in this game, so it never ran.
  It now applies whenever you are in a vehicle (not on foot).

## v0.8.2

(Version numbering restarts here: v0.8.2, v0.8.3 ... v0.8.9, then v0.9.0; it continues after the old v0.8.17.)

- **Pitch swing-back** (Head tab, `pitch_swingback_pct`, default 100 %): when the look-down assist (or any pitch coupling) turns the vehicle chase camera, the camera orbits the vehicle;
  the eye is now moved back to where the camera would have been, so you see a head tilt in place instead of the camera moving. Radius = the camera's own distance (f[27]).
  Tune it if the eye drifts; 0 % = off.

## v0.8.3

- Removed the look-down assist and the pitch swing-back (and their Head tab rows / ini keys); head coupling behaves as in v0.8.15 again.
- Loading screen header reads "DIRT TOWN VR".

## v0.8.4

- New: **Cockpit position lock (sway)** on the First person tab (ini `cab_pos_pct`, 0-100 %, default 0). In cockpit view the eye is held at the camera's slow-average spot relative to a rigid cab part, so the cab no longer shifts around your head. It works together with the rotation lock ("Cockpit camera lock to vehicle", `cab_lock_pct`); either can be used alone. Only active inside a vehicle.
- Removed the FOV hunter: the "FOV HUNT" text in the VR menu stats line, its memory scan code, and the `hunt_fov` / `cull_fov_deg` ini keys.
- The couple trace columns `lock_dx/dy/dz` now show the position correction applied (metres, camera space).

## v0.8.5

- Cockpit position lock (sway) now defaults to 100 % (existing saved settings are moved to 100 % once).
- Removed the rotation lock ("Cockpit camera lock to vehicle", `cab_lock_pct`): in the cockpit the game camera is already fixed to the cab, so it had almost nothing to correct.
- `vrprobe.log` now says why the cockpit lock is on or off whenever that changes (`cab lock: off (not in a vehicle)`, `searching for the cab reference part`, `ACTIVE`, ...), with the frame number.
- The VR menu shows "DIRT TOWN VR v0.8.5 - MOD BY LAFFER" (v0.8.6: moved to the right end of the stats line).

## v0.8.6

- The version / author text in the VR menu moved to the right end of the FPS stats line (it was clipped by the panel frame at the bottom).
- The couple trace column `lock_use` works again (it showed 0 in v0.8.5 although the position lock was active).

## v0.8.7

- SimHub motion now comes from the vehicle only, not from the camera: yaw, pitch, roll and the acceleration directions are read from the cab part the position lock tracks, so mouse look (or anything that turns the camera) no longer moves the motion data. The reference is taken when the part is found (camera at its default view), and again every time it is found anew.
- In third person (no cab part visible) the motion values are held at their last cockpit values, so the camera orbit does not move the rig. Needs the position lock above 0 %; with it at 0 % the old camera-based values are used.

## v0.8.8

- SimHub tab: "EXPERIMENTAL" warning. SimHub motion output is now off by default (existing settings are switched off once; turn it on again on the SimHub tab).
- Experiment, logging only: in third person inside a vehicle the mod groups the rigid draws 1.5-12 m from the camera by orientation and writes a summary to `vrprobe.log` every 240 frames (`third person parts: ...`, one line per group, with a "vehicle body candidate" marker and whether a group is axis aligned like scenery). Two new trace columns `tp_body_n`, `tp_body_dist` show the candidate per frame. This checks whether the vehicle can be tracked in third person; it does not change the motion output.

## v0.8.9

- Removed "Level camera pitch" (View tab, `pitch_level`). At 100 % it cancelled the game camera's tilt, so the third-person mouse orbit moved the camera without turning the view and the game culled in a different direction than you looked. The game camera's pitch now always applies; "Pitch offset" stays. Any saved `pitch_level` is ignored.
- SimHub tab: "Motion smoothing" (20-500 ms, step 10) and "SimHub UDP port" can now be changed in the menu; new "View switch smoothing" (`simhub_ramp_s`, 0.1-3 s, default 0.8 s): after switching between cockpit and third person the output eases to the new values, and in third person speed and attitude are held while the accelerations fade to zero.
- SimHub speed and acceleration in the cockpit now come from the cab part's world position instead of the camera, so turning the camera (mouse, head coupling) does not produce motion.
- Log: `headset FOV eye N: ...` whenever the runtime FOV changes, and `game camera FOV: ...` every 1800 frames. The third-person vehicle search (logging only) now covers 1.5-25 m and is centred on the camera's orbit radius.

## v0.9.0

- SimHub now receives the **vehicle**: `VehicleName` and `VehicleId` (truck / loaders / hauler / dozer) so SimHub can switch the motion profile by vehicle. The packet grew from 83 to 467 bytes and `simhub/Dirt Town.simdef` is replaced by the new definition (telemetry signature changed): **copy the new `.simdef` where SimHub reads it again (or restart the game once so the mod re-registers it) and restart SimHub**.
- (v0.9.0 only) Detection from the cockpit FOV; replaced in v0.9.1 by a manual choice.
- The vehicle is only recognised in the cockpit view; after entering in third person the vehicle fields stay empty until you have been in the cockpit view for a moment. The SimHub tab has a new row "Vehicle for SimHub profile": Auto / Truck / Loaders / Hauler / Dozer (a manual choice always wins).
- The log says `vehicle detected: <name> (cockpit FOV ..)`.

## v0.9.1

- Removed the automatic vehicle detection from the cockpit FOV (and the `vehicle_fov_*` ini keys). The SimHub tab row "Vehicle for SimHub profile" is a manual choice (Not set / Truck / Loaders / Hauler / Dozer); with "Not set" the vehicle fields in the SimHub packet stay empty.
- Experiment, logging only: while you are in a vehicle, `vrprobe.log` gets `hud:` lines (every 240 frames, and every 30 frames for the first 150 frames after entering): the clip rectangles (x, y, w, h) of the game's UI windows with their draw and index counts. Enter each vehicle once with the HUD visible and send the log: if the panel rectangles differ per vehicle they can be used to recognise the vehicle, also in third person.

## v0.9.2

- **Vehicle detection from the HUD panel** (replaces the manual-only choice): the panel in the bottom-left corner has a different size per vehicle (dozer 627x167, loaders 400x167, hauler 385x133 at 3840x2160, scaled to the render size, tolerance 6 px); no panel = truck. The result must hold for about a second and works in the cockpit and in third person. "Vehicle for SimHub profile" is now Auto (default) / Truck / Loaders / Hauler / Dozer; a manual choice always wins. The log says `vehicle detected: <name> (HUD panel WxH)`. The `hud:` logging is removed.
- **Mouse motion block**: press **F1** (rebindable on the Bindings tab, "Mouse block key") to block the real mouse's motion and wheel in the game. Mouse buttons still work, head coupling and gamepads are unaffected, the key is not passed to the game, menus with a visible cursor still get the mouse. The block only acts in the vehicle cockpit view (the mouse stays active in third person and on foot) and is off at every start; the log says `mouse motion block: ON/OFF`.
- **Buttons tab** (new): bind any button of a gamepad, joystick, wheel or button box to VR menu, recenter, first person, or mouse block. Press 5 on the row, then press the button (hold several for a chord; Esc cancels; 4 clears the binding). Each binding has its own **hold time** (Instant to 10 s, default Instant). Without a binding the built-in gamepad gestures stay: LB+RB held 2 s = VR menu, LB held 2 s = recenter (their hold time can be changed too). The old shared "Controller hold time" row is gone. Saved as `bindN_dev`, `bindN_btn`, `bindN_hold_s` and `mouse_block_key` in the ini.
- Tabs: "First person" is shown as "1st person" to make room for the new tab.

## v0.9.3

- Mouse block now starts **off** at every launch and only acts in the vehicle cockpit view; the mouse stays active in third person and on foot.
- Joystick / button bindings: the mod starts SDL's joystick subsystem itself if the game has not, reads buttons while the window is not focused (VR), and refreshes the joystick state each frame. The log lists `joysticks found: N` with each device's name and button count.

## v0.9.4

- **Third person SimHub motion (experimental):** instead of holding the values, the vehicle's position is taken from the point the third person camera orbits around (camera position + view direction x the learned orbit radius). Speed and the surge / sway / heave accelerations come from that point; yaw follows the direction of travel (it is kept while reversing), pitch follows the slope, roll stays 0. SimHub tab, new row "Third person motion (experimental)" (`simhub_tp_track`, default Off from v0.9.5: the orbit radius estimate is too unstable and orbiting the camera leaks violent motion); Off = the old behaviour (values held). Needs the orbit radius to be learned first (orbit the camera with the mouse a little); until then values are held. Swinging the camera with the mouse may leak a little motion; the log line is `simhub (third person): ...`.
- Button bindings: buttons that are already held (latching switches) when you start a capture are ignored, so the capture works with panels such as the WinWing; up to **128 buttons** per device are read (was 64).

## v0.9.5

- **Third person SimHub motion reworked:** the vehicle's movement is now measured from its own moving parts (rigid draws matched frame to frame; scenery is static, the vehicle's parts share one displacement), so orbiting the camera with the mouse no longer produces motion. Speed and accelerations come from that position; yaw follows the direction of travel (kept while reversing), pitch follows the slope, roll is 0. The orbit-radius method of v0.9.4 (which gave violent values when the camera was moved) is gone.
- "Third person motion (experimental)" is **Off by default** (one-time reset of the saved setting); switch it on in the SimHub tab to test. Log: `third person tracking: N rigid draws, M moving, K agree, displacement ... m/frame` and `simhub (third person): ...`.
- No more `Dirt Town.simdef not found` message in the log.

## v0.9.6

- **Third person pitch and roll:** now measured from the rotation of the vehicle's tracked parts (the vehicle's up axis starts level and is turned by the parts' frame-to-frame rotation, with a slow ~40 s pull back toward level against drift and slope starts). Roll is no longer 0. Yaw still follows the direction of travel.
- "Third person motion (experimental)" is **On by default** for new settings (if you switched it off in v0.9.5 it stays off: set the row to On in the SimHub tab).
- SimHub tab: the Status line no longer overlaps the experimental warning (it sits under the warning text).

## v0.9.7

- **Third person SimHub motion is switched off completely** (the menu row and the `simhub_tp_track` setting are gone): in third person the values are held and the accelerations fade to zero, as in v0.8.9. The tracking code stays in the mod but is not used.
- Third person pitch and roll from the parts' rotation (v0.9.6) removed: the values drifted to +-30..45 degrees. Third person is back to speed and accelerations from the moving parts, yaw from the direction of travel, pitch from the slope of the path, roll 0.
- SimHub tab: a live line shows the pitch, roll (degrees) and speed that are being sent to SimHub (updated several times a second while the tab is open; it only moves while SimHub output is on and you are in a vehicle).

## v0.9.8

- **Launcher / setup program `DirtTownVR.exe`** (new, built by the same CMake step; source `src/launcher.cpp`): finds the game through Steam, installs the mod files into the game folder, shows a checklist (game, mod files, SteamVR installed / running, SteamVR as the OpenXR runtime), edits the keybinds in `vrprobe.ini` (recenter, VR menu, first person, mouse block) and launches the game with the mod. Drawn with GDI+ in the paper-and-ink look of the game's menus.
- Log hint when SteamVR keeps the session in the "synchronized" state (never visible/focused): `OpenXR: SteamVR has not shown the game in the headset ...` after 6 s.
- New user guide in `README.md`; the version history is in `CHANGELOG.md`.

## v0.9.9

- Launcher: layout fixed (the buttons overlapped the keybinds and the controller note). The window is taller and the keybinds follow the checklist.

## v0.9.10

- Launcher: **UNINSTALL** button (removes the mod files from the game folder, optionally settings and logs); **FORCE** toggle that starts the game with SteamVR as the OpenXR runtime (`XR_RUNTIME_JSON`), on by default.
- "Mouse block" renamed to "Mouse block while driving" (VR menu, launcher, README).
- Startup log prints the real recenter and VR menu keys instead of the old F7 text.

## v0.9.11
- Launcher: new COLLECT LOGS button. Zips vrprobe.log, the trace, vrprobe.ini, SteamVR's vrcompositor.txt and vrserver.txt and an info.txt (runtime, SteamVR state) to the desktop.

## v0.9.12
- vrprobe.log now lists the OpenXR API layers (loader enumeration, registry manifests with enabled/disabled, XR_API_LAYER_PATH / XR_ENABLE_API_LAYERS / XR_RUNTIME_JSON env vars).
- COLLECT LOGS info.txt lists registered OpenXR API layers.

## v0.9.13
- Fixed foveated rendering (variable rate shading, tier 2 GPUs): new Foveated tab with sharp zone, blend zone, strength and centre offset. Off by default. The patched SDL (v3) gets a command-buffer hook that applies a shading-rate image to the game's depth-tested scene passes (both eyes, including the replayed right eye).
- Eye gaze logging for a later tracked version: XR_EXT_eye_gaze_interaction is enabled when offered, and the log shows `OpenXR gaze:` lines (support, live yaw/pitch).
- vrprobe.log now has a hardware block: CPU, RAM, Windows build, GPU name / VRAM / driver, VRS tier.
- vrprobe.log: `eyes:` line with each eye's position, eye separation (mm), angle between the eyes (cant) and view yaw / pitch, logged at start and when they change. For diagnosing double vision (e.g. with Pimax Play).
- Launcher: "INSTALL" is now "INSTALL AND UPDATE".
- Note: SDL3_real.dll must be rebuilt (the SDL patch changed); the build does this automatically.

## v0.9.14
- Image dump: Shift + the key left of 1 (tilde / section sign, any layout) saves the left and right eye images (half size PNG) and a text file with the eye poses, FOV and frustum numbers next to `vrprobe.log` (`vrprobe_dump_*`). COLLECT LOGS adds the newest 12 dump files. The same key with Shift held no longer toggles first person.

## v0.9.15
- Launcher: the MOD FILES check shows the installed mod version (read from vrprobe.dll) and warns when the package is a different version. vrprobe.dll carries a `VRPROBE_VERSION=` marker for this.
- New View tab option "Match headset projection" (off by default, `match_headset_fov`): renders each eye with the headset's own asymmetric frustum and submits exactly that FOV. Aimed at the double vision seen on Pimax Play (aapvr driver) when the SteamVR dashboard is closed.
- Menu: "Foveation status" renamed "Foveated status".

## v0.9.16
- Launcher: MATCH HEADSET PROJECTION switch ("Use if you have double vision in-game.") that sets `match_headset_fov` in vrprobe.ini. The window is a little taller to fit it.

## v0.9.17
- Foveated: new **Tracked** mode. Each eye has its own shading-rate image that follows the eye-tracker gaze (smoothed), updated in place every frame. Falls back to the fixed centre when no gaze data. Fixed centre now follows the optical axis. Gaze is located in LOCAL space with automatic head-relative correction; state changes are logged.
- Menu: mouse cursor, clickable tabs/rows/buttons/checkboxes, arrows beside adjustable values, wheel adjusts the row under the cursor.
- Foveated: **Show foveated zones (debug)** option. Draws a per-eye overlay exactly on each eye image: green = full detail, yellow = middle rate, orange/red = outer rate, white rings at the zone borders and a white cross at the centre. It follows your gaze in Tracked mode. The Eye tracking row was folded into the status row (shows live gaze angles while tracking).

## v0.9.18
- Tracked foveation: fixed the horizontal flip. The runtime reports the gaze with its forward axis reversed, so only that axis is corrected now (left/right are left alone).
- Foveated zones debug overlay is much more transparent: the sharp area is clear, the zones are a light tint and the borders are thin faint rings. It is drawn directly over the scene and under the VR menu and the game UI layers.

## v0.9.19
- Loading screen shows a random short flavour phrase (33 of them, digging and dirt racing humour) instead of the fixed line. A new one is picked each time a loading starts.
- **Experimental OpenVR backend.** Instead of OpenXR the mod can talk to SteamVR through OpenVR (`backend_openvr=1` in vrprobe.ini, or the new USE OPENVR INSTEAD OF OPENXR switch in the launcher). Eye images go to the compositor with the pose they were rendered at; the game UI, VR menu, mouse cursor and loading screen are SteamVR overlays. Use it when the OpenXR session never leaves "synchronized". Limits: no eye tracking (tracked foveation falls back to the fixed centre) and no foveation debug overlay. Needs `openvr_api.dll` next to vrprobe.dll (INSTALL AND UPDATE copies it); if it is missing or OpenVR cannot start, the mod falls back to OpenXR and logs why. The launcher window is a little taller to fit the new switch.

## v0.9.20
- OpenVR backend: the F4 menu, the mouse cursor and the loading screen now go to SteamVR as GPU textures that are refreshed every frame (they were sent as raw images and the menu could stay stuck on the old auto-recenter countdown ticket). Overlay errors are logged.
- Launcher: the OpenVR switch is marked EXPERIMENTAL and lists what is broken or missing in that mode.
- **Comfort vignette** (new Comfort tab, formerly Head): Off / Dynamic / Always, strength 10-100 %. Dynamic follows the turning rate of the game camera (from 8 deg/s, full at 60 deg/s), fast in and slow out. Drawn as one soft-edged layer per eye under the UI and menu. OpenXR only.
- **Dynamic resolution:** keeps the game at the headset's refresh rate by stepping the render scale (5 %, or 10 % when far behind) between a minimum and your Render scale setting, with cooldowns and a lock after a step up that backfires. The runtime's refresh period is now read from both backends.
- **Rig integration:** SimHub *Motion strength* and *Tilt limit* (soft limit) settings, the session is flagged paused while the VR menu is open, and a 12 s *Rig test sweep* from the menu.
- **Launcher: UPDATE LOG.** A button at the top right opens a separate, scrollable window (mouse wheel, scrollbar, arrow / PgUp / PgDn / Home / End keys) that lists what changed in every version, newest first, with the version number as the heading. It reads CHANGELOG.md from the launcher's folder (the build copies it there).
- **Force feedback diagnostics (for a future FFB joystick feature).** vrprobe.log now lists, for every joystick, its USB id, axes, hats and whether it offers force feedback, and records what the game itself does with joysticks: opens, raw axis reads, rumble and haptic (force feedback) effect calls (first 25 of each kind, then every 500th). A `joyaxis` line is logged whenever a stick axis moves, with the time, whether you are in a vehicle and the cab speed, so stick input can be matched to digging. Capped at 3000 lines; `diag_joy=0` in vrprobe.ini turns the axis log off.

## v0.9.21
- Comfort vignette: fixed it never appearing. Its fade timer stalled in Always mode (and in Dynamic mode it needed a faster turn than most vehicles make), so the strength stayed at zero. Dynamic now starts at 8 deg/s and is full at 60 deg/s. The log says `vignette: on / off` when it changes.
- SimHub tab: shorter row labels (Motion strength, Tilt limit, Rig test sweep) so the text no longer runs into the buttons and values.
- **Administrator check.** vrprobe.log now records whether the game, Steam and SteamVR processes run as administrator when VR starts, and warns when the levels differ (a mismatch can stop an app from connecting to SteamVR properly). It also reads dirttown.exe's Windows Compatibility settings and logs whether "Run this program as an administrator" is set and whether fullscreen optimizations are disabled. The launcher's info file (COLLECT LOGS) has the same checks.
- The launcher program is now called `DirtTown vr launcher.exe` (it was DirtTownVR.exe). Its saved settings file keeps the name DirtTownVR.ini, so the remembered game folder carries over. Delete the old DirtTownVR.exe if it is still in your folder.

## v0.9.22
- Launcher: the MOD FILES check no longer reports "OK" when the mod is only next to the launcher and not in the game folder. It now shows a red "Not installed in the game folder yet" line, and the VR READY stamp follows it.

## v0.9.23
- New: screenshot hotkey (default **Print Screen**, rebindable in the launcher KEYBINDS and in the VR menu, Bindings tab; `screenshot_key` in vrprobe.ini). Saves one PNG with both eye images side by side (left | right) into the `screenshots` folder next to the mod, at half size by default (`screenshot_size_pct` 100 / 50 / 25). If the VR menu is open it is saved as a second PNG (`_menu`). A short beep confirms; the path is written to vrprobe.log. The key is not passed on to the game.
- VR menu, SimHub tab: fixed the info text (status, experimental note, live values) overlapping the last rows now that the tab has eight rows. The rows are tighter and the three info lines sit below them.

## v0.9.24
- Fixed blocky up/down mouse movement: the mouse delivers whole counts that do not line up with the 90 Hz frames, so the vertical view moved in uneven steps (about a third of the frames did not move at all while the mouse was moving). The counts are now collected and handed to the game spread over the next frames (nothing is lost). New VR menu row, Comfort tab: **Mouse smoothing** (default 25 ms, 0 = off; `mouse_smooth_ms`). Horizontal movement is smoothed the same way.

## v0.9.25
- Fixed the mouse not working in the game's own menus since v0.9.24: mouse smoothing now only applies while the mouse looks around (cursor hidden), not while the menu cursor is visible.
- Release layout: only `DirtTown vr launcher.exe` and `CHANGELOG.md` in the root folder, the mod files are in the `mod` subfolder.

## v0.9.26
- Fixed blocky up/down looking when walking in first person: when the game stops the camera from tilting further up (its chase camera cannot go below the ground), the mod adds the extra tilt itself, but it updated in steps every third frame. The extra tilt is now eased in every frame.
- Mouse smoothing is off by default again (it did not help with this; it can still be switched on in the Comfort tab).

## v0.9.27
- Launcher: new **INSTALL SIMHUB DEFINITION** button. It asks where to copy `Dirt Town.simdef` and `icon.jpg` (opens at SimHub's `ExternalSims` folder when it exists). Noted in the launcher and README: the SimHub profiles are placeholders and vehicle detection only works on demo content.

## v0.9.28
- Fixed a small positional drift when turning the head in the cockpit with head coupling on: the game turns its camera about a point about 10 cm behind the eye, so the view slid about 10 cm sideways/forward at 70 degrees. That swing is now cancelled like it already was in the other camera modes.

## v0.9.29
- Fixed the view sliding after head turns in the cockpit with head coupling on. The cab position lock learned the eye spot from the game camera, which itself swings about 10 cm when the head coupling turns it, so the lock fought the swing correction: every head turn slid the view up to 6 cm and it crept back over about 1.5 s. The lock now learns the corrected eye spot.
- New **Cockpit rotation lock** (1st person tab, on by default, `cab_rot_lock`). In the cockpit the view rotation now comes from the cab itself (the same cab part the position lock tracks) instead of from the game camera. The game camera is still turned by the head coupling, but only so the game draws what you look at; errors and lag in the coupling (up to 2 degrees during fast head turns) no longer turn the world. The cab stays fixed around you and the outside moves with the vehicle. Real mouse look in the cab is followed within a few frames. Switch it off to get the old behaviour. The log says `cab rotation lock: ACTIVE` when it acts.
- The cab lock now drops a reference part that stops turning with the rest of the cab (a lever or wheel) and searches again.

## v0.9.30
- Fixed a snap in the cockpit view when looking about 90 degrees to the side. The cab lock followed one cab part; the game stops drawing parts that are behind its camera, so the part was lost, and finding it again re-calibrated the lock with a visible jump (every few seconds while looking sideways). The lock now follows the whole cab: every part that turns with it is remembered with its place in the cab, and the cab pose is taken from all the parts that are drawn. Losing some of them no longer matters. The log says `cab lock: N cab parts known`.

## v0.9.32
- Fixed the vehicle stuttering in the cockpit while it turns (with the cockpit rotation lock). The game moves the vehicle in uneven steps from frame to frame (a repeating 3-frame pattern at 90 Hz, e.g. 0.35, 0.35, 0.24 degrees of turn). The lock predicted each frame's cab pose from the two frames before, so those uneven steps became a small shake of the cab against the view. The cab pose is no longer predicted: it is kept relative to the game camera and carried into the new frame by the game camera itself, which moves exactly with the cab. The position lock does the same.
- The cab pose is now the average of all visible cab parts, each with its own small tilt against the cab, instead of being taken from the best-matching part (which changed while turning).
- vrprobe_couple_trace.csv: new columns for the measured and used cab heading / elevation, the number of cab parts seen, the final view heading / elevation and whether the rotation lock acted.

## v0.9.33
- Fixed short view jumps (6 to 40 degrees for a few frames) in the cockpit with the rotation lock. The game stops turning its cockpit camera at about 91 degrees of head yaw, and right after the VR menu closes the head coupling catches up a large turn; in both cases the mod's estimate of the game camera was wrong by many degrees for a few frames, and the view followed it. When the game camera disagrees with the measured cab by more than 1 degree, the measured cab pose is now used for that frame. In normal driving the two agree within about 0.2 degrees, so this only acts on real jumps. The log counts these frames (`cab lock: game camera jumped against the cab in N frames`).
- The slow camera-in-cab average no longer learns while the head is turned more than 5 degrees, so a stuck coupling estimate cannot slowly turn the view.
- Checked with the v0.9.32 trace: the cab lock stayed on for the whole drive, the cab moved against the view by about 0.001 degrees per frame (median), and the view turned exactly with the game's own steps.

## v0.9.34
- Fixed small view jumps (0.7 to 1.8 degrees) with the head turned past about 80 degrees in the cockpit. They came from the head coupling re-tuning its estimate of the game's mouse sensitivity while you play: its estimate of the turn already applied then jumped by 1 to 1.5 degrees in one frame, while the game camera kept moving smoothly. For 8 frames after such a change the cab lock now takes the view from the measured cab. The jump guard also acts from 0.6 degrees (was 1 degree); in normal driving the camera and the measured cab agree within about 0.36 degrees.
- Checked with the v0.9.33 trace: in the parked hauler the view stayed within 0.1 degrees per frame of the cab (99 % of frames), also with the head past 80 degrees; the large jumps at 90 degrees and after closing the menu are gone.

## v0.9.35
- **Frame timing.** The mod now measures where each frame's time goes: the game thread's CPU time (with the parts spent in SDL's swapchain acquire, SDL's submit, the mod's right-eye replay and the mod's end of frame), and the GPU's own start and finish times (D3D12 timestamps on the game's queue, converted to the CPU clock). vrprobe.log gets a `timing:` line next to each `perf:` line with averages, maxima, the number of frames over the headset's frame budget and missed headset frames, and a verdict: GPU-bound, CPU-bound, at the limit or headroom.
- New file `vrprobe_perf.csv` (next to vrprobe.log): one row per frame with all these times, the number of patched draws, the right-eye replay size, head yaw and whether you are in a vehicle, so stutters can be matched to what was on screen. COLLECT LOGS in the launcher adds it to the zip; Uninstall removes it with the other logs.

## v0.9.36
- Timing: the mod's hand-off of each frame to SteamVR is now split up, because the v0.9.35 log showed the game thread waiting 6 to 10 ms there every frame (and never in xrWaitFrame, so the frames were always late on SteamVR's schedule). vrprobe.log gets a second `timing:` line with the average and maximum time in each step (swapchain acquire and wait, waiting for the GPU before a copy, swapchain release, xrEndFrame, the whole hand-off), and vrprobe_perf.csv has a column for each.

## v0.9.37
- Fixed hitches in the cockpit view (first person only; third person was smooth). The cab lock averaged every visible part it had learned as part of the cab, but some of them do not move rigidly with it (steering wheel, levers, mirrors, suspension). When such a part came into or left the visible set, the measured cab tilted by 0.3 to 0.7 degrees for one frame and the view jolted with it, every second or so. Now every visible part gives its own estimate of the cab pose, only the largest group of estimates that agree (within 0.2 degrees and 1.2 cm) is averaged, and parts that keep disagreeing are switched off (logged as `cab lock: a part ... does not move rigidly with the cab`).
- Timing (from v0.9.36): the 6 to 10 ms the game waits at the end of each frame is spent inside SteamVR's xrEndFrame, the same in first and third person. It is SteamVR's frame pacing, not the mod.

## v0.9.38
- Fixed the cockpit view drifting while driving and turning (fine when parked). In the hauler the cab lock ended up following the wheels: they spin when driving and all agree with each other, so v0.9.37's "largest group of agreeing parts" preferred them, switched off the real cab parts, and the view turned with the wheels (the trace showed the "cab" tilting 20 degrees and turning 10 degrees against the game camera in 3 seconds). Now the group is seeded by the part that best continues last frame's cab-to-camera relation (the game camera sits in the cab, so the real cab hardly turns against it from one frame to the next), and a part is switched off only when it keeps turning against the game camera by more than 0.5 degrees per frame while the head is still (logged as `cab lock: a part ... turns against the cab (wheel, lever?)`).

## v0.9.39
- Fixed the cabin jumping around in the cockpit view. The head coupling keeps an estimate of how far it has turned the game camera, and the cab lock carries the view from frame to frame with that estimate. About every 1.3 s the mouse sensitivity was re-learned and the whole estimate rescaled, so with the head turned 60 degrees it jumped by 3 to 6 degrees in one frame and the lock fell back to an extrapolated cab pose. The trace showed the game applies the injected mouse exactly 2 frames later, matching the estimate within 0.06 degrees per frame apart from these jumps. With the cab lock active, a new sensitivity now applies only to new turns.
- The sensitivity was also learned from the game camera's rotation, which in the cockpit includes the vehicle's own turn, so it swung by 10 % while driving. In the cockpit it is now learned only while the cab is not turning.
- The cockpit head coupling stops at 88 degrees so it never runs into the game's own 91-degree limit (past that the estimate ran ahead of the game camera). The game still culls only beyond 76 degrees either side of its camera, so the view stays covered.
- The backup check (game camera against the measured cab) now allows for the vehicle's own turn between frames, so uneven vehicle steps no longer switch to the backup pose. The trace column `lock_ang_deg` shows the disagreement; `lock_use` is 2 on frames that used the backup.

## v0.9.40
- Fixed the mod not loading in the full game (it loaded in the demo). The full game ships without `steam_appid.txt`, so when the launcher starts dirttown.exe directly the game restarts itself through the Steam client (`steam: relaunching through the Steam client` in the game's log). That new process starts without SDL3_DYNAMIC_API, so it runs without the mod. Now the launcher (and the mod itself on its first start) writes `steam_appid.txt` next to dirttown.exe with the game's app id, taken from the Steam library's appmanifest (5275590 for Dirt Town, 5471710 for the demo), and the game stays in the process that has the mod. A marker `vrprobe_appid.created` records that the file is the mod's; Uninstall removes both.
- The launcher now prefers the full game over the demo when it searches the Steam libraries, and a game folder remembered from the demo switches to the full game once it is installed.

## v0.9.41
- Fixed no head tracking in the full game (Dirt Town 0.1.0). Its per-pass scene-constants block grew from 1744 bytes (demo) to 2128 bytes, so the mod no longer recognised the camera and patched nothing (`camera_blocks=0` in every frame trace). Both sizes are accepted now; the fields the mod uses (view-projection, camera rotation at floats 48..63, camera position at 64..66) are at the same place, and the layout check still has to pass before anything is patched. The log says once per size whether the block was recognised (`camera block: 2128 bytes, layout as expected`), and dumps the block if it was not.

## v0.9.42
- Fixed objects moving with the head in the full game. The full game draws vehicle and machine parts with a new instanced shader (part_vs) that does not use the scene-constants camera. It takes its own 80-byte block in vertex slot 0, {viewProj, uint4 base}, so those parts were drawn from the game's camera instead of the eye's. Its viewProj is replaced with the eye's when it matches the camera's (the shadow variant carries a light matrix and is left alone). The log says once whether the block matched (`part block (80 bytes): viewProj matches the camera's`). Found by disassembling the game's shaders: rocks, trees, cables and hulls use the patched scene constants, and the 304-byte block has no matrices.

## v0.9.43
- Fixed the cockpit view drifting in the loader and the hauler (full game). The cab lock holds the view to the vehicle's cab using rigid pieces drawn near the camera. In the full game the vehicle body is drawn by the new instanced part shader from a storage buffer, so its pieces never appeared as per-draw blocks. The lock was left with 1 to 8 loose pieces (levers, the loader boom, the dump bed), and the view drifted with them: the trace showed the view turning up to 25 degrees against the measured cab with the head still. The mod now reads the part rows (96 bytes each: 3x4 transform relative to the camera, then colour data; layout from the game's part_vs shader) as the game uploads them, and the pieces near the camera feed the cab lock like the draw blocks. New hooks: SDL_MapGPUTransferBuffer, SDL_UnmapGPUTransferBuffer, SDL_UploadToGPUBuffer. The log says `part rows: row buffer ... found` and, every 10 s for the first three times, how many rows were near the camera.
- Why not the driver's body: the driver is a skinned, animated model (it sways and turns with the controls), while the cab body is rigid, so the cab body is the steadier reference.

## v0.9.44
- Fixed the cockpit view still drifting (for example when looking right) and the new up/down jitter. v0.9.43 read the part rows from only one row buffer, but the full game draws parts from two buffers in every frame, so most row uploads were missed. The cab lock found the body (57 pieces), lost it within 10 frames, and fell back to the 8 loose pieces. One of those tilts (loader boom, dump bed), and the trace showed the view pitching up to 20 degrees against it with the head still. Every row buffer is now tracked on its own, and the cab lock takes up to 128 candidate pieces per frame (was 64). The log lists each buffer once (`part rows: row buffer N found`) and how many of its rows were near the camera.

## v0.9.45
- Fixed the cockpit view drifting while driving (it was steady with the vehicle parked). The view is the cab pose plus a slowly learned "eye in cab" offset, taken from the game's own cockpit camera. While driving, that camera is not rigid in the cab: the game lags and smooths it over bumps and turns. The trace showed its pitch against the cab swinging between -17 and +7 degrees with the head near straight ahead, and the view slowly followed. The offset is now learned only while the vehicle stands still (cab slower than 0.15 m/s and turning under 2 degrees per second, for half a second); while driving the view stays rigid in the cab. The log notes when the learning pauses and resumes (`cab lock: eye-in-cab learning paused (vehicle moving)`, first 20 times).

## v0.9.46
- Fixed the wheel loader's cockpit view drifting when steering. The loader bends in the middle: front and rear frames turn against each other. At lock-in (loader straight) the parts of both halves lined up, so all became cab parts. When steering they split into two groups, and the lock followed the larger one (front frame, boom, bucket, about 40 parts) while the driver sits on the other half. The trace showed that group turning at +13 deg/s while the game camera turned -7 deg/s. When the parts split, the lock now follows the group around the eye: each group is weighted by how close its parts are to the camera, and another group takes over only when it outweighs the current one by half again. Logged as `cab lock: parts split (articulated vehicle?); following the N parts around the eye ...` (first 20 times).
- The launcher was open during this build, so it still shows v0.9.45; only its version text differs.

## v0.9.48
(v0.9.47 was an intermediate build that was never installed; its changes are included here.)
- Fixed the wheel loader's cockpit view still turning when steering. In v0.9.46 the lock kept falling apart. Ten or more real cab parts were switched off as "turning against the cab", even the reference part itself, because that test compared each part with the game camera, and the game camera lags the cab while driving. The proximity rule was also not enough: the loader's front half (boom, bucket) has about 40 parts within 1.2 m of the eye, and while steering it turned at +37 deg/s while the game camera turned at -17 deg/s.
- The group is now chosen by how fast its parts turn against the game camera, smoothed over about 10 frames. The camera sits in the real cab, so even with its lag it turns the same way; the other half of an articulated vehicle turns against it at tens of degrees per second. The previous frame's group stays unless another turns at most half as fast against the camera (and at least 8 deg/s less); between groups that turn alike, the one closer to the eye wins. Parts that keep disagreeing with the chosen group (steering wheel, levers, the other frame half) are switched off, judged against the group instead of the camera. Logged as `cab lock: parts split (articulated vehicle?); now following the N parts that turn with the game camera ...` and `cab lock: a part ... moves against the cab ...; no longer used`.

## v0.9.49
- Fixed the wheel loader's cockpit view still drifting when steering: v0.9.48 followed the wrong half of the loader. In the loader the game smooths its cockpit camera's rotation: while steering it turned at a third to a half of the cab's rate, the same way as one half and against the other, so "turns with the game camera" was not a reliable test. The camera's position is: in the trace the eye point stayed within 3 cm in the 40-part group while the loader bent at 33 deg/s, and slid 60 cm sideways in 1.5 s in the 4-part group v0.9.48 switched to. The group is now the one in which the game camera's eye point stays put (its movement in each part's cab frame, smoothed over about 10 frames). The previous group stays unless the eye point moves at most half as much in another (and at least 0.18 m/s less). Logged as `cab lock: parts split (articulated vehicle?); now following the N parts the eye point stays in ...`.

## v0.9.50
- Water no longer disappears on foot. The full game's scene constants carry the real inverse view-projection where the demo
  had a ray basis; the water (and sky/fog) shaders read all of it. When the game's floats 16..31 are the inverse of its
  view-projection (checked at runtime, logged once), each eye now gets the true inverse of its own matrix.
- Excavator swing drift: the cab lock took the tracks' parts while the game camera swung round with the upper body. In a
  vehicle each part row is now tracked for where the eye sits in its own frame; rows the eye moves in (tracks under a
  swinging cab, a loader's other half, wheels, booms, buckets) are left out of the cab lock. More candidates (256).
- SimHub: Excavator added as a fifth vehicle (`simhub_vehicle` 5, menu choice). Auto-detected when the cab swings more than
  60 deg against its upright track parts. On entering a vehicle the HUD rects are logged to learn the full game's panels.

## v0.9.51
- Vehicles, trees and other outlined objects rendered black in v0.9.50. The game's outline, sky and water shaders cast rays
  from invViewProj columns 0, 1 and 3 and divide by their w; the game's finite far plane keeps that w non-zero, but the
  exact inverse of the mod's infinite-far eye matrix has w = 0 (NaN). Back to replacing only the ray basis, as before.
  The v0.9.50 water note was wrong: the water does not need the full inverse. The water shader starts its ray from the
  game camera's position (camWorld), which in first person is the chase camera, metres from the eye, so its surface lands
  at the wrong depth and can vanish behind the ground. Not fixed yet.

## v0.9.52
- Water in first person. water_fs (and the patch / flow / culvert variants) casts a ray from camWorld, hits the water plane
  and writes its own depth through viewProj. camWorld stays the game camera (much of the world is drawn relative to it), which
  on foot is the chase camera metres from the eye, so the surface landed at the wrong depth and vanished behind the ground.
  The water shaders are recognised when the game creates them (compared with shaders\*.dxil), their pipelines are tracked,
  and while one is bound the fragment camera block is rebased onto the eye: camWorld += eye offset, viewProj translated to
  match. Restored when the next pipeline binds; done for both eyes (live and replay). Logged as "water: ...".

## v0.9.53
- Excavator swing drift (still there in v0.9.52). The trace showed the game camera sliding ~0.75 m/s inside the excavator
  cab while it swings (its rotation is smoothed and the position follows), so the fixed 0.31 m/s "steady part" limit threw
  out the cab rows along with the tracks, leaving 1-3 stray parts and a view held still while the cab turned. Steady is now
  relative: under 2.5x the 15th percentile of the near rows' eye-point rates (0.31..2.7 m/s); the tracks (4.5 m/s+) stay out.
- SimHub: the excavator's HUD panel (374x165 at 3840x2160, bottom left) identifies it on entry, before the first swing.

## v0.9.54
- Launcher icon (src\launcher.ico via launcher.rc): exe, title bar and update log window.
- Launcher option DISABLE DIAGNOSTICS (vrprobe.ini `diagnostics=0`): no vrprobe_couple_trace.csv / vrprobe_perf.csv and no
  periodic frame reports; vrprobe.log is still written (it says "settings: diagnostics off"). The launcher window is 50 px taller.
- Water in first person still vanishes sometimes. The water cells are culled on the CPU against the game camera (water_vs
  reads a visible-cell list), so the suspect is the chase camera not covering what the eye sees. Diagnostics: the water draws
  and visible cells per frame are counted; "water: visible cells dropped a -> b" marks sudden drops, with a 5 s summary.
- (next version) Launcher: the small hint lines under USE OPENVR INSTEAD OF OPENXR, INSTALL SIMHUB DEFINITION and DISABLE
  DIAGNOSTICS ran out of the window. Hints now wrap onto at most two lines inside their row (clipped there) and are shorter;
  the SimHub hint no longer claims vehicle detection is demo-only.

## v0.9.55
- Water in first person vanishing at random: found. The water diagnostics showed every water draw going to 0 for single
  stretches, at no particular camera pose. First person hides the character by skipping draws after its bone palette until
  the next draw block arrives; water (and trees, instanced parts) pushes no draw block, so whenever the game drew water right
  after the character, the water was skipped too, in both eyes. Now a pipeline the character has never been drawn with ends
  the hiding (water pipelines always do).
- The logged water eye offset read 0 in first person because post passes (which move camWorld themselves) overwrote it;
  only scene passes set it now. The rebase itself was not affected.

## v0.9.56
- First person on foot: tilting the game camera up (stick / mouse) culled most of the ground and the water. The water
  diagnostics showed the visible cells falling (e.g. 362 -> 70) exactly when the game camera's elevation reached about +23 deg
  while the head looked down ~25 deg: the game culls against its own camera, and with head coupling "horizontal only" (the
  default) its pitch never followed the head. First person on foot now always couples pitch, whatever the axes setting says;
  the view removes the injected pitch again and the game's pitch limit is covered by the first-person pitch overflow.

## v0.9.57
- Excavator swing drift, again (v0.9.53 only looked fixed). The trace showed the view held at one heading through every swing
  while the cab turned ~40 deg/s: the lock followed a track-frame part. The eye point moves ~0.8 m/s against the track frame
  (1.1 m from the swing axis) and about as much against the cab parts (the game smooths the cockpit camera), so eye
  steadiness cannot tell them apart. In an excavator, while the game camera (head coupling removed) turns faster than
  18 deg/s, the cab lock now follows the group of parts whose heading turns with the camera; the track frame does not turn.
  While it swings no part is switched off (the cab parts were being dropped as "moving against the cab" while the lock was
  on the tracks), and the part-row filter keeps both frames (it only drops rows the eye moves 2.7 m/s+ against: track links, arm).

## v0.9.58
- Why the excavator fix "broke": v0.9.53 worked partly by luck. The cab lock keeps up to 48 parts (and 256 candidates) and
  took them in the game's draw order, which lists the undercarriage before the cab. In v0.9.53 the lock started with only 10
  parts and happened to add cab parts later; in v0.9.56/57 all 48 were track-frame parts at lock-in (the cab heading estimate
  never turned during a swing), so nothing could follow the cab. Candidates (part rows) and members are now taken nearest to
  the eye first: the cab surrounds the eye, the tracks sit ~2 m below it. The v0.9.57 swing check then has cab parts to pick.

## v0.9.59
- Excavator, the actual cause: the measured cab heading stayed at exactly the same value through every swing, so every cab
  part the lock knew belonged to the undercarriage. At lock-in the cab frame was the orientation shared by the MOST near
  parts, which in an excavator is the undercarriage (track frame, rollers, links); unless the upper body happened to face
  along the tracks at that moment, no cab part shared that orientation and none could ever become a member. The cab frame is
  now the orientation group that surrounds the eye (each part weighs 1 / (0.3 m + distance)). Logged with its heading.

## v0.9.60
- Excavator still followed the tracks in v0.9.59 (the view held one heading through every swing). Every part the cab lock
  has ever kept logged "scale 1.000": candidates had to be scaled the same on all three axes, and the full game builds
  machines from stretched boxes, so the cab parts are likely never candidates at all. Parts scaled per axis are accepted now
  (still rigid: orthogonal, not mirrored; each axis normalised on its own).
- Diagnostics: at lock-in the near parts' orientation groups are logged (heading, count, nearness weight, nearest / mean
  distance) with how many are scaled per axis, to see what surrounds the eye.

## v0.9.61
- Excavator: the v0.9.60 orientation-group log settled it. The cab is there (28 parts at 0.74..1.31 m from the eye, plus
  smaller groups at the same heading), but the undercarriage group (48 parts at 1.73..2.26 m) still won the 1 / distance
  weighting by 19.2 to 18.6 on numbers alone. Nearness now counts squared, 1 / (0.3 m + distance)^2: cab about 11, tracks
  about 7. (Only one part was scaled per axis, so v0.9.60's scale change was not the cause; it stays, harmless.)

## v0.9.62
- Excavator view confirmed fixed (v0.9.61).
- SimHub vehicle detection for the full game. Bottom-left HUD panels from a drive-through (matched against the game log's
  active machines per minute): excavator 374x165, large loader 371x165 (reported as Loaders), hauler 277x141, dozer 456x117,
  truck 281x75 (sizes at 3840x2160, scaled to the render size). The closest size wins (loader and excavator differ by 3 px),
  only panels in the bottom-left quarter count, and an unknown panel is logged once per entry ("vehicle: unknown HUD panel")
  and reported as Truck.
- The "cab swings on its tracks" excavator check also fired on the dozer; it now only decides when no panel is recognised,
  and the excavator cab-lock handling follows the detected vehicle only.

## v0.9.63
- Direct force feedback (no SimHub needed). Dirt Town sends no force feedback of its own, so the mod drives
  the wheel and / or FFB joystick itself through SDL haptics, on its own 100 Hz thread, from the vehicle motion that also
  feeds SimHub:
  - spring (centring): stiffness per machine; wheeled machines get heavier with speed;
  - damper: settles the wheel or stick;
  - constant force: slope pull from roll (stick Y: pitch), sideways and braking load, short jolts on bumps and impacts;
  - sine rumble: engine idle, track or road vibration rising with speed, surface texture, hydraulics while the excavator swings.
  On foot, with the VR menu open, or without vehicle data, only a light centring spring is left.
- Devices: the wheel and a 2-axis joystick are picked automatically (names like AB9 / stick / flight count as joysticks,
  vJoy is skipped), or chosen by hand. The device list is written to vrprobe_ffb_devices.txt.
- VR menu: new FFB tab with on/off, strength, centring, effects, wheel, joystick, a test (1 s push right, 1 s left,
  1 s rumble) and status.
- Launcher: FORCE FEEDBACK on/off, strength, wheel and stick choices. Off by default.
- vrprobe.ini: ffb_on, ffb_strength_pct, ffb_spring_pct, ffb_effects_pct, ffb_invert (flips the pushing forces), ffb_wheel,
  ffb_stick. The log shows which effects each device accepted, and FFB values every 10 s while driving.

## v0.9.64
- Force feedback tested: the MMos wheel and the MOZA AB9 both took all four effects, and the forces followed speed, slope and bumps.
  The wheel feels right; the joystick was too weak.
- Joystick forces raised: 1.8x centring and damper, 3x pushing forces (slope, load, jolts), 2.5x rumble, against the wheel.
  vrprobe.ini ffb_stick_pct (default 100, up to 300) scales the joystick further. The wheel is unchanged.
- The test line is logged once per test (it was written several times).

## v0.9.65
- Groundwork for hydraulics force feedback (the joystick feeling the bucket or blade hit the ground or an object). The game
  simulates the soil on the GPU (g_toolstep, apply_events, ...), so there may be a readback of the tool's soil contact.
  A new diagnostic "tool probe" (only with diagnostics on):
  - names every compute kernel by matching it against the game's shaders\*.dxil;
  - records which kernels write which buffers;
  - logs every 20 s which buffers the game reads back to the CPU;
  - writes small readbacks to vrprobe_tool_trace.csv (at most 50 rows a second per buffer), to match them against digging.
  No change to force feedback yet.

## v0.9.66
- Tool probe result from the digging test: the game reads back three buffers every frame (60 a second) that the soil
  kernels write:
  - #72: 131088 bytes, written by g_toolstep, g_build, g_solve and g_velocity;
  - #73: 16384 bytes, written by g_toolstep, g_build and g_velocity;
  - #59: varies in size, from the spawn and ground kernels.
  The shaders name their buffers tools, forces, contacts and couple (ToolBox), so the soil's push on the tool is likely in
  #72 / #73. They were too big for the small-readback trace.
- New vrprobe_tool_force.csv (diagnostics on): 10 times a second, every readback written by g_toolstep is dumped sparsely
  (count of non-zero words, then the first 200 as index=value), to find the record that changes when the tool touches the
  ground.

## v0.9.67
- Tool contact found (loader digging test): in the tool force readback (131 KB, written by g_toolstep / g_solve, read by
  the game every frame), the first 49152 bytes hold force entries (three ints plus padding). They are all zero while the
  tool is free, even when driving at 8 km/h, and 30 to 250 words fill in exactly while the bucket is in the soil. Wheels on
  the ground do not show up there.
- Hydraulics force feedback on the joystick from it:
  - the stick stiffens (spring and damper) with how deep the tool is working;
  - a low grinding rumble (13 Hz) while it works;
  - a short thud (22 Hz) when contact starts suddenly.
  vrprobe.ini ffb_tool_pct (default 100, up to 300) sets its strength; the wheel is unchanged.
- The tool probe hooks now also run with diagnostics off when force feedback is on; the CSV dumps still need diagnostics.
- Log: "ffb: tool contact X s, peak N entries" after every contact, and the contact level in the 10 s FFB line.

## v0.9.68
- Tool contact test: the loader (about 1,190 of 1,660 samples in contact, peaks up to 90 entries) and the dozer blade both
  show. The contact also stays while carrying a load. Typical contacts are 6 to 36 entries, so the stick's response is now
  twice as sensitive (full at 30 entries). Hits on vehicles and trees do not show in the tool data; they come through the
  jolt effect only.
- Separate force feedback strength for the wheel and the joystick:
  - VR menu FFB tab: "Wheel strength" and "Joystick strength", each under its device (the tab now has 9 rows);
  - launcher: a strength button next to each device (20 to 200 %);
  - vrprobe.ini: ffb_strength_pct (wheel) and the new ffb_stick_strength_pct. The first time, it is set from the old values so
    the feel stays the same; ffb_stick_pct is no longer used.
- Bucket emptying (experimental): when a load that was held for a second or more drains away from the tool, the joystick
  plays a lighter, faster rumble (30 Hz) that grows with how fast it pours. The log notes "ffb: bucket emptying X s".

## v0.9.69
- Strength setting for every force feedback effect: VR menu, new tab "FFB fx" (10 rows, 0 to 300 %, both devices
  unless marked joystick):
  - centring spring
  - damper
  - slope pull
  - sideways / braking load
  - jolts (bumps, hits)
  - rumble (engine, road, tracks)
  - tool: stiffness in the soil
  - tool: grinding
  - tool: thud on contact
  - bucket emptying
  vrprobe.ini keys ffb_fx_*_pct. The first time, they are set from the older group settings, so the feel stays the same. The
  FFB tab now keeps on/off, devices, the two strengths, test and status. The tab labels are a size smaller to fit 10 tabs.
- Bucket emptying detection rebuilt. v0.9.68 fired 67 times for 0.0 to 0.3 s, mostly dips while digging and on the dozer.
  Now it needs a load held steady for 1.5 s that then falls under 65 % of that level for 0.15 s. It ends when the bucket is
  nearly empty or the load comes back. The dozer is left out. The rumble grows as the load leaves, and the log line shows the
  load size.

## v0.9.70
- Separate effect settings for the wheel and the joystick. The VR menu tab "FFB fx" starts with "Adjusting: Wheel /
  Joystick" (5 switches); the rows below are that device's own effect strengths. The wheel shows the 6 driving effects; the
  joystick also shows the 4 tool effects. vrprobe.ini keeps the wheel in ffb_fx_*_pct and the joystick in the new
  ffb_stick_fx_*_pct (the first time, copied from the shared values).
- Button binding "Motion output on/off" (VR menu, Buttons tab): any joystick, wheel or button-box button (or combination)
  switches the SimHub motion output, with an optional hold time. It is saved straight away and logged.
- "Lock mouse look in the cockpit": a launcher option and a VR menu row (1st pers. tab). It keeps the mouse block on from
  the start (vrprobe.ini cockpit_mouse_lock); the mouse block key / button still toggles it while playing.
- Force feedback debug overlay (VR menu, FFB tab, "Debug overlay": Off / Wheel / Joystick / Both). It is a small card low
  on the right while driving with the menu closed, showing per device the live output (centring, damper, push X / Y,
  rumble with its frequency), the parts the push is made of (slope, load, jolt), and for the joystick the tool contact
  (entries), grinding, thud and emptying. It updates about 20 times a second.
- The 10 s FFB log line is now written per device.

## v0.9.71
- Force feedback in third person. There the mod has no cab part to read the vehicle from, so speed and attitude are the last
  cockpit values, held, and the accelerations are zero. Before, the wheel kept feeling the old speed and slope. Now:
  - the held speed and slope fade to neutral over a second, so centring settles to its standstill weight and the slope pull
    and road rumble go away;
  - the tool effects (stiffness, grinding, thud, bucket emptying) stay fully live, since they come from the game's tool data;
  - bumps and load stay silent: there is no motion to read in third person.
- New toggle: VR menu, FFB tab, "Force feedback in third person" (On by default; Off = light centring only, as on foot).
  vrprobe.ini ffb_third_person. The debug overlay shows "THIRD PERSON" while it applies.

## v0.9.72
- Bucket emptying was unreliable (v0.9.71 test: 12 events, mostly late or under 0.5 s, and most dumps missed). The soil data
  cannot tell a dump from lifting out of a pile: soil resting in the bucket goes to sleep in the physics and stops reporting
  contact, so a full bucket can read as empty.
- New binding "Bucket dump control" (VR menu, Buttons tab, last row): press the button(s) or move the axis you tip the bucket
  with. An axis is taken when it moves half its range from rest, and counts as held a third of the way in that direction.
  With it bound:
  - the bucket counts as loaded after real digging contact (8+ entries for half a second);
  - holding the dump control with a loaded bucket plays the pour rumble for up to 2.5 s, strong at first and fading, scaled
    by the load. It stays up while soil is still sliding over the edge;
  - the bucket then counts as empty (also when the control is let go part way).
  Without it, the soil-only guess from v0.9.69 is used. vrprobe.ini bind5_dev / bind5_btn / bind5_axis (index, direction, rest).
- The Buttons tab rows are tighter (11 rows).
- The version at the bottom of the VR menu was stuck at v0.9.49 (a separate string that was never bumped); it now follows
  the mod version.

## v0.9.73
- Horizon roll: VR menu (F4), View tab, second row. It turns the view about its forward axis, from -15 to +15 degrees in
  0.5 degree steps; positive turns the view clockwise. Use it to level a horizon that sits tilted in the headset.
  vrprobe.ini roll_offset_deg. The direction is untested: check that positive turns it clockwise.

## v0.9.74
- Performance overlay: VR menu (F4), Comfort tab, last row (vrprobe.ini perf_overlay). A small card at the upper left of
  the view. While the menu is open, it moves above the menu. It shows:
  - the game frame rate against the headset refresh rate (green at 95 % of the refresh rate or more, amber at 80 % or
    more, red below 80 %);
  - CPU load (all cores and the busiest core) and the game thread's time per frame;
  - GPU load (3D engine, busiest adapter) and the GPU time per frame;
  - a graph of the last 160 frame times on a scale up to two refresh periods, with a dashed line at the target. Green
    bars made the refresh. Red bars took more than 1.25 refresh periods (a missed frame). The count of red bars is shown
    at the top right.
  CPU and GPU load come from the Windows performance counters, read twice a second on a background thread. The overlay is
  its own compositor layer, so it can show together with the menu and the FFB debug card.

## v0.9.75
- Wheel loader: the view no longer turns back on its own a second or two after steering. With the cockpit rotation lock,
  the view follows the cab plus a slowly learnt camera-in-cab offset. In the articulated loader the game's cockpit camera
  does not turn with the cab when steering, so after every turn that offset was re-learnt toward the game camera and the
  view slid back over ~3 s (trace: view 19 deg and 18 deg back after two turns). Now the offset is not learnt passively in
  loaders, and in other vehicles only while it is under 3 deg off. A real mouse turn of the camera is still followed.
  Log: "cab lock: view rotation kept with the cab ...".

## v0.9.76
- Loader view still slid back after steering (user report). The v0.9.75 trace showed the view rotation holding, but the
  trace only recorded while the head was turned, so the time spent looking straight ahead was missing. Changes:
  - The learnt eye spot in the cab (position lock) now also only absorbs small differences (under 4 cm). When the
    loader bends, the game camera shifts in the cab, and that learning could slide the eye toward it after a turn.
    Log: "cab lock: eye spot kept in the cab ...".
  - vrprobe_couple_trace.csv now records all the time while the cab lock runs, with new columns: cam_off_learnt_deg
    and eye_off_learnt_m (how far the game camera is from the learnt rotation / eye spot), eye_spot_x/y/z, veh.

## v0.9.77
- Loader: the eye spot in the cab is no longer learnt passively either. In v0.9.76 the view held its rotation after
  steering, but the eye still eased ~3 cm sideways toward the game camera after a turn, and that was felt as a slide.
  Other vehicles keep the small-difference learning (under 4 cm). The spot is set when the cab lock locks in (entering
  the vehicle).

## v0.9.78
- Performance overlay diagnostics (user sees many red frames in the overlay; the mod's other frame timing shows
  steady 72 fps at 72 Hz with only a few long frames):
  - Every 10 s while the overlay is on, the log gets a "perf overlay:" line with exactly what the graph counted:
    frames, red frames, frames over 1.1 periods, the longest frame, a histogram in quarter refresh periods, CPU / core
    / GPU load, game thread and GPU ms, and whether the menu was open.
  - vrprobe_perf.csv gets frame_interval_ms (the value each overlay bar is drawn from) and menu_or_overlay (1 = menu
    open, 2 = overlay on).

## v0.9.79
- Performance overlay caused its own red frames: the v0.9.78 log showed exactly 120 late frames (~22 ms) per 10 s,
  each followed by a short one (~5 ms). That is every 6th frame, which is when the overlay redrew its card with GDI+
  on the game thread (~8 ms). The card is now drawn on the overlay's own thread (~15 times a second), and the game
  thread only swaps in the finished image.
- GPU load read ~1 % (the 3D engine counter alone). It now shows the busiest GPU engine of any type (summed over all
  processes), as Task Manager does.
- Checked the head coupling while turning the head in the cab (v0.9.78 trace): the view's frame-to-frame jitter stays
  under 0.05 deg, so the rough feel while turning the head most likely came from the every-6th-frame hitch (to be
  confirmed in the headset).
- Note: the FFB debug overlay (and the VR menu while it is open) still redraw on the game thread.

## v0.9.80
- Diagnostics for "head turns are less smooth with head coupling on". The v0.9.79 log confirms the overlay fix (2-4 red
  frames per 10 s, down from 120), and the view rotation with the cab lock stays steady, so the next suspect is
  position: with coupling on, the game camera swings around a pivot as it turns, and the mod cancels the swing. The
  couple trace gets eye_base_x/y/z (eye 0 in the world without the headset's own position: game camera + swing-back +
  cab lock) and pivot_r. In a vehicle that stands still this should not move at all while the head turns.

## v0.9.81
- Head turns with head coupling on were less smooth than with it off (cab view). The v0.9.80 test (vehicle standing
  still) found the cause:
  - The eye position is fine: it stays within ~1 cm on slow and 3-4 cm on fast head turns.
  - The view rotation wobbled by up to +-0.4 deg on fast head turns (+-0.1 deg on slow ones). The wobble follows the
    head's acceleration (leads while the head speeds up, lags while it slows down).
  - With the cab rotation lock, the cab is carried into each frame by the game camera minus the injected head turn.
    The game smooths injected mouse movement, so that estimate is a fraction of a degree off whenever the head speeds
    up or slows down.
  Now, while the cab itself is not turning (under ~6 deg/s, with a fresh part measurement), the view rotation comes
  from the measured cab pose, which does not depend on the injection. It blends back to the carried pose quickly when
  the vehicle turns. Trace column cab_measured_w (0 = carried, 1 = measured).

## v0.9.82
- Head turns with head coupling on: the loader judders a bit, the outside scenery is fine (user report after
  v0.9.81). The v0.9.81 trace (vehicle standing still) shows the view rotation now steady (+-0.02 deg), but:
  - The game moves its camera (and vehicles) at 60 Hz while the headset runs at 72 Hz, so every 6th frame repeats the
    camera.
  - The cockpit position lock places the eye as an offset from the previous frame's game camera. With head coupling the
    camera swings in the cab by a few mm per frame, so the eye trailed it by a frame. On each repeated frame the
    trailing vanished: the eye jumped ~1.6 mm and ~2.4 mm back, 12 times a second. At the cab's ~1 m that is visible
    judder; on far scenery it is not.
  While the vehicle stands still (under ~0.15 m/s and ~3 deg/s, with a fresh part measurement), the eye is now placed
  from the measured cab pose. It blends back to the camera-carried offset quickly when the vehicle moves. Trace
  column eye_measured_w.

## v0.9.83
- v0.9.82 trace: with the loader stopped, the eye's jump on the repeated game frames fell from ~4 mm to ~1 mm, but
  the switch to the measured cab never fully engaged (weights 0.6-0.9). The loader at idle jitters ~0.03 deg/frame,
  and the stillness thresholds reacted to that, so each repeated frame dipped the weights. Now full weight up to
  ~5 deg/s (rotation) and 0.1 m/s / 0.08 rad/s (position), fading out by ~13 deg/s and 0.4 m/s / 0.2 rad/s.
- Still open: while driving, the eye is carried by the game camera as before. With fast head turns it moves ~3.4 mm
  per frame on average (p95 ~10 mm) against the cab.

## v0.9.84
- Judder of the cab on head turns while driving (head coupling on). The v0.9.83 trace showed:
  - The game moves its camera position, the vehicle and its parts at 60 Hz, so every 6th frame at 72 Hz repeats
    them. The camera rotation (mouse / head coupling) changes every frame.
  - While driving, the eye was still carried on the previous frame's game camera, and the view rotation on the game
    camera minus the head-coupling estimate. Both are off by the camera's swing in the cab.
  Now, while driving, the cab is predicted for each frame from the game's steps:
  - Repeated frame: the cab has not moved, so the last measured pose is exact.
  - Game step: the cab moved one step, so the last step's turn is added.
  - The game camera's place in the cab follows from its real turn against the cab (orbit about its pivot).
  The eye and the view rotation come from that cab, so neither the head-coupling estimate nor the 60/72 Hz pattern
  enters them. Safety: if the prediction is over 2 deg or 5 cm from the old method, the old method is used for that
  frame (logged).
- The stand-still blend weights (v0.9.81 / v0.9.82) were updated for every camera block instead of once per frame;
  now once per frame.
- Trace column step_pred: 1 = step prediction used, +2 = a game-step frame.

## v0.9.85
- Head coupling, driving: the cab is no longer predicted from the last frame. The game uploads its part rows before it
  draws, so when the camera is patched this frame's cab parts are already there; the cab members found by the lock
  are re-solved from those rows (every part must agree within 0.2 deg / 1.2 cm, else the v0.9.84 prediction is used).
  The eye spot and the view rotation then follow the cab exactly as the game draws it this frame, including uneven
  steps and bumps, which the prediction could not know. Tested: this frame's parts were used in ~96% of frames while
  driving the loader (short fallbacks to the prediction), and head turns while driving feel smooth.
- Log: "cab lock: this frame's cab parts available at the camera in X of Y frames" (if X stays 0 the rows arrive
  after the camera and nothing changes from v0.9.84).
- Trace column step_pred: +4 = this frame's cab parts used.

## v0.9.86
- Cockpit: the view no longer tilts with the game camera's up/down angle. The game keeps its cockpit camera's pitch from
  before you got in (in a user's log 15-22 deg down against the cab on the first entry, about level after getting out
  and in again). With the cab rotation lock that pitch became the base of the VR view, so the cab looked tilted and
  turning the head sideways turned it into a roll the wrong way; re-entering the vehicle "fixed" it. Now only the
  heading of the game camera in the cab is used; the view is levelled against the cab's own up axis (so it still
  tilts with the vehicle) and your head does the looking up and down. The Pitch offset setting still applies on top
  (if you raised it to compensate, set it back to 0). ini: cab_level_view=0 restores the old behaviour.
- Log: "cab lock: game camera tilted X deg in the cab; view kept level with the cab".

## v0.9.87
- Cockpit level view (v0.9.86): the view jumped ~28 deg (and back) when the vehicle tilted past about 30 deg. The cab's
  up axis was chosen again every frame and switched to a different axis at that angle. It is now chosen once when the
  cab lock starts and kept until the lock ends. Log: "cab lock: cab up axis taken from the cab / from the world".
- Frame times checked (excavator / truck test, render scale 100 %, game at 3840x2160): GPU time 13.8 ms per frame with
  a 13.9 ms budget at 72 Hz, and the GPU still busy with the previous frame for ~5 ms when the next one starts. The
  missed frames (about 1 in 10 in the vehicle) are the GPU running out of time, not the mod's lock or tracking.

## v0.9.88
- Steady game clock (Comfort tab, on by default; ini game_clock_steady): turning a vehicle was not perfectly smooth
  while head turns were. The game moves its vehicles by how long its last frame took, measured at the start of its
  loop, and that moment shifts by a few ms from frame to frame (waits for the GPU and the headset). The headset shows
  the frames at a fixed rate, so a turning loader turned 0.6 deg in one frame and 1.1 deg in the next (the per-frame
  turn followed the game's frame-to-frame timing, correlation 0.6). The mod now shifts the game's SDL clock so that at
  each frame start it has moved on by exactly the headset's display step (one period, two after a missed frame). In
  between it runs at real speed and it never goes backwards; differences over 30 ms resync it (logged).
  Log: "game clock: steady ... the game read SDL_GetTicksNS / SDL_GetTicks / SDL_GetPerformanceCounter N times" shows
  which clock the game uses. If all three stay 0 the game times itself another way and this changes nothing.
- Recenter on entering a vehicle (UI/input tab, off by default; ini recenter_on_vehicle): recenters the view 1.5 s
  after you get into a vehicle, once the game camera has settled in the cab. Log: "recenter: got into a vehicle".

## v0.9.89
- Steady game clock (v0.9.88) measured in the headset test: while a vehicle turns, the turn per frame varied by 3.8-5.3 %
  with it on and 6.6-8.2 % with it off (about 10 % in v0.9.87). Frame times are the same either way. It stays on by default.
- "Recenter on entering a vehicle" is now "Face cab forward on entering" (same ini key, recenter_on_vehicle). It was a
  head recenter, so wherever the head pointed 1.5 s after getting in became forward. Now the head is left alone: the
  cockpit view is turned to the cab's forward (the cab part's horizontal axis nearest to the game camera's heading),
  level, from the driver's eye spot. The game camera's own heading in the cab no longer matters. The view stays like
  that until the real mouse turns the camera. Needs the cab rotation lock and the level view (both on by default).
  Log: "seat snap: view faces the cab's forward (game camera was X deg to the side of it)".
- VR menu: the Comfort tab had 10 rows and ran into the footer text. Face cab forward on entering moved to the 1st person
  tab (with the other cockpit settings), Mouse smoothing to the UI/input tab. Tabs with more than 8 rows (View) now use
  tighter row spacing so the last row stays above the footer.

## v0.9.90
- Saves seemed to be gone after installing the mod (reported by a player with 17 hours on the Valley map). They were not
  deleted. Since v0.9.40 the launcher and the DLL wrote steam_appid.txt next to dirttown.exe, so that the full game
  would not restart itself through Steam (and lose the mod) when started from the launcher. With that file the game
  takes itself for a developer build and keeps everything (saves, settings, bindings) in <game folder>\out\home\<Steam id>
  instead of %APPDATA%\Dirt Town\<Steam id>, so it showed an empty save list.
  Now nothing writes steam_appid.txt. The launcher starts the game with SteamAppId / SteamGameId set, as Steam itself
  does. INSTALL AND UPDATE, LAUNCH and UNINSTALL remove a steam_appid.txt that an older version wrote (only when
  vrprobe_appid.created marks it as ours). Before that they copy what the game kept in out\home\<Steam id> (saves,
  settings, bindings made while the mod was installed) into %APPDATA%\Dirt Town\<Steam id>: only files that are not
  there yet; nothing is overwritten and the out folder is not deleted. If a file with the same name was already there,
  the launcher says so and offers to open both folders.
  The DLL no longer writes the file; if an old one is still there it only logs a warning (moving saves while the game
  runs could leave that session's saves behind).
- Log: "steam: SteamAppId ..., steam_appid.txt present / absent" at start.

## v0.9.91
- OpenVR backend (backend_openvr=1): the steady game clock (v0.9.88) did nothing there. It steps the game's clock by the
  headset's display time, and only the OpenXR path reported one, so under OpenVR the clock switched itself off every
  frame while the menu still showed it on. The OpenVR path now reports SteamVR's vsync counter x refresh period (exact
  display steps), so vehicles turn as evenly as under OpenXR.
- OpenVR backend: the comfort vignette works there too (it was OpenXR only). OpenXR draws it per eye; SteamVR overlays
  cannot be limited to one eye, so under OpenVR it is one head-locked overlay 2.5 m out that covers both eyes' views
  (the two eyes see it within about 1.5 % of its width of each other, so the soft edge shows no double image). It sits
  above the game image and below the game UI and the VR menu, and is hidden on the loading screen. The menu row is now
  "Comfort vignette" on both backends.
  Log: "OpenVR vignette overlay: W x H m at 2.5 m, centre x y" the first time it shows.

## v0.9.92
- Steady game clock, second part. A player's log (excavator, v0.9.91, OpenXR, 140 % render scale) showed that the clock
  did nothing there: each frame's turn of the excavator followed the real length of the frame before it (correlation
  0.85; 0.20 on a less loaded PC). On that PC the game thread needs 4..7 ms per frame, and the frame lengths ran in a
  6-frame cycle (12.2, 12.4, 16.6, 13.9 ... ms), so the cab turned 0.8x and then 1.2x its normal step every sixth frame:
  a 12 Hz stutter while turning. The game reads SDL_GetPerformanceCounter once per frame (its frame timer), late in the
  frame after its own work; the clock was set right at the frame start but then ran at real speed, so the game still
  measured the real frame lengths. The performance counter is now held at the frame start's value for the whole frame,
  so the game's frame time is exactly the headset's display step. If no new frame comes within 40 ms (loading) it runs
  on at real speed, so code that waits for time to pass cannot hang. SDL_GetTicksNS / SDL_GetTicks are unchanged.
  Same setting (Steady game clock, game_clock_steady). Log: "game clock: steady (frame timer held per frame)".

## v0.9.93
- Getting into the dozer, the view was tilted 90 deg. The cab lock first took a small part as the cab reference (its up is
  its y axis), lost it, and 10 frames later took the main cab part (its up is its z axis). The level view (v0.9.87) picks
  the cab's up axis only when the lock starts after a pause of 30 frames, so it kept the small part's axis and levelled
  the view against a sideways axis of the main part. The up axis is now picked again whenever the cab reference part
  changes. Log: "cab lock: cab up axis taken from the cab" after each "reference part found".

## v0.9.94
- The v0.9.92 frame-timer hold is off again (the steady game clock works as in v0.9.91). Headset test on v0.9.93, 90 Hz,
  four vehicles, clock off then on: with it on, the per-frame turn varied more (jitter 15.2 % / 26.4 % / 14.8 % against
  5.9 % / 12.2 % / 12.5 % off) and each step followed the real length of the frame before it the wrong way round
  (correlation -0.64 .. -0.87; about 0 with the clock off). The game evidently also times the vehicles with another clock,
  so holding only SDL_GetPerformanceCounter set the two against each other.

## v0.9.95
- Vehicles turned less evenly the longer a session ran. Headset test (v0.9.94, 90 Hz, four vehicles): before frame ~10000
  the view's per-frame cab turn varied 2..14 %, after it 17..32 %, with the steady game clock on or off (the clock toggle in
  the last two tests fell at about that frame, so whichever setting came second looked worse). The game's own cab and
  camera stayed as even as before; only the mod's cab pose got worse. Cause: the game makes new part row buffers as you
  drive around, and the mod tracked only the first 8 (the 8th appeared at frame ~9100). The current vehicle's rows were
  then in an untracked buffer, so this frame's exact cab pose (v0.9.85) was never available again ("this frame's cab parts
  available ... 0 of 0 parts used now") and the view fell back to the step prediction. Now up to 16 buffers are tracked
  and a new one takes the slot that has been unused longest (over 2 s). Log: "part rows: row buffer ... takes slot N".
- Steady game clock at 90 Hz: comparing only the stretches before the buffer problem, it makes little difference there
  (turn jitter with it on 5.5 / 13.7 / 13.6 %, with it off 5.9 / 12.2 / 12.5 % in the same three vehicles). It helped at
  72 Hz (v0.9.89 test), so it stays on by default.

## v0.9.96
- Comfort vignette strength now goes from 10 to 300 % (was 10..100). The curve below 100 % is stronger: users found 50 %
  invisible, because the dark edge only reached the corners of the view. 100 % is unchanged (clear centre radius 0.35 of
  the half view). Clear radius: 1.05 - 0.7 x strength up to 100 %, 0.6 - 0.25 x strength up to 200 % (0.10), then down to
  0 at 300 %, where the 0.45 soft edge also narrows to 0.25 (only a small clear spot is left). An existing setting of 50 %
  now looks clearly stronger than before.
- New "Vignette turn threshold (dynamic)" in the Comfort tab (ini `vignette_turn_deg`, 0..360 deg/s, default 8; steps of
  2 up to 20, 5 up to 100, then 10): the game camera turning rate where the dynamic vignette starts. It reaches full
  strength 52 deg/s above it. The "vignette: on/off" log line now shows the threshold.
- The vignette is no longer drawn while the VR menu is open (it covered the menu).

## v0.9.97
- New flat mode: switch between VR and playing on the monitor while the game runs. F10 (it was the debug "stereo on/off",
  which left the headset on a frozen image) or "Play flat on the monitor" in the View tab switches to flat; F10, the VR menu
  key or the gamepad VR menu gesture switches back. In flat mode:
  - the mod stops changing the game's rendering: the game's own camera and FOV, no second eye, no hidden character, no
    first person / cab lock, no foveation, no comfort vignette, the game UI on the monitor as usual;
  - the game no longer waits for the headset: render scale 100 % (the setting applies again in VR, through the same
    resize as the render scale option), dynamic resolution paused, and the present mode the game asked for (normally
    vsync) instead of the forced IMMEDIATE;
  - the mouse block / cockpit mouse lock does not apply;
  - the headset is kept alive by the loading-screen thread, which shows a "FLAT MODE" panel with how to return;
  - controllers, button bindings, force feedback and SimHub output keep running.
  Log: "flat mode: ON / OFF", "present mode ...". Without a headset F10 still toggles the side-by-side preview.

## v0.9.98
- The VR / flat switch (v0.9.97) can be rebound: "VR / flat switch key" in the VR menu Bindings tab and VR / FLAT SWITCH
  in the launcher KEYBINDS (ini `flat_key`, default F10). The key is no longer passed on to the game.
- It can also be put on a controller, joystick or wheel button (or a combination): "VR / flat switch button" and its
  hold time in the Buttons tab; ini `bind6_*`. It works in both directions.
- VR menu: clicking a binding row with the menu cursor now starts the rebind / button capture for every binding. Before,
  only the recenter, VR menu, first person and mouse block keys and the first four buttons reacted to a click; the
  screenshot key, the motion output and bucket dump buttons (and the new rows) only reacted to numpad 5 / gamepad A.
- VR menu: a tab with more rows than fit (now the Buttons tab, 13 rows) scrolls; "ROWS x-y OF n" shows where you are.
  Moving the selection (numpad 8 / 2, gamepad) keeps it in view.
- VR menu mouse wheel: it changes a value only over that row's value control (the value and its arrows, or the tick
  box), no longer anywhere on the row (the label too). Elsewhere it scrolls the list if the tab does not fit on one page.
- The "FLAT MODE" panel in the headset names the key that was set.
- Launcher: the window shrinks to fit the screen when it is taller than the work area (it was taller than a 1080p
  screen at 100 % scaling).

## v0.9.99
- Music player in the game, for your own music files and internet radio. It uses only what Windows already has: Media
  Foundation decodes the music and XAudio2 plays it on the default sound device. Nothing extra to install, and the music
  does not go through the game's volume.
  - Local music: MP3, FLAC, WAV, M4A / AAC / ALAC, WMA (OGG / Opus if Windows has the codec) from your music folder and its
    subfolders, in name order or shuffled. Title, artist and album come from the file tags. Previous within the first
    3 s of a track goes to the track before, later it restarts the track. The last track is remembered.
  - Internet radio: MP3 and AAC streams (http / https, also .pls / .m3u links) from `radio.txt` next to vrprobe.ini,
    one `Name | address` per line. An example list with five SomaFM stations is written on first use. The song now
    playing comes from the stream. Pausing a station disconnects it; playing reconnects. A dropped stream reconnects.
  - New VR menu tab **Music**: source (local / radio), play / pause with what is playing, next, previous, volume, shuffle,
    the popup on / off and its time, play when the game starts, rescan the music folder, reload the stations.
  - Keys (Bindings tab, launcher has none): play / pause, next, previous default to the keyboard media keys; source switch
    and show / hide player are unbound. Rebind with 5, clear with 4 (or Backspace while rebinding). ini `music_*_key`.
  - Controller, joystick or wheel buttons for all five (Buttons tab, `bind7_*` .. `bind11_*`).
  - **Player popup** in the headset, under the view: source and position in the list, title, artist and album (radio:
    song, artist and station), a progress bar or LIVE, the state and the volume. It shows for a few seconds (popup time,
    default 5 s) when the track, the song on the radio, the state or the volume change; the show / hide key keeps it up.
    Hidden while the VR menu is open and in flat mode.
  - The player starts on first use (or with the game when "Play music when the game starts" is on), so it costs nothing
    when you do not use it. Windows "N" editions without the Media Feature Pack: the mod still runs, the player says so.
- Launcher: MUSIC PLAYER row with FOLDER (choose the music folder, ini `music_folder`; default your Windows Music folder)
  and RADIO STATIONS (opens radio.txt in Notepad, creating the example list if needed).
- VR menu text shows song titles with non-English letters correctly (UTF-8).

## v0.10.0
- The music player can sit in the vehicle's cab like a car radio: on the dashboard or wherever you put it, fixed to the cab
  so it moves and turns with the vehicle.
  - VR menu, Music tab: **Place player in this cab** (in a vehicle, cockpit view). The menu closes and the card follows
    your view for 3 s ("PLACING IN THE CAB 3, 2, 1"): look at the spot. Then it stays there. One spot per vehicle (truck,
    loaders, hauler, dozer, excavator, other), saved in vrprobe.ini (`music_cab_*`). 4 on the row clears this vehicle's spot.
  - **Player in the cab**: Always (default, shown while the player is on), On changes (like the popup), or Off (the popup
    as before). **Cab player size** (default 20 cm wide) and **Placing distance** (how far ahead of your eyes it is placed,
    default 60 cm).
  - The spot is kept relative to the cab through the cockpit position lock's cab tracking, and the card is placed with the
    same view the game image was rendered with, so it stays on the dashboard while driving. It needs the cab to be tracked
    (cockpit position lock on, the default). On foot, in third person, or in a vehicle without a spot, the popup shows
    under the view as before. Hidden while the VR menu is open and in flat mode.


## v0.10.1
- Music player in the cab: no more shaking. The card used the cab as measured in the previous frame; with head coupling the
  game camera swings about its pivot as you turn your head, so that one frame old cab was a little off every frame. It now
  uses the cab of the frame being shown: that frame's own part data when the game has uploaded it, else the cockpit lock's
  prediction for it, the same cab the view is built from.
- Placing the player in a cab writes the cab parts nearest the chosen spot to vrprobe.log (size, offset and colour data of
  each box the cab is made of), to find the vehicles' own radios so the player can be put on them by itself later.

## v0.10.2
- Music player in the cab: each cab is now recognised by the layout of its own parts instead of the HUD vehicle detection.
  The detection reported most vehicles as the truck, and the excavator check sometimes switched to "excavator" while you
  sat in another vehicle, so spots were saved under the wrong vehicle, replaced each other, and the card disappeared when
  the detection changed. Now a spot belongs to the cab you placed it in (up to 32 cabs, ini `music_cab_1` ...), and the
  cab is recognised again whenever you get in, wherever the game camera sits in it.
  Spots placed with v0.10.0 / v0.10.1 are dropped: place the player once more in each vehicle.
- Not done: putting the player on the vehicles' own radios by itself. The game draws each cab as a few whole models,
  and none of them starts at the radio (the nearest model was about 40 cm from every spot placed next to a radio), so
  the mod cannot tell where the radio is. Place the card on it by hand.
- The cab part list in vrprobe.log skips unused (empty) part rows.

## v0.10.3
- New: the flat edition, `DirtTown SimHub FFB.exe`, for players without a headset. It installs the same mod files and starts
  the game without VR: the game looks and plays as normal, and the mod only reads the vehicle for the SimHub motion output
  and the force feedback. SteamVR is not needed.
  - The launcher is the settings menu, with every SimHub, force feedback and effect setting of the VR menu on three tabs
    (SIMHUB, FORCE FEEDBACK, EFFECTS). Click - / +, the mouse wheel or right click to change a value.
  - Changes apply in the running game within a second (it reloads those settings from `vrprobe.ini`), so the forces can be
    tuned while driving. The launcher shows what the game is doing (sending motion, the vehicle, the force feedback
    devices) and has a TEST FORCES button.
  - Both launchers share `vrprobe.ini`.
- Fixed: the VR edition's flat mode (F10) did not send SimHub motion, because the vehicle was only read while the VR view
  was drawn. It now reads the vehicle the same way as the flat edition.
- Both launchers now find the full game before the demo when both are installed in different Steam libraries.

## v0.10.4
- Music player in the cab: fit the card exactly over the cab's own radio. New rows in the Music tab, under "Cab player
  size": Move left / right, down / up, away / nearer (0.5 cm steps) and Turn, Tilt, Roll (1 degree steps), in the card's
  own directions. Hold 4 / 6 to repeat.
- "Cab player size" now sizes the card of the cab you sit in (0.5 cm steps, each cab keeps its own size). Outside a placed
  cab it still sets the size for new spots.
- While one of these rows is selected, the card stays visible in the cab with the menu open, so you can line it up.

## v0.10.5
- The VR menu can be moved with the mouse: hold the left button on its title ("VR OPTIONS") and drag. It turns to keep facing
  you and stays where you left it (also next time). Right click on the title puts it back in the centre.
- Music player: "Player opacity" in the Music tab (10..100 %, 5 % steps) makes the card see-through, as a popup and in the
  cab. While the row is selected in a cab, the card stays visible with the menu open.

## v0.10.6
- Music player: the card was always slightly see-through (its background was drawn at 85 %), even at 100 % opacity. It is
  now solid at 100 %, and "Player opacity" alone sets how see-through it is.

## v0.10.7
- Music player: 16 more radio stations in the default `radio.txt`, the simulator stations first: TruckersFM,
  Simulator Radio, TruckSimFM, BigRig FM (country), TruckStopRadio, 181.FM Highway 181 (country), Smooth Radio London,
  Smooth Chill, Island FM (dance) and Radio Bloodstream (rock); and synthwave, ambient and deep house: Nightride FM,
  Chillsynth FM, SomaFM Deep Space One, Ambient Sleeping Pill, SomaFM Beat Blender and laut.fm Deep House. An existing `radio.txt` is not changed: delete it (or
  add the lines by hand) to get the new list.

## v1.0
Version 1.0: v0.10.7 released as 1.0. Highlights since v0.9.98:
- Music player (v0.9.99 - v0.10.7): local music and internet radio with a popup card, keys and controller buttons. In a
  vehicle the card can sit on the cab's own radio: placed once per cab, recognised again when you get in, fine-adjusted
  in position, angle and size, with adjustable opacity. 16 more default radio stations, simulator radios first.
- Flat edition (v0.10.3): `DirtTown SimHub FFB.exe` for players without a headset: the game on the monitor with SimHub
  motion and force feedback, tuned live from the launcher. Both launchers are in the same package and share the settings.
- The VR menu can be dragged by its title with the mouse (v0.10.5).
- The VR edition's flat mode (F10) sends SimHub motion again (v0.10.3).

## v1.0.1
- Launcher checklist follows the OpenXR runtime the game will use. With FORCE off and another runtime as the system
  default (Virtual Desktop, Meta Quest Link, Pimax Play, Windows Mixed Reality, Varjo, VIVE ...), it shows
  "OPENXR RUNTIME: <name>" as OK and checks that runtime instead of SteamVR: "VIRTUAL DESKTOP RUNNING" / "META QUEST LINK
  RUNNING", or "HEADSET READY" for runtimes it cannot check. "STEAMVR INSTALLED" says it is not needed when SteamVR is
  not installed. With SteamVR in use (FORCE on, SteamVR as the default, or the OpenVR backend) the checks are as before.
- LAUNCH no longer warns "SteamVR is not running" when the game does not use SteamVR. It warns about the runtime that is
  used instead (Virtual Desktop or Meta Quest Link not running), and only when that can be checked.

## v1.0.2
- New: **Anti-aliasing (edge smoothing)** for the headset image, View tab: Off / Low / High (default) / Ultra (ini `aa_mode`
  0..3). The mod finds the jagged edges in each finished eye image and smooths them, in the style of SMAA: it follows every
  edge along its length, rebuilds the real outline of the object (the stair steps become the slanted line they stand for)
  and mixes each edge pixel with its neighbour by how much of it the outline covers. Thin lines (wires, the game's ink
  outlines) keep their colour; the pixels beside them are smoothed. Low / High / Ultra set how faint an edge is still
  smoothed and how far an edge is followed (8 / 16 / 32 pixels). It works on top of the game's own FXAA.
- New: **Downscale above 100 % render scale**, View tab: Mod (default) / Headset runtime (ini `aa_downscale`). With a render
  scale above 100 %, the mod now shrinks each eye image to the 100 % size itself, with a sharp Mitchell filter in linear
  light, instead of handing the large image to the headset runtime, which samples it with a simple filter. Supersampling
  then gives a cleaner, steadier picture for its cost. The headset also receives the smaller image.
- Cost: about 0.3 - 0.5 ms of GPU time per eye at 4472x1872 (130 % on a 3440x1440 screen) with both on (measured on an
  RTX 5090), less at lower resolutions. If the game is already at the limit of the graphics card, lower the render scale
  a step when turning them on. OpenXR only (not the experimental OpenVR backend). If the passes cannot start (no
  `d3dcompiler_47.dll`, out of video memory), the log says so and the image is copied as before.

## v1.0.3
- New: **Square pixels (headset shape)**, View tab, on by default (ini `square_pixels`). The game drew each eye in the monitor's
  shape (for example 3840x2160, 16:9) while the headset's view is nearly square (a Pimax Dream Air wants 4028x3380 per eye),
  so every pixel was about 1.5 times taller than wide: only 2160 rows for the whole vertical field of view. That gave blocky,
  stair-stepped edges and soft vertical detail that no edge smoothing can fix. The mod now tells the game a size with the
  headset's shape and the same number of pixels (for that example about 3260x2550 at 100 %), so the GPU cost stays the same
  and the detail is spread evenly. Render scale works on top of it. Flat mode keeps the monitor's shape. If the game does
  not take the new size, the mod switches the option off by itself (log: "render scale: ... back to 100 %").
- The desktop mirror window shows the eye image stretched to the window while this is on.

## v1.0.4
- Square pixels (v1.0.3) is now off by default and marked experimental: the game lays out its own UI for the monitor's
  shape, so the in-game UI was distorted, and the picture was not sharper in testing (distant objects looked a little
  worse, as the image lost horizontal pixels). Turn it on in the View tab only to try it.
- Anti-aliasing (v1.0.2) is now off by default. It runs after the game's own FXAA (which it does not replace or turn off),
  and on top of that it made little visible difference in testing. Low / High / Ultra are still in the View tab.
- The mod's downscale above 100 % render scale (v1.0.2) stays on: it was the change that visibly helped. Use it with a
  render scale above 100 %.

## v1.0.5
- Removed the anti-aliasing (edge smoothing) option from v1.0.2 and the square pixels option from v1.0.3. Neither improved
  the picture in testing (the anti-aliasing runs after the game's own FXAA, and square pixels distorted the game's UI). The
  ini keys `aa_mode` and `square_pixels` are no longer read.
- Kept: the mod's **downscale above 100 % render scale** (View tab, ini `aa_downscale`), now as its own lighter passes
  (about 0.12 ms of GPU time per eye at 4472x1872 on an RTX 5090).

## v1.0.6
- New: the music player shows a **clock** (24 h, the PC's local time), at the bottom right of the card.
- New: the player can be sized **horizontally and vertically**. Under "Cab player size" (the width) in the Music tab there is
  now a **Height** row: in a placed cab it sets that cab's card height (0.5 cm steps), otherwise the height of new spots and
  of the popup, as a percentage of the width (ini `music_height_pct`, default 31). The text is not stretched: a wider card
  gives the title and progress bar more room, and a taller card shows a large clock in the space below. Spots placed before
  keep their shape until the height is changed.

## v1.0.7
- New: **fine steps** for the music player rows. Hold **Shift** while changing a value (numpad 4 / 6, mouse click or wheel
  on the arrows, gamepad): size, height and Move rows go in 1 mm steps instead of 0.5 cm, Turn / Tilt / Roll in 0.1 degree
  instead of 1, placing distance in 1 cm, opacity in 1 %, and the popup height in 0.5 % of the width. With NumLock on,
  Windows sends Shift + numpad 4 / 6 as the arrow keys, so Left / Right arrow in the open menu are fine steps too.

## v1.0.8
- Fix: with a render scale other than 100 %, the spray can and the drill hit away from the mouse cursor (with 115 % short of it,
  towards the top left). The game aims its mouse ray with the mouse position against the window's pixel size, which the render
  scale changes, while the mouse came in the real window's units. The mod now scales the window size the game reads and the
  mouse positions it gets (events, SDL_GetMouseState, and warps back), so both agree. Mouse movement for turning is unchanged.

## v1.0.9
- New: **mouse aim marker** for the spray can, the drill and other tools aimed with the mouse (View tab, "Mouse aim marker",
  on by default, ini `aim_marker`). In the headset the mouse arrow sits on the floating UI panel, which has its own size and
  place, while the game aims along a ray from its camera through the mouse position: the two drifted apart, more towards the
  edges and in third person, where your eye is away from the game camera. A small yellow ring now shows the aim point itself in
  the world, wherever the cursor is visible; the arrow stays on the panel for the game's menus. The mod reads the scene depth
  at 64 points along the game's mouse ray each frame (a tiny compute pass) to find where the ray meets the ground or an object;
  with nothing hit (sky) the ring sits far away along the ray. It follows about 3 frames behind. OpenXR only. Log:
  `aim marker: ready` at the start, then a line every 900 frames with the hit counts and the last aim distance.

## v1.0.10
- Aim marker: it showed only in the main menu and the in-game menu, and not while using the drill or the spray can. It
  followed the Windows mouse cursor, which the game shows in menus and hides while a tool is in use (the game then draws its
  own cursor). The marker now shows exactly then: Windows cursor hidden and the mouse free (not the mode used to look around),
  with the VR menu closed. The log says `mouse: Windows cursor shown/hidden, relative mode on/off` when that changes.

## v1.0.11
- **Tools aim where you look** (replaces the v1.0.9 mouse aim marker; View tab, on by default, ini `aim_marker`). The log
  showed that in play the game keeps the mouse in relative mode (it looks around with it) and aims the spray can and the
  drill at its own mouse point, from its own camera. In the headset you see from somewhere else (in first person from the
  head, not the game's chase camera), so the drill point sat to the right of where you looked. Now the mod reads the depth
  at the centre of your view (an 8x8 patch, the median, about 3 frames behind), takes the point you look at, works out
  where that point is on the game camera's screen and puts the game's mouse point there. The tools then aim at what you
  look at, in first and third person. A small yellow ring marks the point. The game's own cursor on the UI panel may sit
  away from it: follow the ring. Only in play (relative mode on) with the VR menu closed; menus keep the normal mouse.
  Off in the View tab = the game's own mouse aiming. Log: `aim: ... looking at X m, game mouse set to U V of the window`
  every 900 frames.

## v1.0.12
- The aim ring is now for the **spray can only** (the drill is left as the game does it). "Aim where you look" from v1.0.11
  is removed: the game does not aim the spray can with the mouse point the mod set, so the spray did not land under the ring.
- The mod follows the game's tool keys: **6** takes the spray can out, **1** (hands) or any other tool key **2-5, 7-0** puts
  it away (log: `spray can: out` / `put away`). While the spray can is out:
  - head coupling and mouse smoothing leave the mouse alone (they move the game camera with mouse movement, which would also
    move the spray cursor); the view itself stays correct, as in the game's menus;
  - the yellow ring shows where the game's own mouse ray meets the world (depth read along the ray), so it should sit where
    the paint lands. The game's own cursor on the UI panel can sit a little away from it (the panel has its own size); follow
    the ring. Log: `spray aim: ... game mouse at U V of the window` every 900 frames.
- View tab row renamed "Spray can aim (key 6)", ini `aim_marker` as before.

## v1.0.13
- With the spray can out (key 6), head coupling and mouse smoothing now leave the mouse alone whether or not the ring is on.
  In v1.0.12 this only happened with "Spray can aim" on; with it off (ini `aim_marker=0`), head tracking kept moving the
  game camera through mouse movement, which also moved the spray cursor, more the further you tilted your head.

## v1.0.14
- New, experimental: **camera hook** (Comfort tab, off by default, ini `camera_hook`), ported from Patrick Veilleux's fork of
  this mod (github.com/patrix87/DirtTownVR). The mod finds the game's renderer while the game runs and hands it a copy of the
  game camera that points where the headset looks, with a field of view that covers both eyes. Head coupling (the small
  injected mouse movements) is then not needed and pauses: no calibration, no lag of the game camera behind the head, no
  prompts flipping to keyboard, and no mouse movement from head tracking. If the renderer is not found, for example after a
  game update, head coupling stays in use.
- With the hook on, the game's own direction follows only the mouse and stick, not your head. Walking direction and what your
  tools point at may therefore no longer follow where you look.
- Changed from the fork: the culling field of view no longer depends on the compass heading (it went to 170 degrees for half of
  all headings, which makes the game draw far more than needed), and the game gets its own camera back when the headset view
  stops. The spray can ring uses the game's own camera while the hook is on.
- Uses MinHook (BSD 2-clause, `MinHook-LICENSE.txt` in `mod`). The camera layout was found by the dirttown-vr-mod project (MIT).
- Log: `gamecam:` lines; `camera hook on game+0x...` when it works.

## v1.0.15
- **Camera hook** is now on by default and in the View tab. Turn it off there to go back to the head-coupled camera.
- **Vehicle detection fixed** for the game update of 14 December (build 27366926), which changed the sizes of the HUD panels the
  mod told vehicles apart by: the hauler and the large loader were reported as Truck and then as Excavator. The vehicle is now
  recognised by the layout of its cab parts, which does not depend on HUD settings; the HUD panel is the fallback. So far the
  large loader and the hauler are known. Other cabs are written to the log (`vehicle: unknown cab`) so they can be added.
- The check that takes a cab swinging on its tracks for an excavator now only looks at parts under the cab. It also counted other
  machines parked within 25 m.
- Removed the "Downscale above 100 % render scale" option (v1.0.2): it made little difference. The headset runtime scales the image.
- Log: the `game camera FOV` line was wrong when the camera was turned or tilted.

## v1.0.16
- Removed the spray can aim for now (yellow ring, View tab row, key 6 tracking, ini `aim_marker`). The spray can works as the game
  does it. The mouse position correction for render scales other than 100 % (v1.0.8) stays.
- The camera hook is now called "Camera Hook (Patrix)" in the View tab.

## v1.0.17
- **Vehicle detection** now also recognises the dozer, the truck and the excavator by their cab parts, next to the hauler and the
  large loader, all checked against the machines in the game's own log. Their new HUD panel sizes are known as the fallback.
- Removed the check that took a cab swinging on its tracks for an excavator: it still fired on the dozer, and the excavator is now
  recognised directly. An unknown cab is reported as Truck and written to the log.

## v1.0.18
Three changes from Patrick Veilleux's fork:
- **Seat held still:** the game's driver seats ride on a spring (about 3 cm) and the cockpit camera rode with them. The mod now sets
  every vehicle's seat travel to zero as the game loads it. On by default, ini `seat_still=0` turns it off (next game start).
- **Cockpit view no longer jumps** when the game takes the chase camera's near plane for a moment while you sit in the cab (the
  stick's camera recenter, hard bumps): the cab lock let go there. Log: `cockpit mode kept`.
- **Cockpit mouse lock is on by default**, and is switched on once for existing installs. Turn it off in the 1st pers. tab or the
  launcher. The flat edition no longer clears the saved setting.

## v1.0.19
- **Renders at the headset's own resolution.** Until now each eye was rendered at the monitor's size and shape, so SteamVR's
  resolution setting did nothing. On an ultrawide monitor there were far too many pixels sideways and too few up and down (a report:
  3840x1620 where SteamVR asked for 2092x2328), which also stretched the game's black outlines and its anti-aliasing. New row
  "Resolution from" in the View tab: Headset (default) or Monitor (as before), ini `headset_resolution`.
- Render scale is a percentage of that size. Headset and Monitor each keep their own value; Headset starts at 100 %
  (ini `headset_scale_pct`).
- With Headset, the HUD panel has the headset's shape (same area as before) and the desktop mirror shows the middle of the picture.
- The mouse position is corrected separately across and down.

## v1.0.20
- **Cockpit: seat forward / back** (new row in the 1st pers. tab): moves your eye forward or back in the cab, in 1 cm steps up to
  50 cm each way. It goes along the cab, not where your head points, and only acts in the cockpit view. Ini `cockpit_forward_m`.

## v1.0.21
- **Cockpit seat per vehicle** (1st pers. tab): the seat row is now "Cockpit seat: all vehicles", with a second row for the vehicle
  you are in (for example "Cockpit seat: Dozer"). Its value is added to the first one and kept per vehicle. A vehicle the mod does
  not recognise only uses the row for all vehicles. Ini `cockpit_forward_truck_m` and so on.

## v1.0.22
- **Mirrors shift with your head again.** The game draws the cab mirrors from its own camera's position. Head coupling used to move
  that camera a little when you looked around; with the camera hook it stays put, so the mirror picture froze. The mirrors are now
  reflected from where your head really is, so leaning also changes what you see. New row "Mirrors follow your head" in the
  1st pers. tab (default on), ini `mirrors_follow_head`. Log: `mirror:`.
- **Dynamic resolution works.** When the game missed the headset's rate, the runtime reported half of it (45 instead of 90 Hz) as the
  target, so the mod saw no problem and never lowered the scale. It also never saw spare time, so it could not have gone back up. It
  now remembers the headset's real rate, steps down when frames are late, and tries a step up after 20 s at full rate; a step that
  does not hold is tried again later and later. The Comfort tab shows the scale in use. Log: `dynres:`.
- **The game's HUD has its own shape and size.** It is laid out for the monitor, whatever resolution, render scale or dynamic
  resolution the 3D view uses. New row "Game HUD shape" in the View tab: Monitor (default) or Same as the 3D view, ini `hud_own_shape`.
- **Eye height offset** moved to the 1st pers. tab, next to the cockpit seat, and steps 1 cm instead of 5 cm.

## v1.0.23
- **Cockpit eye height per vehicle.** "Eye height offset" is now "Cockpit eye height: all vehicles", with a second row for the vehicle you
  are in (for example "Cockpit eye height: Hauler") that is added to it, like the cockpit seat rows. 1 cm steps, up to 50 cm each way.
  It now only acts in the cockpit view; before, it also raised the chase camera. Ini `height_offset_m`, `cockpit_height_truck_m` and so on.
- New: **Hide your character in vehicles** (1st pers. tab, default off): your character is not drawn in the cab or from outside, nor
  in the mirrors and shadows. Ini `hide_driver`. Log: `driver: hidden`.
- **Dynamic resolution is removed.** Every change of the render scale stalls the picture for a moment, which was worse than what it fixed.
  Set Render scale by hand.
- Fix: closing the VR menu stalled the game for about 0.1 s, because all settings were written to the file one by one. Only changed ones
  are written now.

## v1.0.24
- New: **SimHub / FFB menu on the monitor.** In the Flat Earth Edition, and in flat mode of the VR edition, the VR menu key (F4) or the
  gamepad menu gesture (LB + RB) shows the SimHub, FFB and FFB fx tabs of the VR menu over the game. Mouse, numpad and gamepad work as in
  the headset; the mouse stays in the menu while it is open. Log: `flat menu:`.
- Flat mode: the VR menu key and the gamepad menu gesture no longer switch back to VR; they open this menu. The VR / flat key (F10) or
  button returns to VR.
- Flat Earth Edition: closing the menu saves only the SimHub and force feedback settings, so the VR settings stay as they are.

## v1.0.25
- New: **LAUNCH FLAT** button in the launcher (above LAUNCH). The game starts in flat mode on the monitor with the headset connected;
  the VR / flat key or button switches to VR at any time, and the VR menu key shows the SimHub / FFB menu. Log:
  `flat mode: on requested (launched flat)`.
- New: **spray can crosshair offset** (VR menu, UI & input tab, "Spray can crosshair: left / right" and "up / down", 0.5 % steps of
  the window, up to 40 %; ini `spray_offset_x_pct`, `spray_offset_y_pct`). The game aims the spray can at its mouse point and draws
  its crosshair there, so the mod moves that point: crosshair and paint move together. It applies in VR while the spray can is out
  (key 6 takes it out, 1-5 and 7-0 put it away; log `spray can: out` / `put away`) and the game is in play (mouse look), not in menus.

## v1.0.26
- Fix: the **spray can crosshair offset** did nothing unless the spray can was taken out with key 6, which the mod watched for. Taken
  out any other way (mouse wheel, controller, another binding), the mod never knew. The offset now applies whenever the game is in
  play with mouse look (VR menu closed), in VR and in flat mode of the VR edition. It moves the game's mouse point, so it also moves
  where the drill aims. Log: `crosshair offset: on ...` / `off (...)`.
- The previous run's log is kept as `vrprobe.prev.log`, so a quick restart no longer wipes the run you want to report.

## v1.0.27
- **Crosshair offset reworked.** v1.0.25 and v1.0.26 moved the game's mouse point, but the game does not aim the spray can at the
  mouse in play: it sprays along its own direction. So nothing moved. The two rows (UI & input tab, now "Game HUD / crosshair:
  left / right" and "up / down", same ini keys `spray_offset_x_pct`, `spray_offset_y_pct`) now move the game HUD picture in the
  headset, crosshair included, in % of its size. Spray at a spot and move the crosshair onto where the paint lands. The mouse arrow
  moves with the HUD. The game's mouse is left as it is again.

## v1.0.28
- New: **spray can aim marker.** The game sprays along its own camera's centre line, starting at its own camera (in first person
  that is the chase camera behind you), not from where you see. So the game's crosshair on the HUD panel was off, by an amount
  that changed with distance and angle, and no fixed offset could fix it. The mod now reads the depth of the picture at 64 points
  along the game's line (a small compute pass on the left eye, 2-3 frames behind), finds where the line meets the ground or an
  object, and draws a yellow ring there. Aim with the ring, not the game's crosshair.
  - VR menu, UI & input tab: "Spray can aim marker" Off / Spray can (default) / Always (on foot, in play).
  - The mod knows the spray can is in hand from the game's own log (`tick ... belt spray`, `belt none`).
  - To read the depth, the scene's depth buffer is made readable when the game creates it.
  - Log: `aim marker: depth reader ready`, `aim marker: spray can in hand / put away`, and a line every 1800 reads with the hits.
- Removed the v1.0.27 HUD offset: the game HUD is back in place (ini `spray_offset_x_pct` / `_y_pct` are deleted).

## v1.0.29
- The game's own crosshair is now hidden while the spray can aim marker is up. The mod copies a small clear square (4.5 % of the
  HUD's height) over the middle of the HUD picture after the game draws it, so the rest of the HUD stays as it is. VR menu, UI &
  input tab: "Hide the game's crosshair with the marker" (on by default, ini `aim_hide_crosshair`). Log: `aim marker: the game's
  crosshair is hidden under ...`.

## v1.0.30
- VR menu, Comfort tab: "Head-coupled camera", "Head coupling axes" and "Recalibrate mouse sensitivity" are hidden while the camera
  hook drives the view, where they do nothing. They show again when the camera hook is turned off (View tab) or the game's renderer
  is not found. Their settings are kept.

## v1.0.31
- Launcher: two new options, **HIDE SIMHUB TAB** and **HIDE FFB AND FFB FX TABS** (one option for both force feedback tabs). They
  leave those tabs out of the VR menu from the next game start; their settings keep working. The monitor menu in flat mode still
  shows them (it has nothing else). ini `menu_hide_simhub`, `menu_hide_ffb`.

## v1.0.32
Performance work from a user's report (fast turns while digging miss frames; thanks for reading the source):
- The game's own GPU waits are now measured. The mod times the game's `SDL_WaitForGPUFences` / `SDL_WaitForGPUIdle` calls (its
  per-frame soil readback, for example), which were hidden inside "cpu" before. New log line every few seconds:
  `timing: game thread extras (avg / max ms per frame): game's own GPU waits ... (N calls), part-row copy ... (KB)`, and new
  `vrprobe_perf.csv` columns `part_copy_ms`, `part_copy_kb`, `game_gpu_wait_ms` (with diagnostics on).
- Faster part-row copy. When the game unmaps a transfer buffer that feeds the part rows (used by the cab lock), the mod copies the
  rows out of it. On D3D12 that buffer is write-combined memory, which ordinary CPU reads go through very slowly; the copy now uses
  streaming loads (SSE4.1), which read it many times faster. Its time and size are in the new log line.
- `diag_joy` is off by default and only works with `diagnostics=1`, so moving the sticks no longer writes `joyaxis` log lines.

## v1.0.33
- Launcher: **updates from GitHub.** At start the launcher asks GitHub for the latest release (Laffer/DirtTownVR). If it is newer
  than the launcher, the release zip is downloaded and unpacked next to the launcher (`update` folder, using Windows' own
  `tar.exe`) and an **UPDATE TO vX** button appears at the top right. Pressing it (game closed) copies the new files over the
  release folder, restarts the launcher and installs the new mod files into the game folder; the leftovers are deleted. Offline
  or no newer release: nothing is shown. Off with `check_updates=0` under `[launcher]` in `DirtTownVR.ini` (or
  `DirtTownSimHubFFB.ini` for the flat edition). Both launchers update the same way.
- Note: launchers before v1.0.33 do not have this, so the step to v1.0.33 is still a manual download.

## v1.0.34
- New: **adjustable field of view**, horizontal and vertical apart. VR menu, View tab: "Field of view: horizontal" and "Field of
  view: vertical", 50-100 % of the headset's own, in 5 % steps (ini `fov_horizontal_pct`, `fov_vertical_pct`). The view is
  narrowed where the mod reads the headset's view, so the game renders a narrower picture and the headset is told so: the world
  keeps its size and the edges go black (like a narrower lens), nothing is stretched. The new FOV shows at once; with "Resolution
  from" set to the headset, the render size shrinks with it (fewer pixels at the same sharpness, so less GPU work). Press 5 on
  either row (or on Render scale) to apply the new size.

## v1.0.35
- Fixed a hitch every 3.3 seconds with diagnostics on (the default). Every 300th frame the mod collected a full frame summary
  (every pass, every shader constant scanned for matrices) for the log, which cost the game thread about 4 ms on that frame: one
  long frame, then the view jumped (in an excavator turn, a 0.58 deg step among 0.43 deg ones). The summary now runs only for the
  first 60 frames and while tracing.
- Found while checking excavator turns: the game only accepts `tick_hz` 30 or 60 in its settings (other values are ignored), and
  the mod's steady game clock (Comfort tab, on by default) evens out the cab's per-frame steps (about +-13 % -> +-6 %); keep it on.

## v1.0.36
- Fixed hitching with the performance overlay on. Your on / off test (v1.0.35, excavator) showed the mod's frame hand-off waiting
  for the GPU about 5 ms every frame with the overlay on ("waiting for the GPU (command allocator)" 5.0 ms, 0.00 ms off), and only
  then frames over 14 ms appeared (0.4-0.8 %). Two causes in the headset layer, both fixed:
  - Every copy the mod sends to the GPU (the eye images, each overlay picture) took the next of only 3 command allocators; with the
    overlay redrawn every frame they wrapped within about a frame, and each new copy waited for the GPU to finish the last one.
    Now 16.
  - Each overlay picture had one upload buffer, so a picture redrawn every frame waited for last frame's copy of it. Now 3 per
    picture, used in turn.
  This also helps the VR menu, the HUD, the music panel and the aim marker, which upload the same way.

## v1.1.0
- One steady loading screen. When the game loads a site (your save, or the main menu's backdrop), the headset now shows only the
  mod's VR loading screen, from the start of the load until the world has run smoothly for 1.5 s. Before, it came and went: the
  mod's screen showed only while the game stopped drawing for 250 ms or more, and in between you saw the game's own loading screen
  with its messages (about 15 switches in one load in your last log).
  - The mod reads the start and the end of a load from the game's run log ("save: ... was made on", "... row(s) from ... recipe",
    "site '...' loaded in ...").
  - The loading picture keeps one animation from start to end, and it stays still in the room (1.6 m ahead of where you looked,
    level) instead of following your head.
  - Safety releases: 30 s after the site has loaded, or 3 minutes with no end of loading in the log.
  - The View tab's "Loading screen" setting turns this off too; flat mode is unchanged.

## v1.1.1
- Signed updates. The launcher's self-update (since v1.0.33) trusted whatever the latest GitHub release held, so a hacked GitHub
  account could have pushed a bad update to everyone. Now each release carries `DirtTownVR-vX.zip.sig`, an ECDSA P-256 signature of
  the zip made with the Dirt Town VR release key. The private key stays on the author's PC (not in the repository, not on GitHub);
  the public key is built into the launcher.
  - The launcher downloads the signature, checks the zip against it before unpacking anything, and refuses an unsigned, changed or
    wrongly signed zip ("Update refused (...): not a genuine release?"); the download is deleted.
  - Launchers 1.0.33 to 1.1.0 do not check signatures; download this version by hand once (or let them update to it), and later
    updates are checked.
  - Developers: `tools/dtsign.cpp` (CMake target `dtsign`, not shipped) makes the key and signs releases; the check is in
    `src/relsig.h`.

## v1.1.2
- Languages: French, German, Spanish and Italian next to English, in the launcher and the in-game VR menu. Click LANG next to the title
  in the launcher; the game uses the new language from its next start. Made by bret17 (github.com/bret17/DirtTownVR); the
  translations are AI-made, so corrections are welcome.
  - The texts are plain files in the `lang` folder: new languages can be added without a new build, and missing texts stay English.
  - Changes made while merging: a translated text with a wrong %s / %d is replaced by the English one instead of crashing the game,
    and values such as "Non reconnu", "No reconocido" or "Ausgewogen" are no longer drawn as an unticked checkbox in the VR menu.

## v1.1.3
- Two new settings for the cockpit view (1st pers. tab), both off by default, so nothing changes until you raise them:
  - **Body sway and bounce in the cab** (0-200 %): the view is no longer fixed rigidly to the cab; your body moves forward when you
    brake, back when you accelerate, outwards in turns, and up and down over bumps. ini `cab_sway_pct`.
  - **Stay level on slopes** (0-100 %): the cab tilts around you while your view stays level with the horizon. It fades out when the
    vehicle tips over. ini `cab_horizon_pct`.
  - Both work on top of the cockpit position and rotation locks, which stay on. Log: "cab camera: ...".

## v1.1.4
- Shorter VR menu. These moved out of it and are now set only in `vrprobe.ini` (with the game closed); their values are kept:
  - Camera Hook (Patrix): `camera_hook`
  - Both eyes every frame: `dual_eye`
  - Horizon roll: `roll_offset_deg`
  - Mirrors follow your head: `mirrors_follow_head`
- Removed the old "Cockpit position lock (sway)" option: it no longer made a visible difference. The lock is now always fully on,
  because the cab tracking, the rotation lock, body sway and the SimHub output build on it; `cab_pos_pct` in the ini is ignored.

## v1.1.5
- Fixed the pitch sent to SimHub in the cockpit view: it held the downward tilt of the game's cockpit camera (9 degrees in the
  hauler), so a motion rig leaned forward all the time. Pitch and roll now come from the cab itself. The same pitch feeds the slope
  pull of the force feedback. If you evened this out in SimHub, take that offset out again. Log: "simhub: vehicle frame from the cab".

## v1.1.6
- Grade sticks (and other thin highlighted objects) no longer get a broken black outline: double lines up close, loose specks further
  away. The game draws its outlines a fixed share of the picture height wide; a headset shows a much taller view than a monitor, so
  they came out too wide for a thin stick. They are now scaled to the headset's view.
- All of the game's black outlines are therefore thinner in VR. New setting **Outline width** (View tab, 50-300 %): 100 % is as on a
  monitor; raise it for thicker lines, up to the game's own width (the old look). ini `outline_width_pct`. Log: "outlines: ... px".
- The log report (COLLECT LOGS in the launcher) no longer holds device serial numbers (headset, base stations, controllers, radios) or your
  Windows user name in folder paths: they are replaced with `<serial 1>`, `<serial 2>`... and `<user>`. Hardware models, drivers
  and settings stay in, as they are needed to find problems.

## v1.1.7
- New: **parking camera**. A camera behind the vehicle with its picture on a screen in the cab, when reversing or always. It is off at
  first: turn it on in the new **Parking** tab of the VR menu. Six vehicles come with the camera and the screen already placed; everything
  can be changed per vehicle, and the camera can be switched off in the ones where you do not want it. Place the screen by looking at
  the spot, like the music player. On articulated vehicles the camera follows the rear section. The picture fades out a few seconds after you
  drive forward again. It draws one more view of the world, so it costs some GPU time while it is on.
- New: **first person on the dirt bike**, on by default when first person is on (backslash-area key). The view stays level and moves with the
  bike. Eye height, eye forward and smooth bumps are in the 1st person tab.
- First person on foot is smoother: the view no longer jumps on uneven ground (**Smooth rough ground**), and turning with the mouse is evened
  out (**Smooth turning**). Both are in the 1st person tab, with 0 to turn them off.
- The hooklift truck and the dirt bike are recognised as vehicles of their own, for the per vehicle settings and SimHub. The dirt bike now
  sends motion to SimHub.

## v1.1.8
- New: **Graphics** tab in the VR menu, with improvements to the game's picture. They are off at first: the switch at the top, **Graphics
  improvements**, turns them all on. Every option has its own switch ([5] on its row) and keeps its value while it is off, and
  **Graphics quality** sets how much GPU time they take.
  - **Water**: reflects the sky, the ground and machines, with waves, adjustable murkiness, and rings from raindrops while it rains.
  - **Volumetric clouds**: clouds with depth in up to three layers, which shade the ground. Amount, thickness, contrast,
    shadows and the number of layers can be set.
  - **Ground**: finer detail close by, and wet shorelines.
  - **Vehicle shader**: shine and sun glints on metal and glass.
  - **Trees and grass**: light through leaves, patches of colour, grass height, and trees that sway in the wind.
- New: vehicles are recognised by the game's own names, so detection is right away and certain. The snowmobile, drum roller, tracked carrier
  and track feeder are new, and vehicles added by the game's mods get settings of their own too.
- New launcher layout: tabs for start, controls, headset, SimHub, force feedback, effects, music and tools. LAUNCH is always in view.
- Fixed a crash that could happen while the game loaded pictures, for example of Workshop mods.
- Parts of grade sticks that lie in the same plane are kept slightly apart, against flickering colours. ini `grade_stick_fix`.

## v1.1.10
- Water reflections are smoother: the edges of what the water mirrors are no longer jagged or dotted, at every **Graphics quality**.
- Volumetric clouds are sharper, with finer detail at their edges, most of all at high **Graphics quality**. They take a little more GPU
  time there.

## v1.1.11
- Volumetric clouds are steady now: they no longer flicker or crawl while you turn your head or drive, and both eyes see exactly the same cloud.
- They show about twice as much detail at every quality setting, and cost less GPU time while you look at the sky.
