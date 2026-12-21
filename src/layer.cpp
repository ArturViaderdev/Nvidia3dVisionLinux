// 3dvisionlinux - Vulkan layer: real (geometry) stereoscopic 3D for Linux / Proton games
// shown frame-sequentially (120 Hz, 60 per eye) with NVIDIA 3D Vision shutter glasses.
//
// How it works
//  * Every vertex / tess-eval / geometry shader that reaches the driver is patched so that
//    gl_Position.x += k * (gl_Position.w - convergence)   (not applied when w == 1).
//    k (= ±separation) and convergence live in a tiny GPU buffer read through a
//    buffer-device-address constant baked into the shader.
//  * The game's swapchain is virtual. Each game frame is rendered for both eyes (replay mode:
//    the frame's command buffers are submitted a second time with the other eye's camera;
//    alternate mode: even frames left, odd frames right). Both eye images are copied into a
//    "pair" slot (triple buffered).
//  * A presenter thread owns the real swapchain (FIFO, display at 100-120 Hz) and presents
//    left, right, left, right... on every refresh from the newest complete pair, on its own
//    Vulkan queue so the game's GPU work never delays a flip. If the game is slow the last
//    pair is repeated: the eye order on screen never breaks.
//  * The presenter reports which eye reached the screen at every vblank (VK_KHR_present_wait
//    when available) to the sync engine (emitter.cpp), which drives the 3D Vision USB IR
//    emitter so the right shutter is open.
#include <vulkan/vk_layer.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <cmath>
#include <random>
#include <dirent.h>
#include <fcntl.h>
#include <sys/syscall.h>
#include <pthread.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <cstddef>
#include <deque>
#include <cstdio>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <map>
#include <set>
#include <mutex>
#include <tuple>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "config.h"
#include "emitter.h"
#include "output.h"
#include "spirv_patch.h"
#include "depth3d_spv.h"
#include "gamestream_protocol.h"  // live streaming through gamestreamd (stream.inc)

#define LAYER_NAME "VK_LAYER_3DVISION_linux"
#define EXPORT extern "C" __attribute__((visibility("default")))

using namespace stereo3d;
using Clock = std::chrono::steady_clock;

// The layer's own threads (presenter, watchdog, recorder, streamer, emitter): not the game's work
namespace stereo3d {
std::mutex g_ltLock;
std::unordered_set<pid_t> g_layerTids;
void RegisterLayerThread() {
  std::lock_guard<std::mutex> l(g_ltLock);
  g_layerTids.insert(pid_t(syscall(SYS_gettid)));
}
}  // namespace stereo3d

namespace {

// ------------------------------------------------------------------------------------
// Dispatch tables
// ------------------------------------------------------------------------------------
#define INST_FUNCS(X)                                                                     \
  X(DestroyInstance) X(EnumeratePhysicalDevices) X(EnumeratePhysicalDeviceGroups)         \
  X(EnumeratePhysicalDeviceGroupsKHR) X(EnumerateDeviceExtensionProperties)               \
  X(GetPhysicalDeviceSurfaceCapabilitiesKHR) X(GetPhysicalDeviceSurfaceCapabilities2KHR)  \
  X(GetPhysicalDeviceSurfacePresentModesKHR) X(GetPhysicalDeviceMemoryProperties)         \
  X(GetPhysicalDeviceQueueFamilyProperties) X(GetPhysicalDeviceFeatures2)                 \
  X(GetPhysicalDeviceFeatures2KHR) X(GetPhysicalDeviceProperties)                         \
  X(GetPhysicalDeviceFormatProperties) X(DestroySurfaceKHR) X(GetPhysicalDeviceSurfaceSupportKHR)          \
  X(GetPhysicalDeviceSurfaceFormatsKHR)

#define DEV_FUNCS(X)                                                                        \
  X(DestroyDevice) X(GetDeviceQueue) X(GetDeviceQueue2) X(CreateShaderModule)               \
  X(DestroyShaderModule) X(CreateGraphicsPipelines) X(QueueSubmit) X(QueueSubmit2)          \
  X(QueueSubmit2KHR) X(QueueWaitIdle) X(QueueBindSparse) X(DeviceWaitIdle)                  \
  X(CreateSwapchainKHR) X(DestroySwapchainKHR) X(GetSwapchainImagesKHR)                     \
  X(AcquireNextImageKHR) X(AcquireNextImage2KHR) X(QueuePresentKHR) X(CreateImage)          \
  X(DestroyImage) X(GetImageMemoryRequirements) X(AllocateMemory) X(FreeMemory)             \
  X(BindImageMemory) X(CreateBuffer) X(DestroyBuffer) X(GetBufferMemoryRequirements)        \
  X(BindBufferMemory) X(MapMemory) X(UnmapMemory) X(GetBufferDeviceAddress)                 \
  X(GetBufferDeviceAddressKHR) X(CreateCommandPool) X(DestroyCommandPool)                   \
  X(AllocateCommandBuffers) X(FreeCommandBuffers) X(BeginCommandBuffer) X(EndCommandBuffer) \
  X(ResetCommandBuffer) X(CmdPipelineBarrier) X(CmdPipelineBarrier2) X(CmdPipelineBarrier2KHR)       \
  X(CmdCopyImage) X(CmdBlitImage) X(CmdCopyImage2) X(CmdCopyImage2KHR) X(CmdBlitImage2)      \
  X(CmdBlitImage2KHR) X(CmdResolveImage) X(CmdResolveImage2) X(CmdResolveImage2KHR) X(CmdExecuteCommands) \
  X(CmdUpdateBuffer) X(CmdCopyBuffer) X(CmdClearColorImage) X(CmdCopyImageToBuffer) X(CreateFence) X(DestroyFence) X(WaitForFences)  \
  X(ResetFences) X(CreateSemaphore) X(DestroySemaphore) X(WaitSemaphores) X(WaitSemaphoresKHR)  \
  X(GetFenceStatus) X(WaitForPresentKHR) X(InvalidateMappedMemoryRanges)                  \
  X(CreateImageView) X(DestroyImageView) X(CmdBeginRendering) X(CmdBeginRenderingKHR)       \
  X(CmdEndRendering) X(CmdEndRenderingKHR) X(CmdDraw) X(CmdDrawIndexed) X(CmdDrawIndirect)  \
  X(CmdDrawIndexedIndirect) X(CmdDrawIndirectCount) X(CmdDrawIndexedIndirectCount)          \
  X(CreateComputePipelines) X(DestroyPipeline) X(CreatePipelineLayout)                      \
  X(DestroyPipelineLayout) X(CmdBindPipeline) X(CmdPushConstants) X(CmdDispatch)            \
  X(CmdFillBuffer) X(CmdCopyBufferToImage) X(CmdBeginRenderPass) X(CmdBeginRenderPass2)            \
  X(CmdSetViewport) X(CmdSetViewportWithCount) X(CmdSetViewportWithCountEXT)                 \
  X(CreateQueryPool) X(DestroyQueryPool) X(GetQueryPoolResults) X(CmdCopyQueryPoolResults)       \
  X(CmdCopyImageToBuffer2) X(CmdCopyImageToBuffer2KHR) X(CreateRenderPass) X(CreateRenderPass2)  \
  X(CreateRenderPass2KHR) X(DestroyRenderPass)

struct InstDispatch {
#define DECL(n) PFN_vk##n n = nullptr;
  INST_FUNCS(DECL)
};
struct DevDispatch {
  PFN_vkGetDeviceProcAddr GetDeviceProcAddr = nullptr;
  DEV_FUNCS(DECL)
#undef DECL
};

inline void* Key(const void* dispatchable) { return *(void* const*)dispatchable; }

struct InstanceData {
  VkInstance instance = VK_NULL_HANDLE;
  PFN_vkGetInstanceProcAddr gipa = nullptr;
  InstDispatch d;
  uint32_t apiVersion = VK_API_VERSION_1_0;
  PFN_vkVoidFunction createXlibSurface = nullptr;  // vkCreateXlibSurfaceKHR (own output window)
};
// VkXlibSurfaceCreateInfoKHR without pulling Xlib into this file
struct XlibSurfaceCI {
  VkStructureType sType;
  const void* pNext;
  VkFlags flags;
  void* dpy;
  unsigned long window;
};
typedef VkResult(VKAPI_PTR* PFN_CreateXlibSurface)(VkInstance, const XlibSurfaceCI*, const VkAllocationCallbacks*,
                                                    VkSurfaceKHR*);

struct QueueInfo {
  uint32_t family = UINT32_MAX;
  std::mutex m;
};

struct VImage {
  VkImage image = VK_NULL_HANDLE;
  VkDeviceMemory mem = VK_NULL_HANDLE;
  VkFence fence = VK_NULL_HANDLE;
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  VkCommandBuffer cmd2 = VK_NULL_HANDLE;  // replay mode: right-eye copy
};

// A stereo pair: one image per eye (real swapchain format and size, always in GENERAL layout)
struct Slot {
  VkImage img[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
  VkDeviceMemory mem[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
  VkFence written = VK_NULL_HANDLE;  // signalled when the game's copy into this pair is done
};
constexpr int kSlots = 3;

// one in-flight frame of the presenter thread
struct PresEntry {
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  VkFence fence = VK_NULL_HANDLE;
  VkSemaphore acq = VK_NULL_HANDLE, done = VK_NULL_HANDLE;
  int slot = -1;         // pair read by this frame (-1 none)
  bool pending = false;  // submitted, `slot` still counted as busy
  bool used = false;     // fence has been submitted at least once
};
constexpr int kRing = 4;

struct Swapchain {
  VkSwapchainKHR handle = VK_NULL_HANDLE;  // == real swapchain handle
  VkFormat format = VK_FORMAT_UNDEFINED;      // game (virtual) format
  VkFormat realFormat = VK_FORMAT_UNDEFINED;  // real swapchain format
  bool formatDiffers = false;
  bool onOwn = false;                         // real swapchain lives on our own output window
  VkExtent2D vext{}, rext{};                  // game image size, display (one eye) size
  VkOffset2D srcOff{};      // region of the game image that holds one eye (crops Proton letterbox)
  VkExtent2D srcExt{};
  VkOffset2D dstOff{};      // where that region goes inside one eye (keeps aspect ratio)
  VkExtent2D dstExt{};
  bool detectOn = false;    // detect black bars from the image content
  int cx0 = 0, cy0 = 0, cx1 = 0, cy1 = 0;     // current game-content rectangle (end exclusive)
  int kx0 = -1, ky0 = -1, kx1 = -1, ky1 = -1;  // candidate rectangle waiting for confirmation
  int candCount = 0;
  uint64_t nextDetect = 0;
  int detections = 0;
  float lastZoom = -1.0f;
  std::vector<VkImage> realImages;
  std::vector<VImage> v;
  VkCommandPool pool = VK_NULL_HANDLE;
  uint32_t poolFamily = UINT32_MAX;
  bool canBlit = true;
  uint32_t nextAcquire = 0;
  Clock::time_point statStart = Clock::now();
  uint64_t statFrames = 0;

  // ---- pairs shared between the game (writer) and the presenter thread
  Slot slots[kSlots];
  std::mutex pm;                 // protects cur/ready/writing/busy and the ring fences
  std::condition_variable pcv;   // presenter took a pair
  int cur = -1;                  // pair on screen
  int ready = -1;                // newest complete pair, not shown yet
  int writing = -1;              // pair being filled (alternate mode: between L and R frames)
  int replayLast = -1;           // replay: the slot of the last pair written
  int monoRun = 0;               // replay: frames in a row that could not be replayed
  uint64_t hudPrevFrame = 0;     // hud_sync: frame + 1 whose image (the left eye) is kept in work + 5 px
  int halfSlot = -1;             // replay_2d_frames = alternate: pair with only its left eye (from a frame
                                 // that could not be replayed), the next frame gives the right eye
  int busy[kSlots] = {};         // presenter copies in flight that read the pair
  uint64_t pairsPublished = 0, pairsShown = 0, statPublished = 0;

  // ---- presenter thread
  VkCommandPool presPool = VK_NULL_HANDLE;
  PresEntry ring[kRing];
  std::thread presThread;
  std::atomic<bool> stop{false};
  std::atomic<int> presError{VK_SUCCESS};  // error to report to the game (out of date, lost...)
  std::atomic<uint64_t> refreshes{0};      // frames presented by the presenter
  struct Recorder* rec = nullptr;          // video recording (Ctrl+Shift+F12)

  // ---- depth mode: both eyes rebuilt from one game frame
  VkBuffer work = VK_NULL_HANDLE;          // colour | keys (2 eyes) | eyes (2) | last real eyes (2, hybrid)
  bool prevValid[2] = {false, false};      // hybrid: the last real image of that eye is in the work buffer
  VkDeviceMemory workMem = VK_NULL_HANDLE;
  VkDeviceAddress workAddr = 0;
  VkImage synth[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};  // the two eyes, game format and size
  VkDeviceMemory synthMem[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
  bool depthBroken = false;
};

struct ModuleEntry {
  std::vector<uint32_t> code;
  struct Variant { uint32_t model; std::string entry; VkShaderModule patched; };
  std::vector<Variant> variants;
};

struct DeviceData {
  VkDevice device = VK_NULL_HANDLE;
  VkPhysicalDevice phys = VK_NULL_HANDLE;
  InstanceData* inst = nullptr;
  DevDispatch d;
  PFN_vkSetDeviceLoaderData setLoaderData = nullptr;
  uint32_t gfxFamily = UINT32_MAX;
  uint32_t apiVersion = VK_API_VERSION_1_0;
  VkPhysicalDeviceMemoryProperties memProps{};

  std::mutex queueLock;
  std::unordered_map<VkQueue, std::unique_ptr<QueueInfo>> queues;
  VkQueue gfxQueue = VK_NULL_HANDLE;
  VkQueue presQueue = VK_NULL_HANDLE;   // our own queue for the presenter thread
  int32_t presQueueIndex = -1;          // index in gfxFamily (-1: shared with the game)
  bool presentWait = false;             // VK_KHR_present_id + VK_KHR_present_wait enabled by us
  bool recordResume = false;            // a recording was running on a destroyed swapchain
  // live streaming through gamestreamd (stream.inc): exportable memory (VK_KHR_external_memory_fd)
  struct Streamer* stream = nullptr;
  bool streamOk = false, streamDedicated = false, streamHasUuid = false;
  uint8_t streamUuid[16] = {};
  PFN_vkGetMemoryFdKHR getMemoryFd = nullptr;
  // replay_skip_shadows: the second eye's replay skips the shadow-map passes (conditional rendering
  // on a word of the parameter buffer: 1 first eye, 0 second eye)
  bool ssWant = false, ssOn = false;
  PFN_vkCmdBeginConditionalRenderingEXT ssBeginCond = nullptr;
  PFN_vkCmdEndConditionalRenderingEXT ssEndCond = nullptr;
  PFN_vkCmdClearAttachments ssClearAtt = nullptr;
  PFN_vkCmdClearDepthStencilImage ssClearDS = nullptr;
  std::mutex ssLock;
  struct SsImg { VkFormat fmt; VkExtent2D ext; };
  struct SsView { VkImage img; uint32_t mip, layer; };
  std::unordered_map<VkImage, SsImg> ssImgs;          // depth images
  std::unordered_map<VkImageView, SsView> ssViews;
  std::unordered_set<VkImage> ssBad;    // never skipped: drawn more than once per frame, or written outside passes
  std::unordered_set<VkImage> ssUsed;   // images whose passes are skipped in the second eye
  std::unordered_map<VkImage, VkImageLayout> ssLayout;  // last layout seen (recording order)
  std::atomic<uint32_t> ssGameW{0}, ssGameH{0}, ssPasses{0}, ssLogged{0};

  OutputWindow* out = nullptr;     // own window on the glasses monitor
  VkSurfaceKHR outSurface = VK_NULL_HANDLE;
  int outState = 0;                // 0 undecided, 1 using own window, -1 using the game window

  bool stereoShaders = false;
  VkBuffer paramBuf = VK_NULL_HANDLE;
  VkDeviceMemory paramMem = VK_NULL_HANDLE;
  VkDeviceAddress paramAddr = 0;

  std::mutex shaderLock;
  std::unordered_map<VkShaderModule, ModuleEntry> modules;
  std::unordered_map<VkShaderModule, uint64_t> moduleHash;  // dump_shaders: module -> dumped file
  std::atomic<uint32_t> patchedCount{0}, skippedCount{0}, pipelineCount{0}, depthOnlyCount{0}, screenFixCount{0};
  bool screenFix = false;    // fix_shadows: correct the screen-space position rebuilds (fragment/compute)
  // fix_shadows: viewport width of the scene's G-buffer passes (params[5]: the SvPosition correction
  // turns the stereo shift into pixels with it)
  std::atomic<float> sceneVpW{0.0f};
  // occlusion queries: the pools, and what the game read (log: how many came back "hidden")
  std::mutex occLock;
  std::unordered_set<VkQueryPool> occPools;
  // replay: occlusion query results of the first eye (answers polls while the replay re-runs them)
  bool qcOk = false;
  PFN_vkCreateEvent qcCreateEvent = nullptr;
  PFN_vkDestroyEvent qcDestroyEvent = nullptr;
  PFN_vkGetEventStatus qcGetEventStatus = nullptr;
  PFN_vkResetEvent qcResetEvent = nullptr;
  PFN_vkCmdSetEvent qcCmdSetEvent = nullptr;
  PFN_vkCmdEndQuery qcCmdEndQuery = nullptr;
  std::mutex qcLock;
  struct QcPool {
    std::vector<uint64_t> endFrame;
    std::vector<uint32_t> endSerial, subSerial;  // last end recorded / last end submitted to the GPU
    uint32_t lo = 0, hi = 0;
    uint64_t usedFrame = UINT64_MAX;
  };
  std::unordered_map<VkQueryPool, QcPool> qcPools;
  struct QcRegion { uint32_t lo, n; VkDeviceSize off; };
  struct QcSlot {
    VkEvent ev = VK_NULL_HANDLE;
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    const char* map = nullptr;
    VkDeviceSize size = 0;
    uint64_t frame = 0;
    bool pending = false;
    std::unordered_map<VkQueryPool, QcRegion> region;
  };
  static constexpr int kQcSlots = 4;
  QcSlot qcSlots[kQcSlots];
  std::atomic<uint32_t> qcServed{0}, occPolls{0}, qcVisible{0}, qcWaited{0}, qcWaitFail{0}, qcThrottled{0};
  std::atomic<uint64_t> qcWaitUs{0};
  std::atomic<uint64_t> occReads{0}, occZero{0};
  uint32_t occLogTick = 0;
  // classic render passes: per subpass, its colour attachment count and depth format (to tell
  // shadow-map pipelines, which have no colour, as with dynamic rendering)
  std::mutex rpLock;
  std::unordered_map<VkRenderPass, std::vector<std::pair<uint32_t, int>>> renderPasses;
  // trace_readback: images (format, size) and the copies out of them already logged
  std::mutex trLock;
  std::unordered_map<VkImage, std::pair<VkFormat, VkExtent3D>> trImgs;
  std::unordered_map<std::string, uint64_t> trSeen;
  bool unshiftD16 = false;   // fix_shadows: 16-bit depth-only pipelines (Unreal shadow maps) unshifted
  uint32_t lastFixLog[2] = {UINT32_MAX, UINT32_MAX};

  std::mutex swapLock;
  std::unordered_map<VkSwapchainKHR, Swapchain*> swapchains;
  uint64_t frame = 0;  // presents to virtual swapchains; even = left eye
  Clock::time_point lastPresent{};  // for the frame limiter

  // ---- replay mode: the frame's command buffers are submitted a second time for the right eye
  std::atomic<bool> replay{false};
  std::atomic<const char*> stage{"init"};     // what the layer is doing (for the stall watchdog)
  std::thread watchdog;
  std::atomic<bool> stopWatchdog{false};
  int badReplayWindows = 0;
  std::mutex recLock;                         // held by submits on the present queue and by present
  std::vector<VkCommandBuffer> recCbs;        // this frame's command buffers, in order
  // the held timeline signals of each recorded submission, and where its command buffers end in
  // recCbs: the replay signals each one right after replaying its command buffers, so DXVK can
  // retire its command lists one by one, as without the replay (not all at the end)
  struct RecGroup { size_t cbEnd; std::vector<VkSemaphore> sems; std::vector<uint64_t> vals; };
  std::vector<RecGroup> recGroups;
  std::unordered_map<VkSemaphore, uint64_t> heldTimeline;  // signals delayed until after the replay
  // shadow timeline semaphores: a held submission signals our copy of the game's semaphore with the
  // same value, so a submission on another queue that waits for it (DXVK's transfer / compute
  // queue, EDF 5 every frame) can wait for our copy instead: the GPU order is kept and the frame
  // can still be replayed (that wait used to give up the replay)
  struct Shadow { VkSemaphore sem = VK_NULL_HANDLE; uint64_t max = 0; };
  std::unordered_map<VkSemaphore, Shadow> shadowSems;
  std::atomic<uint32_t> waitsRedirected{0};
  std::vector<VkFence> heldFences;
  VkPipelineStageFlags flagReaders = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
  std::atomic<uint32_t> hudSyncs{0};  // hud_sync: right eyes given the left eye's HUD
  std::atomic<uint32_t> uploadAborts{0};  // frames not replayed: replay_uploads = fallback
  bool recMono = false;                       // replay impossible this frame (app needed a signal early)
  std::mutex semLock;
  std::unordered_set<VkSemaphore> timelineSems;
  std::atomic<uint32_t> monoFrames{0}, replayFrames{0}, skippedPairs{0}, halfPairs{0}, halfAborts{0};
  // replay: why frames went 2D (the first reason of each frame), counted until the next stats line
  // (under recLock; the names are string literals)
  const char* abortWhy[10] = {};
  uint32_t abortCount[10] = {};
  // skip_repeats: GPU work submitted since the last present (command buffers), to recognise
  // presents that only show the previous image again (emulators presenting faster than the game)
  std::atomic<uint64_t> work{0};
  double workEma = 0;
  std::atomic<uint32_t> repeatFrames{0};
  std::atomic<uint64_t> presentCount{0};
  // replay: time between the game's presents (smoothed), for telling a blocked game from a thread
  // that just waits for each frame's GPU work (DXVK's finisher thread)
  std::atomic<uint64_t> lastPresentNs{0}, presentGapNs{16666667};
  // replay: the game's submissions. A game blocked on a held signal stops submitting; the usual
  // longest pause between two submissions of a frame tells how long a pause is not a block
  std::atomic<uint64_t> lastSubmitNs{0}, frameMaxGapNs{0}, submitGapNs{8000000};
  std::atomic<uint64_t> lastAbortNs{0};  // when the last replay was given up (NowNs)
  std::atomic<uint32_t> abortQuick{0}, abortLimit{0}, abortBusySpared{0};
  // diagnosis: submissions per frame, for replayed frames and at the moment a frame could not be
  std::atomic<uint32_t> frameSubmits{0};
  // replay: DXVK keeps a limited number of command lists in flight and blocks when they are all
  // unfinished; the ones of a frame being replayed cannot finish before its present. The game's
  // submissions still on the GPU or held (timeline value each signals), oldest first, and the
  // limit learnt from the blocks (0 = not seen yet). Near it, the frame gives up its replay at
  // once (an alternate pair) instead of blocking the game for 1.5 frames (a hitch).
  std::deque<std::pair<VkSemaphore, uint64_t>> inFlight;
  PFN_vkGetSemaphoreCounterValue getSemValue = nullptr;
  uint32_t queueCap = 0;
  Clock::time_point capSetAt{};
  std::atomic<uint32_t> capAborts{0};
  uint64_t subsReplayed = 0, subsAborted = 0, cbsAborted = 0;
  uint32_t subsAbortMax = 0;
  std::atomic<int> swapCount{0};
  std::atomic<uint64_t> lastAbortPresent{0};
  // replay warm-up: the first seconds run in alternate (intros, shader compilation, loading)
  bool warmupPending = false;
  Clock::time_point firstPresent{};
  Clock::time_point replaySince{};
  void* paramMap = nullptr;  // persistently mapped parameter buffer (projection samples)

  // ---- depth mode
  bool depthMode = false;
  bool hybrid = false;       // mode = hybrid: depthMode machinery, but each frame renders one real eye
  bool replayHybrid = false; // replay with replay_fallback = hybrid: the depth machinery is ready (images,
                             // shaders) and runs (depthMode) only while switched to hybrid mode
  bool depthArmed = false;   // depth / hybrid images and views are tracked (also while depthMode is off)
  // replay_fallback = hybrid: frames not replayed among the last 64 (bits), when to go back to replay,
  // how long the next stay in hybrid is, when replay last came back
  uint64_t failBits = 0;
  // while in hybrid: what the game signalled since the last present (a CPU wait on one of those is
  // what makes a frame impossible to replay), frames in a row without such a wait
  std::mutex hyLock;
  std::unordered_map<VkSemaphore, uint64_t> hySignals;
  std::vector<VkFence> hyFences;
  std::atomic<uint32_t> hyBlocks{0};
  uint32_t hyClean = 0;
  uint32_t hyNoScene = 0;             // hybrid frames in a row without a 3D scene (menus)
  Clock::time_point noHybridUntil{};  // menus: no hybrid until then (their frames go as alternate)
  std::atomic<uint32_t> fallbackSwitches{0}, fallbackFrames{0};
  std::atomic<uint64_t> lastDepthFrame{UINT64_MAX};  // frame of the last scene depth copy (menus: none)
  // replay with replay_fallback = hybrid and flat_menus: frame of the last pass drawing a 3D scene
  // (game-size depth, 8+ draws); none for a while = a 2D screen (title, menu), shown flat
  std::atomic<uint64_t> replaySceneFrame{0};
  // projection samples are grouped by "stage" of the scene: how many times its depth was cleared
  // in the frame. Some games draw the far scene with one camera, clear the depth and draw the near
  // scene with another (EDF 6): only the last stage is in the depth copy, so only its camera counts.
  std::atomic<uint32_t> calibGroup{0};     // stages so far in the frame being recorded (reset every frame)
  VkImage stageImg[4] = {};                // the depth image of each stage (caller holds depthLock)
  uint32_t curStage = 0;                   // stage of the last scene pass (caller holds depthLock)
  std::atomic<uint64_t> stageFrameAt{UINT64_MAX};  // (MAX: never)   // last frame whose start was seen in the passes
  std::atomic<uint32_t> lastCopyGroup{0};  // stage of the last depth copy
  std::atomic<uint32_t> copiedStages{0};   // stages whose depth was copied in the frame being recorded
  uint64_t lastClassFrame = 0;
  uint32_t depthFlip = 0;                  // the depth is upside down compared with the image (Unity)
  int flipVotes = 0;
  uint64_t lastFlipCheck = 0;
  bool hintedDepth = false;
  bool canCalib = false;     // vertexPipelineStoresAndAtomics enabled
  std::mutex depthLock;
  struct DepthImg { VkFormat fmt; VkExtent2D ext; bool single; };
  std::unordered_map<VkImage, DepthImg> depthImgs;
  struct ViewInfo { VkImage img; uint32_t mip, layer; };
  std::unordered_map<VkImageView, ViewInfo> depthViews;
  // HUD separation (depth / hybrid): the game's own back buffer gets the finished scene first and
  // the HUD on top; a copy taken in between is the scene without HUD (under depthLock)
  struct ColorImg { VkFormat fmt; VkExtent2D ext; uint32_t samples; };
  std::unordered_map<VkImage, ColorImg> colorImgs;
  std::unordered_map<VkImageView, VkImage> colorViews;
  std::unordered_set<VkImage> presentedImgs;   // the layer's virtual swapchain images
  VkExtent2D gameExt{};
  VkFormat scFormat = VK_FORMAT_UNDEFINED;
  VkImage lastColorImg = VK_NULL_HANDLE;       // colour target of the last game-sized pass
  VkImage bbImg = VK_NULL_HANDLE;
  // the game's back buffers: some games draw into two or three in turn (double buffering inside the
  // game, MotorStorm RPCS3): all of them, same size and format as bbImg
  std::vector<VkImage> bbSet;
  std::deque<VkImage> bbHist;  // the last candidates voted (one per present)
  bool bbUsable = false, bbSwapRB = false, bb10 = false;
  // a multisampled back buffer is resolved into this image before the snapshot copy
  VkImage bbResolve = VK_NULL_HANDLE;
  VkDeviceMemory bbResolveMem = VK_NULL_HANDLE;
  VkFormat bbResolveFmt = VK_FORMAT_UNDEFINED;
  VkExtent2D bbResolveExt{};
  uint32_t bbSamples = 1;
  std::vector<std::pair<VkImage, VkDeviceMemory>> retiredImgs;
  VkBuffer snapBuf = VK_NULL_HANDLE;
  VkDeviceMemory snapMem = VK_NULL_HANDLE;
  VkDeviceAddress snapAddr = 0;
  VkDeviceSize snapSize = 0;
  // HUD separation: kSnapSlots copies (the last frames'); the present picks the one of its frame
  VkDeviceSize snapSlotBytes = 0;
  std::atomic<uint32_t> snapNext{0};
  std::atomic<uint64_t> slotFrame[3] = {{0}, {0}, {0}};
  std::atomic<bool> snapDone{false}, bbFilled{false};
  std::atomic<uint32_t> bbDraws{0};  // draws (and copies) into the back buffer in this frame so far
  std::atomic<int64_t> lastSnapNs{0};
  std::atomic<uint64_t> depthFrameAt{UINT64_MAX};  // (MAX: never)  // last frame the scene depth was cleared (HUD frame boundary)
  std::atomic<uint32_t> snapTaken{0};  // copies taken since the last report
  VkCommandBuffer lastBBcb = VK_NULL_HANDLE;
  bool snapBad = false, loggedSnap = false;
  // which draw into the back buffer ends the scene: the copy is taken after draw number 'split'.
  // Automatic (hud_split = 0): starts at 1 and moves on while the copies do not fit the game image
  uint32_t autoSplit = 1, lastSplit = 0, snapTried = 0, snapMatched = 0;
  bool splitConfirmed = false;  // HUD separation: this split point matched 90%+ of a window of frames
  int lastHudCfg = -1;
  // dump_shaders: what each pipeline is (vs / fs hashes), for the pass trace of a capture
  std::mutex pipeDescLock;
  std::unordered_map<VkPipeline, std::string> pipeDesc;
  // a device that renders but presents nothing (another device presents its images: Xbox 360
  // recompilations such as OutRun Online Arcade render on one VkDevice and show it with another): its
  // stereo parameters follow the presenting device's eye, frame by frame (alternate mode)
  std::mutex secLock;
  uint64_t secApplied = 0;
  uint64_t secShown = 0;  // (presenting device: the drawing device's frame count at the last present)
  std::map<std::tuple<uint32_t, uint32_t, uint32_t>, VkCommandBuffer> secCbs;  // (family, k, conv) -> update
  std::map<uint32_t, VkCommandPool> secPools;
  std::atomic<int> traceFrames{0};  // Ctrl+Shift+F11 in depth / hybrid: log the passes of the next frame
  uint64_t snapBadUntil = 0;
  VkBuffer depthBuf = VK_NULL_HANDLE;       // raw depth copy, written inside the game's command buffers
  VkDeviceMemory depthMem = VK_NULL_HANDLE;
  VkDeviceAddress depthAddr = 0;
  VkDeviceSize depthCap = 0;
  VkBuffer metaBuf = VK_NULL_HANDLE;        // [Dw, Dh, format, copies] of the last copy
  VkDeviceMemory metaMem = VK_NULL_HANDLE;
  VkDeviceAddress metaAddr = 0;
  std::vector<std::pair<VkBuffer, VkDeviceMemory>> retiredBufs;  // may still be in recorded command buffers
  std::atomic<float> depthAspect{0.0f};     // game image aspect ratio (swapchain)
  std::atomic<float> depthArea{0.0f};       // game image pixels
  std::atomic<uint32_t> depthCopies{0};
  std::atomic<bool> loggedRenderPass{false};
  VkPipelineLayout synthLayout = VK_NULL_HANDLE;
  VkPipeline synthPipe[5] = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
  // projection of each scene stage (calibGroup): z_ndc = A + B / w
  struct Proj {
    float A = 0, B = 0;
    bool ok = false;
    int switchVotes = 0;                    // fits in a row that disagree with the current projection
    uint32_t inliers = 0, samples = 0;
  } proj[4];
  // the scene's depth buffers: the size/format class with the most draws (ping-pong buffers of
  // the same class all count); other depth targets (reflections, particles...) are not copied
  std::unordered_map<uint64_t, uint64_t> classDraws;  // under depthLock
  std::atomic<uint64_t> mainClass{0};

  uint64_t lastFitFrame = 0;
};

std::mutex g_lock;
std::unordered_map<void*, InstanceData*> g_instByKey;
std::unordered_map<VkPhysicalDevice, InstanceData*> g_instByPhys;
std::unordered_map<void*, DeviceData*> g_devByKey;

InstanceData* Inst(const void* h) {
  std::lock_guard<std::mutex> l(g_lock);
  auto it = g_instByKey.find(Key(h));
  return it == g_instByKey.end() ? nullptr : it->second;
}
InstanceData* InstFromPhys(VkPhysicalDevice p) {
  std::lock_guard<std::mutex> l(g_lock);
  auto it = g_instByPhys.find(p);
  if (it != g_instByPhys.end()) return it->second;
  auto it2 = g_instByKey.find(Key(p));
  if (it2 != g_instByKey.end()) return it2->second;
  if (g_instByKey.size() == 1) return g_instByKey.begin()->second;
  return nullptr;
}
// the presenting device's next eye, for devices that render without presenting (see secLock)
std::atomic<uint64_t> g_secSeq{0};
std::atomic<uint32_t> g_secK{0};
// the rendering device's frames (one per submission): each one is drawn for the next eye in turn;
// the presenting device shows each image in the eye it was drawn for (g_secRight: the latest one)
std::atomic<uint64_t> g_secFrames{0};
std::atomic<bool> g_secRight{false};
std::atomic<int64_t> g_secLastNs{0};
// Which frame does the presenting device show? The drawing device signals a timeline semaphore when a
// frame is done and the presenting device waits for that value (shared semaphore): value -> eye.
std::mutex g_secValLock;
std::unordered_map<uint64_t, bool> g_secVal;
std::deque<uint64_t> g_secValOrder;
std::atomic<bool> g_presRight{false};
std::atomic<int64_t> g_presMatchNs{0};
std::atomic<uint32_t> g_presMatches{0}, g_secSignals{0};
// secondary_frames = submit: each submission of the drawing device is a frame; the presenting device
// shows them in order (the eyes of the frames not shown yet)
std::mutex g_secQLock;
std::deque<bool> g_secQueue;
std::atomic<uint32_t> g_secQDropped{0};
// Ctrl+Shift+F11 with another drawing device: the order of its submissions and the presents, to find
// where its frames begin and end
std::atomic<uint32_t> g_dgCond{0}, g_dgIndirect{0}, g_dgDispInd{0}, g_dgQBegin{0}, g_dgQReset{0}, g_dgHostReset{0},
    g_dgQCopy{0}, g_dgQCopyNotForced{0}, g_dgDispatch{0};
std::atomic<int> g_secTrace{0};
std::atomic<int64_t> g_secTrace0{0};
void SecTrace(const char* what, int a, int b, int c, int d, int e) {
  if (g_secTrace.load() <= 0) return;
  const int left = --g_secTrace;
  if (left < 0) return;
  Log(1, "  [%7.2f ms] %s %d %d %d %d %d", (int64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()) - g_secTrace0.load()) / 1e6, what, a, b, c, d, e);
  if (!left) Log(1, "---- end of the device order trace");
}
void SecNoteSignal(uint64_t v, bool right) {
  if (!v) return;
  std::lock_guard<std::mutex> l(g_secValLock);
  auto it = g_secVal.find(v);
  if (it == g_secVal.end()) {
    g_secValOrder.push_back(v);
    if (g_secValOrder.size() > 512) {
      g_secVal.erase(g_secValOrder.front());
      g_secValOrder.pop_front();
    }
  }
  g_secVal[v] = right;
  ++g_secSignals;
}
void SecNoteWait(uint64_t v) {
  if (!v) return;
  std::lock_guard<std::mutex> l(g_secValLock);
  auto it = g_secVal.find(v);
  if (it == g_secVal.end()) return;
  g_presRight = it->second;
  g_presMatchNs = int64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                              std::chrono::steady_clock::now().time_since_epoch()).count());
  ++g_presMatches;
}
// (stats: frames of the other device that got the next eye, presents it skipped, submissions)
// cost of the layer's own work, per frame (stats): parameter updates (each with two pipeline
// barriers), HUD snapshots, and the GPU time of the second eye's replay
std::atomic<uint32_t> g_pfCalib{0}, g_pfParams{0}, g_pfSnap{0};
std::atomic<uint32_t> g_dgRerecorded{0}, g_dgSecondary{0}, g_dgXfb{0}, g_dgXfbResume{0}, g_dgByteCount{0}, g_dgDispatchN{0}, g_dgBufCopy{0};
std::atomic<uint32_t> g_secApplied{0}, g_secMissed{0}, g_secSubmits{0};

DeviceData* Dev(const void* h) {
  std::lock_guard<std::mutex> l(g_lock);
  auto it = g_devByKey.find(Key(h));
  return it == g_devByKey.end() ? nullptr : it->second;
}

QueueInfo* GetQueueInfo(DeviceData* dd, VkQueue q) {
  std::lock_guard<std::mutex> l(dd->queueLock);
  auto& p = dd->queues[q];
  if (!p) p.reset(new QueueInfo());
  return p.get();
}

// Presentation extensions can never work with the virtual swapchain (the left-eye frame is
// never presented on its own, present IDs / waits would never complete): always hidden.
const char* const kAlwaysHidden[] = {
    "VK_KHR_present_wait",           "VK_KHR_present_wait2",          "VK_KHR_present_id",
    "VK_KHR_present_id2",            "VK_EXT_swapchain_maintenance1", "VK_KHR_swapchain_maintenance1",
    "VK_NV_low_latency2",            "VK_AMD_anti_lag",               "VK_EXT_full_screen_exclusive",
    "VK_GOOGLE_display_timing",      "VK_EXT_present_timing",
    // pipelines built from cached shader identifiers or shader objects carry no SPIR-V to patch
    "VK_EXT_shader_module_identifier", "VK_EXT_shader_object",
};
// Hidden by default (hide_extensions = 0 shows it): library pipelines are patched too, but less tested
const char* const kShaderPathHidden[] = {
    "VK_EXT_graphics_pipeline_library",
};
// Hidden with hide_mesh_shaders = 1: mesh-shader geometry gets no stereo shift (e.g. UE5 Nanite),
// without these extensions VKD3D-Proton reports no mesh shader support and engines fall back
const char* const kMeshHidden[] = {"VK_EXT_mesh_shader", "VK_NV_mesh_shader"};
bool IsHidden(const char* name) {
  for (const char* h : kAlwaysHidden)
    if (!strcmp(h, name)) return true;
  if (Cfg().hideMeshShaders)
    for (const char* h : kMeshHidden)
      if (!strcmp(h, name)) return true;
  if (Cfg().hideExtensions)
    for (const char* h : kShaderPathHidden)
      if (!strcmp(h, name)) return true;
  return false;
}

float EyeK(uint64_t frame) {
  const Config& c = Cfg();
  if (!c.stereo) return 0.0f;
  float sign = (frame & 1) ? 1.0f : -1.0f;  // even frame = left eye
  if (c.swapEyes) sign = -sign;
  return sign * c.separation;
}

// params[4]: the screen-space corrections on (1) or off (0, Ctrl+Shift+Pause to compare)
float ScreenFixFactor() { return (Cfg().fixShadows != 0 && Cfg().fixShadowsOn) ? 1.0f : 0.0f; }

// Unreal Engine games ship as <Project>-Win64-Shipping.exe (also -WinGDK-, -Linux-...)
bool IsUnrealGame() {
  const std::string& g = GameName();
  return g.size() > 13 && strcasecmp(g.c_str() + g.size() - 13, "-Shipping.exe") == 0;
}

uint32_t FindMemType(DeviceData* dd, uint32_t bits, VkMemoryPropertyFlags want,
                     VkMemoryPropertyFlags prefer = 0) {
  for (int pass = 0; pass < 2; ++pass) {
    VkMemoryPropertyFlags f = want | (pass == 0 ? prefer : 0);
    for (uint32_t i = 0; i < dd->memProps.memoryTypeCount; ++i)
      if ((bits & (1u << i)) && (dd->memProps.memoryTypes[i].propertyFlags & f) == f) return i;
  }
  for (uint32_t i = 0; i < dd->memProps.memoryTypeCount; ++i)
    if (bits & (1u << i)) return i;
  return UINT32_MAX;
}

// ------------------------------------------------------------------------------------
// Instance hooks
// ------------------------------------------------------------------------------------
VKAPI_ATTR VkResult VKAPI_CALL hook_CreateInstance(const VkInstanceCreateInfo* ci,
                                                   const VkAllocationCallbacks* alloc,
                                                   VkInstance* pInstance) {
  auto* chain = (VkLayerInstanceCreateInfo*)ci->pNext;
  while (chain && !(chain->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO &&
                    chain->function == VK_LAYER_LINK_INFO))
    chain = (VkLayerInstanceCreateInfo*)chain->pNext;
  if (!chain) return VK_ERROR_INITIALIZATION_FAILED;
  PFN_vkGetInstanceProcAddr gipa = chain->u.pLayerInfo->pfnNextGetInstanceProcAddr;
  chain->u.pLayerInfo = chain->u.pLayerInfo->pNext;
  auto create = (PFN_vkCreateInstance)gipa(VK_NULL_HANDLE, "vkCreateInstance");
  LoadConfig();
  // enable the Xlib surface extension so we can open our own output window on the glasses
  VkResult r = VK_ERROR_EXTENSION_NOT_PRESENT;
  if (Cfg().ownWindow == 1 && getenv("NV3D_ADD_XLIB")) {  // opt-in: games normally already have it
    std::vector<const char*> exts(ci->ppEnabledExtensionNames, ci->ppEnabledExtensionNames + ci->enabledExtensionCount);
    for (const char* want : {"VK_KHR_surface", "VK_KHR_xlib_surface"}) {
      bool have = false;
      for (const char* e : exts) have |= !strcmp(e, want);
      if (!have) exts.push_back(want);
    }
    VkInstanceCreateInfo ci2 = *ci;
    ci2.enabledExtensionCount = uint32_t(exts.size());
    ci2.ppEnabledExtensionNames = exts.data();
    r = create(&ci2, alloc, pInstance);
  }
  // shader stereo needs Vulkan 1.1+ (buffer device address): games that ask for 1.0 (Serious Sam
  // Fusion's Vulkan renderer) get the instance created with 1.2 when the loader has it
  uint32_t bumped = 0;
  if (r != VK_SUCCESS && !Cfg().passthrough && Cfg().patchShaders &&
      (!ci->pApplicationInfo || ci->pApplicationInfo->apiVersion < VK_API_VERSION_1_1)) {
    // (not asked to the loader: the next layer may not answer global queries; an old loader just
    // refuses the instance and the game's own request is used)
    {
      VkApplicationInfo ai{VK_STRUCTURE_TYPE_APPLICATION_INFO};
      if (ci->pApplicationInfo) ai = *ci->pApplicationInfo;
      ai.apiVersion = VK_API_VERSION_1_2;
      VkInstanceCreateInfo ci2 = *ci;
      ci2.pApplicationInfo = &ai;
      r = create(&ci2, alloc, pInstance);
      if (r == VK_SUCCESS) bumped = VK_API_VERSION_1_2;
    }
  }
  if (r != VK_SUCCESS) r = create(ci, alloc, pInstance);
  if (r != VK_SUCCESS) return r;

  auto* id = new InstanceData();
  id->instance = *pInstance;
  id->gipa = gipa;
  if (ci->pApplicationInfo && ci->pApplicationInfo->apiVersion)
    id->apiVersion = ci->pApplicationInfo->apiVersion;
  if (bumped) {
    id->apiVersion = bumped;
    Log(1, "the game asked for Vulkan 1.0: instance created with 1.2 (needed by the stereo shaders)");
  }
#define LOAD(n) id->d.n = (PFN_vk##n)gipa(*pInstance, "vk" #n);
  INST_FUNCS(LOAD)
#undef LOAD
  id->createXlibSurface = gipa(*pInstance, "vkCreateXlibSurfaceKHR");
  std::lock_guard<std::mutex> l(g_lock);
  g_instByKey[Key(*pInstance)] = id;
  return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL hook_DestroyInstance(VkInstance instance, const VkAllocationCallbacks* a) {
  InstanceData* id = Inst(instance);
  if (!id) return;
  id->d.DestroyInstance(instance, a);
  std::lock_guard<std::mutex> l(g_lock);
  g_instByKey.erase(Key(instance));
  for (auto it = g_instByPhys.begin(); it != g_instByPhys.end();)
    it = (it->second == id) ? g_instByPhys.erase(it) : std::next(it);
  delete id;
}

VKAPI_ATTR VkResult VKAPI_CALL hook_EnumeratePhysicalDevices(VkInstance instance, uint32_t* count,
                                                             VkPhysicalDevice* devs) {
  InstanceData* id = Inst(instance);
  VkResult r = id->d.EnumeratePhysicalDevices(instance, count, devs);
  if (devs && (r == VK_SUCCESS || r == VK_INCOMPLETE)) {
    std::lock_guard<std::mutex> l(g_lock);
    for (uint32_t i = 0; i < *count; ++i) g_instByPhys[devs[i]] = id;
  }
  return r;
}

VkResult EnumGroups(PFN_vkEnumeratePhysicalDeviceGroups fn, InstanceData* id, VkInstance instance,
                    uint32_t* count, VkPhysicalDeviceGroupProperties* props) {
  VkResult r = fn(instance, count, props);
  if (props && (r == VK_SUCCESS || r == VK_INCOMPLETE)) {
    std::lock_guard<std::mutex> l(g_lock);
    for (uint32_t i = 0; i < *count; ++i)
      for (uint32_t j = 0; j < props[i].physicalDeviceCount; ++j)
        g_instByPhys[props[i].physicalDevices[j]] = id;
  }
  return r;
}
VKAPI_ATTR VkResult VKAPI_CALL hook_EnumeratePhysicalDeviceGroups(
    VkInstance instance, uint32_t* count, VkPhysicalDeviceGroupProperties* props) {
  InstanceData* id = Inst(instance);
  return EnumGroups(id->d.EnumeratePhysicalDeviceGroups, id, instance, count, props);
}
VKAPI_ATTR VkResult VKAPI_CALL hook_EnumeratePhysicalDeviceGroupsKHR(
    VkInstance instance, uint32_t* count, VkPhysicalDeviceGroupProperties* props) {
  InstanceData* id = Inst(instance);
  return EnumGroups(id->d.EnumeratePhysicalDeviceGroupsKHR, id, instance, count, props);
}

VKAPI_ATTR VkResult VKAPI_CALL hook_EnumerateDeviceExtensionProperties(
    VkPhysicalDevice phys, const char* layerName, uint32_t* count, VkExtensionProperties* props) {
  if (layerName && !strcmp(layerName, LAYER_NAME)) {
    *count = 0;
    return VK_SUCCESS;
  }
  InstanceData* id = InstFromPhys(phys);
  if (!id) return VK_ERROR_INITIALIZATION_FAILED;
  if (layerName || Cfg().passthrough)
    return id->d.EnumerateDeviceExtensionProperties(phys, layerName, count, props);

  uint32_t n = 0;
  VkResult r = id->d.EnumerateDeviceExtensionProperties(phys, nullptr, &n, nullptr);
  if (r != VK_SUCCESS) return r;
  std::vector<VkExtensionProperties> all(n);
  r = id->d.EnumerateDeviceExtensionProperties(phys, nullptr, &n, all.data());
  if (r != VK_SUCCESS && r != VK_INCOMPLETE) return r;
  all.resize(n);
  std::vector<VkExtensionProperties> kept;
  for (auto& e : all)
    if (!IsHidden(e.extensionName)) kept.push_back(e);
  if (!props) {
    *count = uint32_t(kept.size());
    return VK_SUCCESS;
  }
  uint32_t c = std::min<uint32_t>(*count, uint32_t(kept.size()));
  std::copy(kept.begin(), kept.begin() + c, props);
  *count = c;
  return c < kept.size() ? VK_INCOMPLETE : VK_SUCCESS;
}

// ------------------------------------------------------------------------------------
// Stall watchdog: if the game stops presenting, say where we are and release held signals
// ------------------------------------------------------------------------------------
void AbortReplayLocked(DeviceData* dd, const char* why);

// CPU time (ns) used so far by the game's threads (not the layer's, not 'except')
uint64_t GameCpuNs(pid_t except) {
  DIR* d = opendir("/proc/self/task");
  if (!d) return 0;
  std::unordered_set<pid_t> skip;
  {
    std::lock_guard<std::mutex> l(stereo3d::g_ltLock);
    skip = stereo3d::g_layerTids;
  }
  skip.insert(except);
  uint64_t sum = 0;
  char path[64], buf[96];
  while (dirent* e = readdir(d)) {
    if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
    if (skip.count(pid_t(atoi(e->d_name)))) continue;
    snprintf(path, sizeof path, "/proc/self/task/%s/schedstat", e->d_name);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) continue;
    ssize_t k = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (k <= 0) continue;
    buf[k] = 0;
    sum += strtoull(buf, nullptr, 10);
  }
  closedir(d);
  return sum;
}

// the same, cheaper (one clock read + the layer's few threads): for checks made very often
uint64_t GameCpuFastNs() {
  timespec ts{};
  clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
  uint64_t sum = uint64_t(ts.tv_sec) * 1000000000ull + uint64_t(ts.tv_nsec), mine = 0;
  std::unordered_set<pid_t> lt;
  {
    std::lock_guard<std::mutex> l(stereo3d::g_ltLock);
    lt = stereo3d::g_layerTids;
  }
  char path[64], buf[96];
  for (pid_t t : lt) {
    snprintf(path, sizeof path, "/proc/self/task/%d/schedstat", int(t));
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) continue;
    ssize_t k = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (k <= 0) continue;
    buf[k] = 0;
    mine += strtoull(buf, nullptr, 10);
  }
  return sum > mine ? sum - mine : 0;
}

// What every thread of the process is doing (name, state, kernel wait channel)
void LogThreads() {
  DIR* d = opendir("/proc/self/task");
  if (!d) return;
  int n = 0;
  while (dirent* e = readdir(d)) {
    if (e->d_name[0] == '.') continue;
    std::string base = std::string("/proc/self/task/") + e->d_name;
    auto readFile = [](const std::string& p) {
      std::string s;
      if (FILE* f = fopen(p.c_str(), "r")) {
        char buf[256];
        size_t k = fread(buf, 1, sizeof(buf) - 1, f);
        buf[k] = 0;
        s = buf;
        fclose(f);
      }
      while (!s.empty() && (s.back() == '\n' || s.back() == ' ')) s.pop_back();
      return s;
    };
    std::string comm = readFile(base + "/comm"), wchan = readFile(base + "/wchan"), stat = readFile(base + "/stat");
    std::string sys = readFile(base + "/syscall");
    char state = '?';
    size_t rp = stat.rfind(')');
    if (rp != std::string::npos && rp + 2 < stat.size()) state = stat[rp + 2];
    if (sys.size() > 12) sys = sys.substr(0, sys.find(' '));
    Log(0, "  thread %s %-16s state %c wchan %-24s syscall %s", e->d_name, comm.c_str(), state, wchan.c_str(),
        sys.c_str());
    if (++n >= 64) break;
  }
  closedir(d);
}

void WatchdogMain(DeviceData* dd) {
  RegisterLayerThread();
  uint64_t last = dd->presentCount.load();
  auto lastChange = Clock::now();
  int level = 0;
  while (!dd->stopWatchdog.load()) {
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    uint64_t pc = dd->presentCount.load();
    auto now = Clock::now();
    if (pc != last || dd->swapCount.load() == 0) {
      if (level > 0 && pc != last) Log(0, "stall over, presenting again");
      last = pc;
      lastChange = now;
      level = 0;
      continue;
    }
    double st = std::chrono::duration<double>(now - lastChange).count();
    if ((level == 0 && st > 2.0) || (level == 1 && st > 6.0)) {
      ++level;
      Log(0, "STALL %.0f s without presenting (frame %llu). Layer state: %s. mode=%s", st,
          (unsigned long long)pc, dd->stage.load(), dd->replay ? "replay" : "alternate");
      LogThreads();
      if (dd->replay) {
        if (dd->recLock.try_lock()) {
          size_t held = dd->heldFences.size() + dd->heldTimeline.size() + dd->recCbs.size();
          Log(0, "  held: %zu fences, %zu timeline semaphores, %zu command buffers -> releasing",
              dd->heldFences.size(), dd->heldTimeline.size(), dd->recCbs.size());
          AbortReplayLocked(dd, "watchdog");
          // nothing held back by replay: the game is just busy (loading, compiling shaders);
          // replay is not the cause, keep it
          if (level == 2 && held == 0) Log(0, "  nothing held by replay: the game is busy (loading?), staying in replay");
          bool justStarted = lastChange - dd->replaySince < std::chrono::seconds(3);
          if (level == 2 && (held > 0 || justStarted)) {
            Log(0, "  still stalled: switching to alternate mode");
            dd->replay = false;
            dd->recMono = false;
          }
          dd->recLock.unlock();
        } else {
          Log(0, "  replay lock busy (the present thread is blocked: %s)", dd->stage.load());
        }
      }
    }
  }
}

// ------------------------------------------------------------------------------------
// Depth mode: the game renders one mono image per frame; both eyes are rebuilt from it and
// its depth buffer (copied right after the main scene pass inside the game's own command
// buffers). The depth -> distance mapping comes from (clip z, clip w) samples that the
// patched vertex shaders store into the parameter buffer.
// ------------------------------------------------------------------------------------
VkDeviceAddress BufAddr(DeviceData* dd, VkBuffer buf) {
  VkBufferDeviceAddressInfo bai{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
  bai.buffer = buf;
  auto gbda = (dd->apiVersion >= VK_API_VERSION_1_2 && dd->d.GetBufferDeviceAddress)
                  ? dd->d.GetBufferDeviceAddress : dd->d.GetBufferDeviceAddressKHR;
  if (!gbda) gbda = dd->d.GetBufferDeviceAddress;
  return gbda ? gbda(dd->device, &bai) : 0;
}

bool CreateDevBuf(DeviceData* dd, VkDeviceSize size, VkBufferUsageFlags usage, VkBuffer* buf, VkDeviceMemory* mem,
                  VkDeviceAddress* addr) {
  VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  bci.size = size;
  bci.usage = usage | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
  bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  if (dd->d.CreateBuffer(dd->device, &bci, nullptr, buf) != VK_SUCCESS) return false;
  VkMemoryRequirements req;
  dd->d.GetBufferMemoryRequirements(dd->device, *buf, &req);
  VkMemoryAllocateFlagsInfo fi{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
  fi.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &fi};
  ai.allocationSize = req.size;
  ai.memoryTypeIndex = FindMemType(dd, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  if (ai.memoryTypeIndex == UINT32_MAX || dd->d.AllocateMemory(dd->device, &ai, nullptr, mem) != VK_SUCCESS) {
    dd->d.DestroyBuffer(dd->device, *buf, nullptr);
    *buf = VK_NULL_HANDLE;
    return false;
  }
  dd->d.BindBufferMemory(dd->device, *buf, *mem, 0);
  if (addr) *addr = BufAddr(dd, *buf);
  return true;
}

bool IsDepthFormat(VkFormat f) {
  switch (f) {
    case VK_FORMAT_D16_UNORM: case VK_FORMAT_X8_D24_UNORM_PACK32: case VK_FORMAT_D32_SFLOAT:
    case VK_FORMAT_D16_UNORM_S8_UINT: case VK_FORMAT_D24_UNORM_S8_UINT: case VK_FORMAT_D32_SFLOAT_S8_UINT:
      return true;
    default:
      return false;
  }
}
bool HasStencil(VkFormat f) {
  return f == VK_FORMAT_D16_UNORM_S8_UINT || f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D32_SFLOAT_S8_UINT;
}
// how the depth aspect looks in a buffer copy: 0 float32, 1 unorm24 in 32 bits, 2 unorm16
uint32_t DepthCode(VkFormat f) {
  if (f == VK_FORMAT_D16_UNORM || f == VK_FORMAT_D16_UNORM_S8_UINT) return 2;
  if (f == VK_FORMAT_X8_D24_UNORM_PACK32 || f == VK_FORMAT_D24_UNORM_S8_UINT) return 1;
  return 0;
}

struct SynthPC {
  uint64_t color, depth, keys, outc, meta;
  uint32_t W, H;
  float a, b, kL, kR, conv, maxShift;
  uint64_t prev;   // hybrid: last real image of each eye (2*W*H), holes are filled from it
  uint32_t hyb;    // 1 = fill holes from prev
  uint64_t stats;  // orientation test counters (host-visible, in the parameter buffer)
  uint64_t snap;   // HUD separation: the game's back buffer before the HUD (W*H)
  uint32_t snapFlags;  // 1 = copies available, 2 = red / blue swapped, 4 = 10-bit copies
  uint32_t snapStride; // words between copies
  uint32_t snapMask;   // slots holding a recent copy
};
constexpr uint32_t kSnapSlots = 3;
constexpr uint32_t kStatsOffset = 3072;  // in the parameter buffer, after the projection samples
constexpr uint32_t kCondOffset = 4092;   // replay_skip_shadows: 1 = draw the shadow passes, 0 = skip (second eye)

bool InitDepthMode(DeviceData* dd) {
  if (!CreateDevBuf(dd, 256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, &dd->metaBuf,
                    &dd->metaMem, &dd->metaAddr) || !dd->metaAddr)
    return false;
  VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(SynthPC)};
  VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  plci.pushConstantRangeCount = 1;
  plci.pPushConstantRanges = &pcr;
  if (dd->d.CreatePipelineLayout(dd->device, &plci, nullptr, &dd->synthLayout) != VK_SUCCESS) return false;
  const uint32_t* code[5] = {kDepthSplatSpv, kDepthResolveSpv, kDepthMatchSpv, kHudMatchSpv, kHudSyncSpv};
  const size_t size[5] = {sizeof(kDepthSplatSpv), sizeof(kDepthResolveSpv), sizeof(kDepthMatchSpv),
                          sizeof(kHudMatchSpv), sizeof(kHudSyncSpv)};
  for (int i = 0; i < 5; ++i) {
    VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smci.codeSize = size[i];
    smci.pCode = code[i];
    VkShaderModule m;
    if (dd->d.CreateShaderModule(dd->device, &smci, nullptr, &m) != VK_SUCCESS) return false;
    VkComputePipelineCreateInfo cpci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cpci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpci.stage.module = m;
    cpci.stage.pName = "main";
    cpci.layout = dd->synthLayout;
    VkResult r = dd->d.CreateComputePipelines(dd->device, VK_NULL_HANDLE, 1, &cpci, nullptr, &dd->synthPipe[i]);
    dd->d.DestroyShaderModule(dd->device, m, nullptr);
    if (r != VK_SUCCESS) return false;
  }
  return true;
}

void DestroyDepthMode(DeviceData* dd) {
  VkDevice dev = dd->device;
  for (auto& p : dd->synthPipe)
    if (p) dd->d.DestroyPipeline(dev, p, nullptr);
  if (dd->synthLayout) dd->d.DestroyPipelineLayout(dev, dd->synthLayout, nullptr);
  auto freeBuf = [&](VkBuffer b, VkDeviceMemory m) {
    if (b) dd->d.DestroyBuffer(dev, b, nullptr);
    if (m) dd->d.FreeMemory(dev, m, nullptr);
  };
  freeBuf(dd->depthBuf, dd->depthMem);
  freeBuf(dd->snapBuf, dd->snapMem);
  freeBuf(dd->metaBuf, dd->metaMem);
  for (auto& r : dd->retiredBufs) freeBuf(r.first, r.second);
  dd->retiredBufs.clear();
  if (dd->bbResolve) dd->retiredImgs.push_back({dd->bbResolve, dd->bbResolveMem});
  dd->bbResolve = VK_NULL_HANDLE;
  dd->bbResolveMem = VK_NULL_HANDLE;
  for (auto& r : dd->retiredImgs) {
    dd->d.DestroyImage(dev, r.first, nullptr);
    if (r.second) dd->d.FreeMemory(dev, r.second, nullptr);
  }
  dd->retiredImgs.clear();
}

// the depth copy target, big enough for the game image at up to 1.5x its size in each direction
void EnsureDepthBuffer(DeviceData* dd, VkExtent2D game) {
  // one copy per scene stage (4); each big enough for up to 1.5x the game image in each direction
  VkDeviceSize need = (VkDeviceSize(game.width) * game.height * 4 * 9 / 4 + 255) & ~VkDeviceSize(255);
  std::lock_guard<std::mutex> l(dd->depthLock);
  dd->depthAspect = float(game.width) / float(std::max(1u, game.height));
  dd->depthArea = float(game.width) * float(game.height);
  if (need <= dd->depthCap) return;
  VkBuffer b;
  VkDeviceMemory m;
  VkDeviceAddress a;
  if (!CreateDevBuf(dd, need * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, &b, &m, &a)) {
    Log(0, "depth mode: cannot allocate %llu bytes for the depth copies", (unsigned long long)need * 4);
    return;
  }
  // the old one may be referenced by command buffers the game already recorded
  if (dd->depthBuf) dd->retiredBufs.push_back({dd->depthBuf, dd->depthMem});
  dd->depthBuf = b;
  dd->depthMem = m;
  dd->depthAddr = a;
  dd->depthCap = need;
}

// per command buffer: the depth attachment of the current dynamic rendering pass
struct CbDepth {
  VkPipeline tracePipe = VK_NULL_HANDLE, traceCompute = VK_NULL_HANDLE;  // (pass trace: bound pipelines)
  std::vector<std::pair<VkPipeline, uint32_t>> traceDraws;     // (pass trace: draws per pipeline, in order)
  VkImage img = VK_NULL_HANDLE;
  VkFormat fmt = VK_FORMAT_UNDEFINED;
  VkExtent2D ext{};
  VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
  uint32_t mip = 0, layer = 0, draws = 0;
  bool active = false, suspending = false, secondary = false;
  bool clears = false;  // the pass clears the depth (loadOp CLEAR)
  bool probe = false;   // replay flat_menus: the pass has a game-size depth (a 3D scene?)
  bool ssCond = false;            // replay_skip_shadows: inside a conditional shadow pass
  struct QEnd { VkQueryPool pool; uint32_t q, serial; };
  std::vector<QEnd> qEnds;        // replay: occlusion queries ended in this command buffer
  std::vector<uint64_t> ssKeys;   // shadow passes (image / layer / mip) cleared in this command buffer
  int flag = -1;        // params.flags last set in this command buffer (-1: not yet)
  bool shadowPass = false;  // unshift_shadows: this pass draws a shadow map without stereo shift
  bool shadowFlag = false;  // params.flags left at NoShift after a shadow map (reset by the next other pass)
  // the scene depth to copy: copied once per stage, just before the game clears it for the next stage
  // or when the command buffer ends (not after every pass: EDF 6 has ~30 scene passes per frame)
  bool pending = false;
  VkImage pImg = VK_NULL_HANDLE;
  VkFormat pFmt = VK_FORMAT_UNDEFINED;
  VkExtent2D pExt{};
  VkImageLayout pLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  uint32_t pMip = 0, pLayer = 0, pStage = 0;
  bool deferred = false;  // the pending copy, left to the submission (copy_deferred)
  uint32_t stage = 0;  // scene stage of the current pass
  // the current pass draws into the game's back buffer (HUD separation)
  bool bbPass = false, bbKhr = false, bbCanSplit = false, bbSecondary = false;
  VkImage bbImg = VK_NULL_HANDLE;
  VkImageLayout bbLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  VkRenderingInfo bbInfo{};
  std::vector<VkRenderingAttachmentInfo> bbColors;
  VkRenderingAttachmentInfo bbDepth{}, bbStencil{};
};
std::mutex g_cbLock;
std::unordered_map<VkCommandBuffer, CbDepth> g_cbDepth;
struct TlsCb { VkCommandBuffer cb = VK_NULL_HANDLE; CbDepth* st = nullptr; DeviceData* dd = nullptr; };
thread_local TlsCb t_cb;

inline TlsCb& CbState(VkCommandBuffer cb) {
  if (t_cb.cb != cb) {
    DeviceData* dd = Dev(cb);
    std::lock_guard<std::mutex> l(g_cbLock);
    // (entries of freed command buffers stay: games reuse their command buffers, the map stays small,
    // and other threads may hold a pointer to an entry)
    t_cb.st = &g_cbDepth[cb];
    t_cb.cb = cb;
    t_cb.dd = dd;
  }
  return t_cb;
}

// fix_shadows: the viewport width of the scene's G-buffer passes (4+ colour targets and a depth)
thread_local bool t_scenePass = false;
void NoteScenePass(DeviceData* dd, const VkRenderingInfo* ri) {
  if (!dd || !dd->screenFix) return;
  if (ri->flags & VK_RENDERING_RESUMING_BIT) return;
  t_scenePass = ri->colorAttachmentCount >= 4 && ri->pDepthAttachment && ri->pDepthAttachment->imageView;
  if (t_scenePass && ri->renderArea.extent.width) dd->sceneVpW = float(ri->renderArea.extent.width);
}
void NoteSceneViewport(DeviceData* dd, uint32_t n, const VkViewport* v) {
  if (!dd || !dd->screenFix || !t_scenePass || !n || !v) return;
  if (v[0].width > 0.0f) dd->sceneVpW = v[0].width;
}

VKAPI_ATTR VkResult VKAPI_CALL hook_CreateImage(VkDevice device, const VkImageCreateInfo* ci,
                                                const VkAllocationCallbacks* a, VkImage* img) {
  DeviceData* dd = Dev(device);
  if (Cfg().traceReadback && !dd->depthArmed) {
    VkResult r = dd->d.CreateImage(device, ci, a, img);
    if (r == VK_SUCCESS) {
      std::lock_guard<std::mutex> l(dd->trLock);
      dd->trImgs[*img] = {ci->format, ci->extent};
    }
    return r;
  }
  bool depth = dd->depthArmed && IsDepthFormat(ci->format) && ci->imageType == VK_IMAGE_TYPE_2D &&
               (ci->usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
  bool color = dd->depthArmed && !depth && ci->imageType == VK_IMAGE_TYPE_2D &&
               (ci->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) && ci->mipLevels >= 1;
  if (color) {  // possibly the game's back buffer: the layer may copy it (scene before the HUD)
    VkImageCreateInfo c = *ci;
    c.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;  // (multisampled: the source of a resolve)
    VkResult r = dd->d.CreateImage(device, &c, a, img);
    if (r != VK_SUCCESS) r = dd->d.CreateImage(device, ci, a, img);
    if (r != VK_SUCCESS) return r;
    std::lock_guard<std::mutex> l(dd->depthLock);
    dd->colorImgs[*img] = {ci->format, {ci->extent.width, ci->extent.height}, uint32_t(ci->samples)};
    return r;
  }
  if (!depth) return dd->d.CreateImage(device, ci, a, img);
  VkImageCreateInfo c = *ci;
  c.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;  // so the layer can copy it
  VkResult r = dd->d.CreateImage(device, &c, a, img);
  if (r != VK_SUCCESS) return dd->d.CreateImage(device, ci, a, img);
  std::lock_guard<std::mutex> l(dd->depthLock);
  dd->depthImgs[*img] = {ci->format, {ci->extent.width, ci->extent.height}, ci->samples == VK_SAMPLE_COUNT_1_BIT};
  return r;
}
VKAPI_ATTR void VKAPI_CALL hook_DestroyImage(VkDevice device, VkImage img, const VkAllocationCallbacks* a) {
  DeviceData* dd = Dev(device);
  if (dd->depthArmed && img) {
    std::lock_guard<std::mutex> l(dd->depthLock);
    dd->depthImgs.erase(img);
    dd->colorImgs.erase(img);
    if (img == dd->bbImg) dd->bbImg = VK_NULL_HANDLE, dd->bbUsable = false, dd->bbSet.clear();
    dd->bbSet.erase(std::remove(dd->bbSet.begin(), dd->bbSet.end(), img), dd->bbSet.end());
    dd->bbHist.erase(std::remove(dd->bbHist.begin(), dd->bbHist.end(), img), dd->bbHist.end());
    if (img == dd->lastColorImg) dd->lastColorImg = VK_NULL_HANDLE;
  }
  dd->d.DestroyImage(device, img, a);
}
VKAPI_ATTR VkResult VKAPI_CALL hook_CreateImageView(VkDevice device, const VkImageViewCreateInfo* ci,
                                                    const VkAllocationCallbacks* a, VkImageView* view) {
  DeviceData* dd = Dev(device);
  VkResult r = dd->d.CreateImageView(device, ci, a, view);
  if (r == VK_SUCCESS && dd->depthArmed) {
    std::lock_guard<std::mutex> l(dd->depthLock);
    if (dd->depthImgs.count(ci->image))
      dd->depthViews[*view] = {ci->image, ci->subresourceRange.baseMipLevel, ci->subresourceRange.baseArrayLayer};
    else if (dd->colorImgs.count(ci->image) || dd->presentedImgs.count(ci->image))
      dd->colorViews[*view] = ci->image;
  }
  return r;
}
VKAPI_ATTR void VKAPI_CALL hook_DestroyImageView(VkDevice device, VkImageView view, const VkAllocationCallbacks* a) {
  DeviceData* dd = Dev(device);
  if (dd->depthArmed && view) {
    std::lock_guard<std::mutex> l(dd->depthLock);
    dd->depthViews.erase(view);
    dd->colorViews.erase(view);
  }
  dd->d.DestroyImageView(device, view, a);
}

inline uint64_t DepthClass(const CbDepth& st) {
  return (uint64_t(st.ext.width) << 40) | (uint64_t(st.ext.height) << 20) | uint64_t(st.fmt & 0xFFFFF);
}
// replay flat_menus: the depth view has the shape and size of the game image (a 3D scene pass)
bool DepthViewIsScene(DeviceData* dd, VkImageView view) {
  std::lock_guard<std::mutex> l(dd->depthLock);
  auto v = dd->depthViews.find(view);
  if (v == dd->depthViews.end()) return false;
  auto im = dd->depthImgs.find(v->second.img);
  if (im == dd->depthImgs.end() || !im->second.single) return false;
  const float w = float(std::max(1u, im->second.ext.width >> v->second.mip));
  const float h = float(std::max(1u, im->second.ext.height >> v->second.mip));
  const float want = dd->depthAspect.load();
  return want > 0 && std::fabs(w / h / want - 1.0f) <= 0.30f && w * h >= 0.4f * dd->depthArea.load() && w >= 320;
}

void BeginRenderingCommon(TlsCb& t, const VkRenderingInfo* ri) {
  CbDepth& st = *t.st;
  DeviceData* dd = t.dd;
  bool resuming = (ri->flags & VK_RENDERING_RESUMING_BIT) != 0;
  if (!resuming) {
    st.active = false;
    st.probe = false;
    st.draws = 0;
  }
  st.suspending = (ri->flags & VK_RENDERING_SUSPENDING_BIT) != 0;
  st.secondary = (ri->flags & VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT) != 0;
  if (!resuming && dd && !dd->depthMode && dd->replayHybrid && Cfg().flatMenus && ri->pDepthAttachment &&
      ri->pDepthAttachment->imageView) {
    st.probe = DepthViewIsScene(dd, ri->pDepthAttachment->imageView);
    return;
  }
  if (resuming || !dd || !dd->depthMode || !ri->pDepthAttachment || !ri->pDepthAttachment->imageView) return;
  std::lock_guard<std::mutex> l(dd->depthLock);
  auto v = dd->depthViews.find(ri->pDepthAttachment->imageView);
  if (v == dd->depthViews.end()) return;
  auto im = dd->depthImgs.find(v->second.img);
  if (im == dd->depthImgs.end() || !im->second.single) return;
  VkExtent2D e{std::max(1u, im->second.ext.width >> v->second.mip), std::max(1u, im->second.ext.height >> v->second.mip)};
  float asp = float(e.width) / float(e.height), want = dd->depthAspect.load();
  // the scene's depth has (about) the shape and size of the game image; shadow maps, reflections
  // and other small passes do not
  // (up to 30% off: a 16:10 or 4:3 scene shown with black bars in a 16:9 window; square shadow maps are 44% off)
  if (want <= 0 || std::fabs(asp / want - 1.0f) > 0.30f) return;
  if (float(e.width) * float(e.height) < 0.4f * dd->depthArea.load()) return;
  VkDeviceSize bytes = VkDeviceSize(e.width) * e.height * (DepthCode(im->second.fmt) == 2 ? 2 : 4);
  if (bytes > dd->depthCap || e.width < 320) return;
  st.img = v->second.img;
  st.fmt = im->second.fmt;
  st.ext = e;
  st.layout = ri->pDepthAttachment->imageLayout;
  st.clears = ri->pDepthAttachment->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR;
  st.mip = v->second.mip;
  st.layer = v->second.layer;
  st.active = true;
  // The game clears its scene depth: a new frame begins (recorded in the game's order, unlike the
  // present: DXVK records that on its own thread, often after the next frame's first draws). The
  // HUD separation takes its next copy in this frame.
  const uint64_t main = dd->mainClass.load();
  if (st.clears && main && main == DepthClass(st)) dd->depthFrameAt = dd->frame;
  if (st.clears && main && main == DepthClass(st) && dd->snapDone.load()) {
    dd->snapDone = false;
    dd->bbFilled = false;
    dd->bbDraws = 0;
  }
}

// right after a scene pass: copy its depth into the layer's buffer, inside the game's command buffer
void RecordDepthCopy(DeviceData* dd, VkCommandBuffer cb, const CbDepth& st, uint32_t stage, bool count = true) {
  VkBuffer dst;
  VkDeviceSize stride;
  {
    std::lock_guard<std::mutex> l(dd->depthLock);
    dst = dd->depthBuf;
    stride = dd->depthCap;
  }
  if (!dst) return;
  const VkImageAspectFlags aspects = VK_IMAGE_ASPECT_DEPTH_BIT | (HasStencil(st.fmt) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
  const bool general = st.layout == VK_IMAGE_LAYOUT_GENERAL;
  const VkImageLayout copyLayout = general ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
  const VkPipelineStageFlags DEPTH_STAGES =
      VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
  VkImageMemoryBarrier ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  ib.srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
  ib.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
  ib.oldLayout = st.layout;
  ib.newLayout = copyLayout;
  ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  ib.image = st.img;
  ib.subresourceRange = {aspects, st.mip, 1, st.layer, 1};
  VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};  // earlier copies / readers of our buffers
  mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
  mb.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  dd->d.CmdPipelineBarrier(cb, DEPTH_STAGES | VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, nullptr, 1, &ib);
  // each scene stage (calibGroup) has its own copy: the eyes combine them pixel by pixel
  stage &= 3;
  VkBufferImageCopy r{};
  r.bufferOffset = stride * stage;
  r.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, st.mip, st.layer, 1};
  r.imageExtent = {st.ext.width, st.ext.height, 1};
  dd->d.CmdCopyImageToBuffer(cb, st.img, copyLayout, dst, 1, &r);
  uint32_t meta[3] = {st.ext.width, st.ext.height, DepthCode(st.fmt)};
  dd->d.CmdUpdateBuffer(cb, dd->metaBuf, 16 * stage, sizeof(meta), meta);
  if (count) dd->copiedStages |= 1u << stage;
  ib.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
  ib.dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                     VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
  ib.oldLayout = copyLayout;
  ib.newLayout = st.layout;
  mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
  dd->d.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0,
                           nullptr, 1, &ib);
  if (!count) return;
  ++dd->depthCopies;
  dd->lastDepthFrame = dd->frame;
  dd->lastCopyGroup = stage;
}
// The scene depth pending at the end of a command buffer is not copied there: D3D11 games on DXVK
// cut a frame into many submissions (EDF 5: 20-35 with many enemies), each one ended with a copy of
// the whole depth image and a wait for the GPU, and only the last one counted. The copy is decided at
// the next submission instead: dropped if that command buffer goes on with the same stage (it has
// its own copy pending), otherwise put right before it (a recorded command buffer, kept per image),
// or recorded at the present if nothing came in between.
struct DefCopyKey {
  VkImage img; VkImageLayout layout; VkFormat fmt; uint32_t w, h, mip, layer, stage; VkBuffer buf;
  bool operator<(const DefCopyKey& o) const {
    return std::tie(img, layout, fmt, w, h, mip, layer, stage, buf) <
           std::tie(o.img, o.layout, o.fmt, o.w, o.h, o.mip, o.layer, o.stage, o.buf);
  }
};
std::mutex g_defLock;
struct DefState {
  bool valid = false;
  CbDepth c;
  uint32_t stage = 0;
  VkCommandPool pool = VK_NULL_HANDLE;
  std::map<DefCopyKey, VkCommandBuffer> cbs;
  uint32_t dropped = 0, inserted = 0, atPresent = 0;
};
std::unordered_map<DeviceData*, DefState> g_def;
void DefCount(DeviceData* dd, uint32_t stage) {
  ++dd->depthCopies;
  dd->lastDepthFrame = dd->frame;
  dd->lastCopyGroup = stage & 3;
  dd->copiedStages |= 1u << (stage & 3);
}
VkCommandBuffer DefCopyCb(DeviceData* dd, DefState& ds) {
  VkBuffer buf;
  {
    std::lock_guard<std::mutex> l(dd->depthLock);
    buf = dd->depthBuf;
  }
  if (!buf) return VK_NULL_HANDLE;
  const CbDepth& c = ds.c;
  DefCopyKey k{c.img, c.layout, c.fmt, c.ext.width, c.ext.height, c.mip, c.layer, ds.stage & 3, buf};
  auto it = ds.cbs.find(k);
  if (it != ds.cbs.end()) return it->second;
  if (ds.cbs.size() > 256) return VK_NULL_HANDLE;
  if (!ds.pool) {
    VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pi.queueFamilyIndex = dd->gfxFamily;
    if (dd->d.CreateCommandPool(dd->device, &pi, nullptr, &ds.pool) != VK_SUCCESS) return VK_NULL_HANDLE;
  }
  VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  ai.commandPool = ds.pool;
  ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  ai.commandBufferCount = 1;
  VkCommandBuffer cb = VK_NULL_HANDLE;
  if (dd->d.AllocateCommandBuffers(dd->device, &ai, &cb) != VK_SUCCESS) return VK_NULL_HANDLE;
  if (dd->setLoaderData) dd->setLoaderData(dd->device, cb);
  else *(void**)cb = *(void**)dd->device;
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT;
  dd->d.BeginCommandBuffer(cb, &bi);
  RecordDepthCopy(dd, cb, c, ds.stage & 3, false);
  dd->d.EndCommandBuffer(cb);
  ds.cbs[k] = cb;
  return cb;
}
// for each game command buffer of a submission, in order: the copy to put before it (or none)
VkCommandBuffer DefStep(DeviceData* dd, VkCommandBuffer game) {
  CbDepth* st = nullptr;
  {
    std::lock_guard<std::mutex> l(g_cbLock);
    auto it = g_cbDepth.find(game);
    if (it != g_cbDepth.end()) st = &it->second;
  }
  std::lock_guard<std::mutex> l(g_defLock);
  DefState& ds = g_def[dd];
  VkCommandBuffer ins = VK_NULL_HANDLE;
  const bool stDef = st && st->deferred;
  if (ds.valid) {
    ds.valid = false;
    if (stDef && st->pImg == ds.c.img && (st->pStage & 3) == (ds.stage & 3) && st->pMip == ds.c.mip &&
        st->pLayer == ds.c.layer) {
      ++ds.dropped;  // (this one goes on with the same stage and has its own copy pending)
    } else if ((ins = DefCopyCb(dd, ds))) {
      ++ds.inserted;
      DefCount(dd, ds.stage);
    }
  }
  if (stDef) {
    st->deferred = false;
    ds.c = CbDepth();
    ds.c.img = st->pImg;
    ds.c.fmt = st->pFmt;
    ds.c.ext = st->pExt;
    ds.c.layout = st->pLayout;
    ds.c.mip = st->pMip;
    ds.c.layer = st->pLayer;
    ds.stage = st->pStage;
    ds.valid = true;
  }
  return ins;
}
bool DefAny(DeviceData* dd) {
  std::lock_guard<std::mutex> l(g_defLock);
  auto it = g_def.find(dd);
  return it != g_def.end() && it->second.valid;
}
// the present: the copy still waiting (nothing was submitted after its command buffer)
bool DefTake(DeviceData* dd, CbDepth& c, uint32_t& stage) {
  std::lock_guard<std::mutex> l(g_defLock);
  auto it = g_def.find(dd);
  if (it == g_def.end() || !it->second.valid) return false;
  it->second.valid = false;
  c = it->second.c;
  stage = it->second.stage & 3;
  ++it->second.atPresent;
  DefCount(dd, stage);
  return true;
}

// copies the pending scene depth of this command buffer (in its current layout)
void FlushDepthCopy(DeviceData* dd, VkCommandBuffer cb, CbDepth& st) {
  if (!st.pending) return;
  st.pending = false;
  if (dd->traceFrames.load() > 0) Log(1, "  depth copy (stage %u, cb %p)", st.pStage, (void*)cb);
  CbDepth c;
  c.img = st.pImg;
  c.fmt = st.pFmt;
  c.ext = st.pExt;
  c.layout = st.pLayout;
  c.mip = st.pMip;
  c.layer = st.pLayer;
  RecordDepthCopy(dd, cb, c, st.pStage);
}
// the game changes the layout of the pending depth image: follow it (or drop it if discarded)
void NoteDepthBarrier(CbDepth& st, VkImage img, VkImageLayout oldL, VkImageLayout newL) {
  if (!st.pending || img != st.pImg) return;
  if (oldL == VK_IMAGE_LAYOUT_UNDEFINED) st.pending = false;  // contents discarded
  else st.pLayout = newL;
}

// params.flags (projection samples): 1 + stage inside the scene's passes, 0 elsewhere (shadow maps,
// reflections... have other cameras). Recorded in the game's command buffer, outside render passes.
// Only the patched vertex (geometry, tessellation) shaders read params.flags: the barriers wait for
// those stages, not for all the earlier work. With ALL_COMMANDS each change drained the GPU (pixel
// shading of every pass before it): in hybrid EDF 5 changes it 200-370 times a frame (scene passes,
// shadow maps), and its frame rate fell to ~35.
void SetCalibFlag(DeviceData* dd, VkCommandBuffer cb, float v) {
  ++g_pfCalib;
  const VkPipelineStageFlags readers = dd->flagReaders;
  VkMemoryBarrier pre{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  pre.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
  pre.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  dd->d.CmdPipelineBarrier(cb, readers | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &pre,
                           0, nullptr, 0, nullptr);
  dd->d.CmdUpdateBuffer(cb, dd->paramBuf, 12, 4, &v);
  VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
  dd->d.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, readers, 0, 1, &mb, 0, nullptr, 0, nullptr);
}

// params.flags = -2: the passes drawing the HUD over the copied scene (HUD separation) render without
// stereo shift (the patched vertex shaders read it), so the HUD has no disparity in the real eyes
// either: the rebuilt eye shows it where the real one does. (outside render passes)
constexpr int kFlagNoShift = -2;
void ShadowFlagOff(DeviceData* dd, VkCommandBuffer cb, CbDepth& st);
void SetHudFlag(DeviceData* dd, VkCommandBuffer cb, CbDepth& st, bool on) {
  if (!dd->paramBuf || !dd->canCalib) return;
  // (replay with replay_fallback = hybrid and hud_separation: the HUD on the screen plane as well, as hybrid
  // puts it; otherwise each switch between them moved the HUD and it looked double)
  if (!dd->depthMode && !(dd->replayHybrid && Cfg().hudSeparation)) return;
  const int want = on ? kFlagNoShift : 0;
  st.shadowFlag = false;  // (the HUD's NoShift from here on, or the flag back to 0)
  if (st.flag == want || (!on && st.flag != kFlagNoShift)) return;
  SetCalibFlag(dd, cb, float(want));
  st.flag = want;
}

void EndRenderingCommon(TlsCb& t, VkCommandBuffer cb) {
  CbDepth& st = *t.st;
  if (st.probe && !st.suspending) {
    st.probe = false;
    if (st.draws >= 8 || st.secondary) t.dd->replaySceneFrame = t.dd->frame;
    return;
  }
  if (!st.active || st.suspending) return;
  st.active = false;
  DeviceData* dd = t.dd;
  const uint64_t cls = DepthClass(st);
  {
    std::lock_guard<std::mutex> l(dd->depthLock);
    dd->classDraws[cls] += st.draws + (st.secondary ? 8 : 0);
  }
  const uint64_t main = dd->mainClass.load();
  // a pass with the depth in a read-only layout cannot have changed it: no new copy needed
  const bool readOnly = st.layout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL ||
                        st.layout == VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL ||
                        st.layout == VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL ||
                        st.layout == VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL;
  if ((main == 0 || main == cls) && (st.draws >= 8 || st.secondary) && !readOnly) {
    if (st.pending && st.pImg != st.img) FlushDepthCopy(dd, cb, st);  // another image: keep that one too
    st.pending = true;
    st.pImg = st.img;
    st.pFmt = st.fmt;
    st.pExt = st.ext;
    st.pLayout = st.layout;
    st.pMip = st.mip;
    st.pLayer = st.layer;
    st.pStage = st.stage;
  }
}
// called by the presenter side every few frames: the class with the most draws is the scene
void UpdateMainDepthClass(DeviceData* dd) {
  std::lock_guard<std::mutex> l(dd->depthLock);
  uint64_t best = 0, bestDraws = 0;
  for (auto& kv : dd->classDraws)
    if (kv.second > bestDraws) { best = kv.first; bestDraws = kv.second; }
  if (best && best != dd->mainClass.load()) {
    if (dd->mainClass.load())
      Log(1, "depth mode: scene depth is now %llux%llu", (unsigned long long)(best >> 40),
          (unsigned long long)((best >> 20) & 0xFFFFF));
    dd->mainClass = best;
  }
  dd->classDraws.clear();
}


// ------------------------------------------------------------------------------------
// HUD separation (depth / hybrid). DXVK / VKD3D games draw into their own back buffer: first the
// finished scene (one full-screen draw or a copy), then the HUD on top; at present that back buffer
// is copied into the image the layer presents. The layer learns which image that is, copies it
// right after the scene arrived (splitting the game's pass after its first draw if needed), and
// the eyes are rebuilt from that copy, with what was drawn after it (HUD, crosshair, markers,
// menus) put back on the screen plane.
// ------------------------------------------------------------------------------------
inline bool IsRGBA8(VkFormat f) {
  return f == VK_FORMAT_R8G8B8A8_UNORM || f == VK_FORMAT_R8G8B8A8_SRGB || f == VK_FORMAT_A8B8G8R8_UNORM_PACK32 ||
         f == VK_FORMAT_A8B8G8R8_SRGB_PACK32;
}
inline bool IsBGRA8(VkFormat f) { return f == VK_FORMAT_B8G8R8A8_UNORM || f == VK_FORMAT_B8G8R8A8_SRGB; }
inline bool Is10Bit(VkFormat f) {
  return f == VK_FORMAT_A2B10G10R10_UNORM_PACK32 || f == VK_FORMAT_A2R10G10B10_UNORM_PACK32;
}
// red in the lowest bits of the 32-bit pixel
inline bool LowIsRed(VkFormat f) { return IsRGBA8(f) || f == VK_FORMAT_A2B10G10R10_UNORM_PACK32; }
// a format a back buffer can have (what is shown); HDR scene targets (16-bit float, B10G11R11) are not
inline bool IsDisplayFormat(VkFormat f) {
  return IsRGBA8(f) || IsBGRA8(f) || f == VK_FORMAT_A2B10G10R10_UNORM_PACK32 || f == VK_FORMAT_A2R10G10B10_UNORM_PACK32;
}

bool CreateImageMem(DeviceData* dd, VkImageCreateInfo ici, VkImage* img, VkDeviceMemory* mem);
// one of the game's back buffers (caller holds depthLock)
inline bool IsBackbufferLocked(DeviceData* dd, VkImage img) {
  return img && std::find(dd->bbSet.begin(), dd->bbSet.end(), img) != dd->bbSet.end();
}
// an image whose content went into the presented image (caller holds depthLock)
void VoteBackbufferLocked(DeviceData* dd, VkImage cand) {
  if (!cand || dd->presentedImgs.count(cand)) return;
  auto cf = dd->colorImgs.find(cand);
  if (cf == dd->colorImgs.end() || !IsDisplayFormat(cf->second.fmt)) return;
  // (3 of the last 6 presents: one back buffer, or two or three used in turn)
  dd->bbHist.push_back(cand);
  while (dd->bbHist.size() > 6) dd->bbHist.pop_front();
  if (std::count(dd->bbHist.begin(), dd->bbHist.end(), cand) < 3 || IsBackbufferLocked(dd, cand)) return;
  const DeviceData::ColorImg& ci = cf->second;
  if (dd->bbImg) {
    auto cur = dd->colorImgs.find(dd->bbImg);
    if (cur != dd->colorImgs.end() && cur->second.fmt == ci.fmt && cur->second.samples == ci.samples &&
        cur->second.ext.width == ci.ext.width && cur->second.ext.height == ci.ext.height) {
      // another back buffer of the same kind (the game alternates them): the same setup serves
      dd->bbSet.push_back(cand);
      if (dd->bbSet.size() > 4) dd->bbSet.erase(dd->bbSet.begin());
      if (dd->bbSet.size() == 2) Log(1, "HUD separation: the game draws into several back buffers in turn");
      return;
    }
  }
  dd->bbImg = cand;
  dd->bbSet.assign(1, cand);
  // (8-bit copies, or 10-bit ones turned into 8 bits by the shader, against an 8-bit presented image)
  bool fmtOk = (IsDisplayFormat(ci.fmt) && (IsRGBA8(dd->scFormat) || IsBGRA8(dd->scFormat))) ||
               (ci.fmt == dd->scFormat && IsDisplayFormat(ci.fmt));
  bool extOk = ci.ext.width == dd->gameExt.width && ci.ext.height == dd->gameExt.height;
  dd->bbSamples = ci.samples;
  if (fmtOk && extOk && ci.samples > 1 &&
      (!dd->bbResolve || dd->bbResolveFmt != ci.fmt || dd->bbResolveExt.width != ci.ext.width ||
       dd->bbResolveExt.height != ci.ext.height)) {
    if (dd->bbResolve) dd->retiredImgs.push_back({dd->bbResolve, dd->bbResolveMem});
    dd->bbResolve = VK_NULL_HANDLE;
    dd->bbResolveMem = VK_NULL_HANDLE;
    VkImageCreateInfo ic{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ic.imageType = VK_IMAGE_TYPE_2D;
    ic.format = ci.fmt;
    ic.extent = {ci.ext.width, ci.ext.height, 1};
    ic.mipLevels = 1;
    ic.arrayLayers = 1;
    ic.samples = VK_SAMPLE_COUNT_1_BIT;
    ic.tiling = VK_IMAGE_TILING_OPTIMAL;
    ic.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    VkImage im = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    if (CreateImageMem(dd, ic, &im, &mem)) {
      dd->bbResolve = im, dd->bbResolveMem = mem, dd->bbResolveFmt = ci.fmt, dd->bbResolveExt = ci.ext;
    } else {
      if (im) dd->retiredImgs.push_back({im, mem});
    }
  }
  bool resolveOk = ci.samples == 1 || dd->bbResolve;
  dd->bbUsable = fmtOk && extOk && resolveOk && dd->snapBuf;
  dd->bb10 = Is10Bit(ci.fmt) && !Is10Bit(dd->scFormat);
  dd->bbSwapRB = fmtOk && LowIsRed(ci.fmt) != LowIsRed(dd->scFormat);
  Log(1, "HUD separation: the game's back buffer is a %ux%u image (format %d, %u samples)%s", ci.ext.width,
      ci.ext.height, int(ci.fmt), ci.samples,
      !dd->bbUsable ? (!fmtOk ? ": format not supported" : !extOk ? ": another size than the game image, not used"
                                                             : ": could not make its resolve image, not used")
      : !Cfg().hudSeparation ? " (hud_separation = 0: not used)" : "");
}

// copies the back buffer (= the scene without HUD) into snapBuf, outside any render pass
void RecordSnapshot(DeviceData* dd, VkCommandBuffer cb, VkImage img, VkImageLayout layout) {
  ++g_pfSnap;
  VkBuffer dst;
  VkExtent2D ext;
  VkImage rimg;
  uint32_t samples;
  VkDeviceSize slotBytes;
  {
    std::lock_guard<std::mutex> l(dd->depthLock);
    dst = dd->snapBuf;
    ext = dd->gameExt;
    rimg = dd->bbResolve;
    samples = dd->bbSamples;
    slotBytes = dd->snapSlotBytes;
  }
  if (!dst || !slotBytes || layout == VK_IMAGE_LAYOUT_UNDEFINED || (samples > 1 && !rimg) ||
      dd->snapDone.exchange(true))
    return;
  const uint32_t slot = dd->snapNext.fetch_add(1) % kSnapSlots;
  ++dd->snapTaken;
  dd->lastSnapNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                       std::chrono::steady_clock::now().time_since_epoch()).count();
  dd->slotFrame[slot] = dd->frame + 1;  // (+1: 0 = never written)
  const VkDeviceSize dstOff = slot * slotBytes;
  if (dd->traceFrames.load() > 0)
    Log(1, "  -> scene copy %u for the HUD separation, after back buffer draw %u%s", slot, dd->bbDraws.load(),
        samples > 1 ? " (resolved)" : "");
  if (samples > 1) {  // multisampled: resolve into the layer's image, then copy that one
    VkImageMemoryBarrier bs[2] = {{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER}, {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER}};
    const VkImageLayout sl = layout == VK_IMAGE_LAYOUT_GENERAL ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    for (auto& b : bs) {
      b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    }
    bs[0].image = img;
    bs[0].oldLayout = layout;
    bs[0].newLayout = sl;
    bs[0].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    bs[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    bs[1].image = rimg;
    bs[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    bs[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    bs[1].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    bs[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    dd->d.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 2, bs);
    VkImageResolve rr{};
    rr.srcSubresource = rr.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    rr.extent = {ext.width, ext.height, 1};
    dd->d.CmdResolveImage(cb, img, sl, rimg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rr);
    bs[0].oldLayout = sl;
    bs[0].newLayout = layout;
    bs[0].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    bs[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                          VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    bs[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    bs[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    bs[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    bs[1].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};  // earlier readers of snapBuf (the eyes' compute)
    mb.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    dd->d.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0,
                             nullptr, 2, bs);
    VkBufferImageCopy r{};
    r.bufferOffset = dstOff;
    r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.imageExtent = {ext.width, ext.height, 1};
    dd->d.CmdCopyImageToBuffer(cb, rimg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, 1, &r);
    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    dd->d.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0,
                             nullptr, 0, nullptr);
    return;
  }
  const VkImageLayout cl = layout == VK_IMAGE_LAYOUT_GENERAL ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
  VkImageMemoryBarrier ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  ib.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
  ib.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
  ib.oldLayout = layout;
  ib.newLayout = cl;
  ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  ib.image = img;
  ib.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};  // earlier readers of snapBuf (the eyes' compute)
  mb.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
  mb.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  dd->d.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT |
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, nullptr, 1, &ib);
  VkBufferImageCopy r{};
  r.bufferOffset = dstOff;
  r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  r.imageExtent = {ext.width, ext.height, 1};
  dd->d.CmdCopyImageToBuffer(cb, img, cl, dst, 1, &r);
  ib.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
  ib.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                     VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
  ib.oldLayout = cl;
  ib.newLayout = layout;
  mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
  dd->d.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0,
                           nullptr, 1, &ib);
}
// the copy is taken once 'split' draws went into the back buffer this frame
uint32_t SplitDraw(DeviceData* dd) { return Cfg().hudSplit > 0 ? uint32_t(Cfg().hudSplit) : dd->autoSplit; }
inline bool SnapDue(DeviceData* dd) { return !dd->snapDone.load() && dd->bbDraws.load() >= SplitDraw(dd); }

// before the game's pass begins: does it draw into the presented image (then the last game-sized
// target is the back buffer candidate) or into the back buffer?
void NoteColorPass(TlsCb& t, VkCommandBuffer cb, const VkRenderingInfo* ri, bool khr) {
  CbDepth& st = *t.st;
  DeviceData* dd = t.dd;
  if (ri->flags & VK_RENDERING_RESUMING_BIT) return;  // a resumed pass keeps its state
  st.bbPass = false;
  // (replay_fallback = hybrid: also in replay, so the copy of the scene before the HUD is there from the
  // first frame in hybrid; without it that frame's HUD came out double)
  const bool hudOn = dd->depthMode || (dd->replayHybrid && Cfg().hudSeparation);
  if (!hudOn || !ri->colorAttachmentCount || !ri->pColorAttachments || !ri->pColorAttachments[0].imageView)
    return;
  const VkRenderingAttachmentInfo& ca = ri->pColorAttachments[0];
  VkImage img;
  bool isBB;
  {
    std::lock_guard<std::mutex> l(dd->depthLock);
    // a multisampled target is resolved into a normal image at the end of the pass: that one is the output
    VkImageView outView = (ca.resolveMode != VK_RESOLVE_MODE_NONE && ca.resolveImageView) ? ca.resolveImageView
                                                                                       : ca.imageView;
    auto v = dd->colorViews.find(outView);
    if (v == dd->colorViews.end()) return;
    img = v->second;
    if (dd->presentedImgs.count(img)) {
      VoteBackbufferLocked(dd, dd->lastColorImg);
      // the game's frame is finished (when there is no scene depth to tell: menus, 2D games)
      if (dd->depthFrameAt.load() == UINT64_MAX || dd->frame > dd->depthFrameAt.load() + 10) {
        dd->snapDone = false;
        dd->bbFilled = false;
        dd->bbDraws = 0;
      }
      return;
    }
    // (only targets in a display format: the game may already be drawing the next frame's HDR scene
    // when the present copy is recorded on another thread)
    auto c = dd->colorImgs.find(img);
    if (c != dd->colorImgs.end() && c->second.ext.width == dd->gameExt.width &&
        c->second.ext.height == dd->gameExt.height && IsDisplayFormat(c->second.fmt))
      dd->lastColorImg = img;
    isBB = IsBackbufferLocked(dd, img) && dd->bbUsable && !dd->snapBad && Cfg().hudSeparation;
  }
  if (!isBB) return;
  st.bbPass = true;
  st.bbKhr = khr;
  st.bbImg = img;
  st.bbLayout = ca.imageLayout;
  st.bbCanSplit = !(ri->flags & VK_RENDERING_SUSPENDING_BIT);
  st.bbSecondary = (ri->flags & VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT) != 0;
  // the same pass, continued (for the split after the scene's draw)
  st.bbInfo = *ri;
  st.bbInfo.pNext = nullptr;
  st.bbColors.assign(ri->pColorAttachments, ri->pColorAttachments + ri->colorAttachmentCount);
  for (auto& a : st.bbColors) a.pNext = nullptr, a.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
  st.bbInfo.pColorAttachments = st.bbColors.data();
  if (ri->pDepthAttachment) {
    st.bbDepth = *ri->pDepthAttachment;
    st.bbDepth.pNext = nullptr;
    st.bbDepth.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    st.bbInfo.pDepthAttachment = &st.bbDepth;
  }
  if (ri->pStencilAttachment) {
    st.bbStencil = *ri->pStencilAttachment;
    st.bbStencil.pNext = nullptr;
    st.bbStencil.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    st.bbInfo.pStencilAttachment = &st.bbStencil;
  }
  // enough of the frame is already in the back buffer (earlier passes, or the scene came in by a copy:
  // CopyResource, a blit) and this pass adds to it: copy now
  if (SnapDue(dd) && ca.loadOp == VK_ATTACHMENT_LOAD_OP_LOAD) RecordSnapshot(dd, cb, img, ca.imageLayout);
  // hud_flat = 1: everything drawn into the back buffer is on the screen plane, from its first draw.
  // Games that record a frame's command lists on several threads (D3D12 on VKD3D-Proton: Forza
  // Horizon 4) record its back buffer passes in any order, also mixed with the next frame's: whether a
  // pass came "after the copy of the scene" changed from frame to frame, and HUD drawn with a 3D
  // projection (the minimap) jumped between its shifted and unshifted place a few times a second. The
  // scene itself reaches the back buffer as a flat full-screen picture, which the shift does not move.
  if (dd->snapDone.load() || Cfg().hudFlat) SetHudFlag(dd, cb, st, true);  // this pass draws HUD only
}

// before a draw: the back buffer pass already has its first draw (the finished scene): copy it now,
// before the HUD, by ending the pass and continuing it
void BeforeDraw(TlsCb& t, VkCommandBuffer cb) {
  CbDepth& st = *t.st;
  if (!st.bbPass || st.bbSecondary) return;
  DeviceData* dd = t.dd;
  if (!st.bbCanSplit || !SnapDue(dd)) {
    ++dd->bbDraws;
    return;
  }
  (st.bbKhr && dd->d.CmdEndRenderingKHR ? dd->d.CmdEndRenderingKHR : dd->d.CmdEndRendering)(cb);
  RecordSnapshot(dd, cb, st.bbImg, st.bbLayout);
  SetHudFlag(dd, cb, st, true);
  (st.bbKhr && dd->d.CmdBeginRenderingKHR ? dd->d.CmdBeginRenderingKHR : dd->d.CmdBeginRendering)(cb, &st.bbInfo);
  ++dd->bbDraws;
}
void AfterColorPass(TlsCb& t, VkCommandBuffer cb) {
  CbDepth& st = *t.st;
  if (!st.bbPass) return;
  st.bbPass = false;
  SetHudFlag(t.dd, cb, st, false);  // (after the pass: the next passes are the game's again)
  if (st.bbCanSplit && SnapDue(t.dd)) RecordSnapshot(t.dd, cb, st.bbImg, st.bbLayout);
}
// the pass's draws are in secondary command buffers (D3D11 games on DXVK may record them on worker
// threads): the first one with draws is the scene; the pass is split after it, as after a first draw
VKAPI_ATTR void VKAPI_CALL hook_CmdExecuteCommands(VkCommandBuffer cb, uint32_t n, const VkCommandBuffer* cbs) {
  g_dgSecondary += n;
  TlsCb& t = CbState(cb);
  DeviceData* dd = t.dd;
  CbDepth* st = t.st;
  std::vector<uint32_t> draws(n, 0);
  {
    std::lock_guard<std::mutex> l(g_cbLock);
    for (uint32_t i = 0; i < n; ++i) {
      auto it = g_cbDepth.find(cbs[i]);
      if (it != g_cbDepth.end()) draws[i] = it->second.draws;
    }
  }
  if (dd->traceFrames.load() > 0) {
    std::string line = "    execute " + std::to_string(n) + " secondary command buffer(s), draws:";
    for (uint32_t i = 0; i < n; ++i) line += " " + std::to_string(draws[i]);
    Log(1, "%s", line.c_str());
  }
  // the copy is taken between two of them, once 'split' draws went in (it cannot be inside one)
  uint32_t start = 0;
  for (uint32_t i = 0; i < n; ++i) {
    st->draws += draws[i];
    if (!st->bbPass || !st->bbSecondary) continue;
    if (st->bbCanSplit && draws[i] && SnapDue(dd)) {
      if (i > start) dd->d.CmdExecuteCommands(cb, i - start, cbs + start);
      start = i;
      (st->bbKhr && dd->d.CmdEndRenderingKHR ? dd->d.CmdEndRenderingKHR : dd->d.CmdEndRendering)(cb);
      RecordSnapshot(dd, cb, st->bbImg, st->bbLayout);
      SetHudFlag(dd, cb, *st, true);
      (st->bbKhr && dd->d.CmdBeginRenderingKHR ? dd->d.CmdBeginRenderingKHR : dd->d.CmdBeginRendering)(cb, &st->bbInfo);
    }
    dd->bbDraws += draws[i];
  }
  if (start < n) dd->d.CmdExecuteCommands(cb, n - start, cbs + start);
}
void NoteTransfer(DeviceData* dd, VkImage src, VkImage dst) {
  if (!dd->depthMode) return;
  std::lock_guard<std::mutex> l(dd->depthLock);
  if (dd->traceFrames.load() > 0)
    Log(1, "  transfer %p -> %p%s", (void*)src, (void*)dst, dd->presentedImgs.count(dst) ? " (PRESENTED)" : "");
  if (dd->presentedImgs.count(dst)) {
    VoteBackbufferLocked(dd, src);
    if (dd->depthFrameAt.load() == UINT64_MAX || dd->frame > dd->depthFrameAt.load() + 10) {
      dd->snapDone = false;
      dd->bbFilled = false;
      dd->bbDraws = 0;
    }
  }
  if (IsBackbufferLocked(dd, dst)) {  // a copy into the back buffer counts as a draw
    dd->bbFilled = true;
    ++dd->bbDraws;
  }
}
// trace_readback: one log line per kind of copy out of an image (what the game may read back)
void TraceCopy(DeviceData* dd, const char* what, VkImage src, VkImage dst, VkExtent3D region, VkOffset3D off) {
  if (!Cfg().traceReadback) return;
  std::lock_guard<std::mutex> l(dd->trLock);
  auto s = dd->trImgs.find(src);
  VkFormat sf = s != dd->trImgs.end() ? s->second.first : VK_FORMAT_UNDEFINED;
  VkExtent3D se = s != dd->trImgs.end() ? s->second.second : VkExtent3D{0, 0, 0};
  char key[160];
  snprintf(key, sizeof key, "%s fmt %d %ux%u region %ux%u", what, int(sf), se.width, se.height, region.width,
           region.height);
  uint64_t n = ++dd->trSeen[key];
  if ((n == 1 || n == 100 || n == 1000) && dd->trSeen.size() < 200) {
    auto d = dd->trImgs.find(dst);
    Log(1, "readback trace: %s at (%d,%d) frame %llu, seen %llu times%s", key, off.x, off.y,
        (unsigned long long)dd->frame, (unsigned long long)n,
        d != dd->trImgs.end() ? " (to an image)" : "");
  }
}
VKAPI_ATTR void VKAPI_CALL hook_CmdCopyImageToBuffer(VkCommandBuffer cb, VkImage src, VkImageLayout sl, VkBuffer dst,
                                                     uint32_t n, const VkBufferImageCopy* r) {
  TlsCb& t = CbState(cb);
  for (uint32_t i = 0; i < n; ++i) TraceCopy(t.dd, "image->buffer", src, VK_NULL_HANDLE, r[i].imageExtent, r[i].imageOffset);
  t.dd->d.CmdCopyImageToBuffer(cb, src, sl, dst, n, r);
}
VKAPI_ATTR void VKAPI_CALL hook_CmdCopyImageToBuffer2(VkCommandBuffer cb, const VkCopyImageToBufferInfo2* i) {
  TlsCb& t = CbState(cb);
  for (uint32_t k = 0; k < i->regionCount; ++k)
    TraceCopy(t.dd, "image->buffer", i->srcImage, VK_NULL_HANDLE, i->pRegions[k].imageExtent, i->pRegions[k].imageOffset);
  (t.dd->d.CmdCopyImageToBuffer2 ? t.dd->d.CmdCopyImageToBuffer2 : t.dd->d.CmdCopyImageToBuffer2KHR)(cb, i);
}
VKAPI_ATTR void VKAPI_CALL hook_CmdCopyImageToBuffer2KHR(VkCommandBuffer cb, const VkCopyImageToBufferInfo2* i) {
  TlsCb& t = CbState(cb);
  for (uint32_t k = 0; k < i->regionCount; ++k)
    TraceCopy(t.dd, "image->buffer", i->srcImage, VK_NULL_HANDLE, i->pRegions[k].imageExtent, i->pRegions[k].imageOffset);
  (t.dd->d.CmdCopyImageToBuffer2KHR ? t.dd->d.CmdCopyImageToBuffer2KHR : t.dd->d.CmdCopyImageToBuffer2)(cb, i);
}
VKAPI_ATTR void VKAPI_CALL hook_CmdCopyImage(VkCommandBuffer cb, VkImage src, VkImageLayout sl, VkImage dst,
                                             VkImageLayout dl, uint32_t n, const VkImageCopy* r) {
  TlsCb& t = CbState(cb);
  for (uint32_t i = 0; i < n; ++i) TraceCopy(t.dd, "image->image", src, dst, r[i].extent, r[i].srcOffset);
  NoteTransfer(t.dd, src, dst);
  t.dd->d.CmdCopyImage(cb, src, sl, dst, dl, n, r);
}
VKAPI_ATTR void VKAPI_CALL hook_CmdBlitImage(VkCommandBuffer cb, VkImage src, VkImageLayout sl, VkImage dst,
                                             VkImageLayout dl, uint32_t n, const VkImageBlit* r, VkFilter f) {
  TlsCb& t = CbState(cb);
  NoteTransfer(t.dd, src, dst);
  t.dd->d.CmdBlitImage(cb, src, sl, dst, dl, n, r, f);
}
VKAPI_ATTR void VKAPI_CALL hook_CmdResolveImage(VkCommandBuffer cb, VkImage src, VkImageLayout sl, VkImage dst,
                                                VkImageLayout dl, uint32_t n, const VkImageResolve* r) {
  TlsCb& t = CbState(cb);
  if (t.dd->traceFrames.load() > 0) Log(1, "  resolve %p -> %p", (void*)src, (void*)dst);
  NoteTransfer(t.dd, src, dst);
  t.dd->d.CmdResolveImage(cb, src, sl, dst, dl, n, r);
}
VKAPI_ATTR void VKAPI_CALL hook_CmdResolveImage2(VkCommandBuffer cb, const VkResolveImageInfo2* i) {
  TlsCb& t = CbState(cb);
  if (t.dd->traceFrames.load() > 0) Log(1, "  resolve %p -> %p", (void*)i->srcImage, (void*)i->dstImage);
  NoteTransfer(t.dd, i->srcImage, i->dstImage);
  (t.dd->d.CmdResolveImage2 ? t.dd->d.CmdResolveImage2 : t.dd->d.CmdResolveImage2KHR)(cb, i);
}
VKAPI_ATTR void VKAPI_CALL hook_CmdResolveImage2KHR(VkCommandBuffer cb, const VkResolveImageInfo2* i) {
  TlsCb& t = CbState(cb);
  if (t.dd->traceFrames.load() > 0) Log(1, "  resolve %p -> %p", (void*)i->srcImage, (void*)i->dstImage);
  NoteTransfer(t.dd, i->srcImage, i->dstImage);
  (t.dd->d.CmdResolveImage2KHR ? t.dd->d.CmdResolveImage2KHR : t.dd->d.CmdResolveImage2)(cb, i);
}
VKAPI_ATTR void VKAPI_CALL hook_CmdCopyImage2(VkCommandBuffer cb, const VkCopyImageInfo2* i) {
  TlsCb& t = CbState(cb);
  NoteTransfer(t.dd, i->srcImage, i->dstImage);
  (t.dd->d.CmdCopyImage2 ? t.dd->d.CmdCopyImage2 : t.dd->d.CmdCopyImage2KHR)(cb, i);
}
VKAPI_ATTR void VKAPI_CALL hook_CmdCopyImage2KHR(VkCommandBuffer cb, const VkCopyImageInfo2* i) {
  TlsCb& t = CbState(cb);
  NoteTransfer(t.dd, i->srcImage, i->dstImage);
  (t.dd->d.CmdCopyImage2KHR ? t.dd->d.CmdCopyImage2KHR : t.dd->d.CmdCopyImage2)(cb, i);
}
VKAPI_ATTR void VKAPI_CALL hook_CmdBlitImage2(VkCommandBuffer cb, const VkBlitImageInfo2* i) {
  TlsCb& t = CbState(cb);
  NoteTransfer(t.dd, i->srcImage, i->dstImage);
  (t.dd->d.CmdBlitImage2 ? t.dd->d.CmdBlitImage2 : t.dd->d.CmdBlitImage2KHR)(cb, i);
}
VKAPI_ATTR void VKAPI_CALL hook_CmdBlitImage2KHR(VkCommandBuffer cb, const VkBlitImageInfo2* i) {
  TlsCb& t = CbState(cb);
  NoteTransfer(t.dd, i->srcImage, i->dstImage);
  (t.dd->d.CmdBlitImage2KHR ? t.dd->d.CmdBlitImage2KHR : t.dd->d.CmdBlitImage2)(cb, i);
}


// diagnostics (Ctrl+Shift+F11 in depth / hybrid): the passes of one frame in the log
std::string DescribeImage(DeviceData* dd, VkImageView view, bool depth) {
  char buf[160];
  std::lock_guard<std::mutex> l(dd->depthLock);
  if (depth) {
    auto v = dd->depthViews.find(view);
    if (v == dd->depthViews.end()) return "depth ?";
    auto im = dd->depthImgs.find(v->second.img);
    if (im == dd->depthImgs.end()) return "depth ?";
    snprintf(buf, sizeof(buf), "depth %ux%u fmt %d img %p", im->second.ext.width, im->second.ext.height,
             int(im->second.fmt), (void*)v->second.img);
    return buf;
  }
  auto v = dd->colorViews.find(view);
  if (v == dd->colorViews.end()) {
    snprintf(buf, sizeof(buf), "colour ? (view %p)", (void*)view);
    return buf;
  }
  if (dd->presentedImgs.count(v->second)) return "PRESENTED";
  auto im = dd->colorImgs.find(v->second);
  if (im == dd->colorImgs.end()) return "colour ?";
  snprintf(buf, sizeof(buf), "colour %ux%u fmt %d x%u img %p%s", im->second.ext.width, im->second.ext.height,
           int(im->second.fmt), im->second.samples, (void*)v->second, IsBackbufferLocked(dd, v->second) ? " (back buffer)" : "");
  return buf;
}
void TracePass(TlsCb& t, VkCommandBuffer cb, const VkRenderingInfo* ri) {
  DeviceData* dd = t.dd;
  if (dd->traceFrames.load() <= 0) return;
  std::string line = "  pass";
  char buf[64];
  snprintf(buf, sizeof(buf), " cb %p flags %u:", (void*)cb, ri->flags);
  line += buf;
  for (uint32_t i = 0; i < ri->colorAttachmentCount; ++i)
    if (ri->pColorAttachments[i].imageView)
      line += " [" + DescribeImage(dd, ri->pColorAttachments[i].imageView, false) + " load " +
              std::to_string(int(ri->pColorAttachments[i].loadOp)) +
              (ri->pColorAttachments[i].resolveMode && ri->pColorAttachments[i].resolveImageView
                   ? " -> resolved into " + DescribeImage(dd, ri->pColorAttachments[i].resolveImageView, false)
                   : std::string()) + "]";
  if (ri->pDepthAttachment && ri->pDepthAttachment->imageView)
    line += " [" + DescribeImage(dd, ri->pDepthAttachment->imageView, true) + " load " +
            std::to_string(int(ri->pDepthAttachment->loadOp)) + " layout " +
            std::to_string(int(ri->pDepthAttachment->imageLayout)) + "]";
  if (t.st->active) line += " SCENE-DEPTH stage " + std::to_string(t.st->stage);
  Log(1, "%s", line.c_str());
}
std::string PipeDesc(DeviceData* dd, VkPipeline p) {
  std::lock_guard<std::mutex> l(dd->pipeDescLock);
  auto it = dd->pipeDesc.find(p);
  return it == dd->pipeDesc.end() ? std::string("(pipeline not dumped)") : it->second;
}
void TraceEnd(TlsCb& t) {
  if (t.dd->traceFrames.load() <= 0) return;
  Log(1, "    end: %u draws, shift flag %d", t.st->draws, t.st->flag);
  for (auto& d : t.st->traceDraws) Log(1, "      %ux %s", d.second, PipeDesc(t.dd, d.first).c_str());
  t.st->traceDraws.clear();
}
// pass trace with dump_shaders: which pipelines each pass draws with
inline void TraceDraw(TlsCb& t) {
  if (t.dd->traceFrames.load() <= 0) return;
  auto& v = t.st->traceDraws;
  if (!v.empty() && v.back().first == t.st->tracePipe) ++v.back().second;
  else v.push_back({t.st->tracePipe, 1u});
}
VKAPI_ATTR void VKAPI_CALL hook_CmdBindPipeline(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline p) {
  TlsCb& t = CbState(cb);
  if (bp == VK_PIPELINE_BIND_POINT_GRAPHICS) t.st->tracePipe = p;
  else if (bp == VK_PIPELINE_BIND_POINT_COMPUTE) t.st->traceCompute = p;
  t.dd->d.CmdBindPipeline(cb, bp, p);
}
VKAPI_ATTR void VKAPI_CALL hook_CmdDispatch(VkCommandBuffer cb, uint32_t x, uint32_t y, uint32_t z) {
  ++g_dgDispatchN;
  TlsCb& t = CbState(cb);
  if (t.dd->traceFrames.load() > 0)
    Log(1, "  dispatch %ux%ux%u %s", x, y, z, PipeDesc(t.dd, t.st->traceCompute).c_str());
  t.dd->d.CmdDispatch(cb, x, y, z);
}
// before the game's pass begins: projection samples on (tagged with the stage) for the scene's passes,
// off for the other passes with a depth buffer (shadow maps, reflections: other cameras). Written only
// when the value changes in this command buffer: every write costs a full pipeline barrier.
// a depth-only pass whose image is far from the game image's shape: a shadow map
bool ShadowMapPass(DeviceData* dd, const VkRenderingInfo* ri) {
  for (uint32_t i = 0; i < ri->colorAttachmentCount; ++i)
    if (ri->pColorAttachments && ri->pColorAttachments[i].imageView) return false;
  std::lock_guard<std::mutex> l(dd->depthLock);
  auto v = dd->depthViews.find(ri->pDepthAttachment->imageView);
  if (v == dd->depthViews.end()) return false;
  auto im = dd->depthImgs.find(v->second.img);
  if (im == dd->depthImgs.end()) return false;
  const float w = float(std::max(1u, im->second.ext.width >> v->second.mip));
  const float h = float(std::max(1u, im->second.ext.height >> v->second.mip));
  const float want = dd->depthAspect.load();
  return want > 0 && std::fabs(w / h / want - 1.0f) > 0.30f;
}

// unshift_offscreen: is a target of w x h the game's image or a power-of-two fraction of it (the
// scene at lower resolution: bloom, particles, half-resolution passes, padded to 16 pixels)? Anything
// else is another camera's texture (a map, a mirror, a menu's 3D view). (caller holds depthLock)
bool GameFractionLocked(DeviceData* dd, uint32_t w, uint32_t h) {
  const uint32_t gw = dd->gameExt.width, gh = dd->gameExt.height;
  if (!gw || !gh) return true;
  for (uint32_t n = 0; n < 7; ++n) {
    const int fw = int(gw >> n), fh = int(gh >> n);
    if (fw < 16 || fh < 16) break;
    if (std::abs(int(w) - fw) <= 16 && std::abs(int(h) - fh) <= 16) return true;
  }
  return false;
}
std::set<uint64_t> g_offLogged;
void LogOffscreenLocked(uint32_t w, uint32_t h, bool depth, bool off) {
  const uint64_t key = (uint64_t(w) << 33) | (uint64_t(h) << 1) | (depth ? 1u : 0u);
  if (!g_offLogged.insert(key).second || g_offLogged.size() > 64) return;
  Log(1, "unshift_offscreen: pass into a %ux%u %s target: %s", w, h, depth ? "colour + depth" : "colour",
      off ? "another camera's texture, no stereo shift" : "the scene (or part of it), shifted");
}
// unshift_offscreen: a pass with colour and depth into a target that is not the scene's
bool OffscreenPass(DeviceData* dd, const VkRenderingInfo* ri) {
  bool color = false;
  for (uint32_t i = 0; i < ri->colorAttachmentCount; ++i)
    color |= ri->pColorAttachments && ri->pColorAttachments[i].imageView;
  if (!color) return false;
  std::lock_guard<std::mutex> l(dd->depthLock);
  auto v = dd->depthViews.find(ri->pDepthAttachment->imageView);
  if (v == dd->depthViews.end()) return false;
  auto im = dd->depthImgs.find(v->second.img);
  if (im == dd->depthImgs.end()) return false;
  const uint32_t w = std::max(1u, im->second.ext.width >> v->second.mip);
  const uint32_t h = std::max(1u, im->second.ext.height >> v->second.mip);
  // (with depth: only the shape counts. Dynamic resolution draws the scene at any size of the game's
  // shape: Forza Horizon 4 at 1920x1080 in a 2560x1440 window)
  const float want = dd->depthAspect.load();
  const bool off = want > 0 && std::fabs(float(w) / float(h) / want - 1.0f) > 0.30f;
  LogOffscreenLocked(w, h, true, off);
  return off;
}

// unshift_offscreen, a pass without depth: into a colour image of another shape than the game's
// (Forza Horizon 4: its HUD map, 400x400). Same-shape smaller targets (bloom, particles at quarter
// resolution) are the scene's camera and keep the shift.
bool OffscreenColorPass(DeviceData* dd, const VkRenderingInfo* ri) {
  if (!ri->colorAttachmentCount || !ri->pColorAttachments || !ri->pColorAttachments[0].imageView) return false;
  std::lock_guard<std::mutex> l(dd->depthLock);
  auto v = dd->colorViews.find(ri->pColorAttachments[0].imageView);
  if (v == dd->colorViews.end() || dd->presentedImgs.count(v->second) || IsBackbufferLocked(dd, v->second))
    return false;
  auto c = dd->colorImgs.find(v->second);
  if (c == dd->colorImgs.end() || !c->second.ext.height) return false;
  const float want = dd->depthAspect.load();
  const uint32_t cw = c->second.ext.width, ch = c->second.ext.height;
  const bool off = want > 0 && std::fabs(float(cw) / float(ch) / want - 1.0f) > 0.30f;
  LogOffscreenLocked(cw, ch, false, off);
  return off;
}

void CalibBeforePass(TlsCb& t, VkCommandBuffer cb, const VkRenderingInfo* ri) {
  CbDepth& st = *t.st;
  DeviceData* dd = t.dd;
  // the game is about to clear (or replace) the scene depth: copy the previous stage first
  if (st.pending && ri->pDepthAttachment && ri->pDepthAttachment->loadOp != VK_ATTACHMENT_LOAD_OP_LOAD &&
      !(ri->flags & VK_RENDERING_RESUMING_BIT)) {
    bool same;
    {
      std::lock_guard<std::mutex> l(dd->depthLock);
      auto v = dd->depthViews.find(ri->pDepthAttachment->imageView);  // (same image?)
      same = v != dd->depthViews.end() && v->second.img == st.pImg;
    }
    if (same) FlushDepthCopy(dd, cb, st);
  }
  if ((ri->flags & VK_RENDERING_RESUMING_BIT) || !dd->canCalib || !dd->paramBuf) return;
  int want;
  const uint64_t main = dd->mainClass.load();
  if (st.active && (main == 0 || main == DepthClass(st))) {
    // A new stage each time the scene depth is cleared (another camera), or when the scene goes on in
    // another depth image. A pass that goes back to an image of an earlier stage without clearing it
    // continues that stage (EDF 6: the main scene, a far-away layer in another image with its own
    // projection, then more of the main scene): its samples and its depth belong to that camera.
    uint32_t g;
    {
      std::lock_guard<std::mutex> l(dd->depthLock);
      g = dd->calibGroup.load();
      // The first stage's image cleared again after the frame went on to later stages and came back:
      // the next frame begins (seen in the game's recording order; the present is recorded on
      // another thread and can come late, in the middle of the next frame's stages)
      if (st.clears && g > dd->curStage && dd->stageImg[1] == st.img) {
        dd->calibGroup = g = 0;
        for (auto& im : dd->stageImg) im = VK_NULL_HANDLE;
        dd->stageFrameAt = dd->frame;
      }
      if (!dd->stageImg[g]) dd->stageImg[g] = st.img;
      if (st.clears || dd->stageImg[g] != st.img) {
        int back = -1;
        if (!st.clears)
          for (int s = int(g); s >= 0; --s)
            if (dd->stageImg[s] == st.img) { back = s; break; }
        if (back >= 0) {
          g = uint32_t(back);
        } else if (g < 3) {
          dd->calibGroup = ++g;
          dd->stageImg[g] = st.img;
        }
      }
    }
    st.stage = g;
    {
      std::lock_guard<std::mutex> l(dd->depthLock);
      dd->curStage = g;
    }
    want = int(1 + g);
    // In hybrid the projection samples are taken one frame in four: in the others the scene's passes
    // keep the flag at 0 (shifted, no samples), so it changes only around the shadow maps. EDF 5 with
    // many enemies: 200-250 changes a frame, each one a wait in the GPU, at ~35 fps.
    if (dd->depthMode && (dd->frame & 3) != 0) want = 0;
  } else if (ri->pDepthAttachment && ri->pDepthAttachment->imageView) {
    want = 0;
    // unshift_shadows: a depth-only pass into an image that does not have the game's shape (a square
    // shadow map) is seen from a light, the same for both eyes: drawn without stereo shift. With the
    // shift each eye had its own shadow map; in hybrid (one real eye per frame, alternating) the
    // shadows on the ground jumped between two places (EDF 5, EDF 6).
    if (Cfg().unshiftShadows && ShadowMapPass(dd, ri)) {
      want = kFlagNoShift;
      st.shadowPass = true;
    }
    // unshift_offscreen: another camera drawn into a texture that the game then shows flat (Forza
    // Horizon 4: the map of the HUD and of the menu). With the shift the texture differed per eye
    // and, shown flat, its picture moved left and right between the eyes.
    if (Cfg().unshiftOffscreen && want == 0 && OffscreenPass(dd, ri)) {
      want = kFlagNoShift;
      st.shadowPass = true;
    }
  } else if (Cfg().unshiftOffscreen && OffscreenColorPass(dd, ri)) {
    want = kFlagNoShift;
    st.shadowPass = true;
  } else {
    ShadowFlagOff(dd, cb, st);  // (a pass without depth after a shadow map)
    return;
  }
  if (want != kFlagNoShift) st.shadowFlag = false;
  if (st.flag == want) return;
  SetCalibFlag(dd, cb, float(want));
  st.flag = want;
}

// (after a shadow-map pass drawn without stereo shift: back to normal)
void ShadowPassEnd(TlsCb& t, VkCommandBuffer cb) {
  CbDepth& st = *t.st;
  if (!st.shadowPass || st.suspending) return;
  st.shadowPass = false;
  // the flag stays at NoShift: shadow maps often come one after another (EDF 5: a hundred passes a
  // frame), and setting it back after each one and again before the next was two GPU waits per
  // map. The next pass that is not a shadow map, or the end of the command buffer, sets it back.
  if (st.flag == kFlagNoShift) st.shadowFlag = true;
}
void ShadowFlagOff(DeviceData* dd, VkCommandBuffer cb, CbDepth& st) {
  if (!st.shadowFlag) return;
  st.shadowFlag = false;
  if (st.flag == kFlagNoShift) {
    SetCalibFlag(dd, cb, 0.0f);
    st.flag = 0;
  }
}

VKAPI_ATTR void VKAPI_CALL hook_CmdPipelineBarrier(VkCommandBuffer cb, VkPipelineStageFlags src,
                                                   VkPipelineStageFlags dst, VkDependencyFlags dep, uint32_t mc,
                                                   const VkMemoryBarrier* mb, uint32_t bc,
                                                   const VkBufferMemoryBarrier* bb, uint32_t ic,
                                                   const VkImageMemoryBarrier* ib) {
  TlsCb& t = CbState(cb);
  for (uint32_t i = 0; i < ic; ++i) NoteDepthBarrier(*t.st, ib[i].image, ib[i].oldLayout, ib[i].newLayout);
  t.dd->d.CmdPipelineBarrier(cb, src, dst, dep, mc, mb, bc, bb, ic, ib);
}
void NoteDependency(TlsCb& t, const VkDependencyInfo* di) {
  for (uint32_t i = 0; di && i < di->imageMemoryBarrierCount; ++i)
    NoteDepthBarrier(*t.st, di->pImageMemoryBarriers[i].image, di->pImageMemoryBarriers[i].oldLayout,
                     di->pImageMemoryBarriers[i].newLayout);
}
VKAPI_ATTR void VKAPI_CALL hook_CmdPipelineBarrier2(VkCommandBuffer cb, const VkDependencyInfo* di) {
  TlsCb& t = CbState(cb);
  NoteDependency(t, di);
  (t.dd->d.CmdPipelineBarrier2 ? t.dd->d.CmdPipelineBarrier2 : t.dd->d.CmdPipelineBarrier2KHR)(cb, di);
}
VKAPI_ATTR void VKAPI_CALL hook_CmdPipelineBarrier2KHR(VkCommandBuffer cb, const VkDependencyInfo* di) {
  TlsCb& t = CbState(cb);
  NoteDependency(t, di);
  (t.dd->d.CmdPipelineBarrier2KHR ? t.dd->d.CmdPipelineBarrier2KHR : t.dd->d.CmdPipelineBarrier2)(cb, di);
}
VKAPI_ATTR VkResult VKAPI_CALL hook_EndCommandBuffer(VkCommandBuffer cb) {
  TlsCb& t = CbState(cb);
  if (t.dd->depthMode) {  // the last stage of the frame
    if (Cfg().copyDeferred && t.st->pending) {
      t.st->pending = false;
      t.st->deferred = true;
    } else {
      FlushDepthCopy(t.dd, cb, *t.st);
    }
  }
  ShadowFlagOff(t.dd, cb, *t.st);  // (the next command buffer starts with the flag at 0)
  return t.dd->d.EndCommandBuffer(cb);
}

VKAPI_ATTR void VKAPI_CALL hook_CmdBeginRendering(VkCommandBuffer cb, const VkRenderingInfo* ri) {
  TlsCb& t = CbState(cb);
  NoteScenePass(t.dd, ri);
  BeginRenderingCommon(t, ri);
  CalibBeforePass(t, cb, ri);
  NoteColorPass(t, cb, ri, false);
  TracePass(t, cb, ri);
  t.dd->d.CmdBeginRendering(cb, ri);
}
VKAPI_ATTR void VKAPI_CALL hook_CmdBeginRenderingKHR(VkCommandBuffer cb, const VkRenderingInfo* ri) {
  TlsCb& t = CbState(cb);
  NoteScenePass(t.dd, ri);
  BeginRenderingCommon(t, ri);
  CalibBeforePass(t, cb, ri);
  NoteColorPass(t, cb, ri, true);
  TracePass(t, cb, ri);
  (t.dd->d.CmdBeginRenderingKHR ? t.dd->d.CmdBeginRenderingKHR : t.dd->d.CmdBeginRendering)(cb, ri);
}
VKAPI_ATTR void VKAPI_CALL hook_CmdEndRendering(VkCommandBuffer cb) {
  TlsCb& t = CbState(cb);
  t.dd->d.CmdEndRendering(cb);
  TraceEnd(t);
  EndRenderingCommon(t, cb);
  ShadowPassEnd(t, cb);
  AfterColorPass(t, cb);
}
VKAPI_ATTR void VKAPI_CALL hook_CmdEndRenderingKHR(VkCommandBuffer cb) {
  TlsCb& t = CbState(cb);
  (t.dd->d.CmdEndRenderingKHR ? t.dd->d.CmdEndRenderingKHR : t.dd->d.CmdEndRendering)(cb);
  TraceEnd(t);
  EndRenderingCommon(t, cb);
  ShadowPassEnd(t, cb);
  AfterColorPass(t, cb);
}
// ------------------------------------------------------------------------------------
// Occlusion queries. Each eye sees the scene from its own side, so a small test object (a light's
// centre, a flare) can be visible to one eye and hidden to the other: games that switch lights or
// flares by occlusion query then light the scene in one eye only. occlusion_queries = visible makes
// every occlusion query report "visible" (at least 1 sample).
// ------------------------------------------------------------------------------------
// Classic render passes: what each subpass draws into (colour count, depth format)
VKAPI_ATTR VkResult VKAPI_CALL hook_CreateRenderPass(VkDevice device, const VkRenderPassCreateInfo* ci,
                                                     const VkAllocationCallbacks* a, VkRenderPass* rp) {
  DeviceData* dd = Dev(device);
  VkResult r = dd->d.CreateRenderPass(device, ci, a, rp);
  if (r != VK_SUCCESS) return r;
  std::vector<std::pair<uint32_t, int>> subs;
  for (uint32_t i = 0; i < ci->subpassCount; ++i) {
    const VkSubpassDescription& sp = ci->pSubpasses[i];
    uint32_t colors = 0;
    for (uint32_t c = 0; c < sp.colorAttachmentCount; ++c)
      if (sp.pColorAttachments[c].attachment != VK_ATTACHMENT_UNUSED) ++colors;
    int dfmt = -1;
    if (sp.pDepthStencilAttachment && sp.pDepthStencilAttachment->attachment != VK_ATTACHMENT_UNUSED &&
        sp.pDepthStencilAttachment->attachment < ci->attachmentCount)
      dfmt = int(ci->pAttachments[sp.pDepthStencilAttachment->attachment].format);
    subs.push_back({colors, dfmt});
  }
  std::lock_guard<std::mutex> l(dd->rpLock);
  dd->renderPasses[*rp] = std::move(subs);
  return r;
}
VkResult CreateRenderPass2Common(DeviceData* dd, PFN_vkCreateRenderPass2 fn, VkDevice device,
                                 const VkRenderPassCreateInfo2* ci, const VkAllocationCallbacks* a, VkRenderPass* rp) {
  VkResult r = fn(device, ci, a, rp);
  if (r != VK_SUCCESS) return r;
  std::vector<std::pair<uint32_t, int>> subs;
  for (uint32_t i = 0; i < ci->subpassCount; ++i) {
    const VkSubpassDescription2& sp = ci->pSubpasses[i];
    uint32_t colors = 0;
    for (uint32_t c = 0; c < sp.colorAttachmentCount; ++c)
      if (sp.pColorAttachments[c].attachment != VK_ATTACHMENT_UNUSED) ++colors;
    int dfmt = -1;
    if (sp.pDepthStencilAttachment && sp.pDepthStencilAttachment->attachment != VK_ATTACHMENT_UNUSED &&
        sp.pDepthStencilAttachment->attachment < ci->attachmentCount)
      dfmt = int(ci->pAttachments[sp.pDepthStencilAttachment->attachment].format);
    subs.push_back({colors, dfmt});
  }
  std::lock_guard<std::mutex> l(dd->rpLock);
  dd->renderPasses[*rp] = std::move(subs);
  return r;
}
VKAPI_ATTR VkResult VKAPI_CALL hook_CreateRenderPass2(VkDevice device, const VkRenderPassCreateInfo2* ci,
                                                      const VkAllocationCallbacks* a, VkRenderPass* rp) {
  DeviceData* dd = Dev(device);
  return CreateRenderPass2Common(dd, dd->d.CreateRenderPass2 ? dd->d.CreateRenderPass2 : dd->d.CreateRenderPass2KHR,
                                 device, ci, a, rp);
}
VKAPI_ATTR VkResult VKAPI_CALL hook_CreateRenderPass2KHR(VkDevice device, const VkRenderPassCreateInfo2* ci,
                                                         const VkAllocationCallbacks* a, VkRenderPass* rp) {
  DeviceData* dd = Dev(device);
  return CreateRenderPass2Common(dd, dd->d.CreateRenderPass2KHR ? dd->d.CreateRenderPass2KHR : dd->d.CreateRenderPass2,
                                 device, ci, a, rp);
}
VKAPI_ATTR void VKAPI_CALL hook_DestroyRenderPass(VkDevice device, VkRenderPass rp, const VkAllocationCallbacks* a) {
  DeviceData* dd = Dev(device);
  {
    std::lock_guard<std::mutex> l(dd->rpLock);
    dd->renderPasses.erase(rp);
  }
  dd->d.DestroyRenderPass(device, rp, a);
}

bool QcServe(DeviceData* dd, VkQueryPool p, uint32_t first, uint32_t count, size_t size, void* data,
             VkDeviceSize stride, VkQueryResultFlags flags);
int QcWait(DeviceData* dd, VkDevice device, VkQueryPool p, uint32_t first, uint32_t count, size_t size,
           void* data, VkDeviceSize stride, VkQueryResultFlags flags);
bool IsOcclusionPool(DeviceData* dd, VkQueryPool p) {
  std::lock_guard<std::mutex> l(dd->occLock);
  return dd->occPools.count(p) != 0;
}
VKAPI_ATTR VkResult VKAPI_CALL hook_CreateQueryPool(VkDevice device, const VkQueryPoolCreateInfo* ci,
                                                    const VkAllocationCallbacks* a, VkQueryPool* p) {
  DeviceData* dd = Dev(device);
  VkResult r = dd->d.CreateQueryPool(device, ci, a, p);
  if (r == VK_SUCCESS && ci->queryType == VK_QUERY_TYPE_OCCLUSION) {
    {
      std::lock_guard<std::mutex> l(dd->occLock);
      dd->occPools.insert(*p);
    }
    if (Cfg().mode == 1) {
      std::lock_guard<std::mutex> l(dd->qcLock);
      auto& pl = dd->qcPools[*p];
      pl.endFrame.assign(ci->queryCount, 0);
      pl.endSerial.assign(ci->queryCount, 0);
      pl.subSerial.assign(ci->queryCount, 0);
    }
  }
  return r;
}
VKAPI_ATTR void VKAPI_CALL hook_DestroyQueryPool(VkDevice device, VkQueryPool p, const VkAllocationCallbacks* a) {
  DeviceData* dd = Dev(device);
  {
    std::lock_guard<std::mutex> l(dd->occLock);
    dd->occPools.erase(p);
  }
  {
    std::lock_guard<std::mutex> l(dd->qcLock);
    dd->qcPools.erase(p);
    for (auto& s : dd->qcSlots) s.region.erase(p);
  }
  dd->d.DestroyQueryPool(device, p, a);
}
VKAPI_ATTR VkResult VKAPI_CALL hook_GetQueryPoolResults(VkDevice device, VkQueryPool p, uint32_t first, uint32_t count,
                                                        size_t size, void* data, VkDeviceSize stride,
                                                        VkQueryResultFlags flags) {
  DeviceData* dd = Dev(device);
  VkResult r = dd->d.GetQueryPoolResults(device, p, first, count, size, data, stride, flags);
  if ((r != VK_SUCCESS && r != VK_NOT_READY) || !data || !IsOcclusionPool(dd, p)) return r;
  // hybrid (also replay_fallback's) with occlusion_queries = visible and replay_pending_queries =
  // visible: a query not ready yet is answered "visible" at once too. Every "not ready" makes DXVK
  // flush a submission, which splits the scene's passes, and hybrid copies the depth at the end of
  // each one (EDF 5: 20-30 copies a frame, the frame rate fell to ~45)
  const bool pendingVisible = r == VK_NOT_READY && !dd->replay && dd->depthMode && Cfg().replayPendingVisible &&
                              Cfg().occlusionVisible && Cfg().stereo && !(flags & VK_QUERY_RESULT_WAIT_BIT);
  if (r == VK_NOT_READY && (dd->replay || pendingVisible) && !(flags & VK_QUERY_RESULT_WAIT_BIT)) {
    if (dd->replay) ++dd->occPolls;
    if (dd->replay && Cfg().replayQueryCache && QcServe(dd, p, first, count, size, data, stride, flags)) return VK_SUCCESS;
    if (dd->replay && Cfg().replayQueryWaitUs > 0) {
      int w = QcWait(dd, device, p, first, count, size, data, stride, flags);
      if (w == 0 && Cfg().replayQueryThrottleUs > 0) {
        // not on the GPU yet: a game thread spinning on it (EDF 6: ~200000 polls a second) makes
        // DXVK flush the other threads' work into a new submission on almost every poll, and in
        // replay those stay held until the present (~40 per frame filled DXVK's queue). Slow the
        // spin down a little, then wait for it if it reached the GPU meanwhile.
        std::this_thread::sleep_for(std::chrono::microseconds(Cfg().replayQueryThrottleUs));
        ++dd->qcThrottled;
        r = dd->d.GetQueryPoolResults(device, p, first, count, size, data, stride, flags);
        if (r == VK_NOT_READY) w = QcWait(dd, device, p, first, count, size, data, stride, flags);
      }
      if (w == 1) r = VK_SUCCESS;  // (the results are in data now: counted / made visible below)
    }
    // a query of this same frame that the GPU has not reached yet: the game would poll it again and
    // again, DXVK flushes a submission on every poll, and those submissions stay held until the
    // present (they cannot finish before the replay): past ~40 DXVK's queue is full and the frame
    // cannot be replayed (EDF 6 with many enemies in view). Answer "visible" at once instead: the
    // object or flare is drawn (as when the query passes) and the game does not wait.
    if (r == VK_NOT_READY && Cfg().replayPendingVisible) {
      const bool b64 = (flags & VK_QUERY_RESULT_64_BIT) != 0;
      const bool av = (flags & VK_QUERY_RESULT_WITH_AVAILABILITY_BIT) != 0;
      const size_t w = (b64 ? 8 : 4) * (av ? 2 : 1);
      // fully visible: the whole screen's pixels (games compare the count with a threshold: with 1
      // sample EDF 6 left out its mountains)
      const uint64_t full = std::max<uint64_t>(uint64_t(dd->ssGameW.load()) * dd->ssGameH.load(), 1920ull * 1080ull);
      for (uint32_t i = 0; i < count && size_t(stride) * i + w <= size; ++i) {
        char* d = (char*)data + size_t(stride) * i;
        if (b64) {
          *(uint64_t*)d = full;
          if (av) *(uint64_t*)(d + 8) = 1;
        } else {
          *(uint32_t*)d = uint32_t(full);
          if (av) *(uint32_t*)(d + 4) = 1;
        }
      }
      ++dd->qcVisible;
      return VK_SUCCESS;
    }
  }
  const bool b64 = (flags & VK_QUERY_RESULT_64_BIT) != 0, avail = (flags & VK_QUERY_RESULT_WITH_AVAILABILITY_BIT) != 0;
  const bool force = Cfg().occlusionVisible && Cfg().stereo;
  for (uint32_t i = 0; i < count; ++i) {
    char* q = (char*)data + size_t(stride) * i;
    if (size_t(stride) * i + (b64 ? 8 : 4) * (avail ? 2 : 1) > size) break;
    uint64_t v = b64 ? *(uint64_t*)q : *(uint32_t*)q;
    bool ready = r == VK_SUCCESS || (avail && (b64 ? *(uint64_t*)(q + 8) : *(uint32_t*)(q + 4)) != 0);
    if (!ready) continue;
    ++dd->occReads;
    if (v) continue;
    ++dd->occZero;
    if (!force) continue;
    if (b64) *(uint64_t*)q = 1;
    else *(uint32_t*)q = 1;
  }
  return r;
}
VKAPI_ATTR void VKAPI_CALL hook_CmdCopyQueryPoolResults(VkCommandBuffer cb, VkQueryPool p, uint32_t first, uint32_t count,
                                                        VkBuffer dst, VkDeviceSize off, VkDeviceSize stride,
                                                        VkQueryResultFlags flags) {
  TlsCb& t = CbState(cb);
  DeviceData* dd = t.dd;
  dd->d.CmdCopyQueryPoolResults(cb, p, first, count, dst, off, stride, flags);
  g_dgQCopy += count;
  if (!Cfg().occlusionVisible || !Cfg().stereo || !count || !IsOcclusionPool(dd, p)) return;
  // on the GPU (predication / conditional rendering): every value and availability word becomes 1
  VkDeviceSize bytes = stride * (count - 1) + ((flags & VK_QUERY_RESULT_64_BIT) ? 8 : 4) *
                                                  ((flags & VK_QUERY_RESULT_WITH_AVAILABILITY_BIT) ? 2 : 1);
  if ((off & 3) || (bytes & 3)) {
    g_dgQCopyNotForced += count;
    return;
  }
  VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  mb.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  dd->d.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, nullptr,
                           0, nullptr);
  dd->d.CmdFillBuffer(cb, dst, off, bytes, 1u);
}

// ------------------------------------------------------------------------------------
// Replay: occlusion query results of the first eye. The second eye's replay resets and runs the
// frame's queries again, so for a while after the present they are "not ready": DXVK games that
// read last frame's occlusion queries (EDF 6: thousands per second) then poll them, and every poll
// flushes a submission. In views with many tested objects a frame grew from ~4 to ~35
// submissions, filled DXVK's queue of command lists in flight and blocked it on the signals held
// for the replay: the frame could not be replayed. The layer copies the first eye's results right
// after its frame (cb A of the present) and answers such polls from that copy.
// ------------------------------------------------------------------------------------
// diagnostics of what a frame contains that the second eye's replay could see differently
PFN_vkCmdBeginConditionalRenderingEXT g_nextCond = nullptr;
PFN_vkCmdResetQueryPool g_nextCmdReset = nullptr;
PFN_vkResetQueryPool g_nextHostReset = nullptr, g_nextHostResetExt = nullptr;
PFN_vkCmdBeginQuery g_nextBeginQuery = nullptr;
PFN_vkCmdDispatchIndirect g_nextDispInd = nullptr;
PFN_vkCmdWriteTimestamp g_nextWriteTs = nullptr;
PFN_vkCmdBeginTransformFeedbackEXT g_nextXfb = nullptr;
PFN_vkCmdDrawIndirectByteCountEXT g_nextByteCount = nullptr;
VKAPI_ATTR void VKAPI_CALL hook_CmdBeginTransformFeedbackEXT(VkCommandBuffer cb, uint32_t first, uint32_t n,
                                                            const VkBuffer* bufs, const VkDeviceSize* offs) {
  ++g_dgXfb;
  if (bufs)
    for (uint32_t i = 0; i < n; ++i)
      if (bufs[i]) ++g_dgXfbResume;
  if (g_nextXfb) g_nextXfb(cb, first, n, bufs, offs);
}
VKAPI_ATTR void VKAPI_CALL hook_CmdDrawIndirectByteCountEXT(VkCommandBuffer cb, uint32_t ic, uint32_t fi, VkBuffer b,
                                                           VkDeviceSize o, uint32_t co, uint32_t st) {
  ++g_dgByteCount;
  if (g_nextByteCount) g_nextByteCount(cb, ic, fi, b, o, co, st);
}
PFN_vkCmdSetEvent2 g_nextSetEvent2 = nullptr, g_nextSetEvent2KHR = nullptr;
PFN_vkGetEventStatus g_nextGetEventStatus = nullptr;
PFN_vkCmdSetEvent g_nextSetEvent = nullptr;
void DiagLoad(DeviceData* dd) {
  auto g = dd->d.GetDeviceProcAddr;
  g_nextCond = (PFN_vkCmdBeginConditionalRenderingEXT)g(dd->device, "vkCmdBeginConditionalRenderingEXT");
  g_nextCmdReset = (PFN_vkCmdResetQueryPool)g(dd->device, "vkCmdResetQueryPool");
  g_nextHostReset = (PFN_vkResetQueryPool)g(dd->device, "vkResetQueryPool");
  g_nextHostResetExt = (PFN_vkResetQueryPool)g(dd->device, "vkResetQueryPoolEXT");
  g_nextBeginQuery = (PFN_vkCmdBeginQuery)g(dd->device, "vkCmdBeginQuery");
  g_nextDispInd = (PFN_vkCmdDispatchIndirect)g(dd->device, "vkCmdDispatchIndirect");
  g_nextWriteTs = (PFN_vkCmdWriteTimestamp)g(dd->device, "vkCmdWriteTimestamp");
  g_nextXfb = (PFN_vkCmdBeginTransformFeedbackEXT)g(dd->device, "vkCmdBeginTransformFeedbackEXT");
  g_nextByteCount = (PFN_vkCmdDrawIndirectByteCountEXT)g(dd->device, "vkCmdDrawIndirectByteCountEXT");
  g_nextSetEvent = (PFN_vkCmdSetEvent)g(dd->device, "vkCmdSetEvent");
  g_nextSetEvent2 = (PFN_vkCmdSetEvent2)g(dd->device, "vkCmdSetEvent2");
  g_nextSetEvent2KHR = (PFN_vkCmdSetEvent2)g(dd->device, "vkCmdSetEvent2KHR");
  g_nextGetEventStatus = (PFN_vkGetEventStatus)g(dd->device, "vkGetEventStatus");
}
VKAPI_ATTR void VKAPI_CALL hook_CmdBeginConditionalRenderingEXT(VkCommandBuffer cb, const VkConditionalRenderingBeginInfoEXT* i) {
  ++g_dgCond;
  if (g_nextCond) g_nextCond(cb, i);
}
VKAPI_ATTR void VKAPI_CALL hook_CmdResetQueryPool(VkCommandBuffer cb, VkQueryPool p, uint32_t f, uint32_t n) {
  g_dgQReset += n;
  if (g_nextCmdReset) g_nextCmdReset(cb, p, f, n);
}
std::atomic<bool> g_hostQueryReset{false};
VKAPI_ATTR void VKAPI_CALL hook_ResetQueryPool(VkDevice d, VkQueryPool p, uint32_t f, uint32_t n) {
  g_dgHostReset += n;
  g_hostQueryReset = true;
  if (g_nextHostReset) g_nextHostReset(d, p, f, n);
}
VKAPI_ATTR void VKAPI_CALL hook_ResetQueryPoolEXT(VkDevice d, VkQueryPool p, uint32_t f, uint32_t n) {
  g_dgHostReset += n;
  g_hostQueryReset = true;
  if (g_nextHostResetExt) g_nextHostResetExt(d, p, f, n);
  else if (g_nextHostReset) g_nextHostReset(d, p, f, n);
}
VKAPI_ATTR void VKAPI_CALL hook_CmdBeginQuery(VkCommandBuffer cb, VkQueryPool p, uint32_t q, VkQueryControlFlags fl) {
  ++g_dgQBegin;
  if (g_nextBeginQuery) g_nextBeginQuery(cb, p, q, fl);
}
VKAPI_ATTR void VKAPI_CALL hook_CmdDispatchIndirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o) {
  ++g_dgDispInd;
  if (g_nextDispInd) g_nextDispInd(cb, b, o);
}

// ------------------------------------------------------------------------------------
// Replay: GPU events of the game (D3D11 event queries in DXVK: vkCmdSetEvent + vkGetEventStatus).
// Both eyes go to the GPU together at the present, the first eye's commands set the event, and the
// game saw it "done" while the second eye was still drawing: it wrote its next data (instance
// buffers it rewrites in turns) over what the second eye was about to read. EDF 5: pieces of
// buildings missing in the right eye at some angles. An event set by a replayed frame reads "not
// set" until both eyes of that frame have finished.
// ------------------------------------------------------------------------------------
std::mutex g_evLock;
std::unordered_map<VkEvent, uint64_t> g_evFrame;  // event -> frame whose commands set it
struct EvSub { uint64_t frame = 0; VkFence fence = VK_NULL_HANDLE; };
EvSub g_evSubs[8];
uint64_t g_evLastReplay = 0, g_evDone = 0;
std::atomic<uint32_t> g_evHeld{0};
void EvNote(DeviceData* dd, VkEvent e) {
  if (!dd->replay) return;
  std::lock_guard<std::mutex> l(g_evLock);
  if (g_evFrame.size() > 4096) g_evFrame.clear();
  g_evFrame[e] = dd->frame;
}
void EvReplaySubmitted(uint64_t frame, VkFence fence) {
  std::lock_guard<std::mutex> l(g_evLock);
  g_evSubs[frame % 8] = {frame, fence};
  g_evLastReplay = std::max(g_evLastReplay, frame);
}
VKAPI_ATTR void VKAPI_CALL hook_CmdSetEvent(VkCommandBuffer cb, VkEvent e, VkPipelineStageFlags m) {
  EvNote(Dev(cb), e);
  if (g_nextSetEvent) g_nextSetEvent(cb, e, m);
}
VKAPI_ATTR void VKAPI_CALL hook_CmdSetEvent2(VkCommandBuffer cb, VkEvent e, const VkDependencyInfo* di) {
  EvNote(Dev(cb), e);
  if (g_nextSetEvent2) g_nextSetEvent2(cb, e, di);
}
VKAPI_ATTR void VKAPI_CALL hook_CmdSetEvent2KHR(VkCommandBuffer cb, VkEvent e, const VkDependencyInfo* di) {
  EvNote(Dev(cb), e);
  if (g_nextSetEvent2KHR) g_nextSetEvent2KHR(cb, e, di);
  else if (g_nextSetEvent2) g_nextSetEvent2(cb, e, di);
}
VKAPI_ATTR VkResult VKAPI_CALL hook_GetEventStatus(VkDevice device, VkEvent e) {
  DeviceData* dd = Dev(device);
  VkResult r = g_nextGetEventStatus ? g_nextGetEventStatus(device, e) : VK_EVENT_SET;
  if (r != VK_EVENT_SET || !dd->replay) return r;
  std::lock_guard<std::mutex> l(g_evLock);
  auto it = g_evFrame.find(e);
  if (it == g_evFrame.end()) return r;
  const uint64_t f = it->second;
  if (f <= g_evDone || f > g_evLastReplay) return r;  // done, or a frame that was not replayed
  for (auto& s : g_evSubs)  // (frames finish in order: the newest finished one counts for all before)
    if (s.fence && s.frame > g_evDone && dd->d.GetFenceStatus(dd->device, s.fence) == VK_SUCCESS)
      g_evDone = std::max(g_evDone, s.frame);
  if (f <= g_evDone) return r;
  ++g_evHeld;
  return VK_EVENT_RESET;
}

// GPU timestamps around the second eye's replay (cb A start .. cb B end)
struct TsProf {
  VkQueryPool pool = VK_NULL_HANDLE;
  bool tried = false;
  float periodNs = 1.0f;
  uint64_t written[16] = {};  // frame + 1 per slot
  double sumMs = 0, maxMs = 0, frameSumMs = 0;
  uint32_t n = 0, frames = 0;
  uint64_t lastEnd = 0;
};
TsProf g_ts;
std::mutex g_tsLock;
void TsBegin(DeviceData* dd, VkCommandBuffer cb, uint64_t frame) {
  std::lock_guard<std::mutex> l(g_tsLock);
  if (!g_ts.tried) {
    g_ts.tried = true;
    VkPhysicalDeviceProperties pr{};
    if (dd->inst && dd->inst->d.GetPhysicalDeviceProperties) dd->inst->d.GetPhysicalDeviceProperties(dd->phys, &pr);
    g_ts.periodNs = pr.limits.timestampPeriod > 0 ? pr.limits.timestampPeriod : 1.0f;
    VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qi.queryCount = 32;
    if (!pr.limits.timestampComputeAndGraphics ||
        dd->d.CreateQueryPool(dd->device, &qi, nullptr, &g_ts.pool) != VK_SUCCESS) g_ts.pool = VK_NULL_HANDLE;
  }
  if (!g_ts.pool) return;
  const uint32_t slot = uint32_t(frame % 16);
  // the result of this slot's previous use (16 frames ago): long done
  if (g_ts.written[slot] >= 2) {
    uint64_t v[2];
    if (dd->d.GetQueryPoolResults(dd->device, g_ts.pool, slot * 2, 2, sizeof(v), v, 8, VK_QUERY_RESULT_64_BIT) ==
        VK_SUCCESS && v[1] > v[0]) {
      const double ms = double(v[1] - v[0]) * g_ts.periodNs / 1e6;
      g_ts.sumMs += ms;
      g_ts.maxMs = std::max(g_ts.maxMs, ms);
      ++g_ts.n;
    }
    g_ts.written[slot] = 0;
  }
  if (!g_nextCmdReset || !g_nextWriteTs) return;
  g_nextCmdReset(cb, g_ts.pool, slot * 2, 2);
  g_nextWriteTs(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, g_ts.pool, slot * 2);
  g_ts.written[slot] = 1;  // (begun)
}
void TsEnd(DeviceData* dd, VkCommandBuffer cb, uint64_t frame) {
  std::lock_guard<std::mutex> l(g_tsLock);
  if (!g_ts.pool || !g_nextWriteTs) return;
  const uint32_t slot = uint32_t(frame % 16);
  if (!g_ts.written[slot]) return;  // (not begun in this frame's A)
  g_nextWriteTs(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_ts.pool, slot * 2 + 1);
  g_ts.written[slot] = frame + 2;
}

void QcLoad(DeviceData* dd) {
  auto g = dd->d.GetDeviceProcAddr;
  dd->qcCreateEvent = (PFN_vkCreateEvent)g(dd->device, "vkCreateEvent");
  dd->qcDestroyEvent = (PFN_vkDestroyEvent)g(dd->device, "vkDestroyEvent");
  dd->qcGetEventStatus = (PFN_vkGetEventStatus)g(dd->device, "vkGetEventStatus");
  dd->qcResetEvent = (PFN_vkResetEvent)g(dd->device, "vkResetEvent");
  dd->qcCmdSetEvent = (PFN_vkCmdSetEvent)g(dd->device, "vkCmdSetEvent");
  dd->qcCmdEndQuery = (PFN_vkCmdEndQuery)g(dd->device, "vkCmdEndQuery");
  DiagLoad(dd);
  dd->qcOk = dd->qcCreateEvent && dd->qcDestroyEvent && dd->qcGetEventStatus && dd->qcResetEvent &&
             dd->qcCmdSetEvent && dd->qcCmdEndQuery && dd->d.CmdCopyQueryPoolResults;
}
VKAPI_ATTR void VKAPI_CALL hook_CmdEndQuery(VkCommandBuffer cb, VkQueryPool p, uint32_t q) {
  DeviceData* dd = Dev(cb);
  if (dd->replay && dd->qcOk) {
    std::lock_guard<std::mutex> l(dd->qcLock);
    auto it = dd->qcPools.find(p);
    if (it != dd->qcPools.end() && q < it->second.endFrame.size()) {
      auto& pl = it->second;
      const uint64_t f = dd->frame;
      if (pl.usedFrame != f) pl.usedFrame = f, pl.lo = q, pl.hi = q;
      pl.lo = std::min(pl.lo, q);
      pl.hi = std::max(pl.hi, q);
      pl.endFrame[q] = f + 1;  // (+1: 0 = never)
      CbState(cb).st->qEnds.push_back({p, q, ++pl.endSerial[q]});
    }
  }
  dd->qcCmdEndQuery(cb, p, q);
}
// a command buffer goes to the GPU: its occlusion queries can now be waited for
void QcNoteSubmitted(DeviceData* dd, VkCommandBuffer cb) {
  auto& qe = CbState(cb).st->qEnds;
  if (qe.empty()) return;
  std::lock_guard<std::mutex> l(dd->qcLock);
  for (auto& e : qe) {
    auto it = dd->qcPools.find(e.pool);
    if (it != dd->qcPools.end() && e.q < it->second.subSerial.size())
      it->second.subSerial[e.q] = std::max(it->second.subSerial[e.q], e.serial);
  }
}
// a poll of queries that are already on the GPU: wait a little for them here instead of answering
// "not ready". Every "not ready" makes DXVK flush another submission, and in replay those stay
// held until the present: in views with many queries (EDF 6) ~40 of them filled DXVK's queue of
// command lists and the frame could not be replayed (the cause of the slowdowns, also at 1080p).
// returns 1 ready (results in data), 0 not submitted yet, -1 still not ready after the wait
int QcWait(DeviceData* dd, VkDevice device, VkQueryPool p, uint32_t first, uint32_t count, size_t size,
           void* data, VkDeviceSize stride, VkQueryResultFlags flags) {
  {
    std::lock_guard<std::mutex> l(dd->qcLock);
    auto it = dd->qcPools.find(p);
    if (it == dd->qcPools.end()) return 0;
    for (uint32_t i = 0; i < count; ++i) {
      const uint32_t q = first + i;
      if (q >= it->second.endSerial.size() || !it->second.endSerial[q] ||
          it->second.subSerial[q] != it->second.endSerial[q])
        return 0;  // (not submitted yet: only DXVK's flush gets it to the GPU)
    }
  }
  const auto t0 = Clock::now();
  const auto limit = std::chrono::microseconds(Cfg().replayQueryWaitUs);
  for (;;) {
    std::this_thread::sleep_for(std::chrono::microseconds(50));
    VkResult r = dd->d.GetQueryPoolResults(device, p, first, count, size, data, stride, flags);
    const auto el = Clock::now() - t0;
    if (r == VK_SUCCESS || el > limit) {
      dd->qcWaitUs += uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(el).count());
      if (r == VK_SUCCESS) ++dd->qcWaited;
      else ++dd->qcWaitFail;
      return r == VK_SUCCESS ? 1 : -1;
    }
  }
}
// cb A of a replayed present (after the first eye's frame): copy the results of this frame's queries
void QcRecordCopies(DeviceData* dd, VkCommandBuffer cb) {
  if (!dd->qcOk) return;
  std::lock_guard<std::mutex> l(dd->qcLock);
  const uint64_t f = dd->frame;
  DeviceData::QcSlot& s = dd->qcSlots[f % DeviceData::kQcSlots];
  if (s.ev && s.pending && dd->qcGetEventStatus(dd->device, s.ev) != VK_EVENT_SET) return;  // still in flight
  VkDeviceSize need = 0;
  for (auto& [p, pl] : dd->qcPools)
    if (pl.usedFrame == f) need += VkDeviceSize(pl.hi - pl.lo + 1) * 16;
  s.region.clear();
  s.pending = false;
  if (!need) return;
  if (!s.ev) {
    VkEventCreateInfo ei{VK_STRUCTURE_TYPE_EVENT_CREATE_INFO};
    if (dd->qcCreateEvent(dd->device, &ei, nullptr, &s.ev) != VK_SUCCESS) { s.ev = VK_NULL_HANDLE; return; }
  }
  if (s.size < need) {
    if (s.buf) dd->d.DestroyBuffer(dd->device, s.buf, nullptr);
    if (s.mem) dd->d.FreeMemory(dd->device, s.mem, nullptr);
    s.buf = VK_NULL_HANDLE, s.mem = VK_NULL_HANDLE, s.map = nullptr, s.size = 0;
    const VkDeviceSize sz = std::max<VkDeviceSize>(need * 2, 65536);
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = sz;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (dd->d.CreateBuffer(dd->device, &bci, nullptr, &s.buf) != VK_SUCCESS) { s.buf = VK_NULL_HANDLE; return; }
    VkMemoryRequirements mr;
    dd->d.GetBufferMemoryRequirements(dd->device, s.buf, &mr);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = FindMemType(dd, mr.memoryTypeBits,
                                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0);
    void* map = nullptr;
    if (ai.memoryTypeIndex == UINT32_MAX || dd->d.AllocateMemory(dd->device, &ai, nullptr, &s.mem) != VK_SUCCESS ||
        dd->d.BindBufferMemory(dd->device, s.buf, s.mem, 0) != VK_SUCCESS ||
        dd->d.MapMemory(dd->device, s.mem, 0, VK_WHOLE_SIZE, 0, &map) != VK_SUCCESS) {
      if (s.buf) dd->d.DestroyBuffer(dd->device, s.buf, nullptr);
      if (s.mem) dd->d.FreeMemory(dd->device, s.mem, nullptr);
      s.buf = VK_NULL_HANDLE, s.mem = VK_NULL_HANDLE;
      return;
    }
    s.map = (const char*)map;
    s.size = sz;
  }
  dd->qcResetEvent(dd->device, s.ev);  // (its last use has completed: checked above)
  VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
  mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
  dd->d.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0,
                           nullptr, 0, nullptr);
  VkDeviceSize off = 0;
  for (auto& [p, pl] : dd->qcPools) {
    if (pl.usedFrame != f) continue;
    const uint32_t n = pl.hi - pl.lo + 1;
    // (no WAIT: queries of the range that were not used this frame never become available)
    dd->d.CmdCopyQueryPoolResults(cb, p, pl.lo, n, s.buf, off, 16,
                                  VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
    s.region[p] = {pl.lo, n, off};
    off += VkDeviceSize(n) * 16;
  }
  VkMemoryBarrier hb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  hb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  hb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
  dd->d.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &hb, 0, nullptr, 0,
                           nullptr);
  dd->qcCmdSetEvent(cb, s.ev, VK_PIPELINE_STAGE_TRANSFER_BIT);
  s.frame = f + 1;
  s.pending = true;
}
// cb A of a replayed present: games that reset their queries from the CPU (vkResetQueryPool: EDF 5,
// DXVK) reset them only once, before the first eye. The second eye's replay begins them again
// without a reset, which Vulkan does not allow: on NVIDIA that eye lost objects (orange holes)
// and got its ground all in shadow. Reset here the queries this frame used, after the first eye.
uint32_t g_replayQueryResets = 0;
void QcResetForReplay(DeviceData* dd, VkCommandBuffer cb) {
  if (!dd->qcOk || !g_nextCmdReset || !g_hostQueryReset.load()) return;
  std::lock_guard<std::mutex> l(dd->qcLock);
  const uint64_t f = dd->frame;
  bool barrier = false;
  for (auto& [p, pl] : dd->qcPools) {
    if (pl.usedFrame != f) continue;
    uint32_t q = pl.lo;
    while (q <= pl.hi && q < pl.endFrame.size()) {
      if (pl.endFrame[q] != f + 1) { ++q; continue; }
      uint32_t e = q;
      while (e + 1 <= pl.hi && e + 1 < pl.endFrame.size() && pl.endFrame[e + 1] == f + 1) ++e;
      if (!barrier) {
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        dd->d.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1,
                                 &mb, 0, nullptr, 0, nullptr);
        barrier = true;
      }
      g_nextCmdReset(cb, p, q, e - q + 1);
      g_replayQueryResets += e - q + 1;
      q = e + 1;
    }
  }
}
// a poll of occlusion queries that are not ready: answer from the first eye's copy if it holds
// their latest results. Returns true if every query was answered.
bool QcServe(DeviceData* dd, VkQueryPool p, uint32_t first, uint32_t count, size_t size, void* data,
             VkDeviceSize stride, VkQueryResultFlags flags) {
  if (!dd->qcOk || !dd->replay || !data) return false;
  const bool b64 = (flags & VK_QUERY_RESULT_64_BIT) != 0, avail = (flags & VK_QUERY_RESULT_WITH_AVAILABILITY_BIT) != 0;
  std::lock_guard<std::mutex> l(dd->qcLock);
  auto pit = dd->qcPools.find(p);
  if (pit == dd->qcPools.end()) return false;
  std::vector<uint64_t> vals(count);
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t q = first + i;
    if (q >= pit->second.endFrame.size() || !pit->second.endFrame[q]) return false;
    bool found = false;
    uint64_t best = 0;
    for (auto& s : dd->qcSlots) {
      if (!s.pending || !s.map || s.frame < pit->second.endFrame[q] || s.frame <= best) continue;
      auto r = s.region.find(p);
      if (r == s.region.end() || q < r->second.lo || q >= r->second.lo + r->second.n) continue;
      if (dd->qcGetEventStatus(dd->device, s.ev) != VK_EVENT_SET) continue;
      const uint64_t* e = (const uint64_t*)(s.map + r->second.off + VkDeviceSize(q - r->second.lo) * 16);
      if (!e[1]) continue;  // not available in that copy
      vals[i] = e[0];
      best = s.frame;
      found = true;
    }
    if (!found) return false;
  }
  for (uint32_t i = 0; i < count; ++i) {
    char* d = (char*)data + size_t(stride) * i;
    if (size_t(stride) * i + (b64 ? 8 : 4) * (avail ? 2 : 1) > size) break;
    uint64_t v = vals[i];
    if (v == 0 && Cfg().occlusionVisible && Cfg().stereo) v = 1;
    if (b64) {
      *(uint64_t*)d = v;
      if (avail) *(uint64_t*)(d + 8) = 1;
    } else {
      *(uint32_t*)d = uint32_t(v);
      if (avail) *(uint32_t*)(d + 4) = 1;
    }
  }
  ++dd->qcServed;
  return true;
}

// alternate / replay with fix_shadows: only the scene viewport width (no depth-mode work)
VKAPI_ATTR void VKAPI_CALL hook_CmdBeginRenderingSF(VkCommandBuffer cb, const VkRenderingInfo* ri) {
  TlsCb& t = CbState(cb);
  NoteScenePass(t.dd, ri);
  t.dd->d.CmdBeginRendering(cb, ri);
}
VKAPI_ATTR void VKAPI_CALL hook_CmdBeginRenderingKHRSF(VkCommandBuffer cb, const VkRenderingInfo* ri) {
  TlsCb& t = CbState(cb);
  NoteScenePass(t.dd, ri);
  (t.dd->d.CmdBeginRenderingKHR ? t.dd->d.CmdBeginRenderingKHR : t.dd->d.CmdBeginRendering)(cb, ri);
}
VKAPI_ATTR void VKAPI_CALL hook_CmdSetViewportSF(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkViewport* v) {
  TlsCb& t = CbState(cb);
  NoteSceneViewport(t.dd, n, v);
  t.dd->d.CmdSetViewport(cb, first, n, v);
}
VKAPI_ATTR void VKAPI_CALL hook_CmdSetViewportWithCountSF(VkCommandBuffer cb, uint32_t n, const VkViewport* v) {
  TlsCb& t = CbState(cb);
  NoteSceneViewport(t.dd, n, v);
  (t.dd->d.CmdSetViewportWithCount ? t.dd->d.CmdSetViewportWithCount : t.dd->d.CmdSetViewportWithCountEXT)(cb, n, v);
}
VKAPI_ATTR void VKAPI_CALL hook_CmdSetViewportWithCountEXTSF(VkCommandBuffer cb, uint32_t n, const VkViewport* v) {
  TlsCb& t = CbState(cb);
  NoteSceneViewport(t.dd, n, v);
  (t.dd->d.CmdSetViewportWithCountEXT ? t.dd->d.CmdSetViewportWithCountEXT : t.dd->d.CmdSetViewportWithCount)(cb, n, v);
}
void NoteRenderPass(DeviceData* dd) {
  if (!dd->loggedRenderPass.exchange(true))
    Log(0, "depth mode: this game uses classic render passes; only dynamic rendering (DXVK, VKD3D-Proton) "
        "is supported, the eyes will have no depth");
}
VKAPI_ATTR void VKAPI_CALL hook_CmdBeginRenderPass(VkCommandBuffer cb, const VkRenderPassBeginInfo* bi,
                                                   VkSubpassContents c) {
  TlsCb& t = CbState(cb);
  NoteRenderPass(t.dd);
  ShadowFlagOff(t.dd, cb, *t.st);
  t.dd->d.CmdBeginRenderPass(cb, bi, c);
}
VKAPI_ATTR void VKAPI_CALL hook_CmdBeginRenderPass2(VkCommandBuffer cb, const VkRenderPassBeginInfo* bi,
                                                    const VkSubpassBeginInfo* sbi) {
  TlsCb& t = CbState(cb);
  NoteRenderPass(t.dd);
  ShadowFlagOff(t.dd, cb, *t.st);
  t.dd->d.CmdBeginRenderPass2(cb, bi, sbi);
}
// depth / hybrid diagnostics: depth ranges other than [0, 1] put objects (often the player or the
// weapon, so they never go through walls) on another depth scale than the rest of the scene
std::mutex g_vpLock;
std::vector<std::pair<float, float>> g_vpRanges;
void NoteViewports(uint32_t n, const VkViewport* v) {
  for (uint32_t i = 0; i < n; ++i) {
    float a = v[i].minDepth, b = v[i].maxDepth;
    if (a == 0.0f && b == 1.0f) continue;
    std::lock_guard<std::mutex> l(g_vpLock);
    bool seen = false;
    for (auto& r : g_vpRanges) seen |= r.first == a && r.second == b;
    if (seen || g_vpRanges.size() >= 16) continue;
    g_vpRanges.push_back({a, b});
    Log(1, "depth mode: viewport with depth range [%g, %g] (%gx%g)", a, b, v[i].width, std::fabs(v[i].height));
  }
}
VKAPI_ATTR void VKAPI_CALL hook_CmdSetViewport(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkViewport* v) {
  TlsCb& t = CbState(cb);
  NoteViewports(n, v);
  NoteSceneViewport(t.dd, n, v);
  t.dd->d.CmdSetViewport(cb, first, n, v);
}
VKAPI_ATTR void VKAPI_CALL hook_CmdSetViewportWithCount(VkCommandBuffer cb, uint32_t n, const VkViewport* v) {
  TlsCb& t = CbState(cb);
  NoteViewports(n, v);
  NoteSceneViewport(t.dd, n, v);
  (t.dd->d.CmdSetViewportWithCount ? t.dd->d.CmdSetViewportWithCount : t.dd->d.CmdSetViewportWithCountEXT)(cb, n, v);
}
VKAPI_ATTR void VKAPI_CALL hook_CmdSetViewportWithCountEXT(VkCommandBuffer cb, uint32_t n, const VkViewport* v) {
  TlsCb& t = CbState(cb);
  NoteViewports(n, v);
  NoteSceneViewport(t.dd, n, v);
  (t.dd->d.CmdSetViewportWithCountEXT ? t.dd->d.CmdSetViewportWithCountEXT : t.dd->d.CmdSetViewportWithCount)(cb, n, v);
}

VKAPI_ATTR void VKAPI_CALL hook_CmdDraw(VkCommandBuffer cb, uint32_t vc, uint32_t ic, uint32_t fv, uint32_t fi) {
  TlsCb& t = CbState(cb);
  BeforeDraw(t, cb);
  TraceDraw(t);
  ++t.st->draws;
  t.dd->d.CmdDraw(cb, vc, ic, fv, fi);
}
VKAPI_ATTR void VKAPI_CALL hook_CmdDrawIndexed(VkCommandBuffer cb, uint32_t ic, uint32_t inst, uint32_t fi, int32_t vo,
                                               uint32_t fin) {
  TlsCb& t = CbState(cb);
  BeforeDraw(t, cb);
  TraceDraw(t);
  ++t.st->draws;
  t.dd->d.CmdDrawIndexed(cb, ic, inst, fi, vo, fin);
}
VKAPI_ATTR void VKAPI_CALL hook_CmdDrawIndirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t s) {
  TlsCb& t = CbState(cb);
  BeforeDraw(t, cb);
  TraceDraw(t);
  t.st->draws += std::max(1u, n);
  ++g_dgIndirect;
  t.dd->d.CmdDrawIndirect(cb, b, o, n, s);
}
VKAPI_ATTR void VKAPI_CALL hook_CmdDrawIndexedIndirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n,
                                                       uint32_t s) {
  TlsCb& t = CbState(cb);
  BeforeDraw(t, cb);
  TraceDraw(t);
  t.st->draws += std::max(1u, n);
  ++g_dgIndirect;
  t.dd->d.CmdDrawIndexedIndirect(cb, b, o, n, s);
}
VKAPI_ATTR void VKAPI_CALL hook_CmdDrawIndirectCount(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkBuffer cbuf,
                                                     VkDeviceSize co, uint32_t mx, uint32_t s) {
  TlsCb& t = CbState(cb);
  BeforeDraw(t, cb);
  TraceDraw(t);
  t.st->draws += 8;  // count unknown on the CPU
  ++g_dgIndirect;
  t.dd->d.CmdDrawIndirectCount(cb, b, o, cbuf, co, mx, s);
}
VKAPI_ATTR void VKAPI_CALL hook_CmdDrawIndexedIndirectCount(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o,
                                                            VkBuffer cbuf, VkDeviceSize co, uint32_t mx, uint32_t s) {
  TlsCb& t = CbState(cb);
  BeforeDraw(t, cb);
  TraceDraw(t);
  t.st->draws += 8;
  ++g_dgIndirect;
  t.dd->d.CmdDrawIndexedIndirectCount(cb, b, o, cbuf, co, mx, s);
}

// Fit clip z = A' * w + B' to the samples the patched shaders stored (RANSAC: shadow-map or
// other cameras' samples are outliers); then z_ndc = A' + B' / w.
// fits the projection of one scene stage from its samples
void FitStage(DeviceData* dd, DeviceData::Proj& P, std::vector<std::pair<double, double>>& pts, uint32_t stage) {
  P.samples = uint32_t(pts.size());
  if (pts.size() < 8) return;
  static std::mt19937 rng(1234);
  std::uniform_int_distribution<size_t> pick(0, pts.size() - 1);
  auto inl = [&](double A, double B, std::vector<size_t>* out) {
    size_t n = 0;
    for (size_t i = 0; i < pts.size(); ++i) {
      double pred = A * pts[i].first + B;
      if (std::fabs(pts[i].second - pred) <= 2e-4 * (std::fabs(pts[i].second) + std::fabs(B)) + 1e-7) {
        ++n;
        if (out) out->push_back(i);
      }
    }
    return n;
  };
  size_t best = 0;
  double bA = 0, bB = 0;
  for (int it = 0; it < 200; ++it) {
    size_t i = pick(rng), j = pick(rng);
    double w1 = pts[i].first, w2 = pts[j].first;
    if (std::fabs(w1 - w2) <= 1e-5 * (w1 + w2)) continue;
    double A = (pts[i].second - pts[j].second) / (w1 - w2), B = pts[i].second - A * w1;
    size_t n = inl(A, B, nullptr);
    if (n > best) { best = n; bA = A; bB = B; }
  }
  // Several cameras can feed samples (a scope, reflections, a spot light's shadow): keep the
  // current projection while it is about as good as the best, switch only when another one is
  // clearly better several fits in a row. Otherwise the depth scale (the 3D) would jump around.
  if (P.ok) {
    double cA = double(P.A), cB = double(P.B);
    size_t cur = inl(cA, cB, nullptr);
    P.inliers = uint32_t(cur);
    // keep it unless another projection clearly explains more samples (the main camera draws
    // most of the vertices)
    if (cur * 3 >= best * 2 && cur >= 4) {  // still the main one: refine it a little
      P.switchVotes = 0;
      std::vector<size_t> idx;
      inl(cA, cB, &idx);
      double sw = 0, sz = 0, sww = 0, swz = 0, n = double(idx.size());
      for (size_t i : idx) {
        sw += pts[i].first; sz += pts[i].second;
        sww += pts[i].first * pts[i].first; swz += pts[i].first * pts[i].second;
      }
      double den = n * sww - sw * sw;
      if (n >= 6 && std::fabs(den) > 1e-12 * n * sww) {
        double A = (n * swz - sw * sz) / den, B = (sz - A * sw) / n;
        if (std::fabs(B) > 1e-9 && std::fabs(B / cB - 1.0) < 0.01) {
          P.A = float(cA + (A - cA) * 0.2);
          P.B = float(cB + (B - cB) * 0.2);
        }
      }
      return;
    }
    // the camera of a stage can change from one frame to the next (EDF 6 does not clear its depth
    // the same number of times every frame): switch at once when the samples clearly say so
    bool clear = best >= std::max<size_t>(8, pts.size() * 6 / 10) && cur * 4 < pts.size();
    if (!clear && (best < std::max<size_t>(6, pts.size() * 3 / 10) || ++P.switchVotes < 3)) return;
  } else if (best < std::max<size_t>(6, pts.size() * 3 / 10) || std::fabs(bB) < 1e-9) {
    return;
  }
  std::vector<size_t> idx;
  inl(bA, bB, &idx);
  double sw = 0, sz = 0, sww = 0, swz = 0, n = double(idx.size());
  for (size_t i : idx) {
    sw += pts[i].first; sz += pts[i].second;
    sww += pts[i].first * pts[i].first; swz += pts[i].first * pts[i].second;
  }
  double den = n * sww - sw * sw;
  if (std::fabs(den) > 1e-12 * n * sww) {
    double A = (n * swz - sw * sz) / den, B = (sz - A * sw) / n;
    if (std::fabs(B) > 1e-9) { bA = A; bB = B; }
  }
  if (std::fabs(bB) < 1e-9) return;
  Log(1, "depth mode: projection of scene stage %u %s (z = %.6g + %.6g / w, %zu of %zu samples)", stage,
      P.ok ? "changed" : "found", bA, bB, best, pts.size());
  P.A = float(bA);
  P.B = float(bB);
  P.ok = true;
  P.inliers = uint32_t(best);
  P.switchVotes = 0;
}

// samples of every stage are read and fitted separately; the eyes use the stage of each frame's depth copy
void FitProjection(DeviceData* dd) {
  if (!dd->paramMap) return;
  volatile uint64_t* slots = (volatile uint64_t*)((char*)dd->paramMap + kCalibOffset);
  std::vector<std::pair<double, double>> pts[4];  // (w, z) per stage
  for (uint32_t i = 0; i < kCalibSlots; ++i) {
    uint64_t v = slots[i];
    if (!v) continue;
    slots[i] = 0;
    float w, z;
    uint32_t wb = uint32_t(v), zb = uint32_t(v >> 32);
    memcpy(&w, &wb, 4);
    memcpy(&z, &zb, 4);
    if (std::isfinite(w) && std::isfinite(z) && w > 1e-6f) pts[(i / kCalibGroupSlots) & 3].push_back({w, z});
  }
  for (uint32_t g = 0; g < 4; ++g)
    if (!pts[g].empty()) FitStage(dd, dd->proj[g], pts[g], g);
}

// ------------------------------------------------------------------------------------
// Device creation
// ------------------------------------------------------------------------------------
bool CreateParamBuffer(DeviceData* dd) {
  VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  bci.size = 4096;  // params + projection sample slots (kCalibOffset)
  bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
              VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
  if (dd->ssWant) bci.usage |= VK_BUFFER_USAGE_CONDITIONAL_RENDERING_BIT_EXT;
  bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  if (dd->d.CreateBuffer(dd->device, &bci, nullptr, &dd->paramBuf) != VK_SUCCESS) return false;
  VkMemoryRequirements req;
  dd->d.GetBufferMemoryRequirements(dd->device, dd->paramBuf, &req);
  uint32_t type = FindMemType(dd, req.memoryTypeBits,
                              VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                              VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  VkMemoryAllocateFlagsInfo fi{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
  fi.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &fi};
  ai.allocationSize = req.size;
  ai.memoryTypeIndex = type;
  if (type == UINT32_MAX || dd->d.AllocateMemory(dd->device, &ai, nullptr, &dd->paramMem) != VK_SUCCESS)
    return false;
  dd->d.BindBufferMemory(dd->device, dd->paramBuf, dd->paramMem, 0);
  void* map = nullptr;
  if (dd->d.MapMemory(dd->device, dd->paramMem, 0, VK_WHOLE_SIZE, 0, &map) == VK_SUCCESS) {
    const bool mono = dd->depthMode && !dd->hybrid;  // depth mode renders the game unshifted
    float init[8] = {mono ? 0.0f : EyeK(0), Cfg().convergence, (mono || EyeK(0) == 0) ? 0.0f : HudFactor(),
                     dd->depthMode && !dd->replayHybrid ? 1.0f : 0.0f, ScreenFixFactor(), 0.0f,
                     Cfg().skyFar ? 1.0f : 0.0f, Cfg().hud3d ? 1.0f : 0.0f};
    memset(map, 0, 4096);
    memcpy(map, init, sizeof(init));
    const uint32_t one = 1;  // replay_skip_shadows: draw the shadow passes (first eye)
    memcpy((char*)map + kCondOffset, &one, 4);
    dd->paramMap = map;  // stays mapped: the projection samples are read from it
  }
  VkBufferDeviceAddressInfo bai{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
  bai.buffer = dd->paramBuf;
  auto gbda = (dd->apiVersion >= VK_API_VERSION_1_2 && dd->d.GetBufferDeviceAddress)
                  ? dd->d.GetBufferDeviceAddress : dd->d.GetBufferDeviceAddressKHR;
  if (!gbda) gbda = dd->d.GetBufferDeviceAddress;
  if (!gbda) return false;
  dd->paramAddr = gbda(dd->device, &bai);
  return dd->paramAddr != 0;
}

VKAPI_ATTR VkResult VKAPI_CALL hook_CreateDevice(VkPhysicalDevice phys, const VkDeviceCreateInfo* pci,
                                                 const VkAllocationCallbacks* alloc, VkDevice* pDevice) {
  InstanceData* inst = InstFromPhys(phys);
  auto* chain = (VkLayerDeviceCreateInfo*)pci->pNext;
  while (chain && !(chain->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO &&
                    chain->function == VK_LAYER_LINK_INFO))
    chain = (VkLayerDeviceCreateInfo*)chain->pNext;
  if (!chain || !inst) return VK_ERROR_INITIALIZATION_FAILED;
  PFN_vkSetDeviceLoaderData setLoaderData = nullptr;
  for (auto* c = (VkLayerDeviceCreateInfo*)pci->pNext; c; c = (VkLayerDeviceCreateInfo*)c->pNext)
    if (c->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && c->function == VK_LOADER_DATA_CALLBACK)
      setLoaderData = c->u.pfnSetDeviceLoaderData;

  PFN_vkGetInstanceProcAddr gipa = chain->u.pLayerInfo->pfnNextGetInstanceProcAddr;
  PFN_vkGetDeviceProcAddr gdpa = chain->u.pLayerInfo->pfnNextGetDeviceProcAddr;
  chain->u.pLayerInfo = chain->u.pLayerInfo->pNext;
  auto create = (PFN_vkCreateDevice)gipa(inst->instance, "vkCreateDevice");

  // ---- can we do shader stereo? (buffer device address + int64) ----
  VkPhysicalDeviceProperties props{};
  inst->d.GetPhysicalDeviceProperties(phys, &props);
  uint32_t api = std::min(props.apiVersion, inst->apiVersion);
  bool supported = false, vtxStores = false;
  auto gpf2 = inst->d.GetPhysicalDeviceFeatures2 ? inst->d.GetPhysicalDeviceFeatures2
                                                 : inst->d.GetPhysicalDeviceFeatures2KHR;
  if (gpf2) {
    VkPhysicalDeviceBufferDeviceAddressFeatures bda{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES};
    VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &bda};
    gpf2(phys, &f2);
    supported = bda.bufferDeviceAddress && f2.features.shaderInt64;
    vtxStores = f2.features.vertexPipelineStoresAndAtomics;
  }
  // Proton (DXVK / VKD3D-Proton) always uses Vulkan 1.3. For 1.0 apps BDA would need extra
  // instance extensions, so only Vulkan >= 1.1 is handled (NV3D_LEGACY=1 forces it).
  const char* legacy = getenv("NV3D_LEGACY");
  bool apiOk = api >= VK_API_VERSION_1_1 || (legacy && legacy[0] == '1');
  bool wantStereo = Cfg().patchShaders && supported && apiOk;
  // depth mode: patched shaders store projection samples (vertex-stage stores) and the eyes are
  // built by compute shaders (SPIR-V 1.5: Vulkan 1.2)
  // (replay with replay_2d_frames = hybrid runs the same machinery for the frames it cannot repeat)
  const bool depthLike = Cfg().mode == 2 || Cfg().mode == 3 || ReplayHybridCfg();  // depth / hybrid
  bool wantDepth = wantStereo && depthLike && vtxStores && api >= VK_API_VERSION_1_2;
  if (wantStereo && depthLike && !wantDepth)
    Log(0, Cfg().mode == 1 ? "replay_2d_frames = hybrid needs Vulkan 1.2 and vertexPipelineStoresAndAtomics: "
                             "frames that cannot be replayed go as alternate L/R%s"
                           : "%s mode needs Vulkan 1.2 and vertexPipelineStoresAndAtomics: using alternate",
        Cfg().mode == 1 ? "" : ModeName(Cfg().mode));

  VkDeviceCreateInfo ci = *pci;
  std::vector<const char*> exts;
  for (uint32_t i = 0; i < pci->enabledExtensionCount; ++i) {
    bool always = false;
    for (const char* h : kAlwaysHidden) always |= !strcmp(h, pci->ppEnabledExtensionNames[i]);
    if (always && !Cfg().passthrough) {
      Log(1, "not enabling %s (incompatible with the stereo swapchain)", pci->ppEnabledExtensionNames[i]);
      continue;
    }
    exts.push_back(pci->ppEnabledExtensionNames[i]);
  }
  ci.enabledExtensionCount = uint32_t(exts.size());
  ci.ppEnabledExtensionNames = exts.data();
  VkPhysicalDeviceFeatures featCopy{};
  VkPhysicalDeviceBufferDeviceAddressFeatures ourBda{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES};
  if (wantStereo) {
    if (api < VK_API_VERSION_1_2) {
      bool have = false;
      for (const char* e : exts) have |= !strcmp(e, "VK_KHR_buffer_device_address");
      if (!have) exts.push_back("VK_KHR_buffer_device_address");
      ci.enabledExtensionCount = uint32_t(exts.size());
      ci.ppEnabledExtensionNames = exts.data();
    }
    bool haveBda = false, haveI64 = false;
    for (auto* p = (VkBaseOutStructure*)ci.pNext; p; p = p->pNext) {
      switch (p->sType) {
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES:
          ((VkPhysicalDeviceVulkan12Features*)p)->bufferDeviceAddress = VK_TRUE;
          haveBda = true;
          break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES:
          ((VkPhysicalDeviceBufferDeviceAddressFeatures*)p)->bufferDeviceAddress = VK_TRUE;
          haveBda = true;
          break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2:
          ((VkPhysicalDeviceFeatures2*)p)->features.shaderInt64 = VK_TRUE;
          if (wantDepth) ((VkPhysicalDeviceFeatures2*)p)->features.vertexPipelineStoresAndAtomics = VK_TRUE;
          haveI64 = true;
          break;
        default: break;
      }
    }
    if (!haveI64) {
      if (ci.pEnabledFeatures) featCopy = *ci.pEnabledFeatures;
      featCopy.shaderInt64 = VK_TRUE;
      if (wantDepth) featCopy.vertexPipelineStoresAndAtomics = VK_TRUE;
      ci.pEnabledFeatures = &featCopy;
    }
    if (!haveBda) {
      ourBda.bufferDeviceAddress = VK_TRUE;
      ourBda.pNext = (void*)ci.pNext;
      ci.pNext = &ourBda;
    }
  } else {
    Log(0, "shader stereo NOT available (bda+int64 supported=%d, api>=1.1=%d, patch=%d)",
        supported, apiOk, Cfg().patchShaders);
  }

  // ---- presenter: one extra queue in the graphics family (its own GPU channel, so flips are
  //      never stuck behind the game's rendering) + present id / present wait for timing ----
  uint32_t qfCount = 0;
  inst->d.GetPhysicalDeviceQueueFamilyProperties(phys, &qfCount, nullptr);
  std::vector<VkQueueFamilyProperties> qf(qfCount);
  inst->d.GetPhysicalDeviceQueueFamilyProperties(phys, &qfCount, qf.data());
  std::vector<VkDeviceQueueCreateInfo> qcis(pci->pQueueCreateInfos, pci->pQueueCreateInfos + pci->queueCreateInfoCount);
  std::vector<float> prios;
  uint32_t gfxFam = UINT32_MAX;
  int32_t presIdx = -1;
  for (auto& q : qcis) {
    if (q.queueFamilyIndex < qfCount && (qf[q.queueFamilyIndex].queueFlags & VK_QUEUE_GRAPHICS_BIT)) {
      gfxFam = q.queueFamilyIndex;
      if (!Cfg().passthrough && q.flags == 0 && q.queueCount < qf[gfxFam].queueCount && !getenv("NV3D_SHARED_QUEUE")) {
        prios.assign(q.pQueuePriorities, q.pQueuePriorities + q.queueCount);
        prios.push_back(1.0f);
        presIdx = int32_t(q.queueCount);
        q.queueCount += 1;
        q.pQueuePriorities = prios.data();
        ci.pQueueCreateInfos = qcis.data();
      }
      break;
    }
  }
  bool wantSwapchain = false;
  for (const char* e : exts) wantSwapchain |= !strcmp(e, "VK_KHR_swapchain");
  // live streaming: the stereo pairs go to gamestreamd in exportable VRAM buffers
  bool streamExt = false, streamDedicated = false;
  if (wantSwapchain && Cfg().stream && !Cfg().passthrough && api >= VK_API_VERSION_1_1) {
    auto gebp = (PFN_vkGetPhysicalDeviceExternalBufferProperties)inst->gipa(
        inst->instance, "vkGetPhysicalDeviceExternalBufferProperties");
    uint32_t n = 0;
    inst->d.EnumerateDeviceExtensionProperties(phys, nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> av(n);
    inst->d.EnumerateDeviceExtensionProperties(phys, nullptr, &n, av.data());
    bool has = false;
    for (auto& e : av) has |= !strcmp(e.extensionName, "VK_KHR_external_memory_fd");
    if (has && gebp) {
      VkPhysicalDeviceExternalBufferInfo ebi{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO};
      ebi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
      ebi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
      VkExternalBufferProperties ebp{VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES};
      gebp(phys, &ebi, &ebp);
      const auto f = ebp.externalMemoryProperties.externalMemoryFeatures;
      streamExt = (f & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT) != 0;
      streamDedicated = (f & VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT) != 0;
    }
    if (streamExt) {
      bool have = false;
      for (const char* e : exts) have |= !strcmp(e, "VK_KHR_external_memory_fd");
      if (!have) exts.push_back("VK_KHR_external_memory_fd");
    }
  }
  // replay_skip_shadows: VK_EXT_conditional_rendering (the second eye skips the shadow passes)
  VkPhysicalDeviceConditionalRenderingFeaturesEXT crF{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CONDITIONAL_RENDERING_FEATURES_EXT};
  bool ssWant = false;
  if (wantStereo && Cfg().mode == 1 && Cfg().replaySkipShadows && !Cfg().passthrough && gpf2) {
    uint32_t n = 0;
    inst->d.EnumerateDeviceExtensionProperties(phys, nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> av(n);
    inst->d.EnumerateDeviceExtensionProperties(phys, nullptr, &n, av.data());
    bool has = false;
    for (auto& e : av) has |= !strcmp(e.extensionName, "VK_EXT_conditional_rendering");
    if (has) {
      VkPhysicalDeviceConditionalRenderingFeaturesEXT q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CONDITIONAL_RENDERING_FEATURES_EXT};
      VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &q};
      gpf2(phys, &f2);
      has = q.conditionalRendering;
    }
    if (!has) {
      Log(0, "replay_skip_shadows: the GPU has no VK_EXT_conditional_rendering, not used");
    } else {
      ssWant = true;
      bool haveExt = false, haveF = false;
      for (const char* e : exts) haveExt |= !strcmp(e, "VK_EXT_conditional_rendering");
      if (!haveExt) exts.push_back("VK_EXT_conditional_rendering");
      for (auto* p = (VkBaseOutStructure*)ci.pNext; p; p = p->pNext)
        if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CONDITIONAL_RENDERING_FEATURES_EXT) {
          ((VkPhysicalDeviceConditionalRenderingFeaturesEXT*)p)->conditionalRendering = VK_TRUE;
          haveF = true;
        }
      if (!haveF) {
        crF.conditionalRendering = VK_TRUE;
        crF.pNext = (void*)ci.pNext;
        ci.pNext = &crF;
      }
      ci.enabledExtensionCount = uint32_t(exts.size());
      ci.ppEnabledExtensionNames = exts.data();
    }
  }
  VkPhysicalDevicePresentIdFeaturesKHR pidF{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR};
  VkPhysicalDevicePresentWaitFeaturesKHR pwF{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR};
  bool presentWait = false;
  if (wantSwapchain && !Cfg().passthrough && gpf2 && inst->apiVersion >= VK_API_VERSION_1_1 &&
      !getenv("NV3D_NO_PRESENT_WAIT")) {
    uint32_t n = 0;
    inst->d.EnumerateDeviceExtensionProperties(phys, nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> av(n);
    inst->d.EnumerateDeviceExtensionProperties(phys, nullptr, &n, av.data());
    bool hasId = false, hasWait = false;
    for (auto& e : av) {
      hasId |= !strcmp(e.extensionName, "VK_KHR_present_id");
      hasWait |= !strcmp(e.extensionName, "VK_KHR_present_wait");
    }
    if (hasId && hasWait) {
      VkPhysicalDevicePresentWaitFeaturesKHR qw{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR};
      VkPhysicalDevicePresentIdFeaturesKHR qi{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR, &qw};
      VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &qi};
      gpf2(phys, &f2);
      presentWait = qi.presentId && qw.presentWait;
    }
    if (presentWait) {
      for (const char* want : {"VK_KHR_present_id", "VK_KHR_present_wait"}) {
        bool have = false;
        for (const char* e : exts) have |= !strcmp(e, want);
        if (!have) exts.push_back(want);
      }
      bool haveId = false, haveWait = false;  // the app may already chain these structs
      for (auto* p = (VkBaseOutStructure*)ci.pNext; p; p = p->pNext) {
        if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR) {
          ((VkPhysicalDevicePresentIdFeaturesKHR*)p)->presentId = VK_TRUE;
          haveId = true;
        } else if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR) {
          ((VkPhysicalDevicePresentWaitFeaturesKHR*)p)->presentWait = VK_TRUE;
          haveWait = true;
        }
      }
      if (!haveId) {
        pidF.presentId = VK_TRUE;
        pidF.pNext = (void*)ci.pNext;
        ci.pNext = &pidF;
      }
      if (!haveWait) {
        pwF.presentWait = VK_TRUE;
        pwF.pNext = (void*)ci.pNext;
        ci.pNext = &pwF;
      }
    }
  }
  ci.enabledExtensionCount = uint32_t(exts.size());
  ci.ppEnabledExtensionNames = exts.data();

  VkResult r = create(phys, &ci, alloc, pDevice);
  if (r != VK_SUCCESS && (presentWait || presIdx >= 0)) {
    Log(0, "device creation with the presenter queue / present wait failed (%d), retrying without", r);
    presentWait = false;
    presIdx = -1;
    VkDeviceCreateInfo ci2 = ci;
    ci2.pQueueCreateInfos = pci->pQueueCreateInfos;
    std::vector<const char*> e2;
    for (const char* e : exts)
      if (strcmp(e, "VK_KHR_present_id") && strcmp(e, "VK_KHR_present_wait")) e2.push_back(e);
    ci2.enabledExtensionCount = uint32_t(e2.size());
    ci2.ppEnabledExtensionNames = e2.data();
    // drop our feature structs (they are at the front of the chain)
    while (ci2.pNext && (ci2.pNext == &pidF || ci2.pNext == &pwF)) ci2.pNext = ((VkBaseInStructure*)ci2.pNext)->pNext;
    r = create(phys, &ci2, alloc, pDevice);
  }
  if (r != VK_SUCCESS) return r;

  auto* dd = new DeviceData();
  dd->device = *pDevice;
  dd->phys = phys;
  dd->inst = inst;
  dd->setLoaderData = setLoaderData;
  dd->apiVersion = api;
  dd->d.GetDeviceProcAddr = gdpa;
#define LOAD(n) dd->d.n = (PFN_vk##n)gdpa(*pDevice, "vk" #n);
  DEV_FUNCS(LOAD)
#undef LOAD
  inst->d.GetPhysicalDeviceMemoryProperties(phys, &dd->memProps);
  dd->ssClearDS = (PFN_vkCmdClearDepthStencilImage)gdpa(*pDevice, "vkCmdClearDepthStencilImage");
  QcLoad(dd);
  dd->getSemValue = (PFN_vkGetSemaphoreCounterValue)gdpa(*pDevice, "vkGetSemaphoreCounterValue");
  if (!dd->getSemValue) dd->getSemValue = (PFN_vkGetSemaphoreCounterValue)gdpa(*pDevice, "vkGetSemaphoreCounterValueKHR");
  if (ssWant) {
    dd->ssBeginCond = (PFN_vkCmdBeginConditionalRenderingEXT)gdpa(*pDevice, "vkCmdBeginConditionalRenderingEXT");
    dd->ssEndCond = (PFN_vkCmdEndConditionalRenderingEXT)gdpa(*pDevice, "vkCmdEndConditionalRenderingEXT");
    dd->ssClearAtt = (PFN_vkCmdClearAttachments)gdpa(*pDevice, "vkCmdClearAttachments");
    dd->ssWant = dd->ssBeginCond && dd->ssEndCond && dd->ssClearAtt && dd->ssClearDS;
  }
  if (streamExt) {
    dd->getMemoryFd = (PFN_vkGetMemoryFdKHR)gdpa(*pDevice, "vkGetMemoryFdKHR");
    dd->streamOk = dd->getMemoryFd != nullptr;
    dd->streamDedicated = streamDedicated;
    auto gpp2 = (PFN_vkGetPhysicalDeviceProperties2)inst->gipa(inst->instance, "vkGetPhysicalDeviceProperties2");
    if (gpp2) {
      VkPhysicalDeviceIDProperties idp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
      VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &idp};
      gpp2(phys, &p2);
      memcpy(dd->streamUuid, idp.deviceUUID, 16);
      dd->streamHasUuid = true;
    }
  }

  dd->gfxFamily = gfxFam;
  {  // the shader stages that read params.flags (the patched vertex / geometry / tessellation shaders)
    const VkPhysicalDeviceFeatures* f = pci->pEnabledFeatures;
    for (auto* n = (const VkBaseInStructure*)pci->pNext; n && !f; n = n->pNext)
      if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2) f = &((const VkPhysicalDeviceFeatures2*)n)->features;
    dd->flagReaders = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT;
    if (f && f->geometryShader) dd->flagReaders |= VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT;
    if (f && f->tessellationShader)
      dd->flagReaders |=
          VK_PIPELINE_STAGE_TESSELLATION_CONTROL_SHADER_BIT | VK_PIPELINE_STAGE_TESSELLATION_EVALUATION_SHADER_BIT;
  }
  dd->presentWait = presentWait && dd->d.WaitForPresentKHR;
  if (presIdx >= 0) {
    VkQueue q = VK_NULL_HANDLE;
    dd->d.GetDeviceQueue(*pDevice, gfxFam, uint32_t(presIdx), &q);
    if (q) {
      if (setLoaderData) setLoaderData(*pDevice, q);
      else *(void**)q = *(void**)*pDevice;
      dd->presQueue = q;
      dd->presQueueIndex = presIdx;
      GetQueueInfo(dd, q)->family = gfxFam;
    }
  }
  if (!Cfg().passthrough)
    Log(1, "presenter queue: %s, present wait: %s", dd->presQueue ? "own queue" : "shared with the game (less robust)",
        dd->presentWait ? "yes (exact eye sync)" : "no (eye sync from vsync timing)");

  if (wantStereo) {
    dd->depthMode = wantDepth;
    dd->hybrid = wantDepth && (Cfg().mode == 3 || Cfg().mode == 1);  // (replay: while switched to hybrid)
    dd->replayHybrid = wantDepth && Cfg().mode == 1;
    dd->canCalib = wantDepth;
    dd->stereoShaders = CreateParamBuffer(dd);
    dd->ssOn = dd->ssWant && dd->stereoShaders && dd->paramMap;
    if (dd->ssOn) Log(1, "replay_skip_shadows: the second eye reuses the first eye's shadow maps (experimental)");
    // fix_shadows: screen-space rebuilds corrected in every game (the pattern is specific); shadow
    // maps left unshifted by their 16-bit depth format only in Unreal Engine games (or fix_shadows = 1)
    dd->screenFix = dd->stereoShaders && Cfg().fixShadows != 0;
    dd->unshiftD16 = dd->screenFix && (Cfg().fixShadows == 1 || IsUnrealGame());
    if (dd->unshiftD16) Log(1, "fix_shadows: Unreal Engine shadow maps (16-bit depth) without stereo shift");
    bool replay = dd->stereoShaders && Cfg().mode == 1;
    // replay starts after a warm-up in alternate: games that would hang at start in replay
    // (intros, shader compilation, loading screens that wait for the GPU) get going first
    dd->warmupPending = replay && Cfg().replayWarmup > 0;
    dd->replay = replay && !dd->warmupPending;
    if (dd->replay) dd->replaySince = Clock::now();
    if (!dd->stereoShaders) { Log(0, "failed to create stereo parameter buffer"); dd->depthMode = false; }
    if (dd->depthMode && !InitDepthMode(dd)) {
      Log(0, dd->replayHybrid ? "replay_fallback = hybrid: depth setup failed, replay without the hybrid fallback"
                              : "depth mode: setup failed, using alternate");
      dd->depthMode = false;
      dd->replayHybrid = false;
      dd->hybrid = false;
    }
    dd->depthArmed = dd->depthMode;
    if (dd->replayHybrid) dd->depthMode = false;  // (runs only while switched to hybrid)
  }
  Log(1, "device '%s' api %u.%u: shader stereo %s, mode %s, param @0x%llx", props.deviceName,
      VK_API_VERSION_MAJOR(api), VK_API_VERSION_MINOR(api), dd->stereoShaders ? "ON" : "OFF",
      dd->hybrid && !dd->replayHybrid ? "hybrid (alternate L/R frames, the other eye of each frame rebuilt from its depth)"
      : dd->depthMode ? "depth (both eyes from each game frame + its depth buffer)"
      : dd->replay ? (dd->replayHybrid ? "replay (both eyes every frame; hybrid for a while when many frames "
                                         "cannot be replayed)"
                                       : "replay (both eyes every frame)")
      : dd->warmupPending ? (dd->replayHybrid ? "replay (after a warm-up in alternate; hybrid for a while when many "
                                                "frames cannot be replayed)"
                                              : "replay (after a warm-up in alternate)")
      : "alternate (L/R frames)",
      (unsigned long long)dd->paramAddr);

  if (!Cfg().passthrough) dd->watchdog = std::thread(WatchdogMain, dd);
  std::lock_guard<std::mutex> l(g_lock);
  g_devByKey[Key(*pDevice)] = dd;
  return VK_SUCCESS;
}

struct Swapchain;
void StopPresenter(DeviceData* dd, Swapchain* sc);
struct Recorder;
void DestroyRecorder(Recorder* r);
void StartStreamer(DeviceData* dd);  // live streaming (stream.inc)
void StopStreamer(DeviceData* dd);
Recorder* CreateRecorder(DeviceData* dd, Swapchain* sc);

VKAPI_ATTR void VKAPI_CALL hook_DestroyDevice(VkDevice device, const VkAllocationCallbacks* a) {
  DeviceData* dd = Dev(device);
  if (!dd) return;
  StopStreamer(dd);
  dd->stopWatchdog = true;
  if (dd->watchdog.joinable()) dd->watchdog.join();
  if (!dd->secPools.empty()) {  // (a device that renders without presenting: its parameter updates)
    dd->d.DeviceWaitIdle(device);
    for (auto& kv : dd->secPools)
      if (kv.second) dd->d.DestroyCommandPool(device, kv.second, nullptr);
    dd->secPools.clear();
    dd->secCbs.clear();
  }
  if (dd->qcOk) {  // replay: the copies of the occlusion query results
    dd->d.DeviceWaitIdle(device);
    for (auto& s : dd->qcSlots) {
      if (s.ev) dd->qcDestroyEvent(device, s.ev, nullptr);
      if (s.buf) dd->d.DestroyBuffer(device, s.buf, nullptr);
      if (s.mem) dd->d.FreeMemory(device, s.mem, nullptr);
      s = DeviceData::QcSlot{};
    }
  }
  {  // swapchains the app did not destroy: stop their presenter threads
    std::lock_guard<std::mutex> l(dd->swapLock);
    for (auto& kv : dd->swapchains) {
      DestroyRecorder(kv.second->rec);
      kv.second->rec = nullptr;
      StopPresenter(dd, kv.second);
    }
  }
  {
    std::lock_guard<std::mutex> l(dd->shaderLock);
    for (auto& m : dd->modules)
      for (auto& v : m.second.variants)
        if (v.patched) dd->d.DestroyShaderModule(device, v.patched, nullptr);
    dd->modules.clear();
  }
  if (dd->outSurface) dd->inst->d.DestroySurfaceKHR(dd->inst->instance, dd->outSurface, nullptr);
  if (dd->out) DestroyOutputWindow(dd->out);
  DestroyDepthMode(dd);
  if (dd->paramBuf) dd->d.DestroyBuffer(device, dd->paramBuf, nullptr);
  if (dd->paramMem) dd->d.FreeMemory(device, dd->paramMem, nullptr);
  dd->d.DestroyDevice(device, a);
  bool last;
  {
    std::lock_guard<std::mutex> l(g_lock);
    g_devByKey.erase(Key(device));
    last = g_devByKey.empty();
  }
  delete dd;
  if (last) SyncStop();
}

void RegisterQueue(DeviceData* dd, VkQueue q, uint32_t family) {
  QueueInfo* qi = GetQueueInfo(dd, q);
  qi->family = family;
  if (family == dd->gfxFamily && !dd->gfxQueue) dd->gfxQueue = q;
}

VKAPI_ATTR void VKAPI_CALL hook_GetDeviceQueue(VkDevice device, uint32_t family, uint32_t index, VkQueue* q) {
  DeviceData* dd = Dev(device);
  dd->d.GetDeviceQueue(device, family, index, q);
  if (*q) RegisterQueue(dd, *q, family);
}
VKAPI_ATTR void VKAPI_CALL hook_GetDeviceQueue2(VkDevice device, const VkDeviceQueueInfo2* info, VkQueue* q) {
  DeviceData* dd = Dev(device);
  dd->d.GetDeviceQueue2(device, info, q);
  if (*q) RegisterQueue(dd, *q, info->queueFamilyIndex);
}

// ------------------------------------------------------------------------------------
// Queue ops. In replay mode the frame's command buffers are recorded and the timeline
// signals / fences of the present queue are held back until the right-eye replay is done.
// ------------------------------------------------------------------------------------
bool IsTimeline(DeviceData* dd, VkSemaphore sem) {
  std::lock_guard<std::mutex> l(dd->semLock);
  return dd->timelineSems.count(sem) != 0;
}

// caller holds dd->recLock and the queue lock of q
void ReleaseHeldLocked(DeviceData* dd, VkQueue q) {
  if (dd->heldTimeline.empty() && dd->heldFences.empty()) return;
  std::vector<VkSemaphore> sems;
  std::vector<uint64_t> vals;
  for (auto& kv : dd->heldTimeline) { sems.push_back(kv.first); vals.push_back(kv.second); }
  VkTimelineSemaphoreSubmitInfo tl{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
  tl.signalSemaphoreValueCount = uint32_t(vals.size());
  tl.pSignalSemaphoreValues = vals.data();
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, sems.empty() ? nullptr : &tl};
  si.signalSemaphoreCount = uint32_t(sems.size());
  si.pSignalSemaphores = sems.data();
  size_t fi = 0;
  VkFence f0 = dd->heldFences.empty() ? VK_NULL_HANDLE : dd->heldFences[fi++];
  dd->d.QueueSubmit(q, 1, &si, f0);
  for (; fi < dd->heldFences.size(); ++fi) {
    VkSubmitInfo e{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    dd->d.QueueSubmit(q, 1, &e, dd->heldFences[fi]);
  }
  dd->heldTimeline.clear();
  dd->heldFences.clear();
}

// The app needs a held signal before the frame is complete: no replay for this frame.
// caller holds dd->recLock (not the queue lock)
inline uint64_t NowNs() {
  return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count());
}
void AbortReplayLocked(DeviceData* dd, const char* why) {
  if (!dd->recMono) {
    dd->recMono = true;
    ++dd->monoFrames;
    dd->lastAbortPresent = dd->presentCount.load();
    dd->lastAbortNs = NowNs();
    const uint32_t fs = dd->frameSubmits.load();
    dd->subsAborted += fs;
    dd->cbsAborted += dd->recCbs.size();
    dd->subsAbortMax = std::max(dd->subsAbortMax, fs);
    for (int i = 0; i < 10; ++i)
      if (!dd->abortWhy[i] || !strcmp(dd->abortWhy[i], why)) {
        dd->abortWhy[i] = why;
        ++dd->abortCount[i];
        break;
      }
    Log(2, "replay skipped this frame: %s", why);
  }
  dd->recCbs.clear();
  dd->recGroups.clear();
  if (dd->gfxQueue) {
    std::lock_guard<std::mutex> l(GetQueueInfo(dd, dd->gfxQueue)->m);
    ReleaseHeldLocked(dd, dd->gfxQueue);
  }
}

bool HeldLocked(DeviceData* dd, VkSemaphore sem, uint64_t value) {
  auto it = dd->heldTimeline.find(sem);
  if (it == dd->heldTimeline.end() || value > it->second) return false;
  // (a value the semaphore has already reached, from an earlier frame, is not held)
  uint64_t cur = 0;
  if (dd->getSemValue && dd->getSemValue(dd->device, sem, &cur) == VK_SUCCESS && cur >= value) return false;
  return true;
}
// the shadow semaphore of a held one, created on first use (caller holds recLock)
VkSemaphore ShadowSemLocked(DeviceData* dd, VkSemaphore sem) {
  auto& sh = dd->shadowSems[sem];
  if (!sh.sem) {
    VkSemaphoreTypeCreateInfo tci{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    tci.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    VkSemaphoreCreateInfo ci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &tci};
    if (dd->d.CreateSemaphore(dd->device, &ci, nullptr, &sh.sem) != VK_SUCCESS) sh.sem = VK_NULL_HANDLE;
  }
  return sh.sem;
}
// a wait on a held value that our shadow semaphore will reach: wait for the shadow instead
bool RedirectableLocked(DeviceData* dd, VkSemaphore sem, uint64_t value) {
  auto it = dd->shadowSems.find(sem);
  return it != dd->shadowSems.end() && it->second.sem && value <= it->second.max;
}
bool WaitsOnHeldLocked(DeviceData* dd, uint32_t n, const VkSubmitInfo* s) {
  if (dd->heldTimeline.empty()) return false;
  for (uint32_t i = 0; i < n; ++i) {
    const VkTimelineSemaphoreSubmitInfo* tl = nullptr;
    for (auto* p = (const VkBaseInStructure*)s[i].pNext; p; p = p->pNext)
      if (p->sType == VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO) tl = (const VkTimelineSemaphoreSubmitInfo*)p;
    if (!tl || !tl->pWaitSemaphoreValues) continue;
    for (uint32_t w = 0; w < s[i].waitSemaphoreCount && w < tl->waitSemaphoreValueCount; ++w)
      if (HeldLocked(dd, s[i].pWaitSemaphores[w], tl->pWaitSemaphoreValues[w])) return true;
  }
  return false;
}
bool WaitsOnHeldLocked(DeviceData* dd, uint32_t n, const VkSubmitInfo2* s) {
  if (dd->heldTimeline.empty()) return false;
  for (uint32_t i = 0; i < n; ++i)
    for (uint32_t w = 0; w < s[i].waitSemaphoreInfoCount; ++w)
      if (HeldLocked(dd, s[i].pWaitSemaphoreInfos[w].semaphore, s[i].pWaitSemaphoreInfos[w].value)) return true;
  return false;
}

// Replay records the queue that draws the game. Usually the first queue of the graphics family, but
// D3D12 games on VKD3D-Proton (Forza Horizon 4) draw on another queue of that family and present
// from yet another: nothing was recorded and no frame could be replayed. The queue with most of the
// game's command buffers becomes the recorded one (checked at the presents).
std::mutex g_mqLock;
std::unordered_map<DeviceData*, std::unordered_map<VkQueue, uint64_t>> g_mqCbs;
void NoteQueueCbs(DeviceData* dd, VkQueue q, uint32_t cbs) {
  if (!cbs || !dd->replay || !Cfg().replayAnyQueue) return;
  if (GetQueueInfo(dd, q)->family != dd->gfxFamily) return;
  std::lock_guard<std::mutex> l(g_mqLock);
  g_mqCbs[dd][q] += cbs;
}
// at a present (caller holds recLock): switch to the busiest graphics queue if it is not the recorded one
bool MaybeSwitchGfxQueueLocked(DeviceData* dd) {
  if (!Cfg().replayAnyQueue) return false;
  std::lock_guard<std::mutex> l(g_mqLock);
  auto& m = g_mqCbs[dd];
  uint64_t total = 0, best = 0, cur = 0;
  VkQueue bq = VK_NULL_HANDLE;
  for (auto& [q, n] : m) {
    total += n;
    if (n > best) best = n, bq = q;
    if (q == dd->gfxQueue) cur = n;
  }
  if (total < 600) return false;  // (a few seconds of submissions)
  m.clear();
  if (!bq || bq == dd->gfxQueue || best < 2 * cur + 50) return false;
  Log(1, "replay: the game draws on another graphics queue (%p, %u%% of its command buffers): recording that one",
      (void*)bq, unsigned(best * 100 / total));
  dd->gfxQueue = bq;
  return true;
}

bool RecordingQueue(DeviceData* dd, VkQueue q) {
  return dd->replay && q == dd->gfxQueue && dd->swapCount.load() > 0;
}

// replay: a submission of the game (any queue)
inline void NoteSubmitTime(DeviceData* dd) {
  const uint64_t now = NowNs(), prev = dd->lastSubmitNs.exchange(now);
  ++dd->frameSubmits;
  // only pauses inside a frame: not across the present (the fps limiter / vsync wait) nor one
  // that ended because a replay was given up (that pause was the block itself). Counting those
  // made the usual pause grow after every skip until the quick block check never fired, and
  // each later block cost 1.5 frames (EDF 6: acid spit and explosions)
  if (dd->lastPresentNs.load() > prev || dd->lastAbortNs.load() > prev) return;
  if (prev && now > prev && now - prev > dd->frameMaxGapNs.load()) dd->frameMaxGapNs = now - prev;
}
// replay: the game's submissions not finished yet (caller holds recLock)
uint32_t InFlightLocked(DeviceData* dd) {
  while (!dd->inFlight.empty() && dd->getSemValue) {
    uint64_t v = 0;
    if (dd->getSemValue(dd->device, dd->inFlight.front().first, &v) != VK_SUCCESS) break;
    if (v < dd->inFlight.front().second) break;
    dd->inFlight.pop_front();
  }
  if (dd->inFlight.size() > 4096) dd->inFlight.clear();  // (something is off: start again)
  return uint32_t(dd->inFlight.size());
}
// a submission signals a timeline semaphore (DXVK: one per command list)
void NoteInFlightLocked(DeviceData* dd, VkSemaphore sem, uint64_t v) {
  if (IsTimeline(dd, sem) && v) dd->inFlight.emplace_back(sem, v);
}
// near DXVK's limit: give up this frame's replay now (caller holds recLock)
void CheckQueueCapLocked(DeviceData* dd) {
  if (!dd->queueCap || dd->recMono) return;
  // (no block for a while: maybe the limit learnt was low; probe a little higher)
  if (Clock::now() - dd->capSetAt > std::chrono::seconds(30)) {
    dd->queueCap += 2;
    dd->capSetAt = Clock::now();
  }
  if (InFlightLocked(dd) + 2 >= dd->queueCap) {
    AbortReplayLocked(dd, "DXVK's queue of command lists was nearly full (frame given up before it blocked)");
    ++dd->capAborts;
  }
}

void UpdateParams(DeviceData* dd, VkCommandBuffer cb, float k, int cond = -1);
// a device without a swapchain, while another device presents in alternate mode: the command buffer
// that sets its stereo parameters to the presenting device's next eye, once per presented frame
// (prepended to its first submission after that present). Recorded once per value, reused.
VkCommandBuffer SecondaryParamCb(DeviceData* dd, VkQueue q) {
  const uint64_t seq = g_secSeq.load();
  if (!seq || dd->swapCount.load() || !dd->stereoShaders || dd->replay || dd->depthMode || !dd->paramBuf) return VK_NULL_HANDLE;
  std::lock_guard<std::mutex> l(dd->secLock);
  ++g_secSubmits;
  if (dd->secApplied == seq && !Cfg().secFrames) return VK_NULL_HANDLE;  // (more submissions before the next present: the same frame)
  if (!dd->secApplied) Log(1, "this device presents nothing: each of its frames is drawn for the next eye, and the "
                              "presenting device shows it in that eye");
  else if (seq > dd->secApplied + 1) g_secMissed += uint32_t(seq - dd->secApplied - 1);
  ++g_secApplied;
  dd->secApplied = seq;
  const uint32_t fam = GetQueueInfo(dd, q)->family;
  if (fam == UINT32_MAX) return VK_NULL_HANDLE;
  // (the submissions between two presents make one frame: drawn for the next eye; the presenting
  // device shows its image in that eye. OutRun's menus send two submissions per frame.)
  const uint64_t f = ++g_secFrames;
  g_secRight = (f & 1) != 0;
  if (Cfg().secFrames) {
    std::lock_guard<std::mutex> ql(g_secQLock);
    g_secQueue.push_back((f & 1) != 0);
    while (g_secQueue.size() > 4) {  // the presenting device fell behind: keep the newest frames
      g_secQueue.pop_front();
      ++g_secQDropped;
    }
  }
  g_secLastNs = NowNs();
  float k = EyeK(f), conv = Cfg().convergence;
  uint32_t kb;
  memcpy(&kb, &k, 4);
  uint32_t cb32;
  memcpy(&cb32, &conv, 4);
  auto key = std::make_tuple(fam, kb, cb32);
  auto it = dd->secCbs.find(key);
  if (it != dd->secCbs.end()) return it->second;
  VkCommandPool& pool = dd->secPools[fam];
  if (!pool) {
    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.queueFamilyIndex = fam;
    if (dd->d.CreateCommandPool(dd->device, &pci, nullptr, &pool) != VK_SUCCESS) { pool = VK_NULL_HANDLE; return VK_NULL_HANDLE; }
  }
  VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  ai.commandPool = pool;
  ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  ai.commandBufferCount = 1;
  VkCommandBuffer cb = VK_NULL_HANDLE;
  if (dd->d.AllocateCommandBuffers(dd->device, &ai, &cb) != VK_SUCCESS) return VK_NULL_HANDLE;
  if (dd->setLoaderData) dd->setLoaderData(dd->device, cb);
  else *(void**)cb = *(void**)dd->device;
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT;
  dd->d.BeginCommandBuffer(cb, &bi);
  UpdateParams(dd, cb, k);
  dd->d.EndCommandBuffer(cb);
  dd->secCbs[key] = cb;
  return cb;
}

VKAPI_ATTR VkResult VKAPI_CALL hook_QueueSubmit(VkQueue q, uint32_t n, const VkSubmitInfo* s, VkFence f) {
  DeviceData* dd = Dev(q);
  if (g_secTrace.load() > 0 && n) {
    uint32_t cbs = 0, w = 0, sg = 0;
    for (uint32_t i = 0; i < n; ++i) { cbs += s[i].commandBufferCount; w += s[i].waitSemaphoreCount; sg += s[i].signalSemaphoreCount; }
    SecTrace(dd->swapCount.load() ? "A submit  (n cbs waits signals fence):" : "B submit  (n cbs waits signals fence):",
             int(n), int(cbs), int(w), int(sg), f ? 1 : 0);
  }
  std::vector<VkSubmitInfo> defSi;
  std::vector<std::vector<VkCommandBuffer>> defCbv;
  if (n && Cfg().copyDeferred && (dd->depthMode || DefAny(dd)) && q == dd->gfxQueue) {
    bool any = false;
    defSi.assign(s, s + n);
    defCbv.resize(n);
    for (uint32_t i = 0; i < n; ++i) {
      for (uint32_t j = 0; j < s[i].commandBufferCount; ++j) {
        if (VkCommandBuffer c = DefStep(dd, s[i].pCommandBuffers[j])) {
          defCbv[i].push_back(c);
          any = true;
        }
        defCbv[i].push_back(s[i].pCommandBuffers[j]);
      }
      defSi[i].commandBufferCount = uint32_t(defCbv[i].size());
      defSi[i].pCommandBuffers = defCbv[i].data();
    }
    if (any) s = defSi.data();
  }
  std::vector<VkSubmitInfo> secSi;
  std::vector<VkCommandBuffer> secCbv;
  if (n && g_secSeq.load()) {
    if (VkCommandBuffer pc = SecondaryParamCb(dd, q)) {
      secSi.assign(s, s + n);
      secCbv.push_back(pc);
      secCbv.insert(secCbv.end(), s[0].pCommandBuffers, s[0].pCommandBuffers + s[0].commandBufferCount);
      secSi[0].commandBufferCount = uint32_t(secCbv.size());
      secSi[0].pCommandBuffers = secCbv.data();
      s = secSi.data();
    }
    const bool drawing = dd->secApplied && !dd->swapCount.load(), presenting = dd->swapCount.load() > 0;
    if (drawing || presenting)
      for (uint32_t i = 0; i < n; ++i)
        for (auto* p = (const VkBaseInStructure*)s[i].pNext; p; p = p->pNext)
          if (p->sType == VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO) {
            auto* t = (const VkTimelineSemaphoreSubmitInfo*)p;
            if (drawing)
              for (uint32_t k = 0; k < t->signalSemaphoreValueCount; ++k) SecNoteSignal(t->pSignalSemaphoreValues[k], g_secRight.load());
            else
              for (uint32_t k = 0; k < t->waitSemaphoreValueCount; ++k) SecNoteWait(t->pWaitSemaphoreValues[k]);
          }
  }
  if (dd->replay) {
    NoteSubmitTime(dd);
    uint32_t ncb = 0;
    for (uint32_t i = 0; i < n; ++i) ncb += s[i].commandBufferCount;
    NoteQueueCbs(dd, q, ncb);
    if (dd->qcOk)
      for (uint32_t i = 0; i < n; ++i)
        for (uint32_t j = 0; j < s[i].commandBufferCount; ++j) QcNoteSubmitted(dd, s[i].pCommandBuffers[j]);
  }
  for (uint32_t i = 0; i < n; ++i) dd->work += s[i].commandBufferCount;
  if (!dd->replay) {
    if (dd->replayHybrid && dd->depthMode) {  // (replay_fallback, while in hybrid: what this frame signals)
      dd->lastSubmitNs = NowNs();
      std::lock_guard<std::mutex> hl(dd->hyLock);
      for (uint32_t i = 0; i < n; ++i)
        for (auto* p = (const VkBaseInStructure*)s[i].pNext; p; p = p->pNext)
          if (p->sType == VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO) {
            auto* t = (const VkTimelineSemaphoreSubmitInfo*)p;
            for (uint32_t k = 0; k < s[i].signalSemaphoreCount && k < t->signalSemaphoreValueCount; ++k) {
              uint64_t& m = dd->hySignals[s[i].pSignalSemaphores[k]];
              m = std::max(m, t->pSignalSemaphoreValues[k]);
            }
          }
      if (f) dd->hyFences.push_back(f);
    }
    std::lock_guard<std::mutex> l(GetQueueInfo(dd, q)->m);
    return dd->d.QueueSubmit(q, n, s, f);
  }
  std::unique_lock<std::mutex> rl(dd->recLock);
  std::vector<VkSubmitInfo> rw;
  std::vector<VkTimelineSemaphoreSubmitInfo> rwTl;
  std::vector<std::vector<VkSemaphore>> rwSems;
  if (WaitsOnHeldLocked(dd, n, s)) {
    bool all = true;  // every held wait has a shadow, and the timeline info is easy to replace
    for (uint32_t i = 0; i < n && all; ++i) {
      const auto* tl = (const VkTimelineSemaphoreSubmitInfo*)s[i].pNext;
      const bool tlFirst = tl && tl->sType == VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO && tl->pWaitSemaphoreValues;
      for (uint32_t w = 0; w < s[i].waitSemaphoreCount; ++w) {
        if (!tlFirst || w >= tl->waitSemaphoreValueCount) continue;
        const uint64_t v = tl->pWaitSemaphoreValues[w];
        if (HeldLocked(dd, s[i].pWaitSemaphores[w], v) && !RedirectableLocked(dd, s[i].pWaitSemaphores[w], v)) all = false;
      }
      bool anyHeld = false;
      if (!tlFirst) {  // (a held wait we cannot rewrite)
        const VkTimelineSemaphoreSubmitInfo* t2 = nullptr;
        for (auto* p = (const VkBaseInStructure*)s[i].pNext; p; p = p->pNext)
          if (p->sType == VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO) t2 = (const VkTimelineSemaphoreSubmitInfo*)p;
        for (uint32_t w = 0; t2 && t2->pWaitSemaphoreValues && w < s[i].waitSemaphoreCount && w < t2->waitSemaphoreValueCount; ++w)
          anyHeld |= HeldLocked(dd, s[i].pWaitSemaphores[w], t2->pWaitSemaphoreValues[w]);
        if (anyHeld) all = false;
      }
    }
    // replay_uploads = fallback: another queue (DXVK's uploads on the transfer queue) waits for this
    // frame's earlier work and then rewrites data that work used: the second eye's replay would
    // read the new data where the first eye read the old (EDF 5: pieces of buildings and ground
    // missing in the right eye). Such a frame is not replayed (replay_fallback decides how it goes).
    if (all && Cfg().replayUploadsFallback && q != dd->gfxQueue) {
      all = false;
      ++dd->uploadAborts;
    }
    if (all) {
      rw.assign(s, s + n);
      rwTl.resize(n);
      rwSems.resize(n);
      for (uint32_t i = 0; i < n; ++i) {
        const auto* tl = (const VkTimelineSemaphoreSubmitInfo*)s[i].pNext;
        if (!tl || tl->sType != VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO || !tl->pWaitSemaphoreValues) continue;
        rwSems[i].assign(s[i].pWaitSemaphores, s[i].pWaitSemaphores + s[i].waitSemaphoreCount);
        for (uint32_t w = 0; w < s[i].waitSemaphoreCount && w < tl->waitSemaphoreValueCount; ++w)
          if (HeldLocked(dd, rwSems[i][w], tl->pWaitSemaphoreValues[w])) {
            rwSems[i][w] = dd->shadowSems[rwSems[i][w]].sem;
            ++dd->waitsRedirected;
          }
        rw[i].pWaitSemaphores = rwSems[i].data();
      }
      s = rw.data();
    } else {
      AbortReplayLocked(dd, q == dd->gfxQueue ? "a submit waits on a held signal (same queue)"
                                              : "a submit on another queue (async compute / transfer) waits on a held signal");
    }
  }
  for (uint32_t i = 0; i < n; ++i) {
    const VkTimelineSemaphoreSubmitInfo* tl = nullptr;
    for (auto* p = (const VkBaseInStructure*)s[i].pNext; p; p = p->pNext)
      if (p->sType == VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO) tl = (const VkTimelineSemaphoreSubmitInfo*)p;
    for (uint32_t k = 0; k < s[i].signalSemaphoreCount; ++k)
      if (tl && tl->pSignalSemaphoreValues && k < tl->signalSemaphoreValueCount) {
        NoteInFlightLocked(dd, s[i].pSignalSemaphores[k], tl->pSignalSemaphoreValues[k]);
        break;
      }
  }
  if (RecordingQueue(dd, q)) CheckQueueCapLocked(dd);
  if (!RecordingQueue(dd, q) || dd->recMono) {
    rl.unlock();
    std::lock_guard<std::mutex> l(GetQueueInfo(dd, q)->m);
    return dd->d.QueueSubmit(q, n, s, f);
  }
  std::vector<VkSubmitInfo> si(s, s + n);
  std::vector<VkTimelineSemaphoreSubmitInfo> tls(n);
  std::vector<std::vector<VkSemaphore>> sigs(n);
  std::vector<std::vector<uint64_t>> vals(n);
  for (uint32_t i = 0; i < n; ++i) {
    dd->recCbs.insert(dd->recCbs.end(), s[i].pCommandBuffers, s[i].pCommandBuffers + s[i].commandBufferCount);
    const VkTimelineSemaphoreSubmitInfo* tl = nullptr;
    for (auto* p = (const VkBaseInStructure*)s[i].pNext; p; p = p->pNext)
      if (p->sType == VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO) tl = (const VkTimelineSemaphoreSubmitInfo*)p;
    bool changed = false;
    for (uint32_t k = 0; k < s[i].signalSemaphoreCount; ++k) {
      VkSemaphore sem = s[i].pSignalSemaphores[k];
      uint64_t v = (tl && tl->pSignalSemaphoreValues && k < tl->signalSemaphoreValueCount)
                       ? tl->pSignalSemaphoreValues[k] : 0;
      if (IsTimeline(dd, sem)) {
        uint64_t& h = dd->heldTimeline[sem];
        h = std::max(h, v);
        changed = true;
        if (dd->recGroups.empty() || dd->recGroups.back().cbEnd != dd->recCbs.size())
          dd->recGroups.push_back({dd->recCbs.size(), {}, {}});
        dd->recGroups.back().sems.push_back(sem);
        dd->recGroups.back().vals.push_back(v);
        if (VkSemaphore sh = ShadowSemLocked(dd, sem)) {  // (same value on our copy)
          auto& m = dd->shadowSems[sem].max;
          if (v > m) {
            m = v;
            sigs[i].push_back(sh);
            vals[i].push_back(v);
          }
        }
      } else {
        sigs[i].push_back(sem);
        vals[i].push_back(v);
      }
    }
    if (changed) {
      si[i].signalSemaphoreCount = uint32_t(sigs[i].size());
      si[i].pSignalSemaphores = sigs[i].data();
      if (tl) {
        tls[i] = *tl;
        tls[i].pNext = nullptr;
        tls[i].signalSemaphoreValueCount = uint32_t(vals[i].size());
        tls[i].pSignalSemaphoreValues = vals[i].data();
        si[i].pNext = &tls[i];
      }
    }
  }
  if (f) dd->heldFences.push_back(f);
  std::lock_guard<std::mutex> l(GetQueueInfo(dd, q)->m);
  return dd->d.QueueSubmit(q, n, si.data(), VK_NULL_HANDLE);
}

VkResult Submit2Common(DeviceData* dd, VkQueue q, uint32_t n, const VkSubmitInfo2* s, VkFence f,
                       PFN_vkQueueSubmit2 fn) {
  if (g_secTrace.load() > 0 && n) {
    uint32_t cbs = 0, w = 0, sg = 0;
    for (uint32_t i = 0; i < n; ++i) { cbs += s[i].commandBufferInfoCount; w += s[i].waitSemaphoreInfoCount; sg += s[i].signalSemaphoreInfoCount; }
    SecTrace(dd->swapCount.load() ? "A submit2 (n cbs waits signals fence):" : "B submit2 (n cbs waits signals fence):",
             int(n), int(cbs), int(w), int(sg), f ? 1 : 0);
  }
  std::vector<VkSubmitInfo2> defSi;
  std::vector<std::vector<VkCommandBufferSubmitInfo>> defCbv;
  if (n && Cfg().copyDeferred && (dd->depthMode || DefAny(dd)) && q == dd->gfxQueue) {
    bool any = false;
    defSi.assign(s, s + n);
    defCbv.resize(n);
    for (uint32_t i = 0; i < n; ++i) {
      for (uint32_t j = 0; j < s[i].commandBufferInfoCount; ++j) {
        if (VkCommandBuffer c = DefStep(dd, s[i].pCommandBufferInfos[j].commandBuffer)) {
          VkCommandBufferSubmitInfo ci{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
          ci.commandBuffer = c;
          ci.deviceMask = s[i].pCommandBufferInfos[j].deviceMask;
          defCbv[i].push_back(ci);
          any = true;
        }
        defCbv[i].push_back(s[i].pCommandBufferInfos[j]);
      }
      defSi[i].commandBufferInfoCount = uint32_t(defCbv[i].size());
      defSi[i].pCommandBufferInfos = defCbv[i].data();
    }
    if (any) s = defSi.data();
  }
  std::vector<VkSubmitInfo2> secSi;
  std::vector<VkCommandBufferSubmitInfo> secCbv;
  if (n && g_secSeq.load()) {
    if (VkCommandBuffer pc = SecondaryParamCb(dd, q)) {
      secSi.assign(s, s + n);
      VkCommandBufferSubmitInfo ci{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
      ci.commandBuffer = pc;
      secCbv.push_back(ci);
      secCbv.insert(secCbv.end(), s[0].pCommandBufferInfos, s[0].pCommandBufferInfos + s[0].commandBufferInfoCount);
      secSi[0].commandBufferInfoCount = uint32_t(secCbv.size());
      secSi[0].pCommandBufferInfos = secCbv.data();
      s = secSi.data();
    }
    const bool drawing = dd->secApplied && !dd->swapCount.load(), presenting = dd->swapCount.load() > 0;
    for (uint32_t i = 0; i < n && (drawing || presenting); ++i) {
      if (drawing)
        for (uint32_t k = 0; k < s[i].signalSemaphoreInfoCount; ++k) SecNoteSignal(s[i].pSignalSemaphoreInfos[k].value, g_secRight.load());
      else
        for (uint32_t k = 0; k < s[i].waitSemaphoreInfoCount; ++k) SecNoteWait(s[i].pWaitSemaphoreInfos[k].value);
    }
  }
  if (dd->replay) {
    NoteSubmitTime(dd);
    uint32_t ncb = 0;
    for (uint32_t i = 0; i < n; ++i) ncb += s[i].commandBufferInfoCount;
    NoteQueueCbs(dd, q, ncb);
    if (dd->qcOk)
      for (uint32_t i = 0; i < n; ++i)
        for (uint32_t j = 0; j < s[i].commandBufferInfoCount; ++j) QcNoteSubmitted(dd, s[i].pCommandBufferInfos[j].commandBuffer);
  }
  for (uint32_t i = 0; i < n; ++i) dd->work += s[i].commandBufferInfoCount;
  if (!dd->replay) {
    if (dd->replayHybrid && dd->depthMode) {  // (replay_fallback, while in hybrid: what this frame signals)
      dd->lastSubmitNs = NowNs();
      std::lock_guard<std::mutex> hl(dd->hyLock);
      for (uint32_t i = 0; i < n; ++i)
        for (uint32_t k = 0; k < s[i].signalSemaphoreInfoCount; ++k) {
          uint64_t& m = dd->hySignals[s[i].pSignalSemaphoreInfos[k].semaphore];
          m = std::max(m, s[i].pSignalSemaphoreInfos[k].value);
        }
      if (f) dd->hyFences.push_back(f);
    }
    std::lock_guard<std::mutex> l(GetQueueInfo(dd, q)->m);
    return fn(q, n, s, f);
  }
  std::unique_lock<std::mutex> rl(dd->recLock);
  std::vector<VkSubmitInfo2> rw;
  std::vector<std::vector<VkSemaphoreSubmitInfo>> rwWaits;
  if (WaitsOnHeldLocked(dd, n, s)) {
    bool all = true;  // every held wait has a shadow that will reach it
    for (uint32_t i = 0; i < n && all; ++i)
      for (uint32_t w = 0; w < s[i].waitSemaphoreInfoCount; ++w) {
        const auto& ws = s[i].pWaitSemaphoreInfos[w];
        if (HeldLocked(dd, ws.semaphore, ws.value) && !RedirectableLocked(dd, ws.semaphore, ws.value)) all = false;
      }
    // replay_uploads = fallback: another queue (DXVK's uploads on the transfer queue) waits for this
    // frame's earlier work and then rewrites data that work used: the second eye's replay would
    // read the new data where the first eye read the old (EDF 5: pieces of buildings and ground
    // missing in the right eye). Such a frame is not replayed (replay_fallback decides how it goes).
    if (all && Cfg().replayUploadsFallback && q != dd->gfxQueue) {
      all = false;
      ++dd->uploadAborts;
    }
    if (all) {
      rw.assign(s, s + n);
      rwWaits.resize(n);
      for (uint32_t i = 0; i < n; ++i) {
        rwWaits[i].assign(s[i].pWaitSemaphoreInfos, s[i].pWaitSemaphoreInfos + s[i].waitSemaphoreInfoCount);
        for (auto& ws : rwWaits[i])
          if (HeldLocked(dd, ws.semaphore, ws.value)) {
            ws.semaphore = dd->shadowSems[ws.semaphore].sem;
            ++dd->waitsRedirected;
          }
        rw[i].pWaitSemaphoreInfos = rwWaits[i].data();
      }
      s = rw.data();
    } else {
      AbortReplayLocked(dd, q == dd->gfxQueue ? "a submit waits on a held signal (same queue)"
                                              : "a submit on another queue (async compute / transfer) waits on a held signal");
    }
  }
  for (uint32_t i = 0; i < n; ++i)
    for (uint32_t k = 0; k < s[i].signalSemaphoreInfoCount; ++k)
      if (IsTimeline(dd, s[i].pSignalSemaphoreInfos[k].semaphore)) {
        NoteInFlightLocked(dd, s[i].pSignalSemaphoreInfos[k].semaphore, s[i].pSignalSemaphoreInfos[k].value);
        break;
      }
  if (RecordingQueue(dd, q)) CheckQueueCapLocked(dd);
  if (!RecordingQueue(dd, q) || dd->recMono) {
    rl.unlock();
    std::lock_guard<std::mutex> l(GetQueueInfo(dd, q)->m);
    return fn(q, n, s, f);
  }
  std::vector<VkSubmitInfo2> si(s, s + n);
  std::vector<std::vector<VkSemaphoreSubmitInfo>> sigs(n);
  for (uint32_t i = 0; i < n; ++i) {
    for (uint32_t c = 0; c < s[i].commandBufferInfoCount; ++c)
      dd->recCbs.push_back(s[i].pCommandBufferInfos[c].commandBuffer);
    bool changed = false;
    for (uint32_t k = 0; k < s[i].signalSemaphoreInfoCount; ++k) {
      const VkSemaphoreSubmitInfo& ss = s[i].pSignalSemaphoreInfos[k];
      if (IsTimeline(dd, ss.semaphore)) {
        uint64_t& h = dd->heldTimeline[ss.semaphore];
        h = std::max(h, ss.value);
        changed = true;
        if (dd->recGroups.empty() || dd->recGroups.back().cbEnd != dd->recCbs.size())
          dd->recGroups.push_back({dd->recCbs.size(), {}, {}});
        dd->recGroups.back().sems.push_back(ss.semaphore);
        dd->recGroups.back().vals.push_back(ss.value);
        if (VkSemaphore sh = ShadowSemLocked(dd, ss.semaphore)) {  // (same value on our copy)
          auto& m = dd->shadowSems[ss.semaphore].max;
          if (ss.value > m) {
            m = ss.value;
            VkSemaphoreSubmitInfo x = ss;
            x.semaphore = sh;
            sigs[i].push_back(x);
          }
        }
      } else {
        sigs[i].push_back(ss);
      }
    }
    if (changed) {
      si[i].signalSemaphoreInfoCount = uint32_t(sigs[i].size());
      si[i].pSignalSemaphoreInfos = sigs[i].data();
    }
  }
  if (f) dd->heldFences.push_back(f);
  std::lock_guard<std::mutex> l(GetQueueInfo(dd, q)->m);
  return fn(q, n, si.data(), VK_NULL_HANDLE);
}
VKAPI_ATTR VkResult VKAPI_CALL hook_QueueSubmit2(VkQueue q, uint32_t n, const VkSubmitInfo2* s, VkFence f) {
  DeviceData* dd = Dev(q);
  return Submit2Common(dd, q, n, s, f, dd->d.QueueSubmit2);
}
VKAPI_ATTR VkResult VKAPI_CALL hook_QueueSubmit2KHR(VkQueue q, uint32_t n, const VkSubmitInfo2* s, VkFence f) {
  DeviceData* dd = Dev(q);
  return Submit2Common(dd, q, n, s, f, dd->d.QueueSubmit2KHR);
}
VKAPI_ATTR VkResult VKAPI_CALL hook_QueueWaitIdle(VkQueue q) {
  DeviceData* dd = Dev(q);
  if (dd->replay && q == dd->gfxQueue) {
    std::lock_guard<std::mutex> rl(dd->recLock);
    if (!dd->heldFences.empty() || !dd->heldTimeline.empty() || !dd->recCbs.empty())
      AbortReplayLocked(dd, "vkQueueWaitIdle");
  }
  std::lock_guard<std::mutex> l(GetQueueInfo(dd, q)->m);
  return dd->d.QueueWaitIdle(q);
}
VKAPI_ATTR VkResult VKAPI_CALL hook_QueueBindSparse(VkQueue q, uint32_t n, const VkBindSparseInfo* b, VkFence f) {
  DeviceData* dd = Dev(q);
  std::lock_guard<std::mutex> l(GetQueueInfo(dd, q)->m);
  return dd->d.QueueBindSparse(q, n, b, f);
}
VKAPI_ATTR VkResult VKAPI_CALL hook_DeviceWaitIdle(VkDevice device) {
  DeviceData* dd = Dev(device);
  if (!dd->gfxQueue) return dd->d.DeviceWaitIdle(device);
  if (dd->replay) {
    std::lock_guard<std::mutex> rl(dd->recLock);
    if (!dd->heldFences.empty() || !dd->heldTimeline.empty() || !dd->recCbs.empty())
      AbortReplayLocked(dd, "vkDeviceWaitIdle");
  }
  // every queue must be idle from the host side: also lock our presenter queue
  std::unique_lock<std::mutex> lp;
  if (dd->presQueue && dd->presQueue != dd->gfxQueue) lp = std::unique_lock<std::mutex>(GetQueueInfo(dd, dd->presQueue)->m);
  std::lock_guard<std::mutex> l(GetQueueInfo(dd, dd->gfxQueue)->m);
  return dd->d.DeviceWaitIdle(device);
}

// CPU waits: if the app blocks on a held signal and no present arrives, it is waiting for
// something mid-frame (e.g. a GPU readback) -> release and skip the replay for this frame.
// replay_fallback, while in hybrid: would this wait have stopped a replay? It waits for work of this
// frame (what replay would be holding back), and the game sat still meanwhile (nothing submitted or
// presented): a readback in the middle of the frame. Then the frame stays in hybrid.
template <class WaitFn, class ThisFrameFn>
VkResult WaitInHybrid(DeviceData* dd, uint64_t timeout, WaitFn waitFn, ThisFrameFn thisFrame) {
  bool mine;
  {
    std::lock_guard<std::mutex> hl(dd->hyLock);
    mine = thisFrame();
  }
  if (!mine) return waitFn(timeout);
  const uint64_t t0 = NowNs(), pc = dd->presentCount.load(), cpu0 = GameCpuFastNs();
  VkResult r = waitFn(timeout);
  const uint64_t t1 = NowNs();
  if (r == VK_SUCCESS && t1 - t0 > 200000ull && dd->lastSubmitNs.load() < t0 && dd->presentCount.load() == pc) {
    // (and the game's threads idle: a game busy computing also stops submitting for a while)
    const uint64_t cpu1 = GameCpuFastNs();
    if (cpu1 >= cpu0 && double(cpu1 - cpu0) / double(t1 - t0) <= 0.25) ++dd->hyBlocks;
  }
  return r;
}

template <class WaitFn, class HeldFn>
VkResult WaitWithReplay(DeviceData* dd, uint64_t timeout, WaitFn waitFn, HeldFn heldFn, const char* what) {
  if (!dd->replay || timeout == 0) return waitFn(timeout);
  const auto begin = Clock::now();
  auto stallStart = begin;
  uint64_t seenPresent = dd->presentCount.load();
  const pid_t self = pid_t(syscall(SYS_gettid));
  uint64_t lastCpu = 0;
  Clock::time_point lastCpuAt{};
  for (;;) {
    auto now = Clock::now();
    uint64_t total = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(now - begin).count());
    uint64_t slice = 2000000ull;  // 2 ms
    if (timeout != UINT64_MAX) {
      if (total >= timeout) return VK_TIMEOUT;
      slice = std::min(slice, timeout - total);
    }
    VkResult r = waitFn(slice);
    if (r != VK_TIMEOUT) return r;
    uint64_t pc = dd->presentCount.load();
    if (pc != seenPresent) {  // frames are still being presented: a normal wait
      seenPresent = pc;
      stallStart = Clock::now();
      lastCpuAt = Clock::time_point{};
      continue;
    }
    uint64_t stalled = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - stallStart).count());
    // a blocked game stops presenting; DXVK's finisher thread waits for every submission and
    // can sit for up to a whole frame without that meaning anything: wait 1.5 frames (at least
    // 8 ms) after a recent skip, else 40 ms (it was 3 ms: one real skip then made every
    // following DXVK frame 2D, EDF 6)
    const uint64_t gap = dd->presentGapNs.load();
    bool recentAbort = pc - dd->lastAbortPresent.load() < 120;
    const uint64_t limit = recentAbort ? std::min<uint64_t>(40000000ull, std::max<uint64_t>(8000000ull, gap * 3 / 2))
                                       : std::max<uint64_t>(40000000ull, gap * 2);
    // blocked: no present and no submission for clearly longer than the game's usual pause
    // between submissions (catches a real block in a few ms instead of 1.5 frames: no hitch)
    const uint64_t sinceSubmit = NowNs() - std::min(NowNs(), dd->lastSubmitNs.load());
    const uint64_t quiet = std::max<uint64_t>(3000000ull, dd->submitGapNs.load() * 3 / 2);
    bool blocked = stalled > 2000000ull && sinceSubmit > quiet && quiet < limit;
    // ... and its threads are idle: a game busy computing (EDF 6's logic with all the enemies in
    // view) also stops submitting for a few ms, and taking that for a block lost the frame
    if (stalled > 2000000ull) {
      const uint64_t cpu = GameCpuNs(self);
      const auto t = Clock::now();
      double busy = 1.0;  // (no measure yet: assume busy)
      if (lastCpuAt != Clock::time_point{} && cpu >= lastCpu) {
        const double el = double(std::chrono::duration_cast<std::chrono::nanoseconds>(t - lastCpuAt).count());
        if (el > 0) busy = double(cpu - lastCpu) / el;
      }
      lastCpu = cpu;
      lastCpuAt = t;
      // (busy: give it a little longer, not the whole 1.5 frames: a readback block while the
      // game's worker threads keep going looks busy too)
      if (blocked && busy > 0.25 && stalled < std::max<uint64_t>(8000000ull, quiet * 3)) {
        blocked = false;
        ++dd->abortBusySpared;
      }
    }
    if (stalled > limit || blocked) {
      std::lock_guard<std::mutex> rl(dd->recLock);
      if (heldFn()) {
        // a block of 1.5 frames with many command lists unfinished: DXVK's limit (learnt once,
        // the lowest seen), so later frames give up before reaching it
        const uint32_t inflight = InFlightLocked(dd);
        // (off: EDF 6 blocked at 24 as well as at 43 unfinished, so there is no fixed limit to learn,
        // and the frames giving up below the one learnt made it run in alternate all the time)
        if (false && !blocked && inflight >= 24 && (!dd->queueCap || inflight < dd->queueCap)) {
          dd->queueCap = inflight;
          dd->capSetAt = Clock::now();
          Log(1, "replay: the game blocked with %u command lists unfinished: DXVK's limit, frames near it give "
                 "up their replay at once (an alternate pair instead of a hitch)", inflight);
        }
        AbortReplayLocked(dd, what);
        ++(blocked ? dd->abortQuick : dd->abortLimit);
      }
      stallStart = Clock::now();
      lastCpuAt = Clock::time_point{};
    }
  }
}

VKAPI_ATTR VkResult VKAPI_CALL hook_WaitForFences(VkDevice device, uint32_t n, const VkFence* fences, VkBool32 all,
                                                  uint64_t timeout) {
  DeviceData* dd = Dev(device);
  if (dd->replayHybrid && dd->depthMode && !dd->replay && timeout)
    return WaitInHybrid(dd, timeout, [&](uint64_t t) { return dd->d.WaitForFences(device, n, fences, all, t); },
                        [&]() {
                          for (uint32_t i = 0; i < n; ++i)
                            if (std::find(dd->hyFences.begin(), dd->hyFences.end(), fences[i]) != dd->hyFences.end() &&
                                dd->d.GetFenceStatus(device, fences[i]) == VK_NOT_READY)
                              return true;
                          return false;
                        });
  return WaitWithReplay(
      dd, timeout, [&](uint64_t t) { return dd->d.WaitForFences(device, n, fences, all, t); },
      [&]() {
        for (uint32_t i = 0; i < n; ++i)
          if (std::find(dd->heldFences.begin(), dd->heldFences.end(), fences[i]) != dd->heldFences.end())
            return true;
        return false;
      },
      "the CPU waits for a held fence mid-frame (vkWaitForFences)");
}
VkResult WaitSemCommon(DeviceData* dd, VkDevice device, const VkSemaphoreWaitInfo* info, uint64_t timeout,
                       PFN_vkWaitSemaphores fn) {
  if (dd->replayHybrid && dd->depthMode && !dd->replay && timeout)
    return WaitInHybrid(dd, timeout, [&](uint64_t t) { return fn(device, info, t); }, [&]() {
      for (uint32_t i = 0; i < info->semaphoreCount; ++i) {
        auto it = dd->hySignals.find(info->pSemaphores[i]);
        if (it == dd->hySignals.end() || info->pValues[i] > it->second) continue;
        uint64_t cur = 0;
        if (dd->getSemValue && dd->getSemValue(dd->device, info->pSemaphores[i], &cur) == VK_SUCCESS &&
            cur >= info->pValues[i])
          continue;  // (already done)
        return true;
      }
      return false;
    });
  return WaitWithReplay(
      dd, timeout, [&](uint64_t t) { return fn(device, info, t); },
      [&]() {
        for (uint32_t i = 0; i < info->semaphoreCount; ++i)
          if (HeldLocked(dd, info->pSemaphores[i], info->pValues[i])) return true;
        return false;
      },
      "the CPU waits for a held timeline semaphore mid-frame (vkWaitSemaphores: DXVK / VKD3D readbacks, uploads)");
}
VKAPI_ATTR VkResult VKAPI_CALL hook_WaitSemaphores(VkDevice device, const VkSemaphoreWaitInfo* info, uint64_t t) {
  DeviceData* dd = Dev(device);
  if (g_secFrames.load() && dd->swapCount.load() && info)
    for (uint32_t i = 0; i < info->semaphoreCount; ++i) SecNoteWait(info->pValues[i]);
  return WaitSemCommon(dd, device, info, t, dd->d.WaitSemaphores);
}
VKAPI_ATTR VkResult VKAPI_CALL hook_WaitSemaphoresKHR(VkDevice device, const VkSemaphoreWaitInfo* info, uint64_t t) {
  DeviceData* dd = Dev(device);
  if (g_secFrames.load() && dd->swapCount.load() && info)
    for (uint32_t i = 0; i < info->semaphoreCount; ++i) SecNoteWait(info->pValues[i]);
  return WaitSemCommon(dd, device, info, t, dd->d.WaitSemaphoresKHR);
}

VKAPI_ATTR VkResult VKAPI_CALL hook_CreateSemaphore(VkDevice device, const VkSemaphoreCreateInfo* ci,
                                                    const VkAllocationCallbacks* a, VkSemaphore* sem) {
  DeviceData* dd = Dev(device);
  VkResult r = dd->d.CreateSemaphore(device, ci, a, sem);
  if (r == VK_SUCCESS)
    for (auto* p = (const VkBaseInStructure*)ci->pNext; p; p = p->pNext)
      if (p->sType == VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO &&
          ((const VkSemaphoreTypeCreateInfo*)p)->semaphoreType == VK_SEMAPHORE_TYPE_TIMELINE) {
        std::lock_guard<std::mutex> l(dd->semLock);
        dd->timelineSems.insert(*sem);
      }
  return r;
}
VKAPI_ATTR void VKAPI_CALL hook_DestroySemaphore(VkDevice device, VkSemaphore sem, const VkAllocationCallbacks* a) {
  DeviceData* dd = Dev(device);
  {
    std::lock_guard<std::mutex> l(dd->semLock);
    dd->timelineSems.erase(sem);
  }
  {
    std::lock_guard<std::mutex> rl(dd->recLock);
    for (auto it = dd->inFlight.begin(); it != dd->inFlight.end();)
      it = it->first == sem ? dd->inFlight.erase(it) : it + 1;
    auto sh = dd->shadowSems.find(sem);
    if (sh != dd->shadowSems.end()) {
      if (sh->second.sem) dd->d.DestroySemaphore(device, sh->second.sem, nullptr);
      dd->shadowSems.erase(sh);
    }
  }
  dd->d.DestroySemaphore(device, sem, a);
}

VKAPI_ATTR VkResult VKAPI_CALL hook_BeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo* bi) {
  DeviceData* dd = Dev(cb);
  if (dd->ssOn) {
    CbState(cb).st->ssKeys.clear();
    CbState(cb).st->ssCond = false;
  }
  if (dd->qcOk && Cfg().mode == 1) CbState(cb).st->qEnds.clear();
  if (dd->depthArmed) {  // a new recording: what params.flags holds when it runs is not known
    CbState(cb).st->flag = -1;
    CbState(cb).st->shadowFlag = false;
    CbState(cb).st->shadowPass = false;
    CbState(cb).st->pending = false;
    if (bi->flags & VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT) CbState(cb).st->draws = 0;  // (secondary)
    if (!dd->replayHybrid) return dd->d.BeginCommandBuffer(cb, bi);  // (replay: below)
  }
  // (replay_fallback: also while in hybrid, the command buffers may be replayed once back in replay)
  if (!dd->replay && !dd->warmupPending && !dd->replayHybrid) return dd->d.BeginCommandBuffer(cb, bi);
  if (dd->replay) {  // diagnostics: a command buffer re-recorded while its frame waits for the replay
    std::unique_lock<std::mutex> rl(dd->recLock, std::try_to_lock);
    if (rl.owns_lock() && std::find(dd->recCbs.begin(), dd->recCbs.end(), cb) != dd->recCbs.end()) ++g_dgRerecorded;
  }
  VkCommandBufferBeginInfo b = *bi;  // the frame is submitted twice (also during the warm-up:
                                     // command buffers recorded then may be submitted in replay)
  b.flags &= ~VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  b.flags |= VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT;
  return dd->d.BeginCommandBuffer(cb, &b);
}

// ------------------------------------------------------------------------------------
// Shader dump (dump_shaders = 1 / NV3D_DUMP_SHADERS=1): every SPIR-V module the game creates is saved
// once as ~/.cache/3dvision/shaders/<game>/<hash>.<stage>.spv, and every pipeline as a line of
// pipelines.txt (which shaders it joins, its vertex inputs and attachments). Offline material for
// tools/3dvision-shader-scan (finding the screen-space passes that need a stereo correction).
// ------------------------------------------------------------------------------------
std::mutex g_dumpLock;
std::unordered_set<uint64_t> g_dumped;
std::unordered_set<std::string> g_dumpedPipes;
std::string g_shaderDumpDir;

const std::string& ShaderDumpDir() {
  if (g_shaderDumpDir.empty()) {
    std::string base;
    if (const char* x = getenv("XDG_CACHE_HOME"); x && *x) base = std::string(x) + "/3dvision";
    else if (const char* h = getenv("HOME"); h && *h) base = std::string(h) + "/.cache/3dvision";
    else base = "/tmp/3dvision";
    std::string game = GameName().empty() ? "game" : GameName();
    for (char& c : game)
      if (c == '/' || c == ' ') c = '_';
    std::string path;
    for (const std::string& part : {base, base + "/shaders", base + "/shaders/" + game}) {
      mkdir(part.c_str(), 0755);
      path = part;
    }
    g_shaderDumpDir = path;
    Log(1, "dump_shaders: saving shaders to %s", g_shaderDumpDir.c_str());
  }
  return g_shaderDumpDir;
}

const char* SpirvStageName(const uint32_t* code, size_t words) {
  if (words < 5 || code[0] != 0x07230203) return "bad";
  for (size_t i = 5; i < words;) {
    uint32_t op = code[i] & 0xFFFF, n = code[i] >> 16;
    if (n == 0) break;
    if (op == 15 && i + 1 < words) {  // OpEntryPoint: the first one names the stage
      static const char* kNames[] = {"vs", "tcs", "tes", "gs", "fs", "cs"};
      uint32_t model = code[i + 1];
      if (model < 6) return kNames[model];
      if (model == 5267) return "task";
      if (model == 5268) return "mesh";
      return "other";
    }
    i += n;
  }
  return "none";
}

uint64_t DumpShader(const uint32_t* code, size_t words) {
  uint64_t h = 1469598103934665603ull;  // FNV-1a over the words
  for (size_t i = 0; i < words; ++i) {
    h ^= code[i];
    h *= 1099511628211ull;
  }
  std::lock_guard<std::mutex> l(g_dumpLock);
  if (!g_dumped.insert(h).second) return h;
  char name[64];
  snprintf(name, sizeof(name), "/%016llx.%s.spv", (unsigned long long)h, SpirvStageName(code, words));
  std::string path = ShaderDumpDir() + name;
  if (FILE* f = fopen(path.c_str(), "wb")) {
    fwrite(code, 4, words, f);
    fclose(f);
  }
  return h;
}

void DumpPipelineLine(const std::string& line) {
  std::lock_guard<std::mutex> l(g_dumpLock);
  if (!g_dumpedPipes.insert(line).second) return;
  std::string path = ShaderDumpDir() + "/pipelines.txt";
  if (FILE* f = fopen(path.c_str(), "a")) {
    fprintf(f, "%s\n", line.c_str());
    fclose(f);
  }
}

uint64_t StageHash(DeviceData* dd, const VkPipelineShaderStageCreateInfo& st) {
  if (st.module != VK_NULL_HANDLE) {
    std::lock_guard<std::mutex> l(dd->shaderLock);
    auto it = dd->moduleHash.find(st.module);
    return it == dd->moduleHash.end() ? 0 : it->second;
  }
  for (auto* p = (const VkBaseInStructure*)st.pNext; p; p = p->pNext)
    if (p->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) {
      auto* smci = (const VkShaderModuleCreateInfo*)p;
      return DumpShader(smci->pCode, smci->codeSize / 4);
    }
  return 0;
}

std::string DumpGraphicsPipeline(DeviceData* dd, const VkGraphicsPipelineCreateInfo& ci) {
  char buf[128];
  std::string line = "G";
  for (uint32_t s = 0; s < ci.stageCount; ++s) {
    const VkPipelineShaderStageCreateInfo& st = ci.pStages[s];
    const char* n = st.stage == VK_SHADER_STAGE_VERTEX_BIT ? "vs" : st.stage == VK_SHADER_STAGE_FRAGMENT_BIT ? "fs"
                  : st.stage == VK_SHADER_STAGE_GEOMETRY_BIT ? "gs" : st.stage == VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT
                  ? "tes" : st.stage == VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT ? "tcs" : "other";
    snprintf(buf, sizeof(buf), " %s=%016llx", n, (unsigned long long)StageHash(dd, st));
    line += buf;
  }
  // a full-screen pass has no vertex buffers (UE: lighting, shadow projection, post process)
  uint32_t attribs = ci.pVertexInputState ? ci.pVertexInputState->vertexAttributeDescriptionCount : 0;
  int depthTest = ci.pDepthStencilState ? int(ci.pDepthStencilState->depthTestEnable) : -1;
  int depthWrite = ci.pDepthStencilState ? int(ci.pDepthStencilState->depthWriteEnable) : -1;
  int colors = -1, depthFmt = -1;
  if (ci.renderPass == VK_NULL_HANDLE) {
    for (auto* p = (const VkBaseInStructure*)ci.pNext; p; p = p->pNext)
      if (p->sType == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO) {
        auto* r = (const VkPipelineRenderingCreateInfo*)p;
        colors = int(r->colorAttachmentCount);
        depthFmt = int(r->depthAttachmentFormat);
      }
  } else {
    std::lock_guard<std::mutex> l(dd->rpLock);
    auto it = dd->renderPasses.find(ci.renderPass);
    if (it != dd->renderPasses.end() && ci.subpass < it->second.size()) {
      colors = int(it->second[ci.subpass].first);
      depthFmt = it->second[ci.subpass].second;
    }
  }
  int blend = 0;
  if (ci.pColorBlendState)
    for (uint32_t k = 0; k < ci.pColorBlendState->attachmentCount; ++k)
      blend |= ci.pColorBlendState->pAttachments[k].blendEnable ? 1 : 0;
  snprintf(buf, sizeof(buf), " attribs=%u colors=%d depthfmt=%d ztest=%d zwrite=%d blend=%d", attribs, colors, depthFmt,
           depthTest, depthWrite, blend);
  line += buf;
  DumpPipelineLine(line);
  return line.substr(2);
}

bool PatchCode(DeviceData* dd, const uint32_t* code, size_t words, uint32_t model, const char* entry,
               std::vector<uint32_t>& out);
VkShaderModule GetPatchedModule(DeviceData* dd, VkShaderModule m, uint32_t model, const char* entry);

VKAPI_ATTR VkResult VKAPI_CALL hook_CreateComputePipelines(VkDevice device, VkPipelineCache cache, uint32_t count,
                                                           const VkComputePipelineCreateInfo* infos,
                                                           const VkAllocationCallbacks* a, VkPipeline* out) {
  DeviceData* dd = Dev(device);
  std::vector<std::string> cdesc;
  auto remember = [&](VkResult r) {
    if (!cdesc.empty() && r == VK_SUCCESS) {
      std::lock_guard<std::mutex> l(dd->pipeDescLock);
      for (uint32_t i = 0; i < count; ++i)
        if (out[i]) dd->pipeDesc[out[i]] = cdesc[i];
    }
    return r;
  };
  if (Cfg().dumpShaders)
    for (uint32_t i = 0; i < count; ++i) {
      char buf[64];
      snprintf(buf, sizeof(buf), "C cs=%016llx", (unsigned long long)StageHash(dd, infos[i].stage));
      DumpPipelineLine(buf);
      cdesc.push_back(buf + 2);
    }
  if (!(dd->screenFix || Cfg().skyFar) || !dd->stereoShaders)
    return remember(dd->d.CreateComputePipelines(device, cache, count, infos, a, out));
  // screen-space position rebuilds done in compute (tiled lighting, SSAO...)
  std::vector<VkComputePipelineCreateInfo> ci(infos, infos + count);
  struct Restore { VkShaderModuleCreateInfo* smci; const uint32_t* code; size_t size; };
  std::vector<Restore> restores;
  std::vector<std::unique_ptr<std::vector<uint32_t>>> inlineCode;
  for (uint32_t i = 0; i < count; ++i) {
    VkPipelineShaderStageCreateInfo& st = ci[i].stage;
    if (st.stage != VK_SHADER_STAGE_COMPUTE_BIT) continue;
    if (st.module != VK_NULL_HANDLE) {
      if (VkShaderModule pm = GetPatchedModule(dd, st.module, 5, st.pName)) st.module = pm;
      continue;
    }
    for (auto* p = (VkBaseOutStructure*)st.pNext; p; p = p->pNext) {
      if (p->sType != VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) continue;
      auto* smci = (VkShaderModuleCreateInfo*)p;
      auto buf = std::make_unique<std::vector<uint32_t>>();
      if (PatchCode(dd, smci->pCode, smci->codeSize / 4, 5, st.pName, *buf)) {
        restores.push_back({smci, smci->pCode, smci->codeSize});
        smci->pCode = buf->data();
        smci->codeSize = buf->size() * 4;
        inlineCode.push_back(std::move(buf));
      }
      break;
    }
  }
  VkResult r = dd->d.CreateComputePipelines(device, cache, count, ci.data(), a, out);
  for (auto& rs : restores) {
    rs.smci->pCode = rs.code;
    rs.smci->codeSize = rs.size;
  }
  return remember(r);
}

// ------------------------------------------------------------------------------------
// Shader patching
// ------------------------------------------------------------------------------------
VKAPI_ATTR VkResult VKAPI_CALL hook_CreateShaderModule(VkDevice device, const VkShaderModuleCreateInfo* ci,
                                                       const VkAllocationCallbacks* a, VkShaderModule* m) {
  DeviceData* dd = Dev(device);
  VkResult r = dd->d.CreateShaderModule(device, ci, a, m);
  if (r == VK_SUCCESS && Cfg().dumpShaders && ci->codeSize % 4 == 0) {
    uint64_t h = DumpShader(ci->pCode, ci->codeSize / 4);
    std::lock_guard<std::mutex> l(dd->shaderLock);
    dd->moduleHash[*m] = h;
  }
  if (r == VK_SUCCESS && dd->stereoShaders && ci->codeSize % 4 == 0 &&
      (dd->screenFix || HasPreRasterEntryPoint(ci->pCode, ci->codeSize / 4))) {
    std::lock_guard<std::mutex> l(dd->shaderLock);
    dd->modules[*m].code.assign(ci->pCode, ci->pCode + ci->codeSize / 4);
  }
  return r;
}

VKAPI_ATTR void VKAPI_CALL hook_DestroyShaderModule(VkDevice device, VkShaderModule m, const VkAllocationCallbacks* a) {
  DeviceData* dd = Dev(device);
  {
    std::lock_guard<std::mutex> l(dd->shaderLock);
    auto it = dd->modules.find(m);
    if (it != dd->modules.end()) {
      for (auto& v : it->second.variants)
        if (v.patched) dd->d.DestroyShaderModule(device, v.patched, nullptr);
      dd->modules.erase(it);
    }
    dd->moduleHash.erase(m);
  }
  dd->d.DestroyShaderModule(device, m, a);
}

uint32_t StageToModel(VkShaderStageFlagBits s) {
  switch (s) {
    case VK_SHADER_STAGE_VERTEX_BIT: return 0;
    case VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT: return 2;
    case VK_SHADER_STAGE_GEOMETRY_BIT: return 3;
    default: return UINT32_MAX;
  }
}

bool PatchCode(DeviceData* dd, const uint32_t* code, size_t words, uint32_t model, const char* entry,
               std::vector<uint32_t>& out) {
  std::string log;
  if (model == 5) {  // compute: a sky drawn from each pixel's direction (sky_far)
    PatchResult pr = PatchSkyCompute(code, words, dd->paramAddr, out, &log);
    if (pr == PatchResult::Patched) {
      Log(1, "sky_far: compute shader corrected (%s)", log.c_str());
      return true;
    }
  }
  if ((model == 4 || model == 5) && dd->screenFix) {  // fragment / compute: screen-space position rebuilds
    PatchResult pr = PatchScreenSpace(code, words, dd->paramAddr, out, &log);
    if (pr != PatchResult::Patched) return false;
    uint32_t n = ++dd->screenFixCount;
    // (the scene's materials rebuild their position from SvPosition too: hundreds of shaders, only
    // the first ones are listed; the periodic line counts them all)
    Log(n <= 12 ? 1 : 2, "fix_shadows: %s shader #%u corrected (%s)", model == 4 ? "fragment" : "compute", n,
        log.c_str());
    return true;
  }
  if (model == 4 || model == 5) return false;
  PatchResult pr = PatchStereo(code, words, entry, model, dd->paramAddr, out, &log, dd->canCalib && dd->depthArmed);
  if (pr == PatchResult::Patched) {
    uint32_t n = ++dd->patchedCount;
    Log(2, "patched shader #%u (model %u, %s)", n, model, log.c_str());
    return true;
  }
  ++dd->skippedCount;
  Log(2, "shader not patched: %s (model %u)", PatchResultName(pr), model);
  return false;
}

VkShaderModule GetPatchedModule(DeviceData* dd, VkShaderModule m, uint32_t model, const char* entry) {
  std::lock_guard<std::mutex> l(dd->shaderLock);
  auto it = dd->modules.find(m);
  if (it == dd->modules.end()) return VK_NULL_HANDLE;
  for (auto& v : it->second.variants)
    if (v.model == model && v.entry == entry) return v.patched;
  std::vector<uint32_t> out;
  VkShaderModule pm = VK_NULL_HANDLE;
  if (PatchCode(dd, it->second.code.data(), it->second.code.size(), model, entry, out)) {
    VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    ci.codeSize = out.size() * 4;
    ci.pCode = out.data();
    if (dd->d.CreateShaderModule(dd->device, &ci, nullptr, &pm) != VK_SUCCESS) pm = VK_NULL_HANDLE;
  }
  it->second.variants.push_back({model, entry, pm});
  return pm;
}

VKAPI_ATTR VkResult VKAPI_CALL hook_CreateGraphicsPipelines(VkDevice device, VkPipelineCache cache, uint32_t count,
                                                            const VkGraphicsPipelineCreateInfo* infos,
                                                            const VkAllocationCallbacks* a, VkPipeline* out) {
  DeviceData* dd = Dev(device);
  std::vector<std::string> desc;
  if (Cfg().dumpShaders)
    for (uint32_t i = 0; i < count; ++i) desc.push_back(DumpGraphicsPipeline(dd, infos[i]));
  auto remember = [&](VkResult r) {
    if (!desc.empty() && (r == VK_SUCCESS || r == VK_PIPELINE_COMPILE_REQUIRED)) {
      std::lock_guard<std::mutex> l(dd->pipeDescLock);
      for (uint32_t i = 0; i < count; ++i)
        if (out[i]) dd->pipeDesc[out[i]] = desc[i];
    }
    return r;
  };
  if (!dd->stereoShaders) return remember(dd->d.CreateGraphicsPipelines(device, cache, count, infos, a, out));

  std::vector<VkGraphicsPipelineCreateInfo> ci(infos, infos + count);
  std::vector<std::vector<VkPipelineShaderStageCreateInfo>> stages(count);
  struct Restore { VkShaderModuleCreateInfo* smci; const uint32_t* code; size_t size; };
  std::vector<Restore> restores;
  std::vector<std::unique_ptr<std::vector<uint32_t>>> inlineCode;

  // patches stage s of pipeline i (shader module or VK_KHR_maintenance5 inline code)
  auto patchStage = [&](uint32_t i, uint32_t s, uint32_t model) {
    const VkPipelineShaderStageCreateInfo& st = ci[i].pStages[s];
    if (st.module != VK_NULL_HANDLE) {
      VkShaderModule pm = GetPatchedModule(dd, st.module, model, st.pName);
      if (pm) {
        if (stages[i].empty()) {
          stages[i].assign(ci[i].pStages, ci[i].pStages + ci[i].stageCount);
          ci[i].pStages = stages[i].data();
        }
        stages[i][s].module = pm;
      }
      return;
    }
    for (auto* p = (VkBaseOutStructure*)st.pNext; p; p = p->pNext) {
      if (p->sType != VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) continue;
      auto* smci = (VkShaderModuleCreateInfo*)p;
      auto buf = std::make_unique<std::vector<uint32_t>>();
      if (PatchCode(dd, smci->pCode, smci->codeSize / 4, model, st.pName, *buf)) {
        restores.push_back({smci, smci->pCode, smci->codeSize});
        smci->pCode = buf->data();
        smci->codeSize = buf->size() * 4;
        inlineCode.push_back(std::move(buf));
      }
      break;
    }
  };

  for (uint32_t i = 0; i < count; ++i) {
    if (!ci[i].pStages || !ci[i].stageCount) continue;
    int best = -1, bestRank = -1, frag = -1;
    for (uint32_t s = 0; s < ci[i].stageCount; ++s) {
      int rank = -1;
      switch (ci[i].pStages[s].stage) {
        case VK_SHADER_STAGE_VERTEX_BIT: rank = 0; break;
        case VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT: rank = 1; break;
        case VK_SHADER_STAGE_GEOMETRY_BIT: rank = 2; break;
        case VK_SHADER_STAGE_FRAGMENT_BIT: frag = int(s); break;
        default: break;
      }
      if (rank > bestRank) { bestRank = rank; best = int(s); }
    }
    if (best < 0) continue;
    // screen-space position rebuilds (Unreal shadow projection, lights...): see PatchScreenSpace
    if (frag >= 0 && dd->screenFix) patchStage(i, uint32_t(frag), 4);

    bool noColor = false;
    int depthFmt = -1;
    if (ci[i].renderPass == VK_NULL_HANDLE) {  // dynamic rendering: the attachment formats are in pNext
      noColor = true;
      for (auto* p = (const VkBaseInStructure*)ci[i].pNext; p; p = p->pNext)
        if (p->sType == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO) {
          noColor = ((const VkPipelineRenderingCreateInfo*)p)->colorAttachmentCount == 0;
          depthFmt = int(((const VkPipelineRenderingCreateInfo*)p)->depthAttachmentFormat);
        }
    } else {  // classic render pass: what its subpass draws into (recorded at vkCreateRenderPass)
      std::lock_guard<std::mutex> l(dd->rpLock);
      auto it = dd->renderPasses.find(ci[i].renderPass);
      if (it != dd->renderPasses.end() && ci[i].subpass < it->second.size()) {
        noColor = it->second[ci[i].subpass].first == 0;
        depthFmt = it->second[ci[i].subpass].second;
      }
    }
    if (!Cfg().shiftShadows) {
      // depth-only pipelines (shadow maps...): no stereo shift. Shadow maps are seen from the light,
      // they must be the same for both eyes. (A depth pre-pass would also be skipped: per-game option.)
      if (frag < 0 || noColor) {
        ++dd->depthOnlyCount;
        continue;
      }
    } else if (dd->unshiftD16 && noColor && depthFmt == VK_FORMAT_D16_UNORM) {
      // Unreal Engine draws its shadow maps in 16-bit depth and the scene's depth pre-pass in
      // D32S8 / D24S8: the shadow maps stay unshifted, the pre-pass keeps the stereo shift
      ++dd->depthOnlyCount;
      continue;
    }
    ++dd->pipelineCount;
    patchStage(i, uint32_t(best), StageToModel(ci[i].pStages[best].stage));
  }
  VkResult r = dd->d.CreateGraphicsPipelines(device, cache, count, ci.data(), a, out);
  for (auto& rs : restores) {
    rs.smci->pCode = rs.code;
    rs.smci->codeSize = rs.size;
  }
  return remember(r);
}

// ------------------------------------------------------------------------------------
// Virtual swapchain + frame-sequential presenter
// ------------------------------------------------------------------------------------
void ComputeRects(Swapchain* sc);
Swapchain* FindSwapchain(DeviceData* dd, VkSwapchainKHR h);

inline VkQueue PresQueue(DeviceData* dd) { return dd->presQueue ? dd->presQueue : dd->gfxQueue; }

bool CreateImageMem(DeviceData* dd, VkImageCreateInfo ici, VkImage* img, VkDeviceMemory* mem) {
  VkResult r = dd->d.CreateImage(dd->device, &ici, nullptr, img);
  if (r != VK_SUCCESS && (ici.usage & VK_IMAGE_USAGE_STORAGE_BIT)) {
    ici.usage &= ~VK_IMAGE_USAGE_STORAGE_BIT;
    r = dd->d.CreateImage(dd->device, &ici, nullptr, img);
  }
  if (r != VK_SUCCESS) return false;
  VkMemoryRequirements req;
  dd->d.GetImageMemoryRequirements(dd->device, *img, &req);
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = req.size;
  ai.memoryTypeIndex = FindMemType(dd, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  if (dd->d.AllocateMemory(dd->device, &ai, nullptr, mem) != VK_SUCCESS) return false;
  return dd->d.BindImageMemory(dd->device, *img, *mem, 0) == VK_SUCCESS;
}

void Barrier(DeviceData* dd, VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to,
             VkPipelineStageFlags srcStage, VkAccessFlags srcAccess, VkPipelineStageFlags dstStage,
             VkAccessFlags dstAccess) {
  VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  b.srcAccessMask = srcAccess;
  b.dstAccessMask = dstAccess;
  b.oldLayout = from;
  b.newLayout = to;
  b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.image = img;
  b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  dd->d.CmdPipelineBarrier(cb, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &b);
}

// copy src rect into dst rectangle at (dx,dy) with size dext (dst in `dstLayout`); scale if needed
void CopyOrBlit(DeviceData* dd, Swapchain* sc, VkCommandBuffer cb, VkImage src, VkOffset2D so, VkExtent2D sext,
                VkImage dst, VkImageLayout dstLayout, int32_t dx, int32_t dy, VkExtent2D dext) {
  if (((sext.width == dext.width && sext.height == dext.height) && !sc->formatDiffers) || !sc->canBlit) {
    VkImageCopy c{};
    c.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    c.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    c.srcOffset = {so.x, so.y, 0};
    c.dstOffset = {dx, dy, 0};
    c.extent = {std::min(sext.width, dext.width), std::min(sext.height, dext.height), 1};
    dd->d.CmdCopyImage(cb, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, dstLayout, 1, &c);
  } else {
    VkImageBlit b{};
    b.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    b.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    b.srcOffsets[0] = {so.x, so.y, 0};
    b.srcOffsets[1] = {so.x + int32_t(sext.width), so.y + int32_t(sext.height), 1};
    b.dstOffsets[0] = {dx, dy, 0};
    b.dstOffsets[1] = {dx + int32_t(dext.width), dy + int32_t(dext.height), 1};
    dd->d.CmdBlitImage(cb, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, dstLayout, 1, &b, VK_FILTER_LINEAR);
  }
}

VkResult Worse(VkResult a, VkResult b) {
  if (a < 0) return a;
  if (b < 0) return b;
  if (a == VK_SUBOPTIMAL_KHR || b == VK_SUBOPTIMAL_KHR) return VK_SUBOPTIMAL_KHR;
  return VK_SUCCESS;
}

// ---- frame capture (diagnostics) ----------------------------------------------------
struct HostBuf {
  VkBuffer buf = VK_NULL_HANDLE;
  VkDeviceMemory mem = VK_NULL_HANDLE;
  VkDeviceSize size = 0;
};
bool CreateHostBuf(DeviceData* dd, VkDeviceSize size, HostBuf& hb) {
  VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  bci.size = size;
  bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
  if (dd->d.CreateBuffer(dd->device, &bci, nullptr, &hb.buf) != VK_SUCCESS) return false;
  VkMemoryRequirements req;
  dd->d.GetBufferMemoryRequirements(dd->device, hb.buf, &req);
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = req.size;
  ai.memoryTypeIndex = FindMemType(dd, req.memoryTypeBits,
                                   VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                   VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
  if (dd->d.AllocateMemory(dd->device, &ai, nullptr, &hb.mem) != VK_SUCCESS) return false;
  dd->d.BindBufferMemory(dd->device, hb.buf, hb.mem, 0);
  hb.size = size;
  return true;
}
void FreeHostBuf(DeviceData* dd, HostBuf& hb) {
  if (hb.buf) dd->d.DestroyBuffer(dd->device, hb.buf, nullptr);
  if (hb.mem) dd->d.FreeMemory(dd->device, hb.mem, nullptr);
  hb = HostBuf{};
}
uint32_t BytesPerPixel(VkFormat f) {
  switch (f) {
    case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB: case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
      return 4;
    case VK_FORMAT_R16G16B16A16_SFLOAT: case VK_FORMAT_R16G16B16A16_UNORM:
      return 8;
    default:
      return 0;
  }
}
bool Is32bpp(VkFormat f) { return BytesPerPixel(f) != 0; }
void CopyToBuf(DeviceData* dd, VkCommandBuffer cb, VkImage img, VkImageLayout layout, VkExtent2D e, HostBuf& hb) {
  VkBufferImageCopy r{};
  r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  r.imageExtent = {e.width, e.height, 1};
  dd->d.CmdCopyImageToBuffer(cb, img, layout, hb.buf, 1, &r);
}
inline unsigned char HalfTo8(uint16_t h) {
  uint32_t e = (h >> 10) & 0x1F, m = h & 0x3FF;
  if (h & 0x8000) return 0;
  float f = e == 0 ? m / 16777216.0f : e == 31 ? 1.0f : (1.0f + m / 1024.0f) * float(1u << e) / 32768.0f;
  if (f >= 1.0f) return 255;
  return (unsigned char)(f * 255.0f + 0.5f);
}
inline void Decode(const unsigned char* px, VkFormat fmt, unsigned char& r, unsigned char& g, unsigned char& b) {
  uint32_t v;
  memcpy(&v, px, 4);
  switch (fmt) {
    case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB:
      b = v & 0xFF; g = (v >> 8) & 0xFF; r = (v >> 16) & 0xFF; break;
    case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
      b = (v & 0x3FF) >> 2; g = ((v >> 10) & 0x3FF) >> 2; r = ((v >> 20) & 0x3FF) >> 2; break;
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
      r = (v & 0x3FF) >> 2; g = ((v >> 10) & 0x3FF) >> 2; b = ((v >> 20) & 0x3FF) >> 2; break;
    case VK_FORMAT_R16G16B16A16_SFLOAT: {
      uint16_t c[3]; memcpy(c, px, 6);
      r = HalfTo8(c[0]); g = HalfTo8(c[1]); b = HalfTo8(c[2]); break;
    }
    case VK_FORMAT_R16G16B16A16_UNORM: {
      uint16_t c[3]; memcpy(c, px, 6);
      r = c[0] >> 8; g = c[1] >> 8; b = c[2] >> 8; break;
    }
    default:
      r = v & 0xFF; g = (v >> 8) & 0xFF; b = (v >> 16) & 0xFF; break;
  }
}

// Maps the current content rectangle + zoom to the source/destination rectangles of one
// eye (the whole display). zoom = 1 shows the whole content (aspect kept, may leave bars);
// larger values zoom in around the centre until the eye is filled.
void ComputeRects(Swapchain* sc) {
  const double ew = sc->rext.width, eh = sc->rext.height, A = ew / eh;
  double zoom = std::clamp(double(Cfg().zoom), 0.5, 4.0);
  sc->lastZoom = Cfg().zoom;
  double cx0 = sc->cx0, cy0 = sc->cy0, cx1 = sc->cx1, cy1 = sc->cy1;
  double cw = cx1 - cx0, ch = cy1 - cy0;
  if (cw < 16 || ch < 16) return;
  // eye-aspect window that contains the content, shrunk by zoom
  double ww = std::max(cw, ch * A) / zoom, wh = ww / A;
  double mx = (cx0 + cx1) / 2, my = (cy0 + cy1) / 2;
  double wx0 = mx - ww / 2, wy0 = my - wh / 2;
  double sx0 = std::max(wx0, cx0), sy0 = std::max(wy0, cy0);
  double sx1 = std::min(wx0 + ww, cx1), sy1 = std::min(wy0 + wh, cy1);
  double scx = ew / ww, scy = eh / wh;
  int ix0 = int(sx0 + 0.5), iy0 = int(sy0 + 0.5), ix1 = int(sx1 + 0.5), iy1 = int(sy1 + 0.5);
  int dx0 = int((sx0 - wx0) * scx + 0.5), dy0 = int((sy0 - wy0) * scy + 0.5);
  int dx1 = int((sx1 - wx0) * scx + 0.5), dy1 = int((sy1 - wy0) * scy + 0.5);
  if (dx0 <= 3) dx0 = 0;
  if (dy0 <= 3) dy0 = 0;
  if (dx1 >= int(ew) - 3) dx1 = int(ew);
  if (dy1 >= int(eh) - 3) dy1 = int(eh);
  if (ix1 <= ix0 || iy1 <= iy0 || dx1 <= dx0 || dy1 <= dy0) return;
  sc->srcOff = {ix0, iy0};
  sc->srcExt = {uint32_t(ix1 - ix0), uint32_t(iy1 - iy0)};
  sc->dstOff = {dx0, dy0};
  sc->dstExt = {uint32_t(dx1 - dx0), uint32_t(dy1 - dy0)};
}

// Finds the non-black region of the game image. A new region is adopted only after it
// has been seen twice in a row (so splash screens / fades don't stick).
void DetectBars(DeviceData* dd, Swapchain* sc, HostBuf& hb) {
  void* p = nullptr;
  if (dd->d.MapMemory(dd->device, hb.mem, 0, VK_WHOLE_SIZE, 0, &p) != VK_SUCCESS) return;
  const unsigned char* px = (const unsigned char*)p;
  const uint32_t bpp = BytesPerPixel(sc->format);
  const int W = int(sc->vext.width), H = int(sc->vext.height);
  int x0 = W, x1 = -1, y0 = H, y1 = -1;
  for (int y = 0; y < H; y += 2) {
    const unsigned char* row = px + size_t(y) * W * bpp;
    for (int x = 0; x < W; ++x) {
      unsigned char r, g, b;
      Decode(row + size_t(x) * bpp, sc->format, r, g, b);
      if (r > 12 || g > 12 || b > 12) {
        if (x < x0) x0 = x;
        if (x > x1) x1 = x;
        if (y < y0) y0 = y;
        if (y > y1) y1 = y;
      }
    }
  }
  dd->d.UnmapMemory(dd->device, hb.mem);
  ++sc->detections;
  if (x1 < 0 || (x1 - x0) < W / 4 || (y1 - y0) < H / 4) return;  // black / loading screen
  // end-exclusive, snap near-edges
  int nx0 = x0 <= 4 ? 0 : x0, nx1 = x1 >= W - 5 ? W : x1 + 1;
  int ny0 = y0 <= 4 ? 0 : y0, ny1 = y1 >= H - 6 ? H : y1 + 2;
  auto near = [](int a, int b) { return std::abs(a - b) <= 8; };
  if (near(nx0, sc->kx0) && near(nx1, sc->kx1) && near(ny0, sc->ky0) && near(ny1, sc->ky1)) {
    ++sc->candCount;
  } else {
    sc->kx0 = nx0; sc->kx1 = nx1; sc->ky0 = ny0; sc->ky1 = ny1;
    sc->candCount = 1;
  }
  bool same = near(nx0, sc->cx0) && near(nx1, sc->cx1) && near(ny0, sc->cy0) && near(ny1, sc->cy1);
  if (sc->candCount >= 2 && !same) {
    sc->cx0 = nx0; sc->cx1 = nx1; sc->cy0 = ny0; sc->cy1 = ny1;
    ComputeRects(sc);
    Log(1, "game content %dx%d at (%d,%d) of %dx%d -> shown %ux%u in each eye (zoom %.2f, Ctrl+Shift+PgUp/PgDn)",
        nx1 - nx0, ny1 - ny0, nx0, ny0, W, H, sc->dstExt.width, sc->dstExt.height, Cfg().zoom);
  }
}

bool WritePPM(DeviceData* dd, HostBuf& hb, VkFormat fmt, VkExtent2D e, const std::string& path) {
  void* p = nullptr;
  if (dd->d.MapMemory(dd->device, hb.mem, 0, VK_WHOLE_SIZE, 0, &p) != VK_SUCCESS) return false;
  FILE* f = fopen(path.c_str(), "wb");
  if (!f) { dd->d.UnmapMemory(dd->device, hb.mem); return false; }
  fprintf(f, "P6\n%u %u\n255\n", e.width, e.height);
  const unsigned char* px = (const unsigned char*)p;
  const uint32_t bpp = BytesPerPixel(fmt);
  std::vector<unsigned char> row(e.width * 3);
  for (uint32_t y = 0; y < e.height; ++y) {
    for (uint32_t x = 0; x < e.width; ++x) {
      const unsigned char* v = px + (size_t(y) * e.width + x) * bpp;
      unsigned char r, g, b;
      Decode(v, fmt, r, g, b);
      row[x * 3] = r; row[x * 3 + 1] = g; row[x * 3 + 2] = b;
    }
    fwrite(row.data(), 1, row.size(), f);
  }
  fclose(f);
  dd->d.UnmapMemory(dd->device, hb.mem);
  return true;
}

void UpdateParams(DeviceData* dd, VkCommandBuffer cb, float k, int cond) {
  ++g_pfParams;
  const VkPipelineStageFlags ALL = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, XFER = VK_PIPELINE_STAGE_TRANSFER_BIT;
  // (params[3], the projection-sample flag, belongs to the scene's passes in depth / hybrid mode)
  float data[8] = {k, Cfg().convergence, HudFactor(), 0.0f, ScreenFixFactor(), dd->sceneVpW.load(),
                   Cfg().skyFar ? 1.0f : 0.0f, Cfg().hud3d ? 1.0f : 0.0f};
  VkMemoryBarrier pre{VK_STRUCTURE_TYPE_MEMORY_BARRIER};  // after earlier reads and the previous update
  pre.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  pre.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  dd->d.CmdPipelineBarrier(cb, ALL, XFER, 0, 1, &pre, 0, nullptr, 0, nullptr);
  if (dd->depthMode) {
    dd->d.CmdUpdateBuffer(cb, dd->paramBuf, 0, 12, data);
    dd->d.CmdUpdateBuffer(cb, dd->paramBuf, 16, 16, &data[4]);
  } else {
    dd->d.CmdUpdateBuffer(cb, dd->paramBuf, 0, sizeof(data), data);
  }
  if (cond >= 0 && dd->ssOn) {
    const uint32_t c = uint32_t(cond);
    dd->d.CmdUpdateBuffer(cb, dd->paramBuf, kCondOffset, 4, &c);
  }
  VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_MEMORY_READ_BIT;
  dd->d.CmdPipelineBarrier(cb, XFER, ALL, 0, 1, &mb, 0, nullptr, 0, nullptr);
}
void FullBarrier(DeviceData* dd, VkCommandBuffer cb) {
  VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
  mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
  dd->d.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0,
                           nullptr, 0, nullptr);
}

// ------------------------------------------------------------------------------------
// Pairs (slots): written by the game thread, read by the presenter thread
// ------------------------------------------------------------------------------------
// caller holds sc->pm. Frees the pairs whose presenter copies have finished.
void ReleaseDoneLocked(DeviceData* dd, Swapchain* sc) {
  for (auto& e : sc->ring)
    if (e.pending && dd->d.GetFenceStatus(dd->device, e.fence) == VK_SUCCESS) {
      if (e.slot >= 0) --sc->busy[e.slot];
      e.pending = false;
    }
}

// A pair the game can write: not on screen, not waiting to be shown, not being read.
int AcquireWriteSlot(DeviceData* dd, Swapchain* sc) {
  std::unique_lock<std::mutex> l(sc->pm);
  const auto start = Clock::now();
  for (;;) {
    ReleaseDoneLocked(dd, sc);
    for (int i = 0; i < kSlots; ++i)
      if (i != sc->cur && i != sc->ready && i != sc->writing && sc->busy[i] == 0) return i;
    if (Clock::now() - start > std::chrono::milliseconds(250)) {
      Log(0, "pair slots stuck (cur %d ready %d writing %d busy %d/%d/%d), forcing", sc->cur, sc->ready, sc->writing,
          sc->busy[0], sc->busy[1], sc->busy[2]);
      for (int i = 0; i < kSlots; ++i)
        if (i != sc->cur && i != sc->ready) return i;
      return 0;
    }
    sc->pcv.wait_for(l, std::chrono::microseconds(500));
  }
}

void Publish(Swapchain* sc, int slot) {
  std::lock_guard<std::mutex> l(sc->pm);
  sc->ready = slot;  // an older pair that was never shown is simply dropped
  if (sc->writing == slot) sc->writing = -1;
  ++sc->pairsPublished;
}

// game sync: the game waits until the display has taken its previous pair (like vsync)
void WaitForDisplay(Swapchain* sc) {
  if (!Cfg().gameSync) return;
  std::unique_lock<std::mutex> l(sc->pm);
  sc->pcv.wait_for(l, std::chrono::milliseconds(40), [&] { return sc->ready < 0 || sc->stop.load(); });
}

// the game's copy of `vi` into one eye of a pair (slot images stay in GENERAL layout)
void WriteEye(DeviceData* dd, Swapchain* sc, VkCommandBuffer cb, VkImage gameImg, int slot, int eye) {
  const VkPipelineStageFlags XFER = VK_PIPELINE_STAGE_TRANSFER_BIT;
  VkImage dst = sc->slots[slot].img[eye];
  VkOffset2D so = sc->srcOff, dof = sc->dstOff;
  VkExtent2D se = sc->srcExt, de = sc->dstExt;
  if (const int in = Cfg().inputLayout) {
    // stereo video: the application's image already holds both eyes (side by side or top/bottom);
    // each half is stretched back to the whole display (the player keeps the eye's aspect)
    int e = Cfg().stereo ? (Cfg().swapEyes ? eye ^ 1 : eye) : 0;
    if (in == 1) {
      se = {sc->vext.width / 2, sc->vext.height};
      so = {int32_t(e * se.width), 0};
    } else {
      se = {sc->vext.width, sc->vext.height / 2};
      so = {0, int32_t(e * se.height)};
    }
    dof = {0, 0};
    de = sc->rext;
  }
  // previous writes of this image on this queue
  Barrier(dd, cb, dst, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, XFER, VK_ACCESS_TRANSFER_WRITE_BIT, XFER,
          VK_ACCESS_TRANSFER_WRITE_BIT);
  const bool fullDst = dof.x == 0 && dof.y == 0 && de.width == sc->rext.width && de.height == sc->rext.height;
  if (!fullDst) {
    VkClearColorValue black{};
    VkImageSubresourceRange whole{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    dd->d.CmdClearColorImage(cb, dst, VK_IMAGE_LAYOUT_GENERAL, &black, 1, &whole);
    Barrier(dd, cb, dst, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, XFER, VK_ACCESS_TRANSFER_WRITE_BIT, XFER,
            VK_ACCESS_TRANSFER_WRITE_BIT);
  }
  CopyOrBlit(dd, sc, cb, gameImg, so, se, dst, VK_IMAGE_LAYOUT_GENERAL, dof.x, dof.y, de);
  // make the writes available (the presenter reads them from another queue after the fence)
  Barrier(dd, cb, dst, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, XFER, VK_ACCESS_TRANSFER_WRITE_BIT,
          VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT);
}

// after the game's last submit for a pair: a fence that tells the presenter it is complete
VkResult SignalWritten(DeviceData* dd, VkQueue q, Swapchain* sc, int slot) {
  VkFence f = sc->slots[slot].written;
  dd->d.WaitForFences(dd->device, 1, &f, VK_TRUE, 2000000000ull);  // a dropped pair may still be in flight
  dd->d.ResetFences(dd->device, 1, &f);
  VkSubmitInfo e{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  std::lock_guard<std::mutex> l(GetQueueInfo(dd, q)->m);
  return dd->d.QueueSubmit(q, 1, &e, f);
}

// ------------------------------------------------------------------------------------
// Presenter thread: left, right, left, right... one image per display refresh
// ------------------------------------------------------------------------------------
void PresenterMain(DeviceData* dd, Swapchain* sc) {
  RegisterLayerThread();
  pthread_setname_np(pthread_self(), "3dvision-presnt");
  sched_param sp{};
  sp.sched_priority = 10;
  pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);  // only if allowed; harmless otherwise

  const VkDevice dev = dd->device;
  const VkQueue q = PresQueue(dd);
  QueueInfo* qi = GetQueueInfo(dd, q);
  const uint32_t nImages = uint32_t(sc->realImages.size());
  const bool usePresentWait = dd->presentWait;
  const VkPipelineStageFlags XFER = VK_PIPELINE_STAGE_TRANSFER_BIT;
  uint64_t k = 0;  // presents done (present id of present k is k + 1)
  int eye = 0;     // eye of the next present: 0 left, 1 right
  int eyeOfId[64] = {};
  int errorsInRow = 0;
  auto statStart = Clock::now();
  uint64_t statK = 0, statShown = 0;

  SyncReset();
  while (!sc->stop.load()) {
    PresEntry& e = sc->ring[k % kRing];
    if (e.used) dd->d.WaitForFences(dev, 1, &e.fence, VK_TRUE, 1000000000ull);

    uint32_t idx = 0;
    VkResult ar = dd->d.AcquireNextImageKHR(dev, sc->handle, 100000000ull, e.acq, VK_NULL_HANDLE, &idx);
    if (ar == VK_TIMEOUT || ar == VK_NOT_READY) continue;
    if (ar < 0) {
      if (errorsInRow++ == 0) Log(1, "presenter: acquire failed (%d), waiting for the game to recreate the swapchain", ar);
      sc->presError = ar;
      SyncReset();
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      continue;
    }
    errorsInRow = 0;
    if (!usePresentWait) {
      // without present wait: with FIFO and N images, the acquire returns when the present
      // made N-1 presents ago reaches the screen
      int shownEye = (eye ^ int((nImages - 1) & 1)) & 1;
      if (k >= nImages) SyncObserve(NowSeconds(), shownEye);
    }

    int slot;
    {
      std::lock_guard<std::mutex> l(sc->pm);
      ReleaseDoneLocked(dd, sc);
      if (e.used) dd->d.ResetFences(dev, 1, &e.fence);
      // a new pair only starts with the left eye, so both eyes of what is shown belong together
      if (eye == 0 && sc->ready >= 0 &&
          dd->d.GetFenceStatus(dev, sc->slots[sc->ready].written) == VK_SUCCESS) {
        sc->cur = sc->ready;
        sc->ready = -1;
        ++sc->pairsShown;
        sc->pcv.notify_all();
      }
      slot = sc->cur;
      if (slot >= 0) ++sc->busy[slot];
      e.slot = slot;
      e.pending = false;  // set after the submit: nobody may query the fence while it is submitted
    }

    // record: pair image (or test pattern) -> real swapchain image
    VkImage real = sc->realImages[idx];
    VkCommandBuffer cb = e.cmd;
    dd->d.ResetCommandBuffer(cb, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    dd->d.BeginCommandBuffer(cb, &bi);
    Barrier(dd, cb, real, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, XFER, 0, XFER,
            VK_ACCESS_TRANSFER_WRITE_BIT);
    VkImageSubresourceRange whole{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (Cfg().testPattern || slot < 0) {
      // test pattern: left eye white, right eye black (each eye should see only its colour)
      VkClearColorValue c{};
      float v = (Cfg().testPattern && eye == 0) ? 1.0f : 0.0f;
      c.float32[0] = c.float32[1] = c.float32[2] = v;
      c.float32[3] = 1.0f;
      dd->d.CmdClearColorImage(cb, real, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &c, 1, &whole);
    } else {
      VkImage src = sc->slots[slot].img[eye];
      Barrier(dd, cb, src, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, XFER, 0, XFER,
              VK_ACCESS_TRANSFER_READ_BIT);
      VkImageCopy cpy{};
      cpy.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      cpy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      cpy.extent = {sc->rext.width, sc->rext.height, 1};
      dd->d.CmdCopyImage(cb, src, VK_IMAGE_LAYOUT_GENERAL, real, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cpy);
    }
    Barrier(dd, cb, real, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, XFER,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0);
    dd->d.EndCommandBuffer(cb);

    VkPipelineStageFlags waitStage = XFER;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &e.acq;
    si.pWaitDstStageMask = &waitStage;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &e.done;
    const uint64_t id = k + 1;
    VkPresentIdKHR pid{VK_STRUCTURE_TYPE_PRESENT_ID_KHR};
    pid.swapchainCount = 1;
    pid.pPresentIds = &id;
    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, usePresentWait ? &pid : nullptr};
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &e.done;
    pi.swapchainCount = 1;
    pi.pSwapchains = &sc->handle;
    pi.pImageIndices = &idx;
    VkResult sr, pr;
    {
      std::lock_guard<std::mutex> l(qi->m);
      sr = dd->d.QueueSubmit(q, 1, &si, e.fence);
      pr = sr == VK_SUCCESS ? dd->d.QueuePresentKHR(q, &pi) : sr;
    }
    e.used = sr == VK_SUCCESS;
    {
      std::lock_guard<std::mutex> l(sc->pm);
      if (sr == VK_SUCCESS) e.pending = true;      // busy is released when the fence signals
      else if (e.slot >= 0) --sc->busy[e.slot];   // never submitted: undo the busy count
    }
    if (pr < 0) {
      Log(1, "presenter: present failed (%d)", pr);
      sc->presError = pr;
      SyncReset();
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
      continue;
    }
    eyeOfId[id % 64] = eye;
    ++k;
    ++sc->refreshes;
    eye ^= 1;

    // exact timing: wait until the previous present reaches the screen (keeps 1-2 queued)
    if (usePresentWait && id >= 2) {
      VkResult wr = dd->d.WaitForPresentKHR(dev, sc->handle, id - 1, 100000000ull);
      if (wr == VK_SUCCESS) SyncObserve(NowSeconds(), eyeOfId[(id - 1) % 64]);
      else if (wr < 0) sc->presError = wr;
    }

    auto now = Clock::now();
    double el = std::chrono::duration<double>(now - statStart).count();
    if (el >= 5.0) {
      uint64_t shown;
      {
        std::lock_guard<std::mutex> l(sc->pm);
        shown = sc->pairsShown;
      }
      Log(1, "display %.1f Hz (%.1f per eye) | game pairs shown %.1f/s", (k - statK) / el, (k - statK) / el / 2,
          (shown - statShown) / el);
      statStart = now;
      statK = k;
      statShown = shown;
    }
  }
}

void StopPresenter(DeviceData* dd, Swapchain* sc) {
  if (!sc->presThread.joinable()) return;
  sc->stop = true;
  sc->pcv.notify_all();
  sc->presThread.join();
  VkQueue q = PresQueue(dd);
  if (q) {
    std::lock_guard<std::mutex> l(GetQueueInfo(dd, q)->m);
    dd->d.QueueWaitIdle(q);
  }
  SyncReset();
}

void DestroySwapchainResources(DeviceData* dd, Swapchain* sc) {
  VkDevice dev = dd->device;
  for (auto& v : sc->v)
    if (v.fence) dd->d.WaitForFences(dev, 1, &v.fence, VK_TRUE, 2000000000ull);
  for (auto& s : sc->slots)
    if (s.written) dd->d.WaitForFences(dev, 1, &s.written, VK_TRUE, 2000000000ull);
  for (auto& v : sc->v) {
    if (v.cmd) dd->d.FreeCommandBuffers(dev, sc->pool, 1, &v.cmd);
    if (v.cmd2) dd->d.FreeCommandBuffers(dev, sc->pool, 1, &v.cmd2);
    if (v.fence) dd->d.DestroyFence(dev, v.fence, nullptr);
    if (v.image) {
      std::lock_guard<std::mutex> l(dd->depthLock);
      dd->presentedImgs.erase(v.image);
    }
    if (v.image) dd->d.DestroyImage(dev, v.image, nullptr);
    if (v.mem) dd->d.FreeMemory(dev, v.mem, nullptr);
  }
  for (auto& s : sc->slots) {
    for (int e = 0; e < 2; ++e) {
      if (s.img[e]) dd->d.DestroyImage(dev, s.img[e], nullptr);
      if (s.mem[e]) dd->d.FreeMemory(dev, s.mem[e], nullptr);
    }
    if (s.written) dd->d.DestroyFence(dev, s.written, nullptr);
  }
  for (auto& e : sc->ring) {
    if (e.used && e.fence) dd->d.WaitForFences(dev, 1, &e.fence, VK_TRUE, 2000000000ull);
    if (e.cmd) dd->d.FreeCommandBuffers(dev, sc->presPool, 1, &e.cmd);
    if (e.fence) dd->d.DestroyFence(dev, e.fence, nullptr);
    if (e.acq) dd->d.DestroySemaphore(dev, e.acq, nullptr);
    if (e.done) dd->d.DestroySemaphore(dev, e.done, nullptr);
  }
  if (sc->presPool) dd->d.DestroyCommandPool(dev, sc->presPool, nullptr);
  if (sc->pool) dd->d.DestroyCommandPool(dev, sc->pool, nullptr);
  for (int e = 0; e < 2; ++e) {
    if (sc->synth[e]) dd->d.DestroyImage(dev, sc->synth[e], nullptr);
    if (sc->synthMem[e]) dd->d.FreeMemory(dev, sc->synthMem[e], nullptr);
  }
  if (sc->work) dd->d.DestroyBuffer(dev, sc->work, nullptr);
  if (sc->workMem) dd->d.FreeMemory(dev, sc->workMem, nullptr);
}

bool AllocCmd(DeviceData* dd, VkCommandPool pool, VkCommandBuffer* cb) {
  VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  cai.commandPool = pool;
  cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  cai.commandBufferCount = 1;
  if (!pool || dd->d.AllocateCommandBuffers(dd->device, &cai, cb) != VK_SUCCESS) return false;
  if (dd->setLoaderData) dd->setLoaderData(dd->device, *cb);
  else *(void**)*cb = *(void**)dd->device;
  return true;
}

VKAPI_ATTR VkResult VKAPI_CALL hook_CreateSwapchainKHR(VkDevice device, const VkSwapchainCreateInfoKHR* ci,
                                                       const VkAllocationCallbacks* a, VkSwapchainKHR* pSwapchain) {
  DeviceData* dd = Dev(device);
  InstanceData* inst = dd->inst;
  if (Cfg().passthrough) return dd->d.CreateSwapchainKHR(device, ci, a, pSwapchain);
  StartStreamer(dd);  // (once per device: connects to gamestreamd when it runs)
  // the old swapchain's presenter must stop using it before it is retired
  if (ci->oldSwapchain)
    if (Swapchain* old = FindSwapchain(dd, ci->oldSwapchain)) StopPresenter(dd, old);

  // optional: own full-screen window on the 3D monitor (NV3D_OWN_WINDOW=1)
  const bool wantOwn = Cfg().ownWindow == 1;
  if (wantOwn && dd->outState == 0) {
    dd->outState = -1;
    if (inst->createXlibSurface && dd->gfxFamily != UINT32_MAX) {
      dd->out = CreateOutputWindow();
      if (dd->out) {
        XlibSurfaceCI xci{VkStructureType(1000004000) /*XLIB_SURFACE_CREATE_INFO_KHR*/, nullptr, 0,
                          OutputDisplay(dd->out), OutputXid(dd->out)};
        VkBool32 sup = VK_FALSE;
        if (((PFN_CreateXlibSurface)inst->createXlibSurface)(inst->instance, &xci, nullptr, &dd->outSurface) ==
                VK_SUCCESS &&
            inst->d.GetPhysicalDeviceSurfaceSupportKHR(dd->phys, dd->gfxFamily, dd->outSurface, &sup) == VK_SUCCESS &&
            sup) {
          dd->outState = 1;
        } else {
          Log(0, "own output window: cannot present to it, using the game window");
          if (dd->outSurface) inst->d.DestroySurfaceKHR(inst->instance, dd->outSurface, nullptr);
          dd->outSurface = VK_NULL_HANDLE;
          DestroyOutputWindow(dd->out);
          dd->out = nullptr;
        }
      }
    }
  }
  const bool useOwn = wantOwn && dd->outState == 1;
  if (dd->out) SetOutputWindowVisible(dd->out, useOwn);
  const VkSurfaceKHR realSurface = useOwn ? dd->outSurface : ci->surface;
  VkSurfaceCapabilitiesKHR caps{};
  inst->d.GetPhysicalDeviceSurfaceCapabilitiesKHR(dd->phys, realSurface, &caps);
  VkBool32 presentOk = VK_FALSE;
  if (dd->gfxFamily != UINT32_MAX)
    inst->d.GetPhysicalDeviceSurfaceSupportKHR(dd->phys, dd->gfxFamily, realSurface, &presentOk);
  if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT) || dd->gfxFamily == UINT32_MAX || !presentOk ||
      !dd->gfxQueue) {
    Log(0, "surface cannot be used by the presenter (transfer dst %d, graphics queue %d, present support %d): "
        "3D disabled for this swapchain", !!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT),
        dd->gfxQueue != VK_NULL_HANDLE, presentOk);
    return dd->d.CreateSwapchainKHR(device, ci, a, pSwapchain);
  }

  VkExtent2D rext = caps.currentExtent;
  if (rext.width == 0xFFFFFFFFu) {
    rext = ci->imageExtent;
    rext.width = std::clamp(rext.width, caps.minImageExtent.width, caps.maxImageExtent.width);
    rext.height = std::clamp(rext.height, caps.minImageExtent.height, caps.maxImageExtent.height);
  }

  VkSwapchainCreateInfoKHR rci = *ci;
  rci.surface = realSurface;
  rci.imageExtent = rext;
  // the format the game asked for must exist on our surface; otherwise pick one and blit
  VkFormat realFormat = ci->imageFormat;
  VkColorSpaceKHR realSpace = ci->imageColorSpace;
  {
    uint32_t nf = 0;
    inst->d.GetPhysicalDeviceSurfaceFormatsKHR(dd->phys, realSurface, &nf, nullptr);
    std::vector<VkSurfaceFormatKHR> fmts(nf);
    inst->d.GetPhysicalDeviceSurfaceFormatsKHR(dd->phys, realSurface, &nf, fmts.data());
    bool found = false;
    for (auto& f : fmts) found |= f.format == realFormat && f.colorSpace == realSpace;
    if (!found && nf) {
      realFormat = fmts[0].format;
      realSpace = fmts[0].colorSpace;
      for (auto& f : fmts)
        if (f.format == VK_FORMAT_B8G8R8A8_UNORM) { realFormat = f.format; realSpace = f.colorSpace; }
    }
  }
  rci.imageFormat = realFormat;
  rci.imageColorSpace = realSpace;
  rci.flags &= ~VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR;  // we only copy into our images
  rci.pNext = nullptr;
  // the real images are only used by our presenter queue (graphics family)
  rci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
  rci.queueFamilyIndexCount = 0;
  rci.pQueueFamilyIndices = nullptr;
  rci.imageArrayLayers = 1;
  if (ci->oldSwapchain) {  // oldSwapchain must belong to the same surface
    Swapchain* old = FindSwapchain(dd, ci->oldSwapchain);
    if (old && old->onOwn != useOwn) rci.oldSwapchain = VK_NULL_HANDLE;
  }
  rci.compositeAlpha = (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)
                           ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR : ci->compositeAlpha;
  rci.preTransform = caps.currentTransform;
  rci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  // vsync is what makes frame-sequential 3D work: always FIFO, one image per refresh
  rci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
  rci.minImageCount = std::max<uint32_t>(uint32_t(Cfg().presentImages), caps.minImageCount);
  if (caps.maxImageCount) rci.minImageCount = std::min(rci.minImageCount, caps.maxImageCount);

  VkResult r = dd->d.CreateSwapchainKHR(device, &rci, a, pSwapchain);
  if (r != VK_SUCCESS) return r;

  auto* sc = new Swapchain();
  sc->handle = *pSwapchain;
  sc->format = ci->imageFormat;
  sc->realFormat = realFormat;
  sc->formatDiffers = realFormat != ci->imageFormat;
  sc->onOwn = useOwn;
  sc->vext = ci->imageExtent;
  dd->ssGameW = ci->imageExtent.width;
  dd->ssGameH = ci->imageExtent.height;
  if (dd->depthArmed) {
    EnsureDepthBuffer(dd, sc->vext);
    // HUD separation: the copy of the scene without HUD (the game's back buffer, 4 bytes per pixel)
    VkDeviceSize snapNeed = VkDeviceSize(sc->vext.width) * sc->vext.height * 4;
    VkBuffer nb = VK_NULL_HANDLE;
    VkDeviceMemory nm = VK_NULL_HANDLE;
    VkDeviceAddress na = 0;
    bool grow = dd->snapSize < snapNeed * kSnapSlots;
    if (grow && !CreateDevBuf(dd, snapNeed * kSnapSlots,
                              VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, &nb, &nm, &na))
      grow = false;
    std::lock_guard<std::mutex> l(dd->depthLock);
    dd->gameExt = sc->vext;
    dd->scFormat = sc->format;
    if (grow) {
      if (dd->snapBuf) dd->retiredBufs.push_back({dd->snapBuf, dd->snapMem});
      dd->snapBuf = nb;
      dd->snapMem = nm;
      dd->snapAddr = na;
      dd->snapSize = snapNeed * kSnapSlots;
    }
    dd->snapSlotBytes = dd->snapSize >= snapNeed * kSnapSlots ? snapNeed : 0;
    for (auto& f : dd->slotFrame) f = 0;
    dd->bbImg = dd->lastColorImg = VK_NULL_HANDLE;  // learnt again for this swapchain
    dd->bbUsable = false;
    dd->bbSet.clear();
    dd->bbHist.clear();
  }
  sc->rext = rext;
  sc->srcOff = {0, 0};
  sc->srcExt = sc->vext;
  sc->dstOff = {0, 0};
  sc->dstExt = rext;
  {
    double eyeAspect = double(rext.width) / double(rext.height);
    double gameAspect = double(sc->vext.width) / double(sc->vext.height);
    int crop = Cfg().crop;
    bool wide = gameAspect > eyeAspect * 1.25;
    sc->detectOn = crop == 2 || (crop < 0 && wide);
    bool doCrop = crop == 1 || (crop < 0 && wide);
    sc->cx0 = 0; sc->cy0 = 0; sc->cx1 = int(sc->vext.width); sc->cy1 = int(sc->vext.height);
    if (doCrop) {
      uint32_t w = std::min<uint32_t>(sc->vext.width, uint32_t(sc->vext.height * eyeAspect + 0.5));
      sc->cx0 = int((sc->vext.width - w) / 2);
      sc->cx1 = sc->cx0 + int(w);
    }
    ComputeRects(sc);
  }
  uint32_t n = 0;
  dd->d.GetSwapchainImagesKHR(device, sc->handle, &n, nullptr);
  sc->realImages.resize(n);
  dd->d.GetSwapchainImagesKHR(device, sc->handle, &n, sc->realImages.data());

  VkFormatProperties fp{};
  inst->d.GetPhysicalDeviceFormatProperties(dd->phys, sc->format, &fp);
  VkFormatProperties fpr{};
  inst->d.GetPhysicalDeviceFormatProperties(dd->phys, realFormat, &fpr);
  sc->canBlit = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) &&
                (fpr.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT);

  bool ok = true;
  VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  pci.queueFamilyIndex = dd->gfxFamily;
  sc->poolFamily = dd->gfxFamily;
  ok &= dd->d.CreateCommandPool(device, &pci, nullptr, &sc->pool) == VK_SUCCESS;
  ok &= dd->d.CreateCommandPool(device, &pci, nullptr, &sc->presPool) == VK_SUCCESS;

  // virtual images handed to the game
  VkImageFormatListCreateInfo fmtList{VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO};
  bool haveFmtList = false;
  for (auto* p = (const VkBaseInStructure*)ci->pNext; p; p = p->pNext)
    if (p->sType == VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO) {
      fmtList = *(const VkImageFormatListCreateInfo*)p;
      fmtList.pNext = nullptr;
      haveFmtList = true;
    }
  VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  if (ci->flags & VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR) {
    ici.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
    if (haveFmtList) ici.pNext = &fmtList;
  }
  ici.imageType = VK_IMAGE_TYPE_2D;
  ici.format = ci->imageFormat;
  ici.extent = {ci->imageExtent.width, ci->imageExtent.height, 1};
  ici.mipLevels = 1;
  ici.arrayLayers = std::max(1u, ci->imageArrayLayers);
  ici.samples = VK_SAMPLE_COUNT_1_BIT;
  ici.tiling = VK_IMAGE_TILING_OPTIMAL;
  ici.usage = ci->imageUsage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
  ici.sharingMode = ci->imageSharingMode;
  ici.queueFamilyIndexCount = ci->queueFamilyIndexCount;
  ici.pQueueFamilyIndices = ci->pQueueFamilyIndices;
  ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

  uint32_t count = std::max(ci->minImageCount, 3u);
  sc->v.resize(count);
  for (auto& v : sc->v) {
    ok &= CreateImageMem(dd, ici, &v.image, &v.mem);
    if (dd->depthArmed && v.image) {
      std::lock_guard<std::mutex> l(dd->depthLock);
      dd->presentedImgs.insert(v.image);
    }
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    ok &= dd->d.CreateFence(device, &fci, nullptr, &v.fence) == VK_SUCCESS;
    ok &= AllocCmd(dd, sc->pool, &v.cmd);
    ok &= AllocCmd(dd, sc->pool, &v.cmd2);
  }
  // stereo pairs
  VkImageCreateInfo sci = ici;
  sci.format = realFormat;
  sci.pNext = nullptr;
  sci.flags = 0;
  sci.extent = {rext.width, rext.height, 1};
  sci.arrayLayers = 1;
  sci.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  sci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  sci.queueFamilyIndexCount = 0;
  sci.pQueueFamilyIndices = nullptr;
  for (auto& s : sc->slots) {
    for (int e = 0; e < 2; ++e) ok &= CreateImageMem(dd, sci, &s.img[e], &s.mem[e]);
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    ok &= dd->d.CreateFence(device, &fci, nullptr, &s.written) == VK_SUCCESS;
  }
  // presenter ring
  for (auto& e : sc->ring) {
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    ok &= dd->d.CreateFence(device, &fci, nullptr, &e.fence) == VK_SUCCESS;
    VkSemaphoreCreateInfo semci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    ok &= dd->d.CreateSemaphore(device, &semci, nullptr, &e.acq) == VK_SUCCESS;
    ok &= dd->d.CreateSemaphore(device, &semci, nullptr, &e.done) == VK_SUCCESS;
    ok &= AllocCmd(dd, sc->presPool, &e.cmd);
  }
  // pairs start black, in GENERAL layout for good
  if (ok) {
    VkCommandBuffer cb = VK_NULL_HANDLE;
    ok &= AllocCmd(dd, sc->pool, &cb);
    if (ok) {
      VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
      bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
      dd->d.BeginCommandBuffer(cb, &bi);
      VkClearColorValue black{};
      VkImageSubresourceRange whole{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
      for (auto& s : sc->slots)
        for (int e = 0; e < 2; ++e) {
          Barrier(dd, cb, s.img[e], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                  VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
          dd->d.CmdClearColorImage(cb, s.img[e], VK_IMAGE_LAYOUT_GENERAL, &black, 1, &whole);
        }
      VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
      dd->d.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0,
                               nullptr, 0, nullptr);
      dd->d.EndCommandBuffer(cb);
      VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
      si.commandBufferCount = 1;
      si.pCommandBuffers = &cb;
      std::lock_guard<std::mutex> l(GetQueueInfo(dd, dd->gfxQueue)->m);
      ok &= dd->d.QueueSubmit(dd->gfxQueue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS;
      dd->d.QueueWaitIdle(dd->gfxQueue);
      dd->d.FreeCommandBuffers(device, sc->pool, 1, &cb);
    }
  }

  if (!ok) {
    Log(0, "failed to create virtual swapchain resources");
    DestroySwapchainResources(dd, sc);
    delete sc;
    dd->d.DestroySwapchainKHR(device, *pSwapchain, a);
    *pSwapchain = VK_NULL_HANDLE;
    return VK_ERROR_OUT_OF_DEVICE_MEMORY;
  }
  {
    std::lock_guard<std::mutex> l(dd->swapLock);
    dd->swapchains[sc->handle] = sc;
  }
  ++dd->swapCount;
  Log(1, "swapchain (%s): game %ux%u -> display %ux%u frame-sequential, %u virtual / %u real images (FIFO), "
      "format %d->%d, blit %d",
      useOwn ? "own window" : "game window", sc->vext.width, sc->vext.height, rext.width, rext.height, count, n,
      sc->format, realFormat, sc->canBlit);
  if (Cfg().emitter) SyncStart();
  sc->presThread = std::thread(PresenterMain, dd, sc);
  if (dd->recordResume) {
    dd->recordResume = false;
    sc->rec = CreateRecorder(dd, sc);
  }
  return VK_SUCCESS;
}

Swapchain* FindSwapchain(DeviceData* dd, VkSwapchainKHR h) {
  std::lock_guard<std::mutex> l(dd->swapLock);
  auto it = dd->swapchains.find(h);
  return it == dd->swapchains.end() ? nullptr : it->second;
}

VKAPI_ATTR void VKAPI_CALL hook_DestroySwapchainKHR(VkDevice device, VkSwapchainKHR h, const VkAllocationCallbacks* a) {
  DeviceData* dd = Dev(device);
  Swapchain* sc = nullptr;
  {
    std::lock_guard<std::mutex> l(dd->swapLock);
    auto it = dd->swapchains.find(h);
    if (it != dd->swapchains.end()) {
      sc = it->second;
      dd->swapchains.erase(it);
    }
  }
  bool wasRecording = false;
  if (sc) {
    --dd->swapCount;
    if (sc->rec) {  // keep recording on the next swapchain (resolution change, alt-tab...)
      wasRecording = true;
      DestroyRecorder(sc->rec);
      sc->rec = nullptr;
    }
    StopPresenter(dd, sc);
  }
  if (wasRecording) {  // continue (in a new file) on the swapchain that replaced this one
    Swapchain* other = nullptr;
    {
      std::lock_guard<std::mutex> l(dd->swapLock);
      if (!dd->swapchains.empty()) other = dd->swapchains.begin()->second;
    }
    if (other && !other->rec) other->rec = CreateRecorder(dd, other);
    else dd->recordResume = true;
  }
  if (sc && dd->replay) {
    std::lock_guard<std::mutex> rl(dd->recLock);
    AbortReplayLocked(dd, "swapchain destroyed");
  }
  if (sc && dd->gfxQueue) {
    std::lock_guard<std::mutex> l(GetQueueInfo(dd, dd->gfxQueue)->m);
    dd->d.QueueWaitIdle(dd->gfxQueue);
  }
  dd->d.DestroySwapchainKHR(device, h, a);
  if (sc) {
    DestroySwapchainResources(dd, sc);
    delete sc;
  }
}

VKAPI_ATTR VkResult VKAPI_CALL hook_GetSwapchainImagesKHR(VkDevice device, VkSwapchainKHR h, uint32_t* count,
                                                          VkImage* images) {
  DeviceData* dd = Dev(device);
  Swapchain* sc = FindSwapchain(dd, h);
  if (!sc) return dd->d.GetSwapchainImagesKHR(device, h, count, images);
  uint32_t n = uint32_t(sc->v.size());
  if (!images) {
    *count = n;
    return VK_SUCCESS;
  }
  uint32_t c = std::min(*count, n);
  for (uint32_t i = 0; i < c; ++i) images[i] = sc->v[i].image;
  *count = c;
  return c < n ? VK_INCOMPLETE : VK_SUCCESS;
}

VkResult AcquireVirtual(DeviceData* dd, Swapchain* sc, uint64_t timeout, VkSemaphore sem, VkFence fence,
                        uint32_t* idx) {
  int pe = sc->presError.load();
  if (pe == VK_ERROR_OUT_OF_DATE_KHR || pe == VK_ERROR_SURFACE_LOST_KHR) return VkResult(pe);
  uint32_t i = sc->nextAcquire;
  dd->stage = "game acquire: waiting for the previous copy of this image";
  VkResult w = dd->d.WaitForFences(dd->device, 1, &sc->v[i].fence, VK_TRUE, timeout);
  dd->stage = "game acquire: done";
  if (w == VK_TIMEOUT) return timeout == 0 ? VK_NOT_READY : VK_TIMEOUT;
  if (w != VK_SUCCESS) return w;
  sc->nextAcquire = (i + 1) % uint32_t(sc->v.size());
  if (sem != VK_NULL_HANDLE || fence != VK_NULL_HANDLE) {
    VkQueue q = dd->gfxQueue;
    if (!q) return VK_ERROR_DEVICE_LOST;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.signalSemaphoreCount = sem ? 1 : 0;
    si.pSignalSemaphores = &sem;
    dd->stage = "game acquire: signalling (waiting for queue lock)";
    std::lock_guard<std::mutex> l(GetQueueInfo(dd, q)->m);
    VkResult r = dd->d.QueueSubmit(q, 1, &si, fence);
    dd->stage = "game is rendering";
    if (r != VK_SUCCESS) return r;
  }
  *idx = i;
  return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL hook_AcquireNextImageKHR(VkDevice device, VkSwapchainKHR h, uint64_t timeout,
                                                        VkSemaphore sem, VkFence fence, uint32_t* idx) {
  DeviceData* dd = Dev(device);
  Swapchain* sc = FindSwapchain(dd, h);
  if (!sc) return dd->d.AcquireNextImageKHR(device, h, timeout, sem, fence, idx);
  return AcquireVirtual(dd, sc, timeout, sem, fence, idx);
}
VKAPI_ATTR VkResult VKAPI_CALL hook_AcquireNextImage2KHR(VkDevice device, const VkAcquireNextImageInfoKHR* info,
                                                         uint32_t* idx) {
  DeviceData* dd = Dev(device);
  Swapchain* sc = FindSwapchain(dd, info->swapchain);
  if (!sc) return dd->d.AcquireNextImage2KHR(device, info, idx);
  return AcquireVirtual(dd, sc, info->timeout, info->semaphore, info->fence, idx);
}

// ------------------------------------------------------------------------------------
// Game side: the game's frame becomes one eye (alternate) or both eyes (replay) of a pair
// ------------------------------------------------------------------------------------
// Ctrl+Shift+F11: game image + both eyes of the pair as PPM
struct Capture {
  HostBuf game, eye[2];
  bool on = false;
};
bool BeginCapture(DeviceData* dd, Swapchain* sc, Capture& c, uint64_t frame) {
  if (!TakeDumpRequest(frame)) return false;
  if (!Is32bpp(sc->format) || !Is32bpp(sc->realFormat)) {
    Log(0, "capture: unsupported format %d/%d", sc->format, sc->realFormat);
    return false;
  }
  c.on = CreateHostBuf(dd, VkDeviceSize(sc->vext.width) * sc->vext.height * BytesPerPixel(sc->format), c.game) &&
         CreateHostBuf(dd, VkDeviceSize(sc->rext.width) * sc->rext.height * BytesPerPixel(sc->realFormat), c.eye[0]) &&
         CreateHostBuf(dd, VkDeviceSize(sc->rext.width) * sc->rext.height * BytesPerPixel(sc->realFormat), c.eye[1]);
  return c.on;
}
void RecordCapture(DeviceData* dd, Swapchain* sc, VkCommandBuffer cb, Capture& c, int slot) {
  const VkPipelineStageFlags XFER = VK_PIPELINE_STAGE_TRANSFER_BIT;
  for (int e = 0; e < 2; ++e) {
    Barrier(dd, cb, sc->slots[slot].img[e], VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, XFER,
            VK_ACCESS_TRANSFER_WRITE_BIT, XFER, VK_ACCESS_TRANSFER_READ_BIT);
    CopyToBuf(dd, cb, sc->slots[slot].img[e], VK_IMAGE_LAYOUT_GENERAL, sc->rext, c.eye[e]);
  }
}
void FinishCapture(DeviceData* dd, Swapchain* sc, Capture& c, VkFence wait, uint64_t frame) {
  if (!c.on) return;
  dd->d.WaitForFences(dd->device, 1, &wait, VK_TRUE, UINT64_MAX);
  std::string base = DumpDir() + "/" + GameName();
  // the earlier captures are kept: <game>_1_* is the previous one ... <game>_5_* the oldest
  static const char* kParts[] = {"_game.ppm", "_left.ppm", "_right.ppm", "_info.txt"};
  for (int i = 4; i >= 0; --i)
    for (const char* part : kParts) {
      const std::string from = i ? base + "_" + std::to_string(i) + part : base + part;
      rename(from.c_str(), (base + "_" + std::to_string(i + 1) + part).c_str());
    }
  bool ok = WritePPM(dd, c.game, sc->format, sc->vext, base + "_game.ppm") &&
            WritePPM(dd, c.eye[0], sc->realFormat, sc->rext, base + "_left.ppm") &&
            WritePPM(dd, c.eye[1], sc->realFormat, sc->rext, base + "_right.ppm");
  if (FILE* f = fopen((base + "_info.txt").c_str(), "w")) {
    fprintf(f, "game_image=%ux%u\ndisplay=%ux%u\nsrc=%d,%d %ux%u\ndst=%d,%d %ux%u\nformat=%d\nframe=%llu\n%s\n",
            sc->vext.width, sc->vext.height, sc->rext.width, sc->rext.height, sc->srcOff.x, sc->srcOff.y,
            sc->srcExt.width, sc->srcExt.height, sc->dstOff.x, sc->dstOff.y, sc->dstExt.width, sc->dstExt.height,
            sc->format, (unsigned long long)frame, SyncStatusLine().c_str());
    fclose(f);
  }
  Log(0, ok ? "capture saved: %s_{game,left,right}.ppm" : "capture FAILED: %s", base.c_str());
  FreeHostBuf(dd, c.game);
  FreeHostBuf(dd, c.eye[0]);
  FreeHostBuf(dd, c.eye[1]);
}

void LogStats(DeviceData* dd, Swapchain* sc, bool replayStats) {
  auto now = Clock::now();
  ++sc->statFrames;
  double el = std::chrono::duration<double>(now - sc->statStart).count();
  if (el < 5.0) return;
  uint64_t published;
  {
    std::lock_guard<std::mutex> l(sc->pm);
    published = sc->pairsPublished;
  }
  double pairs = published >= sc->statPublished ? (published - sc->statPublished) / el : 0.0;
  sc->statPublished = published;
  if (dd->screenFix) {  // only when something changed
    uint32_t a = dd->screenFixCount.load(), b = dd->depthOnlyCount.load();
    if (a != dd->lastFixLog[0] || b != dd->lastFixLog[1]) {
      dd->lastFixLog[0] = a;
      dd->lastFixLog[1] = b;
      Log(1, "fix_shadows: %u shaders corrected, %u shadow-map pipelines unshifted, scene viewport %.0f px "
          "(Ctrl+Shift+Pause: %s)", a, b, double(dd->sceneVpW.load()), Cfg().fixShadowsOn ? "on" : "off");
    }
  }
  {  // occlusion queries read by the game, and how many said "hidden"
    if (dd->replay || Cfg().mode == 1) {
      const double fr = std::max(1.0, el * 60.0);
      Log(1, "  frame contents (per frame, approx.): conditional rendering %.1f, indirect draws %.1f, indirect "
          "dispatches %.1f, queries begun %.1f, reset in command buffers %.1f, reset by the CPU %.1f, query results "
          "copied on the GPU %.1f (not forced visible %.1f), reset again for the second eye %.1f, GPU events held for the second eye %.1f/s, command buffers re-recorded before their replay %u, secondary command buffers executed %.1f, stream-out begun %.1f (resuming a counter %.1f), stream-out draws %.1f, compute dispatches %.1f", g_dgCond.exchange(0) / fr, g_dgIndirect.exchange(0) / fr,
          g_dgDispInd.exchange(0) / fr, g_dgQBegin.exchange(0) / fr, g_dgQReset.exchange(0) / fr,
          g_dgHostReset.exchange(0) / fr, g_dgQCopy.exchange(0) / fr, g_dgQCopyNotForced.exchange(0) / fr,
          g_replayQueryResets / fr, g_evHeld.exchange(0) / std::max(el, 0.001), g_dgRerecorded.exchange(0),
          g_dgSecondary.exchange(0) / fr, g_dgXfb.exchange(0) / fr, g_dgXfbResume.exchange(0) / fr,
          g_dgByteCount.exchange(0) / fr, g_dgDispatchN.exchange(0) / fr);
      g_replayQueryResets = 0;
      {
        std::lock_guard<std::mutex> tl(g_tsLock);
        uint32_t dIns = 0, dDrop = 0, dPres = 0;
        {
          std::lock_guard<std::mutex> dl(g_defLock);
          auto it = g_def.find(dd);
          if (it != g_def.end()) {
            dIns = it->second.inserted, dDrop = it->second.dropped, dPres = it->second.atPresent;
            it->second.inserted = it->second.dropped = it->second.atPresent = 0;
          }
        }
        Log(1, "  layer's own work per frame: parameter updates %.1f (pass flags %.1f), HUD snapshots %.1f; GPU time "
            "of the second eye's replay (with the layer's copies) %.2f ms average, %.2f ms max (%u frames); depth "
            "copies left to the submission: %.1f made between submissions, %.1f at the present, %.1f not needed; right eyes with the left eye's HUD (hud_sync) %u",
            g_pfParams.exchange(0) / fr, g_pfCalib.exchange(0) / fr, g_pfSnap.exchange(0) / fr,
            g_ts.n ? g_ts.sumMs / g_ts.n : 0.0, g_ts.maxMs, g_ts.n, dIns / fr, dPres / fr, dDrop / fr,
            dd->hudSyncs.exchange(0));
        g_ts.sumMs = g_ts.maxMs = 0;
        g_ts.n = 0;
      }
    }
    uint64_t n = dd->occReads.exchange(0), z = dd->occZero.exchange(0);
    if (n && dd->occLogTick++ % 12 == 0) {  // first time, then every minute
      Log(1, "occlusion queries: %.0f read/s, %.0f%% hidden%s", n / el, 100.0 * double(z) / double(n),
          Cfg().occlusionVisible ? " (reported visible: occlusion_queries = visible)" :
          " (lights / flares on in one eye only? try occlusion_queries = visible)");
    }
  }
  if (replayStats) {
    uint32_t rf = dd->replayFrames.exchange(0), mf = dd->monoFrames.exchange(0);
    // the game needs GPU results in the middle of its frames: replay cannot work, use alternate
    // only judge real gameplay: menus, intros and loading screens (few shaders so far) often
    // wait for the GPU every frame and would switch good replay games to alternate for good
    if (Cfg().autoSwitch && mf > rf && rf + mf >= 30 && dd->patchedCount.load() >= 60) {
      if (++dd->badReplayWindows >= 2) {
        Log(0, "this game reads back from the GPU every frame (%u of %u frames 2D): switching to alternate "
            "mode (3D at half the game fps). Use mode = alternate in its profile to skip this.", mf, rf + mf);
        AbortReplayLocked(dd, "switching to alternate");
        dd->replay = false;
        dd->recMono = false;
        dd->frame = 0;
      }
    } else {
      dd->badReplayWindows = 0;
    }
    const uint32_t sk = dd->skippedPairs.exchange(0), hp = dd->halfPairs.exchange(0), ha = dd->halfAborts.exchange(0);
    dd->depthCopies = 0;  // (copies of the frames in hybrid: counted by the hybrid stats only)
    std::string extra;
    if (sk) extra += ", " + std::to_string(sk) + " skipped";
    if (hp) extra += ", " + std::to_string(hp) + " as alternate L/R";
    if (const uint32_t fs = dd->fallbackSwitches.exchange(0))
      extra += ", switched to hybrid " + std::to_string(fs) + (fs == 1 ? " time (" : " times (") +
               std::to_string(dd->fallbackFrames.exchange(0)) + " frames in hybrid)";
    Log(1, "game %.1f fps -> %.1f stereo pairs/s [replay: %u frames 3D, %u frames 2D%s] | shaders %u | "
        "sep %.4f conv %.3f%s",
        sc->statFrames / el, pairs, rf, mf - std::min(mf, sk + hp + ha), extra.c_str(),
        dd->patchedCount.load(), Cfg().separation, Cfg().convergence, Cfg().stereo ? "" : " [2D]");
    if (mf) {  // why
      std::string w;
      for (int k = 0; k < 10 && dd->abortWhy[k]; ++k) {  // (the caller holds recLock)
        if (dd->abortCount[k]) w += "\n    " + std::to_string(dd->abortCount[k]) + " x " + dd->abortWhy[k];
        dd->abortCount[k] = 0;
      }
      if (!w.empty()) Log(1, "  replay: frames not replayed (2D or skipped) because:%s", w.c_str());
    }
    if (mf || dd->occPolls.load()) {
      Log(1, "  replay: submissions per frame: %.1f in replayed frames; %.1f (max %u, %.1f command buffers) "
             "when a frame could not be; occlusion polls not ready %u, answered from the first eye %u, "
             "waited for %u (%.1f ms, %u too slow), slowed down %u, answered visible %u; game blocked: %u seen idle, "
             "%u after 1.5 frames, %u times busy (not blocked); given up near DXVK's limit (%u) %u; waits of other "
             "submissions moved to a shadow semaphore %u; frames not replayed because another queue rewrote their data %u; usual pause between submissions %.1f ms",
          rf ? double(dd->subsReplayed) / rf : 0.0, mf ? double(dd->subsAborted) / mf : 0.0, dd->subsAbortMax,
          mf ? double(dd->cbsAborted) / mf : 0.0, dd->occPolls.load(), dd->qcServed.load(), dd->qcWaited.load(),
          dd->qcWaitUs.load() / 1000.0, dd->qcWaitFail.load(), dd->qcThrottled.load(), dd->qcVisible.load(),
          dd->abortQuick.exchange(0), dd->abortLimit.exchange(0), dd->abortBusySpared.exchange(0), dd->queueCap,
          dd->capAborts.exchange(0), dd->waitsRedirected.exchange(0), dd->uploadAborts.exchange(0), dd->submitGapNs.load() / 1e6);
    }
    {
      dd->occPolls = 0;
      dd->qcServed = 0;
      dd->qcVisible = 0;
      dd->qcWaited = 0;
      dd->qcThrottled = 0;
      dd->qcWaitFail = 0;
      dd->qcWaitUs = 0;
      dd->subsReplayed = dd->subsAborted = dd->cbsAborted = 0;
      dd->subsAbortMax = 0;
    }
  } else if (dd->depthMode) {
    const uint32_t copies = dd->depthCopies.exchange(0);
    Log(1, "game %.1f fps -> %.1f stereo pairs/s [%s: depth copies %u (%.1f per frame), projection %s (%u/%u samples)] | "
        "shaders patched %u | sep %.4f conv %.3f%s",
        sc->statFrames / el, pairs, dd->hybrid ? "hybrid" : "depth", copies,
        sc->statFrames ? double(copies) / double(sc->statFrames) : 0.0,
        dd->proj[dd->lastCopyGroup & 3].ok ? "ok" : "not found yet", dd->proj[dd->lastCopyGroup & 3].inliers,
        dd->proj[dd->lastCopyGroup & 3].samples, dd->patchedCount.load(), Cfg().separation, Cfg().convergence,
        Cfg().stereo ? "" : " [2D]");
  } else {
    double fps = sc->statFrames / el;
    if (!dd->hintedDepth && fps > 45 && fps < 66 && !Cfg().inputLayout && dd->presentCount.load() > 1200) {
      dd->hintedDepth = true;
      Log(0, "this game runs at ~60 fps in alternate mode: only %.0f stereo pairs/s. mode = hybrid in its profile "
          "gives one pair per game frame (one real eye, the other rebuilt from the depth buffer)", fps / 2);
    }
    Log(1, "game %.1f fps -> %.1f stereo pairs/s [alternate%s, repeated presents skipped %u] | shaders patched %u, "
        "skipped %u, depth-only pipelines unshifted %u | sep %.4f conv %.3f%s",
        sc->statFrames / el, pairs, Cfg().skipRepeats ? " skip_repeats" : "", dd->repeatFrames.exchange(0),
        dd->patchedCount.load(), dd->skippedCount.load(), dd->depthOnlyCount.load(), Cfg().separation,
        Cfg().convergence, Cfg().stereo ? "" : " [2D]");
    if (const uint32_t ap = g_secApplied.exchange(0)) {
      const uint32_t mi = g_secMissed.exchange(0), sb = g_secSubmits.exchange(0);
      Log(1, "  other device (renders, does not present): %.1f eye changes/s, %.1f presents/s with no frame of it, "
          "%.1f submissions/s; frames identified by semaphore %.1f/s (%.1f signals/s)%s, frames never shown %.1f/s", ap / el, mi / el, sb / el,
          g_presMatches.exchange(0) / el, g_secSignals.exchange(0) / el,
          Cfg().secFrames ? ", each submission a frame shown in order" : "", g_secQDropped.exchange(0) / el);
    }
  }
  sc->statFrames = 0;
  sc->statStart = now;
}

// ------------------------------------------------------------------------------------
// Recording (Ctrl+Shift+F12): every stereo pair is scaled into a full-SBS image on the GPU,
// read back and written as raw BGRA frames, at a constant frame rate, into a FIFO read by
// 3dvision-recorder (ffmpeg + NVENC on the host, outside the game's container).
// ------------------------------------------------------------------------------------
std::string RecordDir() {
  std::string base;
  if (const char* x = getenv("XDG_CACHE_HOME"); x && *x) base = x;
  else if (const char* h = getenv("HOME"); h && *h) base = std::string(h) + "/.cache";
  else base = "/tmp";
  return base + "/3dvision";
}

struct RecBuf {
  VkBuffer buf = VK_NULL_HANDLE;
  VkDeviceMemory mem = VK_NULL_HANDLE;
  void* map = nullptr;
  bool coherent = true;
  VkFence fence = VK_NULL_HANDLE;
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  double t = 0;
  bool busy = false;
};
constexpr int kRecBufs = 4;

struct Recorder {
  DeviceData* dd = nullptr;
  uint32_t w = 0, h = 0;  // per eye
  VkFormat fmt = VK_FORMAT_B8G8R8A8_UNORM;
  VkImage img = VK_NULL_HANDLE;
  VkDeviceMemory imgMem = VK_NULL_HANDLE;
  VkCommandPool pool = VK_NULL_HANDLE;
  RecBuf b[kRecBufs];
  VkDeviceSize frameBytes = 0;
  std::thread th;
  std::mutex m;
  std::condition_variable cv;
  std::vector<int> queue;  // buffers waiting to be written, in order
  bool stop = false;
  double lastCapture = -1;
  std::atomic<uint64_t> captured{0}, dropped{0}, written{0};
  std::atomic<bool> failed{false};  // no recorder: stop capturing
};

void RecorderThread(Recorder* r) {
  RegisterLayerThread();
  pthread_setname_np(pthread_self(), "3dvision-record");
  sigset_t ss;  // a dead reader must not kill the game with SIGPIPE
  sigemptyset(&ss);
  sigaddset(&ss, SIGPIPE);
  pthread_sigmask(SIG_BLOCK, &ss, nullptr);
  DeviceData* dd = r->dd;
  // ask the host recorder to start ffmpeg, then connect to its FIFO
  std::string dir = RecordDir();
  {
    std::string tmp = dir + "/record.start.tmp";
    if (FILE* f = fopen(tmp.c_str(), "w")) {
      fprintf(f, "%s %ux%u %.3f\n", GameName().c_str(), r->w * 2, r->h, Cfg().recordFps);
      fclose(f);
      rename(tmp.c_str(), (dir + "/record.start").c_str());
    }
  }
  int fd = -1;
  bool spawned = false;
  for (int i = 0; i < 160 && fd < 0 && !r->stop; ++i) {  // up to 8 s
    fd = open((dir + "/record.fifo").c_str(), O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd >= 0) break;
    if (i == 10 && !spawned) {
      // no recorder: the game was not started with 3dvision-run. Start it ourselves (works for
      // native games; inside the Steam runtime container the host's ffmpeg may be missing)
      spawned = true;
      const char* home = getenv("HOME");
      std::string exe = std::string(home ? home : "") + "/.local/bin/3dvision-recorder";
      if (access(exe.c_str(), X_OK) == 0) {
        std::string pid = std::to_string(getpid());
        if (fork() == 0) {
          setsid();
          int nul = open("/dev/null", O_RDWR);
          if (nul >= 0) { dup2(nul, 0); dup2(nul, 1); dup2(nul, 2); }
          execl(exe.c_str(), exe.c_str(), "--parent", pid.c_str(), (char*)nullptr);
          _exit(127);
        }
        Log(1, "recording: started %s", exe.c_str());
        // it must see the start request again (it deletes stale ones when it starts)
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        std::string tmp = dir + "/record.start.tmp";
        if (FILE* f = fopen(tmp.c_str(), "w")) {
          fprintf(f, "%s %ux%u %.3f\n", GameName().c_str(), r->w * 2, r->h, Cfg().recordFps);
          fclose(f);
          rename(tmp.c_str(), (dir + "/record.start").c_str());
        }
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  if (fd < 0) {
    r->failed = true;
    Log(0, "recording: 3dvision-recorder is not running and could not be started (start the game with "
           "3dvision-run; see ~/.cache/3dvision/recorder.log). Not recording.");
  } else {
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK);
    fcntl(fd, F_SETPIPE_SZ, 1 << 20);
    Log(0, "recording: started (%ux%u full SBS, %.0f fps)", r->w * 2, r->h, Cfg().recordFps);
  }
  const double period = 1.0 / Cfg().recordFps;
  double t0 = -1;
  int64_t lastIndex = -1;
  bool ok = fd >= 0;
  for (;;) {
    int bi;
    {
      std::unique_lock<std::mutex> l(r->m);
      r->cv.wait(l, [&] { return r->stop || !r->queue.empty(); });
      if (r->queue.empty()) break;  // stop requested and everything written
      bi = r->queue.front();
      r->queue.erase(r->queue.begin());
    }
    RecBuf& rb = r->b[bi];
    dd->d.WaitForFences(dd->device, 1, &rb.fence, VK_TRUE, 2000000000ull);
    if (ok) {
      if (!rb.coherent) {
        VkMappedMemoryRange mr{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
        mr.memory = rb.mem;
        mr.size = VK_WHOLE_SIZE;
        dd->d.InvalidateMappedMemoryRanges(dd->device, 1, &mr);
      }
      // constant frame rate: repeat this frame to fill gaps, drop it if it is early
      if (t0 < 0) t0 = rb.t;
      int64_t idx = int64_t((rb.t - t0) / period + 0.5);
      int64_t n = lastIndex < 0 ? 1 : idx - lastIndex;
      if (n > int64_t(Cfg().recordFps) * 2) n = 1;  // long pause (menu, loading): don't fill it
      for (int64_t k = 0; k < n && ok; ++k) {
        const char* p = (const char*)rb.map;
        size_t left = size_t(r->frameBytes);
        while (left && ok) {
          ssize_t wr = write(fd, p, left);
          if (wr < 0) {
            if (errno == EINTR) continue;
            Log(0, "recording: the recorder stopped (%s)", strerror(errno));
            ok = false;
            r->failed = true;
            break;
          }
          p += wr;
          left -= size_t(wr);
        }
        if (ok) ++r->written;
      }
      if (n > 0) lastIndex = lastIndex < 0 ? 0 : lastIndex + n;
    }
    std::lock_guard<std::mutex> l(r->m);
    rb.busy = false;
  }
  if (fd >= 0) close(fd);  // EOF: ffmpeg finishes the file
  Log(0, "recording: stopped (%llu frames written, %llu game pairs captured, %llu dropped)",
      (unsigned long long)r->written.load(), (unsigned long long)r->captured.load(),
      (unsigned long long)r->dropped.load());
}

void DestroyRecorder(Recorder* r) {
  if (!r) return;
  DeviceData* dd = r->dd;
  {
    std::lock_guard<std::mutex> l(r->m);
    r->stop = true;
  }
  r->cv.notify_all();
  if (r->th.joinable()) r->th.join();
  for (auto& rb : r->b) {
    if (rb.fence) dd->d.WaitForFences(dd->device, 1, &rb.fence, VK_TRUE, 2000000000ull);
    if (rb.map) dd->d.UnmapMemory(dd->device, rb.mem);
    if (rb.buf) dd->d.DestroyBuffer(dd->device, rb.buf, nullptr);
    if (rb.mem) dd->d.FreeMemory(dd->device, rb.mem, nullptr);
    if (rb.fence) dd->d.DestroyFence(dd->device, rb.fence, nullptr);
    if (rb.cmd) dd->d.FreeCommandBuffers(dd->device, r->pool, 1, &rb.cmd);
  }
  if (r->pool) dd->d.DestroyCommandPool(dd->device, r->pool, nullptr);
  if (r->img) dd->d.DestroyImage(dd->device, r->img, nullptr);
  if (r->imgMem) dd->d.FreeMemory(dd->device, r->imgMem, nullptr);
  delete r;
}

Recorder* CreateRecorder(DeviceData* dd, Swapchain* sc) {
  auto* r = new Recorder();
  r->dd = dd;
  r->w = Cfg().recordWidth ? uint32_t(Cfg().recordWidth) & ~1u : sc->rext.width;
  r->h = Cfg().recordHeight ? uint32_t(Cfg().recordHeight) & ~1u : sc->rext.height;
  // keep the encoded values: sRGB swapchains are copied into an sRGB image (no conversion)
  const bool srgb = sc->realFormat == VK_FORMAT_B8G8R8A8_SRGB || sc->realFormat == VK_FORMAT_R8G8B8A8_SRGB;
  r->fmt = srgb ? VK_FORMAT_B8G8R8A8_SRGB : VK_FORMAT_B8G8R8A8_UNORM;
  VkFormatProperties src{}, dst{};
  dd->inst->d.GetPhysicalDeviceFormatProperties(dd->phys, sc->realFormat, &src);
  dd->inst->d.GetPhysicalDeviceFormatProperties(dd->phys, r->fmt, &dst);
  if (!(src.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) ||
      !(dst.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT)) {
    Log(0, "recording: format %d cannot be scaled on this GPU", sc->realFormat);
    delete r;
    return nullptr;
  }
  VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  ici.imageType = VK_IMAGE_TYPE_2D;
  ici.format = r->fmt;
  ici.extent = {r->w * 2, r->h, 1};
  ici.mipLevels = 1;
  ici.arrayLayers = 1;
  ici.samples = VK_SAMPLE_COUNT_1_BIT;
  ici.tiling = VK_IMAGE_TILING_OPTIMAL;
  ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
  bool ok = CreateImageMem(dd, ici, &r->img, &r->imgMem);
  VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  pci.queueFamilyIndex = dd->gfxFamily;
  ok &= dd->d.CreateCommandPool(dd->device, &pci, nullptr, &r->pool) == VK_SUCCESS;
  r->frameBytes = VkDeviceSize(r->w) * 2 * r->h * 4;
  for (auto& rb : r->b) {
    if (!ok) break;
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = r->frameBytes;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    ok &= dd->d.CreateBuffer(dd->device, &bci, nullptr, &rb.buf) == VK_SUCCESS;
    if (!ok) break;
    VkMemoryRequirements req;
    dd->d.GetBufferMemoryRequirements(dd->device, rb.buf, &req);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    // cached memory: the CPU reads it (uncached reads are very slow)
    ai.memoryTypeIndex = FindMemType(dd, req.memoryTypeBits,
                                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
                                     VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (ai.memoryTypeIndex == UINT32_MAX ||
        !(dd->memProps.memoryTypes[ai.memoryTypeIndex].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT))
      ai.memoryTypeIndex = FindMemType(dd, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    ok &= dd->d.AllocateMemory(dd->device, &ai, nullptr, &rb.mem) == VK_SUCCESS;
    if (!ok) break;
    rb.coherent = (dd->memProps.memoryTypes[ai.memoryTypeIndex].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
    dd->d.BindBufferMemory(dd->device, rb.buf, rb.mem, 0);
    ok &= dd->d.MapMemory(dd->device, rb.mem, 0, VK_WHOLE_SIZE, 0, &rb.map) == VK_SUCCESS;
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    ok &= dd->d.CreateFence(dd->device, &fci, nullptr, &rb.fence) == VK_SUCCESS;
    ok &= AllocCmd(dd, r->pool, &rb.cmd);
  }
  mkdir(RecordDir().c_str(), 0755);
  if (!ok) {
    Log(0, "recording: cannot allocate the recording buffers");
    DestroyRecorder(r);
    return nullptr;
  }
  r->th = std::thread(RecorderThread, r);
  return r;
}

void ToggleRecording(DeviceData* dd, Swapchain* sc) {
  if (sc->rec) {
    DestroyRecorder(sc->rec);
    sc->rec = nullptr;
  } else {
    sc->rec = CreateRecorder(dd, sc);
  }
}

// After the game's submits for a pair, on the same queue: pair -> SBS image -> host buffer
#include "stream.inc"

void CapturePair(DeviceData* dd, Swapchain* sc, VkQueue q, int slot) {
  Recorder* r = sc->rec;
  if (!r || r->failed.load()) return;
  double now = NowSeconds();
  const double period = 1.0 / Cfg().recordFps;
  if (r->lastCapture >= 0 && now - r->lastCapture < period * 0.75) return;  // game faster than the video
  int bi = -1;
  {
    std::lock_guard<std::mutex> l(r->m);
    for (int i = 0; i < kRecBufs; ++i)
      if (!r->b[i].busy) { bi = i; break; }
    if (bi < 0) {  // the encoder is behind: drop this pair (the recorder repeats the previous one)
      ++r->dropped;
      return;
    }
    r->b[bi].busy = true;
  }
  r->lastCapture = now;
  RecBuf& rb = r->b[bi];
  dd->d.WaitForFences(dd->device, 1, &rb.fence, VK_TRUE, UINT64_MAX);
  dd->d.ResetFences(dd->device, 1, &rb.fence);
  VkCommandBuffer cb = rb.cmd;
  dd->d.ResetCommandBuffer(cb, 0);
  VkCommandBufferBeginInfo bi2{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi2.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  dd->d.BeginCommandBuffer(cb, &bi2);
  const VkPipelineStageFlags XFER = VK_PIPELINE_STAGE_TRANSFER_BIT;
  Barrier(dd, cb, r->img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, XFER, 0, XFER,
          VK_ACCESS_TRANSFER_WRITE_BIT);
  for (int e = 0; e < 2; ++e) {
    VkImage src = sc->slots[slot].img[e];
    Barrier(dd, cb, src, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, XFER, VK_ACCESS_TRANSFER_WRITE_BIT, XFER,
            VK_ACCESS_TRANSFER_READ_BIT);
    VkImageBlit b{};
    b.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    b.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    b.srcOffsets[1] = {int32_t(sc->rext.width), int32_t(sc->rext.height), 1};
    b.dstOffsets[0] = {int32_t(e * r->w), 0, 0};
    b.dstOffsets[1] = {int32_t((e + 1) * r->w), int32_t(r->h), 1};
    dd->d.CmdBlitImage(cb, src, VK_IMAGE_LAYOUT_GENERAL, r->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b,
                       VK_FILTER_LINEAR);
  }
  Barrier(dd, cb, r->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, XFER,
          VK_ACCESS_TRANSFER_WRITE_BIT, XFER, VK_ACCESS_TRANSFER_READ_BIT);
  VkBufferImageCopy c{};
  c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  c.imageExtent = {r->w * 2, r->h, 1};
  dd->d.CmdCopyImageToBuffer(cb, r->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb.buf, 1, &c);
  VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
  dd->d.CmdPipelineBarrier(cb, XFER, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
  dd->d.EndCommandBuffer(cb);
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1;
  si.pCommandBuffers = &cb;
  VkResult res;
  {
    std::lock_guard<std::mutex> l(GetQueueInfo(dd, q)->m);
    res = dd->d.QueueSubmit(q, 1, &si, rb.fence);
  }
  std::lock_guard<std::mutex> l(r->m);
  if (res != VK_SUCCESS) {
    rb.busy = false;
    return;
  }
  rb.t = now;
  ++r->captured;
  r->queue.push_back(bi);
  r->cv.notify_one();
}

// Alternate mode: even frames = left eye, odd frames = right eye of the same pair.
VkResult PresentAlternate(DeviceData* dd, VkQueue queue, Swapchain* sc, uint32_t idx, const VkSemaphore* waits,
                          uint32_t waitCount) {
  if (idx >= sc->v.size()) return VK_ERROR_OUT_OF_DATE_KHR;
  VImage& vi = sc->v[idx];
  uint64_t frame = dd->frame;
  const bool stereoInput = Cfg().inputLayout != 0;  // every frame is a whole pair (SBS / top-bottom video)
  // another device draws the frames (see SecondaryParamCb): this image goes to the eye its latest frame
  // was drawn for (a frame shown twice, or two frames between presents, no longer swap the eyes)
  if (!stereoInput && g_secFrames.load() && NowNs() - g_secLastNs.load() < 500000000LL) {
    const uint64_t sf = g_secFrames.load();
    if (Cfg().secFrames) {  // the oldest frame not shown yet; none: the same image again
      int eye = -1;
      {
        std::lock_guard<std::mutex> ql(g_secQLock);
        if (!g_secQueue.empty()) {
          eye = g_secQueue.front() ? 1 : 0;
          g_secQueue.pop_front();
        }
      }
      SecTrace("A present (waits, B frame, queue eye, -, -):", int(waitCount), int(sf), eye, 0, 0);
      if (eye < 0) {
        ++dd->repeatFrames;
        std::vector<VkPipelineStageFlags> st(waitCount, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.waitSemaphoreCount = waitCount;
        si.pWaitSemaphores = waits;
        si.pWaitDstStageMask = st.data();
        std::lock_guard<std::mutex> l(GetQueueInfo(dd, queue)->m);
        return waitCount ? dd->d.QueueSubmit(queue, 1, &si, VK_NULL_HANDLE) : VK_SUCCESS;
      }
      dd->secShown = sf;
      if (((frame & 1) != 0) != (eye == 1)) ++frame;
    } else {
    SecTrace("A present (waits, B frame, shown before, repeat, -):", int(waitCount), int(sf), int(dd->secShown),
             sf == dd->secShown ? 1 : 0, 0);
    if (sf == dd->secShown) {  // no new frame of the drawing device since the last present: the same image
      ++dd->repeatFrames;
      std::vector<VkPipelineStageFlags> st(waitCount, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
      VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};  // consume the game's semaphores
      si.waitSemaphoreCount = waitCount;
      si.pWaitSemaphores = waits;
      si.pWaitDstStageMask = st.data();
      std::lock_guard<std::mutex> l(GetQueueInfo(dd, queue)->m);
      return waitCount ? dd->d.QueueSubmit(queue, 1, &si, VK_NULL_HANDLE) : VK_SUCCESS;
    }
    dd->secShown = sf;
    // the eye of the frame this present waited for (shared timeline semaphore), else the latest frame's
    const bool matched = int64_t(NowNs()) - g_presMatchNs.load() < 200000000LL;
    const bool eyeRight = matched ? g_presRight.load() : g_secRight.load();
    if (((frame & 1) != 0) != eyeRight) ++frame;
    }
  }
  if (Cfg().skipRepeats && !stereoInput) {
    // a present with (almost) no GPU work since the previous one shows the same image again:
    // keep the eye and the pair as they are, otherwise the eyes get out of step with the frames
    uint64_t w = dd->work.exchange(0);
    bool repeat = dd->workEma > 0 && double(w) < dd->workEma * 0.25;
    if (!repeat) dd->workEma = dd->workEma > 0 ? dd->workEma * 0.9 + double(w) * 0.1 : double(w);
    if (repeat) {
      ++dd->repeatFrames;
      std::vector<VkPipelineStageFlags> st(waitCount, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
      VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};  // consume the game's semaphores
      si.waitSemaphoreCount = waitCount;
      si.pWaitSemaphores = waits;
      si.pWaitDstStageMask = st.data();
      std::lock_guard<std::mutex> l(GetQueueInfo(dd, queue)->m);
      return waitCount ? dd->d.QueueSubmit(queue, 1, &si, VK_NULL_HANDLE) : VK_SUCCESS;
    }
  }
  const bool right = !stereoInput && (frame & 1) != 0;
  bool both = false;  // first frame after a reset: the pair has no left eye yet
  int slot;
  if (stereoInput) {
    slot = -1;
  } else if (!right) {
    slot = AcquireWriteSlot(dd, sc);
    std::lock_guard<std::mutex> l(sc->pm);
    sc->writing = slot;
  } else {
    std::lock_guard<std::mutex> l(sc->pm);
    slot = sc->writing;
  }
  if (slot < 0) {
    slot = AcquireWriteSlot(dd, sc);
    both = true;
  }
  if (Cfg().zoom != sc->lastZoom) ComputeRects(sc);
  Capture cap;
  if ((right || stereoInput) && BeginCapture(dd, sc, cap, frame) && g_secFrames.load()) {
    g_secTrace0 = int64_t(NowNs());
    g_secTrace = 400;
    Log(1, "---- device order trace (Ctrl+Shift+F11):");
  }
  if (sc->detectOn && !Is32bpp(sc->format)) {
    Log(0, "black-bar detection unavailable for swapchain format %d", sc->format);
    sc->detectOn = false;
  }
  HostBuf det;
  bool detect = !right && sc->detectOn && frame >= sc->nextDetect;
  if (detect) {
    sc->nextDetect = frame + (sc->detections < 20 ? 30 : 240);
    detect = CreateHostBuf(dd, VkDeviceSize(sc->vext.width) * sc->vext.height * BytesPerPixel(sc->format), det);
  }

  dd->stage = "present(alternate): waiting for previous copy";
  dd->d.WaitForFences(dd->device, 1, &vi.fence, VK_TRUE, UINT64_MAX);
  dd->d.ResetFences(dd->device, 1, &vi.fence);
  dd->stage = "present(alternate): recording";
  VkCommandBuffer cb = vi.cmd;
  dd->d.ResetCommandBuffer(cb, 0);
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  dd->d.BeginCommandBuffer(cb, &bi);
  const VkPipelineStageFlags ALL = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, XFER = VK_PIPELINE_STAGE_TRANSFER_BIT;
  Barrier(dd, cb, vi.image, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, ALL,
          VK_ACCESS_MEMORY_WRITE_BIT, XFER, VK_ACCESS_TRANSFER_READ_BIT);
  if (both) {
    WriteEye(dd, sc, cb, vi.image, slot, 0);
    WriteEye(dd, sc, cb, vi.image, slot, 1);
  } else {
    WriteEye(dd, sc, cb, vi.image, slot, right ? 1 : 0);
  }
  if (detect) CopyToBuf(dd, cb, vi.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sc->vext, det);
  if (cap.on) {
    CopyToBuf(dd, cb, vi.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sc->vext, cap.game);
    RecordCapture(dd, sc, cb, cap, slot);
  }
  Barrier(dd, cb, vi.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, XFER, 0,
          VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0);
  // stereo parameters for the NEXT frame, ordered on the queue
  if (dd->stereoShaders) UpdateParams(dd, cb, EyeK(frame + 1));
  dd->d.EndCommandBuffer(cb);
  {  // devices that render this game's frames without presenting them: the same eye
    const float kn = EyeK(frame + 1);
    uint32_t bits;
    memcpy(&bits, &kn, 4);
    g_secK = bits;
    ++g_secSeq;
  }

  std::vector<VkPipelineStageFlags> wstages(waitCount, ALL);
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.waitSemaphoreCount = waitCount;
  si.pWaitSemaphores = waits;
  si.pWaitDstStageMask = wstages.data();
  si.commandBufferCount = 1;
  si.pCommandBuffers = &cb;
  QueueInfo* qi = GetQueueInfo(dd, queue);
  VkQueue subQueue = (qi->family == sc->poolFamily || !dd->gfxQueue) ? queue : dd->gfxQueue;
  {
    dd->stage = "present(alternate): submitting copy";
    std::lock_guard<std::mutex> l(GetQueueInfo(dd, subQueue)->m);
    VkResult sr = dd->d.QueueSubmit(subQueue, 1, &si, vi.fence);
    if (sr != VK_SUCCESS) return sr;
  }
  if (right || both) {
    SignalWritten(dd, subQueue, sc, slot);
    Publish(sc, slot);
    CapturePair(dd, sc, subQueue, slot);
    StreamPair(dd, sc, subQueue, slot);
  }
  FinishCapture(dd, sc, cap, vi.fence, frame);
  if (detect) {
    dd->d.WaitForFences(dd->device, 1, &vi.fence, VK_TRUE, UINT64_MAX);
    DetectBars(dd, sc, det);
    FreeHostBuf(dd, det);
  }
  dd->frame = frame + 1;
  LogStats(dd, sc, false);
  return VK_SUCCESS;
}

// Depth mode: every game frame (rendered mono) becomes a whole pair, both eyes rebuilt from
// the image and the scene's depth buffer by two compute passes.
bool EnsureSynth(DeviceData* dd, Swapchain* sc) {
  if (sc->depthBroken) return false;
  if (sc->work) return true;
  const uint32_t W = sc->vext.width, H = sc->vext.height;
  if (BytesPerPixel(sc->format) != 4 || W > 4096) {
    Log(0, "depth mode: unsupported game image (%ux%u, format %d): the eyes will have no depth", W, H, sc->format);
    sc->depthBroken = true;
    return false;
  }
  VkDeviceSize px = VkDeviceSize(W) * H * 4;
  bool ok = CreateDevBuf(dd, px * 7,  // colour | keys x2 | eyes x2 | last real eyes x2 (hybrid)
                         VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                             VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                         &sc->work, &sc->workMem, &sc->workAddr) && sc->workAddr;
  for (int e = 0; ok && e < 2; ++e) {
    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = sc->format;
    ici.extent = {W, H, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ok = CreateImageMem(dd, ici, &sc->synth[e], &sc->synthMem[e]);
  }
  if (!ok) {
    Log(0, "depth mode: cannot allocate the eye buffers: the eyes will have no depth");
    sc->depthBroken = true;
    return false;
  }
  return true;
}

void BufBarrier(DeviceData* dd, VkCommandBuffer cb, VkPipelineStageFlags src, VkAccessFlags sa,
                VkPipelineStageFlags dst, VkAccessFlags da) {
  VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  mb.srcAccessMask = sa;
  mb.dstAccessMask = da;
  dd->d.CmdPipelineBarrier(cb, src, dst, 0, 1, &mb, 0, nullptr, 0, nullptr);
}

// depth machinery, once per presented frame: projection fit, main depth class, stage counting;
// returns the scene stages copied in this frame
uint32_t DepthFrameStart(DeviceData* dd, uint64_t frame) {
  if (frame >= dd->lastFitFrame + 3 || !dd->proj[dd->lastCopyGroup & 3].ok) {
    FitProjection(dd);
    dd->lastFitFrame = frame;
  }
  if (frame >= dd->lastClassFrame + 15) {
    UpdateMainDepthClass(dd);
    dd->lastClassFrame = frame;
  }
  const uint64_t sfa = dd->stageFrameAt.load();
  if (sfa == UINT64_MAX || frame > sfa + 10) {  // (unless the passes tell where frames begin)
    dd->calibGroup = 0;  // the next frame's scene stages count from 0
    std::lock_guard<std::mutex> l(dd->depthLock);
    for (auto& im : dd->stageImg) im = VK_NULL_HANDLE;
  }
  return dd->copiedStages.exchange(0);
}

// The two eyes of one game image built from its depth (depth / hybrid mode, and the frames replay
// could not repeat with replay_2d_frames = hybrid). img is in TRANSFER_SRC_OPTIMAL. hyb: img is the
// real image of realEye and only the other eye is rebuilt (else both, from an unshifted image).
void RecordSynth(DeviceData* dd, Swapchain* sc, VkCommandBuffer cb, VkImage img, int slot, uint64_t frame,
                 uint32_t copied, bool synth, bool hyb, int realEye) {
  const VkPipelineStageFlags ALL = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, XFER = VK_PIPELINE_STAGE_TRANSFER_BIT,
                             CS = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
  (void)ALL;
  // the scene's depth must come from THIS frame: menus and loading screens draw no 3D scene, and
  // the depth of the last one would warp them
  const uint64_t lastDepth = dd->lastDepthFrame.load();
  const bool fresh = lastDepth != UINT64_MAX && lastDepth + 1 >= frame;
  // hybrid: this frame was rendered for one eye (as in alternate); the other eye is rebuilt from it
  const int otherEye = 1 - realEye;
  if (synth) {
    const uint32_t W = sc->vext.width, H = sc->vext.height;
    const VkDeviceSize px = VkDeviceSize(W) * H * 4;
    // previous frame's readers of the work buffer are done (same queue, fence-ordered), but make
    // the dependency explicit
    BufBarrier(dd, cb, XFER | CS, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT, XFER | CS,
               VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    VkBufferImageCopy r{};
    r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.imageExtent = {W, H, 1};
    dd->d.CmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sc->work, 1, &r);
    dd->d.CmdFillBuffer(cb, sc->work, px, px * 2, 0);
    SynthPC pc{};
    pc.color = sc->workAddr;
    {
      std::lock_guard<std::mutex> l(dd->depthLock);
      pc.depth = dd->depthAddr;
    }
    pc.keys = sc->workAddr + px;
    pc.outc = sc->workAddr + px * 3;
    pc.meta = dd->metaAddr;
    pc.prev = sc->workAddr + px * 5;
    pc.stats = dd->paramAddr + kStatsOffset;
    {
      std::lock_guard<std::mutex> l(dd->depthLock);
      // the setting changed (profile, Ctrl+Shift+Scroll Lock): learn again
      const int hudCfg = (Cfg().hudSeparation ? 1 : 0) | (Cfg().hudSplit << 1);
      if (hudCfg != dd->lastHudCfg) {
        dd->lastHudCfg = hudCfg;
        dd->snapBad = false;
        dd->loggedSnap = false;
        dd->autoSplit = 1;
        dd->splitConfirmed = false;
        dd->snapTried = dd->snapMatched = 0;
      }
      if (dd->snapBad && frame >= dd->snapBadUntil) dd->snapBad = false;  // try again now and then
      pc.snap = dd->snapAddr;
      // the copies of the last few frames: the shader uses the one that matches this image
      for (uint32_t k = 0; k < kSnapSlots; ++k) {
        const uint64_t f = dd->slotFrame[k].load();
        if (f && f + 6 >= frame + 1) pc.snapMask |= 1u << k;
      }
      pc.snapStride = uint32_t(dd->snapSlotBytes / 4);
      const bool use = Cfg().hudSeparation && dd->bbUsable && !dd->snapBad && pc.snapMask &&
                       dd->snapSlotBytes == VkDeviceSize(W) * H * 4;
      pc.snapFlags = (use ? 1u : 0u) | (dd->bbSwapRB ? 2u : 0u) | (dd->bb10 ? 4u : 0u);
      if (use && !dd->loggedSnap) {
        dd->loggedSnap = true;
        Log(1, "HUD separation: on (scene copied after back buffer draw %u, before the HUD; the HUD stays on the "
               "screen plane)", SplitDraw(dd));
      }
    }
    pc.W = W;
    pc.H = H;
    // the stages copied in this frame that have a known projection: the shader combines them
    uint32_t stages = copied, metaTail[12] = {};
    VkDeviceSize strideBytes;
    {
      std::lock_guard<std::mutex> l(dd->depthLock);
      strideBytes = dd->depthCap;
    }
    for (uint32_t g = 0; g < 4; ++g) {
      const DeviceData::Proj& pj = dd->proj[g];
      if (!pj.ok) stages &= ~(1u << g);
      memcpy(&metaTail[g], &pj.A, 4);
      memcpy(&metaTail[4 + g], &pj.B, 4);
    }
    metaTail[8] = stages;
    metaTail[9] = uint32_t(strideBytes / 4);
    // orientation: compare how many depth edges also are colour edges, as is and upside down
    if (dd->paramMap && frame >= dd->lastFlipCheck + 30) {
      dd->lastFlipCheck = frame;
      volatile uint32_t* st = (volatile uint32_t*)((char*)dd->paramMap + kStatsOffset);
      uint32_t eA = st[0], hA = st[1], eB = st[2], hB = st[3], sTot = st[4], sHud = st[5], matched = st[16], still = st[17];
      st[0] = st[1] = st[2] = st[3] = st[4] = st[5] = st[16] = st[17] = 0;
      static const bool snapDbg = getenv("NV3D_SNAPDBG") != nullptr;
      if (snapDbg)
        Log(1, "snapdbg still %u tried %u matched %u+%u n %u cur %u %u %u prev %u %u %u", still, dd->snapTried,
            dd->snapMatched, matched, st[11], st[8], st[9], st[10], st[12], st[13], st[14]);
      {
        std::lock_guard<std::mutex> l(dd->depthLock);
        dd->snapMatched += matched;
        dd->snapTried -= std::min(dd->snapTried, still);  // still images do not tell
        // HUD separation sanity: the "HUD" (what changed after the copy) must be a small part of the
        // image, and some copy must match the frames; else the copy was taken at the wrong point
        // (automatic: try after the next draw) or this game does not draw "scene, then HUD"
        const bool tooMuchHud = sTot >= 200 && sHud * 10 > sTot * 4;
        const bool noMatch = dd->snapTried >= 120 && dd->snapMatched * 5 < dd->snapTried;
        if (dd->snapTried >= 120 && !tooMuchHud && !noMatch && dd->snapMatched * 10 >= dd->snapTried * 9)
          dd->splitConfirmed = true;
        if ((tooMuchHud || noMatch) && dd->splitConfirmed) {
          // a split point that worked: a bad window is a passing scene (loading, menus, a cutscene
          // between two missions), not a wrong split. Moving it then made EDF 6's markers double from
          // the second mission on (copy after draw 2: a marker drawn before it).
          Log(2, "HUD separation: a bad window of frames (%u of %u matched), keeping the split after draw %u",
              dd->snapMatched, dd->snapTried, SplitDraw(dd));
          dd->snapTried = dd->snapMatched = 0;
          dd->snapTaken = 0;
        } else if (dd->snapTried >= 120 && !tooMuchHud && !noMatch) {
          if (dd->snapMatched * 10 < dd->snapTried * 9 || dd->traceFrames.load() > 0)
            Log(1, "HUD separation: a copy matched %u of %u frames (split after back buffer draw %u; %u copies taken)",
                dd->snapMatched, dd->snapTried, SplitDraw(dd), dd->snapTaken.exchange(0));
          dd->snapTried = dd->snapMatched = 0;
          dd->snapTaken = 0;
        }
        if ((tooMuchHud || noMatch) && !dd->snapBad && !dd->splitConfirmed) {
          const char* why = tooMuchHud ? "too much of the image changed after the copy" : "no copy matches the frames";
          if (Cfg().hudSplit == 0 && dd->autoSplit < 6) {
            ++dd->autoSplit;
            Log(1, "HUD separation: %s; now trying the copy after back buffer draw %u", why, dd->autoSplit);
          } else {
            Log(1, "HUD separation: off for now (%s: not a scene + HUD back buffer, or another split point is needed: "
                   "Ctrl+Shift+Scroll Lock)", why);
            dd->snapBad = true;
            dd->snapBadUntil = frame + 1800;
            dd->autoSplit = 1;
          }
          dd->loggedSnap = false;
          dd->snapTried = dd->snapMatched = 0;
        }
      }
      if (eA >= 200 && eB >= 200) {
        double rA = double(hA) / eA, rB = double(hB) / eB;
        int vote = rB > rA * 1.3 + 0.02 ? 1 : rA > rB * 1.3 + 0.02 ? 0 : -1;
        if (vote < 0 || uint32_t(vote) == dd->depthFlip) {
          dd->flipVotes = 0;
        } else if (++dd->flipVotes >= 3) {
          dd->depthFlip = uint32_t(vote);
          dd->flipVotes = 0;
          Log(1, "depth mode: the depth buffer is %s (edges matching the image: %.0f%% as is, %.0f%% flipped)",
              vote ? "upside down: flipped" : "upright", rA * 100, rB * 100);
        }
      }
    }
    metaTail[10] = dd->depthFlip;
    metaTail[11] = Cfg().depthNearest ? 1u : 0u;
    dd->d.CmdUpdateBuffer(cb, dd->metaBuf, 64, sizeof(metaTail), metaTail);
    bool on = stages != 0 && pc.depth && dd->depthCopies.load() > 0 && fresh;
    pc.a = 0.0f;
    pc.b = on ? 1.0f : 0.0f;  // 0: no depth this frame, both eyes = the game image
    pc.kL = EyeK(0);
    pc.kR = EyeK(1);
    if (hyb) {  // shifts relative to the eye the image was rendered for
      float kReal = EyeK(uint64_t(realEye));
      pc.kL -= kReal;
      pc.kR -= kReal;
      pc.hyb = (sc->prevValid[otherEye] ? 1u : 0u) | (sc->prevValid[realEye] ? 2u : 0u) | (uint32_t(realEye) << 4);
    }
    pc.conv = Cfg().convergence;
    // (hybrid: from one eye to the other; objects very close to the camera need big shifts, and a
    // clamped shift would not match the real eye: they would tremble)
    pc.maxShift = float(W) * (hyb ? 0.5f : 0.1f);
    static const bool show = getenv("NV3D_DEPTH_SHOW") && getenv("NV3D_DEPTH_SHOW")[0] == '1';
    if (show) pc.maxShift = -1.0f;  // debug: show the captured depth
    const bool compute = !hyb || on || show;
    if (compute && (pc.snapFlags & 1u) && dd->paramBuf) {
      dd->d.CmdFillBuffer(cb, dd->paramBuf, kStatsOffset + 32, 32, 0);  // this frame's match counters
      std::lock_guard<std::mutex> l(dd->depthLock);
      ++dd->snapTried;
    } else {
      pc.snapFlags &= ~1u;
    }
    if (compute) {
      BufBarrier(dd, cb, XFER | ALL, VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_MEMORY_WRITE_BIT, CS,
                 VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
      const uint32_t gx = (W + 15) / 16, gy = (H + 15) / 16;
      if (pc.snapFlags & 1u) {  // which copy belongs to this frame (one sample per 16x16 pixels)
        dd->d.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, dd->synthPipe[2]);
        dd->d.CmdPushConstants(cb, dd->synthLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
        dd->d.CmdDispatch(cb, (gx + 15) / 16, (gy + 15) / 16, 1);
        BufBarrier(dd, cb, CS, VK_ACCESS_SHADER_WRITE_BIT, CS, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
      }
      for (int pass = 0; pass < 2; ++pass) {
        dd->d.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, dd->synthPipe[pass]);
        dd->d.CmdPushConstants(cb, dd->synthLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
        dd->d.CmdDispatch(cb, gx, gy, 1);
        BufBarrier(dd, cb, CS, VK_ACCESS_SHADER_WRITE_BIT, pass == 0 ? CS : XFER,
                   pass == 0 ? (VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT) : VK_ACCESS_TRANSFER_READ_BIT);
      }
    } else {
      BufBarrier(dd, cb, XFER, VK_ACCESS_TRANSFER_WRITE_BIT, XFER,
                 VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    }
    // eye e from buffer offset 'off' through the synth image
    auto writeFromBuf = [&](int e, VkDeviceSize off) {
      Barrier(dd, cb, sc->synth[e], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, XFER,
              VK_ACCESS_TRANSFER_READ_BIT, XFER, VK_ACCESS_TRANSFER_WRITE_BIT);
      VkBufferImageCopy o{};
      o.bufferOffset = off;
      o.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      o.imageExtent = {W, H, 1};
      dd->d.CmdCopyBufferToImage(cb, sc->work, sc->synth[e], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &o);
      Barrier(dd, cb, sc->synth[e], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, XFER,
              VK_ACCESS_TRANSFER_WRITE_BIT, XFER, VK_ACCESS_TRANSFER_READ_BIT);
      WriteEye(dd, sc, cb, sc->synth[e], slot, e);
    };
    if (!hyb) {
      for (int e = 0; e < 2; ++e) writeFromBuf(e, px * 3 + px * VkDeviceSize(e));
    } else {
      // the real eye is the game image itself
      WriteEye(dd, sc, cb, img, slot, realEye);
      if (on || show)
        writeFromBuf(otherEye, px * 3 + px * VkDeviceSize(otherEye));    // rebuilt from this frame's depth
      else if (sc->prevValid[otherEye])
        writeFromBuf(otherEye, px * 5 + px * VkDeviceSize(otherEye));    // no 3D scene: plain alternate
      else
        WriteEye(dd, sc, cb, img, slot, otherEye);
      // keep this real image for the next frames (holes of this eye, menus)
      BufBarrier(dd, cb, XFER | CS, VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT, XFER,
                 VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
      VkBufferCopy keep{0, px * 5 + px * VkDeviceSize(realEye), px};
      dd->d.CmdCopyBuffer(cb, sc->work, sc->work, 1, &keep);
      sc->prevValid[realEye] = true;
    }
  } else {
    WriteEye(dd, sc, cb, img, slot, 0);
    WriteEye(dd, sc, cb, img, slot, 1);
  }
}

// replay_fallback = hybrid. A frame that cannot be replayed (the game reads the GPU in the middle of
// it: EDF 6's acid and explosions) costs a wait and goes as alternate; hybrid mode never holds anything
// back (one real eye per frame, the other rebuilt from its depth), so the game keeps its frame rate.
// So: a frame that fails -> hybrid; and back to replay as soon as a frame goes by in hybrid without
// what made replay fail (a CPU wait for work of that same frame while the game sits still).
// Caller holds recLock; called at the end of a replay present.
void MaybeReplayToHybridLocked(DeviceData* dd, Swapchain* sc, bool failed) {
  dd->failBits = (dd->failBits << 1) | (failed ? 1u : 0u);
  if (!dd->replayHybrid || Cfg().replayFallback != 1 || !Cfg().stereo || sc->halfSlot >= 0) return;
  const int n = __builtin_popcountll(dd->failBits & ((1ull << 60) - 1));
  if (n < Cfg().replayFallbackFails) return;
  if (Clock::now() < dd->noHybridUntil) return;  // (a menu: alternate)
  dd->recCbs.clear();
  dd->recGroups.clear();
  if (dd->gfxQueue) {
    std::lock_guard<std::mutex> l(GetQueueInfo(dd, dd->gfxQueue)->m);
    ReleaseHeldLocked(dd, dd->gfxQueue);
  }
  {
    std::lock_guard<std::mutex> hl(dd->hyLock);
    dd->hySignals.clear();
    dd->hyFences.clear();
  }
  dd->hyBlocks = 0;
  dd->hyClean = 0;
  dd->hyNoScene = 0;
  dd->replay = false;
  dd->recMono = false;
  dd->failBits = 0;
  if (dd->frame & 1) ++dd->frame;  // hybrid: even frames are the left eye (what the shaders hold now)
  sc->prevValid[0] = false;  // (old; the right one is the last replayed frame's)
  dd->depthMode = true;
  ++dd->fallbackSwitches;
  Log(2, "replay: %d of the last 60 frames could not be replayed: hybrid", n);
}
// (end of a hybrid present) back to replay once frames go by without a mid-frame readback, at a
// frame drawn for the left eye
void MaybeHybridToReplay(DeviceData* dd) {
  if (!dd->replayHybrid || dd->replay) return;
  ++dd->fallbackFrames;
  {
    std::lock_guard<std::mutex> hl(dd->hyLock);
    dd->hySignals.clear();  // (a new frame begins)
    dd->hyFences.clear();
  }
  if (dd->hyBlocks.exchange(0)) dd->hyClean = 0;
  else ++dd->hyClean;
  // no 3D scene (menus, pause screens drawn alone, loading): hybrid has nothing to rebuild the other
  // eye from and the menus came out double: back to replay, and its failed frames go as alternate
  // for a while
  const uint64_t ld = dd->lastDepthFrame.load();
  if (ld == UINT64_MAX || ld + 1 < dd->frame) ++dd->hyNoScene;
  else dd->hyNoScene = 0;
  const bool menu = dd->hyNoScene >= 2;
  if (menu) dd->noHybridUntil = Clock::now() + std::chrono::seconds(3);
  if (!menu && Cfg().replayFallback == 1 && dd->hyClean < uint32_t(Cfg().replayFallbackClean)) return;
  if (dd->frame & 1) return;  // (the next frame is a right eye)
  std::lock_guard<std::mutex> rl(dd->recLock);
  dd->depthMode = false;
  dd->recCbs.clear();
  dd->recGroups.clear();
  dd->recMono = false;
  dd->failBits = 0;
  dd->replay = true;
  // (replaySince stays: it is when replay first started. The stall watchdog gives up replay for good
  // if a stall comes within 3 s of it starting, and counting each return from hybrid as a start
  // turned a pause of the game (loading, the window changing) into alternate for good)
  Log(2, "replay: back from hybrid");
}

VkResult PresentDepth(DeviceData* dd, VkQueue queue, Swapchain* sc, uint32_t idx, const VkSemaphore* waits,
                      uint32_t waitCount) {
  if (idx >= sc->v.size()) return VK_ERROR_OUT_OF_DATE_KHR;
  VImage& vi = sc->v[idx];
  const uint64_t frame = dd->frame;
  int slot = AcquireWriteSlot(dd, sc);
  {
    std::lock_guard<std::mutex> l(sc->pm);
    sc->writing = slot;
  }
  if (Cfg().zoom != sc->lastZoom) ComputeRects(sc);
  const bool synth = EnsureSynth(dd, sc);
  Capture cap;
  if (dd->traceFrames.load() > 0) {
    if (--dd->traceFrames == 0) Log(1, "---- end of the pass trace");
    else Log(1, "---- frame %llu", (unsigned long long)dd->frame);
  }
  if (BeginCapture(dd, sc, cap, frame)) {
    dd->traceFrames = std::max(2, Cfg().traceFrames);
    Log(1, "---- pass trace of the next frame (Ctrl+Shift+F11):");
  }
  if (dd->traceFrames.load() > 0 && dd->paramMap) {
    volatile uint32_t* st = (volatile uint32_t*)((char*)dd->paramMap + kStatsOffset);
    Log(1, "  HUD separation, last frame: %u samples, equal to copy 0/1/2: %u %u %u, copy equal to an earlier "
           "frame: %u %u %u", st[11], st[8], st[9], st[10], st[12], st[13], st[14]);
  }
  CbDepth defC;
  uint32_t defStage = 0;
  const bool defNow = DefTake(dd, defC, defStage);  // (before DepthFrameStart: it reads the copied stages)
  const uint32_t copied = DepthFrameStart(dd, frame);

  dd->stage = "present(depth): waiting for previous copy";
  dd->d.WaitForFences(dd->device, 1, &vi.fence, VK_TRUE, UINT64_MAX);
  dd->d.ResetFences(dd->device, 1, &vi.fence);
  dd->stage = "present(depth): recording";
  VkCommandBuffer cb = vi.cmd;
  dd->d.ResetCommandBuffer(cb, 0);
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  dd->d.BeginCommandBuffer(cb, &bi);
  const VkPipelineStageFlags ALL = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, XFER = VK_PIPELINE_STAGE_TRANSFER_BIT;
  if (defNow) RecordDepthCopy(dd, cb, defC, defStage, false);
  Barrier(dd, cb, vi.image, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, ALL,
          VK_ACCESS_MEMORY_WRITE_BIT, XFER, VK_ACCESS_TRANSFER_READ_BIT);
  RecordSynth(dd, sc, cb, vi.image, slot, frame, copied, synth, dd->hybrid, int(frame & 1));
  if (cap.on) {
    CopyToBuf(dd, cb, vi.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sc->vext, cap.game);
    RecordCapture(dd, sc, cb, cap, slot);
  }
  Barrier(dd, cb, vi.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, XFER, 0,
          VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0);
  // hybrid: the next frame is rendered for the other eye (stereo parameters ordered on the queue)
  if (dd->hybrid) {
    // flat_menus: screens without a 3D scene (title, menus, loading) are drawn without stereo shift
    // (games that draw their 2D menus with a perspective camera: they would sit far behind the screen)
    float kNext = EyeK(frame + 1);
    const uint64_t ld = dd->lastDepthFrame.load();
    if (Cfg().flatMenus && (ld == UINT64_MAX || ld + 10 < frame)) kNext = 0.0f;
    UpdateParams(dd, cb, kNext);
  }
  dd->d.EndCommandBuffer(cb);

  std::vector<VkPipelineStageFlags> wstages(waitCount, ALL);
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.waitSemaphoreCount = waitCount;
  si.pWaitSemaphores = waits;
  si.pWaitDstStageMask = wstages.data();
  si.commandBufferCount = 1;
  si.pCommandBuffers = &cb;
  QueueInfo* qi = GetQueueInfo(dd, queue);
  VkQueue subQueue = (qi->family == sc->poolFamily || !dd->gfxQueue) ? queue : dd->gfxQueue;
  {
    dd->stage = "present(depth): submitting";
    std::lock_guard<std::mutex> l(GetQueueInfo(dd, subQueue)->m);
    VkResult sr = dd->d.QueueSubmit(subQueue, 1, &si, vi.fence);
    if (sr != VK_SUCCESS) return sr;
  }
  SignalWritten(dd, subQueue, sc, slot);
  Publish(sc, slot);
  CapturePair(dd, sc, subQueue, slot);
  StreamPair(dd, sc, subQueue, slot);
  FinishCapture(dd, sc, cap, vi.fence, frame);
  dd->frame = frame + 1;
  MaybeHybridToReplay(dd);  // replay_fallback = hybrid
  LogStats(dd, sc, false);
  return VK_SUCCESS;
}

// Replay mode: the game rendered this frame for the left eye. Copy it to the pair's left eye,
// switch the shaders to the right eye, submit the same command buffers again, copy the result
// to the right eye and publish the pair. Caller holds dd->recLock.
// replay with replay_fallback = hybrid and flat_menus: screens without a 3D scene for 10+ frames
// (title, menus, loading) are drawn flat, as hybrid does (EDF 6 draws its title text and logo with
// different stereo depths: the text looked double)
float ReplayEyeK(DeviceData* dd, uint64_t eye) {
  if (dd->replayHybrid && !dd->depthMode && Cfg().flatMenus) {
    uint64_t seen = dd->replaySceneFrame.load();
    const uint64_t ld = dd->lastDepthFrame.load();  // (scene depth copied while in hybrid)
    if (ld != UINT64_MAX) seen = std::max(seen, ld);
    if (seen + 10 < dd->frame) return 0.0f;
  }
  return EyeK(eye);
}

// hud_sync: a game at 120 fps in replay, each frame for one eye (left, then right): the right eye's
// image gets the HUD of the left eye's frame, so the HUD shows the same picture in both eyes. Things
// that move in the HUD (Forza Horizon 4's minimap scrolling with the car) differed between the two
// frames and swayed left and right. The image is in TRANSFER_SRC layout (cb A).
void HudSync(DeviceData* dd, Swapchain* sc, VkCommandBuffer cb, VkImage img, bool leftHalf) {
  if (!dd->synthPipe[4] || !dd->synthLayout || !EnsureSynth(dd, sc)) return;
  const uint32_t W = sc->vext.width, H = sc->vext.height;
  const VkDeviceSize px = VkDeviceSize(W) * H * 4;
  const VkPipelineStageFlags XFER = VK_PIPELINE_STAGE_TRANSFER_BIT, CS = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
  VkBufferImageCopy r{};
  r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  r.imageExtent = {W, H, 1};
  BufBarrier(dd, cb, XFER | CS, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT, XFER,
             VK_ACCESS_TRANSFER_WRITE_BIT);
  if (leftHalf) {  // keep the left eye's image for the next frame
    r.bufferOffset = px * 5;
    dd->d.CmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sc->work, 1, &r);
    sc->hudPrevFrame = dd->frame + 1;
    return;
  }
  if (sc->hudPrevFrame != dd->frame) return;  // (the left eye was not the last frame)
  sc->hudPrevFrame = 0;
  SynthPC pc{};
  {
    std::lock_guard<std::mutex> l(dd->depthLock);
    for (uint32_t k = 0; k < kSnapSlots; ++k) {
      const uint64_t f = dd->slotFrame[k].load();
      if (f && f + 6 >= dd->frame + 1) pc.snapMask |= 1u << k;
    }
    const bool use = Cfg().hudSeparation && dd->bbUsable && pc.snapMask && dd->snapSlotBytes == px;
    if (!use) return;
    pc.snap = dd->snapAddr;
    pc.snapStride = uint32_t(dd->snapSlotBytes / 4);
    pc.snapFlags = 1u | (dd->bbSwapRB ? 2u : 0u) | (dd->bb10 ? 4u : 0u);
  }
  r.bufferOffset = 0;
  dd->d.CmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sc->work, 1, &r);
  dd->d.CmdFillBuffer(cb, dd->paramBuf, kStatsOffset + 80, 48, 0);  // ([20..31] counters)
  pc.color = sc->workAddr;
  pc.prev = sc->workAddr + px * 5;
  pc.outc = sc->workAddr + px * 3;
  pc.stats = dd->paramAddr + kStatsOffset;
  pc.W = W;
  pc.H = H;
  BufBarrier(dd, cb, XFER, VK_ACCESS_TRANSFER_WRITE_BIT, CS, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
  dd->d.CmdPushConstants(cb, dd->synthLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
  dd->d.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, dd->synthPipe[3]);
  dd->d.CmdDispatch(cb, (W / 16 + 15) / 16, (H / 16 + 15) / 16, 1);
  BufBarrier(dd, cb, CS, VK_ACCESS_SHADER_WRITE_BIT, CS, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
  dd->d.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, dd->synthPipe[4]);
  dd->d.CmdDispatch(cb, (W + 15) / 16, (H + 15) / 16, 1);
  BufBarrier(dd, cb, CS, VK_ACCESS_SHADER_WRITE_BIT, XFER, VK_ACCESS_TRANSFER_READ_BIT);
  Barrier(dd, cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, XFER,
          VK_ACCESS_TRANSFER_READ_BIT, XFER, VK_ACCESS_TRANSFER_WRITE_BIT);
  r.bufferOffset = px * 3;
  dd->d.CmdCopyBufferToImage(cb, sc->work, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
  Barrier(dd, cb, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, XFER,
          VK_ACCESS_TRANSFER_WRITE_BIT, XFER, VK_ACCESS_TRANSFER_READ_BIT);
  ++dd->hudSyncs;
}

VkResult PresentReplay(DeviceData* dd, VkQueue queue, Swapchain* sc, uint32_t idx, const VkSemaphore* waits,
                       uint32_t waitCount) {
  QueueInfo* qi = GetQueueInfo(dd, queue);
  std::vector<VkCommandBuffer> cbs;
  cbs.swap(dd->recCbs);
  std::vector<DeviceData::RecGroup> groups;
  groups.swap(dd->recGroups);
  // (the recorded command buffers can come from another queue of the graphics family than the one
  // that presents: they are replayed on the present's queue, after its waits)
  bool doReplay = !dd->recMono && !cbs.empty() && Cfg().stereo &&
                  (Cfg().replayAnyQueue ? qi->family == dd->gfxFamily : queue == dd->gfxQueue);
  if (MaybeSwitchGfxQueueLocked(dd)) {  // (this frame's recording was of the other queue: not replayed)
    cbs.clear();
    groups.clear();
    doReplay = false;
  }
  dd->recMono = false;
  const VkPipelineStageFlags ALL = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, XFER = VK_PIPELINE_STAGE_TRANSFER_BIT;
  std::vector<VkPipelineStageFlags> allStages(waitCount + 1, ALL);
  if (idx >= sc->v.size()) {
    std::lock_guard<std::mutex> l(qi->m);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.waitSemaphoreCount = waitCount;
    si.pWaitSemaphores = waits;
    si.pWaitDstStageMask = allStages.data();
    dd->d.QueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
    ReleaseHeldLocked(dd, queue);
    return VK_ERROR_OUT_OF_DATE_KHR;
  }
  VImage& vi = sc->v[idx];
  // replay_2d_frames = alternate: a frame that could not be replayed gives the left eye only, and
  // the next frame (drawn with the right eye's camera) completes that pair, as alternate would;
  // the frame after that is replayed again
  static const bool testHalves = getenv("NV3D_TEST_HALVES") != nullptr;  // (tests: every frame for one eye)
  if (testHalves) doReplay = false;
  const bool rightHalf = sc->halfSlot >= 0;
  const bool leftHalf = !rightHalf && !doReplay && Cfg().replayMono == 3 && Cfg().stereo;
  if (rightHalf && !doReplay) ++dd->halfAborts;  // (it could not have been replayed either: not shown 2D)
  if (rightHalf) doReplay = false;  // (not a failure: this frame is the right eye)
  int slot = rightHalf ? sc->halfSlot : AcquireWriteSlot(dd, sc);
  if (leftHalf) {
    std::lock_guard<std::mutex> l(sc->pm);
    sc->writing = slot;  // (kept until the right eye arrives)
  }
  dd->stage = "present(replay): waiting for previous copy";
  dd->d.WaitForFences(dd->device, 1, &vi.fence, VK_TRUE, UINT64_MAX);
  dd->d.ResetFences(dd->device, 1, &vi.fence);
  dd->stage = "present(replay): recording";
  if (Cfg().zoom != sc->lastZoom) ComputeRects(sc);
  Capture cap;
  if (dd->traceFrames.load() > 0) {
    if (--dd->traceFrames == 0) Log(1, "---- end of the pass trace");
    else Log(1, "---- frame %llu", (unsigned long long)dd->frame);
  }
  if (BeginCapture(dd, sc, cap, dd->frame) && ReplayHybridCfg()) {
    dd->traceFrames = std::max(2, Cfg().traceFrames);
    Log(1, "---- pass trace of the next frame (Ctrl+Shift+F11):");
  }
  HostBuf det;
  if (sc->detectOn && !Is32bpp(sc->format)) sc->detectOn = false;
  bool detect = sc->detectOn && dd->frame >= sc->nextDetect;
  if (detect) {
    sc->nextDetect = dd->frame + (sc->detections < 20 ? 30 : 240);
    detect = CreateHostBuf(dd, VkDeviceSize(sc->vext.width) * sc->vext.height * BytesPerPixel(sc->format), det);
  }
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

  // A: left eye (+ right eye too if there is no replay this frame)
  VkCommandBuffer a = vi.cmd;
  dd->d.ResetCommandBuffer(a, 0);
  dd->d.BeginCommandBuffer(a, &bi);
  if (doReplay) TsBegin(dd, a, dd->frame);
  Barrier(dd, a, vi.image, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, ALL,
          VK_ACCESS_MEMORY_WRITE_BIT, XFER, VK_ACCESS_TRANSFER_READ_BIT);
  // a frame that could not be replayed (replay_2d_frames): skipped by default, so the last 3D pair
  // stays on screen (showing it flat made the picture flicker between 2D and 3D). Many in a row
  // (menus, loading screens that read the GPU every frame) are shown flat, or the screen would freeze.
  const int prev = sc->replayLast;
  const bool skipPair = !doReplay && !rightHalf && !leftHalf && Cfg().replayMono == 2 && Cfg().stereo && prev >= 0 &&
                        sc->monoRun < 20;
  if (Cfg().hudSync && (leftHalf || rightHalf)) HudSync(dd, sc, a, vi.image, leftHalf);
  if (!skipPair) WriteEye(dd, sc, a, vi.image, slot, rightHalf ? 1 : 0);
  if (rightHalf) {
    sc->halfSlot = -1;
    UpdateParams(dd, a, ReplayEyeK(dd, 0), 1);  // the next frame: left eye first again (and replayed)
    FullBarrier(dd, a);
  } else if (leftHalf) {
    sc->halfSlot = slot;
    ++sc->monoRun;
    ++dd->halfPairs;
  } else if (skipPair) {
    ++sc->monoRun;
    ++dd->skippedPairs;
  } else if (!doReplay) {
    // replay_2d_frames = hold_eye: keep the last pair's right eye (one frame old); after a few such
    // frames in a row the stale eye is worse than 2D
    if (Cfg().replayMono == 1 && prev >= 0 && prev != slot && sc->monoRun < 4) {
      const VkPipelineStageFlags XFER = VK_PIPELINE_STAGE_TRANSFER_BIT;
      VkImage src = sc->slots[prev].img[1], dst = sc->slots[slot].img[1];
      Barrier(dd, a, src, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, ALL, VK_ACCESS_MEMORY_WRITE_BIT, XFER,
              VK_ACCESS_TRANSFER_READ_BIT);
      Barrier(dd, a, dst, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, ALL, VK_ACCESS_MEMORY_WRITE_BIT |
              VK_ACCESS_MEMORY_READ_BIT, XFER, VK_ACCESS_TRANSFER_WRITE_BIT);
      VkImageCopy c{};
      c.srcSubresource = c.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      c.extent = {sc->rext.width, sc->rext.height, 1};
      dd->d.CmdCopyImage(a, src, VK_IMAGE_LAYOUT_GENERAL, dst, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
      Barrier(dd, a, dst, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, XFER, VK_ACCESS_TRANSFER_WRITE_BIT, ALL,
              VK_ACCESS_MEMORY_READ_BIT);
    } else {
      WriteEye(dd, sc, a, vi.image, slot, 1);
    }
    ++sc->monoRun;
  } else {
    sc->monoRun = 0;
  }
  if (!skipPair && !leftHalf) sc->replayLast = slot;
  if (detect) CopyToBuf(dd, a, vi.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sc->vext, det);
  if (cap.on) CopyToBuf(dd, a, vi.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sc->vext, cap.game);
  if (cap.on && !doReplay && !skipPair && !leftHalf) RecordCapture(dd, sc, a, cap, slot);
  Barrier(dd, a, vi.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, XFER, 0, ALL, 0);
  if (leftHalf) {  // the next frame draws the right eye
    UpdateParams(dd, a, ReplayEyeK(dd, 1), 1);
    FullBarrier(dd, a);
  }
  if (doReplay) {
    if (Cfg().replayQueryCache) QcRecordCopies(dd, a);  // the first eye's occlusion query results
    QcResetForReplay(dd, a);  // (queries reset from the CPU: again for the second eye)
    UpdateParams(dd, a, ReplayEyeK(dd, 1), 0);  // right eye (replay_skip_shadows: skip the shadow passes)
    FullBarrier(dd, a);
  }
  dd->d.EndCommandBuffer(a);

  // B: right eye, shaders back to the left eye
  VkCommandBuffer b = vi.cmd2;
  if (doReplay) {
    dd->d.ResetCommandBuffer(b, 0);
    dd->d.BeginCommandBuffer(b, &bi);
    FullBarrier(dd, b);
    Barrier(dd, b, vi.image, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, ALL,
            VK_ACCESS_MEMORY_WRITE_BIT, XFER, VK_ACCESS_TRANSFER_READ_BIT);
    WriteEye(dd, sc, b, vi.image, slot, 1);
    // replay_fallback = hybrid: keep this right eye; a hybrid frame without a 3D scene (a menu)
    // shows it next to its own left eye instead of a copy of the left one
    if (dd->replayHybrid && EnsureSynth(dd, sc)) {
      VkBufferImageCopy kr{};
      kr.bufferOffset = VkDeviceSize(sc->vext.width) * sc->vext.height * 4 * 6;
      kr.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      kr.imageExtent = {sc->vext.width, sc->vext.height, 1};
      BufBarrier(dd, b, ALL, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, XFER, VK_ACCESS_TRANSFER_WRITE_BIT);
      dd->d.CmdCopyImageToBuffer(b, vi.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sc->work, 1, &kr);
      BufBarrier(dd, b, XFER, VK_ACCESS_TRANSFER_WRITE_BIT, ALL, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
      sc->prevValid[1] = true;
    }
    if (cap.on) RecordCapture(dd, sc, b, cap, slot);
    Barrier(dd, b, vi.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, XFER, 0, ALL, 0);
    UpdateParams(dd, b, ReplayEyeK(dd, 0), 1);  // left eye for the next frame
    TsEnd(dd, b, dd->frame);
    dd->d.EndCommandBuffer(b);
  }

  VkSubmitInfo si[3] = {{VK_STRUCTURE_TYPE_SUBMIT_INFO}, {VK_STRUCTURE_TYPE_SUBMIT_INFO}, {VK_STRUCTURE_TYPE_SUBMIT_INFO}};
  si[0].waitSemaphoreCount = waitCount;
  si[0].pWaitSemaphores = waits;
  si[0].pWaitDstStageMask = allStages.data();
  si[0].commandBufferCount = 1;
  si[0].pCommandBuffers = &a;
  uint32_t nsi = 1;
  // the replay, in the game's submissions: each one's held timeline signals right after its
  // command buffers (signal order on one queue covers everything submitted before)
  std::vector<VkSubmitInfo> rs;
  std::vector<VkTimelineSemaphoreSubmitInfo> rtl;
  if (doReplay) {
    rs.push_back(si[0]);
    rtl.reserve(groups.size());
    size_t from = 0;
    for (auto& g : groups) {
      if (g.cbEnd < from || g.cbEnd > cbs.size()) continue;
      VkTimelineSemaphoreSubmitInfo t{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
      t.signalSemaphoreValueCount = uint32_t(g.vals.size());
      t.pSignalSemaphoreValues = g.vals.data();
      rtl.push_back(t);
      VkSubmitInfo x{VK_STRUCTURE_TYPE_SUBMIT_INFO, &rtl.back()};
      x.commandBufferCount = uint32_t(g.cbEnd - from);
      x.pCommandBuffers = cbs.data() + from;
      x.signalSemaphoreCount = uint32_t(g.sems.size());
      x.pSignalSemaphores = g.sems.data();
      rs.push_back(x);
      from = g.cbEnd;
      for (size_t k = 0; k < g.sems.size(); ++k) {  // (signalled here, not again at the end)
        auto h = dd->heldTimeline.find(g.sems[k]);
        if (h != dd->heldTimeline.end() && h->second <= g.vals[k]) dd->heldTimeline.erase(h);
      }
    }
    VkSubmitInfo rest{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    rest.commandBufferCount = uint32_t(cbs.size() - from);
    rest.pCommandBuffers = cbs.data() + from;
    if (rest.commandBufferCount) rs.push_back(rest);
    VkSubmitInfo bi{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    bi.commandBufferCount = 1;
    bi.pCommandBuffers = &b;
    rs.push_back(bi);
  }
  VkFence written = sc->slots[slot].written;
  dd->d.WaitForFences(dd->device, 1, &written, VK_TRUE, 2000000000ull);
  dd->d.ResetFences(dd->device, 1, &written);
  {
    dd->stage = "present(replay): submitting replay";
    std::lock_guard<std::mutex> l(qi->m);
    VkResult sr = doReplay ? dd->d.QueueSubmit(queue, uint32_t(rs.size()), rs.data(), vi.fence)
                           : dd->d.QueueSubmit(queue, nsi, si, vi.fence);
    if (doReplay && sr == VK_SUCCESS) EvReplaySubmitted(dd->frame, vi.fence);
    VkSubmitInfo e{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    if (sr == VK_SUCCESS) sr = dd->d.QueueSubmit(queue, 1, &e, written);
    ReleaseHeldLocked(dd, queue);
    if (sr != VK_SUCCESS) return sr;
  }
  if (!skipPair && !leftHalf) {  // (a skipped frame: the slot stays free, the last pair stays on screen)
    Publish(sc, slot);
    CapturePair(dd, sc, queue, slot);
    StreamPair(dd, sc, queue, slot);
  }
  if (doReplay) {
    ++dd->replayFrames;
    dd->subsReplayed += dd->frameSubmits.load();
  }
  FinishCapture(dd, sc, cap, vi.fence, dd->frame);
  if (detect) {
    dd->d.WaitForFences(dd->device, 1, &vi.fence, VK_TRUE, UINT64_MAX);
    DetectBars(dd, sc, det);
    FreeHostBuf(dd, det);
  }
  ++dd->frame;
  MaybeReplayToHybridLocked(dd, sc, !doReplay && !rightHalf);  // replay_fallback = hybrid
  LogStats(dd, sc, true);
  return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL hook_QueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* pi) {
  DeviceData* dd = Dev(queue);
  std::vector<Swapchain*> scs(pi->swapchainCount, nullptr);
  bool any = false;
  for (uint32_t i = 0; i < pi->swapchainCount; ++i) any |= (scs[i] = FindSwapchain(dd, pi->pSwapchains[i])) != nullptr;
  if (!any) {
    std::lock_guard<std::mutex> l(GetQueueInfo(dd, queue)->m);
    return dd->d.QueuePresentKHR(queue, pi);
  }
  PollControls();
  if (TakeRecordToggle())
    for (Swapchain* sc : scs)
      if (sc) { ToggleRecording(dd, sc); break; }
  // game sync: frames that complete a pair wait until the display took the previous pair
  dd->stage = "present: waiting for the display (game sync)";
  for (Swapchain* sc : scs)
    if (sc && !Cfg().skipRepeats && (dd->replay || dd->depthMode || (dd->frame & 1) || Cfg().inputLayout))
      WaitForDisplay(sc);

  VkResult overall = VK_SUCCESS;
  for (uint32_t i = 0; i < pi->swapchainCount; ++i) {
    const VkSemaphore* waits = i == 0 ? pi->pWaitSemaphores : nullptr;
    uint32_t wc = i == 0 ? pi->waitSemaphoreCount : 0;
    VkResult r;
    if (scs[i] && dd->replay) {
      std::lock_guard<std::mutex> rl(dd->recLock);
      r = PresentReplay(dd, queue, scs[i], pi->pImageIndices[i], waits, wc);
    } else if (scs[i] && dd->depthMode && !Cfg().inputLayout) {
      r = PresentDepth(dd, queue, scs[i], pi->pImageIndices[i], waits, wc);
    } else if (scs[i]) {
      r = PresentAlternate(dd, queue, scs[i], pi->pImageIndices[i], waits, wc);
    } else {
      VkPresentInfoKHR one{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
      one.waitSemaphoreCount = wc;
      one.pWaitSemaphores = waits;
      one.swapchainCount = 1;
      one.pSwapchains = &pi->pSwapchains[i];
      one.pImageIndices = &pi->pImageIndices[i];
      std::lock_guard<std::mutex> l(GetQueueInfo(dd, queue)->m);
      r = dd->d.QueuePresentKHR(queue, &one);
    }
    // errors of the presenter thread (window resized, surface lost) go back to the game
    if (scs[i] && r >= 0) {
      int pe = scs[i]->presError.load();
      if (pe == VK_ERROR_OUT_OF_DATE_KHR || pe == VK_ERROR_SURFACE_LOST_KHR || pe == VK_ERROR_DEVICE_LOST) r = VkResult(pe);
    }
    if (pi->pResults) pi->pResults[i] = r;
    overall = Worse(overall, r);
  }
  ++dd->presentCount;
  {
    const uint64_t nowNs = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                        Clock::now().time_since_epoch()).count());
    const uint64_t prev = dd->lastPresentNs.exchange(nowNs);
    if (prev && nowNs > prev && nowNs - prev < 200000000ull)
      dd->presentGapNs = (dd->presentGapNs.load() * 7 + (nowNs - prev)) / 8;
    // the longest pause between submissions in this frame (smoothed, fast to grow)
    dd->frameSubmits = 0;
    const uint64_t mg = std::min<uint64_t>(dd->frameMaxGapNs.exchange(0), 100000000ull), sg = dd->submitGapNs.load();
    dd->submitGapNs = mg > sg ? (sg + mg) / 2 : (sg * 15 + mg) / 16;
  }
  if (dd->warmupPending) {
    auto now = Clock::now();
    if (dd->firstPresent == Clock::time_point{}) dd->firstPresent = now;
    if ((dd->frame & 1) == 0 && dd->presentCount.load() >= 120 &&
        now - dd->firstPresent > std::chrono::duration<double>(Cfg().replayWarmup)) {
      std::lock_guard<std::mutex> rl(dd->recLock);
      dd->warmupPending = false;
      dd->recCbs.clear();
      dd->recGroups.clear();
      dd->recMono = false;
      dd->frame = 0;
      dd->replaySince = now;
      dd->replay = true;
      Log(1, "warm-up over (%.0f s in alternate): replay mode, both eyes every game frame", Cfg().replayWarmup);
    }
  }
  dd->stage = "game is rendering (between presents)";
  if (dd->out && dd->presentCount % 120 == 1) RaiseOutputWindow(dd->out);
  // optional extra fps cap (game frames per second)
  float lim = Cfg().fpsLimit;
  if (lim > 1.0f) {
    auto now = Clock::now();
    auto period = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(1.0 / lim));
    if (dd->lastPresent != Clock::time_point{} && now < dd->lastPresent + period) {
      std::this_thread::sleep_until(dd->lastPresent + period);
      dd->lastPresent += period;
    } else {
      dd->lastPresent = now;
    }
  }
  return overall;
}

// ------------------------------------------------------------------------------------
// Proc addr
// ------------------------------------------------------------------------------------
// ------------------------------------------------------------------------------------
// replay_skip_shadows (replay mode, per game): shadow maps are the same for both eyes, so the
// second eye's replay skips their passes and samples what the first eye drew. Shadow pass = a
// depth-only dynamic rendering pass whose image does not have the game's aspect ratio (a depth
// pre-pass of the scene does, and is drawn again). Its draws run under conditional rendering on a
// word of the parameter buffer (1 first eye, 0 second eye); a CLEAR load becomes LOAD plus a
// conditional vkCmdClearAttachments, so the second eye keeps the first eye's map. Images drawn by
// more than one pass in a command buffer (several lights in one map), or written outside passes,
// are never skipped. A barrier from UNDEFINED (contents discarded) on a skipped image keeps the
// last layout seen instead, so the map survives until the second eye samples it.
// ------------------------------------------------------------------------------------
VKAPI_ATTR VkResult VKAPI_CALL hook_CreateImageSS(VkDevice device, const VkImageCreateInfo* ci,
                                                  const VkAllocationCallbacks* a, VkImage* img) {
  DeviceData* dd = Dev(device);
  VkResult r = ReplayHybridCfg() ? hook_CreateImage(device, ci, a, img) : dd->d.CreateImage(device, ci, a, img);
  if (r == VK_SUCCESS && dd->ssOn && IsDepthFormat(ci->format) && ci->imageType == VK_IMAGE_TYPE_2D &&
      (ci->usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) && ci->samples == VK_SAMPLE_COUNT_1_BIT) {
    std::lock_guard<std::mutex> l(dd->ssLock);
    dd->ssImgs[*img] = {ci->format, {ci->extent.width, ci->extent.height}};
  }
  return r;
}
VKAPI_ATTR void VKAPI_CALL hook_DestroyImageSS(VkDevice device, VkImage img, const VkAllocationCallbacks* a) {
  DeviceData* dd = Dev(device);
  if (img) {
    std::lock_guard<std::mutex> l(dd->ssLock);
    dd->ssImgs.erase(img);
    dd->ssBad.erase(img);
    dd->ssUsed.erase(img);
    dd->ssLayout.erase(img);
  }
  if (ReplayHybridCfg()) hook_DestroyImage(device, img, a);
  else dd->d.DestroyImage(device, img, a);
}
VKAPI_ATTR VkResult VKAPI_CALL hook_CreateImageViewSS(VkDevice device, const VkImageViewCreateInfo* ci,
                                                      const VkAllocationCallbacks* a, VkImageView* view) {
  DeviceData* dd = Dev(device);
  VkResult r = ReplayHybridCfg() ? hook_CreateImageView(device, ci, a, view) : dd->d.CreateImageView(device, ci, a, view);
  if (r == VK_SUCCESS) {
    std::lock_guard<std::mutex> l(dd->ssLock);
    if (dd->ssImgs.count(ci->image))
      dd->ssViews[*view] = {ci->image, ci->subresourceRange.baseMipLevel, ci->subresourceRange.baseArrayLayer};
  }
  return r;
}
VKAPI_ATTR void VKAPI_CALL hook_DestroyImageViewSS(VkDevice device, VkImageView view, const VkAllocationCallbacks* a) {
  DeviceData* dd = Dev(device);
  if (view) {
    std::lock_guard<std::mutex> l(dd->ssLock);
    dd->ssViews.erase(view);
  }
  if (ReplayHybridCfg()) hook_DestroyImageView(device, view, a);
  else dd->d.DestroyImageView(device, view, a);
}

// begins the pass (maybe as a conditional shadow pass)
void BeginRenderingSS(TlsCb& t, VkCommandBuffer cb, const VkRenderingInfo* ri, bool khr) {
  DeviceData* dd = t.dd;
  CbDepth& st = *t.st;
  if (dd->screenFix) NoteScenePass(dd, ri);
  auto begin = [&](const VkRenderingInfo* r) {
    if (ReplayHybridCfg()) (khr ? hook_CmdBeginRenderingKHR : hook_CmdBeginRendering)(cb, r);  // (depth hooks)
    else (khr && dd->d.CmdBeginRenderingKHR ? dd->d.CmdBeginRenderingKHR : dd->d.CmdBeginRendering)(cb, r);
  };
  st.ssCond = false;
  const VkRenderingAttachmentInfo* da = ri->pDepthAttachment;
  bool cand = dd->ssOn && da && da->imageView && da->resolveMode == VK_RESOLVE_MODE_NONE &&
              da->storeOp == VK_ATTACHMENT_STORE_OP_STORE && ri->viewMask == 0 &&
              !(ri->flags & (VK_RENDERING_SUSPENDING_BIT | VK_RENDERING_RESUMING_BIT |
                             VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT));
  for (uint32_t i = 0; cand && i < ri->colorAttachmentCount; ++i)
    if (ri->pColorAttachments[i].imageView) cand = false;  // draws colour too: not a shadow map
  const VkRenderingAttachmentInfo* sa = ri->pStencilAttachment;
  if (cand && sa && sa->imageView && (sa->imageView != da->imageView || sa->storeOp != VK_ATTACHMENT_STORE_OP_STORE))
    cand = false;
  VkImage img = VK_NULL_HANDLE;
  const char* why = cand ? "" : " (colour, MSAA resolve, secondary command buffers or not stored)";
  if (cand) {
    std::lock_guard<std::mutex> l(dd->ssLock);
    auto v = dd->ssViews.find(da->imageView);
    auto im = v != dd->ssViews.end() ? dd->ssImgs.find(v->second.img) : dd->ssImgs.end();
    if (im == dd->ssImgs.end() || dd->ssBad.count(v->second.img)) {
      why = im == dd->ssImgs.end() ? (v == dd->ssViews.end() ? " (view not known)" : " (image not known)")
                                   : " (written elsewhere / several times)";
      cand = false;
    } else {
      // not the game's aspect ratio (the scene's depth, its pre-pass, half-size copies have it)
      const double gw = dd->ssGameW.load(), gh = dd->ssGameH.load();
      const double ia = double(im->second.ext.width) / std::max(1u, im->second.ext.height);
      cand = gw > 0 && gh > 0 && std::fabs(ia - gw / gh) > 0.1 * (gw / gh);
      if (!cand) why = " (the game's aspect ratio: scene depth)";
      if (cand) {
        img = v->second.img;
        const uint64_t key = uint64_t(uintptr_t(img)) * 1000003ull + v->second.mip * 4099ull + v->second.layer;
        // (a pass that loads continues the map: DXVK splits one D3D11 pass into several; a pass
        // that clears starts a new one)
        const bool fresh = da->loadOp != VK_ATTACHMENT_LOAD_OP_LOAD;
        if (fresh && std::find(st.ssKeys.begin(), st.ssKeys.end(), key) != st.ssKeys.end()) {
          // drawn again in the same command buffer (several lights in one map): never skip it
          dd->ssBad.insert(img);
          dd->ssUsed.erase(img);
          cand = false;
          Log(1, "replay_skip_shadows: shadow map %p is drawn several times per frame: drawn in both eyes",
              (void*)img);
        } else {
          if (fresh) st.ssKeys.push_back(key);
          dd->ssUsed.insert(img);
          dd->ssLayout[img] = da->imageLayout;
        }
      }
    }
  }
  // diagnosis: the first kinds of depth pass seen, and whether they count as shadow maps
  if (dd->ssOn && da && da->imageView && dd->ssLogged.load() < 12) {
    uint32_t colors = 0;
    for (uint32_t i = 0; i < ri->colorAttachmentCount; ++i) colors += ri->pColorAttachments[i].imageView != VK_NULL_HANDLE;
    char key[320];
    snprintf(key, sizeof key, "%ux%u colours %u flags 0x%x load %d store %d layers %u viewMask %u -> %s%s",
             ri->renderArea.extent.width, ri->renderArea.extent.height, colors, unsigned(ri->flags), int(da->loadOp),
             int(da->storeOp), ri->layerCount, ri->viewMask, cand ? "shadow map: skipped in the second eye" : "drawn in both eyes", why);
    static std::mutex m;
    static std::unordered_set<std::string> seen;
    std::lock_guard<std::mutex> l(m);
    if (seen.insert(key).second) {
      ++dd->ssLogged;
      Log(1, "replay_skip_shadows: depth pass %s", key);
    }
  }
  if (!cand) {
    begin(ri);
    return;
  }
  VkRenderingInfo c = *ri;
  VkRenderingAttachmentInfo d = *da, s{};
  const bool clearD = d.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR;
  if (d.loadOp != VK_ATTACHMENT_LOAD_OP_LOAD) d.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
  c.pDepthAttachment = &d;
  bool clearS = false;
  if (sa && sa->imageView) {
    s = *sa;
    clearS = s.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR;
    if (s.loadOp != VK_ATTACHMENT_LOAD_OP_LOAD) s.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    c.pStencilAttachment = &s;
  }
  begin(&c);
  VkConditionalRenderingBeginInfoEXT cr{VK_STRUCTURE_TYPE_CONDITIONAL_RENDERING_BEGIN_INFO_EXT};
  cr.buffer = dd->paramBuf;
  cr.offset = kCondOffset;
  dd->ssBeginCond(cb, &cr);
  st.ssCond = true;
  if (clearD || clearS) {  // the pass's clear, skipped in the second eye like its draws
    VkClearAttachment ca{};
    ca.aspectMask = (clearD ? VK_IMAGE_ASPECT_DEPTH_BIT : 0u) | (clearS ? VK_IMAGE_ASPECT_STENCIL_BIT : 0u);
    ca.clearValue.depthStencil.depth = da->clearValue.depthStencil.depth;
    ca.clearValue.depthStencil.stencil = clearS ? sa->clearValue.depthStencil.stencil : 0;
    VkClearRect rect{ri->renderArea, 0, std::max(1u, ri->layerCount)};
    dd->ssClearAtt(cb, 1, &ca, 1, &rect);
  }
  const uint32_t n = ++dd->ssPasses;
  if (n == 1) Log(1, "replay_skip_shadows: first shadow pass found (%ux%u): skipped in the second eye",
                  ri->renderArea.extent.width, ri->renderArea.extent.height);
}
void EndRenderingSS(TlsCb& t, VkCommandBuffer cb, bool khr) {
  if (t.st->ssCond) {
    t.dd->ssEndCond(cb);
    t.st->ssCond = false;
  }
  if (ReplayHybridCfg()) (khr ? hook_CmdEndRenderingKHR : hook_CmdEndRendering)(cb);  // (depth hooks)
  else (khr && t.dd->d.CmdEndRenderingKHR ? t.dd->d.CmdEndRenderingKHR : t.dd->d.CmdEndRendering)(cb);
}
VKAPI_ATTR void VKAPI_CALL hook_CmdBeginRenderingSS(VkCommandBuffer cb, const VkRenderingInfo* ri) {
  BeginRenderingSS(CbState(cb), cb, ri, false);
}
VKAPI_ATTR void VKAPI_CALL hook_CmdBeginRenderingKHRSS(VkCommandBuffer cb, const VkRenderingInfo* ri) {
  BeginRenderingSS(CbState(cb), cb, ri, true);
}
VKAPI_ATTR void VKAPI_CALL hook_CmdEndRenderingSS(VkCommandBuffer cb) { EndRenderingSS(CbState(cb), cb, false); }
VKAPI_ATTR void VKAPI_CALL hook_CmdEndRenderingKHRSS(VkCommandBuffer cb) { EndRenderingSS(CbState(cb), cb, true); }

// barriers: remember layouts; UNDEFINED -> keep the contents of a skipped shadow map
// (returns true if 'old' was changed)
bool FixBarrierSS(DeviceData* dd, VkImage img, VkImageLayout& old, VkImageLayout nl) {
  std::lock_guard<std::mutex> l(dd->ssLock);
  if (!dd->ssImgs.count(img)) return false;
  bool changed = false;
  auto it = dd->ssLayout.find(img);
  if (old == VK_IMAGE_LAYOUT_UNDEFINED && it != dd->ssLayout.end() && dd->ssUsed.count(img) &&
      it->second != VK_IMAGE_LAYOUT_UNDEFINED) {
    old = it->second;
    changed = true;
  }
  dd->ssLayout[img] = nl;
  return changed;
}
VKAPI_ATTR void VKAPI_CALL hook_CmdPipelineBarrierSS(VkCommandBuffer cb, VkPipelineStageFlags src,
                                                     VkPipelineStageFlags dst, VkDependencyFlags dep, uint32_t mc,
                                                     const VkMemoryBarrier* mb, uint32_t bc,
                                                     const VkBufferMemoryBarrier* bb, uint32_t ic,
                                                     const VkImageMemoryBarrier* ib) {
  DeviceData* dd = Dev(cb);
  std::vector<VkImageMemoryBarrier> v;
  for (uint32_t i = 0; i < ic; ++i) {
    VkImageLayout old = ib[i].oldLayout;
    if (FixBarrierSS(dd, ib[i].image, old, ib[i].newLayout)) {
      if (v.empty()) v.assign(ib, ib + ic);
      v[i].oldLayout = old;
    }
  }
  (ReplayHybridCfg() ? hook_CmdPipelineBarrier : dd->d.CmdPipelineBarrier)(cb, src, dst, dep, mc, mb, bc, bb, ic,
                                                                         v.empty() ? ib : v.data());
}
void Barrier2SS(VkCommandBuffer cb, const VkDependencyInfo* di, bool khr) {
  DeviceData* dd = Dev(cb);
  std::vector<VkImageMemoryBarrier2> v;
  for (uint32_t i = 0; di && i < di->imageMemoryBarrierCount; ++i) {
    const VkImageMemoryBarrier2& b = di->pImageMemoryBarriers[i];
    VkImageLayout old = b.oldLayout;
    if (FixBarrierSS(dd, b.image, old, b.newLayout)) {
      if (v.empty()) v.assign(di->pImageMemoryBarriers, di->pImageMemoryBarriers + di->imageMemoryBarrierCount);
      v[i].oldLayout = old;
    }
  }
  VkDependencyInfo d2;
  if (!v.empty()) {
    d2 = *di;
    d2.pImageMemoryBarriers = v.data();
    di = &d2;
  }
  auto fn = khr ? (dd->d.CmdPipelineBarrier2KHR ? dd->d.CmdPipelineBarrier2KHR : dd->d.CmdPipelineBarrier2)
                : (dd->d.CmdPipelineBarrier2 ? dd->d.CmdPipelineBarrier2 : dd->d.CmdPipelineBarrier2KHR);
  if (ReplayHybridCfg()) (khr ? hook_CmdPipelineBarrier2KHR : hook_CmdPipelineBarrier2)(cb, di);  // (depth hooks)
  else fn(cb, di);
}
VKAPI_ATTR void VKAPI_CALL hook_CmdPipelineBarrier2SS(VkCommandBuffer cb, const VkDependencyInfo* di) {
  Barrier2SS(cb, di, false);
}
VKAPI_ATTR void VKAPI_CALL hook_CmdPipelineBarrier2KHRSS(VkCommandBuffer cb, const VkDependencyInfo* di) {
  Barrier2SS(cb, di, true);
}
// written outside a pass (clear, copy): the second eye cannot skip its passes
void MarkBadSS(DeviceData* dd, VkImage img, const char* how) {
  std::lock_guard<std::mutex> l(dd->ssLock);
  // (only once its passes were seen: DXVK clears / uploads every new image once)
  if (!dd->ssImgs.count(img) || dd->ssBad.count(img) || !dd->ssUsed.count(img)) return;
  dd->ssBad.insert(img);
  if (dd->ssUsed.erase(img))
    Log(1, "replay_skip_shadows: shadow map %p is also written by %s: drawn in both eyes", (void*)img, how);
}
VKAPI_ATTR void VKAPI_CALL hook_CmdClearDepthStencilImageSS(VkCommandBuffer cb, VkImage img, VkImageLayout layout,
                                                            const VkClearDepthStencilValue* v, uint32_t n,
                                                            const VkImageSubresourceRange* r) {
  DeviceData* dd = Dev(cb);
  MarkBadSS(dd, img, "vkCmdClearDepthStencilImage");
  dd->ssClearDS(cb, img, layout, v, n, r);
}
VKAPI_ATTR void VKAPI_CALL hook_CmdCopyImageSS(VkCommandBuffer cb, VkImage src, VkImageLayout sl, VkImage dst,
                                               VkImageLayout dl, uint32_t n, const VkImageCopy* r) {
  DeviceData* dd = Dev(cb);
  MarkBadSS(dd, dst, "a copy");
  (ReplayHybridCfg() ? hook_CmdCopyImage : dd->d.CmdCopyImage)(cb, src, sl, dst, dl, n, r);
}
VKAPI_ATTR void VKAPI_CALL hook_CmdCopyBufferToImageSS(VkCommandBuffer cb, VkBuffer src, VkImage dst,
                                                       VkImageLayout dl, uint32_t n, const VkBufferImageCopy* r) {
  DeviceData* dd = Dev(cb);
  MarkBadSS(dd, dst, "a copy");
  dd->d.CmdCopyBufferToImage(cb, src, dst, dl, n, r);
}

#define DEVICE_HOOKS(X)                                                                          \
  X(DestroyDevice) X(GetDeviceQueue) X(GetDeviceQueue2) X(QueueSubmit) X(QueueSubmit2)          \
  X(QueueSubmit2KHR) X(QueueWaitIdle) X(QueueBindSparse) X(DeviceWaitIdle) X(CreateShaderModule) \
  X(DestroyShaderModule) X(CreateGraphicsPipelines) X(CreateSwapchainKHR) X(DestroySwapchainKHR) \
  X(GetSwapchainImagesKHR) X(AcquireNextImageKHR) X(AcquireNextImage2KHR) X(QueuePresentKHR)       \
  X(CreateQueryPool) X(DestroyQueryPool) X(GetQueryPoolResults) X(CmdCopyQueryPoolResults)       \
  X(CreateRenderPass) X(CreateRenderPass2) X(CreateRenderPass2KHR) X(DestroyRenderPass)
#define REPLAY_HOOKS(X) \
  X(WaitForFences) X(WaitSemaphores) X(WaitSemaphoresKHR) X(CreateSemaphore) X(DestroySemaphore) X(BeginCommandBuffer) \
  X(CmdEndQuery) X(CmdBeginConditionalRenderingEXT) X(CmdResetQueryPool) X(ResetQueryPool) X(ResetQueryPoolEXT) \
  X(CmdBeginQuery) X(CmdDispatchIndirect) X(CmdSetEvent) X(CmdSetEvent2) X(CmdSetEvent2KHR) X(GetEventStatus) \
  X(CmdBeginTransformFeedbackEXT) X(CmdDrawIndirectByteCountEXT)
#define DEPTH_HOOKS(X)                                                                            \
  X(CreateImage) X(DestroyImage) X(CreateImageView) X(DestroyImageView) X(CmdBeginRendering)     \
  X(CmdBeginRenderingKHR) X(CmdEndRendering) X(CmdEndRenderingKHR) X(CmdBeginRenderPass)         \
  X(CmdBeginRenderPass2) X(CmdDraw) X(CmdDrawIndexed) X(CmdDrawIndirect) X(CmdDrawIndexedIndirect) \
  X(CmdDrawIndirectCount) X(CmdDrawIndexedIndirectCount) X(CmdSetViewport) X(CmdSetViewportWithCount)   \
  X(CmdSetViewportWithCountEXT) X(BeginCommandBuffer) X(EndCommandBuffer) X(CmdPipelineBarrier)       \
  X(CmdPipelineBarrier2) X(CmdPipelineBarrier2KHR) X(CmdCopyImage) X(CmdBlitImage) X(CmdCopyImage2)  \
  X(CmdCopyImage2KHR) X(CmdBlitImage2) X(CmdBlitImage2KHR) X(CmdResolveImage) X(CmdResolveImage2)    \
  X(CmdResolveImage2KHR) X(CmdExecuteCommands)

PFN_vkVoidFunction DeviceHook(const char* name) {
#define CHECK(n) if (!strcmp(name, "vk" #n)) return (PFN_vkVoidFunction)&hook_##n;
  if (Cfg().passthrough) return nullptr;  // launchers / helpers: no hooks at all
  if (Cfg().mode == 1) {                 // replay mode needs to see waits and command buffer setup
    REPLAY_HOOKS(CHECK)
  }
  // depth / hybrid (and replay_2d_frames = hybrid): finds and copies the scene's depth buffer.
  // With replay_skip_shadows its hooks of the same functions call these ones (chained)
  const bool depthHooks = Cfg().mode == 2 || Cfg().mode == 3 || ReplayHybridCfg();
  if (Cfg().mode == 1 && Cfg().replaySkipShadows) {  // replay: the second eye skips the shadow passes
#define CHECK_SS(n) if (!strcmp(name, "vk" #n)) return (PFN_vkVoidFunction)&hook_##n##SS;
    CHECK_SS(CreateImage) CHECK_SS(DestroyImage) CHECK_SS(CreateImageView) CHECK_SS(DestroyImageView)
    CHECK_SS(CmdBeginRendering) CHECK_SS(CmdBeginRenderingKHR) CHECK_SS(CmdEndRendering) CHECK_SS(CmdEndRenderingKHR)
    CHECK_SS(CmdPipelineBarrier) CHECK_SS(CmdPipelineBarrier2) CHECK_SS(CmdPipelineBarrier2KHR)
    CHECK_SS(CmdClearDepthStencilImage) CHECK_SS(CmdCopyImage) CHECK_SS(CmdCopyBufferToImage)
#undef CHECK_SS
  }
  if (depthHooks) {
    DEPTH_HOOKS(CHECK)
    if (Cfg().dumpShaders) {  // pass trace of a capture: the pipelines of each pass
      CHECK(CmdBindPipeline) CHECK(CmdDispatch)
    }
  }
  if (Cfg().traceReadback && !depthHooks) {
    CHECK(CreateImage) CHECK(CmdCopyImageToBuffer) CHECK(CmdCopyImageToBuffer2) CHECK(CmdCopyImageToBuffer2KHR)
    CHECK(CmdCopyImage)
  }
  if (!depthHooks && Cfg().fixShadows) {  // scene viewport width (SvPosition correction)
#define CHECK_SF(n) if (!strcmp(name, "vk" #n)) return (PFN_vkVoidFunction)&hook_##n##SF;
    CHECK_SF(CmdBeginRendering) CHECK_SF(CmdBeginRenderingKHR) CHECK_SF(CmdSetViewport)
    CHECK_SF(CmdSetViewportWithCount) CHECK_SF(CmdSetViewportWithCountEXT)
#undef CHECK_SF
  }
  if (Cfg().dumpShaders || Cfg().fixShadows || Cfg().skyFar) {  // shader dump / screen-space fixes / skies see the compute shaders
    CHECK(CreateComputePipelines)
  }
  DEVICE_HOOKS(CHECK)
#undef CHECK
  return nullptr;
}

}  // namespace

EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL nv3d_GetDeviceProcAddr(VkDevice device, const char* name);

EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL nv3d_GetInstanceProcAddr(VkInstance instance,
                                                                             const char* name) {
  if (!strcmp(name, "vkGetInstanceProcAddr")) return (PFN_vkVoidFunction)&nv3d_GetInstanceProcAddr;
  if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)&nv3d_GetDeviceProcAddr;
  if (!strcmp(name, "vkCreateInstance")) return (PFN_vkVoidFunction)&hook_CreateInstance;
  if (!strcmp(name, "vkCreateDevice")) return (PFN_vkVoidFunction)&hook_CreateDevice;
  if (!instance) return nullptr;
  InstanceData* id = Inst(instance);
  if (!id) return nullptr;
  PFN_vkVoidFunction next = id->gipa(instance, name);
  if (!next) return nullptr;
#define CHECK(n) if (!strcmp(name, "vk" #n)) return (PFN_vkVoidFunction)&hook_##n;
  CHECK(DestroyInstance)
  CHECK(EnumeratePhysicalDevices)
  CHECK(EnumeratePhysicalDeviceGroups)
  CHECK(EnumeratePhysicalDeviceGroupsKHR)
  CHECK(EnumerateDeviceExtensionProperties)
#undef CHECK
  if (PFN_vkVoidFunction h = DeviceHook(name)) return h;
  return next;
}

EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL nv3d_GetDeviceProcAddr(VkDevice device, const char* name) {
  if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)&nv3d_GetDeviceProcAddr;
  DeviceData* dd = Dev(device);
  if (!dd) return nullptr;
  PFN_vkVoidFunction next = dd->d.GetDeviceProcAddr(device, name);
  if (!next) return nullptr;
  if (PFN_vkVoidFunction h = DeviceHook(name)) return h;
  return next;
}

EXPORT VKAPI_ATTR VkResult VKAPI_CALL nv3d_NegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface* p) {
  if (!p || p->sType != LAYER_NEGOTIATE_INTERFACE_STRUCT) return VK_ERROR_INITIALIZATION_FAILED;
  if (p->loaderLayerInterfaceVersion >= 2) {
    p->pfnGetInstanceProcAddr = nv3d_GetInstanceProcAddr;
    p->pfnGetDeviceProcAddr = nv3d_GetDeviceProcAddr;
    p->pfnGetPhysicalDeviceProcAddr = nullptr;
    p->loaderLayerInterfaceVersion = 2;
  }
  return VK_SUCCESS;
}
