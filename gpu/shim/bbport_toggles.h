// bbport: optimizations that can be switched off while the game runs (BB_TOGGLE_FILE,
// see runtime_memory.c), to find which one changes rendering without restarting.
#pragma once
#include <atomic>
#include <csetjmp>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#ifdef _WIN32
// bbport (Windows): no signals. The loader's exception handler resumes the faulting thread
// in bb_longjmp (src/compat_win.c: no unwinding through the faulting frames).
typedef unsigned long long sigjmp_buf[32];
extern "C" __attribute__((returns_twice)) int bb_setjmp(sigjmp_buf buffer);
#define sigsetjmp(buffer, save) bb_setjmp(buffer)
extern "C" [[noreturn]] void bb_longjmp(sigjmp_buf buffer, int value);
#endif

extern "C" std::uint64_t runtime_disabled_optimizations;
/// bbport: the second number in BB_TOGGLE_FILE (BbToggle::Disabled2).
extern "C" std::uint64_t runtime_disabled_optimizations2;
/// Recovery point for speculative guest memory reads on this thread (runtime_memory.c).
extern "C" __thread sigjmp_buf* runtime_fault_recover;

namespace BbToggle {
enum : std::uint64_t {
    RegionCache = 1,
    FetchShaderCache = 2,
    PageTrackingEarlyExit = 4,
    PendingPollLimit = 8,
    ThreadedRecording = 16,
    ImageDescCache = 32,
    LockFreeUploadCheck = 64,
    FindImageCache = 128,
    DeferredUploads = 256,
    AccessMemo = 512,
    TextureBindingMemo = 1024,
    CoarseReadTracking = 2048,
    PreparedResources = 4096,
    DrawPreparation = 8192,
    DeferredStreamCopies = 16384,
    HotPages = 32768,
    FaultWindow = 65536,
    ParallelCopies = 131072,
    AsyncFences = 262144,
    PoolSmallCopies = 524288,
    RecordPrefetch = 1ull << 32,
    TextureViewMemo = 1ull << 33,
    TextureBindHelper = 1ull << 34,
    EarlyDrawInputs = 1ull << 35,
    ConstantRing = 1ull << 36,
    DrawPipeline = 1ull << 37,
    PipelinedTasks = 1ull << 38,
    PendingFenceWaits = 1ull << 39,
    PipelinedDispatch = 1ull << 40,
    RecorderFences = 1ull << 41,
    PipelinedMemoryWrites = 1ull << 42,
    MultiCopyShader = 1ull << 43,
    RenderStateMemo = 1ull << 44,
    TextureSetMemo = 1ull << 45,
    PipelinedIndirectDraws = 1ull << 46,
    SceneAttachmentsOnly = 1ull << 47,
    SampleSceneProxies = 1ull << 48,
    OrderedGuestWrites = 1ull << 49,
    SceneHalfRes = 1ull << 50, ///< live scaling also reduces the 960x540 post targets
    UpdateImageFastPath = 1u << 30,
    /// A guest constant range copied into the stream buffer earlier in the same submission is
    /// bound again instead of copied again (BufferCache::ObtainBuffer). On by default.
    StreamCopyReuse = 1ull << 31,
    // TAA A/B in one run: optional techniques, off by default (no measured gain, 2026-10-02).
    TaaTonemapBlend = 1ull << 51,
    TaaClip = 1ull << 52,
    TaaVariance = 1ull << 53,
    TaaFilter = 1ull << 54,
    // On by default (bit set: off): history of a thin feature this jitter phase missed is kept
    // when nothing moves. Static-camera flicker of railings/window bars p99.9 -45% (2026-10-03).
    TaaKeepNearerHistory = 1ull << 55,
    /// PostDraw visits the dirty register blocks a 64-bit word at a time instead of testing all
    /// 1664 bits (RegDirty::Bits::ForEach). On by default.
    FastDirtyBlocks = 1ull << 56,
    SceneMipBias = 1ull << 57, ///< negative LOD bias of G-buffer samplers at reduced scene sizes
    /// Reads of the stream buffer (host-written guest constants, never written by the GPU) skip
    /// the barrier tracker (Rasterizer::ResetBindings, BindBuffers). On by default.
    UntrackedStreamReads = 1ull << 58,
    /// One upscaler frame start per frame (Uncharted draws twice into its display buffer).
    OneFrameStart = 1ull << 59,
    InterleavedWriteRanges = 1ull << 60, ///< written interleaved views: tracked up to the records' end
    TrackerCap = 1ull << 61, ///< dispatches flush barriers once the tracker holds many ranges
    SleepingWaits = 1ull << 62, ///< waits on atomics sleep (WaitOnAddress, bbport_wait.h)
    /// TextureCache::GetSampler answers repeated samplers from a per-thread table within a GC
    /// tick (no hash, no lock): ~5% of the draw recording thread in U1 chapter 2.
    SamplerMemo = 1ull << 63,
    // Bits 20-29 are used as raw debug toggles by the camera/object motion and the upscaler.
};
inline bool Disabled(std::uint64_t bit) {
    return (__atomic_load_n(&runtime_disabled_optimizations, __ATOMIC_RELAXED) & bit) != 0;
}

/// Toggles in the second number of BB_TOGGLE_FILE ("mask mask2"; the first 64 bits are used).
enum : std::uint64_t {
    TextureSetExact = 1, ///< memoized texture sets of exact images survive (un)registrations
    // Issue #764 (U1 "Sanctuary?" with bodies on the ground, 60 Hz; PR #824): on by default
    // (bit set: off).
    /// A compute ring's fences (ReleaseMem, WriteData) wait for the host copies and raycaster
    /// landings of compute rings only, not the graphics ring's (rings do not order each other on a
    /// PS4). 46 -> 51 FPS.
    AscSkipGfxWaits = 2,
    /// The mesh raycaster's compute chain and the body skinning it reads are submitted on another
    /// queue of the graphics family, so its results no longer wait behind the frame being rendered
    /// (Scheduler::BeginChainDispatch; BB_ASYNC_CHAIN=0: no such queue). 52 -> 58 FPS.
    AsyncChain = 4,
    /// A compute ring drains the draw pipe only before the packets that wait on memory the guest
    /// sees (WaitRegMem, MemSemaphore, Rewind); its ReleaseMem and WriteData run in order on the
    /// draw recording thread like the graphics ring's (~33000 drains a second before). 56 -> 60 FPS.
    AscLazyDrain = 8,
};
inline bool Disabled2(std::uint64_t bit) {
    return (__atomic_load_n(&runtime_disabled_optimizations2, __ATOMIC_RELAXED) & bit) != 0;
}
} // namespace BbToggle

