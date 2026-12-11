// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <chrono>
#include <array>
#include <map>
#include <unordered_map>
#include <mutex>
#include <algorithm>
#include <bit>
#include <cstdlib>
#include <cstring>
#include <magic_enum/magic_enum.hpp>
#include "bbport_copy.h"
#include "bbport_toggles.h"
#include "common/thread.h"
#include "video_core/landing_gate.h"
#include "common/alignment.h"
#include "core/memory.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/buffer_cache/memory_tracker.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_vram.h"
#include "video_core/texture_cache/texture_cache.h"

#include <vk_mem_alloc.h>
#include <cstdio>
#ifdef _WIN32
#include <windows.h>
#endif

namespace Vulkan {
extern void (*g_gpu_crash_context)();
}

namespace VideoCore {

namespace {
// bbport (Mevlock e605080a): every shader reads the BDA page table, but the table is bound outside the barrier
// tracker, so its copies and fills had no barrier against those reads. A reader could see an 8-byte entry half
// written: the low half of an arena address with a high half of 0 (or the reverse on a release), a pointer below
// 4 GiB and a device lost. Each table write now waits for all earlier work and finishes before any later read.
void BdaTableBarrier(Vulkan::Scheduler& scheduler, bool before_write) {
    scheduler.EndRendering();
    scheduler.Record([before_write](vk::CommandBuffer cmdbuf) {
        const vk::MemoryBarrier2 barrier =
            before_write
                ? vk::MemoryBarrier2{
                      .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                      .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                      .dstStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
                      .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                  }
                : vk::MemoryBarrier2{
                      .srcStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
                      .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                      .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                      .dstAccessMask = vk::AccessFlagBits2::eMemoryRead,
                  };
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &barrier});
    });
}
} // namespace

namespace {
// bbport: deferred raycaster copies (landing_gate.h). The instance is cleared and the stopping
// flag set first thing in ~BufferCache: every wait on the landing thread is released then.
std::atomic<BufferCache*> land_instance{nullptr};
std::atomic<bool> land_stopping{false};
} // namespace

static constexpr size_t GDS_BUFFER_SIZE = 64_KB;
static constexpr size_t STREAM_BUFFER_SIZE = 128_MB;

static constexpr auto ARENA_USAGE =
    vk::BufferUsageFlagBits::eTransferSrc | vk::BufferUsageFlagBits::eTransferDst |
    vk::BufferUsageFlagBits::eUniformBuffer | vk::BufferUsageFlagBits::eStorageBuffer |
    vk::BufferUsageFlagBits::eIndexBuffer | vk::BufferUsageFlagBits::eVertexBuffer |
    vk::BufferUsageFlagBits::eIndirectBuffer | vk::BufferUsageFlagBits::eShaderDeviceAddress;

std::optional<u32> FindMemoryType(const vk::PhysicalDeviceMemoryProperties& properties,
                                  vk::MemoryPropertyFlags wanted, u32 memory_type_bits) {
    for (u32 i = 0; i < properties.memoryTypeCount; ++i) {
        if (((memory_type_bits >> i) & 1) == 0) {
            continue;
        }
        const auto flags = properties.memoryTypes[i].propertyFlags;
        if ((flags & wanted) == wanted) {
            return i;
        }
    }
    return std::nullopt;
}

struct BufferCache::SideQueue {
    static constexpr u64 StagingSize = 4_MB;

    SideQueue(const Vulkan::Instance& instance, vk::Queue queue_)
        : device{instance.GetDevice()}, queue{queue_},
          staging{instance, 0, StagingSize, MemoryType::HostCached, "Side queue download"} {
        pool = Vulkan::Check(device.createCommandPoolUnique({
            .flags = vk::CommandPoolCreateFlagBits::eTransient,
            .queueFamilyIndex = instance.GetSideQueueFamilyIndex(),
        }));
        cmdbuf = Vulkan::Check(device.allocateCommandBuffers({
                                   .commandPool = *pool,
                                   .level = vk::CommandBufferLevel::ePrimary,
                                   .commandBufferCount = 1,
                               }))
                     .front();
        fence = Vulkan::Check(device.createFenceUnique({}));
    }

    vk::Device device;
    vk::Queue queue;
    Buffer staging;
    vk::UniqueCommandPool pool;
    vk::CommandBuffer cmdbuf;
    vk::UniqueFence fence;
    std::mutex mutex;
};

BufferCache::BufferCache(const Vulkan::Instance& instance_, Vulkan::Scheduler& scheduler_,
                         Vulkan::Runtime& runtime_, AmdGpu::Liverpool* liverpool_,
                         TextureCache& texture_cache_, PageManager& tracker)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_},
      staging_pool{runtime_.GetStagingPool()}, liverpool{liverpool_},
      memory{Core::Memory::Instance()}, texture_cache{texture_cache_},
      memory_tracker{std::make_unique<MemoryTracker>(tracker)},
      stream_buffer{instance, scheduler, MemoryType::Stream, STREAM_BUFFER_SIZE},
      gds_buffer{instance, 0, GDS_BUFFER_SIZE, MemoryType::Stream, "GDS Buffer"},
      memory_semaphore{instance} {
    while (arena_page_bits > MIN_ARENA_PAGE_BITS &&
           (u64{2} << arena_page_bits) > instance.GetMaxBufferSize()) {
        --arena_page_bits;
    }
    arena_page_size = u64{1} << arena_page_bits;
    num_arena_pages = u64{1} << (ADDRESS_SPACE_BITS - arena_page_bits);
    if (arena_page_bits != MAX_ARENA_PAGE_BITS) {
        LOG_INFO(Render_Vulkan, "Buffer arenas of {} MiB (driver buffer limit {} MiB)",
                 arena_page_size >> 20, instance.GetMaxBufferSize() >> 20);
    }
    const std::array families = {instance.GetGraphicsQueueFamilyIndex(),
                                 instance.GetSideQueueFamilyIndex()};
    const bool shared = families[0] != families[1];
    const vk::BufferCreateInfo probe_ci = {
        .flags =
            vk::BufferCreateFlagBits::eSparseBinding | vk::BufferCreateFlagBits::eSparseResidency,
        .size = arena_page_size,
        .usage = ARENA_USAGE,
        .sharingMode = shared ? vk::SharingMode::eConcurrent : vk::SharingMode::eExclusive,
        .queueFamilyIndexCount = shared ? 2u : 0u,
        .pQueueFamilyIndices = shared ? families.data() : nullptr,
    };
    const vk::DeviceBufferMemoryRequirements req_info = {
        .pCreateInfo = &probe_ci,
    };
    const auto device = instance.GetDevice();
    const auto reqs = device.getBufferMemoryRequirements(req_info).memoryRequirements;
    block_size = Common::AlignUp(std::max<u64>(reqs.alignment, MIN_BLOCK_SIZE), reqs.alignment);
    ASSERT_MSG(std::popcount(block_size) == 1, "Sparse block size {} is not a power of 2",
               block_size);
    block_shift = std::bit_width(block_size) - 1;
    blocks_per_arena_page = arena_page_size / block_size;
    blocks_per_arena_page_shift = arena_page_bits - block_shift;
    arena_memory_type_index =
        FindMemoryType(instance.GetMemoryProperties(), vk::MemoryPropertyFlagBits::eDeviceLocal,
                       reqs.memoryTypeBits)
            .value();
    {
        // bbport: system memory for arena blocks when the card is full (EnsureResident).
        const auto& mem_props = instance.GetMemoryProperties();
        const auto wanted = vk::MemoryPropertyFlagBits::eHostVisible |
                            vk::MemoryPropertyFlagBits::eHostCoherent;
        for (u32 i = 0; i < mem_props.memoryTypeCount; ++i) {
            const auto flags = mem_props.memoryTypes[i].propertyFlags;
            if (((reqs.memoryTypeBits >> i) & 1) && (flags & wanted) == wanted &&
                !(flags & vk::MemoryPropertyFlagBits::eDeviceLocal)) {
                arena_host_memory_type_index = i;
                break;
            }
        }
    }

    const u64 bda_pagetable_size =
        (blocks_per_arena_page * num_arena_pages) * sizeof(vk::DeviceAddress);
    fault_manager = std::make_unique<FaultManager>(instance, scheduler, *this, block_shift,
                                                   blocks_per_arena_page * num_arena_pages);
    bda_pagetable_buffer = std::make_unique<Buffer>(
        instance, 0, bda_pagetable_size, MemoryType::DeviceLocal, "BDA Page Table Buffer");
    runtime.FillBuffer(bda_pagetable_buffer.get(), 0u, bda_pagetable_size, 0u);
    BdaTableBarrier(scheduler, false);
    static BufferCache* crash_report_cache;
    crash_report_cache = this;
    Vulkan::g_gpu_crash_context = [] { crash_report_cache->DumpArenas(); };

    // A GPU write marked now is in the command buffer being recorded or, if that is submitted
    // before the command lands, in the next one.
    static Vulkan::Scheduler* write_scheduler;
    write_scheduler = &scheduler;
    g_gpu_write_done_tick = [] { return write_scheduler->CurrentTick() + 1; };
    land_stopping.store(false, std::memory_order_release);
    land_instance.store(this, std::memory_order_release);
    const char* side_env = std::getenv("BB_SIDE_DOWNLOAD");
    if (instance.GetSideQueue() && !(side_env && side_env[0] == '0')) {
        side_queue = std::make_unique<SideQueue>(instance, instance.GetSideQueue());
    }
}

bool BufferCache::DownloadOnSideQueue(VAddr page, u64 length) {
    if (!side_queue) {
        return false;
    }
    const auto start_time = std::chrono::steady_clock::now();
    // The pages around the fault whose GPU data is complete come along: the guest fills its
    // rings page after page, and each would fault and wait for a round trip of its own.
    constexpr u64 Window = 64_KB;
    const u64 first_block = page >> block_shift;
    const u64 last_block = (page + length - 1) >> block_shift;
    const Buffer* arena = GetArena(first_block, last_block);
    const VAddr window_start = std::max(Common::AlignDown(page, Window), arena->cpu_addr);
    const VAddr window_end = std::min(
        std::max(Common::AlignDown(page, Window) + Window, page + length),
        arena->cpu_addr + arena->size_bytes);
    boost::container::small_vector<VAddr, 16> pages;
    u64 write_tick = 0;
    // bbport: without merging (BB_GPU_MERGE=0) a faulting page whose GPU work is submitted but
    // not done is waited for here, by its own tick, instead of the full read back waiting for
    // everything queued (the current frame too). BB_SIDE_WAIT=0: off.
    static const bool wait_writes = [] {
        const char* env = std::getenv("BB_GPU_MERGE");
        const char* side = std::getenv("BB_SIDE_WAIT");
        return env && env[0] == '0' && !(side && side[0] == '0');
    }();
    if (wait_writes) {
        u64 fault_tick = 0;
        {
            std::scoped_lock lk{shadow_mutex};
            for (VAddr at = page; at < page + length; at += TRACKER_BYTES_PER_PAGE) {
                if (memory_tracker->IsRegionGpuModified(at, TRACKER_BYTES_PER_PAGE)) {
                    fault_tick = std::max(fault_tick, memory_tracker->LatestGpuWriteTick(
                                                          at, TRACKER_BYTES_PER_PAGE));
                }
            }
        }
        // Only work already submitted: a tick still being recorded would need a flush from
        // here, which deadlocks with the recording thread (loading screen hang); the full read
        // back below handles those.
        if (fault_tick && !scheduler.IsFree(fault_tick) && fault_tick < scheduler.CurrentTick()) {
            scheduler.Wait(fault_tick);
        }
    }
    {
        std::scoped_lock lk{shadow_mutex};
        for (VAddr at = window_start; at < window_end; at += TRACKER_BYTES_PER_PAGE) {
            const bool faulting = at >= page && at < page + length;
            if (!memory_tracker->IsRegionGpuModified(at, TRACKER_BYTES_PER_PAGE)) {
                continue;
            }
            const u64 tick = memory_tracker->LatestGpuWriteTick(at, TRACKER_BYTES_PER_PAGE);
            // A page merged before keeps its guest bytes apart (DownloadMemory handles those);
            // a page the guest is writing is not ours to fill.
            const bool usable = !shadows.contains(at) && scheduler.IsFree(tick) &&
                                (faulting || !memory_tracker->IsRegionCpuModified(
                                                 at, TRACKER_BYTES_PER_PAGE));
            if (!usable) {
                if (faulting) {
                    return false;
                }
                continue;
            }
            pages.push_back(at);
            write_tick = std::max(write_tick, tick);
        }
    }
    boost::container::small_vector<vk::BufferCopy, 16> copies;
    u64 total = 0;
    for (const VAddr at : pages) {
        gpu_modified_ranges.ForEachInRange(at, TRACKER_BYTES_PER_PAGE, [&](VAddr start, VAddr end) {
            if (!copies.empty() &&
                copies.back().srcOffset + copies.back().size == start - arena->cpu_addr &&
                copies.back().dstOffset + copies.back().size == total) {
                copies.back().size += end - start;
                total += end - start;
                return;
            }
            total = Common::AlignUp(total, 64);
            copies.push_back(vk::BufferCopy{
                .srcOffset = start - arena->cpu_addr,
                .dstOffset = total,
                .size = end - start,
            });
            total += end - start;
        });
    }
    auto& side = *side_queue;
    if (total > SideQueue::StagingSize) {
        return false;
    }
    if (total != 0) {
        std::scoped_lock lk{side.mutex};
        Vulkan::Check(side.device.resetCommandPool(*side.pool));
        Vulkan::Check(side.cmdbuf.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit}));
        side.cmdbuf.copyBuffer(arena->Handle(), side.staging.Handle(), copies);
        const vk::MemoryBarrier2 to_host = {
            .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eHost,
            .dstAccessMask = vk::AccessFlagBits2::eHostRead,
        };
        side.cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &to_host});
        Vulkan::Check(side.cmdbuf.end());
        // The writing work signalled the timeline already; waiting on it orders its writes
        // before the copy.
        const vk::Semaphore timeline = scheduler.GetWorkSemaphore()->Handle();
        const vk::PipelineStageFlags wait_stage = vk::PipelineStageFlagBits::eTransfer;
        const vk::TimelineSemaphoreSubmitInfo timeline_info = {
            .waitSemaphoreValueCount = 1,
            .pWaitSemaphoreValues = &write_tick,
        };
        const vk::SubmitInfo submit = {
            .pNext = &timeline_info,
            .waitSemaphoreCount = 1,
            .pWaitSemaphores = &timeline,
            .pWaitDstStageMask = &wait_stage,
            .commandBufferCount = 1,
            .pCommandBuffers = &side.cmdbuf,
        };
        Vulkan::Check(side.queue.submit(submit, *side.fence));
        Vulkan::Check(side.device.waitForFences(*side.fence, true, UINT64_MAX));
        Vulkan::Check(side.device.resetFences(*side.fence));
        side.staging.Invalidate(0, total);
        for (const auto& copy : copies) {
            memory->TryWriteBacking(std::bit_cast<u8*>(arena->cpu_addr + copy.srcOffset),
                                    side.staging.mapped_data.data() + copy.dstOffset, copy.size);
            // The game could not write these pages since (protected, not merged): no landing
            // queued over them may take the GPU's bytes for the game's (readback guard).
            NoteGpuBytesWritten(arena->cpu_addr + copy.srcOffset,
                                side.staging.mapped_data.data() + copy.dstOffset, copy.size);
        }
    }
    for (const VAddr at : pages) {
        gpu_modified_ranges.Subtract(at, TRACKER_BYTES_PER_PAGE);
        memory_tracker->UnmarkRegionAsGpuModified(at, TRACKER_BYTES_PER_PAGE);
    }
    BbStats::gpu_side_download_ns.fetch_add(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() -
                                                             start_time)
            .count(),
        std::memory_order_relaxed);
    return true;
}

