// VK_LAYER_NV_dlssnr — Linux-side Vulkan layer (loaded by the host loader,
// including the one inside Wine/winevulkan). Hooks the swapchain lifecycle;
// on present, ships the frame to the Windows DLSSNR helper over shared
// memory and presents the neural-processed result.
//
// Enabled implicitly via enable_environment DLSSNR_ENABLE=1 (winevulkan
// rejects explicitly-named layers, so implicit enable is required under Wine).
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <chrono>
#include <unordered_map>
#include <vector>

#include "../../common/shm_protocol.h"
#include "composition.h"
#include "hotkey.h"
#include "vk_table.h"

#include <dlfcn.h>
#include <fcntl.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <sys/syscall.h>

// The layer's name has to differ per architecture.
//
// The loader keys implicit layers by name, so two manifests claiming the same name are one layer to
// it: it keeps whichever it read first and then rejects it for the process's word size, reporting
// only "Requested layer VK_LAYER_NV_dlssnr was wrong bit-type" -- with the manifest that would have
// worked sitting unread beside it. Steam hit the same wall and answered it the same way, which is why
// its overlay is VK_LAYER_VALVE_steam_overlay_32 next to _64 rather than one name twice.
#ifdef DLSSNR_LAYER_32
#define VK_LAYER_NAME "VK_LAYER_NV_dlssnr_32"
#else
#define VK_LAYER_NAME "VK_LAYER_NV_dlssnr"
#endif

// ---------------------------------------------------------------------------
// Logging
// ---------------------------------------------------------------------------
static bool LayerRequestedForLogging() {
    static const bool enabled = [] {
        const char* mixed = getenv("VKLayer_DLSS5");
        const char* upper = getenv("VKLAYER_DLSS5");
        const char* legacy = getenv("DLSSNR_ENABLE");
        return (mixed && mixed[0] == '1') || (upper && upper[0] == '1') ||
               (legacy && legacy[0] == '1');
    }();
    return enabled;
}

static void Log(const char* fmt, ...) {
    if (!LayerRequestedForLogging()) return;
    static FILE* f = [] {
        const char* p = getenv("DLSSNR_LOG");
        return p && *p ? fopen(p, "a") : stderr;
    }();
    char buf[2048];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    // One mutex for the sink, not one per line: the previous form allocated a fresh
    // std::mutex on every call and leaked it, which at present rates is a leak per frame.
    static std::mutex sinkMutex;
    std::lock_guard<std::mutex> lk(sinkMutex);
    fprintf(f, "[dlssnr-layer] %s\n", buf);
    fflush(f);
}

static bool TimeEnabled() {
    static const bool v = [] {
        const char* p = getenv("DLSSNR_TIME");
        return p && p[0] == '1';
    }();
    return v;
}

static int TimeInterval() {
    static const int v = [] {
        const char* p = getenv("DLSSNR_TIME_EVERY");
        return p && *p ? atoi(p) : 30;
    }();
    return v > 0 ? v : 30;
}

static bool VerboseEnabled() {
    static const bool v = [] {
        const char* p = getenv("DLSSNR_VERBOSE");
        return p && p[0] == '1';
    }();
    return v;
}

