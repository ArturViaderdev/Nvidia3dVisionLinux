<a id="english"></a>

# 3dvisionlinux — NVIDIA 3D Vision shutter glasses for Vulkan games on Linux

**English** · [Español](#español)

A Vulkan layer that turns Linux games into **real geometric stereoscopic 3D** and shows them **frame-sequentially** on a 120 Hz monitor with **NVIDIA 3D Vision** shutter glasses and their USB IR emitter: 1920x1080 at 120 Hz, one refresh per eye, **60 fps per eye**.

- Each eye is a full render with its own camera (shader patching, like 3D Vision's automatic mode), not a depth-buffer reprojection.
- Works with every game that reaches Vulkan: Windows games on Proton/Wine (DX9/10/11 through DXVK, DX12 through VKD3D-Proton, Vulkan) and native Linux Vulkan games.
- 32-bit and 64-bit games: `install.sh` installs both layers (`lib3dvision_layer.so` and `lib3dvision_layer32.so`). Games that Proton runs with WineD3D (OpenGL, `PROTON_USE_WINED3D=1`) do not use Vulkan and do not get 3D.
- Drives the emitter directly through the kernel's usbfs (no libusb, no NVIDIA stereo driver needed). Any GPU vendor works; what matters is a monitor running at 100/110/120 Hz.
- Built on the same engine as [stereo3d](https://github.com/ArturViaderdev/Stereo3DSBSLinux) (SBS output); this project replaces the SBS composition with a frame-sequential presenter and the 3D Vision synchronisation.

> **Status:** tested on **Debian** (KDE, X11 session, NVIDIA RTX 3070 Ti) with the real 3D Vision glasses and emitter, in dozens of games. It should work the same on any ordinary Linux distribution (Ubuntu, Mint, Fedora Workstation, Arch, openSUSE...). On **Bazzite** and other immutable systems `install.sh` does not work as is: use `install-bazzite.sh` (see below; **not tested**). **Replay mode now works in almost every game**: see [Modes](#modes).

## Requirements

- NVIDIA 3D Vision (or 3D Vision 2) glasses and the **USB IR emitter** (USB id `0955:0007`). The RF "3D Vision Pro" kit is not supported.
- A monitor that runs **1920x1080 at 120 Hz** (100 and 110 Hz also work). 3D Vision / LightBoost monitors give the least ghosting.
- **X11 session**, game in **fullscreen** (or borderless fullscreen) on that monitor, desktop compositing off while playing (KDE: Alt+Shift+F12). Frame-sequential 3D needs one flip per refresh; a compositor breaks that.
- `g++` (C++17) to build (optional: binaries are included). Nothing else: Vulkan headers are included and libusb is not needed.

## Installation

Tested on Debian; the same on other ordinary distributions:

```sh
./install.sh               # layer + launcher + 3dvision-tool, for your user
sudo ./install-udev.sh     # once: lets your user talk to the emitter (then replug it)
```

`install.sh` builds the layer with `g++` if it is installed (otherwise it uses the binaries included in `prebuilt/`) and installs it for your user, for both Steam installed from the distribution and Steam Flatpak.

### Updating

```sh
git pull
./install.sh
```

What you compile goes to `build/`, which is not in git, so `git pull` never finds local changes. If you cloned the repository before this change and `git pull` complains about files in `build/`, run once `git checkout -- build && git pull`.

### Bazzite and other immutable systems (not tested)

On Bazzite (and Fedora Silverblue / Kinoite, SteamOS-like systems) the system is read-only and has no compiler, so `install.sh` and `install-udev.sh` do not work as they are. Use the separate installer instead:

```sh
./install-bazzite.sh            # included binaries, layer for Steam (system and Flatpak), udev rule (asks for sudo)
./install-bazzite.sh --build    # or build the layer first inside a toolbox / distrobox container
```

It installs the same files in your home folder, puts the emitter's udev rule in `/etc/udev/rules.d` (writable on these systems) and, with `--build`, compiles inside a Fedora toolbox or distrobox container with `gcc-c++`. Then extract the firmware and set the launch options as described below. **This has not been tested on Bazzite.** Things to keep in mind:

- Use **Desktop Mode**, not Game Mode: gamescope composites every frame and breaks frame-sequential 3D.
- Frame-sequential 3D needs an **X11 session** without compositing; on a Wayland session it will most likely not work.
- Set the monitor to 120 Hz in System Settings → Display (`tools/set-120hz.sh` needs X11 / xrandr).

### The emitter firmware (once)

The emitter needs a firmware that NVIDIA ships only inside its Windows driver (`nvstusb.sys`); it cannot be distributed here. Get the file from:

- a Windows installation with the 3D Vision driver: `C:\Windows\System32\drivers\nvstusb.sys`, or
- NVIDIA's standalone 3D Vision driver package for Windows (e.g. 425.31 or 452.06): extract it with `7z x <package>.exe -ofolder`.

Then:

```sh
3dvision-tool extract-fw path/to/nvstusb.sys     # or the whole extracted folder
3dvision-tool status                              # emitter found, permissions OK, firmware OK?
3dvision-tool test 10                             # glasses switch on for 10 s (no monitor sync yet)
```

The firmware is saved to `~/.config/3dvision/nvstusb.fw` and the layer loads it into the emitter automatically every time it is plugged in (the green LED turns on).

### Monitor at 120 Hz

```sh
tools/set-120hz.sh             # highest resolution available at 120 Hz (e.g. 2560x1440)
tools/set-120hz.sh DP-0 120    # or name the output / rate
```

## Tested games

Settings for these games come with the layer (`profiles/`, see *Default game profiles* under Configuration): nothing to set by hand besides the launch option.

| Game | Mode | Default profile | Notes |
|---|---|---|---|
| Earth Defense Force 6 | replay | `EDF6.exe.conf` | 60 fps per eye. In heavy moments it switches to hybrid for a moment and back to replay. Sky at infinity, HUD and crosshair on the screen plane, shadows fixed. |
| Earth Defense Force 5 | replay | `EDF5.exe.conf` | 60 fps per eye. Set the game's resolution to the same as the screen (e.g. 2560x1440), otherwise the HUD looks double. Where the game loads new pieces of the scenery it uploads data on a second GPU queue: those frames go in hybrid (`replay_uploads = fallback`), so the right eye never loses buildings; there the frame rate can dip a little. Sky at infinity, shadows fixed, lights in both eyes. |
| Burnout Revenge (Xerenge, recompiled) | replay | `burnout.conf` | Perfect in replay: full fps in both eyes, no glitches. |
| Forza Horizon 4 | replay | `ForzaHorizon4.exe.conf` | Set the game to 120 fps: each frame goes to one eye (60 fps per eye, real 3D). D3D12 on VKD3D-Proton. HUD, menus and minimap on the screen plane (`hud_flat`, `hud_separation`), maps and textures drawn by other cameras without shift (`unshift_offscreen`), shadow maps without shift. If it cannot hold 120 fps, the monitor at 100 Hz (game at 100 fps) gives it more margin. |
| Moto Racer 4 | replay | `Racer-Win64-Shipping.exe.conf` | Races in full 3D, 60 fps per eye. The screens before a race wait for the GPU mid-frame and cannot be replayed: those frames go one per eye, never to hybrid (`replay_fallback = hud`); menus flat (`flat_menus`). A few texts before the race may still look double. |
| SiN: Reloaded | replay | `SiNReloaded.exe.conf` | Every frame replayed: 60 fps per eye. |

Tried another game? Send the result (see `COMPATIBILITY.md`).

## Launch options

Steam → game properties → General → Launch options. Put the mode you want in front of the launcher (replay is the recommended one):

```
NV3D_MODE=replay /home/YOUR_USER/.local/bin/3dvision-run %command%
```

For example, with the user `ryzenpc`: `NV3D_MODE=replay /home/ryzenpc/.local/bin/3dvision-run %command%`. Use `NV3D_MODE=alternate` or `NV3D_MODE=hybrid` instead for the other modes (see [Modes](#modes)). Without `NV3D_MODE` the mode comes from the game's profile, or `default.conf` (replay if nothing is set).

The launcher sets `ENABLE_3DVISION=1` and turns DXVK's own vsync / frame limiter off (the monitor sets the pace through the layer). Native games: `NV3D_MODE=replay 3dvision-run ./game`. Lutris: System options → Command prefix: `/home/YOUR_USER/.local/bin/3dvision-run` (and `NV3D_MODE` in the environment variables).

| Case | Add in front |
|---|---|
| Recommended for almost every game | `NV3D_MODE=replay` |
| A game where replay does not work, and it can run at 120 fps | `NV3D_MODE=alternate` |
| A game where replay does not work, capped at 60 fps | `NV3D_MODE=hybrid` |
| Sync / ghosting test pattern from the start | `NV3D_TEST_PATTERN=1` |
| Vulkan 1.0 apps (older native games) | `NV3D_LEGACY=1` |

The mode can also be saved per game: `mode = replay` (or `alternate`, `hybrid`) in `~/.config/3dvision/<game>.exe.conf`.

In-game settings: **fullscreen**, **no TAA/DLSS/FSR2+/frame generation/motion blur** (they blend frames and you see double), FXAA/SMAA are fine.

## First run (tuning the glasses)

1. Start a game (or any Vulkan program fullscreen, e.g. `NV3D_PATCH=0 3dvision-run vkcube`) and press **Ctrl+Shift+F10**: test pattern, left eye white, right eye black.
2. Close your right eye: you should see **white**. Close your left eye: **black**. If it is the other way round press **Ctrl+Shift+End** (shutter invert).
3. With one eye closed, press **Ctrl+Shift+Insert / Ctrl+Shift+Delete** (shutter delay ±25 µs) until the eye that should see black sees the least grey ghost.
4. Ctrl+Shift+F10 again to go back to the game and **Ctrl+Shift+F9** to save. The delay is a property of your monitor: copy `emitter_delay_us` / `emitter_invert` into `~/.config/3dvision/default.conf` so every game uses it.
5. Then the usual depth tuning: F3/F4 separation, F5/F6 convergence (also the emitter's wheel; the emitter's button toggles 3D).

## Modes

| Mode | Per eye | Image quality | Use it for |
|---|---|---|---|
| **replay** (best) | the game's fps (60 → **60 per eye**) | both eyes real, same instant | almost every game: the first choice |
| **alternate** | **half** the game's fps (120 → 60, 60 → 30) | both eyes real, one frame apart | games where replay does not work; fine if the game can run at 120 fps |
| **hybrid** | the game's fps | one eye real, the other rebuilt from depth: **some glitches** | third option: games where replay does not work and that are capped at 60 fps |
| depth | the game's fps | both eyes rebuilt from one image and its depth | like hybrid, with more halos (hybrid is usually better) |

- **replay** — the best mode, and it now works in **almost every game**. The game renders each frame once for the left eye; the layer then submits the same GPU commands again with the right eye's camera. A game at 60 fps gives **60 fps per eye** with both eyes showing the same instant, so it looks as smooth as the game in 2D. It costs twice the GPU work of the game, so in heavy games lower some graphics settings if the frame rate drops. A few frames cannot be replayed (the game needed a GPU result in the middle of the frame); those few are shown as an alternate pair (no 2D, no freeze), and the log says why. Games that read back from the GPU constantly can still stutter in heavy scenes (EDF 6 with dozens of enemies in view): use alternate or hybrid for those.
- **alternate** — works with every game: one game frame for the left eye, the next for the right. Both eyes are real renders, but each eye gets only **half the game's frame rate**: the game must run at 120 fps for 60 per eye, and a game capped at 60 fps gives 30 per eye. Use it when replay does not work and the game can reach 120 fps.
- **hybrid** — the third option, for games where replay does not work and that are capped at 60 fps (alternate would give 30 per eye). Each game frame is rendered for one eye with the real stereo geometry, and the other eye is rebuilt from that frame's depth: 60 per eye. It has **some glitches**: small halos next to near objects, effects without depth (smoke, lasers, some particles) misplaced in the rebuilt eye, and the HUD may need `hud_separation`. Needs DXVK / VKD3D-Proton (the log says when a game is not supported).
- **depth** — both eyes rebuilt from one image and its depth; hybrid is usually better.

Whatever the mode, the monitor always gets left, right, left, right… at its refresh rate. If the game is slower, the last stereo pair is repeated: the eye order never breaks, you only see a lower frame rate.

### Replay in detail

- **Warm-up**: replay starts after `replay_warmup` seconds (default 8) in alternate, so intros, shader compilation and loading screens that would hang in replay get going first (`NV3D_REPLAY_WARMUP=0` disables it).
- **Frames that cannot be replayed** (`replay_2d_frames`): some frames cannot be drawn twice, because the game reads a result back from the GPU in the middle of the frame (in EDF 6, for example, acid spit and explosions do this). By default (`alternate`) such a frame gives the left eye only, and the next frame is drawn with the right eye's camera and completes that pair, as alternate would; the frame after that is replayed again (`N as alternate L/R` in the log). The picture never goes 2D and never freezes. `skip` skips such frames instead (the last 3D pair stays on screen; it can freeze where most frames fail), `hold_eye` keeps the last pair's right eye (one frame old), `2d` shows them flat. `auto_switch = 1` in a profile switches the game to alternate for good when replay keeps failing (off by default).
- **Hybrid while replay struggles** (`replay_fallback`): a frame that cannot be replayed costs a short wait and goes as alternate. With `replay_fallback = hybrid` (the default) the game switches to hybrid mode right after such a frame (`replay_fallback_frames = 1`: that many failed frames among the last 60), which never holds anything back and keeps the game's frame rate. While in hybrid the layer watches for what made replay fail (the game waiting for the GPU's work of that same frame, a readback), and goes back to replay after `replay_fallback_clean` frames without it (60 by default, about a second; always the same, it does not grow). Going back at once (`1`) is possible, but where frames keep failing it switches several times a second, and each switch moves things hybrid places slightly differently (clouds, menus). The log line says `switched to hybrid N times (M frames in hybrid)`. The depth machinery is prepared from the start but only runs while in hybrid; the hybrid settings of the profile (`hud_separation`, `flat_menus`, `depth_layers`) apply there. With `hud_separation = 1` the HUD stays on the screen plane in replay too (as hybrid puts it), so it does not move or look double at each switch. With `flat_menus = 1` screens without a 3D scene (title, menus) are flat in replay too (EDF 6's title text looked double). `sky_far = 1` (per game, EDF 6): the sky goes infinitely far in every mode: a sky drawn by a compute shader from each pixel's direction (a cube map read: EDF 6's sky and clouds), and everything drawn on the far plane (a sky dome with its depth pushed to the far plane, or a flat full-screen sky layer). Without it such a sky sits near the screen plane in replay and alternate, while hybrid puts it infinitely far, so it changed depth at each switch. `hud_3d = 1` (per game, EDF 6): with `hud_separation`, everything drawn over the finished scene is put on the screen plane, which flattened EDF 6's clouds (drawn into the back buffer after the scene); with this setting perspective draws behind the screen plane keep their depth, and only the HUD stays flat. `replay_fallback = off` keeps replay all the time.
- **Log**: every 5 seconds the log says how many frames were replayed, why the others were not (`replay: frames not replayed ... because`), how many submissions the frames had and how often the game was seen blocked (`game blocked: N seen idle, N after 1.5 frames, N times busy`).
- **Waits between queues**: the layer holds the signals of the frame's submissions until the second eye is replayed. A submission on another queue (DXVK's transfer / compute queue, EDF 5 every frame) that waits for one of them waits instead for a private copy of that semaphore, which the held submission signals with the same value when it finishes: the GPU order is kept and the frame can still be replayed (`waits of other submissions moved to a shadow semaphore N` in the log).
- **Detecting a blocked game**: a frame counts as not replayable only when the game stops presenting and submitting and its threads are idle (or after 1.5 frames): a game busy computing for a few ms is left alone. While the GPU replays the previous frame, each held submission is released right after its commands have been replayed, so DXVK retires its command lists one by one, as without the layer.
- **Occlusion queries**: the second eye's replay runs the frame's queries again, so for a while they read as not ready. The layer copies the first eye's results after its frame and answers those polls from the copy (`replay_query_cache`); a poll of a query already on the GPU waits for it right there (`replay_query_wait_ms`, 8 by default) instead of answering "not ready", and a poll of a query not on the GPU yet sleeps 0.5 ms first (`replay_query_throttle_ms`): games that spin on them (EDF 6, ~200000 polls a second) otherwise made DXVK flush a new submission on almost every poll. `replay_pending_queries = visible` (experimental) answers such polls as visible at once.
- **`replay_skip_shadows = 1`** (per game, experimental, needs VK_EXT_conditional_rendering): shadow maps are the same for both eyes, so the second eye skips their passes (depth-only passes whose image does not have the game's aspect ratio) and samples the first eye's maps: less GPU work. A map drawn more than once per frame or written outside a pass is drawn in both eyes (the log names it). If shadows look wrong in one eye, turn it off. **`unshift_shadows = 1`** (per game, EDF 5 / EDF 6): shadow maps (depth-only passes into an image that does not have the game's shape) are drawn without stereo shift: they are seen from the light, the same for both eyes. With the shift each eye had a slightly different shadow map, and in hybrid (one real eye per frame, alternating) the shadows on the ground jumped between two places.
- Effects that advance each time they are drawn may differ slightly between the eyes.

### Depth and hybrid in detail

- **depth**: the layer copies the scene's depth buffer right after the main pass and rebuilds both eyes from the image and the depth. It learns how the game's depth maps to distance from samples stored by the patched shaders, so convergence works in the game's units as in the other modes. Frames that draw no 3D scene (menus, loading screens) are shown in 2D instead of being warped by an old depth buffer. Scenes drawn in several stages that clear the depth (several cameras: EDF, Unity games) are combined pixel by pixel, each with its own projection; a depth buffer that is upside down (Unity) is detected by comparing its edges with the image, and a scene shown with black bars (16:10 or 4:3 in a 16:9 window) is placed between them.
- **hybrid**: half of the images shown are real, and the background uncovered next to near objects comes from the last real image of that eye (one frame old, seen from the right place) instead of being invented: far fewer halos than depth. Menus and loading screens without a 3D scene are shown exactly as in alternate. `flat_menus = 1` (per game): screens without a 3D scene are drawn without stereo shift, for games whose 2D menus would otherwise sit far behind the screen (EDF 6).
- **Scene stages**: each clear of the scene depth starts a stage with its own projection, and so does going on in another depth image; a pass that goes back to the image of an earlier stage continues that stage. Where several stages have depth, the latest one wins; `depth_layers = nearest` (per game, EDF 6) takes the nearest instead.
- **HUD separation** (depth and hybrid, **experimental, off by default**: `hud_separation = 1` in the game's profile): DXVK / VKD3D games draw the finished scene into their back buffer and the HUD on top; the layer copies that image right after the scene arrived and rebuilds the eyes from the scene alone, with the HUD, crosshair, markers and menus on the screen plane (log: `HUD separation: on`). It keeps the copies of the last 3 frames and uses the one that matches each frame (games that record on several threads, such as EDF 6, present frames in another order); the HUD drawn after the copy is rendered without stereo shift in the real eyes too. It handles 8-bit and 10-bit back buffers (Unreal games), with or without MSAA, and games that draw into two or three back buffers in turn (MotorStorm on RPCS3; log: `the game draws into several back buffers in turn`). The copy is taken after the first draw into the back buffer; if the copies do not fit, the layer tries after the 2nd, 3rd... draw by itself (log: `now trying the copy after back buffer draw N`). **Ctrl+Shift+Scroll Lock** cycles off → automatic → copy after draw 1, 2 ... 6 → off; Ctrl+Shift+F9 saves it in the profile (`hud_separation`, `hud_split`).

## In-game hotkeys (Ctrl + Shift + …)

| Key | Action |
|---|---|
| F3 / F4 | less / more separation |
| F5 / F6 | less / more convergence |
| F1 / F2 | HUD closer / farther |
| F7 | swap eyes (image) |
| F8 | 3D on/off |
| F9 | save this game's profile |
| F10 | test pattern on/off |
| F11 | capture: game image + left + right eye (PPM; the 5 previous ones are kept as `<game>_1_*` … `<game>_5_*`) |
| F12 | start / stop recording a 3D video (full SBS) |
| Pause | Unreal shadow corrections on/off (`fix_shadows`) |
| Scroll Lock | depth / hybrid: HUD separation off → automatic → copy after draw 1 ... 6 (`hud_separation`, `hud_split`) |
| B | start / stop the live stream (gamestreamd: Twitch / YouTube) |
| Insert / Delete | shutter delay +25 / −25 µs |
| End | shutter invert |
| PgUp / PgDn / Home | zoom in / out / reset |

Emitter: wheel = separation, wheel with button pressed = convergence, button = 3D on/off.

## Recording 3D videos

**Ctrl+Shift+F12** starts and stops recording the game as a **full side-by-side** video (left eye | right eye), with the desktop sound, ready for any SBS player (e.g. [3dvision-play](https://github.com/ArturViaderdev/3dvisionvideoplayer)) or 3D TV/glasses.

- Needs `ffmpeg` (`sudo apt install ffmpeg`) and the game started with `3dvision-run` (it starts `3dvision-recorder` in the background).
- Encoded on the graphics card with **NVENC (HEVC)**: small impact on the game. The layer scales both eyes into one image on the GPU and reads it back; a separate thread hands it to ffmpeg. Without NVENC it falls back to libx264 on the CPU (slower).
- Files: `~/Videos/3dvision/<Game>-<date>-sbs.mkv` (or `~/Vídeos/...`), constant 60 fps, tagged as side-by-side. Change it with `record_dir`, the size of each eye with `record_width` / `record_height` (default 1920x1080 → 3840x1080 video, `0` = display size), `record_fps`, and `record = 1` to record from the start (`default.conf.example`).
- The log tells when it starts/stops, frames written and dropped; the recorder's own log is `~/.cache/3dvision/recorder.log`.

## Live streaming (Twitch / YouTube)

The 3D picture can be streamed live to **Twitch, YouTube or both at once** with **gamestreamd**, the daemon of the gamecapture project (`gamecapture` folder): it already does the encoding (NVENC), the audio (game + microphone), the stream keys and one connection per destination. The layer sends it the stereo picture **side by side**, so viewers watch it flat or in 3D with any SBS player or headset.

- Default: **half SBS 1920x1080 at 60 fps** (each eye squeezed to 960x1080, the usual YouTube/TV 3D format). The size and fps are gamestreamd's (`resolution`, `fps` in `~/.config/gamestream/gamestream.conf`); `stream_sbs = full` in the layer's configuration makes each eye that size instead (3840x1080).
- Start gamestreamd (`systemctl --user enable --now gamestreamd`), set your keys in `gamestream.conf` (`service = ambos` for both), and launch the game as usual with the 3D layer (not with gamecapture's `gamestream` wrapper: its own capture would see the alternating eyes, and its hotkey Ctrl+Shift+F9 is the 3D profile save).
- **Ctrl+Shift+B** in the game starts and stops the stream; `gamestreamd toggle` / `gamestreamd status` from the desktop too. The log says `live streaming: ...` (connected, start, size, pairs sent and skipped).
- Zero-copy like gamecapture: both eyes are blitted side by side into exportable VRAM on the GPU, right after each pair, and gamestreamd imports that memory in CUDA for NVENC. The game never waits: if the encoder is behind, pairs are skipped. Works in every mode (alternate, replay, depth, hybrid) and with 3D video playback.
- gamestreamd's camera (`camera = yes`) appears in both eyes: the layer tells the daemon the picture is side by side, so it puts the camera in the same corner of each eye, at screen depth and with the right proportions (needs the gamestreamd built from the current gamecapture; an older one puts it in one eye only). `stream = 0` turns the connection off.

## Configuration

`~/.config/3dvision/default.conf` (see `default.conf.example`), per-game `~/.config/3dvision/<Game.exe>.conf` (F9), and `NV3D_<KEY>=value` environment variables for any key (`NV3D_SEPARATION`, `NV3D_EMITTER_DELAY_US`…). Short aliases: `NV3D_SEP`, `NV3D_CONV`, `NV3D_SWAP`, `NV3D_HUD`, `NV3D_DELAY`.

**Default game profiles**: `profiles/<Game.exe>.conf` in this repository are tested settings for those games. The installer copies them to `~/.config/3dvision/defaults/` (renewed on every install). The layer reads `default.conf`, then the game's default profile, then your own `<Game.exe>.conf`, which wins key by key: delete a key from your profile (or the whole profile) to use the default one. The log says `(over the shipped default profile)` when there is one.

## Logs and diagnostics

`~/.config/3dvision/logs/<Game>.log`:

- `presenter queue: own queue, present wait: yes` — best case: the presenter has its own GPU queue and exact flip timing (`VK_KHR_present_wait`). Without present wait the eye sync comes from vsync timing; if the eyes look swapped use Ctrl+Shift+End.
- `display 120.0 Hz (60.0 per eye) | game pairs shown 60.0/s` — every 5 s.
- `3D Vision: emitter ON | display 119.982 Hz (locked) | ... dropped display frames N` — every 10 s. `dropped display frames` should stay near 0; if it grows, the display is missing refreshes (compositor on, window not fullscreen, another monitor driving vsync).
- `WARNING the display runs at 60 Hz` — the monitor is not at 100–120 Hz.
- `the emitter needs its firmware` / `cannot open /dev/bus/usb/...` — see Installation.

`3dvision-tool status` checks the emitter outside games.

## Unreal Engine shadows (`fix_shadows`)

In Unreal Engine games the shadows (and other effects) are computed afterwards, in full-screen passes that rebuild each pixel's 3D position from the depth buffer with the camera's inverse matrix. That matrix knows nothing about the stereo shift, so each eye looked up the shadow in the wrong place (shifted or doubled shadows). Also, the shadow maps themselves were drawn shifted for each eye, although they are seen from the light. `fix_shadows` (on by default, `auto`) fixes both while the game runs:

- **Screen-space rebuilds**: when the game creates a fragment or compute shader, the layer looks for the rebuild pattern (`ScreenPos.x × SceneDepth` then multiplied by a matrix together with the y term) and changes it to `ScreenPos.x × SceneDepth − k · (SceneDepth − convergence)`, undoing the shift of that eye. It is done before the driver compiles the shader, so there is no wrong frame and no cost while playing. The pattern is very specific (5 shaders of 457 in EDF World Brothers 2: its shadow projections), so it is active in every game.
- **Material position rebuilds**: Unreal's materials (base pass, forward / translucent) also rebuild their world position from the pixel, `mul(float4(SvPosition.xyz, 1), SVPositionToTranslatedWorld)`. Shifted, that position lands beside the surface; inside an object the volumetric lightmap (sky / indirect light) is black, so faces in shadow went black in one eye. The layer replaces `SvPosition.x` there by `SvPosition.x − k · (1 − convergence / W) · viewport width / 2` (W from `SvPosition.w`; the viewport width is that of the G-buffer pass, logged as `scene viewport`). Deferred decals and lights do the same with the depth read from a texture (`mul(float4(SvPosition.xy, SceneDepth, 1), SvPositionToDecal)`): there the correction is applied at the divide by the result's w, which is 1 / W (a blood decal on a wall showed in one eye only in Warhammer 40,000: Boltgun 2).
- **Shadow maps**: Unreal draws them in 16-bit depth and the scene's depth pre-pass in 32-bit, so 16-bit depth-only pipelines are left unshifted. Only in Unreal games (`*-Shipping.exe`) or with `fix_shadows = 1`. Pipelines are recognised both with dynamic rendering (DXVK, VKD3D-Proton) and with classic render passes (native Vulkan games: the layer records what each subpass draws into). For games whose shadow maps are not 16-bit, `shift_shadows = 0` leaves every depth-only pipeline unshifted (a game with a depth pre-pass would then lose its depth match: try it per game).
- **Ctrl+Shift+Pause** turns the corrections on/off in game to compare. The log says how many shaders were corrected (`fix_shadows: N shaders corrected...`). `fix_shadows = 0` disables everything.

## Lights on in one eye only (`occlusion_queries`)

Some games switch lights, coronas or flares on and off with an occlusion query: they draw a small test object at the light and count the pixels that pass the depth test. Each eye sees the scene from its own side, so a torch half hidden behind its bowl or a corner can be visible to one eye and hidden to the other, and the light is on in one eye only (in Serious Sam Fusion it swaps eyes when the torch comes nearer than the convergence). `occlusion_queries = visible` in the game's profile makes every occlusion query report "visible": both eyes get the light. The log says how many queries the game reads and how many come back hidden (`occlusion queries: N read/s, X% hidden`). The cost: a flare behind a wall may show through it.

Tools to look into other games:

1. `NV3D_DUMP_SHADERS=1 3dvision-run %command%` (or `dump_shaders = 1`) saves every shader once in `~/.cache/3dvision/shaders/<Game>/` (`<hash>.<stage>.spv` + `pipelines.txt`: shaders, vertex inputs, attachments and depth format of each pipeline).
2. `3dvision-tool shader-fix [folder]` lists exactly the shaders `fix_shadows` corrects.
3. `3dvision-shader-scan [folder] [-v] [--varyings]` is a wider search (any texture × screen position × uniform data) with the location of the matrices, to find other passes; `--dis <hash>` disassembles one (needs `spirv-tools`).

## How it works

1. **Shader patching**: every vertex/tessellation/geometry shader shifts geometry by depth, `x += eye · separation · (w − convergence)`.
2. **Virtual swapchain**: the game renders into images owned by the layer. On each present they become one eye (alternate) or both eyes (replay) of a stereo pair (triple buffered).
3. **Presenter thread** on its own Vulkan queue owns the real swapchain (FIFO, vsync) and presents left/right on every refresh, so the game's GPU work never delays a flip.
4. **Synchronisation**: the presenter reports which eye reached the screen at each vblank (`vkWaitForPresentKHR`); a PLL models the display clock (≈20 µs jitter in simulation) and a high-priority thread sends the emitter the eye command at every vblank (+ your delay). Emitter protocol from [libnvstusb](https://github.com/eruffaldi/libnvstusb) (Bjoern Paetzel, Johann Baudy).

## Known limitations

- OpenGL-only games: no. Mesh-shader geometry stays flat.
- Wayland and gamescope (Steam Game Mode, Bazzite's Game Mode): they composite every frame, which breaks frame-sequential 3D. Use an X11 session.
- Tested on Debian only; Bazzite / immutable systems are not tested (`install-bazzite.sh`).
- Ghosting depends on the monitor; non-LightBoost panels show more.
- Replay: effects that advance each time they are drawn may differ between eyes; games that read back from the GPU constantly can stutter in heavy scenes (use alternate or hybrid).

## Layout

```
src/layer.cpp          Vulkan layer: virtual swapchain, replay/alternate, stereo pairs, presenter thread
src/emitter.cpp        3D Vision emitter (usbfs), firmware, vblank PLL and sync thread
src/spirv_patch.cpp    SPIR-V patcher (stereo shift)
src/spirv_screenfix.cpp  screen-space position rebuild correction (fix_shadows)
src/stream.inc         live streaming through gamestreamd (gamecapture); src/gamestream_protocol.h its protocol
src/config.cpp         configuration, profiles, logs, hotkeys
src/output.cpp         optional own output window (X11)
tools/3dvision-tool    firmware extraction, status, glasses test, shader-fix
tools/3dvision-recorder  host side of the video recording (ffmpeg)
tools/3dvision-shader-scan  finds screen-space position rebuilds in dumped shaders (Unreal shadows)
tools/3dvision-run     launcher;  tools/set-120hz.sh  monitor mode
udev/                  udev rule (install-udev.sh)
install.sh / install-bazzite.sh  installers (ordinary distributions / Bazzite and immutable systems, untested)
profiles/              default settings of the tested games
prebuilt/              included binaries, for systems without a compiler (./build.sh --prebuilt renews them); build/ is your own build, not in git
tests/                 Vulkan test app (APP_DEPTH=1: 3D scene with depth, APP_MOVE=1, APP_STAGES=1/2: far/near cameras (2: the far one only every other second), APP_UNITY=1: upside-down 16:10 scene with bars, APP_DXVK=1/2/3: back buffer + HUD like DXVK (2: MSAA resolved in the pass, 3: MSAA drawn from secondary command buffers, as EDF 6), APP_BB10=1: 10-bit back buffer, APP_BB2=1: two back buffers in turn, APP_SHADOW=1: depth-only shadow-map pass, read back every 100 frames, APP_OCC=1/2: occlusion queries polled after each present (2: this frame's), APP_TL=1/2: DXVK-like timeline semaphore with 4 submissions per frame and a thread that waits for each value (2: the frame also waits for a held value), APP_PANEL=1: translucent HUD panel, APP_PRE=1: first back buffer draw is not the scene, APP_STAGES=3: main scene, a layer with another camera in a second depth image, main scene again (like EDF 6), APP_MENU_AT=N), sync simulation
```

License note: the emitter firmware belongs to NVIDIA and is never included; you extract it from your own copy of the driver.

---

<a id="español"></a>

# 3dvisionlinux — gafas NVIDIA 3D Vision para juegos Vulkan en Linux

[English](#english) · **Español**

Capa Vulkan que convierte los juegos de Linux en **3D estereoscópico geométrico real** y los muestra en **secuencia de fotogramas** en un monitor de 120 Hz con las gafas de obturación **NVIDIA 3D Vision** y su emisor USB de infrarrojos: 1920x1080 a 120 Hz, un refresco para cada ojo, **60 fps por ojo**.

- Cada ojo es un render completo con su propia cámara (parcheo de shaders, como el modo automático de 3D Vision), no una reproyección del buffer de profundidad.
- Funciona con todo juego que llegue a Vulkan: juegos de Windows con Proton/Wine (DX9/10/11 vía DXVK, DX12 vía VKD3D-Proton, Vulkan) y juegos nativos Vulkan.
- Juegos de 32 y de 64 bits: `install.sh` instala las dos capas (`lib3dvision_layer.so` y `lib3dvision_layer32.so`). Los juegos que Proton ejecuta con WineD3D (OpenGL, `PROTON_USE_WINED3D=1`) no usan Vulkan y no tienen 3D.
- Controla el emisor directamente con usbfs del kernel (sin libusb ni driver estéreo de NVIDIA). Vale cualquier marca de GPU; lo importante es un monitor a 100/110/120 Hz.
- Usa el mismo motor que [stereo3d](https://github.com/ArturViaderdev/Stereo3DSBSLinux) (salida SBS); aquí la composición SBS se sustituye por un presentador secuencial y la sincronización 3D Vision.

> **Estado:** probado en **Debian** (KDE, sesión X11, NVIDIA RTX 3070 Ti) con las gafas y el emisor 3D Vision reales, en decenas de juegos. Debería funcionar igual en cualquier distribución Linux normal (Ubuntu, Mint, Fedora Workstation, Arch, openSUSE...). En **Bazzite** y otros sistemas inmutables `install.sh` no funciona tal cual: usa `install-bazzite.sh` (ver más abajo; **sin probar**). **El modo replay ahora funciona en casi todos los juegos**: ver [Modos](#modos).

## Requisitos

- Gafas NVIDIA 3D Vision (o 3D Vision 2) y el **emisor USB de infrarrojos** (id USB `0955:0007`). El kit por radio "3D Vision Pro" no es compatible.
- Un monitor que funcione a **1920x1080 a 120 Hz** (100 y 110 Hz también valen). Los monitores 3D Vision / LightBoost dan menos fantasma.
- **Sesión X11**, juego a **pantalla completa** (o ventana sin bordes a pantalla completa) en ese monitor y composición del escritorio desactivada mientras juegas (KDE: Alt+Shift+F12). El 3D secuencial necesita un cambio de imagen por refresco; un compositor lo rompe.
- `g++` (C++17) para compilar (opcional: hay binarios incluidos). Nada más: las cabeceras de Vulkan van incluidas y no hace falta libusb.

## Instalación

Probado en Debian; igual en otras distribuciones normales:

```sh
./install.sh               # capa + lanzador + 3dvision-tool, para tu usuario
sudo ./install-udev.sh     # una vez: permite a tu usuario usar el emisor (luego desenchúfalo y enchúfalo)
```

`install.sh` compila la capa con `g++` si está instalado (si no, usa los binarios incluidos en `prebuilt/`) y la instala para tu usuario, tanto para el Steam de la distribución como para Steam Flatpak.

### Actualizar

```sh
git pull
./install.sh
```

Lo que compilas va a `build/`, que no está en git, así que `git pull` nunca encuentra cambios locales. Si clonaste el repositorio antes de este cambio y `git pull` se queja de archivos de `build/`, ejecuta una vez `git checkout -- build && git pull`.

### Bazzite y otros sistemas inmutables (sin probar)

En Bazzite (y Fedora Silverblue / Kinoite, sistemas tipo SteamOS) el sistema es de solo lectura y no tiene compilador, así que `install.sh` e `install-udev.sh` no funcionan tal cual. Usa el instalador aparte:

```sh
./install-bazzite.sh            # binarios incluidos, capa para Steam (del sistema y Flatpak), regla udev (pide sudo)
./install-bazzite.sh --build    # o compila antes la capa dentro de un contenedor toolbox / distrobox
```

Instala los mismos archivos en tu carpeta personal, pone la regla udev del emisor en `/etc/udev/rules.d` (escribible en estos sistemas) y, con `--build`, compila dentro de un contenedor toolbox o distrobox de Fedora con `gcc-c++`. Después extrae el firmware y pon las opciones de lanzamiento como se explica más abajo. **No está probado en Bazzite.** Ten en cuenta:

- Usa el **Modo Escritorio**, no el Modo Juego: gamescope compone cada fotograma y rompe el 3D secuencial.
- El 3D secuencial necesita una **sesión X11** sin composición; en una sesión Wayland lo más probable es que no funcione.
- Pon el monitor a 120 Hz en Preferencias del sistema → Pantalla (`tools/set-120hz.sh` necesita X11 / xrandr).

### El firmware del emisor (una vez)

El emisor necesita un firmware que NVIDIA solo incluye dentro de su driver de Windows (`nvstusb.sys`); no se puede distribuir aquí. Saca el archivo de:

- una instalación de Windows con el driver 3D Vision: `C:\Windows\System32\drivers\nvstusb.sys`, o
- el paquete independiente del driver 3D Vision para Windows (p. ej. 425.31 o 452.06): descomprímelo con `7z x <paquete>.exe -ocarpeta`.

Después:

```sh
3dvision-tool extract-fw ruta/a/nvstusb.sys       # o la carpeta descomprimida entera
3dvision-tool status                              # ¿emisor encontrado, permisos y firmware bien?
3dvision-tool test 10                             # las gafas se activan 10 s (aún sin sincronizar con el monitor)
```

El firmware se guarda en `~/.config/3dvision/nvstusb.fw` y la capa lo carga en el emisor automáticamente cada vez que se enchufa (se enciende el LED verde).

### Monitor a 120 Hz

```sh
tools/set-120hz.sh             # la mayor resolucion disponible a 120 Hz (p. ej. 2560x1440)
tools/set-120hz.sh DP-0 120    # o indica la salida / frecuencia
```

## Juegos probados

Los ajustes de estos juegos vienen con la capa (`profiles/`, ver *Perfiles predeterminados de juegos* en Configuración): no hay que ajustar nada a mano aparte del parámetro de lanzamiento.

| Juego | Modo | Perfil predeterminado | Notas |
|---|---|---|---|
| Earth Defense Force 6 | replay | `EDF6.exe.conf` | 60 fps por ojo. En momentos pesados pasa un instante a hybrid y vuelve a replay. Cielo en el infinito, HUD y mirilla en el plano de la pantalla, sombras corregidas. |
| Earth Defense Force 5 | replay | `EDF5.exe.conf` | 60 fps por ojo. Pon la resolución del juego igual que la de la pantalla (por ejemplo 2560x1440); si no, el HUD se ve doble. Donde el juego carga piezas nuevas del escenario sube datos por una segunda cola de la gráfica: esos fotogramas van en hybrid (`replay_uploads = fallback`) y el ojo derecho nunca pierde edificios; ahí los fps pueden bajar un poco. Cielo en el infinito, sombras corregidas, luces en los dos ojos. |
| Burnout Revenge (Xerenge, recompilado) | replay | `burnout.conf` | Perfecto en replay: todos los fps en los dos ojos, sin fallos. |
| Forza Horizon 4 | replay | `ForzaHorizon4.exe.conf` | Pon el juego a 120 fps: cada fotograma va a un ojo (60 fps por ojo, 3D real). D3D12 sobre VKD3D-Proton. HUD, menús y minimapa en el plano de la pantalla (`hud_flat`, `hud_separation`), mapas y texturas de otras cámaras sin desplazamiento (`unshift_offscreen`), mapas de sombra sin desplazamiento. Si no aguanta 120 fps, con el monitor a 100 Hz (juego a 100 fps) tiene más margen. |
| Moto Racer 4 | replay | `Racer-Win64-Shipping.exe.conf` | Carreras en 3D completo, 60 fps por ojo. Las pantallas de antes de la carrera esperan a la gráfica a mitad de fotograma y no se pueden repetir: esos fotogramas van uno a cada ojo, nunca a hybrid (`replay_fallback = hud`); menús planos (`flat_menus`). Algún texto de antes de la carrera aún puede verse doble. |
| SiN: Reloaded | replay | `SiNReloaded.exe.conf` | Todos los fotogramas en replay: 60 fps por ojo. |

¿Has probado otro juego? Envía el resultado (ver `COMPATIBILITY.md`).

## Parámetros de lanzamiento

Steam → propiedades del juego → General → Opciones de lanzamiento. Pon delante del lanzador el modo que quieras (replay es el recomendado):

```
NV3D_MODE=replay /home/TU_USUARIO/.local/bin/3dvision-run %command%
```

Por ejemplo, con el usuario `ryzenpc`: `NV3D_MODE=replay /home/ryzenpc/.local/bin/3dvision-run %command%`. Para los otros modos usa `NV3D_MODE=alternate` o `NV3D_MODE=hybrid` (ver [Modos](#modos)). Sin `NV3D_MODE`, el modo sale del perfil del juego o de `default.conf` (replay si no hay nada).

El lanzador pone `ENABLE_3DVISION=1` y desactiva el vsync / limitador propios de DXVK (el ritmo lo marca el monitor a través de la capa). Juegos nativos: `NV3D_MODE=replay 3dvision-run ./juego`. Lutris: Opciones del sistema → Prefijo del comando: `/home/TU_USUARIO/.local/bin/3dvision-run` (y `NV3D_MODE` en las variables de entorno).

| Caso | Añadir delante |
|---|---|
| Recomendado para casi todos los juegos | `NV3D_MODE=replay` |
| Un juego en el que replay no funciona y que puede ir a 120 fps | `NV3D_MODE=alternate` |
| Un juego en el que replay no funciona, limitado a 60 fps | `NV3D_MODE=hybrid` |
| Patrón de prueba de sincronización / fantasma desde el inicio | `NV3D_TEST_PATTERN=1` |
| Apps Vulkan 1.0 (juegos nativos antiguos) | `NV3D_LEGACY=1` |

El modo también se puede guardar por juego: `mode = replay` (o `alternate`, `hybrid`) en `~/.config/3dvision/<juego>.exe.conf`.

Ajustes del juego: **pantalla completa**, **sin TAA/DLSS/FSR2+/generación de fotogramas/desenfoque de movimiento** (mezclan fotogramas y se ve doble); FXAA/SMAA sí.

## Primera prueba (ajustar las gafas)

1. Arranca un juego (o cualquier programa Vulkan a pantalla completa, p. ej. `NV3D_PATCH=0 3dvision-run vkcube`) y pulsa **Ctrl+Shift+F10**: patrón de prueba, ojo izquierdo blanco, derecho negro.
2. Cierra el ojo derecho: debes ver **blanco**. Cierra el izquierdo: **negro**. Si es al revés pulsa **Ctrl+Shift+Fin** (invertir obturador).
3. Con un ojo cerrado, pulsa **Ctrl+Shift+Insert / Ctrl+Shift+Supr** (retardo del obturador ±25 µs) hasta que el ojo que debe ver negro vea el mínimo fantasma gris.
4. Ctrl+Shift+F10 otra vez para volver al juego y **Ctrl+Shift+F9** para guardar. El retardo depende de tu monitor: copia `emitter_delay_us` / `emitter_invert` a `~/.config/3dvision/default.conf` para que valga en todos los juegos.
5. Luego el ajuste de profundidad de siempre: F3/F4 separación, F5/F6 convergencia (también con la rueda del emisor; su botón activa/desactiva el 3D).

## Modos

| Modo | Por ojo | Imagen | Para qué |
|---|---|---|---|
| **replay** (el mejor) | los fps del juego (60 → **60 por ojo**) | los dos ojos reales, mismo instante | casi todos los juegos: la primera opción |
| **alternate** | **la mitad** de los fps del juego (120 → 60, 60 → 30) | los dos ojos reales, con un fotograma de diferencia | juegos en los que replay no funciona; bien si el juego llega a 120 fps |
| **hybrid** | los fps del juego | un ojo real y el otro reconstruido con la profundidad: **algunos fallos** | tercera opción: juegos en los que replay no funciona y limitados a 60 fps |
| depth | los fps del juego | los dos ojos reconstruidos de una imagen y su profundidad | como hybrid, con más halos (hybrid suele ser mejor) |

- **replay** — el mejor modo, y ahora funciona en **casi todos los juegos**. El juego dibuja cada fotograma una vez para el ojo izquierdo y la capa vuelve a enviar los mismos comandos a la GPU con la cámara del ojo derecho. Un juego a 60 fps da **60 fps por ojo** y los dos ojos ven el mismo instante, así que va tan fluido como el juego en 2D. Cuesta el doble de trabajo de GPU que el juego, así que en juegos pesados baja algún ajuste gráfico si bajan los fps. Unos pocos fotogramas no se pueden repetir (el juego necesitaba un resultado de la GPU a mitad de fotograma); esos se muestran como un par en alternate (ni 2D ni congelado) y el registro dice por qué. Los juegos que leen de la GPU constantemente pueden dar tirones en escenas pesadas (EDF 6 con decenas de enemigos a la vista): para esos, alternate o hybrid.
- **alternate** — funciona con todos los juegos: un fotograma del juego para el ojo izquierdo y el siguiente para el derecho. Los dos ojos son renders reales, pero cada ojo recibe solo **la mitad de los fps del juego**: el juego tiene que ir a 120 fps para dar 60 por ojo, y un juego limitado a 60 fps da 30 por ojo. Úsalo cuando replay no funcione y el juego llegue a 120 fps.
- **hybrid** — la tercera opción, para juegos en los que replay no funciona y que están limitados a 60 fps (en alternate darían 30 por ojo). Cada fotograma del juego se dibuja para un ojo con la geometría estéreo real, y el otro ojo se reconstruye con la profundidad de ese fotograma: 60 por ojo. Tiene **algunos fallos**: pequeños halos junto a objetos cercanos, efectos sin profundidad (humo, láseres, algunas partículas) mal colocados en el ojo reconstruido, y el HUD puede necesitar `hud_separation`. Necesita DXVK / VKD3D-Proton (el registro avisa si un juego no es compatible).
- **depth** — los dos ojos reconstruidos de una imagen y su profundidad; hybrid suele ser mejor.

Sea cual sea el modo, el monitor recibe siempre izquierdo, derecho, izquierdo, derecho… a su frecuencia. Si el juego va más lento se repite el último par: el orden de los ojos nunca se rompe, solo ves menos fps.

### Replay en detalle

- **Calentamiento**: replay empieza tras `replay_warmup` segundos (8 por defecto) en alternate, para que las intros, la compilación de shaders y las pantallas de carga que se colgarían en replay arranquen primero (`NV3D_REPLAY_WARMUP=0` lo desactiva).
- **Fotogramas que no se pueden repetir** (`replay_2d_frames`): algunos fotogramas no se pueden dibujar dos veces, porque el juego lee un resultado de la gráfica a mitad del fotograma (en EDF 6, por ejemplo, el ácido y las explosiones). Por defecto (`alternate`) ese fotograma da solo el ojo izquierdo, y el siguiente se dibuja con la cámara del ojo derecho y completa ese par, como en alternate; el de después vuelve a repetirse (`N as alternate L/R` en el registro). La imagen nunca pasa a 2D ni se congela. `skip` omite esos fotogramas en su lugar (sigue en pantalla el último par 3D; puede congelarse donde fallan casi todos), `hold_eye` conserva el ojo derecho del último par (de un fotograma antes) y `2d` los muestra planos. `auto_switch = 1` en un perfil pasa el juego a alternate para siempre cuando replay falla mucho (desactivado por defecto).
- **Hybrid mientras replay va mal** (`replay_fallback`): un fotograma que no se puede repetir cuesta una pequeña espera y va en alternate. Con `replay_fallback = hybrid` (por defecto) el juego pasa al modo hybrid justo después de un fotograma así (`replay_fallback_frames = 1`: cuántos fallos entre los últimos 60), que no retiene nada y mantiene los fps del juego. Mientras está en hybrid, la capa vigila lo que hacía fallar a replay (el juego esperando el trabajo de la gráfica de ese mismo fotograma, una lectura) y vuelve a replay tras `replay_fallback_clean` fotogramas sin eso (60 por defecto, un segundo más o menos; siempre lo mismo, no crece). Volver enseguida (`1`) es posible, pero donde los fotogramas fallan seguido cambia varias veces por segundo, y cada cambio mueve un poco lo que hybrid coloca distinto (nubes, menús). El registro dice `switched to hybrid N times (M frames in hybrid)`. La maquinaria de profundidad se prepara desde el principio pero solo trabaja en hybrid; allí valen los ajustes de hybrid del perfil (`hud_separation`, `flat_menus`, `depth_layers`). Con `hud_separation = 1` el HUD queda en el plano de la pantalla también en replay (como lo pone hybrid), así no se mueve ni se ve doble en cada cambio. Con `flat_menus = 1` las pantallas sin escena 3D (título, menús) se ven planas también en replay (en EDF 6 el texto del título se veía doble). `sky_far = 1` (por juego, EDF 6): el cielo va infinitamente lejos en todos los modos: un cielo dibujado por un compute shader a partir de la dirección de cada píxel (lectura de un cube map: el cielo y las nubes de EDF 6), y todo lo dibujado en el plano lejano (una cúpula con la profundidad llevada al plano lejano, o una capa plana de cielo a pantalla completa). Sin él ese cielo queda cerca del plano de la pantalla en replay y alternate, mientras hybrid lo pone infinitamente lejos, así que cambiaba de profundidad en cada cambio. `hud_3d = 1` (por juego, EDF 6): con `hud_separation`, todo lo dibujado sobre la escena terminada se pone en el plano de la pantalla, y eso aplanaba las nubes de EDF 6 (dibujadas en el back buffer después de la escena); con este ajuste lo dibujado en perspectiva por detrás del plano de la pantalla conserva su profundidad, y solo el HUD queda plano. `replay_fallback = off` deja replay todo el rato.
- **Registro**: cada 5 segundos dice cuántos fotogramas se repitieron, por qué no los demás (`replay: frames not replayed ... because`), cuántos envíos tenían los fotogramas y cuántas veces se vio el juego bloqueado (`game blocked: N seen idle, N after 1.5 frames, N times busy`).
- **Esperas entre colas**: la capa retiene las señales de los envíos del fotograma hasta repetir el segundo ojo. Un envío en otra cola (la cola de transferencia / cómputo de DXVK, EDF 5 en cada fotograma) que espera una de ellas espera en su lugar una copia privada de ese semáforo, que el envío retenido señala con el mismo valor al terminar: se mantiene el orden en la GPU y el fotograma se puede seguir repitiendo (`waits of other submissions moved to a shadow semaphore N` en el registro).
- **Detectar un juego bloqueado**: un fotograma cuenta como no repetible solo si el juego deja de presentar y de enviar y sus hilos están parados (o tras 1,5 fotogramas): un juego ocupado calculando unos ms se deja en paz. Mientras la GPU repite el fotograma anterior, cada envío retenido se suelta justo después de repetir sus comandos, así DXVK retira sus listas de comandos una a una, como sin la capa.
- **Consultas de oclusión**: la repetición del segundo ojo vuelve a ejecutar las consultas del fotograma, así que durante un rato salen como no listas. La capa copia los resultados del primer ojo tras su fotograma y responde con la copia (`replay_query_cache`); una petición de una consulta que ya está en la GPU la espera allí mismo (`replay_query_wait_ms`, 8 por defecto) en vez de contestar "no lista", y una petición de una consulta que aún no está en la GPU espera antes 0,5 ms (`replay_query_throttle_ms`): los juegos que las piden sin parar (EDF 6, unas 200000 veces por segundo) hacían si no que DXVK mandara un envío nuevo casi en cada petición. `replay_pending_queries = visible` (experimental) las contesta como visibles al momento.
- **`replay_skip_shadows = 1`** (por juego, experimental, necesita VK_EXT_conditional_rendering): los mapas de sombras son iguales para los dos ojos, así que el segundo ojo se salta sus pasadas (pasadas solo de profundidad cuya imagen no tiene la proporción del juego) y usa los mapas del primer ojo: menos trabajo de GPU. Un mapa que se dibuja más de una vez por fotograma o que se escribe fuera de una pasada se dibuja en los dos ojos (el registro lo dice). Si las sombras se ven mal en un ojo, desactívalo. **`unshift_shadows = 1`** (por juego, EDF 5 / EDF 6): los mapas de sombras (pasadas solo de profundidad en una imagen que no tiene la forma del juego) se dibujan sin desplazamiento estéreo: se ven desde la luz, iguales para los dos ojos. Con el desplazamiento cada ojo tenía un mapa de sombras algo distinto, y en hybrid (un ojo real por fotograma, alternando) las sombras del suelo saltaban entre dos posiciones.
- Los efectos que avanzan cada vez que se dibujan pueden diferir un poco entre los ojos.

### Depth e hybrid en detalle

- **depth**: la capa copia el búfer de profundidad de la escena justo después del pase principal y reconstruye los dos ojos a partir de la imagen y la profundidad. Aprende cómo se traduce la profundidad del juego a distancia con muestras que guardan los shaders parcheados, así que la convergencia va en las mismas unidades que en los otros modos. Los fotogramas sin escena 3D (menús, pantallas de carga) se ven en 2D en vez de deformarse con una profundidad antigua. Las escenas dibujadas en varias tandas que borran la profundidad (varias cámaras: EDF, juegos de Unity) se combinan píxel a píxel, cada una con su proyección; una profundidad boca abajo (Unity) se detecta comparando sus bordes con la imagen, y una escena con bandas negras (16:10 o 4:3 en una ventana 16:9) se coloca entre ellas.
- **hybrid**: la mitad de las imágenes que ves son reales, y el fondo que se destapa junto a objetos cercanos sale de la última imagen real de ese ojo (de hace un fotograma y vista desde el sitio correcto) en vez de inventarse: muchos menos halos que en depth. Los menús y pantallas de carga sin escena 3D se ven exactamente como en alternate. `flat_menus = 1` (por juego): las pantallas sin escena 3D se dibujan sin desplazamiento estéreo, para juegos cuyos menús 2D quedarían muy por detrás de la pantalla (EDF 6).
- **Etapas de la escena**: cada vez que se borra la profundidad de la escena empieza una etapa con su propia proyección, y también al seguir en otra imagen de profundidad; un pase que vuelve a la imagen de una etapa anterior continúa esa etapa. Donde varias etapas tienen profundidad gana la última; `depth_layers = nearest` (por juego, EDF 6) toma la más cercana.
- **Separación del HUD** (depth e hybrid, **experimental, desactivada por defecto**: `hud_separation = 1` en el perfil del juego): los juegos con DXVK / VKD3D dibujan la escena terminada en su back buffer y el HUD encima; la capa copia esa imagen justo después de que llegue la escena y reconstruye los ojos solo con la escena, con el HUD, la mira, los marcadores y los menús en el plano de la pantalla (registro: `HUD separation: on`). Guarda las copias de los 3 últimos fotogramas y usa la que coincide con cada fotograma (los juegos que graban en varios hilos, como EDF 6, presentan los fotogramas en otro orden); el HUD dibujado tras la copia se dibuja sin desplazamiento estéreo también en los ojos reales. Vale para back buffers de 8 y de 10 bits (juegos de Unreal), con o sin MSAA, y para juegos que dibujan en dos o tres back buffers por turnos (MotorStorm en RPCS3; registro: `the game draws into several back buffers in turn`). La copia se toma tras el primer dibujo en el back buffer; si las copias no encajan, la capa prueba sola tras el 2º, 3º... dibujo (registro: `now trying the copy after back buffer draw N`). **Ctrl+Shift+Bloq Despl** pasa por desactivada → automática → copia tras el dibujo 1, 2 ... 6 → desactivada; Ctrl+Shift+F9 lo guarda en el perfil (`hud_separation`, `hud_split`).

## Teclas en juego (Ctrl + Shift + …)

| Tecla | Acción |
|---|---|
| F3 / F4 | menos / más separación |
| F5 / F6 | menos / más convergencia |
| F1 / F2 | HUD más cerca / más lejos |
| F7 | invertir ojos (imagen) |
| F8 | 3D sí/no |
| F9 | guardar el perfil del juego |
| F10 | patrón de prueba sí/no |
| F11 | captura: imagen del juego + ojo izquierdo + derecho (PPM; se guardan las 5 anteriores como `<juego>_1_*` … `<juego>_5_*`) |
| F12 | empezar / parar la grabación de un vídeo 3D (SBS completo) |
| Pausa | correcciones de sombras de Unreal sí/no (`fix_shadows`) |
| Bloq Despl | depth / hybrid: separación del HUD desactivada → automática → copia tras el dibujo 1 ... 6 (`hud_separation`, `hud_split`) |
| B | empezar / parar la emisión en directo (gamestreamd: Twitch / YouTube) |
| Insert / Supr | retardo del obturador +25 / −25 µs |
| Fin | invertir obturador |
| RePág / AvPág / Inicio | zoom más / menos / restablecer |

Emisor: rueda = separación, rueda con el botón pulsado = convergencia, botón = 3D sí/no.

## Grabar vídeos 3D

**Ctrl+Shift+F12** empieza y para la grabación de la partida como vídeo **SBS completo** (ojo izquierdo | ojo derecho), con el sonido del escritorio, listo para cualquier reproductor SBS (p. ej. [3dvision-play](https://github.com/ArturViaderdev/3dvisionvideoplayer)) o tele/gafas 3D.

- Necesita `ffmpeg` (`sudo apt install ffmpeg`) y arrancar el juego con `3dvision-run` (que lanza `3dvision-recorder` en segundo plano).
- Se codifica en la gráfica con **NVENC (HEVC)**: apenas afecta al juego. La capa junta los dos ojos en una imagen en la GPU y la lee; un hilo aparte se la pasa a ffmpeg. Sin NVENC usa libx264 en la CPU (más lento).
- Archivos: `~/Vídeos/3dvision/<Juego>-<fecha>-sbs.mkv` (o `~/Videos/...`), 60 fps constantes, marcados como lado a lado. Se cambia con `record_dir`; el tamaño de cada ojo con `record_width` / `record_height` (por defecto 1920x1080 → vídeo 3840x1080, `0` = tamaño del monitor), `record_fps`, y `record = 1` para grabar desde el inicio (`default.conf.example`).
- El registro dice cuándo empieza/para, fotogramas escritos y perdidos; el registro del grabador es `~/.cache/3dvision/recorder.log`.

## Emisión en directo (Twitch / YouTube)

La imagen 3D se puede emitir en directo a **Twitch, YouTube o los dos a la vez** con **gamestreamd**, el daemon del proyecto gamecapture (carpeta `gamecapture`): ya se encarga de codificar (NVENC), del audio (juego + micrófono), de las claves y de una conexión por destino. La capa le manda la imagen estéreo **lado a lado**, así que se puede ver en plano o en 3D con cualquier reproductor o visor SBS.

- Por defecto: **half SBS 1920x1080 a 60 fps** (cada ojo comprimido a 960x1080, el formato 3D habitual en YouTube y teles). El tamaño y los fps son los de gamestreamd (`resolution`, `fps` en `~/.config/gamestream/gamestream.conf`); con `stream_sbs = full` en la configuración de la capa cada ojo tiene ese tamaño (3840x1080).
- Arranca gamestreamd (`systemctl --user enable --now gamestreamd`), pon tus claves en `gamestream.conf` (`service = ambos` para los dos) y lanza el juego como siempre con la capa 3D (no con el lanzador `gamestream` de gamecapture: su captura vería los ojos alternos, y su atajo Ctrl+Shift+F9 es el de guardar el perfil 3D).
- **Ctrl+Shift+B** en el juego empieza y para la emisión; también `gamestreamd toggle` / `gamestreamd status` desde el escritorio. El registro dice `live streaming: ...` (conectado, inicio, tamaño, pares enviados y saltados).
- Sin copias por la CPU, como en gamecapture: los dos ojos se copian lado a lado en VRAM exportable en la GPU, justo después de cada par, y gamestreamd importa esa memoria en CUDA para NVENC. El juego nunca espera: si el codificador va atrasado se saltan pares. Funciona en todos los modos (alternate, replay, depth, hybrid) y al reproducir vídeo 3D.
- La cámara de gamestreamd (`camera = yes`) sale en los dos ojos: la capa le dice al daemon que la imagen es lado a lado, y la pone en la misma esquina de cada ojo, a la profundidad de la pantalla y con su proporción correcta (hace falta el gamestreamd compilado del gamecapture actual; uno anterior la pone en un solo ojo). `stream = 0` desactiva la conexión.

## Configuración

`~/.config/3dvision/default.conf` (ver `default.conf.example`), perfil por juego `~/.config/3dvision/<Juego.exe>.conf` (F9) y variables `NV3D_<CLAVE>=valor` para cualquier clave (`NV3D_SEPARATION`, `NV3D_EMITTER_DELAY_US`…). Alias cortos: `NV3D_SEP`, `NV3D_CONV`, `NV3D_SWAP`, `NV3D_HUD`, `NV3D_DELAY`.

**Perfiles predeterminados de juegos**: `profiles/<Juego.exe>.conf` en este repositorio son ajustes probados para esos juegos. El instalador los copia a `~/.config/3dvision/defaults/` (se renuevan en cada instalación). La capa lee `default.conf`, después el perfil predeterminado del juego y después tu propio `<Juego.exe>.conf`, que manda clave a clave: borra una clave de tu perfil (o el perfil entero) para usar la predeterminada. El registro dice `(over the shipped default profile)` cuando hay uno.

## Registros y diagnóstico

`~/.config/3dvision/logs/<Juego>.log`:

- `presenter queue: own queue, present wait: yes` — el mejor caso: el presentador tiene su propia cola de GPU y el momento exacto de cada cambio de imagen (`VK_KHR_present_wait`). Sin present wait la sincronización sale del ritmo del vsync; si los ojos se ven cambiados usa Ctrl+Shift+Fin.
- `display 120.0 Hz (60.0 per eye) | game pairs shown 60.0/s` — cada 5 s.
- `3D Vision: emitter ON | display 119.982 Hz (locked) | ... dropped display frames N` — cada 10 s. `dropped display frames` debe quedarse cerca de 0; si sube, la pantalla se salta refrescos (compositor activo, ventana no a pantalla completa, otro monitor marcando el vsync).
- `WARNING the display runs at 60 Hz` — el monitor no está a 100–120 Hz.
- `the emitter needs its firmware` / `cannot open /dev/bus/usb/...` — ver Instalación.

`3dvision-tool status` comprueba el emisor fuera de los juegos.

## Sombras de Unreal Engine (`fix_shadows`)

En los juegos de Unreal Engine las sombras (y otros efectos) se calculan después, en pasadas a pantalla completa que reconstruyen la posición 3D de cada píxel a partir de la profundidad con la matriz inversa de la cámara. Esa matriz no sabe nada del desplazamiento estéreo, así que cada ojo buscaba la sombra en el sitio equivocado (sombras corridas o dobles). Además, los propios mapas de sombras se dibujaban desplazados para cada ojo, aunque se ven desde la luz. `fix_shadows` (activado por defecto, `auto`) arregla las dos cosas mientras se juega:

- **Reconstrucciones en pantalla**: cuando el juego crea un shader de fragmentos o de cómputo, la capa busca el patrón de la reconstrucción (`ScreenPos.x × SceneDepth` multiplicado después por una matriz junto con el término de y) y lo cambia por `ScreenPos.x × SceneDepth − k · (SceneDepth − convergencia)`, deshaciendo el desplazamiento de ese ojo. Se hace antes de que el driver compile el shader: ningún fotograma sale mal y no cuesta nada durante la partida. El patrón es muy concreto (5 shaders de 457 en EDF World Brothers 2: sus proyecciones de sombras), así que está activo en todos los juegos.
- **Reconstrucciones en los materiales**: los materiales de Unreal (pasada base, forward / translúcidos) también reconstruyen su posición en el mundo a partir del píxel, `mul(float4(SvPosition.xyz, 1), SVPositionToTranslatedWorld)`. Desplazada, esa posición cae al lado de la superficie; dentro de un objeto el lightmap volumétrico (luz del cielo / indirecta) es negro, así que las caras en sombra salían negras en un ojo. La capa cambia ahí `SvPosition.x` por `SvPosition.x − k · (1 − convergencia / W) · ancho del viewport / 2` (W de `SvPosition.w`; el ancho es el de la pasada del G-buffer, el registro lo dice como `scene viewport`). Las calcomanías (decals) y luces diferidas hacen lo mismo con la profundidad leída de una textura (`mul(float4(SvPosition.xy, SceneDepth, 1), SvPositionToDecal)`): ahí la corrección se aplica en la división por la w del resultado, que es 1 / W (una mancha de sangre en una pared se veía en un solo ojo en Warhammer 40,000: Boltgun 2).
- **Mapas de sombras**: Unreal los dibuja con profundidad de 16 bits y la pasada previa de profundidad de la escena con 32 bits, así que las pipelines solo de profundidad de 16 bits se quedan sin desplazar. Solo en juegos de Unreal (`*-Shipping.exe`) o con `fix_shadows = 1`. Las pipelines se reconocen tanto con dynamic rendering (DXVK, VKD3D-Proton) como con render passes clásicos (juegos Vulkan nativos: la capa apunta en qué dibuja cada subpass). Para juegos cuyos mapas de sombras no son de 16 bits, `shift_shadows = 0` deja sin desplazar todas las pipelines solo de profundidad (un juego con pasada previa de profundidad perdería la coincidencia de profundidad: pruébalo por juego).
- **Ctrl+Shift+Pausa** activa/desactiva las correcciones en el juego para comparar. El registro dice cuántos shaders se han corregido (`fix_shadows: N shaders corrected...`). `fix_shadows = 0` lo desactiva todo.

## Luces encendidas en un solo ojo (`occlusion_queries`)

Algunos juegos encienden y apagan luces, halos o destellos con una consulta de oclusión: dibujan un objeto pequeño de prueba en la luz y cuentan los píxeles que pasan la prueba de profundidad. Cada ojo ve la escena desde su lado, así que una antorcha medio tapada por su soporte o por una esquina puede verse con un ojo y quedar tapada para el otro, y la luz se enciende en un solo ojo (en Serious Sam Fusion se intercambia de ojo cuando la antorcha queda más cerca que la convergencia). `occlusion_queries = visible` en el perfil del juego hace que todas las consultas de oclusión digan "visible": los dos ojos tienen la luz. El registro dice cuántas consultas lee el juego y cuántas salen tapadas (`occlusion queries: N read/s, X% hidden`). El precio: un destello detrás de una pared puede verse a través de ella.

Herramientas para investigar otros juegos:

1. `NV3D_DUMP_SHADERS=1 3dvision-run %command%` (o `dump_shaders = 1`) guarda cada shader una vez en `~/.cache/3dvision/shaders/<Juego>/` (`<hash>.<etapa>.spv` + `pipelines.txt`: shaders, entradas de vértices, adjuntos y formato de profundidad de cada pipeline).
2. `3dvision-tool shader-fix [carpeta]` lista exactamente los shaders que corrige `fix_shadows`.
3. `3dvision-shader-scan [carpeta] [-v] [--varyings]` es una búsqueda más amplia (cualquier textura × posición en pantalla × datos uniformes) con la ubicación de las matrices, para encontrar otras pasadas; `--dis <hash>` desensambla uno (necesita `spirv-tools`).

## Cómo funciona

1. **Parcheo de shaders**: cada shader de vértices/teselación/geometría desplaza la geometría según la profundidad, `x += ojo · separación · (w − convergencia)`.
2. **Swapchain virtual**: el juego dibuja en imágenes de la capa. En cada present pasan a ser un ojo (alternate) o los dos (replay) de un par estéreo (triple búfer).
3. **Hilo presentador** con su propia cola Vulkan: es dueño del swapchain real (FIFO, vsync) y presenta izquierdo/derecho en cada refresco, así el trabajo de GPU del juego nunca retrasa un cambio de imagen.
4. **Sincronización**: el presentador informa de qué ojo llega a la pantalla en cada vblank (`vkWaitForPresentKHR`); un PLL modela el reloj del monitor (≈20 µs de variación en simulación) y un hilo de alta prioridad envía al emisor la orden de ojo en cada vblank (+ tu retardo). Protocolo del emisor de [libnvstusb](https://github.com/eruffaldi/libnvstusb) (Bjoern Paetzel, Johann Baudy).

## Limitaciones conocidas

- Juegos solo OpenGL: no. La geometría de mesh shaders queda plana.
- Wayland y gamescope (Modo Juego de Steam, Modo Juego de Bazzite): componen cada fotograma, lo que rompe el 3D secuencial. Usa una sesión X11.
- Probado solo en Debian; Bazzite / sistemas inmutables sin probar (`install-bazzite.sh`).
- El fantasma depende del monitor; los paneles sin LightBoost muestran más.
- Replay: efectos que avanzan cada vez que se dibujan pueden diferir entre ojos; los juegos que leen de la GPU constantemente pueden dar tirones en escenas pesadas (usa alternate o hybrid).

## Estructura

```
src/layer.cpp          capa Vulkan: swapchain virtual, replay/alternate, pares estéreo, hilo presentador
src/emitter.cpp        emisor 3D Vision (usbfs), firmware, PLL del vblank e hilo de sincronización
src/spirv_patch.cpp    parcheador SPIR-V (desplazamiento estéreo)
src/spirv_screenfix.cpp  corrección de las reconstrucciones de posición en pantalla (fix_shadows)
src/config.cpp         configuración, perfiles, registros, teclas
src/output.cpp         ventana propia opcional (X11)
tools/3dvision-tool    extracción de firmware, estado, prueba de gafas, shader-fix
tools/3dvision-recorder  parte del grabador de vídeo fuera del juego (ffmpeg)
tools/3dvision-shader-scan  busca en los shaders volcados las reconstrucciones de posición (sombras de Unreal)
tools/3dvision-run     lanzador;  tools/set-120hz.sh  modo del monitor
udev/                  regla udev (install-udev.sh)
install.sh / install-bazzite.sh  instaladores (distribuciones normales / Bazzite y sistemas inmutables, sin probar)
profiles/              ajustes predeterminados de los juegos probados
prebuilt/              binarios incluidos, para sistemas sin compilador (./build.sh --prebuilt los renueva); build/ es tu compilación, fuera de git
tests/                 app de prueba Vulkan (APP_DEPTH=1: escena 3D con profundidad, APP_MOVE=1, APP_STAGES=1/2: cámara lejana/cercana (2: la lejana solo un segundo de cada dos), APP_UNITY=1: escena 16:10 boca abajo con bandas, APP_DXVK=1/2/3: back buffer + HUD como DXVK (2: MSAA resuelto en la pasada, 3: MSAA dibujado desde búferes de comandos secundarios, como EDF 6), APP_BB10=1: back buffer de 10 bits, APP_BB2=1: dos back buffers por turnos, APP_SHADOW=1: pasada de mapa de sombras solo de profundidad, leída cada 100 fotogramas, APP_OCC=1/2: consultas de oclusión leídas tras cada present (2: las de ese fotograma), APP_TL=1/2: semáforo timeline como DXVK con 4 envíos por fotograma y un hilo que espera cada valor (2: el fotograma espera además un valor retenido), APP_PANEL=1: panel de HUD translúcido, APP_PRE=1: el primer dibujo en el back buffer no es la escena, APP_STAGES=3: escena principal, una capa con otra cámara en una segunda imagen de profundidad, escena principal otra vez (como EDF 6), APP_MENU_AT=N), simulación de la sincronización
```

Nota de licencia: el firmware del emisor es de NVIDIA y nunca se incluye; lo extraes de tu propia copia del driver.