// bbport: deferred raycaster copies (see landing_gate.h). The guest part of the copy is made at
// the dispatch; the GPU-written bytes of the source land in the destination on a worker thread
// once the GPU work that wrote them has completed, in registration order.
namespace {
/// bbport (BB_FRAME_STATS): where the landings' time goes, printed by the landing thread.
struct LandingStats {
    u64 landings = 0, gated = 0, flushes = 0;
    u64 to_tick_ns = 0;  ///< registered -> the GPU reached the tick
    u64 side_ns = 0;     ///< side queue copy, submit to fence
    u64 total_ns = 0;    ///< registered -> landed
    u64 max_total_ns = 0;
    std::chrono::steady_clock::time_point window = std::chrono::steady_clock::now();
};
LandingStats landing_stats;
std::mutex landing_stats_mutex;
bool LandingStatsOn() {
    static const bool on = std::getenv("BB_FRAME_STATS") != nullptr;
    return on;
}
u64 NsSince(std::chrono::steady_clock::time_point from) {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now() - from)
                                .count());
}
} // namespace

struct BufferCache::Landing {
    u64 seq{};
    u64 tick{};
    std::chrono::steady_clock::time_point registered = std::chrono::steady_clock::now();
    vk::Buffer buffer;
    boost::container::small_vector<vk::BufferCopy, 4> copies; ///< dstOffset: in the side staging
    boost::container::small_vector<VAddr, 4> targets;         ///< guest address of each copy
    /// Readback guard: the guest bytes of the targets when registered, laid out as the staging
    /// (empty: unguarded). Kept up to date with GPU data that reached them meanwhile.
    std::vector<u8> before;
};

namespace {
// bbport readback guard (from BilalReloaded's Uncharted port, GPL v2, his GOW3_READBACK_GUARD;
// his #30, #24, #27): GPU results land in guest memory late, after the guest was told the GPU
// had finished (the small results ReadBackSmallWrittenBuffers defers without gating the labels,
// on by default in Uncharted 3). When the game reused that memory in between (an area unloading,
// a cutscene starting), the late copy overwrote its new data: in his port, crashes in the game's
// allocator and function pointers turned to 0. Late GPU data now never overwrites a 64-byte line
// (the merge's block, ForEachShadowRun) the game changed since the copy was registered and not
// to the GPU's value. Downloads that happen meanwhile (DownloadOnSideQueue, DownloadMemory) are
// not the game's writes: they update the snapshots (NoteGpuBytesWritten), as a landing does for
// the landings behind it. The synchronous paths need no guard: the merge already keeps the
// blocks the game changed. Logged as "Readback guard: kept ..."; BB_READBACK_GUARD=0: off (the
// GPU's bytes win, as before).
constexpr u64 GuardLine = 64;
bool ReadbackGuardEnabled() {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_READBACK_GUARD");
        const bool on = !(env && env[0] == '0');
        if (!on) {
            std::printf("Readback guard: off (BB_READBACK_GUARD=0)\n");
            std::fflush(stdout);
        }
        return on;
    }();
    return enabled;
}
std::atomic<u32> guard_lines{0}, guard_logged{0};
std::atomic<u64> guard_bytes{0}, guard_landings{0};
/// The first 16 kept lines, then the 32nd, 64th, ...
bool GuardLogNow() {
    const u32 seen = guard_logged.fetch_add(1, std::memory_order_relaxed);
    return seen < 16 || (seen & (seen + 1)) == 0;
}
} // namespace

bool BufferCache::DeferGuestCopy(VAddr src, VAddr dst, u64 size, bool guest_part, bool gated) {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_SCALAR_COPY64_DEFER");
        return env && env[0] == '1'; // run.py: on for Uncharted 2
    }();
    // The raycaster copies (guest_part) are opt-in; the small GPU results the guest reads in place
    // (ReadBackSmallWrittenBuffers, guest_part false) always land on the landing thread:
    // waiting for them stopped the GPU thread (U3 Cartagena square 60 -> 36 FPS).
    if ((guest_part && !enabled) || !side_queue || land_stopping.load(std::memory_order_acquire) || size == 0 ||
        size > SideQueue::StagingSize / 2 || !memory->IsValidGpuMapping(src, size) ||
        !memory->IsValidGpuMapping(dst, size)) {
        return false;
    }
    const u64 first_block = src >> block_shift;
    const u64 last_block = (src + size - 1) >> block_shift;
    const Buffer* arena = GetArena(first_block, last_block);
    if (!arena || src < arena->cpu_addr || src + size > arena->cpu_addr + arena->size_bytes) {
        return false;
    }
    auto landing = std::make_shared<Landing>();
    landing->buffer = arena->Handle();
    u64 total = 0;
    gpu_modified_ranges.ForEachInRange(src, size, [&](VAddr start, VAddr end) {
        total = Common::AlignUp(total, 64);
        landing->copies.push_back(vk::BufferCopy{
            .srcOffset = start - arena->cpu_addr,
            .dstOffset = total,
            .size = end - start,
        });
        landing->targets.push_back(dst + (start - src));
        total += end - start;
    });
    if (landing->copies.empty() || total > SideQueue::StagingSize) {
        return false;
    }
    // The tick of the work that wrote the source. Everything is recorded by now (the dispatch
    // follows a drain of the draw pipe), so a write marked for the next tick is in the open
    // command buffer; that one is submitted here, so the tick completes without anybody waiting
    // for something else to submit it.
    u64 tick = memory_tracker->LatestGpuWriteTick(src, size);
    // Write ticks are the writing command buffer's + 1. A chain on its own queue
    // (Scheduler::BeginChainDispatch) is waited for by its own tick, on its semaphore.
    if (tick > 1 && scheduler.IsChainTick(tick - 1)) {
        --tick;
    }
    if (tick != 0) {
        tick = std::min(tick, scheduler.CurrentTick());
        if (tick >= scheduler.CurrentTick()) {
            scheduler.Flush();
            if (LandingStatsOn()) {
                std::scoped_lock lk{landing_stats_mutex};
                ++landing_stats.flushes;
            }
        }
    }
    if (tick == 0) {
        return false; // page flags and written ranges disagree: nothing says when it lands
    }
    landing->tick = tick;
    // The guest part of the copy now; the GPU-written bytes follow when they have landed.
    if (guest_part) {
        memory->TryWriteBacking(reinterpret_cast<void*>(dst), reinterpret_cast<const void*>(src), size);
    }
    {
        std::scoped_lock lk{landing_mutex};
        if (landing_stop) {
            return false;
        }
        // Readback guard: the guest bytes now (after the guest part), taken under the lock that
        // orders them with the landings and downloads updating queued snapshots.
        if (ReadbackGuardEnabled()) {
            landing->before.resize(total);
            bool read = true;
            for (size_t i = 0; i < landing->copies.size() && read; ++i) {
                read = memory->TryReadBacking(landing->targets[i],
                                              landing->before.data() + landing->copies[i].dstOffset,
                                              landing->copies[i].size);
            }
            if (read) {
                guarded_landings.fetch_add(1, std::memory_order_release);
            } else {
                landing->before.clear(); // lands unguarded, as before
            }
        }
        if (gated) {
            landing->seq = ++landing_registered_seq;
            landing_registered.store(landing->seq, std::memory_order_release);
        } else {
            landing->seq = landing_registered_seq; // no label waits for it
        }
        landing_queue.push_back(std::move(landing));
        if (!landing_thread.joinable()) {
            landing_thread = std::thread([this] { LandingWorker(); });
        }
    }
    landing_cv.notify_one();
    return true;
}

/// Waits for the GPU to reach `tick`, in slices, so that the shutdown can cancel it. False when
/// cancelled or when the wait failed for a reason other than a lost device (which ends the game,
/// like the other GPU waits do).
bool BufferCache::WaitLandingTick(u64 tick) {
    auto& semaphore = *scheduler.GetWorkSemaphore();
    if (semaphore.IsFree(tick)) {
        return true;
    }
    semaphore.Refresh();
    if (semaphore.IsFree(tick)) {
        return true;
    }
    const vk::Device device = instance.GetDevice();
    // A chain on its own queue (Scheduler::BeginChainDispatch) is done before the work timeline
    // learns of it, behind the frame.
    const vk::Semaphore handle =
        scheduler.IsChainTick(tick) ? scheduler.ChainSemaphore() : semaphore.Handle();
    const vk::SemaphoreWaitInfo wait_info = {
        .semaphoreCount = 1,
        .pSemaphores = &handle,
        .pValues = &tick,
    };
    const auto begin = std::chrono::steady_clock::now();
    bool reported = false;
    while (!land_stopping.load(std::memory_order_acquire)) {
        const vk::Result result = device.waitSemaphores(&wait_info, 20'000'000ull);
        if (result == vk::Result::eSuccess) {
            semaphore.Refresh();
            return true;
        }
        if (result == vk::Result::eErrorDeviceLost) {
            Vulkan::DeviceLost(device);
        }
        if (result != vk::Result::eTimeout) {
            std::printf("Landing: waiting for tick %llu failed (%s); the copy lands without data\n",
                        static_cast<unsigned long long>(tick), vk::to_string(result).c_str());
            return false;
        }
        if (!reported && std::chrono::steady_clock::now() - begin > std::chrono::seconds(5)) {
            reported = true;
            std::printf("GPU stall: the landing thread waits 5 s for tick %llu\n",
                        static_cast<unsigned long long>(tick));
        }
    }
    return false;
}

bool BufferCache::ExecuteLanding(Landing& landing) {
    auto& side = *side_queue;
    if (!WaitLandingTick(landing.tick)) {
        return false;
    }
    const u64 to_tick_ns = NsSince(landing.registered);
    const auto side_begin = std::chrono::steady_clock::now();
    u64 total = 0;
    for (const auto& copy : landing.copies) {
        total = std::max(total, copy.dstOffset + copy.size);
    }
    {
        std::scoped_lock lk{side.mutex};
        Vulkan::Check(side.device.resetCommandPool(*side.pool));
        Vulkan::Check(side.cmdbuf.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit}));
        side.cmdbuf.copyBuffer(landing.buffer, side.staging.Handle(), landing.copies);
        const vk::MemoryBarrier2 to_host = {
            .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eHost,
            .dstAccessMask = vk::AccessFlagBits2::eHostRead,
        };
        side.cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &to_host});
        Vulkan::Check(side.cmdbuf.end());
        const vk::Semaphore timeline = scheduler.IsChainTick(landing.tick)
                                           ? scheduler.ChainSemaphore()
                                           : scheduler.GetWorkSemaphore()->Handle();
        const vk::PipelineStageFlags wait_stage = vk::PipelineStageFlagBits::eTransfer;
        const u64 wait_value = landing.tick;
        const vk::TimelineSemaphoreSubmitInfo timeline_info = {
            .waitSemaphoreValueCount = 1,
            .pWaitSemaphoreValues = &wait_value,
        };
        const vk::SubmitInfo submit = {
            .pNext = &timeline_info,
            .waitSemaphoreCount = 1,
            .pWaitSemaphores = &timeline,
            .pWaitDstStageMask = &wait_stage,
            .commandBufferCount = 1,
            .pCommandBuffers = &side.cmdbuf,
        };
        Vulkan::Check(side.queue.submit(submit, *side.fence));
        // The tick has been reached, so the copy is short. In slices anyway: at shutdown it gets
        // half a second more.
        u32 slices_after_stop = 0;
        for (;;) {
            const vk::Result result = side.device.waitForFences(*side.fence, true, 20'000'000ull);
            if (result == vk::Result::eSuccess) {
                break;
            }
            if (result == vk::Result::eErrorDeviceLost) {
                Vulkan::DeviceLost(side.device);
            }
            if (result != vk::Result::eTimeout) {
                Vulkan::Check(result);
            }
            if (land_stopping.load(std::memory_order_acquire) && ++slices_after_stop > 25) {
                return false;
            }
        }
        Vulkan::Check(side.device.resetFences(*side.fence));
        if (LandingStatsOn()) {
            const u64 side_ns = NsSince(side_begin);
            const u64 total_ns = NsSince(landing.registered);
            std::scoped_lock stats_lk{landing_stats_mutex};
            auto& s = landing_stats;
            ++s.landings;
            s.gated += landing.seq != 0;
            s.to_tick_ns += to_tick_ns;
            s.side_ns += side_ns;
            s.total_ns += total_ns;
            s.max_total_ns = std::max(s.max_total_ns, total_ns);
            const double seconds =
                std::chrono::duration<double>(std::chrono::steady_clock::now() - s.window).count();
            if (seconds >= 5.0 && s.landings) {
                std::printf("Landing: %.0f/s (%.0f/s forced a submission), registered -> GPU done "
                            "%.0f us, side copy %.0f us, total %.0f us avg / %.0f us max; "
                            "side copies %.1f%% of the time\n",
                            s.landings / seconds, s.flushes / seconds,
                            s.to_tick_ns / 1e3 / s.landings, s.side_ns / 1e3 / s.landings,
                            s.total_ns / 1e3 / s.landings, s.max_total_ns / 1e3,
                            100.0 * s.side_ns / (seconds * 1e9));
                s = LandingStats{};
            }
        }
        side.staging.Invalidate(0, total);
        if (!landing.before.empty()) {
            LandGuarded(landing, side.staging.mapped_data.data());
        } else {
            for (size_t i = 0; i < landing.copies.size(); ++i) {
                memory->TryWriteBacking(reinterpret_cast<void*>(landing.targets[i]),
                                        side.staging.mapped_data.data() + landing.copies[i].dstOffset,
                                        landing.copies[i].size);
            }
        }
    }
    return true;
}