static inline double NowMs() {
    return std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

static inline void CpuYield() {
#if defined(__x86_64__) || defined(__i386__)
    __asm__ __volatile__("pause" ::: "memory");
#else
    std::this_thread::yield();
#endif
}

// ---------------------------------------------------------------------------
// Shared memory transport
// ---------------------------------------------------------------------------
struct ShmMap {
    // Three mappings rather than one.
    //
    // The file is a header followed by two pixel regions each large enough for the biggest frame the
    // protocol allows, which is a quarter of a gigabyte in total. Mapping all of it was fine on
    // 64-bit and is not on 32-bit: a 32-bit game has about 3 GB of address space and would be handing
    // a tenth of it to a reservation it never touches. Both region offsets are page-aligned by
    // construction, so each can be mapped on its own at the size actually in use -- a few megabytes
    // for a real frame instead of 265.
    int fd = -1;
    ShmHeader* hdr = nullptr;
    uint8_t* inPixels = nullptr;
    uint8_t* outPixels = nullptr;
    size_t mappedFrameBytes = 0;
    uint32_t seq = 0;
    uint32_t timeouts = 0;

    // Liveness, so a game is never made to wait on a helper that is not there.
    uint32_t firstHeartbeat = 0;
    bool everAnswered = false;
    double retryAfterMs = 0.0;
    uint32_t lastControlSeq = 0;
    uint32_t lastHeartbeat = 0;
    bool dead = false;
    // The file path, kept so the dma-buf socket can be named beside it.
    std::string path;
};

// The directory now lives under /tmp, which is world-writable, so it is worth checking that what we
// are about to open really is ours: a directory, owned by this uid, with nothing granted to anyone
// else. Anything else and we refuse rather than create the file inside it.
static bool EnsureParentDir(const std::string& path) {
    size_t slash = path.find_last_of('/');
    if (slash == std::string::npos || slash == 0) return true;
    std::string dir = path.substr(0, slash);
    size_t pos = 1;
    while ((pos = dir.find('/', pos)) != std::string::npos) {
        mkdir(dir.substr(0, pos).c_str(), 0700);
        pos += 1;
    }
    mkdir(dir.c_str(), 0700);

    struct stat st{};
    if (lstat(dir.c_str(), &st) != 0) { Log("[shm] %s is missing", dir.c_str()); return false; }
    if (!S_ISDIR(st.st_mode) || st.st_uid != getuid() || (st.st_mode & (S_IRWXG | S_IRWXO)) != 0) {
        Log("[shm] refusing %s: it is not a private directory owned by this user", dir.c_str());
        return false;
    }
    return true;
}

// Maps a file range at a hint address, trying successive 2 MiB-aligned slots until one is free.
// The hint is 64 KiB-aligned and MAP_FIXED_NOREPLACE either takes that exact address or fails, so
// a success here is a pointer the driver will accept for VK_EXT_external_memory_host -- NVIDIA
// demands minImportedHostPointerAlignment, which is 64 KiB. If every slot is taken the plain map
// still works; the composition checks the pointer's alignment and falls back to staging.
static void* ShmMapAligned(int fd, off_t offset, size_t want, uintptr_t hint) {
#if defined(MAP_FIXED_NOREPLACE) && UINTPTR_MAX > 0xFFFFFFFFull
    for (int i = 0; i < 128; ++i) {
        void* p = mmap((void*) (hint + size_t(i) * (2u << 20)), want, PROT_READ | PROT_WRITE,
                       MAP_SHARED | MAP_FIXED_NOREPLACE, fd, offset);
        if (p != MAP_FAILED) return p;
    }
#else
    (void) hint;
#endif
    return mmap(nullptr, want, PROT_READ | PROT_WRITE, MAP_SHARED, fd, offset);
}

// Maps the two pixel regions at the size this frame needs, remapping when the size changes.
static bool ShmMapFrames(ShmMap& s, size_t bytes) {
    if (s.mappedFrameBytes >= bytes && s.inPixels && s.outPixels) return true;
    if (bytes > kMaxFrame) return false;

    // Round up so a small change in resolution does not remap every frame, and to a 64 KiB multiple so
    // a host-pointer import of the whole region (whose allocation size must be a multiple of the
    // driver's import alignment) stays inside the mapping.
    const size_t kImportAlign = 65536;
    const size_t want = ((bytes + kImportAlign - 1) / kImportAlign) * kImportAlign;

    if (s.inPixels) munmap(s.inPixels, s.mappedFrameBytes);
    if (s.outPixels) munmap(s.outPixels, s.mappedFrameBytes);
    s.inPixels = s.outPixels = nullptr;
    s.mappedFrameBytes = 0;

    // The file offsets of both regions are already 64 KiB multiples (v7 of the protocol moved the
    // header to 64 KiB and kMaxFrame is an exact multiple); what the kernel adds is the address.
#if UINTPTR_MAX > 0xFFFFFFFFull
    const uintptr_t kHint = UINT64_C(0x200000000000);
    const uintptr_t outHint = kHint + size_t(130) * (2u << 20) + ((want + ((2u << 20) - 1)) & ~size_t((2u << 20) - 1));
#else
    const uintptr_t kHint = 0, outHint = 0;
#endif

    void* in = ShmMapAligned(s.fd, (off_t) kHeaderBytes, want, kHint);
    if (in == MAP_FAILED) { Log("[shm] could not map the input region (%zu bytes)", want); return false; }

    void* out = ShmMapAligned(s.fd, (off_t) (kHeaderBytes + kMaxFrame), want, outHint);
    if (out == MAP_FAILED) {
        munmap(in, want);
        Log("[shm] could not map the output region (%zu bytes)", want);
        return false;
    }

    s.inPixels = (uint8_t*) in;
    s.outPixels = (uint8_t*) out;
    s.mappedFrameBytes = want;
    return true;
}

static bool ShmOpen(ShmMap& s) {
    if (s.hdr) return true;
    const char* path = getenv("DLSSNR_SHM");
    std::string p = (path && *path) ? path : ShmDefaultPath();
    if (!EnsureParentDir(p)) return false;
    int fd = open(p.c_str(), O_RDWR | O_CREAT | O_NOFOLLOW, 0600);
    if (fd < 0) { Log("[shm] open %s failed", p.c_str()); return false; }
    // The file still spans the whole protocol -- the offsets are fixed and both sides agree on them --
    // but it is sparse, so the size on disk is what has actually been written.
    size_t total = ShmTotalBytes();
    struct stat st{};
    if (fstat(fd, &st) != 0 || (size_t)st.st_size < total) {
        if (ftruncate(fd, (off_t)total) != 0) { close(fd); return false; }
    }

    void* m = mmap(nullptr, kHeaderBytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) { Log("[shm] mmap of the header failed"); close(fd); return false; }
    s.fd = fd;
    s.hdr = (ShmHeader*)m;
    // A mapping left by an older build has a different magic, a different version, or a header
    // laid out differently; re-initialising is the only safe reading of any of those.
    //
    // But say so, loudly. A live process on the other side of the mismatch keeps re-initialising the
    // other way, and the two then silently reset each other's settings forever -- the layer keeps
    // composing with its old field set and every setting the newer side writes is invisible. That is
    // indistinguishable from "the new feature does nothing", which is how a stale layer reads until
    // someone checks the log.
    if (s.hdr->magic.load() != kShmMagic || s.hdr->version.load() != kShmVersion ||
        s.hdr->passes.load() == 0) {
        if (s.hdr->magic.load() == kShmMagic && s.hdr->version.load() != kShmVersion)
            Log("[shm] header is version %u but this layer is v%u -- another process is out of date, "
                "re-initialising it; update the layer, the helper and the GUI together",
                s.hdr->version.load(), kShmVersion);
        ShmInitDefaults(s.hdr);
    }
    s.lastHeartbeat = s.hdr->heartbeat.load();
    s.firstHeartbeat = s.lastHeartbeat;
    s.path = p;
    Log("[shm] attached %s seq_req=%u seq_resp=%u", p.c_str(),
        s.hdr->seq_req.load(), s.hdr->seq_resp.load());
    return true;
}

static bool ShmNeuralEnabled(ShmMap& s) {
    if (!ShmOpen(s)) return true;
    if (s.hdr->quit.load()) { s.dead = true; return false; }
    const uint32_t ctrl = s.hdr->controlSeq.load();
    if (ctrl != s.lastControlSeq) {
        s.lastControlSeq = ctrl;
        if (s.dead && ::ShmNeuralEnabled(s.hdr)) {
            s.dead = false;
            s.timeouts = 0;
            Log("[shm] control changed, re-enabling");
        }
    }
    const uint32_t hb = s.hdr->heartbeat.load();
    if (hb != s.lastHeartbeat) {
        s.lastHeartbeat = hb;
        // A heartbeat alone is not a reason to try again immediately. The helper ticks it while it
        // sits idle, so a helper that is up but not answering used to re-enable the layer the moment
        // it had given up -- which cost the game another round of full-length waits, over and over.
        // That is the stutter: recover, stall, give up, recover.
        if (s.dead && NowMs() >= s.retryAfterMs && ::ShmNeuralEnabled(s.hdr)) {
            s.dead = false;
            s.timeouts = 0;
            Log("[shm] helper heartbeat, trying again");
        }
    }
    if (s.dead) return false;
    return ::ShmNeuralEnabled(s.hdr);
}

// One round trip: publish the proxy, wait for the model's answer, copy it back.
//
// What crosses is the proxy at the model's own resolution, always R8G8B8A8_UNORM and always
// display-referred, because the encode has already done that work on the GPU. The helper therefore
// never has to know what format the game presents in, and the working scale reduces this copy
// quadratically -- which on this transport is the difference the setting actually buys.
// Take this process's own reference on a dma-buf another process exported: procfs opens a fresh
// descriptor for the same buffer. Same uid and a permissive yama setting are what make the open
// work; where it does not, the caller falls back and nothing else changes.
// Adopt a descriptor the helper exported. The primary route is pidfd_getfd, which duplicates a
// descriptor straight out of the helper's table -- the only way to receive a dma-buf, since those
// live on an anonymous filesystem that cannot be reopened by path. The old route (opening
// /proc/<pid>/fd/<n>) is kept as a fallback for kernels predating pidfd; it works for ordinary
// files even though it cannot see dma-bufs. Both need the same uid and a permissive yama.
static int AdoptPeerFd(uint32_t pid, uint32_t fd) {
    if (!pid || fd == 0 || fd > 1000000u) return -1;
#ifdef __NR_pidfd_open
    const int pidfd = (int)syscall(__NR_pidfd_open, pid, 0);
    if (pidfd >= 0) {
        const int dup = (int)syscall(__NR_pidfd_getfd, pidfd, fd, 0);
        close(pidfd);
        if (dup >= 0) return dup;
    }
#endif
    char p[64];
    snprintf(p, sizeof(p), "/proc/%u/fd/%u", pid, fd);
    return open(p, O_RDWR | O_CLOEXEC);
}

// The exchange is on by default on single-NVIDIA setups and off by default when more than one
// NVIDIA GPU is present (where game and helper typically run on different GPUs and cross-GPU
// dma-buf imports fail or stall). Setting DLSSNR_DMABUF=0 or DLSSNR_DMABUF=1 overrides auto.
static bool DmaBufEnabled(bool multiNvidia) {
    static const int overrideVal = [] {
        const char* v = getenv("DLSSNR_DMABUF");
        if (!v || !*v) return -1;
        if (!std::strcmp(v, "0")) return 0;
        if (!std::strcmp(v, "1")) return 1;
        return -1;
    }();
    if (overrideVal >= 0) return overrideVal != 0;
    return !multiNvidia;
}

static bool PipelinedEnabled() {
    static const bool on = [] {
        const char* v = getenv("DLSSNR_PIPELINED");
        return v && v[0] == '1';
    }();
    return on;
}

static bool ShmSubmitRequest(ShmMap& s, uint32_t w, uint32_t h, size_t bytes, const void* proxy,
                             bool proxyInRegion, bool hdrEncode, uint32_t& outReq,
                             double* outCopyMs = nullptr) {
    if (s.dead) return false;
    if (!ShmOpen(s)) { s.dead = true; return false; }
    if (w > kMaxW || h > kMaxH || w < kMinW || h < kMinH) return false;
    if (bytes != size_t(w) * h * 4 && bytes != size_t(w) * h * 8) return false;
    if (s.hdr->quit.load()) { s.dead = true; return false; }

    const double t0 = outCopyMs ? NowMs() : 0.0;
    if (!ShmMapFrames(s, bytes)) { s.dead = true; return false; }
    // When the transport buffer IS this region (the imported case), or the proxy crossed as a
    // dma-buf instead, the GPU already wrote the bytes where they belong and there is nothing to
    // copy.
    if (!proxyInRegion && proxy && proxy != (const void*) s.inPixels)
        std::memcpy(s.inPixels, proxy, bytes);
    if (outCopyMs) *outCopyMs = NowMs() - t0;
    s.hdr->width.store(w);
    s.hdr->height.store(h);
    s.hdr->format.store(1u);  // RGBA byte order either way; the float path keeps the same swizzle
    // Say what the bytes ARE before announcing them: the helper sizes its read by this, never by
    // what it hopes the layer has switched to. The release fence below covers it like the pixels.
    s.hdr->hdrEncode.store(hdrEncode ? 1u : 0u);
    uint32_t req = s.hdr->seq_req.load() + 1;
    // The release pairs with the helper's acquire on seq_resp: everything this process wrote --
    // the proxy, whether by the GPU into the imported region or by the memcpy above -- is visible
    // to the helper before it sees the new request number.
    std::atomic_thread_fence(std::memory_order_release);
    s.hdr->seq_req.store(req);
    outReq = req;
    return true;
}

static bool ShmWaitResponse(ShmMap& s, uint32_t req, uint32_t w, uint32_t h, size_t bytes,
                            void* modelOut, bool answerFromFd, double budgetOverrideMs = 0.0,
                            bool* outTimedOut = nullptr, double* outWaitMs = nullptr) {
    if (outTimedOut) *outTimedOut = false;
    if (!s.hdr) return false;

    const bool helperPresent = s.hdr->helperState.load() != kHelperStopped;
    const bool warmingUp = !s.everAnswered;
    const double budgetMs = budgetOverrideMs > 0.0
                                ? budgetOverrideMs
                                : (!helperPresent ? 20.0 : (warmingUp ? 10000.0 : 1000.0));

    const double tSignal = NowMs();
    for (;;) {
        if (s.hdr->seq_resp.load() >= req) {
            s.timeouts = 0;
            s.everAnswered = true;
            std::atomic_thread_fence(std::memory_order_acquire);
            const bool ok = s.hdr->seq_ok.load() >= req && s.hdr->answeredW.load() == w &&
                            s.hdr->answeredH.load() == h;
            if (!ok) Log("[shm] helper could not use frame %u (ok=%u)", req, s.hdr->seq_ok.load());
            if (ok && modelOut && !answerFromFd && modelOut != (void*) s.outPixels)
                std::memcpy(modelOut, s.outPixels, bytes);
            if (outWaitMs) *outWaitMs = NowMs() - tSignal;
            return ok;
        }
        if (s.hdr->quit.load()) { s.dead = true; return false; }
        // Header was re-initialised while this request was in flight (e.g. helper restarted).
        if (s.hdr->seq_req.load() < req) return false;
        const double elapsed = NowMs() - tSignal;
        if (elapsed >= budgetMs) break;
        if (elapsed < 2.0) CpuYield();
        else std::this_thread::sleep_for(std::chrono::microseconds(200));
    }

    if (outTimedOut) *outTimedOut = true;
    if (budgetOverrideMs <= 0.0 && ++s.timeouts >= 4) {
        s.dead = true;
        s.retryAfterMs = NowMs() + 5000.0;
        Log("[shm] no answer in %.0f ms x4 (helper %s); passing frames through, retrying in 5s "
            "(seq_req=%u seq_resp=%u heartbeat=%u)",
            budgetMs, helperPresent ? "is present but silent" : "not running",
            s.hdr->seq_req.load(), s.hdr->seq_resp.load(), s.hdr->heartbeat.load());
    }
    return false;
}

// State of the single in-flight request when DLSSNR_PIPELINED=1, or of an unacknowledged timed-out
// request on either path so subsequent frames never overwrite SHM while the helper is still busy.
// Guarded by g_channelMutex (which also guards SHM submit/wait). Never nested with queue locks.
struct ChannelState {
    bool inFlight = false;
    bool timedOut = false;
    VkDevice ownerDevice = VK_NULL_HANDLE;
    VkSwapchainKHR ownerSwapchain = VK_NULL_HANDLE;
    uint32_t req = 0;
    uint32_t w = 0;
    uint32_t h = 0;
    size_t bytes = 0;
    uint32_t slot = 0;
    bool answerViaFd = false;
    dlssnr::FrameSettings fs{};
};
static ChannelState g_channel;
static std::mutex g_channelMutex;

static bool ShmProcessFrame(ShmMap& s, uint32_t w, uint32_t h, size_t bytes, const void* proxy,
                            void* modelOut, bool proxyInRegion, bool answerFromFd, bool hdrEncode) {
    const bool time = TimeEnabled();
    double copyMs = 0.0;
    double waitMs = 0.0;
    uint32_t req = 0;
    if (!ShmSubmitRequest(s, w, h, bytes, proxy, proxyInRegion, hdrEncode, req,
                          time ? &copyMs : nullptr))
        return false;
    bool timedOut = false;
    const bool ok = ShmWaitResponse(s, req, w, h, bytes, modelOut, answerFromFd, 0.0, &timedOut,
                                    time ? &waitMs : nullptr);
    if (timedOut || s.dead) {
        g_channel = ChannelState{};
        g_channel.timedOut = true;
        g_channel.req = req;
    }
    if (ok && time) {
        static int frameNo = 0;
        if (++frameNo % TimeInterval() == 0) {
            Log("[time] shm copy=%.2f wait=%.2f total=%.2f ms", copyMs, waitMs, copyMs + waitMs);
        }
    }
    return ok;
}

static bool ChannelReadyLocked(ShmMap& s) {
    if (!g_channel.timedOut) return true;
    if (!s.hdr) {
        g_channel = ChannelState{};
        return true;
    }
    if (s.hdr->seq_resp.load() >= g_channel.req || s.hdr->seq_req.load() < g_channel.req ||
        s.hdr->helperState.load() == kHelperStopped) {
        g_channel = ChannelState{};
        return true;
    }
    return false;
}

static void DrainChannelLocked(ShmMap& s, double budgetMs = 250.0) {
    if (!g_channel.inFlight) return;
    if (s.hdr) {
        bool timedOut = false;
        ShmWaitResponse(s, g_channel.req, g_channel.w, g_channel.h, g_channel.bytes, nullptr,
                        /*answerFromFd=*/true, budgetMs, &timedOut);
        if (timedOut) {
            g_channel.inFlight = false;
            g_channel.timedOut = true;
            return;
        }
    }
    g_channel = ChannelState{};
}

static void DrainChannelFor(VkDevice device, VkSwapchainKHR swapchain, ShmMap& s) {
    std::lock_guard<std::mutex> lk(g_channelMutex);
    if (!g_channel.inFlight) return;
    if (g_channel.ownerDevice != device) return;
    if (swapchain != VK_NULL_HANDLE && g_channel.ownerSwapchain != swapchain) return;
    DrainChannelLocked(s, 250.0);
}

// ---------------------------------------------------------------------------
// Dispatch chains
// ---------------------------------------------------------------------------
struct InstanceChain {
    PFN_vkGetInstanceProcAddr next_gipa = nullptr;
    bool surfaceMaintenance1 = false;
    bool multiNvidia = false;

    // The instance-level entry points the composition needs, resolved once. Kept here rather than on
    // the device chain because this is where the VkInstance handle is in scope.
    dlssnr::InstanceTable table;

    PFN_vkDestroyInstance vkDestroyInstance = nullptr;
    PFN_vkEnumeratePhysicalDevices vkEnumeratePhysicalDevices = nullptr;
    PFN_vkGetPhysicalDeviceProperties vkGetPhysicalDeviceProperties = nullptr;
    PFN_vkEnumerateDeviceExtensionProperties vkEnumerateDeviceExtensionProperties = nullptr;
    PFN_vkGetPhysicalDeviceMemoryProperties vkGetPhysicalDeviceMemoryProperties = nullptr;
};

#define DEVICE_FN_LIST(X) \
    X(vkDestroyDevice) X(vkGetDeviceQueue) X(vkGetDeviceQueue2) X(vkCreateSwapchainKHR) X(vkDestroySwapchainKHR) \
    X(vkGetSwapchainImagesKHR) X(vkQueuePresentKHR) X(vkQueueSubmit) X(vkQueueSubmit2) X(vkQueueWaitIdle) X(vkCreateCommandPool) \
    X(vkDestroyCommandPool) X(vkAllocateCommandBuffers) X(vkBeginCommandBuffer) X(vkEndCommandBuffer) \
    X(vkCreateFence) X(vkDestroyFence) X(vkWaitForFences) X(vkResetFences) \
    X(vkCreateImage) X(vkDestroyImage) X(vkGetImageMemoryRequirements) X(vkAllocateMemory) \
    X(vkFreeMemory) X(vkBindImageMemory) X(vkCreateImageView) X(vkDestroyImageView) \
    X(vkMapMemory) X(vkUnmapMemory) X(vkCreateBuffer) X(vkDestroyBuffer) \
    X(vkGetBufferMemoryRequirements) X(vkBindBufferMemory) X(vkCmdCopyBufferToImage) \
    X(vkCmdCopyImageToBuffer) X(vkCmdPipelineBarrier) X(vkDeviceWaitIdle) \
    X(vkAcquireNextImageKHR) X(vkReleaseSwapchainImagesEXT)

struct SwapchainState {
    std::mutex opMutex;
    std::mutex acquireMutex;
    std::vector<VkImage> images;
    // The queue this swapchain was last presented on, and a fence for the repaint's own acquire.
    // A repaint has to submit somewhere, and the only queue known to be right for a swapchain is
    // the one the application itself uses.
    VkQueue queue = VK_NULL_HANDLE;
    VkFence repaintFence = VK_NULL_HANDLE;
    // The repaint gave up on this swapchain. Its own switch, not passThrough: passThrough turns the
    // layer off for the swapchain entirely, so using it here stopped the composition for good over a
    // convenience that had merely run out of road.
    bool repaintOff = false;
    VkFormat format = VK_FORMAT_UNDEFINED;
    // HdrKind: what this swapchain's format and colour space say the frame carries. The float
    // swapchain holds linear light; a 10-bit one with a PQ colour space holds ST 2084 code.
    uint32_t hdrKind = kHdrNone;
    uint32_t width = 0, height = 0;
    // Three independent fences and command buffers for leg 1 (capture/encode), pipelined transport
    // exchange, and leg 2 (compose/resolve).
    VkFence fenceLeg1 = VK_NULL_HANDLE;
    VkFence fenceXfer = VK_NULL_HANDLE;
    VkFence fenceLeg2 = VK_NULL_HANDLE;
    bool leg1Pending = false;
    bool xferPending = false;
    bool leg2Pending = false;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkCommandBuffer cbXfer = VK_NULL_HANDLE;
    VkCommandBuffer cbLeg2 = VK_NULL_HANDLE;
    // Reused by the present path; resizing only occurs when an unusual caller supplies more waits.
    std::vector<VkPipelineStageFlags> waitStages;
    bool ready = false;
    bool passThrough = false;
    uint32_t proxySeqSeen = 0;
    uint32_t answerSeqSeen = 0;

    // The pass. Owns every surface it needs, including the transport pair -- the shared-memory
    // regions themselves when the driver will import them, host-visible staging when it will not.
    std::unique_ptr<dlssnr::Composition> comp;
};

struct DeviceChain {
    InstanceChain* instance = nullptr;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice self = VK_NULL_HANDLE;
    PFN_vkGetDeviceProcAddr next_dpa = nullptr;

    // The same entry points again, in the form the composition takes them.
    dlssnr::DeviceTable table;

    // The loader's hook for installing a dispatch table on a dispatchable object a layer creates.
    // Handed to every layer in its own VkLayerDeviceCreateInfo node; see Hook_CreateDevice.
    PFN_vkSetDeviceLoaderData setDeviceLoaderData = nullptr;
#define X(name) PFN_##name name = nullptr;
    DEVICE_FN_LIST(X)
#undef X
    std::atomic<bool> inert{false};
    std::mutex lock;

    // Composing a still frame again when the settings move under it. See the thread in
    // Hook_CreateDevice.
    std::thread repaintThread;
    std::atomic<bool> repaintRun{true};
    // Raised by the swapchain lifecycle, which cannot decline to take the lock the way a present
    // can. Creating or destroying a swapchain -- which is what going fullscreen does -- has to wait
    // for whoever holds it, and the repaint can be holding it across a transport rebuild, and that
    // rebuild waits for the device to go idle. The same cycle the present path had, on a path that
    // has no fail-open answer. So the repaint stands aside the moment this is up.
    std::atomic<bool> lifecycleWaiting{false};
    std::atomic<double> lastPresentMs{0.0};
    uint32_t repaintSeenCtrl = 0;
    uint32_t repaintSeenTuning = 0;
    // A window to keep asking in, after a change the helper has to rebuild for.
    //
    // A model setting is latched when the feature is created, so the helper debounces and rebuilds;
    // a repaint that runs in the meantime composes with the model still loaded and answers with the
    // old look. The change is real and the redraw is real, which is what made this hard to see: the
    // frame counter moves and the picture does not.
    //
    // One follow-up is not enough either, because the helper rebuilds one pass at a time and spaces
    // them -- "pass 2 retuned; rebuilding it (spacing 250 ms)", then the next -- so a four-pass
    // rebuild runs well past a second. So this asks again every so often until the rebuild has had
    // time to finish, and the last of those carries the finished model.
    double repaintUntilMs = 0.0;
    double repaintNextMs = 0.0;
    bool repaintWasEnabled = true;   // so switching the effect off is itself a change to answer
    bool releaseImages = false;      // VK_EXT_swapchain_maintenance1 was enabled
    bool multiNvidia = false;
    std::unordered_map<VkSwapchainKHR, std::shared_ptr<SwapchainState>> swapchains;
    std::unordered_map<VkQueue, uint32_t> queueFamilies;
    std::unordered_map<VkQueue, std::shared_ptr<std::mutex>> queueLocks;
    ShmMap shm;
    uint64_t framesComposed = 0;
    uint64_t framesPassedThrough = 0;
};

static std::unordered_map<VkInstance, InstanceChain> g_instances;
static std::unordered_map<VkPhysicalDevice, InstanceChain*> g_phys;
static std::unordered_map<VkDevice, DeviceChain*> g_devices;
static std::unordered_map<VkQueue, DeviceChain*> g_queueDevices;
static std::mutex g_stateMutex;

static std::shared_ptr<std::mutex> QueueMutex(DeviceChain* dc, VkQueue queue) {
    std::lock_guard<std::mutex> lk(dc->lock);
    auto& m = dc->queueLocks[queue];
    if (!m) m = std::make_shared<std::mutex>();
    return m;
}

// The one swapchain allowed to drive the neural round trip, chosen as the largest in the process.
//
// The shared-memory channel carries a single raster at a time, but a process can present more than
// one swapchain -- the game window and the Steam overlay, or, mid-resize, the old and new windows at
// once. Feeding all of them through one channel makes the helper rebuild its model on every size
// switch and lets one swapchain be handed another's answer. The largest is the game; the rest present
// raw. The record is global rather than per-device because the overlay builds its own VkDevice.
struct PrimarySwap {
    VkDevice device = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    uint64_t area = 0;
};
static PrimarySwap g_primary;
// Its own mutex, never nested with dc->lock or g_stateMutex, so the lock order in the present hook
// cannot invert against the device hooks.
static std::mutex g_primaryMutex;

// Adopts a larger swapchain; a present from anything else passes through untouched.
static bool ClaimPrimary(VkDevice device, VkSwapchainKHR swapchain, uint32_t w, uint32_t h) {
    std::lock_guard<std::mutex> lk(g_primaryMutex);
    const uint64_t area = uint64_t(w) * h;
    if (g_primary.swapchain == swapchain && g_primary.device == device) return true;
    if (g_primary.swapchain != VK_NULL_HANDLE && area <= g_primary.area) return false;
    g_primary.device = device;
    g_primary.swapchain = swapchain;
    g_primary.area = area;
    return true;
}

// Whether this swapchain is the one driving the channel, asked without claiming it.
static bool IsPrimary(VkDevice device, VkSwapchainKHR swapchain) {
    std::lock_guard<std::mutex> lk(g_primaryMutex);
    return g_primary.swapchain == swapchain && g_primary.device == device;
}

static void ReleasePrimary(VkDevice device, VkSwapchainKHR swapchain) {
    std::lock_guard<std::mutex> lk(g_primaryMutex);
    if (g_primary.swapchain == swapchain && g_primary.device == device) g_primary = PrimarySwap{};
}

// Where this copy of the layer was loaded from, for the duplicate check below.
static std::string LayerObjectPath() {
    Dl_info info{};
    if (dladdr((const void*)&LayerObjectPath, &info) && info.dli_fname && *info.dli_fname)
        return info.dli_fname;
    return std::string();
}

// True when a *different* copy of this layer is already in the chain.
//
// Local packaging installs an implicit-layer manifest pointing at the build tree while install.sh installs
// another pointing at the install prefix, and the loader honours both: two copies of the layer, two
// present hooks, two full round trips, and a single shared-memory file with two writers racing on
// one sequence number. Only the first copy stays live; the rest declare themselves inert and pass
// everything through, which turns a corrupted picture or a hang into one warning line.
//
// The claim is the object's own path rather than a bare flag, so a second call into the same copy --
// which is legal, the loader may negotiate more than once -- is told apart from a second copy. It is
// prefixed with the id of this process image because the environment is inherited: a 64-bit launcher
// with the layer that starts a 32-bit game would otherwise hand its claim to the game's own copy and
// turn it inert. The kernel places fresh random bytes (AT_RANDOM) at every exec, so the id changes for
// a child process and for a program exec'd in place, and stays equal for both copies of one image.
static bool DuplicateLayerCopy() {
    static const bool dup = [] {
        const std::string self = LayerObjectPath();
        std::string image;
        const auto* random = reinterpret_cast<const unsigned char*>(getauxval(AT_RANDOM));
        for (int i = 0; random && i < 16; i++) {
            char hex[3];
            snprintf(hex, sizeof(hex), "%02x", random[i]);
            image += hex;
        }
        image += ":";
        const char* claimed = getenv("DLSSNR_LAYER_OBJECT");
        if (claimed && strncmp(claimed, image.c_str(), image.size()) == 0) {
            const char* other = claimed + image.size();
            if (self.empty() || self == other) return false;
            Log("[layer] another copy is already loaded from %s; this copy (%s) stays inert. "
                "Remove one of the implicit-layer manifests.", other, self.c_str());
            return true;
        }
        if (!self.empty()) setenv("DLSSNR_LAYER_OBJECT", (image + self).c_str(), 1);
        return false;
    }();
    return dup;
}

// One set of keyboards for the process, however many devices the game creates.
static dlssnr::Hotkeys g_hotkeys;

// The key to watch, from the header if the interface has set one and from the environment otherwise,
// so it can be bound in a launch option without the interface being involved.
static uint32_t ToggleKey(const ShmHeader* hdr) {
    static const uint32_t fromEnv = [] {
        const char* v = getenv("DLSSNR_TOGGLE_KEY");
        return v && *v ? dlssnr::KeyCodeFromName(v) : 0u;
    }();
    if (fromEnv) return fromEnv;
    return hdr ? hdr->toggleKey.load() : 0u;
}

// Polled before anything asks whether the pass is enabled, because asking first would make turning it
// off a one-way door: the early return would skip the very code that reads the key to turn it back on.
static void PollHotkeys(DeviceChain* dc) {
    if (!ShmOpen(dc->shm) || !dc->shm.hdr) return;
    const uint32_t key = ToggleKey(dc->shm.hdr);
    if (!key || !g_hotkeys.Pressed(key)) return;

    const bool wasOn = dc->shm.hdr->enabled.load() != 0;
    dc->shm.hdr->enabled.store(wasOn ? 0u : 1u);
    dc->shm.hdr->controlSeq.fetch_add(1);
    Log("[hotkey] %s -> neural rendering %s", dlssnr::KeyNameFromCode(key), wasOn ? "off" : "on");
}

static bool LayerEnabled() {
    static const bool e = [] {
        if (DuplicateLayerCopy()) return false;
        const char* v = getenv("VKLayer_DLSS5");
        const char* upper = getenv("VKLAYER_DLSS5");
        if ((v && v[0] == '1') || (upper && upper[0] == '1')) return true;
        const char* o = getenv("DLSSNR_ENABLE");
        return o && o[0] == '1';
    }();
    return e;
}

// ---------------------------------------------------------------------------
// Instance hooks
// ---------------------------------------------------------------------------
static VKAPI_ATTR VkResult VKAPI_CALL Hook_CreateInstance(
    const VkInstanceCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator,
    VkInstance* pInstance) {
    auto* link = const_cast<VkLayerInstanceCreateInfo*>((const VkLayerInstanceCreateInfo*)pCreateInfo->pNext);
    while (link && !(link->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO &&
                     link->function == VK_LAYER_LINK_INFO))
        link = (VkLayerInstanceCreateInfo*)link->pNext;
    if (!link || !link->u.pLayerInfo) return VK_ERROR_INITIALIZATION_FAILED;

    PFN_vkGetInstanceProcAddr next_gipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    auto create = (PFN_vkCreateInstance)next_gipa(VK_NULL_HANDLE, "vkCreateInstance");
    if (!create) return VK_ERROR_INITIALIZATION_FAILED;

    // Documented pattern: keep the link node in pNext (layers below need it)
    // and advance u.pLayerInfo so the next layer resolves its own chain entry.
    link->u.pLayerInfo = link->u.pLayerInfo->pNext;
    VkResult res = create(pCreateInfo, pAllocator, pInstance);
    if (res != VK_SUCCESS) return res;

    InstanceChain chain{};
    chain.next_gipa = next_gipa;
    for (uint32_t i = 0; i < pCreateInfo->enabledExtensionCount; ++i) {
        if (!std::strcmp(pCreateInfo->ppEnabledExtensionNames[i],
                         VK_EXT_SURFACE_MAINTENANCE_1_EXTENSION_NAME)) {
            chain.surfaceMaintenance1 = true;
            break;
        }
    }
    chain.vkDestroyInstance = (PFN_vkDestroyInstance)next_gipa(*pInstance, "vkDestroyInstance");
    chain.vkEnumeratePhysicalDevices = (PFN_vkEnumeratePhysicalDevices)next_gipa(*pInstance, "vkEnumeratePhysicalDevices");
    chain.vkGetPhysicalDeviceProperties = (PFN_vkGetPhysicalDeviceProperties)next_gipa(*pInstance, "vkGetPhysicalDeviceProperties");
    chain.vkEnumerateDeviceExtensionProperties = (PFN_vkEnumerateDeviceExtensionProperties)next_gipa(*pInstance, "vkEnumerateDeviceExtensionProperties");
    chain.vkGetPhysicalDeviceMemoryProperties = (PFN_vkGetPhysicalDeviceMemoryProperties)next_gipa(*pInstance, "vkGetPhysicalDeviceMemoryProperties");

    chain.table.next_gipa = next_gipa;
    chain.table.Load(*pInstance);

    if (chain.vkEnumeratePhysicalDevices && chain.vkGetPhysicalDeviceProperties) {
        uint32_t count = 0;
        if (chain.vkEnumeratePhysicalDevices(*pInstance, &count, nullptr) == VK_SUCCESS && count > 1) {
            std::vector<VkPhysicalDevice> phys(count);
            if (chain.vkEnumeratePhysicalDevices(*pInstance, &count, phys.data()) == VK_SUCCESS) {
                uint32_t nvCount = 0;
                for (uint32_t i = 0; i < count; ++i) {
                    VkPhysicalDeviceProperties props{};
                    chain.vkGetPhysicalDeviceProperties(phys[i], &props);
                    if (props.vendorID == 0x10DE) ++nvCount;
                }
                if (nvCount > 1) {
                    chain.multiNvidia = true;
                    Log("[layer] %u NVIDIA GPUs detected; disabling dma-buf by default "
                        "(set DLSSNR_DMABUF=1 to force)", nvCount);
                }
            }
        }
    }

    std::lock_guard<std::mutex> lk(g_stateMutex);
    g_instances[*pInstance] = chain;
    Log("[layer] vkCreateInstance -> %p", (void*)*pInstance);
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL Hook_DestroyInstance(VkInstance instance,
                                                       const VkAllocationCallbacks* pAllocator) {
    std::lock_guard<std::mutex> lk(g_stateMutex);
    auto it = g_instances.find(instance);
    if (it == g_instances.end()) return;
    auto destroy = it->second.vkDestroyInstance;
    InstanceChain* chain = &it->second;
    g_instances.erase(it);
    for (auto pit = g_phys.begin(); pit != g_phys.end();)
        pit = (pit->second == chain) ? g_phys.erase(pit) : std::next(pit);
    if (destroy) destroy(instance, pAllocator);
}

static VKAPI_ATTR VkResult VKAPI_CALL Hook_EnumeratePhysicalDevices(
    VkInstance instance, uint32_t* pCount, VkPhysicalDevice* pPhysicalDevices) {
    InstanceChain* chain = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_stateMutex);
        auto it = g_instances.find(instance);
        if (it != g_instances.end()) chain = &it->second;
    }
    if (!chain || !chain->vkEnumeratePhysicalDevices) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult res = chain->vkEnumeratePhysicalDevices(instance, pCount, pPhysicalDevices);
    if (res == VK_SUCCESS && pPhysicalDevices) {
        std::lock_guard<std::mutex> lk(g_stateMutex);
        for (uint32_t i = 0; i < *pCount; ++i) g_phys[pPhysicalDevices[i]] = chain;
    }
    return res;
}