namespace BbStats {
/// Guest writes caught by page protection, and pages currently left unprotected as hot.
inline std::atomic<std::uint64_t> tracker_faults{0};
/// Guest writes to pages holding GPU data: the data dropped as dead (BB_DEAD_GPU_FRAMES) or read
/// back first (waits for the GPU).
inline std::atomic<std::uint64_t> dead_gpu_drops{0}, gpu_read_backs{0};
/// ... or recent GPU data kept and merged at the next upload (BufferCache::ShadowGpuData).
inline std::atomic<std::uint64_t> gpu_merges{0};
/// ... or read back on the second queue (GPU work done; BufferCache::DownloadOnSideQueue).
inline std::atomic<std::uint64_t> gpu_side_downloads{0}, gpu_side_download_ns{0};
inline std::atomic<std::int64_t> hot_pages{0};
/// Stall diagnostics (BB_FRAME_STATS): per-frame deltas printed for frames over 40 ms.
inline std::atomic<std::uint64_t> images_registered{0};
inline std::atomic<std::uint64_t> image_upload_bytes{0};
inline std::atomic<std::uint64_t> buffer_upload_bytes{0};
inline std::atomic<int> gpu_thread_clock{-1}; ///< clockid_t of the GPU command thread
inline std::atomic<std::uint64_t> draws{0}, dispatches{0}, submissions{0};
/// Frames the GPU command thread has started (display pass), for per-frame diagnostics.
inline std::atomic<std::uint64_t> gpu_frames{0};
/// Wall time spent in operations suspected of stalls (ns, all threads).
inline std::atomic<std::uint64_t> t_resident{0}, t_protect{0}, t_image_create{0}, t_refresh{0},
    t_staging{0}, t_host_wait{0}, t_copy{0}, copy_bytes{0}, t_read_faults{0}, read_faults{0},
    t_write_faults{0}, t_copy_cpu{0}, copy_sys_us{0}, copy_minflt{0};
/// Diagnostics are collected only with BB_FRAME_STATS=1.
inline const bool enabled = [] {
    const char* env = std::getenv("BB_FRAME_STATS");
    return env && env[0] == '1';
}();
struct Timer {
    std::atomic<std::uint64_t>& total;
    std::chrono::steady_clock::time_point start =
        enabled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    ~Timer() {
        if (!enabled) {
            return;
        }
        total.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now() - start)
                            .count(),
                        std::memory_order_relaxed);
    }
};
/// Wall time the GPU command thread waited for guest submissions (ns).
inline std::atomic<std::uint64_t> gpu_idle_ns{0};
/// Draws recorded into the reduced scene targets, and draws after the scene started.
inline std::atomic<std::uint64_t> reduced_draws{0}, scene_draws{0};
/// Wall time spent blocked in the scheduler (ns): waiting for the recording thread to drain,
/// for host copies before a submission or fence, and for GPU ticks.
inline std::atomic<std::uint64_t> sync_recording_ns{0}, host_copies_wait_ns{0}, tick_wait_ns{0},
    copy_threads_wait_ns{0}, host_copy_waits{0};
struct WaitTimer {
    std::atomic<std::uint64_t>& total;
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    ~WaitTimer() {
        total.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now() - start).count(),
                        std::memory_order_relaxed);
    }
};
/// GPU thread rusage, refreshed after each graphics submission.
inline std::atomic<std::uint64_t> gpu_sys_us{0}, gpu_user_us{0}, gpu_invol_switches{0},
    gpu_vol_switches{0}, gpu_minor_faults{0};
/// Protection faults (signals) taken by the GPU thread itself.
inline std::atomic<std::uint64_t> gpu_signal_faults{0};
/// Protection changes: calls and pages, those removing write access (TLB shootdowns) apart.
inline std::atomic<std::uint64_t> protect_calls{0}, protect_pages{0}, protect_revoke_calls{0},
    protect_revoke_pages{0};
} // namespace BbStats