// Called with the side queue's lock held (the staged bytes); takes landing_mutex, so that the
// snapshots it compares with and updates do not change meanwhile.
void BufferCache::LandGuarded(Landing& landing, const u8* staged) {
    static thread_local std::vector<u8> pre;
    std::scoped_lock lk{landing_mutex};
    for (size_t i = 0; i < landing.copies.size(); ++i) {
        const auto& copy = landing.copies[i];
        const VAddr target = landing.targets[i];
        const VAddr target_end = target + copy.size;
        const u8* gpu = staged + copy.dstOffset;
        const u8* before = landing.before.data() + copy.dstOffset;
        pre.resize(copy.size);
        if (!memory->TryReadBacking(target, pre.data(), copy.size)) {
            memory->TryWriteBacking(reinterpret_cast<void*>(target), gpu, copy.size);
            continue;
        }
        // [a, b) of the target takes the GPU's bytes. Shadowed pages (ShadowGpuData) and the
        // landings queued behind this one learn that these bytes are GPU data, not the game's:
        // the merge would upload them as the game's and a later landing would keep them.
        const auto land = [&](VAddr a, VAddr b) {
            const u8* data = gpu + (a - target);
            const u8* old = pre.data() + (a - target);
            memory->TryWriteBacking(reinterpret_cast<void*>(a), data, b - a);
            if (shadow_pages.load(std::memory_order_relaxed)) {
                std::scoped_lock shadow_lk{shadow_mutex};
                for (VAddr page = Common::AlignDown(a, TRACKER_BYTES_PER_PAGE); page < b;
                     page += TRACKER_BYTES_PER_PAGE) {
                    const auto it = shadows.find(page);
                    if (it == shadows.end()) {
                        continue;
                    }
                    for (auto& shadow : it->second) {
                        const VAddr lo = std::max(a, shadow.start);
                        const VAddr hi = std::min<VAddr>(b, shadow.start + shadow.bytes.size());
                        if (lo < hi) {
                            std::memcpy(shadow.bytes.data() + (lo - shadow.start),
                                        data + (lo - a), hi - lo);
                        }
                    }
                }
            }
            for (const auto& later : landing_queue) {
                if (later->before.empty()) {
                    continue;
                }
                for (size_t j = 0; j < later->copies.size(); ++j) {
                    const VAddr lo = std::max(a, later->targets[j]);
                    const VAddr hi = std::min(b, later->targets[j] + later->copies[j].size);
                    if (lo >= hi) {
                        continue;
                    }
                    // Bytes the later landing saw as they were before this one take its values;
                    // bytes the game changed in between stay as the later landing saw them.
                    u8* snapshot = later->before.data() + later->copies[j].dstOffset +
                                   (lo - later->targets[j]);
                    for (VAddr x = lo; x < hi;) {
                        const VAddr x_end = std::min(Common::AlignDown(x, GuardLine) + GuardLine, hi);
                        const u8* was = old + (x - a);
                        const u8* now = data + (x - a);
                        u8* seen = snapshot + (x - lo);
                        if (std::memcmp(seen, was, x_end - x) == 0) {
                            std::memcpy(seen, now, x_end - x);
                        } else {
                            for (u64 y = 0; y < x_end - x; ++y) {
                                if (seen[y] == was[y]) {
                                    seen[y] = now[y];
                                }
                            }
                        }
                        x = x_end;
                    }
                }
            }
        };
        VAddr cursor = target;
        for (VAddr line = target; line < target_end;) {
            const VAddr line_end = std::min(Common::AlignDown(line, GuardLine) + GuardLine, target_end);
            const u64 k = line - target;
            const u64 m = line_end - line;
            // Changed since the copy was registered, and not to the GPU's value: the game wrote it
            // after the GPU (it had seen the GPU's work as done), so the game's value is newer.
            if (std::memcmp(pre.data() + k, before + k, m) != 0 &&
                std::memcmp(pre.data() + k, gpu + k, m) != 0) {
                if (line > cursor) {
                    land(cursor, line);
                }
                cursor = line_end;
                const u32 lines = guard_lines.fetch_add(1, std::memory_order_relaxed) + 1;
                guard_bytes.fetch_add(m, std::memory_order_relaxed);
                if (GuardLogNow()) {
                    std::printf("Readback guard: kept %llu bytes at %#llx that the game wrote after the "
                                "GPU (landing of %#llx+%llu, tick %llu; %u lines, %llu bytes so far)\n",
                                static_cast<unsigned long long>(m),
                                static_cast<unsigned long long>(line),
                                static_cast<unsigned long long>(target),
                                static_cast<unsigned long long>(copy.size),
                                static_cast<unsigned long long>(landing.tick), lines,
                                static_cast<unsigned long long>(guard_bytes.load()));
                    std::fflush(stdout);
                }
            }
            line = line_end;
        }
        if (target_end > cursor) {
            land(cursor, target_end);
        }
    }
    // BB_FRAME_STATS=1: how many landings the guard checked, once a minute.
    static const bool stats = [] {
        const char* env = std::getenv("BB_FRAME_STATS");
        return env && env[0] == '1';
    }();
    const u64 landings = guard_landings.fetch_add(1, std::memory_order_relaxed) + 1;
    static auto last_report = std::chrono::steady_clock::now();
    if (stats && std::chrono::steady_clock::now() - last_report >= std::chrono::seconds(60)) {
        last_report = std::chrono::steady_clock::now();
        std::printf("Readback guard: %llu landings checked, %u lines kept (%llu bytes) so far\n",
                    static_cast<unsigned long long>(landings), guard_lines.load(),
                    static_cast<unsigned long long>(guard_bytes.load()));
    }
}

void BufferCache::NoteGpuBytesWritten(VAddr address, const u8* data, u64 size) {
    if (guarded_landings.load(std::memory_order_acquire) == 0) {
        return;
    }
    const VAddr end = address + size;
    std::scoped_lock lk{landing_mutex};
    const auto update = [&](Landing& landing) {
        if (landing.before.empty()) {
            return;
        }
        for (size_t i = 0; i < landing.copies.size(); ++i) {
            const VAddr lo = std::max(address, landing.targets[i]);
            const VAddr hi = std::min(end, landing.targets[i] + landing.copies[i].size);
            if (lo < hi) {
                std::memcpy(landing.before.data() + landing.copies[i].dstOffset +
                                (lo - landing.targets[i]),
                            data + (lo - address), hi - lo);
            }
        }
    };
    for (const auto& landing : landing_queue) {
        update(*landing);
    }
    if (landing_current) {
        update(*landing_current);
    }
}

void BufferCache::LandingWorker() {
    Common::SetCurrentThreadName("bb:Landing");
    std::unique_lock lk{landing_mutex};
    for (;;) {
        landing_cv.wait(lk, [&] {
            return landing_stop || !landing_queue.empty() ||
                   (!gated_labels.empty() && gated_labels.front().seq <= landing_done_seq);
        });
        if (landing_stop) {
            break;
        }
        if (!gated_labels.empty() && gated_labels.front().seq <= landing_done_seq) {
            auto fn = std::move(gated_labels.front().fn);
            gated_labels.pop_front();
            gate_running = true;
            lk.unlock();
            fn();
            lk.lock();
            gate_running = false;
            gate_outstanding.fetch_sub(1, std::memory_order_release);
            continue;
        }
        const auto landing = std::move(landing_queue.front());
        landing_queue.pop_front();
        landing_current = landing.get();
        lk.unlock();
        // Lands without data when cancelled at shutdown or when the wait for the GPU failed:
        // the labels behind it go on either way.
        ExecuteLanding(*landing);
        lk.lock();
        landing_current = nullptr;
        if (!landing->before.empty()) {
            guarded_landings.fetch_sub(1, std::memory_order_release);
        }
        landing_done_seq = landing->seq;
        landing_done.store(landing->seq, std::memory_order_release);
        landing_done_cv.notify_all();
    }
    // Shutdown: what is still pending is dropped, nobody waits for it any more.
    landing_queue.clear();
    guarded_landings.store(0, std::memory_order_release);
    gated_labels.clear();
    gate_outstanding.store(0, std::memory_order_release);
    landing_done_seq = landing_registered_seq;
    landing_done.store(landing_done_seq, std::memory_order_release);
    landing_done_cv.notify_all();
    landing_exited.store(true, std::memory_order_release);
}

BufferCache::~BufferCache() {
    StopLanding();
}

void BufferCache::StopLanding() {
    // Stop first: nothing new goes to the landing thread, and the waits on it (its wait for the
    // GPU, the guest-visible labels waiting behind a landing) let go.
    const auto stop_begin = std::chrono::steady_clock::now();
    land_stopping.store(true, std::memory_order_release);
    land_instance.store(nullptr, std::memory_order_release);
    u64 dropped_copies = 0;
    size_t dropped_labels = 0;
    {
        std::scoped_lock lk{landing_mutex};
        landing_stop = true;
        dropped_copies = landing_registered_seq - landing_done_seq;
        dropped_labels = gated_labels.size();
    }
    landing_cv.notify_all();
    landing_done_cv.notify_all();
    if (landing_thread.joinable()) {
        // The thread leaves its waits within a slice (20 ms). If it is stuck in the driver
        // anyway the process must still end: this runs from the exit of the game.
        for (int ms = 0; ms < 3000 && !landing_exited.load(std::memory_order_acquire); ++ms) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (landing_exited.load(std::memory_order_acquire)) {
            landing_thread.join();
            if (dropped_copies != 0 || dropped_labels != 0) {
                std::printf("Landing thread stopped: %llu copies and %zu labels were still pending "
                            "(%lld ms)\n",
                            static_cast<unsigned long long>(dropped_copies), dropped_labels,
                            static_cast<long long>(
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - stop_begin)
                                    .count()));
            }
        } else {
            std::printf("Landing thread did not stop within 3 s: ending the process\n");
            std::fflush(nullptr);
            std::_Exit(0);
        }
    }
}

bool BufferCache::LandingGateActive() const {
    return PendingLanding() != 0 || gate_outstanding.load(std::memory_order_acquire) != 0;
}

u64 BufferCache::PendingLanding() const {
    const u64 registered = landing_registered.load(std::memory_order_acquire);
    return registered > landing_done.load(std::memory_order_acquire) ? registered : 0;
}

void BufferCache::WaitLanding(u64 seq) {
    if (seq == 0 || landing_done.load(std::memory_order_acquire) >= seq) {
        return;
    }
    std::unique_lock lk{landing_mutex};
    // Released at shutdown as well; a stall is reported, not ended (the landing thread waits for
    // the GPU, which ends the game when the device is lost).
    const auto done = [&] { return landing_stop || landing_done_seq >= seq; };
    if (!landing_done_cv.wait_for(lk, std::chrono::seconds(5), done)) {
        std::printf("GPU stall: a label waits 5 s for the landing of copy %llu\n",
                    static_cast<unsigned long long>(seq));
        landing_done_cv.wait(lk, done);
    }
}

void BufferCache::RunAfterLanding(u64 seq, std::function<void()> fn, bool off_caller) {
    {
        std::unique_lock lk{landing_mutex};
        const bool ready = seq <= landing_done_seq && gated_labels.empty() && !gate_running;
        if (landing_stop || (ready && !off_caller)) {
            lk.unlock();
            fn();
            return;
        }
        if (ready) {
            // Inline here it would have run on the Vulkan recording (or a copy) thread: an EOP
            // flip there waits in Scheduler::SyncRecording() for the recording thread itself,
            // and the game hangs (image frozen, sound going on) at the start of a cutscene.
            static std::atomic<u64> moved{0};
            const u64 count = moved.fetch_add(1, std::memory_order_relaxed) + 1;
            if (count <= 3 || count % 1000 == 0) {
                std::printf("Landing: a flip ready on the recording or a copy thread runs on the "
                            "landing thread instead (%llu so far)\n",
                            static_cast<unsigned long long>(count));
            }
        }
        gated_labels.push_back({seq, std::move(fn)});
        gate_outstanding.fetch_add(1, std::memory_order_release);
    }
    landing_cv.notify_one();
}

namespace LandingGate {
u64 Pending() {
    auto* cache = land_instance.load(std::memory_order_acquire);
    return cache ? cache->PendingLanding() : 0;
}
u64 Registered() {
    auto* cache = land_instance.load(std::memory_order_acquire);
    return cache ? cache->RegisteredLanding() : 0;
}
bool Active() {
    auto* cache = land_instance.load(std::memory_order_acquire);
    return cache && cache->LandingGateActive();
}
void Wait(u64 seq) {
    if (auto* cache = land_instance.load(std::memory_order_acquire)) {
        cache->WaitLanding(seq);
    }
}
void Run(u64 seq, std::function<void()> fn) {
    if (auto* cache = land_instance.load(std::memory_order_acquire)) {
        cache->RunAfterLanding(seq, std::move(fn));
    } else {
        fn();
    }
}
void Post(u64 seq, std::function<void()> fn) {
    if (auto* cache = land_instance.load(std::memory_order_acquire)) {
        cache->RunAfterLanding(seq, std::move(fn), true);
    } else {
        fn(); // shutting down: no landing thread any more (as Run)
    }
}
bool Stopped() {
    return land_stopping.load(std::memory_order_acquire);
}
} // namespace LandingGate

void BufferCache::ForceUpload(VAddr device_addr, u64 size) {
    if (!IsRegionGpuModified(device_addr, size)) {
        memory_tracker->MarkRegionAsCpuModified(device_addr, size);
    }
}