// ---------------------------------------------------------------------------
// Device hooks
// ---------------------------------------------------------------------------
// Declared here for the idle repaint, which draws a frame the application did not ask for.
static bool ProcessPresent(DeviceChain* dc, VkSwapchainKHR swapchain, SwapchainState& sc,
                           VkQueue queue, VkImage swapchainImage, uint32_t waitCount,
                           const VkSemaphore* pWaits, bool repaint, bool* waitsConsumed);
static bool NoteVk(DeviceChain* dc, VkResult r, const char* what);

static bool WaitSwapchainFences(DeviceChain* dc, SwapchainState& sc) {
    VkDevice d = dc->self;
    if (sc.leg1Pending) {
        if (!NoteVk(dc, dc->vkWaitForFences(d, 1, &sc.fenceLeg1, VK_TRUE, UINT64_MAX),
                    "vkWaitForFences(leg1)"))
            return false;
        dc->vkResetFences(d, 1, &sc.fenceLeg1);
        sc.leg1Pending = false;
    }
    if (sc.xferPending) {
        if (!NoteVk(dc, dc->vkWaitForFences(d, 1, &sc.fenceXfer, VK_TRUE, UINT64_MAX),
                    "vkWaitForFences(xfer)"))
            return false;
        dc->vkResetFences(d, 1, &sc.fenceXfer);
        sc.xferPending = false;
    }
    if (sc.leg2Pending) {
        if (!NoteVk(dc, dc->vkWaitForFences(d, 1, &sc.fenceLeg2, VK_TRUE, UINT64_MAX),
                    "vkWaitForFences(leg2)"))
            return false;
        dc->vkResetFences(d, 1, &sc.fenceLeg2);
        sc.leg2Pending = false;
        if (sc.comp) sc.comp->WriteCapturedFrame();
    }
    return true;
}

