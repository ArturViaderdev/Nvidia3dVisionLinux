// 3dvisionlinux - runtime configuration, per-game profiles and hotkeys
#pragma once
#include <cstdint>
#include <string>

namespace stereo3d {

struct Config {
  float separation = 0.02f;    // per-eye shift at infinity, in NDC units (1.0 = half screen)
  float convergence = 8.095f;  // view depth (game units) that lands on the screen plane
  bool swapEyes = false;       // flip left/right
  bool stereo = true;          // false = same image to both eyes (2D)
  bool hideExtensions = true;  // hide GPL/shader-object/present-wait etc. so we see every shader
  bool patchShaders = true;    // false = only frame-sequential output (debug)
  int logLevel = 1;            // 0 errors, 1 info, 2 verbose
  bool hotkeys = true;
  bool passthrough = false;    // launcher/helper process: layer does nothing
  int ownWindow = 0;           // 0 present on the game window (default), 1 own full-screen window
  int mode = 1;                // 0 alternate (L/R frames), 1 replay (both eyes every game frame, default),
                               // 2 depth (one game frame -> both eyes, rebuilt from the depth buffer)
                               // 3 hybrid (alternate L/R frames; each one also gives the other eye from its depth)
  float replayWarmup = 8.0f;   // replay: seconds of alternate at start (intros, shader compilation)
  float fpsLimit = 0.0f;       // extra game fps cap (pairs per second in replay). 0 = only the display sync
  bool gameSync = true;        // the game waits for the display (no frames rendered just to be dropped)
  float hudDepth = 0.0f;       // apparent depth of the HUD (same units as convergence). 0 = screen plane
  bool autoSwitch = false;     // replay -> alternate automatically when the game reads back every frame
                               // (off by default: replay only when the profile asks for it, and then it stays)
  float zoom = 1.0f;           // 1 = whole game image in each eye; >1 zoom in
  int crop = 0;                // 0 off, -1 auto, 1 center 16:9, 2 always detect black bars
  // ---- 3D Vision
  bool emitter = true;         // drive the USB emitter
  float emitterDelayUs = 0.0f; // shift of the shutter signal relative to the vblank (crosstalk tuning)
  bool emitterInvert = false;  // swap which shutter opens (fixes eye order without touching the image)
  bool emitterButton = true;   // the emitter's front button toggles 3D
  float refresh = 0.0f;        // expected refresh rate (Hz). 0 = measure
  int presentImages = 3;       // images of the real swapchain (3 = 2 frames queued, robust)
  bool testPattern = false;    // left eye white "L" side, right eye black: sync/crosstalk test
  bool hideMeshShaders = false;  // hide VK_EXT_mesh_shader so engines use vertex shaders (patched)
  bool shiftShadows = true;    // false: depth-only pipelines (shadow maps) get no stereo shift
  bool skipRepeats = false;    // alternate: ignore presents that only repeat the previous image (emulators)
  int recordWidth = 1920;      // recording: size of each eye in the SBS video (0 = display size)
  int recordHeight = 1080;
  float recordFps = 60.0f;     // constant frame rate of the recording
  bool recordAtStart = false;  // start recording as soon as the game shows (NV3D_RECORD=1)
  int inputLayout = 0;         // 0 game (render each eye), 1 SBS input (left/right halves), 2 top-bottom input
  bool hudSeparation = false;  // depth/hybrid: rebuild the eyes from a copy of the scene taken before the HUD (experimental)
  int hudSplit = 0;
  bool flatMenus = false;
  bool depthNearest = false;
  bool hudFlat = false;  // hud_flat = 1: every draw into the back buffer on the screen plane (from its first)
  int traceFrames = 2;  // trace_frames: frames traced by Ctrl+Shift+F11
  bool hudSync = false;  // hud_sync = 1: at 120 fps (each frame for one eye) the right eye gets the left eye's HUD
  bool replayAnyQueue = false;  // replay_queue = busiest: record the graphics queue the game draws most on (VKD3D-Proton), experimental
  bool unshiftOffscreen = false;  // unshift_offscreen = 1: passes into another depth image than the scene's (maps, mirrors drawn into a texture) without stereo shift
  bool unshiftShadows = false;  // unshift_shadows = 1: shadow-map passes (depth only, not the game's shape) without stereo shift
  bool hud3d = false;   // hud_3d = 1: with hud_separation, perspective draws over the finished scene keep their depth
  bool skyFar = false;  // sky_far = 1: full-screen layers on the far plane (a flat sky) infinitely far
  bool stream = true;          // live streaming through gamestreamd (gamecapture): connect when it runs
  bool streamFull = false;     // live streaming: full SBS (each eye at the stream size) instead of half SBS   // depth / hybrid: where several scene stages have depth, the nearest wins (else the latest)      // hybrid: screens without a 3D scene (menus) without stereo shift            // the copy is taken after this draw into the back buffer (0 = automatic)
  // occlusion queries (light / flare visibility): 0 normal, 1 never "hidden" (each eye sees the
  // scene from its own side: a light seen by one eye only went on / off per eye, e.g. Serious Sam Fusion)
  int occlusionVisible = 0;
  int secFrames = 0;  // secondary_frames: 0 = one frame per present, 1 = each submission a frame, in order
  // replay: the second eye skips the shadow-map passes (depth-only, not the game's aspect) and uses
  // the first eye's maps (experimental, per game)
  bool replaySkipShadows = false;
  // replay: a frame that cannot be replayed (the game needed the GPU mid-frame): 3 it gives the left
  // eye and the next frame the right eye (alternate for that pair), 2 skip it (the last 3D pair
  // stays on screen), 1 keep the last pair's right eye, 0 show it flat (2D)
  int replayMono = 3;  // replay_2d_frames: 0 2d, 1 hold_eye, 2 skip, 3 alternate
  int replayFallback = 1;      // replay_fallback: 1 hybrid (while many frames cannot be replayed, hybrid mode
                               // for a while, then replay again), 0 off
  int replayFallbackFails = 1; // replay_fallback_frames: that many of the last 60 frames not replayed -> hybrid
  int replayFallbackClean = 60; // replay_fallback_clean: frames in hybrid (without a mid-frame readback seen) -> replay
                                // (fixed, it does not grow; 1 = back at once, but each switch moves clouds / menus)
  // replay: answer polls of occlusion queries from the first eye's results (the replay re-runs them)
  bool replayQueryCache = true;
  // replay: a poll of occlusion queries already on the GPU waits up to this long (us) for them instead of
  // answering "not ready" (each of those makes DXVK flush a submission that stays held): 0 = off
  int replayQueryWaitUs = 8000;
  // replay: a poll of an occlusion query not yet on the GPU first sleeps this long (us): 0 = off
  int replayQueryThrottleUs = 500;
  // replay: an occlusion query of the same frame that is not ready yet reads as visible (no polling;
  // experimental: EDF 6 then culled its mountains or stuttered more)
  bool replayPendingVisible = false;
  bool replayUploadsFallback = false;  // replay_uploads = fallback
  bool copyDeferred = true;  // depth_copy = deferred (default) / each
  bool traceReadback = false;  // log the image -> buffer copies the game makes (what it reads back)
  bool dumpShaders = false;    // save every shader (SPIR-V) the game creates to ~/.cache/3dvision/shaders/<game>
  int fixShadows = 2;          // screen-space position rebuilds corrected (Unreal shadows): 0 off, 1 on, 2 auto
  bool fixShadowsOn = true;    // runtime switch (Ctrl+Shift+Pause) to compare with / without
};

Config& Cfg();
// replay mode that switches to hybrid mode for a while when many frames cannot be replayed
// (replay_fallback = hybrid): the depth machinery is ready, but only runs while in hybrid
// (replay_fallback = hud: what hybrid needs is kept, HUD separation included, but the game never
// switches to hybrid: games at 120 fps, each frame for one eye, whose short dips sent 2 frames to hybrid)
inline bool ReplayHybridCfg() { return Cfg().mode == 1 && (Cfg().replayFallback == 1 || Cfg().replayFallback == 2); }
float HudFactor();            // 1 - convergence / hud_depth (0 when hud_depth = 0)
void LoadConfig();            // env + config files; call once at startup
const char* ModeName(int mode);
void SaveConfig();            // writes per-game profile
const std::string& GameName();
std::string ProfilePath();
std::string ConfigDir();      // ~/.config/3dvision

void Log(int level, const char* fmt, ...) __attribute__((format(printf, 2, 3)));

// Polls hotkeys (X11, Ctrl+Shift+F-keys) and config-file changes.
// Returns true if something changed.
bool PollControls();

// Frame capture (Ctrl+Shift+F11 or NV3D_DUMP=<frame>): returns true once per request.
bool TakeDumpRequest(uint64_t frame);
// Ctrl+Shift+F12: start / stop recording. Returns true once per key press.
bool TakeRecordToggle();
bool TakeStreamToggle();  // Ctrl+Shift+B: start / stop the live stream (any thread)
std::string DumpDir();

}  // namespace stereo3d