namespace {
/// bbport: the guest frame (g_guest_frames) in which the GPU last bound each 4 KiB page of the
/// GPU heap window, read or written (BufferCache::ObtainBuffer). GPU data still in use, such as
/// buffers a compute shader made once and every frame draws from, is never taken for dead.
constexpr VAddr GpuUseLow = 0x1000000000ull, GpuUseHigh = 0x1200000000ull;
std::unique_ptr<u32[]> gpu_use_frame{new u32[(GpuUseHigh - GpuUseLow) >> 12]{}};

void NoteGpuUse(VAddr address, u64 size) {
    const VAddr begin = std::max(address, GpuUseLow);
    const VAddr end = std::min(address + size, GpuUseHigh);
    if (begin >= end) {
        return;
    }
    const u32 frame = g_guest_frames.load(std::memory_order_relaxed);
    for (u64 page = (begin - GpuUseLow) >> 12, last = (end - 1 - GpuUseLow) >> 12; page <= last;
         ++page) {
        gpu_use_frame[page] = frame;
    }
}

// bbport diagnosis: the latest resolutions of CPU writes to pages holding GPU data, printed on
// a GPU crash for the buffers the crashed command read (BB_GPU_CHECKPOINTS=1).
struct FaultEvent {
    VAddr page;
    u32 length;
    u32 frame;
    u32 gpu_write;
    u32 gpu_use;
    u32 kind; // 1 dropped, 2 merged, 3 read back
};
constexpr u64 FaultHistorySize = 1u << 16;
std::unique_ptr<FaultEvent[]> fault_history;
std::atomic<u64> fault_events{0};

void NoteFault(VAddr page, u64 length, u32 frame, u32 gpu_write, u32 gpu_use, u32 kind) {
    if (!fault_history) {
        return;
    }
    const u64 n = fault_events.fetch_add(1, std::memory_order_relaxed);
    fault_history[n % FaultHistorySize] = {page, static_cast<u32>(length), frame, gpu_write,
                                           gpu_use, kind};
}

/// The latest frame the GPU bound a page of the range; outside the window: now (in use).
u32 LastGpuUse(VAddr address, u64 size) {
    if (address < GpuUseLow || address + size > GpuUseHigh) {
        return g_guest_frames.load(std::memory_order_relaxed);
    }
    u32 latest = 0;
    for (u64 page = (address - GpuUseLow) >> 12, last = (address + size - 1 - GpuUseLow) >> 12;
         page <= last; ++page) {
        latest = std::max(latest, gpu_use_frame[page]);
    }
    return latest;
}
} // namespace

void BufferCache::InvalidateMemory(VAddr device_addr, u64 size, bool assume_locks) {
    memory_tracker->InvalidateRegion(device_addr, size, [this, device_addr, size, assume_locks] {
        // bbport: a guest write to a page holding GPU data read that data back first, which
        // waits for the whole GPU queue (U3's Cartagena square: ~70 times a second, 5-20 ms each,
        // the writing game thread stopped; its cloth bones came out exploded). Now data from
        // GPU work that has completed is read back on a second queue, which waits for nothing
        // queued since (DownloadOnSideQueue, BB_SIDE_DOWNLOAD=0: off). Data the GPU is still
        // writing shares the page with the guest's new data (the same rings hand out
        // neighbouring blocks): the page becomes writable at once and the next upload merges
        // (ShadowGpuData, SynchronizeMemory). BB_GPU_MERGE=0: read back instead.
        // BB_DEAD_GPU_FRAMES=N (diagnosis): GPU data written and not bound for N guest frames is
        // dropped as dead. Wrong for state a solver keeps between runs and idles over a few
        // frames (U3's cloth at ~80 FPS: the GPU hung in its solver, device lost).
        static const u32 dead_frames = [] {
            const char* env = std::getenv("BB_DEAD_GPU_FRAMES");
            return env ? static_cast<u32>(std::strtoul(env, nullptr, 10)) : 0u;
        }();
        static const bool merge = [] {
            const char* env = std::getenv("BB_GPU_MERGE");
            return !(env && env[0] == '0');
        }();
        const VAddr page = Common::AlignDown(device_addr, TRACKER_BYTES_PER_PAGE);
        const u64 length = Common::AlignUp(device_addr + size, TRACKER_BYTES_PER_PAGE) - page;
        // Decided on the GPU thread, where GPU writes are recorded: none can come in between.
        auto resolve = [this, page, length, device_addr, size] {
            const u32 frames = g_guest_frames.load(std::memory_order_relaxed);
            const u32 gpu_write = memory_tracker->LatestGpuWriteFrame(page, length);
            const u32 gpu_use = LastGpuUse(page, length);
            if (DownloadOnSideQueue(page, length)) {
                memory_tracker->MarkRegionAsCpuModified(device_addr, size);
                BbStats::gpu_side_downloads.fetch_add(1, std::memory_order_relaxed);
                NoteFault(page, length, frames, gpu_write, gpu_use, 4);
                return;
            }
            if (dead_frames && frames >= dead_frames && gpu_write <= frames - dead_frames &&
                gpu_use <= frames - dead_frames) {
                gpu_modified_ranges.Subtract(page, length);
                memory_tracker->UnmarkRegionAsGpuModified(page, length);
                memory_tracker->MarkRegionAsCpuModified(device_addr, size);
                BbStats::dead_gpu_drops.fetch_add(1, std::memory_order_relaxed);
                NoteFault(page, length, frames, gpu_write, gpu_use, 1);
                return;
            }
            if (merge) {
                ShadowGpuData(page, length);
                memory_tracker->MarkRegionAsCpuModified(device_addr, size);
                BbStats::gpu_merges.fetch_add(1, std::memory_order_relaxed);
                NoteFault(page, length, frames, gpu_write, gpu_use, 2);
                return;
            }
            ReadMemory(device_addr, size, true, true);
            BbStats::gpu_read_backs.fetch_add(1, std::memory_order_relaxed);
            NoteFault(page, length, frames, gpu_write, gpu_use, 3);
        };
        if (assume_locks) {
            resolve();
        } else {
            liverpool->SendCommand<true>(std::move(resolve));
        }
    });
}

/// bbport diagnosis: starts the fault history (BB_GPU_CHECKPOINTS=1).
void EnableFaultHistory() {
    fault_history = std::make_unique<FaultEvent[]>(FaultHistorySize);
}

/// bbport diagnosis: the recorded fault resolutions on pages of [address, address + size),
/// newest first.
void PrintFaultHistory(VAddr address, u64 size) {
    if (!fault_history) {
        return;
    }
    static constexpr const char* kinds[] = {"?", "dropped", "merged", "read back",
                                            "read back on the side queue"};
    const u64 total = fault_events.load();
    const u64 oldest = total > FaultHistorySize ? total - FaultHistorySize : 0;
    const u32 now = g_guest_frames.load();
    u32 printed = 0;
    for (u64 n = total; n > oldest && printed < 12; --n) {
        const auto& e = fault_history[(n - 1) % FaultHistorySize];
        if (e.page < address + size && address < e.page + e.length) {
            std::printf("GPU crash:       page 0x%llx+0x%x %s %u frames ago (GPU write frame %u, "
                        "last bound %u, fault frame %u)\n",
                        static_cast<unsigned long long>(e.page), e.length, kinds[std::min<u32>(e.kind, 4)],
                        now - e.frame, e.gpu_write, e.gpu_use, e.frame);
            ++printed;
        }
    }
}

namespace {
/// bbport: who owns the bytes of a shadowed GPU-written range (ShadowGpuData) once the guest has
/// written the page. A byte the guest changed is its own; one it left as it was keeps the GPU's
/// data. Judged byte by byte, a guest store of the value already there (zero over zero, the
/// commonest) kept the GPU's bytes instead: U3's London pub reuses memory the GPU had filled
/// with 0xff, and a free-list link the game set to 0 read back as ffffffffffffffff (its
/// allocator faulted at 0xd9c59b), while the GPU read the same mixture and hung (device lost).
/// The guest writes whole objects, so a change anywhere in an aligned 64-byte block (one cache
/// line; GPU buffers are at least that aligned) makes the whole block the guest's.
/// fn(begin, end, guest_owned) gets the runs of shadow.bytes, as offsets.
constexpr u64 ShadowBlockBytes = 64;
std::atomic<u64> shadow_equal_bytes_claimed{0};
std::atomic<u32> shadow_claim_reports{0};

template <typename Shadow, typename Fn>
void ForEachShadowRun(const Shadow& shadow, Fn&& fn) {
    const size_t count = shadow.bytes.size();
    // Through the backing view: callers hold shadow_mutex, and a fault on a read-protected GPU
    // page would take it again (ShadowGpuData).
    const auto* direct = reinterpret_cast<const u8*>(shadow.start);
    thread_local std::vector<u8> backing;
    backing.resize(count);
    const u8* guest =
        Core::Memory::Instance()->TryReadBacking(direct, backing.data(), count) ? backing.data()
                                                                                : direct;
    size_t run_begin = 0;
    bool run_owned = false;
    u64 equal_claimed = 0;
    for (size_t i = 0; i < count;) {
        const size_t end = std::min<size_t>(
            count, Common::AlignUp(shadow.start + i + 1, ShadowBlockBytes) - shadow.start);
        const bool owned = std::memcmp(guest + i, shadow.bytes.data() + i, end - i) != 0;
        if (owned) {
            for (size_t k = i; k < end; ++k) {
                equal_claimed += guest[k] == shadow.bytes[k];
            }
        }
        if (i != 0 && owned != run_owned) {
            fn(run_begin, i, run_owned);
            run_begin = i;
        }
        run_owned = owned;
        i = end;
    }
    if (count != 0) {
        fn(run_begin, count, run_owned);
    }
    if (equal_claimed != 0) {
        // BB_FRAME_STATS-free evidence that the old rule would have kept GPU bytes here.
        shadow_equal_bytes_claimed.fetch_add(equal_claimed, std::memory_order_relaxed);
        if (shadow_claim_reports.fetch_add(1, std::memory_order_relaxed) < 20) {
            std::printf("Buffer merge: guest data at 0x%llx (%zu bytes) kept %llu bytes it "
                        "rewrote unchanged (%llu so far)\n",
                        static_cast<unsigned long long>(shadow.start), count,
                        static_cast<unsigned long long>(equal_claimed),
                        static_cast<unsigned long long>(shadow_equal_bytes_claimed.load()));
        }
    }
}
} // namespace