static void DestroySwapchainResources(DeviceChain* dc, SwapchainState& sc) {
    VkDevice d = dc->self;
    sc.comp.reset();
    if (sc.fenceLeg1) { dc->vkDestroyFence(d, sc.fenceLeg1, nullptr); sc.fenceLeg1 = VK_NULL_HANDLE; }
    if (sc.fenceXfer) { dc->vkDestroyFence(d, sc.fenceXfer, nullptr); sc.fenceXfer = VK_NULL_HANDLE; }
    if (sc.fenceLeg2) { dc->vkDestroyFence(d, sc.fenceLeg2, nullptr); sc.fenceLeg2 = VK_NULL_HANDLE; }
    if (sc.repaintFence) { dc->vkDestroyFence(d, sc.repaintFence, nullptr); sc.repaintFence = VK_NULL_HANDLE; }
    if (sc.pool) { dc->vkDestroyCommandPool(d, sc.pool, nullptr); sc.pool = VK_NULL_HANDLE; }
    sc.cb = VK_NULL_HANDLE;
    sc.cbXfer = VK_NULL_HANDLE;
    sc.cbLeg2 = VK_NULL_HANDLE;
    sc.leg1Pending = sc.xferPending = sc.leg2Pending = false;
}

// Put the captured frame back, for when the effect is switched off while the picture is still.
//
// No model and no round trip: the composed result is replaced by the frame it was made from, which
// is what the application drew and what it would draw again if it were running. Without this,
// switching the effect off while paused leaves the edit on screen until something else redraws.
static bool RestorePresent(DeviceChain* dc, VkSwapchainKHR swapchain, SwapchainState& sc,
                           VkImage swapchainImage) {
    if (!sc.comp || !sc.comp->HasCapturedFrame()) return false;
    DrainChannelFor(dc->self, swapchain, dc->shm);
    if (!WaitSwapchainFences(dc, sc)) return false;
    VkCommandBufferBeginInfo bi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (dc->vkBeginCommandBuffer(sc.cb, &bi) != VK_SUCCESS) return false;
    if (!sc.comp->RecordRestore(sc.cb, swapchainImage)) {
        dc->vkEndCommandBuffer(sc.cb);
        return false;
    }
    if (dc->vkEndCommandBuffer(sc.cb) != VK_SUCCESS) return false;
    VkSubmitInfo si{ VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.commandBufferCount = 1;
    si.pCommandBuffers = &sc.cb;
    {
        auto qm = QueueMutex(dc, sc.queue);
        std::lock_guard<std::mutex> qlk(*qm);
        if (dc->vkQueueSubmit(sc.queue, 1, &si, sc.fenceLeg2) != VK_SUCCESS) return false;
    }
    // Waited for here rather than left to the next frame: there may not be a next frame, and the
    // command buffer is reused by the repaint after this one.
    dc->vkWaitForFences(dc->self, 1, &sc.fenceLeg2, VK_TRUE, 500ull * 1000ull * 1000ull);
    dc->vkResetFences(dc->self, 1, &sc.fenceLeg2);
    sc.leg2Pending = false;
    {
        static std::once_flag said;
        std::call_once(said, [] { Log("[layer] idle repaint: put the captured frame back"); });
    }
    return true;
}
static VKAPI_ATTR VkResult VKAPI_CALL Hook_CreateDevice(
    VkPhysicalDevice physicalDevice, const VkDeviceCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* pAllocator, VkDevice* pDevice) {
    auto* link = const_cast<VkLayerDeviceCreateInfo*>((const VkLayerDeviceCreateInfo*)pCreateInfo->pNext);
    while (link && !(link->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO &&
                     link->function == VK_LAYER_LINK_INFO))
        link = (VkLayerDeviceCreateInfo*)link->pNext;
    if (!link || !link->u.pLayerInfo) return VK_ERROR_INITIALIZATION_FAILED;

    PFN_vkGetInstanceProcAddr next_gipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr next_dpa = link->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    auto create = (PFN_vkCreateDevice)next_gipa(VK_NULL_HANDLE, "vkCreateDevice");
    if (!create) return VK_ERROR_INITIALIZATION_FAILED;

    // A second node in the same chain carries vkSetDeviceLoaderData. Every dispatchable object this
    // layer allocates has to be passed through it; see SetLoaderData below for why.
    PFN_vkSetDeviceLoaderData setLoaderData = nullptr;
    for (const auto* n = (const VkLayerDeviceCreateInfo*)pCreateInfo->pNext; n;
         n = (const VkLayerDeviceCreateInfo*)n->pNext) {
        if (n->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO &&
            n->function == VK_LOADER_DATA_CALLBACK) {
            setLoaderData = n->u.pfnSetDeviceLoaderData;
            break;
        }
    }

    InstanceChain* ic = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_stateMutex);
        auto it = g_phys.find(physicalDevice);
        if (it != g_phys.end()) ic = it->second;
    }

    // VK_EXT_external_memory_host is what lets the transport buffers BE the shared-memory regions,
    // so the proxy and the model's answer never pass through a private staging copy. The two fd
    // extensions do the same job across the process boundary: VK_KHR_external_memory_fd is what
    // vkGetMemoryFdKHR and the fd imports need, and VK_EXT_external_memory_dma_buf names the handle
    // type the images are shared as. They are device extensions and the application decides what
    // the device enables, but a layer may add to that list on the way down -- and does, when the
    // pass is on, the device offers them, and the app did not already enable them. If any of that
    // is false the composition falls back to the next transport down.
    static const char* const kWantExts[] = { VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME,
                                              VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
                                              VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
                                              // The repaint's, for handing an image back unpresented.
                                              VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME };
    constexpr size_t kWantCount = sizeof(kWantExts) / sizeof(kWantExts[0]);
    constexpr size_t kExternalMemoryFd = 1;
    const VkDeviceCreateInfo* effective = pCreateInfo;
    bool addedSwapMaint = false;
    VkDeviceCreateInfo modified = *pCreateInfo;
    std::vector<const char*> enabledExts;
    if (LayerEnabled() && ic && ic->vkEnumerateDeviceExtensionProperties) {
        bool available[kWantCount] = {};
        bool enabled[kWantCount] = {};
        uint32_t n = 0;
        ic->vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &n, nullptr);
        std::vector<VkExtensionProperties> avail(n);
        if (n && ic->vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &n, avail.data()) == VK_SUCCESS) {
            for (uint32_t i = 0; i < n; ++i)
                for (size_t k = 0; k < kWantCount; ++k)
                    if (!std::strcmp(avail[i].extensionName, kWantExts[k])) available[k] = true;
        }
        for (uint32_t i = 0; i < pCreateInfo->enabledExtensionCount; ++i)
            for (size_t k = 0; k < kWantCount; ++k)
                    if (!std::strcmp(pCreateInfo->ppEnabledExtensionNames[i], kWantExts[k])) enabled[k] = true;
        for (size_t k = 0; k < kWantCount; ++k) {
            if (!ic->surfaceMaintenance1 &&
                !std::strcmp(kWantExts[k], VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME))
                continue;
            if (!available[k] || enabled[k]) continue;
            // VK_EXT_external_memory_dma_buf requires this device extension.
            if (!std::strcmp(kWantExts[k], VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME) &&
                !available[kExternalMemoryFd] && !enabled[kExternalMemoryFd])
                continue;
            if (enabledExts.empty()) {
                enabledExts.reserve(pCreateInfo->enabledExtensionCount + kWantCount);
                for (uint32_t i = 0; i < pCreateInfo->enabledExtensionCount; ++i)
                    enabledExts.push_back(pCreateInfo->ppEnabledExtensionNames[i]);
            }
            enabledExts.push_back(kWantExts[k]);
        }
        for (const char* e : enabledExts)
            if (!std::strcmp(e, VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME)) addedSwapMaint = true;
        if (!enabledExts.empty()) {
            modified.enabledExtensionCount = uint32_t(enabledExts.size());
            modified.ppEnabledExtensionNames = enabledExts.data();
            effective = &modified;
        }
    }
    // The extension does nothing unless its feature is asked for.
    VkPhysicalDeviceSwapchainMaintenance1FeaturesEXT swapMaint{};
    if (addedSwapMaint) {
        swapMaint.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_EXT;
        swapMaint.swapchainMaintenance1 = VK_TRUE;
        swapMaint.pNext = const_cast<void*>(modified.pNext);
        modified.pNext = &swapMaint;
        effective = &modified;
    }

    link->u.pLayerInfo = link->u.pLayerInfo->pNext;
    auto* const nextLayerInfo = link->u.pLayerInfo;
    VkResult res = create(physicalDevice, effective, pAllocator, pDevice);
    if (res != VK_SUCCESS && effective != pCreateInfo) {
        // Nothing added here is worth failing a device creation over.
        Log("[layer] vkCreateDevice refused the layer's additions (%d); retrying with the game's list",
            (int) res);
        link->u.pLayerInfo = nextLayerInfo;
        addedSwapMaint = false;
        res = create(physicalDevice, pCreateInfo, pAllocator, pDevice);
    }
    if (res != VK_SUCCESS) return res;

    DeviceChain* dc = new DeviceChain();
    dc->instance = ic;
    dc->physical = physicalDevice;
    dc->self = *pDevice;
    dc->next_dpa = next_dpa;
    dc->setDeviceLoaderData = setLoaderData;
#define X(name) dc->name = (PFN_##name)next_dpa(*pDevice, #name);
    DEVICE_FN_LIST(X)