void BufferCache::ShadowGpuData(VAddr page, u64 length) {
    std::scoped_lock lk{shadow_mutex};
    for (VAddr at = page; at < page + length; at += TRACKER_BYTES_PER_PAGE) {
        if (shadows.contains(at)) {
            continue;
        }
        std::vector<ShadowRange> list;
        gpu_modified_ranges.ForEachInRange(at, TRACKER_BYTES_PER_PAGE, [&](VAddr start, VAddr end) {
            // bbport: read through the backing view. A GPU page can be read-protected
            // (precise readbacks); reading it here faulted, and the fault handler's
            // DownloadMemory took shadow_mutex again: the GPU command thread deadlocked
            // on itself (2026-11-15, U1).
            std::vector<u8> bytes(end - start);
            if (!memory->TryReadBacking(reinterpret_cast<const void*>(start), bytes.data(),
                                        bytes.size())) {
                const auto* guest = reinterpret_cast<const u8*>(start);
                bytes.assign(guest, guest + (end - start));
            }
            list.push_back({start, std::move(bytes)});
        });
        if (!list.empty()) {
            shadows.emplace(at, std::move(list));
            shadow_pages.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

// bbport: the game fills its per-frame buffers (constants, skinning output) sequentially and
// every 4 KiB page cost a protection fault (~110k/s in Hunter's Nightmare, a fifth of each
// render worker's time in the kernel). A fault unprotects the aligned window around it instead;
// pages marked CPU-modified without being written only cost an upload when bound.
// Item: context = BufferCache, source = guest address, destination = host pointer, size,
// extra = the Buffer whose mapping holds the destination (flushed after the copy).
void BufferCache::RunGuestCopy(const BbCopy::Item& item) {
    auto* cache = static_cast<BufferCache*>(item.context);
    auto* dst = reinterpret_cast<u8*>(item.destination);
    cache->memory->CopySparseMemory(item.source, dst, item.size);
    auto* buffer = reinterpret_cast<Buffer*>(item.extra);
    buffer->Flush(dst - buffer->mapped_data.data(), item.size);
}

// Small guest copies run on the recording thread (it spins for work: no wakeup, and it is
// idle most of the time); PoolSmallCopies (toggle 524288) batches them for the copy threads.
void BufferCache::SmallGuestCopy(const BbCopy::Item& item) {
    if (scheduler.IsRecordingDeferred() && !BbToggle::Disabled(BbToggle::PoolSmallCopies)) {
        scheduler.RecordHostCopy([item] { item.run(item); });
        return;
    }
    BbCopy::QueueCopy(item);
}

void BufferCache::ExtendWriteFault(VAddr device_addr) {
    static const u64 window = [] {
        const char* env = std::getenv("BB_FAULT_WINDOW");
        const u64 kib = env ? std::strtoull(env, nullptr, 10) : 256;
        return std::bit_ceil(std::clamp<u64>(kib, 4, 1024)) * 1024;
    }();
    if (window <= TRACKER_BYTES_PER_PAGE || BbToggle::Disabled(BbToggle::FaultWindow)) {
        return;
    }
    memory_tracker->ExtendWriteFault(Common::AlignDown(device_addr, window), window);
}

void BufferCache::ReadMemory(VAddr device_addr, u64 size, bool is_write, bool assume_locks) {
    const auto flush_request = [this, device_addr, size, is_write] {
        const u32 first_block = device_addr >> block_shift;
        const u32 last_block = (device_addr + size - 1) >> block_shift;
        const auto* arena = GetArena(first_block, last_block);

        // GPU-modified ranges come as many small scattered islands,
        // so the download is widened to a window around the request
        constexpr u64 WindowSize = 512_KB;
        const VAddr arena_end = arena->cpu_addr + arena->size_bytes;
        const VAddr window_start =
            std::max<VAddr>(Common::AlignDown(device_addr, WindowSize), arena->cpu_addr);
        const VAddr window_end = std::min<VAddr>(
            std::max<VAddr>(window_start + WindowSize, device_addr + size), arena_end);
        DownloadMemory(arena, window_start, window_end - window_start);
        if (is_write) {
            memory_tracker->MarkRegionAsCpuModified(device_addr, size);
        }
    };
    if (assume_locks) {
        flush_request();
    } else {
        liverpool->SendCommand<true>(std::move(flush_request));
    }
}

void BufferCache::DownloadMemory(const Buffer* arena, VAddr device_addr, u64 size) {
    boost::container::small_vector<vk::BufferCopy, 1> copies;
    u64 total_size_bytes = 0;
    const VAddr arena_base = arena->cpu_addr;
    memory_tracker->ForEachDownloadRange<false>(device_addr, size, [&](u64 address, u64 size) {
        const auto add_download = [&](VAddr start, VAddr end) {
            const u64 new_offset = start - arena_base;
            const u64 new_size = end - start;
            copies.push_back(vk::BufferCopy{
                .srcOffset = new_offset,
                .dstOffset = total_size_bytes,
                .size = new_size,
            });
            // Align up to avoid cache conflicts
            constexpr u64 align = 64ULL;
            constexpr u64 mask = ~(align - 1ULL);
            total_size_bytes += (new_size + align - 1) & mask;
        };
        gpu_modified_ranges.ForEachInRange(address, size, add_download);
        gpu_modified_ranges.Subtract(address, size);
    });
    if (total_size_bytes == 0) {
        return;
    }
    const auto download = staging_pool.Request(total_size_bytes, VideoCore::MemoryType::HostCached);
    for (auto& copy : copies) {
        copy.dstOffset += download.offset;
    }
    runtime.CopyBuffer(arena, download.buffer, copies);
    scheduler.Finish();

    download.buffer->Invalidate(download.offset, download.size);
    // bbport diagnosis: BB_DOWNLOAD_CHECK=1 — GPU data written back over guest bytes that differ
    // and lie in pages the guest may have written since the last upload (CPU-modified).
    static const bool download_check = [] {
        const char* env = std::getenv("BB_DOWNLOAD_CHECK");
        return env && env[0] == '1';
    }();
    // Shadowed pages (ShadowGpuData) in the range: the blocks the guest changed since stay
    // (ForEachShadowRun), and the pages need no shadow afterwards (their GPU data is in guest
    // memory).
    std::vector<std::pair<VAddr, std::vector<u8>>> guest_bytes;
    if (shadow_pages.load(std::memory_order_relaxed)) {
        std::scoped_lock lk{shadow_mutex};
        for (VAddr page = Common::AlignDown(device_addr, TRACKER_BYTES_PER_PAGE);
             page < device_addr + size; page += TRACKER_BYTES_PER_PAGE) {
            const auto it = shadows.find(page);
            if (it == shadows.end()) {
                continue;
            }
            for (const auto& shadow : it->second) {
                // Through the backing view (shadow_mutex is held: see ShadowGpuData).
                std::vector<u8> current(shadow.bytes.size());
                const auto* guest =
                    memory->TryReadBacking(reinterpret_cast<const void*>(shadow.start),
                                           current.data(), current.size())
                        ? current.data()
                        : reinterpret_cast<const u8*>(shadow.start);
                ForEachShadowRun(shadow, [&](size_t begin, size_t end, bool guest_owned) {
                    if (guest_owned) {
                        guest_bytes.emplace_back(shadow.start + begin,
                                                 std::vector<u8>(guest + begin, guest + end));
                    }
                });
            }
            shadows.erase(it);
            shadow_pages.fetch_sub(1, std::memory_order_relaxed);
        }
    }
    for (const auto& copy : copies) {
        auto* dst_addr = std::bit_cast<u8*>(arena_base + copy.srcOffset);
        const u8* data = download.mapped + (copy.dstOffset - download.offset);
        if (download_check) {
            const VAddr address = reinterpret_cast<VAddr>(dst_addr);
            const bool cpu_modified = memory_tracker->IsRegionCpuModified(address, copy.size);
            const bool differs = std::memcmp(dst_addr, data, copy.size) != 0;
            static std::atomic<u32> reports{0};
            if (differs && cpu_modified && reports.fetch_add(1) < 300) {
                std::printf("Download check: %#llx (%llu bytes) written back over CPU-modified "
                            "guest data that differs (request %#llx, %llu bytes)\n",
                            static_cast<unsigned long long>(address),
                            static_cast<unsigned long long>(copy.size),
                            static_cast<unsigned long long>(device_addr),
                            static_cast<unsigned long long>(size));
            }
        }
        memory->TryWriteBacking(dst_addr, data, copy.size);
    }
    for (const auto& [address, bytes] : guest_bytes) {
        memory->TryWriteBacking(reinterpret_cast<void*>(address), bytes.data(), bytes.size());
    }
    // Readback guard: landings queued over these bytes take the GPU's data written here as not
    // the game's; the game's own blocks written back over it (guest_bytes, ascending) stay its.
    if (guarded_landings.load(std::memory_order_acquire) != 0) {
        for (const auto& copy : copies) {
            const VAddr start = arena_base + copy.srcOffset;
            const VAddr end = start + copy.size;
            const u8* data = download.mapped + (copy.dstOffset - download.offset);
            VAddr cursor = start;
            for (const auto& [address, bytes] : guest_bytes) {
                const VAddr lo = std::max(address, cursor);
                const VAddr hi = std::min<VAddr>(address + bytes.size(), end);
                if (lo >= hi) {
                    continue;
                }
                if (lo > cursor) {
                    NoteGpuBytesWritten(cursor, data + (cursor - start), lo - cursor);
                }
                cursor = hi;
            }
            if (end > cursor) {
                NoteGpuBytesWritten(cursor, data + (cursor - start), end - cursor);
            }
        }
    }
    memory_tracker->UnmarkRegionAsGpuModified(device_addr, size);
}

namespace {
// bbport: BB_BUFFER_STATS=1 — how buffer bindings reach the GPU, by guest region (256 MiB),
// printed every 5 s: small read-only copies into the stream buffer, arena bindings, and the
// bytes those re-upload after CPU writes. Input for engine-level short paths.
struct BufferStats {
    struct Region {
        u64 stream_count{}, stream_bytes{}, arena_count{}, arena_bytes{}, upload_bytes{};
    };
    std::map<u64, Region> regions;
    /// Hot window: frame of the last binding per 64 KiB block, and the distribution of the
    /// frames between uses (1, 2, 3, 4, 5-8, 9-16, 17+): the ring's reuse distance.
    std::unordered_map<u64, u64> last_use;
    std::array<u64, 7> reuse{};
    std::chrono::steady_clock::time_point window = std::chrono::steady_clock::now();
    u64 calls = 0;
};
/// 256 MiB regions; 1 MiB inside the hot 0x104xxxxxxx window (the engine's frame data).
BufferStats& Stats();
void NoteHotUse(VAddr address, u32 size) {
    if ((address >> 28) != 0x104) {
        return;
    }
    auto& st = Stats();
    const u64 frame = BbStats::gpu_frames.load(std::memory_order_relaxed);
    for (u64 block = address >> 16; block <= (address + size - 1) >> 16; ++block) {
        auto [it, inserted] = st.last_use.try_emplace(block, frame);
        if (!inserted && it->second != frame) {
            const u64 d = frame - it->second;
            ++st.reuse[d <= 4 ? d - 1 : d <= 8 ? 4 : d <= 16 ? 5 : 6];
            it->second = frame;
        }
    }
}
u64 RegionKey(VAddr address) {
    return (address >> 28) == 0x104 ? (address >> 20) | (1ull << 40) : address >> 28;
}
bool BufferStatsEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("BB_BUFFER_STATS");
        return value && value[0] == '1';
    }();
    return enabled;
}
BufferStats& Stats() {
    static BufferStats stats;
    return stats;
}
void PrintBufferStats() {
    auto& st = Stats();
    if ((++st.calls & 4095) != 0) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(now - st.window).count();
    if (seconds < 5.0) {
        return;
    }
    std::printf("Buffer stats (%.1f s, per second): region, stream copies/bytes, arena bindings, "
                "re-uploaded bytes\n", seconds);
    std::printf("  hot window reuse distance in frames (1,2,3,4,5-8,9-16,17+): %llu %llu %llu %llu "
                "%llu %llu %llu\n",
                (unsigned long long)st.reuse[0], (unsigned long long)st.reuse[1],
                (unsigned long long)st.reuse[2], (unsigned long long)st.reuse[3],
                (unsigned long long)st.reuse[4], (unsigned long long)st.reuse[5],
                (unsigned long long)st.reuse[6]);
    st.reuse = {};
    for (const auto& [region, r] : st.regions) {
        const u64 base = (region >> 40) ? (region & ((1ull << 40) - 1)) << 20 : region << 28;
        if ((region >> 40) && r.stream_bytes + r.upload_bytes < 1e6 * seconds) {
            continue; // quiet MiB of the hot window
        }
        std::printf("  %#012llx: %8.0f copies %8.2f MB, %8.0f arena %8.2f MB bound, %8.2f MB uploads\n",
                    static_cast<unsigned long long>(base), r.stream_count / seconds,
                    r.stream_bytes / seconds / 1e6, r.arena_count / seconds,
                    r.arena_bytes / seconds / 1e6,
                    r.upload_bytes / seconds / 1e6);
    }
    st.regions.clear();
    st.window = now;
}
} // namespace

namespace {
// bbport diagnosis: BB_STABLE_CHECK=1 — guest data bound read-only should not change before the
// end-of-pipe fence after the draws that read it. A sample of each binding (four 64-byte
// pieces) is hashed when it is bound and again at that fence; ranges that changed are printed:
// the guest wrote them while the GPU could still read them, or finished them only after.
struct StableBinding {
    u32 size;
    u64 hash;
};
std::mutex stable_mutex;
std::unordered_map<VAddr, StableBinding> stable_bindings;
u64 stable_checked = 0, stable_changed = 0, stable_printed = 0;
auto stable_window = std::chrono::steady_clock::now();

bool StableCheckEnabled() {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_STABLE_CHECK");
        return env && env[0] == '1';
    }();
    return enabled;
}

u64 SampleHash(VAddr address, u32 size) {
    const auto* bytes = reinterpret_cast<const u8*>(address);
    const u32 piece = std::min<u32>(size, 64);
    const u32 offsets[4] = {0, size / 3, size / 3 * 2, size - piece};
    u64 hash = 1469598103934665603ull;
    for (const u32 offset : offsets) {
        for (u32 i = 0; i < piece; ++i) {
            hash = (hash ^ bytes[offset + i]) * 1099511628211ull;
        }
    }
    return hash;
}
} // namespace

// bbport diagnosis: BB_CLOBBER_CHECK=1 — guest memory copied to the GPU over bytes the GPU wrote
// that were never read back (skinned vertices: guest memory holds zeros there).
static bool ClobberCheckEnabled() {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_CLOBBER_CHECK");
        return env && env[0] == '1';
    }();
    return enabled;
}

static void ReportClobber(const char* path, VAddr address, u64 size, VAddr binding, u64 binding_size,
                          bool is_written) {
    static std::atomic<u32> reports{0};
    if (reports.fetch_add(1, std::memory_order_relaxed) < 300) {
        std::printf("Clobber check: %s %#llx (%llu bytes) over GPU-written data, binding %#llx "
                    "(%llu bytes, %s)\n",
                    path, static_cast<unsigned long long>(address),
                    static_cast<unsigned long long>(size), static_cast<unsigned long long>(binding),
                    static_cast<unsigned long long>(binding_size), is_written ? "written" : "read");
    }
}

void BufferCache::CheckStableBindings() {
    if (!StableCheckEnabled()) {
        return;
    }
    std::scoped_lock lk{stable_mutex};
    for (const auto& [address, binding] : stable_bindings) {
        ++stable_checked;
        if (!memory->IsValidGpuMapping(address, binding.size) ||
            IsRegionGpuModified(address, binding.size)) {
            continue;
        }
        if (SampleHash(address, binding.size) != binding.hash) {
            ++stable_changed;
            if (stable_printed++ < 300) {
                std::printf("Stable check: %#llx (%u bytes) changed before its fence\n",
                            static_cast<unsigned long long>(address), binding.size);
            }
        }
    }
    stable_bindings.clear();
    const auto now = std::chrono::steady_clock::now();
    if (now - stable_window >= std::chrono::seconds(5)) {
        std::printf("Stable check: %llu of %llu bindings changed before their fence (5 s)\n",
                    static_cast<unsigned long long>(stable_changed),
                    static_cast<unsigned long long>(stable_checked));
        stable_checked = stable_changed = 0;
        stable_window = now;
    }
}

std::pair<const Buffer*, u64> BufferCache::ObtainBuffer(VAddr device_addr, u32 size,
                                                        bool is_written, bool is_texel_buffer) {
    const bool stats = BufferStatsEnabled();
    if (stats) {
        PrintBufferStats();
        NoteHotUse(device_addr, size);
    }
    NoteGpuUse(device_addr, size);
    if (StableCheckEnabled() && !is_written && size >= 16 &&
        memory->IsValidGpuMapping(device_addr, size) && !IsRegionGpuModified(device_addr, size)) {
        std::scoped_lock lk{stable_mutex};
        stable_bindings.try_emplace(device_addr, StableBinding{size, SampleHash(device_addr, size)});
    }
    // For read-only buffers use device local stream buffer to reduce renderpass breaks.
    if (!is_written && size <= STREAM_THRESHOLD && !IsRegionGpuModified(device_addr, size)) {
        if (ClobberCheckEnabled() && gpu_modified_ranges.Intersects(device_addr, size)) {
            ReportClobber("stream copy", device_addr, size, device_addr, size, false);
        }
        if (stats) {
            auto& region = Stats().regions[RegionKey(device_addr)];
            ++region.stream_count;
            region.stream_bytes += size;
        }
        // bbport: the guest data is copied on a copy thread, started now; submission and
        // guest-visible fences wait for it (Scheduler::WaitHostCopies).
        if (!stream_buffer.mapped_data.empty() &&
            !BbToggle::Disabled(BbToggle::DeferredStreamCopies)) {
            // bbport (StreamCopyReuse): a range copied earlier in the same submission is bound
            // again instead of copied again. U1: ~680k copies a second (2.1 GB/s through the
            // BAR, ~30% of the recording thread), half of them repeats within a submission,
            // and none of those had other bytes (measured, "Stream copies" diagnostics). The
            // earlier region is reserved at this tick, so the ring keeps it until the GPU is
            // past it; its copy is recorded before this binding.
            struct Reuse {
                VAddr address;
                u32 size;
                u64 tick;
                u64 offset;
            };
            static thread_local std::array<Reuse, 4096> reuse{};
            const bool reusing = !BbToggle::Disabled(BbToggle::StreamCopyReuse);
            const u64 tick = scheduler.CurrentTick();
            auto& slot = reuse[((device_addr >> 4) ^ (device_addr >> 17) ^ size) % reuse.size()];
            if (reusing && slot.tick == tick && slot.address == device_addr && slot.size == size) {
                return {&stream_buffer, slot.offset};
            }
            if (const auto offset = stream_buffer.Reserve(size, instance.UniformMinAlignment())) {
                if (reusing) {
                    slot = {device_addr, size, tick, *offset};
                }
                SmallGuestCopy({
                    .run = &RunGuestCopy,
                    .context = this,
                    .source = device_addr,
                    .destination = reinterpret_cast<u64>(stream_buffer.mapped_data.data() + *offset),
                    .size = size,
                    .extra = reinterpret_cast<u64>(static_cast<Buffer*>(&stream_buffer)),
                });
                return {&stream_buffer, *offset};
            }
        }
        const auto [data, offset] = stream_buffer.Map(size, instance.UniformMinAlignment());
        memory->CopySparseMemory(device_addr, data, size);
        stream_buffer.Commit();
        return {&stream_buffer, offset};
    }
    const u64 first_block = device_addr >> block_shift;
    const u64 last_block = (device_addr + size - 1) >> block_shift;
    const auto* arena = GetArena(first_block, last_block);
    if (device_addr < arena->cpu_addr || device_addr + size > arena->cpu_addr + arena->size_bytes) {
        std::printf("Buffer cache: request 0x%llx+0x%x outside its arena 0x%llx-0x%llx\n",
                    static_cast<unsigned long long>(device_addr), size,
                    static_cast<unsigned long long>(arena->cpu_addr),
                    static_cast<unsigned long long>(arena->cpu_addr + arena->size_bytes));
    }
    EnsureResident(arena, first_block, last_block);
    const u64 uploaded_before = BbStats::buffer_upload_bytes.load(std::memory_order_relaxed);
    SynchronizeMemory(arena, device_addr, size, is_written, is_texel_buffer);
    if (stats) {
        auto& region = Stats().regions[RegionKey(device_addr)];
        ++region.arena_count;
        region.arena_bytes += size;
        region.upload_bytes +=
            BbStats::buffer_upload_bytes.load(std::memory_order_relaxed) - uploaded_before;
    }
    if (is_written) {
        gpu_modified_ranges.Add(device_addr, size);
    }
    return {arena, arena->Offset(device_addr)};
}

std::pair<const Buffer*, u64> BufferCache::ObtainBufferForImage(VAddr device_addr, u32 size) {
    if (IsRegionGpuModified(device_addr, size)) {
        return ObtainBuffer(device_addr, size, false);
    }
    const auto staging = staging_pool.Request(size, VideoCore::MemoryType::HostUncached,
                                              instance.StorageMinAlignment());
    if (!BbToggle::Disabled(BbToggle::DeferredUploads)) {
        // bbport: texture data is copied on the copy threads (streaming: 100+ MB per frame);
        // the upload reads the staging only after submission, which waits for the copies.
        constexpr u64 Chunk = 1_MB;
        for (u64 offset = 0; offset < staging.size; offset += Chunk) {
            const BbCopy::Item item{
                .run = &RunGuestCopy,
                .context = this,
                .source = device_addr + offset,
                .destination = reinterpret_cast<u64>(staging.mapped + offset),
                .size = std::min(Chunk, staging.size - offset),
                .extra = reinterpret_cast<u64>(staging.buffer),
            };
            if (staging.size < Chunk) {
                SmallGuestCopy(item);
            } else {
                BbCopy::Async([item] { item.run(item); });
            }
        }
        return {staging.buffer, staging.offset};
    }
    memory->CopySparseMemory(device_addr, staging.mapped, staging.size);
    staging.Flush();
    return {staging.buffer, staging.offset};
}

bool BufferCache::IsRegionCpuModified(VAddr addr, size_t size) {
    return memory_tracker->IsRegionCpuModified(addr, size);
}

bool BufferCache::IsRegionGpuModified(VAddr addr, size_t size) {
    return memory_tracker->IsRegionGpuModified(addr, size);
}

u64 BufferCache::LatestGpuWriteTick(VAddr addr, u64 size) {
    return memory_tracker->LatestGpuWriteTick(addr, size);
}

void BufferCache::ProcessFaultBuffer() {
    fault_manager->ProcessFaultBuffer();
}

void BufferCache::SynchronizeDmaBuffers() {
    for (const auto& range : resident_ranges) {
        const u64 page = range.start >> (arena_page_bits - block_shift);
        const VAddr device_addr = range.start << block_shift;
        const u64 size = (range.end - range.start) << block_shift;
        SynchronizeMemory(address_space[page], device_addr, size, false, false);
    }
}

const Buffer* BufferCache::GetArena(u64 first_block, u64 last_block) {
    TouchArenaWindows(first_block, last_block); // in use (ReclaimArenaMemory)
    const u64 first_page = first_block >> blocks_per_arena_page_shift;
    const u64 last_page = last_block >> blocks_per_arena_page_shift;
    ASSERT_MSG(last_page - first_page <= 1,
               "Buffer request cannot span more than two VA arena pages");

    const auto* first_arena = address_space[first_page];
    const auto* last_arena = address_space[last_page];
    if (first_arena == last_arena) {
        if (!first_arena) {
            const u64 base_block = Common::AlignDownPow2<u64>(first_block, blocks_per_arena_page);
            const u64 num_pages = last_page - first_page + 1;
            const auto* new_arena =
                &arenas.emplace_back(instance, base_block << block_shift,
                                     num_pages << arena_page_bits, MemoryType::Sparse);
            address_space[first_page] = new_arena;
            address_space[last_page] = new_arena;
        }
        return address_space[first_page];
    }

    std::printf("Buffer cache: migrating arena for blocks 0x%llx-0x%llx\n",
                static_cast<unsigned long long>(first_block << block_shift),
                static_cast<unsigned long long>((last_block + 1) << block_shift));

    const u64 first_addr = first_arena ? first_arena->cpu_addr : (first_page << arena_page_bits);
    const u64 first_size = first_arena ? first_arena->size_bytes : arena_page_size;
    const u64 last_size = last_arena ? last_arena->size_bytes : arena_page_size;

    const u64 base_block = first_addr >> block_shift;
    const u64 total_size = first_size + last_size;
    const u64 end_block = (first_addr + total_size) >> block_shift;
    auto* new_arena = &arenas.emplace_back(instance, first_addr, total_size, MemoryType::Sparse);
    auto* bind = BindsForArena(new_arena);
    resident_ranges.ForEachInRange(base_block, end_block, [&](const Backing& backing) {
        const u64 start = std::max(base_block, backing.start);
        const u64 end = std::min(end_block, backing.end);
        bind->binds.push_back(vk::SparseMemoryBind{
            .resourceOffset = (start - base_block) << block_shift,
            .size = (end - start) << block_shift,
            .memory = backing.memory,
            .memoryOffset = backing.offset + ((start - backing.start) << block_shift),
        });
    });

    u64 base_page = first_addr >> arena_page_bits;
    for (u32 page = 0; page < (first_size >> arena_page_bits); ++page) {
        address_space[base_page + page] = new_arena;
    }
    base_page = last_page;
    for (u32 page = 0; page < (last_size >> arena_page_bits); ++page) {
        address_space[base_page + page] = new_arena;
    }
    return new_arena;
}

u64 BufferCache::AllocateArenaMemory(u64 size, vk::DeviceMemory& memory) {
    // bbport: one vkAllocateMemory per resident range ran into the driver's limit on the number
    // of allocations (4096 on NVIDIA and AMD; over 2000 after a few minutes of U2's prologue):
    // the ranges are carved out of larger chunks now (they are never freed, so a bump pointer
    // does). When the card has no room (the driver's budget, BB_TEST_VRAM_MB) the chunks come
    // from system memory instead of failing: the GPU reads them over PCIe, slower but alive.
    const bool tight = Vulkan::Vram::TestLimit() != 0 || instance.GetTotalMemoryBudget() < 5_GB;
    const u64 chunk_size = Vulkan::Vram::Legacy() ? size : tight ? 16_MB : 64_MB;
    const auto carve = [&](bool host) -> std::optional<u64> {
        for (ArenaChunk& chunk : arena_chunks) {
            if (chunk.host == host && chunk.size - chunk.used >= size) {
                memory = chunk.memory;
                const u64 offset = chunk.used;
                chunk.used += size;
                return offset;
            }
        }
        return std::nullopt;
    };
    if (const auto offset = carve(false)) {
        return *offset;
    }
    if (host_arena_active) {
        if (const auto offset = carve(true)) {
            return *offset;
        }
    }
    vk::MemoryAllocateInfo alloc_info = {
        .allocationSize = std::max(size, chunk_size),
        .memoryTypeIndex = arena_memory_type_index,
    };
    vk::Result result = vk::Result::eErrorOutOfDeviceMemory;
    if (!host_arena_active) {
        for (const u64 try_size : {std::max(size, chunk_size), size}) {
            alloc_info.allocationSize = try_size;
            if (!Vulkan::Vram::Allows(try_size)) {
                continue;
            }
            const auto r = instance.GetDevice().allocateMemory(alloc_info);
            result = r.result;
            if (result == vk::Result::eSuccess) {
                arena_chunks.push_back({r.value, try_size, size, false});
                Vulkan::Vram::arena_bytes.fetch_add(try_size, std::memory_order_relaxed);
                Vulkan::Vram::arena_count.fetch_add(1, std::memory_order_relaxed);
                memory = r.value;
                return 0;
            }
        }
    }
    Vulkan::Vram::failed_allocs.fetch_add(1, std::memory_order_relaxed);
    Vulkan::Vram::urgent.store(true, std::memory_order_relaxed);
    if (arena_host_memory_type_index == ~0u && !Vulkan::Vram::Strict() && !host_arena_active) {
        // Sparse binds cannot use system memory on this driver (NVIDIA): go over the budget and
        // let the driver page (the simulated card, BB_TEST_VRAM_MB, is let through here).
        alloc_info.allocationSize = std::max(size, chunk_size);
        const auto r = instance.GetDevice().allocateMemory(alloc_info);
        if (r.result == vk::Result::eSuccess) {
            arena_chunks.push_back({r.value, alloc_info.allocationSize, size, false});
            Vulkan::Vram::arena_bytes.fetch_add(alloc_info.allocationSize,
                                                std::memory_order_relaxed);
            Vulkan::Vram::arena_count.fetch_add(1, std::memory_order_relaxed);
            Vulkan::Vram::recovered_allocs.fetch_add(1, std::memory_order_relaxed);
            memory = r.value;
            return 0;
        }
        result = r.result;
    }
    ASSERT_MSG(arena_host_memory_type_index != ~0u && !Vulkan::Vram::Legacy(),
               "Failed allocating arena memory: vk::Result={}", vk::to_string(result));
    alloc_info.memoryTypeIndex = arena_host_memory_type_index;
    alloc_info.allocationSize = std::max(size, chunk_size);
    host_arena_active = true;
    Vulkan::Vram::host_fallbacks.fetch_add(1, std::memory_order_relaxed);
    Vulkan::Vram::urgent.store(true, std::memory_order_relaxed);
    const auto host_memory = Vulkan::Check(instance.GetDevice().allocateMemory(alloc_info));
    arena_chunks.push_back({host_memory, alloc_info.allocationSize, size, true});
    const u64 host_total =
        Vulkan::Vram::arena_host_bytes.fetch_add(alloc_info.allocationSize) +
        alloc_info.allocationSize;
    std::printf("Buffer cache: no video memory for %llu MiB of arena (%s), using system memory "
                "(%llu MiB there so far)\n",
                static_cast<unsigned long long>(size >> 20), vk::to_string(result).c_str(),
                static_cast<unsigned long long>(host_total >> 20));
    memory = host_memory;
    return 0;
}