#undef X
    dc->table.next_dpa = next_dpa;
    dc->table.Load(*pDevice);
    dc->releaseImages = addedSwapMaint && dc->vkReleaseSwapchainImagesEXT != nullptr;
    dc->multiNvidia = ic && ic->multiNvidia;
    if (!dc->vkQueuePresentKHR || !dc->vkCreateSwapchainKHR || !ic) dc->inert = true;

    // Neural Rendering is an NGX feature and the helper only ever creates its own device on an
    // NVIDIA GPU, so on anything else there is nothing for this layer to do but cost a round trip.
    // Hybrid machines are the case that matters: an implicit layer is loaded for every device the
    // loader builds, including the integrated one a game may well be running on.
    char deviceName[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE] = "?";
    if (ic && ic->vkGetPhysicalDeviceProperties) {
        VkPhysicalDeviceProperties props{};
        ic->vkGetPhysicalDeviceProperties(physicalDevice, &props);
        std::snprintf(deviceName, sizeof(deviceName), "%s", props.deviceName);
        if (props.vendorID != 0x10DE) {
            dc->inert = true;
            Log("[layer] inert on non-NVIDIA device (vendor %#x): %s", props.vendorID, deviceName);
        }
    }

    std::lock_guard<std::mutex> lk(g_stateMutex);
    g_devices[*pDevice] = dc;
    Log("[layer] vkCreateDevice -> %p on %s (inert=%d enabled=%d)", (void*)*pDevice, deviceName,
        (int) dc->inert.load(), (int) LayerEnabled());

    // Compose a still frame again when the settings move under it.
    //
    // A paused player presents nothing, so until now a settings change had no frame to land on and
    // the picture kept whatever look it had when playback stopped. The same is true of a window that
    // is occluded or alt-tabbed away from: anything that stops presenting stops being edited.
    //
    // What makes this safe to do at all is that it never reads the screen back. Composing again
    // means re-running what sits downstream of the captured frame -- the encode, the model and the
    // resolve -- over the frame already held, which is exactly what holdFrame means and why
    // RecordCapture says a setting changed while held "is answered on the same picture". The first
    // version of this handed the acquired image to the ordinary path, which begins by reading the
    // swapchain; on a repaint that holds the previous composed output, so the edits stacked.
    //
    // Every condition is settled before an image is taken. An acquired image is released by
    // presenting it and by nothing else, so taking one and then discovering there is nothing to draw
    // costs the application an image -- which is what left mpv with a blank window when the layer
    // was enabled and no helper was running.
    //
    // DLSSNR_IDLE_REPAINT=0 turns it off.
    static const bool repaintWanted = [] {
        const char* v = getenv("DLSSNR_IDLE_REPAINT");
        return !(v && v[0] == '0');
    }();
    if (repaintWanted && !dc->inert && LayerEnabled()) {
        dc->repaintThread = std::thread([dc] {
            while (dc->repaintRun.load(std::memory_order_relaxed)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(60));
                if (!dc->repaintRun.load(std::memory_order_relaxed)) break;
                if (dc->inert.load()) continue;

                // Idle: long enough that a player between frames is not mistaken for one that has
                // stopped, short enough that a still picture answers a slider while the hand is
                // still on it.
                if (NowMs() - dc->lastPresentMs.load(std::memory_order_relaxed) < 250.0) continue;
                if (dc->lifecycleWaiting.load(std::memory_order_relaxed)) continue;

                std::shared_ptr<SwapchainState> sc;
                VkSwapchainKHR swapchain = VK_NULL_HANDLE;
                {
                    std::lock_guard<std::mutex> dlk(dc->lock);
                    for (auto& kv : dc->swapchains) {
                        if (!IsPrimary(dc->self, kv.first)) continue;
                        sc = kv.second;
                        swapchain = kv.first;
                        break;
                    }
                }
                if (!sc) continue;

                // Tried, never waited for. Lock order: sc->opMutex -> g_channelMutex -> QueueMutex.
                std::unique_lock<std::mutex> opLk(sc->opMutex, std::try_to_lock);
                if (!opLk.owns_lock()) continue;
                if (dc->lifecycleWaiting.load(std::memory_order_relaxed)) continue;
                if (!dc->repaintRun.load(std::memory_order_relaxed)) break;
                if (!sc->ready || !sc->comp || !sc->queue || sc->passThrough || sc->repaintOff) continue;
                if (!sc->comp->HasCapturedFrame()) continue;

                bool on = false;
                uint32_t ctrl = 0;
                uint32_t tune = 0;
                bool modelUp = false;
                bool shmDead = false;
                double rebuildPerPass = 250.0;
                uint32_t passes = 1;
                {
                    std::lock_guard<std::mutex> clk(g_channelMutex);
                    if (!dc->shm.hdr || dc->shm.dead) continue;
                    on = ShmNeuralEnabled(dc->shm);
                    ctrl = dc->shm.hdr->controlSeq.load();
                    tune = dc->shm.hdr->tuningSeq.load();
                    modelUp = dc->shm.hdr->modelUp.load() != 0;
                    shmDead = dc->shm.dead;
                    rebuildPerPass = double(dc->shm.hdr->rebuildSettleMs.load()) + 250.0;
                    passes = dc->shm.hdr->passes.load();
                }

                const bool changed = ctrl != dc->repaintSeenCtrl || tune != dc->repaintSeenTuning ||
                                     on != dc->repaintWasEnabled;
                const double now2 = NowMs();
                if (changed && tune != dc->repaintSeenTuning) {
                    dc->repaintUntilMs = now2 + rebuildPerPass * double(passes ? passes : 1u) + 800.0;
                }
                const bool inWindow = now2 < dc->repaintUntilMs && now2 >= dc->repaintNextMs;
                if (!changed && !inWindow) continue;
                dc->repaintNextMs = now2 + 400.0;

                if (on && (shmDead || !modelUp)) continue;
                if (NowMs() - dc->lastPresentMs.load(std::memory_order_relaxed) < 250.0) continue;

                if (sc->repaintFence == VK_NULL_HANDLE) {
                    VkFenceCreateInfo fci{ VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
                    if (dc->vkCreateFence(dc->self, &fci, nullptr, &sc->repaintFence) != VK_SUCCESS)
                        continue;
                }
                // Hold sc->acquireMutex from acquire through present/release so the application
                // cannot enter a blocking vkAcquireNextImageKHR(UINT64_MAX) while repaint holds
                // the last image and needs vkReleaseSwapchainImagesEXT to return it.
                std::unique_lock<std::mutex> acqLk(sc->acquireMutex, std::try_to_lock);
                if (!acqLk.owns_lock()) continue;

                uint32_t index = 0;
                const VkResult acq = dc->vkAcquireNextImageKHR(dc->self, swapchain,
                                                               150ull * 1000ull * 1000ull,
                                                               VK_NULL_HANDLE, sc->repaintFence,
                                                               &index);
                if (acq != VK_SUCCESS && acq != VK_SUBOPTIMAL_KHR) {
                    static std::atomic<uint32_t> n{0};
                    const uint32_t k = n.fetch_add(1);
                    if (k < 3 || k == 20 || k == 100)
                        Log("[layer] idle repaint: acquire gave %d (attempt %u)", (int) acq, k + 1);
                    continue;
                }
                if (dc->vkWaitForFences(dc->self, 1, &sc->repaintFence, VK_TRUE,
                                        500ull * 1000ull * 1000ull) != VK_SUCCESS) {
                    Log("[layer] idle repaint: the acquired image never became ready; giving up on "
                        "this swapchain rather than presenting an image that is not ready");
                    sc->repaintFence = VK_NULL_HANDLE;   // leaked deliberately; it is still in use
                    sc->repaintOff = true;
                    continue;
                }
                dc->vkResetFences(dc->self, 1, &sc->repaintFence);
                if (index >= sc->images.size()) {
                    if (dc->releaseImages) {
                        VkReleaseSwapchainImagesInfoEXT rel{
                            VK_STRUCTURE_TYPE_RELEASE_SWAPCHAIN_IMAGES_INFO_EXT };
                        rel.swapchain = swapchain;
                        rel.imageIndexCount = 1;
                        rel.pImageIndices = &index;
                        dc->vkReleaseSwapchainImagesEXT(dc->self, &rel);
                    }
                    continue;
                }

                const bool drew =
                    on ? ProcessPresent(dc, swapchain, *sc, sc->queue, sc->images[index], 0, nullptr,
                                        /*repaint=*/true, nullptr)
                       : RestorePresent(dc, swapchain, *sc, sc->images[index]);
                if (drew) {
                    VkPresentInfoKHR pi{ VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
                    pi.swapchainCount = 1;
                    pi.pSwapchains = &swapchain;
                    pi.pImageIndices = &index;
                    auto qm = QueueMutex(dc, sc->queue);
                    std::lock_guard<std::mutex> qlk(*qm);
                    dc->vkQueuePresentKHR(sc->queue, &pi);
                    dc->repaintSeenCtrl = ctrl;
                    dc->repaintSeenTuning = tune;
                    dc->repaintWasEnabled = on;
                } else if (dc->releaseImages) {
                    VkReleaseSwapchainImagesInfoEXT rel{
                        VK_STRUCTURE_TYPE_RELEASE_SWAPCHAIN_IMAGES_INFO_EXT };
                    rel.swapchain = swapchain;
                    rel.imageIndexCount = 1;
                    rel.pImageIndices = &index;
                    dc->vkReleaseSwapchainImagesEXT(dc->self, &rel);
                } else {
                    VkPresentInfoKHR pi{ VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
                    pi.swapchainCount = 1;
                    pi.pSwapchains = &swapchain;
                    pi.pImageIndices = &index;
                    auto qm = QueueMutex(dc, sc->queue);
                    std::lock_guard<std::mutex> qlk(*qm);
                    dc->vkQueuePresentKHR(sc->queue, &pi);
                    Log("[layer] idle repaint: nothing drawn and no way to return the image; "
                        "not repainting again");
                    break;
                }
            }
        });
    }
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL Hook_DestroyDevice(VkDevice device,
                                                     const VkAllocationCallbacks* pAllocator) {
    DeviceChain* dc = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_stateMutex);
        auto it = g_devices.find(device);
        if (it != g_devices.end()) { dc = it->second; g_devices.erase(it); }
        for (auto qit = g_queueDevices.begin(); qit != g_queueDevices.end();)
            qit = (qit->second == dc) ? g_queueDevices.erase(qit) : std::next(qit);
    }
    if (!dc) return;
    // Before anything it touches is destroyed, and outside the lock it takes.
    if (dc->repaintThread.joinable()) {
        dc->repaintRun.store(false);
        dc->repaintThread.join();
    }
    {
        std::lock_guard<std::mutex> lk(dc->lock);
        for (auto& kv : dc->swapchains) ReleasePrimary(device, kv.first);
    }
    DrainChannelFor(device, VK_NULL_HANDLE, dc->shm);
    // Say the layer has gone. A reader that finds a pid here checks it is alive, so a crash is
    // caught too, but an orderly exit should not need anyone to go looking.
    if (dc->shm.hdr && dc->shm.hdr->layerPid.load() == uint32_t(getpid())) {
        dc->shm.hdr->layerPid.store(0);
        dc->shm.hdr->layerCompositionUp.store(0);
    }
    if (dc->vkDeviceWaitIdle) dc->vkDeviceWaitIdle(device);
    {
        std::lock_guard<std::mutex> lk(dc->lock);
        for (auto& kv : dc->swapchains) {
            if (kv.second) DestroySwapchainResources(dc, *kv.second);
        }
        dc->swapchains.clear();
    }
    if (dc->vkDestroyDevice) dc->vkDestroyDevice(device, pAllocator);
    delete dc;
}

static DeviceChain* FindDevice(VkDevice device) {
    std::lock_guard<std::mutex> lk(g_stateMutex);
    auto it = g_devices.find(device);
    return it == g_devices.end() ? nullptr : it->second;
}

static void RememberQueue(DeviceChain* dc, VkQueue queue, uint32_t family) {
    if (!queue) return;
    {
        std::lock_guard<std::mutex> lk(dc->lock);
        dc->queueFamilies[queue] = family;
        if (!dc->queueLocks[queue]) dc->queueLocks[queue] = std::make_shared<std::mutex>();
    }
    std::lock_guard<std::mutex> slk(g_stateMutex);
    g_queueDevices[queue] = dc;
}

static VKAPI_ATTR void VKAPI_CALL Hook_GetDeviceQueue(VkDevice device, uint32_t family,
                                                      uint32_t index, VkQueue* pQueue) {
    DeviceChain* dc = FindDevice(device);
    if (!dc || !dc->vkGetDeviceQueue) return;
    dc->vkGetDeviceQueue(device, family, index, pQueue);
    RememberQueue(dc, *pQueue, family);
}

// The 1.1 way of asking for a queue, and the only way to reach one created with
// VkDeviceQueueCreateFlags. A game that uses it never registered its queue through the hook above,
// so the present path could not tell which family the queue belonged to and fell back to family
// zero -- which is the family the command pool was then created on, and need not be the queue's.
static VKAPI_ATTR void VKAPI_CALL Hook_GetDeviceQueue2(VkDevice device,
                                                       const VkDeviceQueueInfo2* pQueueInfo,
                                                       VkQueue* pQueue) {
    DeviceChain* dc = FindDevice(device);
    if (!dc || !dc->vkGetDeviceQueue2) return;
    dc->vkGetDeviceQueue2(device, pQueueInfo, pQueue);
    if (pQueueInfo) RememberQueue(dc, *pQueue, pQueueInfo->queueFamilyIndex);
}

// ---------------------------------------------------------------------------
// Swapchain
// ---------------------------------------------------------------------------
// Which swapchain formats the pass can work in. Every one of them has a UNORM twin the composition
// uses internally; the ten-bit and float entries are new here, and are what lets an HDR game reach
// the model at all -- the encode is exactly the step that turns open-ended light into the kind of
// picture the model was trained on.
static bool SupportedFormat(VkFormat f) {
    return dlssnr::CompositionFormat(f) != VK_FORMAT_UNDEFINED;
}

// What a swapchain's format and colour space together say about the light in the frame.
//
// A float swapchain is the easy case: games hand over linear light and the HDR path divides it by
// the white point and hands the model the result. The ten-bit formats are the ones worth the colour
// space: on a desktop set to HDR10 they carry ST 2084 code -- absolute nits, which is why the old
// display-referred reading of them (tone map as if it were SDR) banding-crushed them to eight bits
// on the way to the model. A ten-bit swapchain in an SDR colour space is just a bit more precision
// on a tone-mapped frame, and stays on the SDR path.
static uint32_t DetectHdrKind(VkFormat f, VkColorSpaceKHR cs) {
    if (f == VK_FORMAT_R16G16B16A16_SFLOAT) return kHdrLinearFp16;
    const bool tenBit = f == VK_FORMAT_A2R10G10B10_UNORM_PACK32 ||
                        f == VK_FORMAT_A2B10G10R10_UNORM_PACK32 ||
                        f == VkFormat(1000452000) /* R12G12B12A16_UNORM_PACK32 */;
    const bool pq = cs == VK_COLOR_SPACE_HDR10_ST2084_EXT ||
                    cs == VkColorSpaceKHR(1000459000) /* HDR10_ST2084_COMPATIBLE */;
    if (tenBit && pq) return kHdrPq10;
    // A float swapchain in a linear BT.2020 space is still linear light; nothing else here is HDR.
    return kHdrNone;
}

// Announces itself before it blocks, so the repaint can get out of the way. See lifecycleWaiting.
struct LifecycleGuard {
    DeviceChain* dc;
    explicit LifecycleGuard(DeviceChain* d) : dc(d) { if (dc) dc->lifecycleWaiting.store(true); }
    ~LifecycleGuard() { if (dc) dc->lifecycleWaiting.store(false); }
};

static VKAPI_ATTR VkResult VKAPI_CALL Hook_CreateSwapchainKHR(
    VkDevice device, const VkSwapchainCreateInfoKHR* pCreateInfo,
    const VkAllocationCallbacks* pAllocator, VkSwapchainKHR* pSwapchain) {
    DeviceChain* dc = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_stateMutex);
        auto it = g_devices.find(device);
        if (it != g_devices.end()) dc = it->second;
    }
    if (!dc || !dc->vkCreateSwapchainKHR) return VK_ERROR_INITIALIZATION_FAILED;

    VkSwapchainCreateInfoKHR m = *pCreateInfo;
    if (!dc->inert && LayerEnabled() && SupportedFormat(pCreateInfo->imageFormat))
        m.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

    VkResult res = dc->vkCreateSwapchainKHR(device, &m, pAllocator, pSwapchain);
    if (res != VK_SUCCESS || dc->inert || !LayerEnabled()) return res;

    uint32_t count = 0;
    dc->vkGetSwapchainImagesKHR(device, *pSwapchain, &count, nullptr);
    std::vector<VkImage> images(count);
    dc->vkGetSwapchainImagesKHR(device, *pSwapchain, &count, images.data());

    auto sc = std::make_shared<SwapchainState>();
    sc->images = std::move(images);
    sc->format = pCreateInfo->imageFormat;
    sc->hdrKind = DetectHdrKind(sc->format, pCreateInfo->imageColorSpace);
    sc->width = pCreateInfo->imageExtent.width;
    sc->height = pCreateInfo->imageExtent.height;
    const bool tooSmall = sc->width < kMinW || sc->height < kMinH;
    sc->passThrough = !SupportedFormat(sc->format) || sc->width > kMaxW || sc->height > kMaxH || tooSmall;

    LifecycleGuard lifecycle(dc);
    std::lock_guard<std::mutex> lk(dc->lock);
    Log("[layer] swapchain %p %ux%u fmt=%d hdr=%u passThrough=%d%s", (void*)*pSwapchain,
        pCreateInfo->imageExtent.width, pCreateInfo->imageExtent.height,
        (int)pCreateInfo->imageFormat, sc->hdrKind, (int)sc->passThrough,
        sc->passThrough ? (!SupportedFormat(sc->format) ? " (unsupported format)"
                          : tooSmall ? " (too small)" : " (too large)") : "");
    dc->swapchains[*pSwapchain] = std::move(sc);
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL Hook_DestroySwapchainKHR(VkDevice device,
    VkSwapchainKHR swapchain, const VkAllocationCallbacks* pAllocator) {
    DeviceChain* dc = FindDevice(device);
    if (!dc) return;
    ReleasePrimary(device, swapchain);
    LifecycleGuard lifecycle(dc);
    std::shared_ptr<SwapchainState> sc;
    {
        std::lock_guard<std::mutex> lk(dc->lock);
        auto it = dc->swapchains.find(swapchain);
        if (it != dc->swapchains.end()) {
            sc = std::move(it->second);
            dc->swapchains.erase(it);
        }
    }
    if (sc) {
        std::lock_guard<std::mutex> opLk(sc->opMutex);
        { std::lock_guard<std::mutex> acqLk(sc->acquireMutex); }
        DrainChannelFor(device, swapchain, dc->shm);
        WaitSwapchainFences(dc, *sc);
        DestroySwapchainResources(dc, *sc);
    }
    if (dc->vkDestroySwapchainKHR) dc->vkDestroySwapchainKHR(device, swapchain, pAllocator);
}

// ---------------------------------------------------------------------------
// Present-time neural round-trip
// ---------------------------------------------------------------------------
// Give a dispatchable object this layer allocated the dispatch table the loader expects on it.
//
// VkCommandBuffer and VkQueue are dispatchable: their first word points at a dispatch table, and
// every layer below reads it to find its own state for that object. The loader fills that word in
// for objects the application allocates through the trampoline -- but a layer that allocates one by
// calling straight down the chain bypasses the trampoline, so the loader never sees it and the word
// keeps whatever the ICD left there. The loader hands each layer vkSetDeviceLoaderData precisely so
// it can do that fill-in itself, and calling it is mandatory, not advisory.
//
// Skipping it is invisible with no other layer present: the next call goes straight to the driver,
// which does not read the word. Add any second layer -- Steam's overlay, MangoHud, validation -- and
// that layer reads the word, finds the ICD's loader magic instead of a table, and aborts. Validation
// says so out loud: 'The VkDevice dispatch handle was not found and Validation will crash.'
static bool SetLoaderData(DeviceChain* dc, void* object) {
    if (!dc->setDeviceLoaderData) return true;  // no loader in the chain; nothing to fill in
    return dc->setDeviceLoaderData(dc->self, object) == VK_SUCCESS;
}

static bool CreateResources(DeviceChain* dc, SwapchainState& sc, uint32_t family) {
    VkDevice d = dc->self;

    VkCommandPoolCreateInfo cpci{};
    cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpci.queueFamilyIndex = family;
    if (dc->vkCreateCommandPool(d, &cpci, nullptr, &sc.pool) != VK_SUCCESS) return false;
    VkCommandBufferAllocateInfo cbai{};
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = sc.pool;
    cbai.commandBufferCount = 3;
    VkCommandBuffer cbs[3] = {};
    if (dc->vkAllocateCommandBuffers(d, &cbai, cbs) != VK_SUCCESS) {
        DestroySwapchainResources(dc, sc);
        return false;
    }
    sc.cb = cbs[0];
    sc.cbXfer = cbs[1];
    sc.cbLeg2 = cbs[2];
    for (VkCommandBuffer cb : cbs) {
        if (!SetLoaderData(dc, cb)) {
            Log("[layer] vkSetDeviceLoaderData failed for a present command buffer");
            DestroySwapchainResources(dc, sc);
            return false;
        }
    }
    VkFenceCreateInfo fci{};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    if (dc->vkCreateFence(d, &fci, nullptr, &sc.fenceLeg1) != VK_SUCCESS ||
        dc->vkCreateFence(d, &fci, nullptr, &sc.fenceXfer) != VK_SUCCESS ||
        dc->vkCreateFence(d, &fci, nullptr, &sc.fenceLeg2) != VK_SUCCESS) {
        DestroySwapchainResources(dc, sc);
        return false;
    }

    if (!dc->instance) {
        DestroySwapchainResources(dc, sc);
        return false;
    }
    sc.comp = std::make_unique<dlssnr::Composition>(&dc->table, &dc->instance->table, d, dc->physical);
    if (!sc.comp->Usable()) {
        Log("[layer] composition unavailable: %s", sc.comp->Reason());
        DestroySwapchainResources(dc, sc);
        return false;
    }
    return true;
}

// Every Vulkan result on the present path, looked at rather than collapsed into a bool.
//
// A failure here was previously indistinguishable from 'nothing to do': the call returned false, the
// caller presented the original frame, and the next frame tried exactly the same thing again. That is
// the right answer for a transient failure and the wrong one for VK_ERROR_DEVICE_LOST, where the
// device is gone, every subsequent call will fail the same way, and the log fills with it.
//
// Losing the device also latches the layer inert, because after that point the fail-open path is the
// only correct one and it costs nothing to take it directly.
static bool NoteVk(DeviceChain* dc, VkResult r, const char* what) {
    if (r == VK_SUCCESS) return true;
    if (r == VK_ERROR_DEVICE_LOST) {
        if (!dc->inert.exchange(true)) Log("[layer] %s -> DEVICE_LOST; layer inert for this device", what);
        return false;
    }
    static std::atomic<uint32_t> reported{0};
    if (reported.fetch_add(1) < 8) Log("[layer] %s -> %d", what, (int) r);
    return false;
}

static void ImportDmaBufs(DeviceChain* dc, SwapchainState& sc, bool allowAnswer) {
    if (!sc.comp || !sc.comp->DmaBuf() || !dc->shm.hdr) return;
    ShmHeader* hdr = dc->shm.hdr;
    const uint32_t ps = hdr->proxyExportSeq.load();
    if (ps && ps != sc.proxySeqSeen) {
        const int fd = AdoptPeerFd(hdr->proxyPid.load(), hdr->proxyFd.load());
        if (fd >= 0 && sc.comp->ImportProxy(fd, sc.comp->ModelWidth(), sc.comp->ModelHeight()))
            sc.proxySeqSeen = ps;
    } else if (!ps) {
        sc.proxySeqSeen = 0;
    }
    if (allowAnswer) {
        const uint32_t as = hdr->answerExportSeq.load();
        if (as && as != sc.answerSeqSeen) {
            const int fd = AdoptPeerFd(hdr->answerPid.load(), hdr->answerFd.load());
            if (fd >= 0 && sc.comp->ImportAnswerFd(fd, sc.comp->ModelWidth(), sc.comp->ModelHeight()))
                sc.answerSeqSeen = as;
        } else if (!as) {
            sc.answerSeqSeen = 0;
        }
    }
}