void BufferCache::EnsureResident(const Buffer* arena, u64 first_block, u64 last_block) {
    u32 resident_blocks{};
    IntervalList bind_ranges;
    resident_ranges.ForEachGap(first_block, last_block + 1, [&](u64 start, u64 end) {
        resident_blocks += end - start;
        bind_ranges.Add({start, end});
    });

    if (bind_ranges.Empty()) {
        return;
    }
    BbStats::Timer timer{BbStats::t_resident};

    // bbport (from BilalReloaded's Uncharted port, GPL v2; his #95): memory given back by
    // ReclaimArenaMemory is bound again first; new memory only for what it does not cover.
    // Unbinds of these ranges still pending (released and used again before they were
    // submitted) are dropped.
    struct Piece {
        u64 start, end;
        vk::DeviceMemory memory;
        u64 offset; ///< bytes into `memory`
    };
    boost::container::small_vector<Piece, 8> pieces;
    boost::container::small_vector<std::pair<u64, u64>, 8> fresh;
    u64 fresh_blocks = 0;
    for (const auto& range : bind_ranges) {
        if (has_pending_unbinds) {
            TrimPendingUnbinds(arena, range.start, range.end);
        }
        u64 start = range.start;
        while (start < range.end && !free_runs.empty()) {
            auto& run = free_runs.back();
            const u64 count = std::min(run.blocks, range.end - start);
            pieces.push_back({start, start + count, run.memory, run.offset});
            run.offset += count << block_shift;
            run.blocks -= count;
            if (run.blocks == 0) {
                free_runs.pop_back();
            }
            start += count;
        }
        if (start < range.end) {
            fresh.emplace_back(start, range.end);
            fresh_blocks += range.end - start;
        }
    }
    vk::DeviceMemory device_memory{};
    if (fresh_blocks != 0) {
        u64 memory_offset = AllocateArenaMemory(fresh_blocks << block_shift, device_memory);
        for (const auto& [start, end] : fresh) {
            pieces.push_back({start, end, device_memory, memory_offset});
            memory_offset += (end - start) << block_shift;
        }
    }
    bound_blocks += resident_blocks;
    Vulkan::Vram::arena_bound_bytes.store(bound_blocks << block_shift, std::memory_order_relaxed);
    static const bool arena_log = [] {
        const char* env = std::getenv("BB_ARENA_LOG");
        return env && env[0] == '1';
    }();
    if (arena_log) {
        char thread_name[64] = "?";
#ifdef _WIN32
        PWSTR description = nullptr;
        if (SUCCEEDED(GetThreadDescription(GetCurrentThread(), &description)) && description) {
            WideCharToMultiByte(CP_UTF8, 0, description, -1, thread_name, sizeof(thread_name), nullptr,
                                nullptr);
            LocalFree(description);
        }
#endif
        std::printf("Arena: thread '%s'\n", thread_name);
        std::printf("Arena: memory 0x%llx (%u blocks, %llu of them given back before) for guest "
                    "0x%llx-0x%llx, arena 0x%llx, %s, pending binds %zu\n",
                    static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(
                        static_cast<VkDeviceMemory>(device_memory))),
                    resident_blocks, static_cast<unsigned long long>(resident_blocks - fresh_blocks),
                    static_cast<unsigned long long>(first_block << block_shift),
                    static_cast<unsigned long long>((last_block + 1) << block_shift),
                    static_cast<unsigned long long>(arena->cpu_addr),
                    AmdGpu::Liverpool::OnProcessorThread() ? "GPU thread" : "OTHER THREAD",
                    pending_binds.size());
    }

    boost::container::small_vector<vk::BufferCopy, 8> copies;
    const auto staging =
        staging_pool.Request(resident_blocks * sizeof(vk::DeviceAddress), MemoryType::HostUncached, 16);

    ArenaBinds* binds = BindsForArena(arena);
    auto* bda_addrs = reinterpret_cast<vk::DeviceAddress*>(staging.mapped);
    u64 offset = staging.offset;
    for (const auto& range : pieces) {
        Backing backing;
        backing.start = range.start;
        backing.end = range.end;
        backing.memory = range.memory;
        backing.offset = range.offset;
        resident_ranges.Add(backing);

        LOG_INFO(Render, "Making range start={}, end={} resident", backing.start, backing.end);

        const auto& bind = binds->binds.emplace_back(vk::SparseMemoryBind{
            .resourceOffset = (range.start << block_shift) - arena->cpu_addr,
            .size = (range.end - range.start) << block_shift,
            .memory = range.memory,
            .memoryOffset = range.offset,
        });
        if ((range.start << block_shift) < arena->cpu_addr ||
            bind.resourceOffset + bind.size > arena->size_bytes) {
            std::printf("Buffer cache: resident range 0x%llx-0x%llx outside its arena 0x%llx-0x%llx "
                        "(request blocks 0x%llx-0x%llx)\n",
                        static_cast<unsigned long long>(range.start << block_shift),
                        static_cast<unsigned long long>(range.end << block_shift),
                        static_cast<unsigned long long>(arena->cpu_addr),
                        static_cast<unsigned long long>(arena->cpu_addr + arena->size_bytes),
                        static_cast<unsigned long long>(first_block << block_shift),
                        static_cast<unsigned long long>((last_block + 1) << block_shift));
        }

        for (u32 block = 0; block < bind.size; block += block_size) {
            *(bda_addrs++) = arena->BufferDeviceAddress() + bind.resourceOffset + block;
        }
        const u64 copy_size = (backing.end - backing.start) * sizeof(vk::DeviceAddress);
        copies.emplace_back(offset, backing.start * sizeof(vk::DeviceAddress), copy_size);
        offset += copy_size;
    }

    staging.Flush();
    BdaTableBarrier(scheduler, true);
    runtime.CopyBuffer(staging.buffer, bda_pagetable_buffer.get(), copies);
    BdaTableBarrier(scheduler, false);
}

void BufferCache::TrimPendingUnbinds(const Buffer* arena, u64 first_block, u64 end_block) {
    const u64 lo = (first_block << block_shift) - arena->cpu_addr;
    const u64 hi = (end_block << block_shift) - arena->cpu_addr;
    for (auto& pending : pending_binds) {
        if (pending.arena != arena) {
            continue;
        }
        decltype(pending.binds) kept;
        bool changed = false;
        for (const auto& bind : pending.binds) {
            if (bind.memory || bind.resourceOffset >= hi || bind.resourceOffset + bind.size <= lo) {
                kept.push_back(bind);
                continue;
            }
            changed = true;
            if (bind.resourceOffset < lo) {
                kept.push_back({.resourceOffset = bind.resourceOffset, .size = lo - bind.resourceOffset});
            }
            if (bind.resourceOffset + bind.size > hi) {
                kept.push_back({.resourceOffset = hi, .size = bind.resourceOffset + bind.size - hi});
            }
        }
        if (changed) {
            pending.binds = std::move(kept);
        }
    }
}

u64 BufferCache::ReleaseArenaBlocks(u64 first_block, u64 end_block) {
    // Backing offsets are bytes into the memory, its ends blocks.
    const auto cut = [this](const Backing& backing, u64 a, u64 b) {
        Backing part = backing;
        part.start = a;
        part.end = b;
        part.offset = backing.offset + ((a - backing.start) << block_shift);
        return part;
    };
    boost::container::small_vector<Backing, 8> pieces;
    resident_ranges.ForEachInRange(first_block, end_block, [&](const Backing& backing) {
        const u64 start = std::max(first_block, backing.start);
        const u64 end = std::min(end_block, backing.end);
        if (start < end) {
            pieces.push_back(cut(backing, start, end));
        }
    });
    if (pieces.empty()) {
        return 0;
    }
    resident_ranges.Remove(first_block, end_block, cut);
    u64 blocks = 0;
    for (const auto& piece : pieces) {
        blocks += piece.end - piece.start;
    }
    // The page table entries of the blocks become 0, as for memory never made resident (shaders
    // reading guest memory directly then fault it in again instead of reading another range's).
    boost::container::small_vector<vk::BufferCopy, 8> copies;
    const auto staging =
        staging_pool.Request(blocks * sizeof(vk::DeviceAddress), MemoryType::HostUncached, 16);
    std::memset(staging.mapped, 0, blocks * sizeof(vk::DeviceAddress));
    u64 offset = staging.offset;
    for (const auto& piece : pieces) {
        const VAddr address = piece.start << block_shift;
        const u64 size = (piece.end - piece.start) << block_shift;
        const Buffer* arena = address_space[address >> arena_page_bits];
        ASSERT_MSG(arena && address >= arena->cpu_addr &&
                       address + size <= arena->cpu_addr + arena->size_bytes,
                   "Released arena range outside its arena");
        BindsForArena(arena)->binds.push_back({
            .resourceOffset = address - arena->cpu_addr,
            .size = size,
        });
        quarantined_runs.push_back({piece.memory, piece.offset, piece.end - piece.start});
        // The guest copy is the only one now: the next use uploads it.
        memory_tracker->MarkRegionAsCpuModified(address, size);
        const u64 copy_size = (piece.end - piece.start) * sizeof(vk::DeviceAddress);
        copies.emplace_back(offset, piece.start * sizeof(vk::DeviceAddress), copy_size);
        offset += copy_size;
    }
    staging.Flush();
    BdaTableBarrier(scheduler, true);
    runtime.CopyBuffer(staging.buffer, bda_pagetable_buffer.get(), copies);
    BdaTableBarrier(scheduler, false);
    has_pending_unbinds = true;
    bound_blocks -= blocks;
    Vulkan::Vram::arena_bound_bytes.store(bound_blocks << block_shift, std::memory_order_relaxed);
    Vulkan::Vram::arena_released_bytes.fetch_add(blocks << block_shift, std::memory_order_relaxed);
    return blocks;
}

void BufferCache::ReclaimArenaMemory() {
    // bbport (from BilalReloaded's Uncharted port, GPL v2; his #95): the arenas only grew. Every
    // range the GPU ever used stayed bound to video memory (his laptop, Uncharted 2, 16 min with
    // one level change: 320 -> 1,920 MiB, never less; a 0.3.8 log here: "Texture cache: memory
    // pressure, 2973 of 2513 MiB" before a crash). Through a long session that fills cards with
    // 4-8 GB, and the driver then moves memory to system RAM (frame rate falling) or runs out.
    // Now, once the arenas hold more than their limit, 1 MiB windows of guest memory no arena use
    // touched for BB_ARENA_RECLAIM_AGE_S (default 60) are given back, oldest first, until the
    // arenas hold 3/4 of it: only windows without GPU-written data (the guest copy is complete
    // there), whose last use the GPU has finished. Their memory is bound again before new memory
    // is carved, so the arenas stay near the limit. BB_ARENA_LIMIT_MB (default a quarter of video
    // memory, at least 768); BB_ARENA_RECLAIM=0: off.
    static const bool enabled = [] {
        const char* env = std::getenv("BB_ARENA_RECLAIM");
        return !(env && env[0] == '0');
    }();
    if (!enabled) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now < next_reclaim_epoch) {
        return;
    }
    next_reclaim_epoch = now + std::chrono::seconds(2);
    u16 epoch_now = static_cast<u16>(reclaim_epoch.load(std::memory_order_relaxed) + 1);
    if (epoch_now == 0) {
        epoch_now = 1;
    }
    reclaim_epoch.store(epoch_now, std::memory_order_relaxed);
    epoch_start_tick[epoch_now % ReclaimEpochRing] = scheduler.CurrentTick();

    static const u64 limit = [this] {
        u64 mib = 0;
        if (const char* env = std::getenv("BB_ARENA_LIMIT_MB"); env && env[0]) {
            mib = std::strtoull(env, nullptr, 10);
        } else {
            const auto& props = instance.GetMemoryProperties();
            const auto& heap = props.memoryHeaps[props.memoryTypes[arena_memory_type_index].heapIndex];
            // The simulated card (BB_TEST_VRAM_MB) counts as the card.
            const u64 card = Vulkan::Vram::TestLimit() ? Vulkan::Vram::TestLimit() : heap.size;
            mib = std::max<u64>(768, (card >> 20) / 4);
            // Arenas in system memory (integrated GPUs) share it with the game: at most 2 GiB,
            // an eighth of the heap on smaller systems.
            if (!(heap.flags & vk::MemoryHeapFlagBits::eDeviceLocal)) {
                mib = std::max<u64>(768, std::min<u64>(2048, (heap.size >> 20) / 8));
            }
        }
        std::printf("GPU: buffer arenas give back memory unused for a while above %llu MiB "
                    "(BB_ARENA_LIMIT_MB; BB_ARENA_RECLAIM=0: off)\n",
                    static_cast<unsigned long long>(mib));
        std::fflush(stdout);
        return std::max<u64>(mib, 64) << 20;
    }();
    static const u16 age_epochs = [] {
        const char* env = std::getenv("BB_ARENA_RECLAIM_AGE_S");
        const int seconds = env && env[0] ? std::atoi(env) : 60;
        return static_cast<u16>(std::clamp(seconds, 6, 2 * (int(ReclaimEpochRing) - 4)) / 2);
    }();
    if ((bound_blocks << block_shift) <= limit) {
        return;
    }
    const u64 target = limit / 4 * 3;

    // Windows with resident memory, the longest unused first.
    std::vector<std::pair<u16, u64>> candidates;
    u64 previous = ~u64{0};
    for (const auto& backing : resident_ranges) {
        const u64 first = (backing.start << block_shift) >> ReclaimWindowBits;
        const u64 last = ((backing.end << block_shift) - 1) >> ReclaimWindowBits;
        for (u64 w = first; w <= last; ++w) {
            if (w == previous) {
                continue;
            }
            previous = w;
            const u16 epoch = window_epoch[w].load(std::memory_order_relaxed);
            const u16 age = static_cast<u16>(epoch_now - epoch);
            if (epoch && age < age_epochs) {
                continue;
            }
            candidates.emplace_back(epoch ? age : u16(0xFFFF), w);
        }
    }
    std::ranges::sort(candidates, std::greater{});

    auto* semaphore = scheduler.GetWorkSemaphore();
    semaphore->Refresh();
    u64 released = 0;
    u32 windows = 0, busy = 0;
    for (const auto& [age, w] : candidates) {
        if ((bound_blocks << block_shift) <= target) {
            break;
        }
        const VAddr lo = w << ReclaimWindowBits;
        const u64 size = u64{1} << ReclaimWindowBits;
        // The GPU has finished everything submitted up to the end of the window's last epoch.
        if (const u16 epoch = window_epoch[w].load(std::memory_order_relaxed);
            epoch && age < ReclaimEpochRing - 2 &&
            !semaphore->IsFree(epoch_start_tick[static_cast<u16>(epoch + 1) % ReclaimEpochRing])) {
            ++busy;
            continue;
        }
        // GPU data only the arena holds is never given back (nor data merged with the guest's).
        if (gpu_modified_ranges.Intersects(lo, size) || memory_tracker->IsRegionGpuModified(lo, size)) {
            ++busy;
            continue;
        }
        if (const u64 blocks = ReleaseArenaBlocks(lo >> block_shift, (lo + size) >> block_shift)) {
            released += blocks;
            ++windows;
        }
    }
    // Windows kept for good (GPU data) would repeat the line every 2 s: then once a minute.
    static auto last_kept_report = std::chrono::steady_clock::time_point{};
    if (windows || (busy && now - last_kept_report >= std::chrono::seconds(60))) {
        last_kept_report = now;
        std::printf("GPU: buffer arenas gave back %llu MiB (%u windows unused for %u s or more; %u "
                    "kept: GPU data or in use); %llu MiB in use, limit %llu MiB\n",
                    static_cast<unsigned long long>((released << block_shift) >> 20), windows,
                    u32(age_epochs) * 2, busy,
                    static_cast<unsigned long long>((bound_blocks << block_shift) >> 20),
                    static_cast<unsigned long long>(limit >> 20));
        std::fflush(stdout);
    }
}

bool BufferCache::SynchronizeMemory(const Buffer* arena, VAddr device_addr, u32 size,
                                    bool is_written, bool is_texel_buffer) {
    boost::container::small_vector<vk::BufferCopy, 4> copies;
    size_t total_size_bytes{};
    const Buffer* src_buffer{};
    const auto add_upload = [&](VAddr addr, u64 size) {
        if (ClobberCheckEnabled() && gpu_modified_ranges.Intersects(addr, size)) {
            ReportClobber("upload", addr, size, device_addr, size, is_written);
        }
        copies.emplace_back(total_size_bytes, addr, size);
        total_size_bytes += size;
    };
    memory_tracker->ForEachUploadRange(
        device_addr, size, is_written,
        [&](u64 addr, u64 size) {
            if (shadow_pages.load(std::memory_order_relaxed) == 0) {
                add_upload(addr, size);
                return;
            }
            // Shadowed pages (ShadowGpuData): blocks of GPU-written ranges the guest left as they
            // were keep the GPU's data; the blocks it changed are its data now (ForEachShadowRun).
            std::scoped_lock lk{shadow_mutex};
            const VAddr end = addr + size;
            VAddr cursor = addr;
            for (VAddr page = addr; page < end; page += TRACKER_BYTES_PER_PAGE) {
                const auto it = shadows.find(page);
                if (it == shadows.end()) {
                    continue;
                }
                for (const auto& shadow : it->second) {
                    ForEachShadowRun(shadow, [&](size_t i, size_t j, bool guest_owned) {
                        if (guest_owned) {
                            gpu_modified_ranges.Subtract(shadow.start + i, j - i);
                            return;
                        }
                        const VAddr skip = shadow.start + i;
                        if (skip > cursor) {
                            add_upload(cursor, skip - cursor);
                        }
                        cursor = shadow.start + j;
                    });
                }
                shadows.erase(it);
                shadow_pages.fetch_sub(1, std::memory_order_relaxed);
            }
            if (end > cursor) {
                add_upload(cursor, end - cursor);
            }
        },
        [&] { src_buffer = UploadCopies(arena, copies, total_size_bytes); });

    if (src_buffer) {
        runtime.CopyBuffer(src_buffer, arena, copies);
    }
    if (is_texel_buffer && !is_written) {
        return SynchronizeMemoryFromImage(arena, device_addr, size);
    }
    return false;
}

const Buffer* BufferCache::UploadCopies(const Buffer* arena, std::span<vk::BufferCopy> copies,
                                        size_t total_size_bytes) {
    if (copies.empty()) {
        return nullptr;
    }
    BbStats::buffer_upload_bytes.fetch_add(total_size_bytes, std::memory_order_relaxed);
    const auto staging = staging_pool.Request(total_size_bytes, MemoryType::HostUncached);
    // bbport: the guest memory is copied into staging on the copy threads, started now in
    // groups of about 1 MiB; submission and guest-visible fences wait for them
    // (Scheduler::WaitHostCopies).
    if (!BbToggle::Disabled(BbToggle::DeferredUploads) && total_size_bytes < 1_MB) {
        // Small uploads join the calling thread's batch.
        for (auto& copy : copies) {
            SmallGuestCopy({
                .run = &RunGuestCopy,
                .context = this,
                .source = copy.dstOffset,
                .destination = reinterpret_cast<u64>(staging.mapped + copy.srcOffset),
                .size = copy.size,
                .extra = reinterpret_cast<u64>(staging.buffer),
            });
            copy.srcOffset += staging.offset;
            copy.dstOffset -= arena->cpu_addr;
        }
        return staging.buffer;
    }
    if (!BbToggle::Disabled(BbToggle::DeferredUploads)) {
        struct HostCopy {
            VAddr source;
            u8* destination;
            u64 size;
        };
        using Group = boost::container::small_vector<HostCopy, 8>;
        auto group = std::make_shared<Group>();
        u64 group_bytes = 0;
        const auto launch = [&] {
            BbCopy::Async([group, memory = memory, staging] {
                for (const auto& copy : *group) {
                    memory->CopySparseMemory(copy.source, copy.destination, copy.size);
                }
                staging.Flush();
            });
        };
        for (auto& copy : copies) {
            group->push_back({copy.dstOffset, staging.mapped + copy.srcOffset, copy.size});
            group_bytes += copy.size;
            copy.srcOffset += staging.offset;
            copy.dstOffset -= arena->cpu_addr;
            if (group_bytes >= 1_MB) {
                launch();
                group = std::make_shared<Group>();
                group_bytes = 0;
            }
        }
        if (!group->empty()) {
            launch();
        }
        return staging.buffer;
    }
    const auto copy = [&](std::size_t i) {
        memory->CopySparseMemory(copies[i].dstOffset, staging.mapped + copies[i].srcOffset,
                                 copies[i].size);
    };
    if (total_size_bytes >= 2_MB && copies.size() > 1) {
        BbCopy::ParallelFor(copies.size(), copy);
    } else {
        for (std::size_t i = 0; i < copies.size(); ++i) {
            copy(i);
        }
    }
    for (auto& copy : copies) {
        copy.srcOffset += staging.offset;
        copy.dstOffset -= arena->cpu_addr;
    }
    staging.Flush();
    return staging.buffer;
}

bool BufferCache::SyncImageToBuffer(VAddr addr, u32 size) {
    if (!texture_cache.FindImageFromRange(addr, size)) {
        return false;
    }
    const auto [arena, offset] = ObtainBuffer(addr, size, true);
    return SynchronizeMemoryFromImage(arena, addr, size);
}

bool BufferCache::SynchronizeMemoryFromImage(const Buffer* arena, VAddr device_addr, u32 size) {
    if (auto type = texture_cache.IsMeta(device_addr)) {
        if (*type == TextureCache::MetaType::HTile) {
            static constexpr u32 ZmaskUncompressed = 0xf;
            runtime.FillBuffer(arena, arena->Offset(device_addr), size, ZmaskUncompressed);
            return true;
        } else {
            LOG_WARNING(Render_Vulkan, "Unhandled metadata type {}", magic_enum::enum_name(*type));
        }
    }
    // bbport: most texel buffers alias no image; remember misses until images change.
    const u64 generation = texture_cache.RegistryGeneration();
    auto& miss = image_miss_cache[((device_addr >> 6) ^ size * 0x9E3779B1u) % image_miss_cache.size()];
    if (miss.address == device_addr && miss.size == size && miss.generation == generation &&
        !BbToggle::Disabled(BbToggle::TextureBindingMemo)) {
        return false;
    }
    const ImageId image_id = texture_cache.FindImageFromRange(device_addr, size);
    if (!image_id) {
        miss = {device_addr, size, generation};
        return false;
    }
    // bbport: the lookups above only read what the texture binding helper leaves alone; the
    // copy below changes image state, so the helper finishes first.
    runtime.BeforeImageAccess();
    Image& image = texture_cache.GetImage(image_id);
    ASSERT_MSG(device_addr == image.info.guest_address,
               "Texel buffer aliases image subresources {:x} : {:x}", device_addr,
               image.info.guest_address);
    const u64 arena_offset = arena->Offset(device_addr);
    boost::container::small_vector<vk::BufferImageCopy, 8> buffer_copies;
    for (u32 mip = 0; mip < image.info.resources.levels; mip++) {
        const auto& mip_info = image.info.mips_layout[mip];
        const u32 width = std::max(image.info.size.width >> mip, 1u);
        const u32 height = std::max(image.info.size.height >> mip, 1u);
        const u32 depth = std::max(image.info.size.depth >> mip, 1u);
        if (arena_offset + mip_info.offset + mip_info.size > arena->size_bytes) {
            break;
        }
        buffer_copies.push_back(vk::BufferImageCopy{
            .bufferOffset = mip_info.offset,
            .bufferRowLength = mip_info.pitch,
            .bufferImageHeight = mip_info.height,
            .imageSubresource{
                .aspectMask = image.aspect_mask & ~vk::ImageAspectFlagBits::eStencil,
                .mipLevel = mip,
                .baseArrayLayer = 0,
                .layerCount = image.info.resources.layers,
            },
            .imageOffset = {0, 0, 0},
            .imageExtent = {width, height, depth},
        });
    }
    if (buffer_copies.empty()) {
        return false;
    }
    // bbport: the whole image is written back (TileImage: guest_size bytes from its start), but
    // the caller made only the bound range [device_addr, device_addr + size) resident. A larger
    // image's tail could still be unbacked in the sparse arena: the tiling shader wrote there and
    // the device was lost ("write to an invalid address", the rare U3 start-up crash: checkpoints
    // put the last dispatch at a 3440x1440 tiling, 2026-11-05). The written range is made resident
    // first; its bind goes with the next submit, which waits for it. BB_TILE_RESIDENT=0: off.
    static const bool tile_resident = [] {
        const char* env = std::getenv("BB_TILE_RESIDENT");
        return !(env && env[0] == '0');
    }();
    if (tile_resident) {
        const u64 room = arena->size_bytes - arena_offset;
        const u64 written = std::min<u64>(image.info.guest_size, room);
        if (written > size) {
            const u64 first_block = device_addr >> block_shift;
            const u64 last_block = (device_addr + written - 1) >> block_shift;
            u64 missing = 0;
            resident_ranges.ForEachGap(first_block, last_block + 1,
                                       [&](u64 start, u64 end) { missing += end - start; });
            if (missing) {
                static std::atomic<u32> reported{0};
                const u32 n = reported.fetch_add(1, std::memory_order_relaxed);
                if (n < 20 || (n % 100) == 0) {
                    std::printf("Tiling: image 0x%llx (%llu KiB) written back over a %u KiB "
                                "binding: %llu blocks of it made resident first (%u so far)\n",
                                static_cast<unsigned long long>(device_addr),
                                static_cast<unsigned long long>(written >> 10), size >> 10,
                                static_cast<unsigned long long>(missing), n + 1);
                    std::fflush(stdout);
                }
                EnsureResident(arena, first_block, last_block);
            }
        }
    }
    auto& tile_manager = texture_cache.GetTileManager();
    tile_manager.TileImage(image, buffer_copies, arena, arena_offset);
    return true;
}

void BufferCache::DumpArenas() const {
    std::printf("GPU crash: BDA page table at GPU 0x%llx, %zu arenas, block %u bytes\n",
                static_cast<unsigned long long>(bda_pagetable_buffer->BufferDeviceAddress()),
                arenas.size(), 1u << block_shift);
    for (const auto& arena : arenas) {
        const u64 gpu = arena.BufferDeviceAddress();
        std::printf("GPU crash: arena guest 0x%llx-0x%llx = GPU 0x%llx-0x%llx\n",
                    static_cast<unsigned long long>(arena.cpu_addr),
                    static_cast<unsigned long long>(arena.cpu_addr + arena.size_bytes),
                    static_cast<unsigned long long>(gpu),
                    static_cast<unsigned long long>(gpu + arena.size_bytes));
    }
    u64 ranges = 0;
    resident_ranges.ForEachInRange(0, ~u64{0} >> block_shift, [&](const Backing& backing) {
        if (ranges++ < 64) {
            std::printf("GPU crash: resident guest 0x%llx-0x%llx\n",
                        static_cast<unsigned long long>(backing.start << block_shift),
                        static_cast<unsigned long long>(backing.end << block_shift));
        }
    });
    std::printf("GPU crash: %llu resident ranges\n", static_cast<unsigned long long>(ranges));
}

void BufferCache::SubmitPendingArenaBinds(Vulkan::SubmitInfo& info) {
    if (pending_binds.empty()) {
        return;
    }

    std::vector<vk::SparseBufferMemoryBindInfo> buffer_binds;
    buffer_binds.reserve(pending_binds.size());

    for (const auto& binds : pending_binds) {
        buffer_binds.emplace_back(vk::SparseBufferMemoryBindInfo{
            .buffer = binds.arena->Handle(),
            .bindCount = static_cast<u32>(binds.binds.size()),
            .pBinds = binds.binds.data(),
        });
    }

    const u64 signal_tick = memory_semaphore.NextTick();
    const auto signal_sema = memory_semaphore.Handle();

    const vk::TimelineSemaphoreSubmitInfo timeline_si = {
        .signalSemaphoreValueCount = 1u,
        .pSignalSemaphoreValues = &signal_tick,
    };

    const vk::BindSparseInfo sparse_info = {
        .pNext = &timeline_si,
        .bufferBindCount = static_cast<u32>(buffer_binds.size()),
        .pBufferBinds = buffer_binds.data(),
        .signalSemaphoreCount = 1u,
        .pSignalSemaphores = &signal_sema,
    };

    info.AddWait(signal_sema, signal_tick);
    // bbport: BB_SPARSE_IDLE=1: the arena's page mappings change only while the GPU runs none of
    // the work submitted before (diagnosis of device-lost faults in freshly bound memory).
    static const bool sparse_idle = [] {
        const char* env = std::getenv("BB_SPARSE_IDLE");
        return env && env[0] == '1';
    }();
    if (sparse_idle) {
        // Called inside Scheduler::SubmitExecution (queue lock held), so the queue is ours.
        (void)instance.GetGraphicsQueue().waitIdle();
    }
    auto submit_result = instance.GetGraphicsQueue().bindSparse(sparse_info);
    if (submit_result == vk::Result::eErrorDeviceLost) {
        std::printf("Device lost during a sparse bind\n");
        Vulkan::DeviceLost(instance.GetDevice());
    }
    static const bool arena_log = [] {
        const char* env = std::getenv("BB_ARENA_LOG");
        return env && env[0] == '1';
    }();
    if (arena_log) {
        for (const auto& binds : pending_binds) {
            for (const auto& bind : binds.binds) {
                std::printf("Arena: bound memory 0x%llx+0x%llx at arena 0x%llx offset 0x%llx size 0x%llx "
                            "(tick %llu, %s)\n",
                            static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(
                                static_cast<VkDeviceMemory>(bind.memory))),
                            static_cast<unsigned long long>(bind.memoryOffset),
                            static_cast<unsigned long long>(binds.arena->cpu_addr),
                            static_cast<unsigned long long>(bind.resourceOffset),
                            static_cast<unsigned long long>(bind.size),
                            static_cast<unsigned long long>(signal_tick),
                            vk::to_string(submit_result).c_str());
            }
        }
    }

    pending_binds.clear();
    // bbport (ReclaimArenaMemory): memory whose unbinds are now submitted may be bound elsewhere.
    if (has_pending_unbinds) {
        has_pending_unbinds = false;
        free_runs.insert(free_runs.end(), quarantined_runs.begin(), quarantined_runs.end());
        quarantined_runs.clear();
    }
}

} // namespace VideoCore