static bool ProcessPresent(DeviceChain* dc, VkSwapchainKHR swapchain, SwapchainState& sc,
                           VkQueue queue, VkImage swapchainImage, uint32_t waitCount,
                           const VkSemaphore* waitSemaphores, bool repaint,
                           bool* waitsConsumed) {
    if (waitsConsumed) *waitsConsumed = false;
    if (!sc.comp) return false;
    VkDevice d = dc->self;
    const bool time = TimeEnabled();
    const double t0 = time ? NowMs() : 0.0;

    // Wait for any previous GPU leg on this swapchain before reusing its command buffers or
    // composed surfaces. Under pipelining, leg 2 of the previous present already finished while
    // the game rendered this frame, so this wait is normally zero-cost.
    if (!WaitSwapchainFences(dc, sc)) return false;

    const bool wantPipeSlots = PipelinedEnabled();
    const bool wantPipeline = wantPipeSlots && !repaint;
    {
        std::lock_guard<std::mutex> clk(g_channelMutex);
        if (!ChannelReadyLocked(dc->shm)) return false;
        if (g_channel.inFlight &&
            (!wantPipeline || g_channel.ownerDevice != dc->self || g_channel.ownerSwapchain != swapchain)) {
            DrainChannelLocked(dc->shm, 250.0);
            if (!ChannelReadyLocked(dc->shm)) return false;
        }
    }

    dlssnr::FrameSettings fs = dlssnr::FrameSettings::Read(dc->shm.hdr);
    if (repaint) fs.holdFrame = 1;

    const uint32_t hdrMode = dc->shm.hdr ? dc->shm.hdr->hdrMode.load() : kHdrAuto;
    const bool hdrActive = hdrMode != kHdrOff && (hdrMode == kHdrForce || sc.hdrKind != kHdrNone);
    const bool hdrProxy = hdrActive && dc->shm.hdr &&
                          dc->shm.hdr->proxyFormat.load() == kProxyRgba16F;
    const uint32_t hdrTransfer = sc.hdrKind == kHdrPq10 ? 1u : 0u;
    const bool linearHdr =
        hdrProxy || dlssnr::ColourIsLinearHdr(sc.format, dc->shm.hdr ? dc->shm.hdr->colourMode.load() : kColourAuto);

    sc.comp->SetDmaBuf(DmaBufEnabled(dc->multiNvidia));

    uint32_t mw = 0, mh = 0;
    dlssnr::Composition::ModelExtent(sc.width, sc.height, fs, mw, mh);
    const size_t needBytes = size_t(mw) * mh * (hdrProxy ? 8 : 4);
    const bool needRebuild = sc.comp->NeedsRebuild(sc.width, sc.height, sc.format, fs, linearHdr,
                                                   hdrProxy, hdrTransfer, wantPipeSlots);
    bool needMap = false;
    {
        std::lock_guard<std::mutex> clk(g_channelMutex);
        needMap = dc->shm.hdr &&
                  (dc->shm.mappedFrameBytes < needBytes || !dc->shm.inPixels || !dc->shm.outPixels ||
                   !sc.comp->TransportMatches(dc->shm.inPixels, dc->shm.outPixels, dc->shm.mappedFrameBytes));
    }

    if (needRebuild || needMap) {
        std::lock_guard<std::mutex> clk(g_channelMutex);
        DrainChannelLocked(dc->shm, 250.0);
        if (!ChannelReadyLocked(dc->shm)) return false;
        if (dc->shm.hdr && ShmOpen(dc->shm) && ShmMapFrames(dc->shm, needBytes))
            sc.comp->SetTransport(dc->shm.inPixels, dc->shm.outPixels, dc->shm.mappedFrameBytes);
        else
            sc.comp->SetTransport(nullptr, nullptr, 0);
        if (!sc.comp->Prepare(sc.width, sc.height, sc.format, fs, linearHdr, hdrProxy, hdrTransfer,
                              wantPipeSlots)) {
            Log("[layer] composition cannot run here: %s", sc.comp->Reason());
            return false;
        }
        if (needRebuild) {
            sc.proxySeqSeen = 0;
            sc.answerSeqSeen = 0;
        }
    }

    if (repaint && !sc.comp->HasCapturedFrame()) {
        static std::once_flag said;
        std::call_once(said, [] {
            Log("[layer] idle repaint: the rebuild could not keep the captured frame; waiting for a "
                "real one rather than composing the screen back onto itself");
        });
        return false;
    }

    if (dc->shm.hdr) {
        if (const uint32_t frames = dc->shm.hdr->captureRequest.exchange(0); frames > 0)
            sc.comp->RequestCapture(std::min<uint32_t>(frames, 64));
    }

    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

    if (sc.waitStages.size() < waitCount)
        sc.waitStages.resize(waitCount, VK_PIPELINE_STAGE_TRANSFER_BIT);

    auto qm = QueueMutex(dc, queue);
    const auto submitCb = [&](VkCommandBuffer cb, VkFence fence, bool withWaits) {
        if (!NoteVk(dc, dc->vkEndCommandBuffer(cb), "vkEndCommandBuffer")) return false;
        VkSubmitInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cb;
        if (withWaits && waitCount) {
            si.waitSemaphoreCount = waitCount;
            si.pWaitSemaphores = waitSemaphores;
            si.pWaitDstStageMask = sc.waitStages.data();
        }
        VkResult r;
        {
            std::lock_guard<std::mutex> qlk(*qm);
            r = dc->vkQueueSubmit(queue, 1, &si, fence);
        }
        if (!NoteVk(dc, r, "vkQueueSubmit")) return false;
        if (waitsConsumed && withWaits && waitCount != 0) *waitsConsumed = true;
        return true;
    };
    const auto waitAndReset = [&](VkFence fence) {
        if (!NoteVk(dc, dc->vkWaitForFences(d, 1, &fence, VK_TRUE, UINT64_MAX), "vkWaitForFences"))
            return false;
        dc->vkResetFences(d, 1, &fence);
        return true;
    };
    const auto recordStats = [&](double tReturn) {
        if (dc->shm.hdr) {
            ShmStore64(dc->shm.hdr->layerFramesLo, dc->shm.hdr->layerFramesHi, ++dc->framesComposed);
            dc->shm.hdr->layerWidth.store(sc.width);
            dc->shm.hdr->layerHeight.store(sc.height);
            dc->shm.hdr->layerFormat.store(uint32_t(sc.format));
            dc->shm.hdr->layerCompositionUp.store(1);
            dc->shm.hdr->layerPid.store(uint32_t(getpid()));
            dc->shm.hdr->layerMsBits.store(FloatToBits(float(tReturn - t0)));
            dc->shm.hdr->layerMeasuredWhiteBits.store(FloatToBits(sc.comp->MeasuredWhitePoint()));
            dc->shm.hdr->layerHeartbeat.fetch_add(1);
        }
    };

    // ---- Synchronous path (default DLSSNR_PIPELINED=0, or idle repaint) ----
    if (!wantPipeline) {
        std::unique_lock<std::mutex> chanLk(g_channelMutex);
        if (!ChannelReadyLocked(dc->shm)) return false;
        ImportDmaBufs(dc, sc, /*allowAnswer=*/true);
        const bool answerViaFd = sc.comp->AnswerViaFd();
        sc.comp->SetAnswerViaFd(answerViaFd);
        if (dc->shm.hdr) {
            dc->shm.hdr->hdrDetected.store(sc.hdrKind);
            dc->shm.hdr->hdrActive.store(hdrActive ? 1u : 0u);
            dc->shm.hdr->layerProxySeq.store(sc.comp->ProxyActive() ? sc.proxySeqSeen : 0u);
            dc->shm.hdr->layerAnswerSeq.store(answerViaFd ? sc.answerSeqSeen : 0u);
        }

        if (!NoteVk(dc, dc->vkBeginCommandBuffer(sc.cb, &bi), "vkBeginCommandBuffer")) return false;
        if (!sc.comp->RecordCapture(sc.cb, swapchainImage, fs, 0, /*transferOut=*/true)) {
            dc->vkEndCommandBuffer(sc.cb);
            return false;
        }
        if (!submitCb(sc.cb, sc.fenceLeg1, true)) return false;
        sc.leg1Pending = true;
        if (!waitAndReset(sc.fenceLeg1)) return false;
        sc.leg1Pending = false;
        sc.comp->ConsumeMeter(0);
        const double tCapture = time ? NowMs() : 0.0;

        const bool ok = ShmProcessFrame(dc->shm, sc.comp->ModelWidth(), sc.comp->ModelHeight(),
                                        sc.comp->ModelBytes(), sc.comp->ProxyPixels(),
                                        sc.comp->ModelPixels(), sc.comp->ProxyActive(), answerViaFd,
                                        sc.comp->HdrProxyActive());
        chanLk.unlock();
        if (!ok) return false;
        sc.comp->MarkModelFrame();
        const double tHelper = time ? NowMs() : 0.0;

        if (!NoteVk(dc, dc->vkBeginCommandBuffer(sc.cbLeg2, &bi), "vkBeginCommandBuffer")) return false;
        if (!sc.comp->RecordCompose(sc.cbLeg2, swapchainImage, fs, 0, /*modelPreloaded=*/false)) {
            dc->vkEndCommandBuffer(sc.cbLeg2);
            return false;
        }
        if (!submitCb(sc.cbLeg2, sc.fenceLeg2, false)) return false;
        sc.leg2Pending = true;
        const double tReturn = time ? NowMs() : 0.0;
        recordStats(tReturn);

        if (time) {
            static int frameNo = 0;
            if (++frameNo % TimeInterval() == 0) {
                Log("[time] encode=%.2f helper=%.2f resolve=%.2f total=%.2f ms (model %ux%u)",
                    tCapture - t0, tHelper - tCapture, tReturn - tHelper, tReturn - t0,
                    sc.comp->ModelWidth(), sc.comp->ModelHeight());
            }
        }
        return true;
    }

    // ---- 1-frame pipelined path (DLSSNR_PIPELINED=1) ----
    bool hasPrev = false;
    ChannelState prev{};
    {
        std::lock_guard<std::mutex> clk(g_channelMutex);
        if (g_channel.inFlight && g_channel.ownerDevice == dc->self &&
            g_channel.ownerSwapchain == swapchain) {
            hasPrev = true;
            prev = g_channel;
        }
    }
    const uint32_t curSlot = hasPrev ? (1u - prev.slot) : 0u;

    // Cold start (frame 0 or first frame after drain/rebuild): submit proxy 0 to the helper and
    // present the original frame untouched while the helper evaluates in parallel with frame 1.
    if (!hasPrev) {
        std::lock_guard<std::mutex> clk(g_channelMutex);
        if (!ChannelReadyLocked(dc->shm)) return false;
        ImportDmaBufs(dc, sc, /*allowAnswer=*/true);
        if (!NoteVk(dc, dc->vkBeginCommandBuffer(sc.cb, &bi), "vkBeginCommandBuffer")) return false;
        if (!sc.comp->RecordCapture(sc.cb, swapchainImage, fs, curSlot, /*transferOut=*/true)) {
            dc->vkEndCommandBuffer(sc.cb);
            return false;
        }
        if (!submitCb(sc.cb, sc.fenceLeg1, true)) return false;
        sc.leg1Pending = true;
        if (!waitAndReset(sc.fenceLeg1)) return false;
        sc.leg1Pending = false;
        sc.comp->ConsumeMeter(curSlot);

        const bool nextAnswerViaFd = sc.comp->AnswerViaFd();
        sc.comp->SetAnswerViaFd(nextAnswerViaFd);
        if (dc->shm.hdr) {
            dc->shm.hdr->hdrDetected.store(sc.hdrKind);
            dc->shm.hdr->hdrActive.store(hdrActive ? 1u : 0u);
            dc->shm.hdr->layerProxySeq.store(sc.comp->ProxyActive() ? sc.proxySeqSeen : 0u);
            dc->shm.hdr->layerAnswerSeq.store(nextAnswerViaFd ? sc.answerSeqSeen : 0u);
        }
        uint32_t req = 0;
        if (ShmSubmitRequest(dc->shm, sc.comp->ModelWidth(), sc.comp->ModelHeight(),
                             sc.comp->ModelBytes(), sc.comp->ProxyPixels(), sc.comp->ProxyActive(),
                             sc.comp->HdrProxyActive(), req)) {
            g_channel = ChannelState{};
            g_channel.inFlight = true;
            g_channel.ownerDevice = dc->self;
            g_channel.ownerSwapchain = swapchain;
            g_channel.req = req;
            g_channel.w = sc.comp->ModelWidth();
            g_channel.h = sc.comp->ModelHeight();
            g_channel.bytes = sc.comp->ModelBytes();
            g_channel.slot = curSlot;
            g_channel.answerViaFd = nextAnswerViaFd;
            g_channel.fs = fs;
        }
        return false;
    }

    // Steady state:
    // 1) Encode frame N into curSlot on GPU 0 (without touching the shared transport yet).
    if (!NoteVk(dc, dc->vkBeginCommandBuffer(sc.cb, &bi), "vkBeginCommandBuffer")) return false;
    if (!sc.comp->RecordCapture(sc.cb, swapchainImage, fs, curSlot, /*transferOut=*/false)) {
        dc->vkEndCommandBuffer(sc.cb);
        return false;
    }
    if (!submitCb(sc.cb, sc.fenceLeg1, true)) return false;
    sc.leg1Pending = true;
    const double tLeg1Sub = time ? NowMs() : 0.0;

    // 2-4) Hold g_channelMutex across helper wait, transport exchange, and next SHM submit so no
    //      other swapchain can remap SHM or overwrite pixels mid-exchange. Queue locks are never
    //      held across the wait, so game submits/acquires remain unblocked.
    bool prevOk = false;
    double tHelper = 0.0;
    double tXfer = 0.0;
    {
        std::unique_lock<std::mutex> chanLk(g_channelMutex);
        if (!g_channel.inFlight || g_channel.ownerDevice != dc->self ||
            g_channel.ownerSwapchain != swapchain || g_channel.req != prev.req) {
            chanLk.unlock();
            if (waitAndReset(sc.fenceLeg1)) {
                sc.leg1Pending = false;
                sc.comp->ConsumeMeter(curSlot);
            }
            return false;
        }
        bool timedOut = false;
        prevOk = ShmWaitResponse(dc->shm, prev.req, prev.w, prev.h, prev.bytes,
                                 sc.comp->ModelPixels(), prev.answerViaFd, 0.0, &timedOut);
        tHelper = time ? NowMs() : 0.0;

        if (timedOut || dc->shm.dead) {
            g_channel = ChannelState{};
            g_channel.timedOut = true;
            g_channel.req = prev.req;
            chanLk.unlock();
            if (waitAndReset(sc.fenceLeg1)) {
                sc.leg1Pending = false;
                sc.comp->ConsumeMeter(curSlot);
            }
            return false;
        }
        g_channel = ChannelState{};

        // If the helper switched proxy format (8-bit <-> float16) while curSlot was encoding,
        // skip submitting the old-format proxy so the next present rebuilds at the new format.
        const bool postHdrProxy = hdrActive && dc->shm.hdr &&
                                  dc->shm.hdr->proxyFormat.load() == kProxyRgba16F;
        if (postHdrProxy != hdrProxy) {
            chanLk.unlock();
            if (waitAndReset(sc.fenceLeg1)) {
                sc.leg1Pending = false;
                sc.comp->ConsumeMeter(curSlot);
            }
            return false;
        }

        // 3) Helper is now idle. Refresh dma-buf imports (keeping answerXfer intact if prev used it),
        //    then exchange transport buffers: copy curSlot's proxy out and upload prev's answer into
        //    _model so the helper can immediately begin evaluating frame N.
        const bool uploadFromFd = prevOk && prev.answerViaFd && sc.comp->DmaBuf() && sc.comp->AnswerImported();
        ImportDmaBufs(dc, sc, /*allowAnswer=*/!uploadFromFd);

        if (!NoteVk(dc, dc->vkBeginCommandBuffer(sc.cbXfer, &bi), "vkBeginCommandBuffer")) {
            chanLk.unlock();
            WaitSwapchainFences(dc, sc);
            return false;
        }
        if (!sc.comp->RecordTransferExchange(sc.cbXfer, curSlot, /*uploadModel=*/prevOk, uploadFromFd)) {
            dc->vkEndCommandBuffer(sc.cbXfer);
            chanLk.unlock();
            WaitSwapchainFences(dc, sc);
            return false;
        }
        if (!submitCb(sc.cbXfer, sc.fenceXfer, false)) {
            chanLk.unlock();
            WaitSwapchainFences(dc, sc);
            return false;
        }
        sc.xferPending = true;

        VkFence waitPair[2] = { sc.fenceLeg1, sc.fenceXfer };
        if (!NoteVk(dc, dc->vkWaitForFences(d, 2, waitPair, VK_TRUE, UINT64_MAX),
                    "vkWaitForFences(leg1+xfer)"))
            return false;
        dc->vkResetFences(d, 2, waitPair);
        sc.leg1Pending = false;
        sc.xferPending = false;
        sc.comp->ConsumeMeter(curSlot);
        tXfer = time ? NowMs() : 0.0;

        // 4) Kick off helper evaluation of frame N right away so GPU 1 runs in parallel with Leg 2
        //    and with the game rendering frame N+1.
        const bool nextAnswerViaFd = sc.comp->AnswerViaFd();
        sc.comp->SetAnswerViaFd(nextAnswerViaFd);
        if (dc->shm.hdr) {
            dc->shm.hdr->hdrDetected.store(sc.hdrKind);
            dc->shm.hdr->hdrActive.store(hdrActive ? 1u : 0u);
            dc->shm.hdr->layerProxySeq.store(sc.comp->ProxyActive() ? sc.proxySeqSeen : 0u);
            dc->shm.hdr->layerAnswerSeq.store(nextAnswerViaFd ? sc.answerSeqSeen : 0u);
        }
        uint32_t nextReq = 0;
        if (ShmSubmitRequest(dc->shm, sc.comp->ModelWidth(), sc.comp->ModelHeight(),
                             sc.comp->ModelBytes(), sc.comp->ProxyPixels(), sc.comp->ProxyActive(),
                             sc.comp->HdrProxyActive(), nextReq)) {
            g_channel = ChannelState{};
            g_channel.inFlight = true;
            g_channel.ownerDevice = dc->self;
            g_channel.ownerSwapchain = swapchain;
            g_channel.req = nextReq;
            g_channel.w = sc.comp->ModelWidth();
            g_channel.h = sc.comp->ModelHeight();
            g_channel.bytes = sc.comp->ModelBytes();
            g_channel.slot = curSlot;
            g_channel.answerViaFd = nextAnswerViaFd;
            g_channel.fs = fs;
        }
    }

    // 5) Compose frame N-1 onto swapchainImage (or fail-open if helper couldn't use N-1).
    if (!prevOk) return false;
    sc.comp->MarkModelFrame();

    if (!NoteVk(dc, dc->vkBeginCommandBuffer(sc.cbLeg2, &bi), "vkBeginCommandBuffer")) return false;
    if (!sc.comp->RecordCompose(sc.cbLeg2, swapchainImage, prev.fs, prev.slot,
                                /*modelPreloaded=*/true)) {
        dc->vkEndCommandBuffer(sc.cbLeg2);
        return false;
    }
    if (!submitCb(sc.cbLeg2, sc.fenceLeg2, false)) return false;
    sc.leg2Pending = true;
    const double tReturn = time ? NowMs() : 0.0;
    recordStats(tReturn);

    if (time) {
        static int frameNo = 0;
        if (++frameNo % TimeInterval() == 0) {
            Log("[time] pipe leg1=%.2f wait=%.2f xfer=%.2f leg2=%.2f total=%.2f ms (model %ux%u)",
                tLeg1Sub - t0, tHelper - tLeg1Sub, tXfer - tHelper, tReturn - tXfer, tReturn - t0,
                sc.comp->ModelWidth(), sc.comp->ModelHeight());
        }
    }
    return true;
}

static DeviceChain* DeviceForQueue(VkQueue queue) {
    std::lock_guard<std::mutex> lk(g_stateMutex);
    auto qit = g_queueDevices.find(queue);
    if (qit != g_queueDevices.end()) return qit->second;
    if (g_devices.size() == 1) return g_devices.begin()->second;
    return nullptr;
}

static VKAPI_ATTR VkResult VKAPI_CALL Hook_QueuePresentKHR(VkQueue queue,
                                                            const VkPresentInfoKHR* pPresentInfo) {
    DeviceChain* dc = DeviceForQueue(queue);
    if (!dc || !dc->vkQueuePresentKHR) return VK_ERROR_INITIALIZATION_FAILED;
    dc->lastPresentMs.store(NowMs(), std::memory_order_relaxed);

    bool waitsConsumed = false;
    std::shared_ptr<SwapchainState> activeSc;
    std::unique_lock<std::mutex> activeOpLk;

    if (!dc->inert && LayerEnabled()) {
        bool neuralOn = false;
        {
            std::lock_guard<std::mutex> clk(g_channelMutex);
            PollHotkeys(dc);
            neuralOn = ShmNeuralEnabled(dc->shm);
            if (!neuralOn && g_channel.inFlight && g_channel.ownerDevice == dc->self)
                DrainChannelLocked(dc->shm, 250.0);
        }
        if (!neuralOn) {
            auto qm = QueueMutex(dc, queue);
            std::lock_guard<std::mutex> qlk(*qm);
            return dc->vkQueuePresentKHR(queue, pPresentInfo);
        }

        uint32_t family = 0;
        {
            std::lock_guard<std::mutex> dlk(dc->lock);
            auto qit = dc->queueFamilies.find(queue);
            if (qit != dc->queueFamilies.end()) family = qit->second;
        }

        // When a present carries multiple swapchains, select the largest eligible swapchain
        // independent of array order, breaking equal-area ties in favour of the current primary.
        uint32_t bestIdx = UINT32_MAX;
        uint64_t bestArea = 0;
        bool bestIsPrimary = false;
        std::shared_ptr<SwapchainState> bestSc;
        if (pPresentInfo->swapchainCount > 0) {
            std::lock_guard<std::mutex> dlk(dc->lock);
            for (uint32_t i = 0; i < pPresentInfo->swapchainCount; ++i) {
                auto sit = dc->swapchains.find(pPresentInfo->pSwapchains[i]);
                if (sit == dc->swapchains.end() || !sit->second) continue;
                const auto& cand = sit->second;
                if (cand->passThrough || pPresentInfo->pImageIndices[i] >= cand->images.size())
                    continue;
                const uint64_t area = uint64_t(cand->width) * cand->height;
                const bool candPrimary = IsPrimary(dc->self, pPresentInfo->pSwapchains[i]);
                if (bestIdx == UINT32_MAX || area > bestArea ||
                    (area == bestArea && candPrimary && !bestIsPrimary)) {
                    bestIdx = i;
                    bestArea = area;
                    bestIsPrimary = candPrimary;
                    bestSc = cand;
                }
            }
        }

        if (bestIdx != UINT32_MAX && bestSc) {
            const VkSwapchainKHR sw = pPresentInfo->pSwapchains[bestIdx];
            const uint32_t imgIdx = pPresentInfo->pImageIndices[bestIdx];
            std::unique_lock<std::mutex> opLk(bestSc->opMutex);
            if (!bestSc->passThrough && imgIdx < bestSc->images.size()) {
                // One swapchain drives the channel; the rest present raw. See ClaimPrimary.
                if (!ClaimPrimary(dc->self, sw, bestSc->width, bestSc->height)) {
                    static std::atomic<uint32_t> n{0};
                    const uint32_t k = n.fetch_add(1);
                    if (k < 3) Log("[layer] present: swapchain %p is not primary", (void*)sw);
                } else {
                    bestSc->queue = queue;
                    bool shmDead = false;
                    {
                        std::lock_guard<std::mutex> clk(g_channelMutex);
                        shmDead = dc->shm.dead;
                    }
                    if (!bestSc->ready && !shmDead) {
                        if (!CreateResources(dc, *bestSc, family)) {
                            Log("[layer] staging resources failed for swapchain %p (%ux%u, family %u); "
                                "passing this swapchain through",
                                (void*)sw, bestSc->width, bestSc->height, family);
                            bestSc->passThrough = true;
                            ReleasePrimary(dc->self, sw);
                        } else {
                            bestSc->ready = true;
                        }
                    }
                    if (!bestSc->ready || shmDead) {
                        ReleasePrimary(dc->self, sw);
                    } else {
                        const uint32_t waitCount = waitsConsumed ? 0u : pPresentInfo->waitSemaphoreCount;
                        bool submittedWaits = false;
                        const bool composed = ProcessPresent(dc, sw, *bestSc, queue,
                                                             bestSc->images[imgIdx],
                                                             waitCount, pPresentInfo->pWaitSemaphores,
                                                             /*repaint=*/false, &submittedWaits);
                        waitsConsumed = waitsConsumed || submittedWaits;
                        if (!composed) ++dc->framesPassedThrough;
                        if (VerboseEnabled()) {
                            Log("[present] swapchain=%p image=%u seq=%u composed=%d",
                                (void*)sw, imgIdx,
                                dc->shm.hdr ? dc->shm.hdr->seq_req.load() : 0u, int(composed));
                        }
                        // Keep opMutex held across dc->vkQueuePresentKHR so idle repaint cannot interleave.
                        activeSc = std::move(bestSc);
                        activeOpLk = std::move(opLk);
                    }
                }
            }
        }
        if (TimeEnabled()) {
            static int frameNo = 0;
            if (++frameNo % TimeInterval() == 0) {
                Log("[layer] composed=%llu passed through=%llu",
                    (unsigned long long)dc->framesComposed,
                    (unsigned long long)dc->framesPassedThrough);
            }
        }
    }

    auto qm = (!dc->inert && LayerEnabled()) ? QueueMutex(dc, queue) : std::shared_ptr<std::mutex>{};
    std::unique_lock<std::mutex> qlk;
    if (qm) qlk = std::unique_lock<std::mutex>(*qm);

    if (!waitsConsumed) return dc->vkQueuePresentKHR(queue, pPresentInfo);

    // pNext is carried through untouched: present ids, present timing and the rest belong to the
    // caller and none of them are about semaphores.
    VkPresentInfoKHR pi = *pPresentInfo;
    pi.waitSemaphoreCount = 0;
    pi.pWaitSemaphores = nullptr;
    return dc->vkQueuePresentKHR(queue, &pi);
}

static VKAPI_ATTR VkResult VKAPI_CALL Hook_QueueSubmit(VkQueue queue, uint32_t submitCount,
                                                        const VkSubmitInfo* pSubmits, VkFence fence) {
    DeviceChain* dc = DeviceForQueue(queue);
    if (!dc || !dc->vkQueueSubmit) return VK_ERROR_INITIALIZATION_FAILED;
    if (!dc->inert && LayerEnabled()) {
        auto qm = QueueMutex(dc, queue);
        std::lock_guard<std::mutex> qlk(*qm);
        return dc->vkQueueSubmit(queue, submitCount, pSubmits, fence);
    }
    return dc->vkQueueSubmit(queue, submitCount, pSubmits, fence);
}

static VKAPI_ATTR VkResult VKAPI_CALL Hook_QueueSubmit2(VkQueue queue, uint32_t submitCount,
                                                         const VkSubmitInfo2* pSubmits, VkFence fence) {
    DeviceChain* dc = DeviceForQueue(queue);
    if (!dc || !dc->vkQueueSubmit2) return VK_ERROR_INITIALIZATION_FAILED;
    if (!dc->inert && LayerEnabled()) {
        auto qm = QueueMutex(dc, queue);
        std::lock_guard<std::mutex> qlk(*qm);
        return dc->vkQueueSubmit2(queue, submitCount, pSubmits, fence);
    }
    return dc->vkQueueSubmit2(queue, submitCount, pSubmits, fence);
}

static VKAPI_ATTR VkResult VKAPI_CALL Hook_QueueWaitIdle(VkQueue queue) {
    DeviceChain* dc = DeviceForQueue(queue);
    if (!dc || !dc->vkQueueWaitIdle) return VK_ERROR_INITIALIZATION_FAILED;
    if (!dc->inert && LayerEnabled()) {
        auto qm = QueueMutex(dc, queue);
        std::lock_guard<std::mutex> qlk(*qm);
        return dc->vkQueueWaitIdle(queue);
    }
    return dc->vkQueueWaitIdle(queue);
}

static VKAPI_ATTR VkResult VKAPI_CALL Hook_AcquireNextImageKHR(VkDevice device, VkSwapchainKHR swapchain,
                                                                uint64_t timeout, VkSemaphore semaphore,
                                                                VkFence fence, uint32_t* pImageIndex) {
    DeviceChain* dc = FindDevice(device);
    if (!dc || !dc->vkAcquireNextImageKHR) return VK_ERROR_INITIALIZATION_FAILED;
    if (!dc->inert && LayerEnabled()) {
        std::shared_ptr<SwapchainState> sc;
        {
            std::lock_guard<std::mutex> dlk(dc->lock);
            auto sit = dc->swapchains.find(swapchain);
            if (sit != dc->swapchains.end()) sc = sit->second;
        }
        if (sc) {
            std::lock_guard<std::mutex> acqLk(sc->acquireMutex);
            return dc->vkAcquireNextImageKHR(device, swapchain, timeout, semaphore, fence, pImageIndex);
        }
    }
    return dc->vkAcquireNextImageKHR(device, swapchain, timeout, semaphore, fence, pImageIndex);
}

// ---------------------------------------------------------------------------
// Loader entry points
// ---------------------------------------------------------------------------
static PFN_vkVoidFunction LookupHook(const char* n) {
    if (!std::strcmp(n, "vkCreateInstance")) return (PFN_vkVoidFunction)Hook_CreateInstance;
    if (!std::strcmp(n, "vkDestroyInstance")) return (PFN_vkVoidFunction)Hook_DestroyInstance;
    if (!std::strcmp(n, "vkEnumeratePhysicalDevices")) return (PFN_vkVoidFunction)Hook_EnumeratePhysicalDevices;
    if (!std::strcmp(n, "vkCreateDevice")) return (PFN_vkVoidFunction)Hook_CreateDevice;
    if (!std::strcmp(n, "vkDestroyDevice")) return (PFN_vkVoidFunction)Hook_DestroyDevice;
    if (!std::strcmp(n, "vkGetDeviceQueue")) return (PFN_vkVoidFunction)Hook_GetDeviceQueue;
    if (!std::strcmp(n, "vkGetDeviceQueue2")) return (PFN_vkVoidFunction)Hook_GetDeviceQueue2;
    if (!std::strcmp(n, "vkCreateSwapchainKHR")) return (PFN_vkVoidFunction)Hook_CreateSwapchainKHR;
    if (!std::strcmp(n, "vkDestroySwapchainKHR")) return (PFN_vkVoidFunction)Hook_DestroySwapchainKHR;
    if (!std::strcmp(n, "vkAcquireNextImageKHR")) return (PFN_vkVoidFunction)Hook_AcquireNextImageKHR;
    if (!std::strcmp(n, "vkQueueSubmit")) return (PFN_vkVoidFunction)Hook_QueueSubmit;
    if (!std::strcmp(n, "vkQueueSubmit2")) return (PFN_vkVoidFunction)Hook_QueueSubmit2;
    if (!std::strcmp(n, "vkQueueWaitIdle")) return (PFN_vkVoidFunction)Hook_QueueWaitIdle;
    if (!std::strcmp(n, "vkQueuePresentKHR")) return (PFN_vkVoidFunction)Hook_QueuePresentKHR;
    return nullptr;
}

static PFN_vkVoidFunction LookupDeviceHook(const char* n) {
    if (!std::strcmp(n, "vkDestroyDevice")) return (PFN_vkVoidFunction)Hook_DestroyDevice;
    if (!std::strcmp(n, "vkGetDeviceQueue")) return (PFN_vkVoidFunction)Hook_GetDeviceQueue;
    if (!std::strcmp(n, "vkGetDeviceQueue2")) return (PFN_vkVoidFunction)Hook_GetDeviceQueue2;
    if (!std::strcmp(n, "vkCreateSwapchainKHR")) return (PFN_vkVoidFunction)Hook_CreateSwapchainKHR;
    if (!std::strcmp(n, "vkDestroySwapchainKHR")) return (PFN_vkVoidFunction)Hook_DestroySwapchainKHR;
    if (!std::strcmp(n, "vkAcquireNextImageKHR")) return (PFN_vkVoidFunction)Hook_AcquireNextImageKHR;
    if (!std::strcmp(n, "vkQueueSubmit")) return (PFN_vkVoidFunction)Hook_QueueSubmit;
    if (!std::strcmp(n, "vkQueueSubmit2")) return (PFN_vkVoidFunction)Hook_QueueSubmit2;
    if (!std::strcmp(n, "vkQueueWaitIdle")) return (PFN_vkVoidFunction)Hook_QueueWaitIdle;
    if (!std::strcmp(n, "vkQueuePresentKHR")) return (PFN_vkVoidFunction)Hook_QueuePresentKHR;
    return nullptr;
}

extern "C" {

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance, const char* pName);
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice device, const char* pName);

VKAPI_ATTR VkResult VKAPI_CALL
vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface* v) {
    if (!v || v->sType != LAYER_NEGOTIATE_INTERFACE_STRUCT) return VK_ERROR_INITIALIZATION_FAILED;
    if (v->loaderLayerInterfaceVersion > 7) v->loaderLayerInterfaceVersion = 7;
    if (v->loaderLayerInterfaceVersion >= 2) {
        v->pfnGetInstanceProcAddr = vkGetInstanceProcAddr;
        v->pfnGetDeviceProcAddr = vkGetDeviceProcAddr;
        v->pfnGetPhysicalDeviceProcAddr = nullptr;
    }
    // Once per process, not once per negotiate.
    //
    // The loader re-enumerates the implicit layer directory many times during a single instance
    // creation -- 628 times for one 32-bit vkCreateInstance here, and the same for every other
    // manifest in the directory -- and loads this library on each pass. That is the loader's
    // business, but announcing it each time turned one line into 627 in the user's log. Every other
    // layer stays quiet because none of them log from here.
    static std::once_flag announced;
    if (LayerEnabled()) std::call_once(announced, [] {
        const char* mixed = getenv("VKLayer_DLSS5");
        const char* upper = getenv("VKLAYER_DLSS5");
        const char* value = mixed ? mixed : upper;
        Log("=== %s loaded (VKLayer_DLSS5=%s) ===", VK_LAYER_NAME, value ? value : "(unset)");
    });
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateInstanceLayerProperties(uint32_t* pCount,
                                                                  VkLayerProperties* pProperties) {
    if (!pCount) return VK_SUCCESS;
    if (!pProperties) { *pCount = 1; return VK_SUCCESS; }
    if (*pCount < 1) { *pCount = 1; return VK_INCOMPLETE; }
    std::memset(pProperties, 0, sizeof(*pProperties));
    std::strncpy(pProperties->layerName, VK_LAYER_NAME, VK_MAX_EXTENSION_NAME_SIZE - 1);
    std::strncpy(pProperties->description, "DLSS 5 Neural Rendering injection layer",
                 VK_MAX_DESCRIPTION_SIZE - 1);
    pProperties->specVersion = VK_MAKE_VERSION(1, 3, 0);
    pProperties->implementationVersion = 1;
    *pCount = 1;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateInstanceExtensionProperties(const char*, uint32_t* pCount,
                                                                      VkExtensionProperties*) {
    if (pCount) *pCount = 0;
    return VK_SUCCESS;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance, const char* pName) {
    if (!pName) return nullptr;
    if (!std::strcmp(pName, "vkGetInstanceProcAddr")) return (PFN_vkVoidFunction)vkGetInstanceProcAddr;
    if (!std::strcmp(pName, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)vkGetDeviceProcAddr;
    if (!std::strcmp(pName, "vkNegotiateLoaderLayerInterfaceVersion"))
        return (PFN_vkVoidFunction)vkNegotiateLoaderLayerInterfaceVersion;
    if (!std::strcmp(pName, "vkEnumerateInstanceLayerProperties"))
        return (PFN_vkVoidFunction)vkEnumerateInstanceLayerProperties;
    if (!std::strcmp(pName, "vkEnumerateInstanceExtensionProperties"))
        return (PFN_vkVoidFunction)vkEnumerateInstanceExtensionProperties;
    if (auto fn = LookupHook(pName)) return fn;
    if (instance) {
        std::lock_guard<std::mutex> lk(g_stateMutex);
        auto it = g_instances.find(instance);
        if (it != g_instances.end() && it->second.next_gipa) return it->second.next_gipa(instance, pName);
    }
    return nullptr;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice device, const char* pName) {
    if (!pName) return nullptr;
    if (!std::strcmp(pName, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)vkGetDeviceProcAddr;
    if (auto fn = LookupDeviceHook(pName)) return fn;
    if (device) {
        std::lock_guard<std::mutex> lk(g_stateMutex);
        auto it = g_devices.find(device);
        if (it != g_devices.end() && it->second->next_dpa) return it->second->next_dpa(device, pName);
    }
    return nullptr;
}

}  // extern "C"
