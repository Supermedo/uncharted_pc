// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <map>
#include <mutex>
#include "core/libraries/videoout/driver.h"
#include <xxhash.h>
#include "video_core/renderer_vulkan/ui_composition.h"
#include "bbport_toggles.h"
#include "video_core/renderer_vulkan/vk_frame_capture.h"
#include "common/debug.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "core/memory.h"
#include "shader_recompiler/runtime_info.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/amdgpu/pm4_cmds.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_gpu_profiler.h"
#include "bbport_threads.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_hle.h"
#include "video_core/texture_cache/image_view.h"
#include "video_core/texture_cache/texture_cache.h"

namespace Vulkan {

// bbport diagnosis: BB_CONST_CHECK=<shader hash>: the constants of that shader's draws as they
// were packed for recording (user data, the flattened resource table read through it, constant
// ring copies), compared again before the next fence the guest can see: changes are printed.
namespace {
struct ConstSnapshot {
    std::vector<u32> user_data, flat;
    Shader::PFN_SrtWalker walker;
    std::vector<std::pair<VAddr, std::vector<u8>>> rings;
};
std::mutex const_mutex;
std::vector<ConstSnapshot> const_pending;
u64 const_checked = 0, const_changed = 0, const_printed = 0;
u32 ConstCheckHash() {
    static const u32 hash = [] {
        const char* env = std::getenv("BB_CONST_CHECK");
        return env ? static_cast<u32>(std::strtoull(env, nullptr, 16)) : 0u;
    }();
    return hash;
}
} // namespace

extern bool (*g_draw_pipe_busy)();
extern bool g_gpu_checkpoints;
extern VkQueue g_crash_queue;
extern void (*g_gpu_checkpoint_report)();
} // namespace Vulkan
namespace VideoCore {
void EnableFaultHistory();
void PrintFaultHistory(VAddr address, u64 size);
} // namespace VideoCore
namespace Vulkan {

// bbport diagnosis: BB_GPU_CHECKPOINTS=1 — a checkpoint (VK_NV_device_diagnostic_checkpoints)
// before every draw and dispatch; a GPU crash prints the last one each pipeline stage reached,
// with the commands after it (the one the GPU was running when it hung or faulted).
namespace {
struct CheckpointRecord {
    u64 seq;
    const char* kind;
    u64 hashes[2];
    u32 counts[3];
    VAddr args;
    struct Range {
        VAddr address;
        u32 size;
        bool written;
    } buffers[8];
    u32 num_buffers;
};
// The buffers of the command being recorded (Rasterizer::bound_buffers as guest ranges).
thread_local CheckpointRecord::Range checkpoint_buffers[8];
thread_local u32 num_checkpoint_buffers = 0;
constexpr u64 CheckpointRingSize = 1u << 16;
std::unique_ptr<CheckpointRecord[]> checkpoint_ring;
std::atomic<u64> checkpoint_seq{0};

const void* NoteCheckpoint(const char* kind, u64 hash0, u64 hash1, u32 a, u32 b, u32 c,
                           VAddr args) {
    if (!g_gpu_checkpoints) {
        return nullptr;
    }
    const u64 seq = checkpoint_seq.fetch_add(1, std::memory_order_relaxed) + 1;
    auto& record = checkpoint_ring[seq % CheckpointRingSize];
    record = {seq, kind, {hash0, hash1}, {a, b, c}, args};
    record.num_buffers = num_checkpoint_buffers;
    std::copy_n(checkpoint_buffers, num_checkpoint_buffers, record.buffers);
    return reinterpret_cast<const void*>(static_cast<uintptr_t>(seq));
}

void PrintCheckpoint(u64 seq) {
    const auto& r = checkpoint_ring[seq % CheckpointRingSize];
    if (r.seq != seq) {
        std::printf("GPU crash:   #%llu (overwritten)\n", static_cast<unsigned long long>(seq));
        return;
    }
    std::printf("GPU crash:   #%llu %s %016llx %016llx counts %u %u %u",
                static_cast<unsigned long long>(seq), r.kind,
                static_cast<unsigned long long>(r.hashes[0]),
                static_cast<unsigned long long>(r.hashes[1]), r.counts[0], r.counts[1],
                r.counts[2]);
    if (r.args) {
        const auto* words = reinterpret_cast<const u32*>(r.args);
        std::printf(" args 0x%llx = %08x %08x %08x %08x %08x (guest copy)",
                    static_cast<unsigned long long>(r.args), words[0], words[1], words[2],
                    words[3], words[4]);
    }
    std::printf("\n");
    for (u32 i = 0; i < r.num_buffers; ++i) {
        const auto& b = r.buffers[i];
        std::printf("GPU crash:     buffer 0x%llx size 0x%x%s\n",
                    static_cast<unsigned long long>(b.address), b.size,
                    b.written ? " (written)" : "");
        VideoCore::PrintFaultHistory(b.address, b.size);
    }
    if (r.args) {
        VideoCore::PrintFaultHistory(r.args, 64);
    }
}

void ReportCheckpoints() {
    const auto get = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetQueueCheckpointDataNV;
    if (!g_crash_queue || !get) {
        return;
    }
    u32 count = 0;
    get(g_crash_queue, &count, nullptr);
    std::vector<VkCheckpointDataNV> data(count, {VK_STRUCTURE_TYPE_CHECKPOINT_DATA_NV});
    get(g_crash_queue, &count, data.data());
    const u64 latest = checkpoint_seq.load();
    std::printf("GPU crash: %u checkpoints reached; the latest recorded is #%llu\n", count,
                static_cast<unsigned long long>(latest));
    for (u32 i = 0; i < count; ++i) {
        const u64 seq = reinterpret_cast<uintptr_t>(data[i].pCheckpointMarker);
        std::printf("GPU crash: stage 0x%x reached #%llu:\n", data[i].stage,
                    static_cast<unsigned long long>(seq));
        for (u64 s = seq; s && s <= seq + 3 && s <= latest; ++s) {
            PrintCheckpoint(s);
        }
    }
}
} // namespace

static Shader::PushData MakeUserData(const AmdGpu::Regs& regs) {
    // TODO(roamic): Add support for multiple viewports and geometry shaders when ViewportIndex
    // is encountered and implemented in the recompiler.
    Shader::PushData push_data{};
    push_data.xoffset = regs.viewport_control.xoffset_enable ? regs.viewports[0].xoffset : 0.f;
    push_data.xscale = regs.viewport_control.xscale_enable ? regs.viewports[0].xscale : 1.f;
    push_data.yoffset = regs.viewport_control.yoffset_enable ? regs.viewports[0].yoffset : 0.f;
    push_data.yscale = regs.viewport_control.yscale_enable ? regs.viewports[0].yscale : 1.f;
    return push_data;
}

Rasterizer::Rasterizer(const Instance& instance_, Scheduler& scheduler_, Runtime& runtime_,
                       AmdGpu::Liverpool* liverpool_)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_}, page_manager{this},
      buffer_cache{instance, scheduler, runtime, liverpool_, texture_cache, page_manager},
      texture_cache{instance, scheduler, runtime, liverpool_, buffer_cache, page_manager},
      liverpool{liverpool_}, memory{Core::Memory::Instance()},
      pipeline_cache{instance, scheduler, liverpool, buffer_cache.GetSparsePageShift()},
      host_markers_enabled{EmulatorSettings.IsVkHostMarkersEnabled()},
      guest_markers_enabled{EmulatorSettings.IsVkGuestMarkersEnabled()} {
    // Before the rasterizer is bound: Liverpool enqueues buffers only once it sees it.
    draw_prep = std::make_unique<DrawPreparation>(pipeline_cache);
    scene_targets = std::make_unique<SceneTargets>(instance, scheduler, runtime, texture_cache);
    // Object motion first: it fixes the buffer addresses the motion shader variants embed.
    object_motion = std::make_unique<ObjectMotion>(instance, scheduler);
    // bbport: from here the stored pipelines load on background threads (the motion shaders
    // among them need the buffer addresses fixed just above).
    pipeline_cache.StartWarmUp();
    camera_motion = std::make_unique<CameraMotion>(instance, scheduler, texture_cache, runtime);
    camera_motion->SetObjectMotion(object_motion.get());
    upscaler = std::make_unique<TemporalUpscaler>(instance, scheduler, texture_cache, runtime,
                                                  *camera_motion, *scene_targets);
    if (!EmulatorSettings.IsNullGPU()) {
        liverpool->BindRasterizer(this);
    }
    memory->SetRasterizer(this);

    GpuProfiler::Init(instance, scheduler);
    if (g_gpu_checkpoints) {
        checkpoint_ring = std::make_unique<CheckpointRecord[]>(CheckpointRingSize);
        g_gpu_checkpoint_report = &ReportCheckpoints;
        VideoCore::EnableFaultHistory();
    }
    if (DrawPipeWanted()) {
        constant_ring = std::make_unique<ConstantRing>(instance, scheduler);
        draw_pipe = std::make_unique<DrawPipe>(&RunDrawPacket, this);
    }
    // bbport: this thread joins the texture binding helper before it changes image state.
    runtime.SetImageAccessHook(&JoinBindHelper, this);
    scheduler.SetSubmitCallback([this](Vulkan::SubmitInfo& info) {
        runtime.FlushBarriers();
        buffer_cache.SubmitPendingArenaBinds(info);
    });
    static Rasterizer* busy_check;
    busy_check = this;
    g_draw_pipe_busy = [] { return busy_check->OnStageA() && !busy_check->DrawPipeIdle(); };
}

Rasterizer::~Rasterizer() = default;

inline const AmdGpu::Regs& Rasterizer::Regs() const {
    return stage_regs ? *stage_regs : liverpool->regs;
}

inline AmdGpu::CbDbExtent Rasterizer::CbExtent(u32 index) const {
    return stage_regs ? pipe_cb_extent[index] : liverpool->last_cb_extent[index];
}

inline const AmdGpu::ComputeProgram& Rasterizer::CsRegs() const {
    return stage_cs ? *stage_cs : liverpool->GetCsRegs();
}

inline AmdGpu::CbDbExtent Rasterizer::DbExtent() const {
    return stage_regs ? pipe_db_extent : liverpool->last_db_extent;
}

namespace {
/// magic_enum::enum_contains, from a table: it scans every enumerator (per texture per draw).
bool IsKnownFormat(AmdGpu::DataFormat data_fmt, AmdGpu::NumberFormat num_fmt) {
    static const auto tables = [] {
        std::pair<std::array<bool, 256>, std::array<bool, 256>> t{};
        for (const auto value : magic_enum::enum_values<AmdGpu::DataFormat>()) {
            if (static_cast<u32>(value) < 256) {
                t.first[static_cast<u32>(value)] = true;
            }
        }
        for (const auto value : magic_enum::enum_values<AmdGpu::NumberFormat>()) {
            if (static_cast<u32>(value) < 256) {
                t.second[static_cast<u32>(value)] = true;
            }
        }
        return t;
    }();
    const u32 d = static_cast<u32>(data_fmt), n = static_cast<u32>(num_fmt);
    return d < 256 && n < 256 && tables.first[d] && tables.second[n];
}
} // namespace

bool Rasterizer::FilterDraw() {
    const auto& regs = Regs();
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::EliminateFastClear) {
        // Clears the render target if FCE is launched before any draws
        EliminateFastClear();
        return false;
    }
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::FmaskDecompress) {
        // TODO: check for a valid MRT1 to promote the draw to the resolve pass.
        LOG_TRACE(Render_Vulkan, "FMask decompression pass skipped");
        ScopedMarkerInsert("FmaskDecompress");
        return false;
    }
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Resolve) {
        LOG_TRACE(Render_Vulkan, "Resolve pass");
        Resolve();
        return false;
    }
    if (regs.primitive_type == AmdGpu::PrimitiveType::None) {
        LOG_TRACE(Render_Vulkan, "Primitive type 'None' skipped");
        ScopedMarkerInsert("PrimitiveTypeNone");
        return false;
    }

    const bool cb_disabled =
        regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable;
    const auto depth_copy =
        regs.depth_render_override.force_z_dirty && regs.depth_render_override.force_z_valid &&
        regs.depth_buffer.DepthValid() && regs.depth_buffer.DepthWriteValid() &&
        regs.depth_buffer.DepthAddress() != regs.depth_buffer.DepthWriteAddress();
    const auto stencil_copy =
        regs.depth_render_override.force_stencil_dirty &&
        regs.depth_render_override.force_stencil_valid && regs.depth_buffer.StencilValid() &&
        regs.depth_buffer.StencilWriteValid() &&
        regs.depth_buffer.StencilAddress() != regs.depth_buffer.StencilWriteAddress();
    if (cb_disabled && (depth_copy || stencil_copy)) {
        // Games may disable color buffer and enable force depth/stencil dirty and valid to
        // do a copy from one depth-stencil surface to another, without a pixel shader.
        // We need to detect this case and perform the copy, otherwise it will have no effect.
        LOG_TRACE(Render_Vulkan, "Performing depth-stencil override copy");
        DepthStencilCopy(depth_copy, stencil_copy);
        return false;
    }

    return true;
}

template <typename... Parts>
VideoCore::ImageId Rasterizer::FindTargetMemoized(VideoCore::TextureCache::ImageDesc& desc,
                                                  LastTarget& last, auto&& make_desc,
                                                  const Parts&... parts) {
    static_assert((sizeof(Parts) + ...) <= 256, "target memo key too large");
    std::array<u8, 256> key{};
    u32 key_size = 0;
    const auto append = [&](const auto& part) {
        std::memcpy(key.data() + key_size, &part, sizeof(part));
        key_size += sizeof(part);
    };
    (append(parts), ...);
    const u64 generation = texture_cache.RegistryGeneration();
    const bool memo_enabled = !BbToggle::Disabled(BbToggle::TextureBindingMemo);
    if (memo_enabled && last.generation == generation && last.key_size == key_size &&
        std::memcmp(last.key.data(), key.data(), key_size) == 0) {
        texture_cache.MarkFound(last.image_id);
        return last.image_id;
    }
    const auto remember = [&](VideoCore::ImageId image_id) {
        last.key = key;
        last.key_size = key_size;
        last.generation = generation;
        last.image_id = image_id;
    };
    u64 hash = 0xCBF29CE484222325ull;
    for (u32 i = 0; i < key_size; i += 8) {
        u64 word;
        std::memcpy(&word, key.data() + i, 8);
        hash = (hash ^ word) * 0x100000001B3ull;
        hash ^= hash >> 29;
    }
    auto& memo = target_memo[hash % target_memo.size()];
    if (memo.generation == generation && memo.key_size == key_size &&
        std::memcmp(memo.key.data(), key.data(), key_size) == 0 && memo_enabled) {
        desc = memo.desc;
        texture_cache.MarkFound(memo.image_id);
        remember(memo.image_id);
        return memo.image_id;
    }
    make_desc();
    const VideoCore::ImageId image_id = texture_cache.FindImage(desc);
    if (generation == texture_cache.RegistryGeneration()) {
        memo.key = key;
        memo.key_size = key_size;
        memo.generation = generation;
        memo.image_id = image_id;
        memo.desc = desc;
        remember(image_id);
    } else {
        last.generation = ~0ULL;
    }
    return image_id;
}

void Rasterizer::PrepareRenderState(const GraphicsPipeline* pipeline) {
    // Prefetch render targets to handle overlaps with bound textures (e.g. mipgen)
    const auto& key = pipeline->GetGraphicsKey();
    const auto& regs = Regs();
    if (regs.color_control.degamma_enable) {
        LOG_WARNING(Render_Vulkan, "Color buffers require gamma correction");
    }

    const bool skip_cb_binding =
        regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable;
    for (s32 cb = 0; cb < std::bit_width(key.mrt_mask); ++cb) {
        auto& [image_id, desc] = cb_descs[cb];
        const auto& col_buf = regs.color_buffers[cb];
        const u32 target_mask = regs.color_target_mask.GetMask(cb);
        if (skip_cb_binding || !col_buf || !target_mask || (key.mrt_mask & (1 << cb)) == 0) {
            image_id = {};
            continue;
        }
        const auto& hint = CbExtent(cb);
        const u32 tag = 1;
        image_id = bound_images.emplace_back(FindTargetMemoized(
            desc, last_targets[cb], [&] { std::construct_at(&desc, col_buf, hint); }, tag,
            col_buf, hint));
        auto& image = texture_cache.GetImage(image_id);
        image.binding.is_target = 1u;
    }

    if ((regs.depth_control.depth_enable && regs.depth_buffer.DepthValid()) ||
        (regs.depth_control.stencil_enable && regs.depth_buffer.StencilValid())) {
        const auto htile_address = regs.depth_htile_data_base.GetAddress();
        const auto& hint = DbExtent();
        auto& [image_id, desc] = db_desc;
        const u32 tag = 2;
        image_id = bound_images.emplace_back(FindTargetMemoized(
            desc, last_targets[AmdGpu::NUM_COLOR_BUFFERS],
            [&] {
                std::construct_at(&desc, regs.depth_buffer, regs.depth_view, regs.depth_control,
                                  htile_address, hint);
            },
            tag, regs.depth_buffer, regs.depth_view, regs.depth_control, htile_address, hint));
        auto& image = texture_cache.GetImage(image_id);
        image.binding.is_target = 1u;
    } else {
        db_desc.first = {};
    }
    // bbport: the G-buffer pass (5+ color targets) holds the scene depth, and its constants the
    // main camera (shadow passes bind the same layout with the light's camera).
    gbuffer_draw = camera_motion->Enabled() && std::popcount(key.mrt_mask) >= 5 && db_desc.first;
    if (gbuffer_draw) {
        camera_motion->OnGBufferPass(db_desc.first);
    } else if (camera_motion->VelocityMode() && db_desc.first && !camera_motion->Depth()) {
        // Uncharted: no G-buffer of 5 targets. The frame's first pass at the display size that
        // is depth-only (U1's prepass) or draws RGBA16F color (U2's first scene pass) holds the
        // scene depth.
        const auto& depth = texture_cache.GetImage(db_desc.first);
        // The game's render size: 1920x1080, or BB_GAME_RES (src/runtime_display.c).
        static const auto game_size = [] {
            unsigned w = 1920, h = 1080;
            if (const char* res = std::getenv("BB_GAME_RES")) {
                unsigned pw = 0, ph = 0;
                if (std::sscanf(res, "%ux%u", &pw, &ph) == 2 && pw >= 640 && ph >= 360) {
                    w = pw & ~1u;
                    h = ph & ~1u;
                }
            }
            return std::pair<u32, u32>{w, h};
        }();
        const u32 game_w = game_size.first, game_h = game_size.second;
        bool scene_pass = !cb_descs[0].first;
        if (cb_descs[0].first) {
            const auto& color = texture_cache.GetImage(cb_descs[0].first);
            scene_pass = color.info.pixel_format == vk::Format::eR16G16B16A16Sfloat &&
                         color.info.size.width == game_w && color.info.size.height == game_h;
        }
        if (scene_pass && depth.info.size.width == game_w && depth.info.size.height == game_h &&
            (depth.info.pixel_format == vk::Format::eD32SfloatS8Uint ||
             depth.info.pixel_format == vk::Format::eD32Sfloat)) {
            camera_motion->OnGBufferPass(db_desc.first);
        }
    }
    if (upscaler->Enabled() && cb_descs[0].first) {
        upscaler->OnColorTarget(cb_descs[0].first);
    }
    // bbport: scene color: a full-size RGBA16F target drawn with the scene depth.
    if (upscaler->Enabled() && db_desc.first && db_desc.first == camera_motion->Depth() &&
        cb_descs[0].first && std::popcount(key.mrt_mask) <= 2) {
        const auto& color = texture_cache.GetImage(cb_descs[0].first);
        const auto& depth = texture_cache.GetImage(db_desc.first);
        if (color.info.pixel_format == vk::Format::eR16G16B16A16Sfloat &&
            color.info.size.width == depth.info.size.width &&
            color.info.size.height == depth.info.size.height) {
            upscaler->OnSceneColor(cb_descs[0].first);
            // Blended geometry without depth writes (not full-screen passes): transparents and
            // effects start. Blended layers writing depth (decals, wet/blood ground) are
            // surfaces and stay in the history.
            if (regs.blend_control[0].enable && !regs.color_buffers[0].info.blend_bypass &&
                !regs.depth_control.depth_write_enable &&
                (regs.num_indices > 6 || regs.num_instances.NumInstances() > 1)) {
                upscaler->OnBlendedSceneDraw();
            } else if (regs.num_indices <= 6 && regs.num_instances.NumInstances() <= 1) {
                // A full-screen pass over the scene (the fog composite): the transparents are in.
                upscaler->OnSceneComposite();
            }
        }
    }
}

static std::pair<u32, u32> GetDrawOffsets(
    const AmdGpu::Regs& regs, const Shader::Info& info,
    const std::optional<Shader::Gcn::FetchShaderData>& fetch_shader) {
    u32 vertex_offset = regs.index_offset;
    u32 instance_offset = 0;
    if (fetch_shader) {
        if (vertex_offset == 0 && fetch_shader->vertex_offset_sgpr != -1) {
            vertex_offset = info.UserData()[fetch_shader->vertex_offset_sgpr];
        }
        if (fetch_shader->instance_offset_sgpr != -1) {
            instance_offset = info.UserData()[fetch_shader->instance_offset_sgpr];
        }
    }
    return {vertex_offset, instance_offset};
}

void Rasterizer::EliminateFastClear() {
    auto& col_buf = Regs().color_buffers[0];
    if (!col_buf || !col_buf.info.fast_clear) {
        return;
    }
    VideoCore::TextureCache::ImageDesc desc(col_buf, CbExtent(0));
    const auto image_id = texture_cache.FindImage(desc);
    const auto& image_view = texture_cache.FindRenderTarget(image_id, desc);
    if (!texture_cache.IsMetaCleared(col_buf.CmaskAddress(), col_buf.view.slice_start)) {
        return;
    }
    for (u32 slice = col_buf.view.slice_start; slice <= col_buf.view.slice_max; ++slice) {
        texture_cache.TouchMeta(col_buf.CmaskAddress(), slice, false);
    }
    auto& image = texture_cache.GetImage(image_id);
    const auto clear_value = LiverpoolToVK::ColorBufferClearValue(col_buf);

    ScopeMarkerBegin(fmt::format("EliminateFastClear:MRT={:#x}:M={:#x}", col_buf.Address(),
                                 col_buf.CmaskAddress()));
    runtime.ClearImage(&image, desc.view_info.range, clear_value);
    ScopeMarkerEnd();
}

// bbport: two-stage draw pipeline (vk_draw_pipe.h). Packet layout, 8-byte aligned parts:
// DrawPacket, u16 block indices, u32 block words (RegDirty::BlockWords each), then per stage a
// PacketStage with its user data and flattened user data, then (verification) the full file.
namespace {
enum class PacketKind : u32 { Draw, Task, Dispatch, Special, Indirect, IndirectDispatch };
struct TaskPacket {
    PacketKind kind;
    u32 size;
    Rasterizer::OrderedTask task;
};
struct DrawPacket {
    PacketKind kind;
    const Pipeline* pipeline;
    const PreparedDraw* prepared;
    u32 index_offset;
    u8 is_indexed;
    u8 regs_reset;
    u16 num_blocks;
    u32 num_stages;
    u32 verify;
    std::array<AmdGpu::CbDbExtent, AmdGpu::NUM_COLOR_BUFFERS> cb_extent;
    AmdGpu::CbDbExtent db_extent;
    u64 ring_end; ///< constant ring position after this packet's copies
};
struct PacketStage {
    const Shader::Info* info;
    VAddr pgm_base;
    u32 ud_size;
    u32 flat_size;
    u32 num_ring;
    u32 pad;
};
constexpr u32 AlignPacket(u32 size) {
    return (size + 7) & ~7u;
}
u32 VerifyInterval() {
    static const u32 interval = [] {
        const char* env = std::getenv("BB_PIPE_VERIFY");
        return env ? static_cast<u32>(std::strtoul(env, nullptr, 10)) : 0u;
    }();
    return interval;
}
} // namespace

bool Rasterizer::DrawPipeWanted() {
    const char* env = std::getenv("BB_DRAW_PIPE");
    if (env && env[0]) {
        return env[0] == '1';
    }
    // Stage B spins while draws flow. Measured ahead with 16 threads (+19%) and with 4 cores /
    // 8 threads (taskset, Steam Deck-like: +18%).
    return BbThreads::Available() >= 8;
}

bool Rasterizer::UseDrawPipe() const {
    return draw_pipe && !host_markers_enabled && !BbToggle::Disabled(BbToggle::DrawPipeline);
}

bool Rasterizer::OnStageA() const {
#ifdef _WIN32
    // bbport (Windows): libc++ compares std::thread::id through winpthreads' pthread_equal,
    // which asks the kernel (GetThreadId) for both threads: two system calls per check, many
    // per draw. The numeric thread id comes from the TEB.
    return static_cast<u32>(gettid()) == liverpool->GetGpuCommandProcessorThreadId();
#else
    return std::this_thread::get_id() == liverpool->GetGpuCommandProcessorThread();
#endif
}

namespace {
/// Stage A: cycles waited per drain site (BB_FRAME_STATS), keyed by function name and line.
std::unordered_map<const char*, std::unordered_map<u32, u64>> drain_sites;
} // namespace

void Rasterizer::TimedHostWait(bool deferred_signals, u32 line, const char* function) {
    deferred_signals ? scheduler.WaitDeferredSignals(line, function)
                     : scheduler.WaitHostCopies(line, function);
}

void Rasterizer::DrainDrawPipe(u32 reason, u32 line, const char* function) {
    if (!draw_pipe || !OnStageA()) {
        return;
    }
    static const bool stats = std::getenv("BB_FRAME_STATS") != nullptr;
    if (!stats) {
        draw_pipe->Drain(reason);
        return;
    }
    const u64 before = draw_pipe->drain_cycles;
    draw_pipe->Drain(reason);
    if (const u64 waited = draw_pipe->drain_cycles - before) {
        drain_sites[function][line] += waited;
    }
}

bool Rasterizer::IsGpuSideThread() const {
    return OnStageA() || DrawPipe::OnStageB();
}

bool Rasterizer::IsGpuSideThreadId(u32 tid) const {
    // The userfaultfd thread handles the fault while the faulting thread waits: without locks
    // only if that thread owns the caches. The GPU command thread does not while the draw
    // recording thread may be running, so its faults take the locked path of guest threads.
    if (draw_pipe) {
        return tid == draw_pipe->StageBThreadId();
    }
    return tid == liverpool->GetGpuCommandProcessorThreadId();
}

void Rasterizer::NotePendingGpuWrite(VAddr address, u64 size) {
    if (!draw_pipe || !size) {
        return;
    }
    // Draws write the same buffers over and over: an entry for the range only moves on.
    // bbport (Mevlock, U2 chapter 1 train flash): Head() is where the packet being prepared
    // starts, and Reached(Head()) holds as soon as the packet before it has run. A write noted by
    // PostDraw before its packet is committed (a draw's or dispatch's written resources) counted
    // as done while that packet had not run: a copy shader the recording thread runs on the CPU
    // wrote a material constant after stage A had walked the resource tables holding it into a
    // later draw, and the train's platform flashed white for a frame. One past the start: done
    // once this packet has run. BB_PENDING_NOTE_FIX=0: as before.
    static const bool note_fix = [] {
        const char* env = std::getenv("BB_PENDING_NOTE_FIX");
        return !(env && env[0] == '0');
    }();
    const u64 position = draw_pipe->Head() + (note_fix && notes_before_commit ? 1 : 0);
    const VAddr end = address + size;
    for (auto& write : pending_writes) {
        if (address <= write.end && write.begin <= end) {
            write.begin = std::min(write.begin, address);
            write.end = std::max(write.end, end);
            write.position = position;
            pending_min = std::min(pending_min, address);
            pending_max = std::max(pending_max, end);
            return;
        }
    }
    pending_writes.push_back({address, end, position});
    pending_min = std::min(pending_min, address);
    pending_max = std::max(pending_max, end);
}

bool Rasterizer::PendingWriteOverlaps(VAddr address, u64 size) {
    if (pending_writes.empty() || address >= pending_max || address + size <= pending_min) {
        return false;
    }
    // Now and then drop entries whose writes the recording thread has done: the bounds shrink.
    if ((++pending_checks & 63) == 0) {
        std::erase_if(pending_writes, [&](const PendingWrite& write) {
            return draw_pipe->Reached(write.position);
        });
        pending_min = ~VAddr{0};
        pending_max = 0;
        for (const auto& write : pending_writes) {
            pending_min = std::min(pending_min, write.begin);
            pending_max = std::max(pending_max, write.end);
        }
    }
    const VAddr end = address + size;
    for (const auto& write : pending_writes) {
        if (address < write.end && write.begin < end && !draw_pipe->Reached(write.position)) {
            return true;
        }
    }
    return false;
}

void Rasterizer::CollectRingBindings(const Shader::Info& stage, const PreparedDraw* prepared,
                           boost::container::static_vector<RingBinding, Shader::NUM_BUFFERS>& out) {
    const PreparedStage* prepared_stage = nullptr;
    if (prepared && !BbToggle::Disabled(BbToggle::PreparedResources)) {
        for (u32 i = 0; i < prepared->num_stages; ++i) {
            const auto& candidate = prepared->stages[i];
            if (&candidate.program->info == &stage &&
                candidate.num_buffers == stage.buffers.size()) {
                prepared_stage = &candidate;
                break;
            }
        }
    }
    const u64 alignment = std::max<u64>(instance.StorageMinAlignment(),
                                        instance.UniformMinAlignment());
    const auto copy = [&](u32 index, const void* source, VAddr address, u64 size) {
        const auto offset = constant_ring->Allocate(size, alignment);
        if (!offset) {
            return;
        }
        u8* dst = constant_ring->Data(*offset);
        if (source) {
            std::memcpy(dst, source, size);
        } else {
            memory->CopySparseMemory(address, dst, size);
        }
        constant_ring->Flush(*offset, size);
        out.push_back({index, static_cast<u32>(size), *offset, address});
    };
    for (u32 index = 0; index < stage.buffers.size(); ++index) {
        const auto& desc = stage.buffers[index];
        if (desc.IsSpecial()) {
            if (desc.buffer_type == Shader::BufferType::Flatbuf &&
                !stage.flattened_ud_buf.empty()) {
                copy(index, stage.flattened_ud_buf.data(), 0,
                     stage.flattened_ud_buf.size() * sizeof(u32));
            }
            continue;
        }
        const auto vsharp = prepared_stage ? prepared_stage->buffer_sharps[index]
                                           : desc.GetSharp(stage);
        const VAddr address = vsharp.base_address;
        if (address == 0 || vsharp.GetSize() == 0) {
            continue;
        }
        const u64 size = memory->ClampRangeSize(address, vsharp.GetSize());
        if (desc.is_written) {
            NotePendingGpuWrite(address, size);
            continue;
        }
        // The stream path of BufferCache::ObtainBuffer, taken here: small, read-only, not
        // written by the GPU (now or by work still queued for the recording thread).
        if (size == 0 || size > VideoCore::BufferCache::STREAM_THRESHOLD ||
            buffer_cache.IsRegionGpuModified(address, size) || PendingWriteOverlaps(address, size)) {
            continue;
        }
        copy(index, nullptr, address, size);
    }
}

void Rasterizer::PostDraw(const Pipeline* pipeline, const PreparedDraw* used_prepared,
                          bool is_indexed, u32 index_offset, const AmdGpu::ComputeProgram* cs,
                          const IndirectDraw* indirect) {
    auto& dirty = liverpool->pipe_dirty;
    if (!pipe_synced) {
        // Stage B has not run yet: its register copy starts as this one.
        pipe_regs = liverpool->regs;
        dirty.Clear();
        pipe_synced = true;
    }
    std::array<u16, AmdGpu::RegDirty::NumBlocks> blocks;
    u32 num_blocks = 0;
    dirty.ForEachBlock([&](u32 block) { blocks[num_blocks++] = static_cast<u16>(block); });
    const auto stages =
        pipeline ? pipeline->GetStages() : std::span<const Shader::Info* const>{};
    // Constants: copied here into the ring, the recording thread only binds them.
    thread_local std::array<boost::container::static_vector<RingBinding, Shader::NUM_BUFFERS>,
                            Shader::MaxStageTypes>
        rings;
    u32 num_stages = 0;
    u32 size = sizeof(DrawPacket) + AlignPacket(num_blocks * sizeof(u16)) +
               num_blocks * AmdGpu::RegDirty::BlockWords * sizeof(u32);
    notes_before_commit = true;
    for (const auto* stage : stages) {
        if (stage) {
            auto& ring = rings[num_stages];
            ring.clear();
            if (constant_ring && !BbToggle::Disabled(BbToggle::ConstantRing)) {
                CollectRingBindings(*stage, used_prepared, ring);
            }
            ++num_stages;
            size += sizeof(PacketStage) +
                    AlignPacket(u32(stage->user_data.size() + stage->flattened_ud_buf.size()) *
                                sizeof(u32)) +
                    u32(ring.size() * sizeof(RingBinding));
        }
    }
    if (cs) {
        size += AlignPacket(sizeof(AmdGpu::ComputeProgram));
    }
    if (indirect) {
        size += AlignPacket(sizeof(IndirectDraw));
    }
    const u32 interval = VerifyInterval();
    const bool verify = interval && (draw_pipe->packets % interval) == 0;
    if (verify) {
        size += sizeof(AmdGpu::Regs);
    }

    u8* out = draw_pipe->Begin(size);
    u8* const start = out;
    auto& packet = *reinterpret_cast<DrawPacket*>(out);
    packet.kind = cs         ? (indirect ? PacketKind::IndirectDispatch : PacketKind::Dispatch)
                  : indirect ? PacketKind::Indirect
                  : pipeline ? PacketKind::Draw
                             : PacketKind::Special;
    packet.pipeline = pipeline;
    packet.prepared = used_prepared;
    packet.index_offset = index_offset;
    packet.is_indexed = is_indexed;
    packet.regs_reset = dirty.reset;
    packet.num_blocks = static_cast<u16>(num_blocks);
    packet.num_stages = num_stages;
    packet.verify = verify;
    packet.cb_extent = liverpool->last_cb_extent;
    packet.db_extent = liverpool->last_db_extent;
    packet.ring_end = constant_ring ? constant_ring->Position() : 0;
    out += sizeof(DrawPacket);
    std::memcpy(out, blocks.data(), num_blocks * sizeof(u16));
    out += AlignPacket(num_blocks * sizeof(u16));
    for (u32 i = 0; i < num_blocks; ++i) {
        std::memcpy(out,
                    liverpool->regs.reg_array.data() + blocks[i] * AmdGpu::RegDirty::BlockWords,
                    AmdGpu::RegDirty::BlockWords * sizeof(u32));
        out += AmdGpu::RegDirty::BlockWords * sizeof(u32);
    }
    u32 stage_index = 0;
    for (const auto* stage : stages) {
        if (!stage) {
            continue;
        }
        const auto& ring = rings[stage_index++];
        auto& header = *reinterpret_cast<PacketStage*>(out);
        header = {stage,
                  stage->pgm_base,
                  static_cast<u32>(stage->user_data.size()),
                  static_cast<u32>(stage->flattened_ud_buf.size()),
                  static_cast<u32>(ring.size()),
                  0};
        out += sizeof(PacketStage);
        std::memcpy(out, ring.data(), ring.size() * sizeof(RingBinding));
        out += ring.size() * sizeof(RingBinding);
        std::memcpy(out, stage->user_data.data(), stage->user_data.size_bytes());
        std::memcpy(out + stage->user_data.size_bytes(), stage->flattened_ud_buf.data(),
                    stage->flattened_ud_buf.size() * sizeof(u32));
        if (ConstCheckHash() && u32(stage->pgm_hash) == ConstCheckHash()) {
            ConstSnapshot snapshot{
                {stage->user_data.begin(), stage->user_data.end()},
                stage->flattened_ud_buf,
                stage->srt_info.walker_func,
                {}};
            for (const auto& binding : ring) {
                if (binding.address && binding.size &&
                    memory->IsValidGpuMapping(binding.address, binding.size)) {
                    const auto* bytes = reinterpret_cast<const u8*>(binding.address);
                    snapshot.rings.emplace_back(binding.address,
                                                std::vector<u8>(bytes, bytes + binding.size));
                }
            }
            std::scoped_lock lk{const_mutex};
            const_pending.push_back(std::move(snapshot));
        }
        out += AlignPacket(u32(stage->user_data.size() + stage->flattened_ud_buf.size()) *
                           sizeof(u32));
    }
    if (cs) {
        std::memcpy(out, cs, sizeof(AmdGpu::ComputeProgram));
        out += AlignPacket(sizeof(AmdGpu::ComputeProgram));
    }
    if (indirect) {
        std::memcpy(out, indirect, sizeof(IndirectDraw));
        out += AlignPacket(sizeof(IndirectDraw));
    }
    if (verify) {
        std::memcpy(out, &liverpool->regs, sizeof(AmdGpu::Regs));
        out += sizeof(AmdGpu::Regs);
    }
    dirty.Clear();
    draw_pipe->Commit(static_cast<u32>(out - start));
    notes_before_commit = false;
    PrintPipeStats();
}

void Rasterizer::RetireSubmission() {
    if (!draw_pipe || !OnStageA()) {
        return;
    }
    while (!pipe_keepalive.empty() && draw_pipe->Reached(pipe_keepalive.front().first)) {
        pipe_keepalive.pop_front();
    }
    if (!draw_pipe->Idle()) {
        pipe_keepalive.emplace_back(draw_pipe->Head(), draw_prep->KeepCurrent());
    }
}

bool Rasterizer::RunInOrder(OrderedTask task, const void* data, u32 size, u64 toggle) {
    if (!UseDrawPipe() || BbToggle::Disabled(toggle)) {
        DrainDrawPipe(DrawPipe::ReasonRasterizer);
        task(*this, static_cast<const u8*>(data));
        return false;
    }
    const u32 total = sizeof(TaskPacket) + AlignPacket(size);
    u8* out = draw_pipe->Begin(total);
    *reinterpret_cast<TaskPacket*>(out) = {PacketKind::Task, size, task};
    std::memcpy(out + sizeof(TaskPacket), data, size);
    draw_pipe->Commit(total);
    return true;
}

void Rasterizer::RunDrawPacket(void* context, const u8* data, u32 size) {
    auto& self = *static_cast<Rasterizer*>(context);
    if (*reinterpret_cast<const PacketKind*>(data) == PacketKind::Task) {
        const auto& task = *reinterpret_cast<const TaskPacket*>(data);
        task.task(self, data + sizeof(TaskPacket));
        return;
    }
    const auto& packet = *reinterpret_cast<const DrawPacket*>(data);
    // A draw binds its resources (vertex buffers, descriptors) into the command buffer before its
    // render pass: the chain closes first, or those bindings stay in the chain's command buffer
    // and the draw reads garbage addresses (device lost picking up a treasure, U1, 2026-11-10).
    if (packet.kind != PacketKind::Dispatch && packet.kind != PacketKind::IndirectDispatch &&
        self.scheduler.ChainOpen()) [[unlikely]] {
        self.scheduler.CloseChain(Vulkan::Scheduler::ChainCloseDraw);
    }
    const u8* in = data + sizeof(DrawPacket);
    const auto* blocks = reinterpret_cast<const u16*>(in);
    in += AlignPacket(packet.num_blocks * sizeof(u16));
    auto& regs = self.pipe_regs;
    if (packet.regs_reset) {
        regs.SetDefaults();
    }
    for (u32 i = 0; i < packet.num_blocks; ++i) {
        std::memcpy(regs.reg_array.data() + blocks[i] * AmdGpu::RegDirty::BlockWords, in,
                    AmdGpu::RegDirty::BlockWords * sizeof(u32));
        in += AmdGpu::RegDirty::BlockWords * sizeof(u32);
    }
    ASSERT(packet.num_stages <= Shader::Info::MaxUdSnapshots);
    for (u32 i = 0; i < packet.num_stages; ++i) {
        const auto& stage = *reinterpret_cast<const PacketStage*>(in);
        in += sizeof(PacketStage);
        self.ring_stages[i] = {stage.info, reinterpret_cast<const RingBinding*>(in),
                               stage.num_ring};
        in += stage.num_ring * sizeof(RingBinding);
        const auto* words = reinterpret_cast<const u32*>(in);
        Shader::Info::ud_snapshots[i] = {stage.info, words, stage.ud_size, words + stage.ud_size,
                                         stage.flat_size, stage.pgm_base};
        in += AlignPacket((stage.ud_size + stage.flat_size) * sizeof(u32));
    }
    Shader::Info::num_ud_snapshots = packet.num_stages;
    self.num_ring_stages = packet.num_stages;
    const AmdGpu::ComputeProgram* cs = nullptr;
    if (packet.kind == PacketKind::Dispatch || packet.kind == PacketKind::IndirectDispatch) {
        cs = reinterpret_cast<const AmdGpu::ComputeProgram*>(in);
        in += AlignPacket(sizeof(AmdGpu::ComputeProgram));
    }
    const IndirectDraw* indirect = nullptr;
    if (packet.kind == PacketKind::Indirect || packet.kind == PacketKind::IndirectDispatch) {
        indirect = reinterpret_cast<const IndirectDraw*>(in);
        in += AlignPacket(sizeof(IndirectDraw));
    }
    if (packet.verify) {
        // The resource tables the GPU thread walked must read the same now: else a write
        // still queued here (WriteData, DMA) changed them after that thread read them.
        static u32 flat_reports = 0;
        for (u32 i = 0; i < packet.num_stages && flat_reports < 32; ++i) {
            const auto& snapshot = Shader::Info::ud_snapshots[i];
            const auto& srt = snapshot.info->srt_info;
            // Stages the pipeline selection did not refresh (no user data) keep their tables.
            if (!srt.walker_func || snapshot.flat_size == 0 || snapshot.user_data_size == 0) {
                continue;
            }
            std::vector<u32> flat(snapshot.flat_size);
            std::memcpy(flat.data(), snapshot.user_data,
                        std::min(snapshot.user_data_size, snapshot.flat_size) * sizeof(u32));
            // Pointers in the tables may be stale by now: a fault only skips the check.
            sigjmp_buf recover;
            if (sigsetjmp(recover, 0)) {
                runtime_fault_recover = nullptr;
                continue;
            }
            runtime_fault_recover = &recover;
            srt.walker_func(snapshot.user_data, flat.data());
            runtime_fault_recover = nullptr;
            if (std::memcmp(flat.data(), snapshot.flat, snapshot.flat_size * sizeof(u32)) != 0) {
                u32 first = 0, count = 0;
                for (u32 w = 0; w < snapshot.flat_size; ++w) {
                    if (flat[w] != snapshot.flat[w]) {
                        first = count++ ? first : w;
                    }
                }
                std::printf("Draw pipe: resource tables of shader %016llx changed after the GPU "
                            "thread read them (%u of %u words, first %u: %#x -> %#x, user data "
                            "%u words)\n",
                            static_cast<unsigned long long>(snapshot.info->pgm_hash), count,
                            snapshot.flat_size, first, snapshot.flat[first], flat[first],
                            snapshot.user_data_size);
                ++flat_reports;
            }
        }
        const auto* live = reinterpret_cast<const AmdGpu::Regs*>(in);
        in += sizeof(AmdGpu::Regs);
        static u32 reports = 0;
        for (u32 block = 0; block < AmdGpu::RegDirty::NumBlocks && reports < 32; ++block) {
            const u32 at = block * AmdGpu::RegDirty::BlockWords;
            if (std::memcmp(regs.reg_array.data() + at, live->reg_array.data() + at,
                            AmdGpu::RegDirty::BlockWords * sizeof(u32)) != 0) {
                for (u32 w = at; w < at + AmdGpu::RegDirty::BlockWords; ++w) {
                    if (regs.reg_array[w] != live->reg_array[w]) {
                        std::printf("Draw pipe: register copy differs at word %#x (%#x vs %#x)\n",
                                    w, regs.reg_array[w], live->reg_array[w]);
                        ++reports;
                        break;
                    }
                }
            }
        }
    }
    ASSERT(static_cast<u32>(in - data) == size);
    stage_regs = &regs;
    self.pipe_cb_extent = packet.cb_extent;
    self.pipe_db_extent = packet.db_extent;
    if (packet.kind == PacketKind::Special) {
        // A draw FilterDraw handles (fast clear elimination, resolve, depth copy, skip).
        FrameCapture::Poll();
        self.scheduler.PopPendingOperations();
        self.FilterDraw();
    } else if (cs) {
        stage_cs = cs;
        const auto* pipeline = static_cast<const ComputePipeline*>(packet.pipeline);
        if (indirect) {
            self.DispatchIndirectRecord(pipeline, indirect->args, indirect->stride);
        } else {
            self.DispatchRecord(pipeline);
        }
        stage_cs = nullptr;
    } else if (indirect) {
        self.DrawIndirectRecord(static_cast<const GraphicsPipeline*>(packet.pipeline),
                                packet.is_indexed, *indirect);
    } else {
        self.DrawRecord(static_cast<const GraphicsPipeline*>(packet.pipeline), packet.prepared,
                        packet.is_indexed, packet.index_offset);
    }
    Shader::Info::num_ud_snapshots = 0;
    self.num_ring_stages = 0;
    if (self.constant_ring) {
        self.constant_ring->Stamp(packet.ring_end);
    }
}

void Rasterizer::PrintPipeStats() {
    static const bool stats = std::getenv("BB_FRAME_STATS") != nullptr;
    if (!stats || (draw_pipe->packets & 1023) != 0) {
        return;
    }
    static auto window = std::chrono::steady_clock::now();
    static u64 last_packets = 0, last_drains = 0, last_drain_cycles = 0, last_busy = 0;
    static u64 last_tsc = __rdtsc();
    const auto now = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(now - window).count();
    if (seconds < 5.0) {
        return;
    }
    const u64 tsc = __rdtsc();
    const double cycles = double(tsc - last_tsc);
    const u64 busy = draw_pipe->busy_cycles.load(std::memory_order_relaxed);
    std::printf("Draw pipe: %.0f draws/s pipelined, %.0f drains/s that waited, stage A waited "
                "%.1f%%, stage B busy %.1f%%\n",
                (draw_pipe->packets - last_packets) / seconds,
                (draw_pipe->drains - last_drains) / seconds,
                100.0 * (draw_pipe->drain_cycles - last_drain_cycles) / cycles,
                100.0 * (busy - last_busy) / cycles);
    std::printf("  drains by reason/s:");
    for (u32 r = 0; r < DrawPipe::NumReasons; ++r) {
        if (const u64 n = draw_pipe->drains_by_reason[r]) {
            static constexpr const char* names[] = {"ConstRam", "commands", "compute",
                                                    "submission end", "draw", "rasterizer"};
            const double share = 100.0 * draw_pipe->cycles_by_reason[r] / cycles;
            draw_pipe->cycles_by_reason[r] = 0;
            if (r < 256) {
                std::printf(" %s=%.0f (%.1f%%)",
                            magic_enum::enum_name(AmdGpu::PM4ItOpcode(r)).data(), n / seconds,
                            share);
            } else {
                std::printf(" %s=%.0f (%.1f%%)", names[r - 256], n / seconds, share);
            }
        }
    }
    std::printf("\n  stage A waits over 0.5%%:");
    for (const auto& [function, lines] : drain_sites) {
        for (const auto& [line, waited] : lines) {
            if (waited * 200 > cycles) {
                std::printf(" %s:%u %.1f%%", function, line, 100.0 * waited / cycles);
            }
        }
    }
    std::printf("\n  host copy waits over 0.5%% (signals: deferred fences):");
    for (const auto& [function, key, ns] : Scheduler::TakeHostWaitSites()) {
        const double share = 100.0 * double(ns) / (seconds * 1e9);
        if (share > 0.5) {
            std::printf(" %s:%u%s %.1f%%", function, key & 0x7fffffffu,
                        key >> 31 ? " signals" : "", share);
        }
    }
    std::printf("\n");
    drain_sites.clear();
    draw_pipe->drains_by_reason = {};
    window = now;
    last_tsc = tsc;
    last_packets = draw_pipe->packets;
    last_drains = draw_pipe->drains;
    last_drain_cycles = draw_pipe->drain_cycles;
    last_busy = busy;
}

bool Rasterizer::FilterDrawPasses() const {
    // FilterDraw's checks without its side effects: false when it would skip the draw or run
    // a pass of its own (fast clear elimination, resolve, depth/stencil copy).
    const auto& regs = Regs();
    using Mode = AmdGpu::ColorControl::OperationMode;
    const auto mode = regs.color_control.mode;
    if (mode == Mode::EliminateFastClear || mode == Mode::FmaskDecompress ||
        mode == Mode::Resolve || regs.primitive_type == AmdGpu::PrimitiveType::None) {
        return false;
    }
    const bool depth_copy =
        regs.depth_render_override.force_z_dirty && regs.depth_render_override.force_z_valid &&
        regs.depth_buffer.DepthValid() && regs.depth_buffer.DepthWriteValid() &&
        regs.depth_buffer.DepthAddress() != regs.depth_buffer.DepthWriteAddress();
    const bool stencil_copy =
        regs.depth_render_override.force_stencil_dirty &&
        regs.depth_render_override.force_stencil_valid && regs.depth_buffer.StencilValid() &&
        regs.depth_buffer.StencilWriteValid() &&
        regs.depth_buffer.StencilAddress() != regs.depth_buffer.StencilWriteAddress();
    return !(mode == Mode::Disable && (depth_copy || stencil_copy));
}

void Rasterizer::Draw(bool is_indexed, u32 index_offset, const PreparedDraw* prepared) {
    RENDERER_TRACE;
    MaybeSubmitEarly();
    BbStats::draws.fetch_add(1, std::memory_order_relaxed);

    // bbport: with the draw pipeline this thread only selects the pipeline and hands the draw
    // to the recording thread (DrawRecord there); draws FilterDraw handles itself run here.
    const bool pipelined = UseDrawPipe();
    if (pipelined && !FilterDrawPasses() &&
        !BbToggle::Disabled(BbToggle::PipelinedMemoryWrites)) {
        PostDraw(nullptr, nullptr, false, 0);
        return;
    }
    if (!pipelined || !FilterDrawPasses()) {
        DrainDrawPipe(DrawPipe::ReasonDraw);
        FrameCapture::Poll();
        scheduler.PopPendingOperations();
        if (!FilterDraw()) {
            return;
        }
    }
    const GraphicsPipeline* pipeline = pipeline_cache.GetGraphicsPipeline({}, prepared);
    const PreparedDraw* used_prepared = pipeline_cache.UsedPrepared();
    if (prepared) {
        draw_prep->Count(pipeline != nullptr &&
                         prepared->state.load(std::memory_order_acquire) == PreparedDraw::Ready &&
                         prepared->reg_checksum == liverpool->gfx_reg_checksum);
    }
    if (!pipeline) {
        return;
    }
    if (pipelined && FilterDrawPasses()) {
        PostDraw(pipeline, used_prepared, is_indexed, index_offset);
        return;
    }
    DrawRecord(pipeline, used_prepared, is_indexed, index_offset);
}

// bbport diagnosis: BB_STALE_CHECK=<hex low>:<hex high> ("1": U3's deformed vertex area
// 0x1100000000-0x1101000000). Each compute dispatch writing there records its output slot; the
// guest's flip starts a new frame. Draws whose vertex inputs there lie in no slot written since
// the last flip are printed (recording thread only: dispatches, draws and the flip run there in
// stream order).
namespace {
struct StaleTracker {
    VAddr low = 0, high = 0;
    struct Slot {
        VAddr start, end;
        u32 stride, cs_hash;
        VAddr input; ///< the dispatch's first input buffer (the mesh it deforms)
    };
    /// Draws: their first buffer outside the area (a fixed per-mesh stream) -> the input mesh of
    /// the slot they read, as first seen. A different pairing later is printed.
    std::unordered_map<VAddr, VAddr> pairing;
    u64 pair_changes = 0;
    std::vector<Slot> slots; ///< this frame's output slots
    u64 frames = 0, checked = 0, stale = 0, printed = 0;
    std::chrono::steady_clock::time_point window = std::chrono::steady_clock::now();
};
StaleTracker& Stale() {
    static StaleTracker tracker = [] {
        StaleTracker t;
        if (const char* env = std::getenv("BB_STALE_CHECK")) {
            if (env[0] == '1' && env[1] == 0) {
                t.low = 0x1100000000ull;
                t.high = 0x1101000000ull;
            } else {
                char* end;
                t.low = std::strtoull(env, &end, 16);
                t.high = *end == ':' ? std::strtoull(end + 1, nullptr, 16) : 0;
            }
        }
        return t;
    }();
    return tracker;
}
bool StaleCheckEnabled() {
    return Stale().high != 0;
}
/// One dispatch's output: the lowest written buffer and its size (the interleaved streams of a
/// slot start at +0, +0xc, +0x14).
void NoteComputeSlot(VAddr start, u64 size, u32 stride, u32 cs_hash, VAddr input) {
    auto& t = Stale();
    if (start >= t.high || start + size <= t.low) {
        return;
    }
    t.slots.push_back({start, start + size, stride, cs_hash, input});
}
void CheckStaleRead(VAddr address, u64 size, u32 vs_hash) {
    auto& t = Stale();
    if (address >= t.high || address + size <= t.low) {
        return;
    }
    ++t.checked;
    const bool found = std::ranges::any_of(t.slots, [address](const auto& slot) {
        return address >= slot.start && address < slot.end;
    });
    if (!found) {
        ++t.stale;
        if (t.printed++ < 300) {
            std::printf("Stale check: vs %08x reads %#llx (%llu bytes), in no output slot of frame "
                        "%llu (%zu slots)\n",
                        vs_hash, static_cast<unsigned long long>(address),
                        static_cast<unsigned long long>(size),
                        static_cast<unsigned long long>(t.frames), t.slots.size());
        }
    }
    const auto now = std::chrono::steady_clock::now();
    if (now - t.window >= std::chrono::seconds(5)) {
        std::printf("Stale check: %llu of %llu vertex reads in no slot of the current frame (5 s, "
                    "%llu frames)\n",
                    static_cast<unsigned long long>(t.stale),
                    static_cast<unsigned long long>(t.checked),
                    static_cast<unsigned long long>(t.frames));
        t.checked = t.stale = 0;
        t.window = now;
    }
}
} // namespace


void Rasterizer::CheckConstants() {
    if (!ConstCheckHash()) {
        return;
    }
    std::scoped_lock lk{const_mutex};
    for (const auto& snapshot : const_pending) {
        ++const_checked;
        std::vector<u32> flat(snapshot.flat.size());
        std::memcpy(flat.data(), snapshot.user_data.data(),
                    std::min(flat.size(), snapshot.user_data.size()) * sizeof(u32));
        if (snapshot.walker) {
            snapshot.walker(snapshot.user_data.data(), flat.data());
        }
        std::string changes;
        for (size_t i = 0; i < flat.size(); ++i) {
            if (flat[i] != snapshot.flat[i] && changes.size() < 300) {
                changes += fmt::format(" flat[{}] {:08x}->{:08x}", i, snapshot.flat[i], flat[i]);
            }
        }
        for (const auto& [address, bytes] : snapshot.rings) {
            if (memory->IsValidGpuMapping(address, bytes.size()) &&
                std::memcmp(reinterpret_cast<const void*>(address), bytes.data(), bytes.size())) {
                changes += fmt::format(" ring {:#x} ({} bytes)", address, bytes.size());
            }
        }
        if (!changes.empty()) {
            ++const_changed;
            if (const_printed++ < 300) {
                std::printf("Const check: shader %08x constants changed before the fence:%s\n",
                            ConstCheckHash(), changes.c_str());
            }
        }
    }
    const_pending.clear();
    static auto window = std::chrono::steady_clock::now();
    if (std::chrono::steady_clock::now() - window >= std::chrono::seconds(5)) {
        window = std::chrono::steady_clock::now();
        std::printf("Const check: %llu draws checked, %llu with changed constants\n",
                    static_cast<unsigned long long>(const_checked),
                    static_cast<unsigned long long>(const_changed));
    }
}

// bbport diagnosis: BB_FORCE_UPLOAD_VS=<vertex shader hash>[:index|:buffers]: that shader's
// draws upload their index data and/or read-only buffers from guest memory again (as
// BB_FORCE_VB_UPLOAD does for every draw).
static u32 ForceUploadVs(bool index) {
    static const std::pair<u32, int> setting = [] {
        const char* env = std::getenv("BB_FORCE_UPLOAD_VS");
        if (!env) {
            return std::pair<u32, int>{0, 0};
        }
        char* end;
        const u32 hash = static_cast<u32>(std::strtoull(env, &end, 16));
        const int kind = !std::strcmp(end, ":index") ? 1 : !std::strcmp(end, ":buffers") ? 2 : 3;
        return std::pair<u32, int>{hash, kind};
    }();
    return (setting.second & (index ? 1 : 2)) ? setting.first : 0;
}

// bbport diagnosis: BB_SHADER_DEBUG_FILE=<file>, re-read every 250 ms while the game runs, so a
// visual problem can be bisected without restarting: "skip <hash>,..." works like
// BB_SKIP_SHADERS, "trace <hash>" like BB_TRACE_SHADER (the next 8 draws after each change).
namespace {
struct LiveShaderDebug {
    static constexpr u32 MaxSkipped = 256;
    std::array<std::atomic<u64>, MaxSkipped> skipped{};
    std::atomic<u32> num_skipped{0};
    std::atomic<u64> trace{0};
    std::atomic<u32> trace_generation{0};
    // "jitter <hash>,...": full-screen passes of these pixel shaders get the upscaler's jitter.
    static constexpr u32 MaxJittered = 16;
    std::array<std::atomic<u64>, MaxJittered> jittered{};
    std::atomic<u32> num_jittered{0};
    std::atomic<s64> next_read_ns{0};
    std::mutex read_mutex;
};

const char* LiveShaderDebugFile() {
    static const char* path = std::getenv("BB_SHADER_DEBUG_FILE");
    return path;
}

LiveShaderDebug& LiveDebug() {
    static LiveShaderDebug state;
    const char* path = LiveShaderDebugFile();
    // Called for every draw (SkipShader): the clock is read once every 256 calls of a thread
    // (U1 chapter 2: QueryPerformanceCounter per draw was 1.6% of the draw recording thread).
    static thread_local u32 calls = 0;
    if (!path || (++calls & 255) != 1) {
        return state;
    }
    const s64 now = std::chrono::steady_clock::now().time_since_epoch().count();
    if (!path || now < state.next_read_ns.load(std::memory_order_relaxed) ||
        !state.read_mutex.try_lock()) {
        return state;
    }
    std::scoped_lock lk{std::adopt_lock, state.read_mutex};
    state.next_read_ns.store(now + 250'000'000, std::memory_order_relaxed);
    std::vector<u64> skip, jitter;
    u64 trace = 0;
    if (FILE* f = std::fopen(path, "r")) {
        char line[4096];
        while (std::fgets(line, sizeof(line), f)) {
            const bool is_skip = std::strncmp(line, "skip ", 5) == 0;
            const bool is_jitter = std::strncmp(line, "jitter ", 7) == 0;
            if (!is_skip && !is_jitter && std::strncmp(line, "trace ", 6) != 0) {
                continue;
            }
            for (const char* p = line + (is_skip ? 5 : is_jitter ? 7 : 6); *p;) {
                char* end;
                const u64 value = std::strtoull(p, &end, 16);
                if (end == p) {
                    break;
                }
                if (is_skip) {
                    skip.push_back(value);
                } else if (is_jitter) {
                    jitter.push_back(value);
                } else {
                    trace = value;
                }
                p = *end == ',' ? end + 1 : end;
            }
        }
        std::fclose(f);
    }
    const u32 count = std::min<u32>(u32(skip.size()), LiveShaderDebug::MaxSkipped);
    state.num_skipped.store(0, std::memory_order_release);
    for (u32 i = 0; i < count; ++i) {
        state.skipped[i].store(skip[i], std::memory_order_relaxed);
    }
    state.num_skipped.store(count, std::memory_order_release);
    const u32 jitter_count = std::min<u32>(u32(jitter.size()), LiveShaderDebug::MaxJittered);
    if (jitter_count != state.num_jittered.load(std::memory_order_relaxed)) {
        std::printf("Shader debug: jittering %u full-screen shaders\n", jitter_count);
    }
    state.num_jittered.store(0, std::memory_order_release);
    for (u32 i = 0; i < jitter_count; ++i) {
        state.jittered[i].store(jitter[i], std::memory_order_relaxed);
    }
    state.num_jittered.store(jitter_count, std::memory_order_release);
    if (state.trace.exchange(trace, std::memory_order_relaxed) != trace) {
        state.trace_generation.fetch_add(1, std::memory_order_relaxed);
        std::printf("Shader debug: skipping %u shaders, tracing %08x\n", count, u32(trace));
    }
    return state;
}
} // namespace

// bbport: BB_JITTER_PS=<pixel shader hash>,... (run.py, Uncharted): full-screen passes that
// rebuild positions from the scene depth through an interpolated texture coordinate, jittered
// like the scene geometry. Unjittered, they reconstructed each pixel from depth that was
// rendered half a pixel away: the sun shadow pass (f614041e) moved against the geometry with
// every jitter step and flickered under FSR and TAA, worst on the largest steps (every 4th
// frame). The live "jitter" line of BB_SHADER_DEBUG_FILE adds shaders for tests.
static bool JitterFullScreenPass(u64 hash) {
    static const std::vector<u64> listed = [] {
        std::vector<u64> list;
        if (const char* env = std::getenv("BB_JITTER_PS")) {
            for (const char* p = env; *p;) {
                char* end;
                const u64 value = std::strtoull(p, &end, 16);
                if (end == p) {
                    break;
                }
                list.push_back(u64(u32(value)));
                p = *end == ',' ? end + 1 : end;
            }
        }
        return list;
    }();
    if (std::find(listed.begin(), listed.end(), u64(u32(hash))) != listed.end()) {
        return true;
    }
    if (!LiveShaderDebugFile()) {
        return false;
    }
    auto& live = LiveDebug();
    const u32 count = live.num_jittered.load(std::memory_order_acquire);
    for (u32 i = 0; i < count; ++i) {
        if (u32(live.jittered[i].load(std::memory_order_relaxed)) == u32(hash)) {
            return true;
        }
    }
    return false;
}

// bbport: BB_SKIP_SHADERS=<hash>,...: draws and dispatches of these pixel/compute shaders
// are not recorded (diagnostic: which pass of a frame causes a visual problem).
static bool SkipShader(u64 hash) {
    if (hash && LiveShaderDebugFile()) {
        auto& live = LiveDebug();
        const u32 count = live.num_skipped.load(std::memory_order_acquire);
        for (u32 i = 0; i < count; ++i) {
            if (u32(live.skipped[i].load(std::memory_order_relaxed)) == u32(hash)) {
                return true;
            }
        }
    }
    static const std::vector<u64> skipped = [] {
        std::vector<u64> list;
        if (const char* env = std::getenv("BB_SKIP_SHADERS")) {
            for (const char* p = env; *p;) {
                char* end;
                const u64 value = std::strtoull(p, &end, 16);
                if (end == p) {
                    break;
                }
                list.push_back(value);
                p = *end == ',' ? end + 1 : end;
            }
        }
        return list;
    }();
    return hash && std::find(skipped.begin(), skipped.end(), hash) != skipped.end();
}

void Rasterizer::DrawRecord(const GraphicsPipeline* pipeline, const PreparedDraw* used_prepared,
                            bool is_indexed, u32 index_offset) {
    // Before any binding (see RunDrawPacket): drawn on the GPU command thread as well.
    if (scheduler.ChainOpen()) [[unlikely]] {
        scheduler.CloseChain(Vulkan::Scheduler::ChainCloseDraw);
    }
    if (DrawPipe::OnStageB()) {
        FrameCapture::Poll();
        scheduler.PopPendingOperations();
    }
    if (const auto* skip_ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
        skip_ps && SkipShader(skip_ps->pgm_hash)) {
        return;
    }
    if (SkipShader(pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash)) {
        return; // bbport: BB_SKIP_SHADERS also matches vertex shaders
    }
    const auto& regs = Regs();
    // bbport: the pass copying a finished frame to a display buffer; the previous draw's
    // target is that frame. Uncharted draws twice into the same display buffer per frame
    // (484cdbf5, then 749bbec9): only the first starts a frame. The second start reset the
    // upscaler's history every frame (DLSS/FSR/TAA showed the raw jittered scene: shimmer on
    // every edge) and skipped every other jitter phase. Toggle 1 << 59 brings it back.
    if (camera_motion->Enabled() && regs.color_buffers[0] &&
        FrameCapture::IsDisplayBuffer(regs.color_buffers[0].Address()) &&
        (scene_started || regs.color_buffers[0].Address() != frame_display_address ||
         BbToggle::Disabled(BbToggle::OneFrameStart))) {
        frame_display_address = regs.color_buffers[0].Address();
        scene_started = false;
        camera_motion->OnDisplayPass(cb_descs[0].first);
        if (upscaler->OnFrameStart()) {
            object_motion->InvalidateHistory();
            camera_motion->InvalidateHistory();
        }
        camera_motion->SetJitter(upscaler->Jitter());
        object_motion->OnFrameStart();
        NoteFrameStart();
        static const char* scene_debug = std::getenv("BB_SCENE_DEBUG");
        scene_debug_frame = scene_debug && std::remove(scene_debug) == 0;
        scene_targets->debug = scene_debug_frame;
    }
    bind_prepared = used_prepared;
    motion_draw = pipeline->GetGraphicsKey().motion_vectors;
    motion_geometry = 0;

    PrepareRenderState(pipeline);
    if (upscaler->Enabled() && std::popcount(pipeline->GetGraphicsKey().mrt_mask) == 1) {
        const auto& viewport = Regs().viewports[0];
        upscaler->OnDraw(pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash,
                         cb_descs[0].first, db_desc.first,
                         UiComposition::NativeViewport(viewport.xscale * 2, viewport.yscale * 2));
    }
    const PreparedDraw* draw_prepared = bind_prepared;
    // bbport: vertex and index buffers are resolved while the helper binds textures (their
    // commands are recorded after BeginRendering, as before).
    draw_inputs = {pipeline, draw_prepared, index_offset, is_indexed, true, false};
    current_vs_hash = u32(pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash);
    const bool bound = BindResources(pipeline);
    bind_prepared = nullptr; // indirect draws and dispatches bind without prepared sharps
    const bool inputs_resolved = draw_inputs.resolved;
    draw_inputs.pending = false;
    if (!bound) {
        return;
    }
    const auto state = BeginRendering(pipeline);

    if (!inputs_resolved) {
        ResolveVertexBuffers(pipeline, draw_prepared);
        if (is_indexed) {
            ResolveIndexBuffer(index_offset);
        }
    }
    EmitVertexBuffers();
    if (is_indexed) {
        EmitIndexBuffer();
    }

    if (needs_barrier) {
        runtime.FlushBarriers();
    }

    // bbport: screen-space (clip disabled) draws into the upscaler's output-size images.
    push_data.xscale *= target_scale[0];
    push_data.xoffset *= target_scale[0];
    push_data.yscale *= target_scale[1];
    push_data.yoffset *= target_scale[1];
    // bbport diagnosis: BB_VERTEX_CHECK=N, every Nth frame: vertex shader buffers (elements of
    // 12 to 64 bytes) whose elements start with impossible positions (NaN, infinity, beyond 1e5)
    // or with many exact zero triples, in guest memory as the draw is recorded.
    static const u64 vertex_check = [] {
        const char* env = std::getenv("BB_VERTEX_CHECK");
        return env ? std::max<u64>(1, std::strtoull(env, nullptr, 10)) : 0ull;
    }();
    if (StaleCheckEnabled()) {
        const auto& vs = pipeline->GetStage(Shader::SwStage::Vertex);
        auto& t = Stale();
        // The mesh: its index data (the draw's first index), the same every frame.
        const auto& index_regs = Regs();
        const VAddr fixed =
            is_indexed ? index_regs.index_base_address.Address<VAddr>() +
                             u64(index_offset) *
                                 (index_regs.index_buffer_type.index_type ==
                                          AmdGpu::IndexType::Index16 ? 2u : 4u)
                       : 0;
        VAddr slot_input = 0, slot_start = 0;
        for (const auto& resource : vs.buffers) {
            if (!resource.IsSpecial() && !resource.is_written) {
                const auto sharp = resource.GetSharp(vs);
                CheckStaleRead(sharp.base_address, sharp.GetSize(), u32(vs.pgm_hash));
                const VAddr address = sharp.base_address;
                if (address >= t.low && address < t.high) {
                    for (const auto& slot : t.slots) {
                        if (address >= slot.start && address < slot.end) {
                            slot_input = slot.input;
                            slot_start = slot.start;
                        }
                    }
                }
            }
        }
        if (fixed && slot_input) {
            const auto [it, inserted] = t.pairing.try_emplace(fixed, slot_input);
            if (!inserted && it->second != slot_input && t.pair_changes++ < 300) {
                std::printf("Pairing check: frame %llu vs %08x mesh stream %#llx reads slot %#llx "
                            "deformed from %#llx, before from %#llx\n",
                            static_cast<unsigned long long>(t.frames), u32(vs.pgm_hash),
                            static_cast<unsigned long long>(fixed),
                            static_cast<unsigned long long>(slot_start),
                            static_cast<unsigned long long>(slot_input),
                            static_cast<unsigned long long>(it->second));
            }
        }
    }
    if (vertex_check && BbStats::gpu_frames.load(std::memory_order_relaxed) % vertex_check == 0) {
        const auto& vs = pipeline->GetStage(Shader::SwStage::Vertex);
        for (u32 b = 0; b < vs.buffers.size(); ++b) {
            const auto& resource = vs.buffers[b];
            if (resource.IsSpecial()) continue;
            const auto buffer = resource.GetSharp(vs);
            const u32 stride = buffer.GetStride();
            const u32 size = buffer.GetSize();
            if (!buffer.Valid() || stride < 12 || stride > 64 || stride % 4 || size < stride) {
                continue;
            }
            const VAddr address = buffer.base_address;
            if (!memory->IsValidGpuMapping(address, 0) ||
                memory->ClampRangeSize(address, size) != size ||
                buffer_cache.IsRegionGpuModified(address, size)) {
                continue;
            }
            const u32 elements = std::min<u32>(size / stride, 65536);
            u32 bad = 0, zero = 0, first_bad = 0;
            for (u32 e = 0; e < elements; ++e) {
                const auto* f = reinterpret_cast<const float*>(address + u64(e) * stride);
                const bool insane = !(std::fabs(f[0]) < 1e5f && std::fabs(f[1]) < 1e5f &&
                                      std::fabs(f[2]) < 1e5f);
                first_bad = bad ? first_bad : e;
                bad += insane;
                zero += f[0] == 0.0f && f[1] == 0.0f && f[2] == 0.0f;
            }
            static std::atomic<u32> reports{0};
            if ((bad || (zero > 8 && zero * 8 > elements)) && reports.fetch_add(1) < 400) {
                std::printf("Vertex check: frame %llu vs %08x buffer %u at %#llx stride %u, %u "
                            "elements: %u insane (first %u), %u zero\n",
                            static_cast<unsigned long long>(BbStats::gpu_frames.load()),
                            u32(vs.pgm_hash), b, static_cast<unsigned long long>(address),
                            stride, elements, bad, bad ? first_bad : 0, zero);
            }
        }
    }
    // bbport diagnosis: BB_BONE_CHECK=1 reports vertex shader bone palettes (stride-16 buffers)
    // holding values no bone matrix has (NaN, infinity, beyond 1e5) as the draw is recorded.
    static const bool bone_check = std::getenv("BB_BONE_CHECK") != nullptr;
    if (bone_check) {
        const auto& vs = pipeline->GetStage(Shader::SwStage::Vertex);
        for (u32 b = 0; b < vs.buffers.size(); ++b) {
            const auto& resource = vs.buffers[b];
            if (resource.IsSpecial()) continue;
            const auto buffer = resource.GetSharp(vs);
            const u32 size = buffer.GetSize();
            if (!buffer.Valid() || (buffer.GetStride() != 16 && buffer.GetStride() != 0) ||
                size < 48 * 4 || size > 16384 ||
                size % 48) {
                continue;
            }
            const VAddr address = buffer.base_address;
            if (!memory->IsValidGpuMapping(address, 0) ||
                memory->ClampRangeSize(address, size) != size) {
                continue;
            }
            const auto* f = reinterpret_cast<const float*>(address);
            u32 bad = 0, first = 0, zero_bones = 0, bones = size / 48;
            for (u32 i = 0; i < size / 4; ++i) {
                if (!(std::fabs(f[i]) < 1e5f)) {
                    first = bad++ ? first : i;
                }
            }
            for (u32 bone = 0; bone < bones; ++bone) {
                bool zero = true;
                for (u32 i = 0; i < 12 && zero; ++i) zero = f[bone * 12 + i] == 0.0f;
                zero_bones += zero;
            }
            static std::atomic<u32> reports{0};
            if ((bad || zero_bones) && reports.fetch_add(1) < 400) {
                std::printf("Bone check: vs %08x buffer %u at %#llx size %u: %u bad floats, first "
                            "at %u (%g), %u of %u bones zero, gpu modified %d\n",
                            u32(vs.pgm_hash), b, static_cast<unsigned long long>(address), size,
                            bad, first, f[first], zero_bones, bones,
                            int(buffer_cache.IsRegionGpuModified(address, size)));
            }
        }
    }
    if (motion_draw && motion_geometry) {
        const auto& vs = pipeline->GetStage(Shader::SwStage::Vertex);
        const auto [base_vertex, first_instance] =
            GetDrawOffsets(regs, vs, pipeline->GetFetchShader());
        const u32 index_size =
            regs.index_buffer_type.index_type == AmdGpu::IndexType::Index16 ? 2u : 4u;
        const VAddr index_address = is_indexed
            ? regs.index_base_address.Address<VAddr>() + u64(index_offset) * index_size : 0;
        // Without a character-size skeleton the draw is gated on its bone palette changing
        // since last frame (model constants follow the camera, the palette does not). The
        // check comes first: most gated draws are static world pieces with long index lists.
        static const bool all_motion = [] {
            const char* value = std::getenv("BB_OBJECT_MOTION_ALL");
            return value && value[0] == '1';
        }();
        bool gated = !all_motion;
        u64 palette = 0;
        for (const auto& resource : vs.buffers) {
            if (resource.IsSpecial()) continue;
            const auto buffer = resource.GetSharp(vs);
            const u32 size = buffer.GetSize();
            if (!buffer.Valid() || buffer.GetStride() != 16) continue;
            const auto role = Motion::ClassifyBuffer(size);
            if (role == Motion::BufferRole::Skeleton) {
                gated = false;
                break;
            }
            const VAddr address = buffer.base_address;
            if (role == Motion::BufferRole::SmallSkeleton &&
                memory->IsValidGpuMapping(address, 0) &&
                memory->ClampRangeSize(address, size) == size) {
                palette = XXH3_64bits_withSeed(reinterpret_cast<const void*>(address), size,
                                               palette);
            }
        }
        push_data.motion_param = 0;
        if (!gated || object_motion->Moving({.shader = vs.pgm_hash,
                                             .geometry = motion_geometry,
                                             .indices = index_address,
                                             .index_count = regs.num_indices,
                                             .instances = regs.num_instances.NumInstances(),
                                             .first_instance = first_instance},
                                            palette)) {
            Motion::VertexRange range{base_vertex, regs.num_indices};
            u64 topology = 0;
            if (is_indexed) {
                range = {};
                const u64 bytes = u64(regs.num_indices) * index_size;
                if (index_address && memory->IsValidGpuMapping(index_address, 0) &&
                    memory->ClampRangeSize(index_address, bytes) == bytes) {
                    const bool restart = regs.enable_primitive_restart != 0;
                    const u32 count = regs.num_indices;
                    const auto scanned = object_motion->IndexRange(
                        {index_address, count, index_size, s32(base_vertex), restart}, [&] {
                            const auto* data = reinterpret_cast<const void*>(index_address);
                            const auto scan_range =
                                index_size == 2
                                    ? Motion::IndexedRange(
                                          std::span(static_cast<const u16*>(data), count),
                                          s32(base_vertex), restart)
                                    : Motion::IndexedRange(
                                          std::span(static_cast<const u32*>(data), count),
                                          s32(base_vertex), restart);
                            return Motion::IndexRangeCache::Result{scan_range,
                                                                   XXH3_64bits(data, bytes)};
                        });
                    range = scanned.range;
                    topology = scanned.topology;
                }
            }
            push_data.motion_param = object_motion->PrepareDraw({
                .shader = vs.pgm_hash,
                .geometry = motion_geometry,
                .indices = index_address,
                .topology = topology,
                .index_count = regs.num_indices,
                .instances = regs.num_instances.NumInstances(),
                .first_instance = first_instance,
                .vertices = range,
            });
        }
    }
    pipeline->BindResources(set_writes, push_data);
    // bbport: jitter geometry drawn with the scene depth, not full-screen passes (a shifted
    // full-screen quad leaves an edge column unwritten).
    draw_jitter = {};
    // bbport (Mevlock): a draw of up to 6 indices is usually a full-screen quad (not jittered), but
    // a quad that writes depth or tests it for equality is scene geometry: U3's chateau wall panels
    // are single quads. Left unjittered, they sat a fraction of a pixel off their jittered
    // neighbours and the seams opened into pinholes showing the scene colour's clear (0, 0, 1, 0):
    // rows of bright blue dots, only with an upscaler on. BB_JITTER_SMALL=0: off.
    static const bool jitter_small = [] {
        const char* env = std::getenv("BB_JITTER_SMALL");
        return !(env && env[0] == '0');
    }();
    const auto small_scene_geometry = [&] {
        if (!jitter_small || !regs.depth_control.depth_enable) {
            return false;
        }
        // Full-screen depth copies and resolves write depth with an always-passing test: not these.
        const auto func = LiverpoolToVK::CompareOp(regs.depth_control.depth_func);
        return func != vk::CompareOp::eAlways &&
               (bool(regs.depth_control.depth_write_enable) || func == vk::CompareOp::eEqual);
    };
    if (upscaler->Enabled() && db_desc.first && db_desc.first == camera_motion->Depth() &&
        (regs.num_indices > 6 || regs.num_instances.NumInstances() > 1 || small_scene_geometry())) {
        draw_jitter = upscaler->Jitter();
    } else if (const auto* ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
               ps && upscaler->Enabled() && JitterFullScreenPass(ps->pgm_hash)) {
        draw_jitter = upscaler->Jitter();
    }
    UpdateDynamicState(pipeline, is_indexed);
    MarkPass(pipeline, state);
    scheduler.BeginRendering(state);

    const auto& vs_info = pipeline->GetStage(Shader::SwStage::Vertex);
    const auto& fetch_shader = pipeline->GetFetchShader();
    const auto [vertex_offset, instance_offset] = GetDrawOffsets(regs, vs_info, fetch_shader);

    const vk::Pipeline handle = pipeline->Handle();
    const u32 num_indices = regs.num_indices;
    const u32 num_instances = regs.num_instances.NumInstances();
    const u32 first_vertex = vertex_offset;
    const u32 first_instance = instance_offset;
    const void* checkpoint = nullptr;
    if (g_gpu_checkpoints) {
        const auto* ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
        checkpoint = NoteCheckpoint("draw", vs_info.pgm_hash, ps ? ps->pgm_hash : 0, num_indices,
                                    num_instances, 0, 0);
    }
    scheduler.Record([=](vk::CommandBuffer cmdbuf) {
        if (checkpoint) {
            cmdbuf.setCheckpointNV(checkpoint);
        }
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, handle);
        if (is_indexed) {
            cmdbuf.drawIndexed(num_indices, num_instances, 0, s32(first_vertex), first_instance);
        } else {
            cmdbuf.draw(num_indices, num_instances, first_vertex, first_instance);
        }
    });
    if (upscaler->Enabled() && cb_descs[0].first) {
        const auto* ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
        upscaler->OnDrawRecorded(ps ? ps->pgm_hash : 0, cb_descs[0].first);
    }
    // bbport: the camera of the game's velocity pass (BB_VELOCITY_PS, Uncharted): its constant
    // buffer, as this draw reads it, for the upscaler's and frame generation's motion vectors.
    if (camera_motion->VelocityMode()) {
        const auto* ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
        if (ps && camera_motion->IsVelocityShader(ps->pgm_hash) && !ps->buffers.empty() &&
            !ps->buffers[0].IsSpecial()) {
            const PreparedStage* prepared_stage = nullptr;
            for (u32 i = 0; draw_prepared && i < draw_prepared->num_stages; ++i) {
                const auto& candidate = draw_prepared->stages[i];
                if (&candidate.program->info == ps && candidate.num_buffers == ps->buffers.size()) {
                    prepared_stage = &candidate;
                }
            }
            const auto sharp = prepared_stage ? prepared_stage->buffer_sharps[0]
                                              : ps->buffers[0].GetSharp(*ps);
            const u32 bytes = sharp.GetSize();
            if (sharp.base_address && bytes >= 64 * sizeof(float) &&
                memory->IsValidGpuMapping(sharp.base_address, bytes)) {
                camera_motion->OnVelocityConstants(
                    reinterpret_cast<const float*>(sharp.base_address), bytes / sizeof(float));
            }
        }
    }
    if (FrameCapture::Active()) {
        const auto* ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
        FrameCapture::Draw(vs_info.pgm_hash, ps ? ps->pgm_hash : 0, num_indices, num_instances);
        if (const auto& bc = regs.blend_control[0]; bc.enable && regs.color_buffers[0]) {
            char note[128];
            std::snprintf(note, sizeof(note), "\n  blend ps %08x idx %u: src %u dst %u func %u z %u%u",
                          u32(ps ? ps->pgm_hash : 0), num_indices, u32(bc.color_src_factor),
                          u32(bc.color_dst_factor), u32(bc.color_func),
                          u32(regs.depth_control.depth_enable),
                          u32(regs.depth_control.depth_write_enable));
            FrameCapture::Note(note);
        }
    }
    DebugState.IncDrawCall();

    ResetBindings(false);
    scheduler.KickRecording();
}

void Rasterizer::DrawIndirect(bool is_indexed, VAddr arg_address, u32 offset, u32 stride,
                              u32 max_count, VAddr count_address, u16 vertex_sgpr_offset,
                              u16 instance_sgpr_offset) {
    RENDERER_TRACE;
    MaybeSubmitEarly();
    // bbport: like direct draws, handed to the recording thread after the pipeline selection
    // (else the GPU thread waited here for a whole frame of queued draws).
    const bool pipelined = UseDrawPipe() && FilterDrawPasses() &&
                           !BbToggle::Disabled(BbToggle::PipelinedIndirectDraws);
    if (!pipelined) {
        DrainDrawPipe();
        scheduler.PopPendingOperations();
        if (!FilterDraw()) {
            return;
        }
    }

    const DrawIndirectParams params = {
        .vertex_sgpr_offset = vertex_sgpr_offset,
        .instance_sgpr_offset = instance_sgpr_offset,
    };
    const GraphicsPipeline* pipeline = pipeline_cache.GetGraphicsPipeline(params);
    if (!pipeline) {
        return;
    }
    const IndirectDraw indirect = {arg_address + offset, count_address, stride, max_count};
    if (pipelined) {
        PostDraw(pipeline, nullptr, is_indexed, 0, nullptr, &indirect);
        return;
    }
    DrawIndirectRecord(pipeline, is_indexed, indirect);
}

void Rasterizer::DrawIndirectRecord(const GraphicsPipeline* pipeline, bool is_indexed,
                                    const IndirectDraw& indirect) {
    if (scheduler.ChainOpen()) [[unlikely]] {
        scheduler.CloseChain(Vulkan::Scheduler::ChainCloseDraw);
    }
    if (DrawPipe::OnStageB()) {
        FrameCapture::Poll();
        scheduler.PopPendingOperations();
    }
    const VAddr count_address = indirect.count;
    const u32 stride = indirect.stride;
    const u32 max_count = indirect.max_count;

    // Indirect arguments may be GPU-written: leave these draws on camera fallback.
    motion_draw = false;
    motion_geometry = 0;
    PrepareRenderState(pipeline);
    if (upscaler->Enabled() && std::popcount(pipeline->GetGraphicsKey().mrt_mask) == 1) {
        const auto& viewport = Regs().viewports[0];
        upscaler->OnDraw(pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash,
                         cb_descs[0].first, db_desc.first,
                         UiComposition::NativeViewport(viewport.xscale * 2, viewport.yscale * 2));
    }
    if (!BindResources(pipeline)) {
        return;
    }
    const auto state = BeginRendering(pipeline);

    BindVertexBuffers(pipeline);
    if (is_indexed) {
        BindIndexBuffer();
    }

    const auto [buffer, base] =
        buffer_cache.ObtainBuffer(indirect.args, stride * max_count, false);
    needs_barrier |= runtime.IsBufferAccessed(buffer, base, stride * max_count);

    const VideoCore::Buffer* count_buffer;
    u64 count_offset;
    if (count_address != 0) {
        std::tie(count_buffer, count_offset) = buffer_cache.ObtainBuffer(count_address, 4, false);
        needs_barrier |= runtime.IsBufferAccessed(count_buffer, count_offset, 4);
    }

    if (needs_barrier) {
        runtime.FlushBarriers();
    }

    // bbport: screen-space (clip disabled) draws into the upscaler's output-size images.
    push_data.xscale *= target_scale[0];
    push_data.xoffset *= target_scale[0];
    push_data.yscale *= target_scale[1];
    push_data.yoffset *= target_scale[1];
    pipeline->BindResources(set_writes, push_data);
    draw_jitter = {};
    if (upscaler->Enabled() && db_desc.first && db_desc.first == camera_motion->Depth()) {
        draw_jitter = upscaler->Jitter();
    }
    UpdateDynamicState(pipeline, is_indexed);
    MarkPass(pipeline, state);
    scheduler.BeginRendering(state);

    ASSERT(stride == (is_indexed ? sizeof(VkDrawIndexedIndirectCommand)
                                 : sizeof(VkDrawIndirectCommand)));
    const vk::Pipeline handle = pipeline->Handle();
    const vk::Buffer args = buffer->Handle();
    const u64 args_offset = base;
    const vk::Buffer counts = count_address != 0 ? count_buffer->Handle() : vk::Buffer{};
    const u64 counts_offset = count_address != 0 ? count_offset : 0;
    const void* checkpoint = nullptr;
    if (g_gpu_checkpoints) {
        const auto* ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
        checkpoint = NoteCheckpoint(is_indexed ? "indexed indirect draw" : "indirect draw",
                                    pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash,
                                    ps ? ps->pgm_hash : 0, max_count, stride,
                                    count_address != 0, indirect.args);
    }
    scheduler.Record([=](vk::CommandBuffer cmdbuf) {
        if (checkpoint) {
            cmdbuf.setCheckpointNV(checkpoint);
        }
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, handle);
        if (is_indexed) {
            if (counts) {
                cmdbuf.drawIndexedIndirectCount(args, args_offset, counts, counts_offset, max_count,
                                                stride);
            } else {
                cmdbuf.drawIndexedIndirect(args, args_offset, max_count, stride);
            }
        } else if (counts) {
            cmdbuf.drawIndirectCount(args, args_offset, counts, counts_offset, max_count, stride);
        } else {
            cmdbuf.drawIndirect(args, args_offset, max_count, stride);
        }
    });
    DebugState.IncDrawCall();

    ResetBindings(false);
    scheduler.KickRecording();
}

void Rasterizer::NoteSmallWrittenBuffers(const Shader::Info& stage) {
    static const bool enabled = [] {
        // Off by default: in U3's Cartagena square it halved the frame rate (94 -> 46 FPS).
        const char* env = std::getenv("BB_READBACK_SMALL_BUFFERS");
        return env && env[0] == '1';
    }();
    if (!enabled) {
        return;
    }
    for (const auto& desc : stage.buffers) {
        if (desc.IsSpecial() || !desc.is_written) {
            continue;
        }
        const auto sharp = desc.GetSharp(stage);
        const u32 size = sharp.GetSize();
        if (!sharp.base_address || size == 0 || size > 64) {
            continue;
        }
        std::scoped_lock lk{small_written_mutex};
        const std::pair<VAddr, u32> range{sharp.base_address, size};
        if (small_written_buffers.size() < 16 &&
            std::ranges::find(small_written_buffers, range) == small_written_buffers.end()) {
            small_written_buffers.push_back(range);
        }
    }
}

namespace {
/// BB_COPY64_EOP_READBACK=1 (run.py: on in Uncharted 3), from drakolordx7's community build, based
/// on BilalReloaded's GOW3_COPY64_EOP_READBACK. The 64-dword copy shader 6a6422a9 (the scalar copy
/// HLE, vk_shader_hle.cpp) moves the mesh raycaster results into the record arrays the game's CPU
/// code reads. Where its source holds GPU-written bytes it runs on the GPU only unless
/// BB_SCALAR_COPY64_SYNC asks for a guest copy (off in U3: 94 -> 54 FPS), so the guest read stale
/// records: U3 characters sank into the ground, NPCs floated and legs twitched (#727, #745, #751).
/// With this on, only the dwords such a dispatch writes (i < min(groups * 64, user data 6,
/// records)) are read back, and only copies of 64 KiB or less (the game reads values in 0.5-1 KiB
/// blocks; its two large copies a frame are never read): they land on the landing thread once the
/// GPU is done (Copy64Gated: the next end-of-pipe label waits for them).
constexpr u64 Copy64ShaderHash = 0x6a6422a9;
constexpr u64 Copy64ReadbackMax = 64_KB;
constexpr size_t Copy64ReadbackRanges = 256; ///< per end-of-pipe event

bool Copy64Gated();

bool Copy64EopReadback() {
    static const bool on = [] {
        const char* env = std::getenv("BB_COPY64_EOP_READBACK");
        const bool enabled = env && env[0] == '1';
        if (enabled) {
            std::printf("COPY64EOP: on: what copy shader 6a6422a9 writes, up to 64 KiB a "
                        "dispatch, lands in guest memory once the GPU is done (%s)\n",
                        Copy64Gated() ? "the end-of-pipe label waits for it"
                                      : "the label does not wait; BB_COPY64_EOP_GATE=1 to wait");
            std::fflush(stdout);
        }
        return enabled;
    }();
    return on;
}

/// BB_COPY64_EOP_GATE=1: the end-of-pipe label waits for these landings (exact timing, but the
/// game then waits for the GPU every frame: U3 market 88 -> 66 FPS). Default: they land as soon
/// as the GPU is done, without holding the label.
bool Copy64Gated() {
    static const bool on = [] {
        const char* env = std::getenv("BB_COPY64_EOP_GATE");
        return env && env[0] == '1';
    }();
    return on;
}

/// bbport (issue #764, toggle AsyncChain): Uncharted 1's mesh raycaster compute chain,
/// 308607aa -> c92150ba -> the 64-dword copy 6a6422a9 (traced in "Sanctuary?" with bodies on
/// the ground), submitted on a queue of its own: its results no longer wait for the frame.
constexpr u32 ChainStartHash = 0x308607aa;
constexpr u32 ChainMidHash = 0xc92150ba;
/// Writes the meshes the raycaster tests (the skinned bodies). On the graphics queue the chain
/// waited for it, and so for the frame.
constexpr u32 ChainSkinHash = 0x8f067540;

/// More compute shaders that open the chain. In U1 before "Sanctuary?" 67921bad runs right
/// before each 308607aa and writes 1 KiB next to its 8 KiB output, in the same 4 KiB page:
/// write ticks are per page, so on the graphics queue it made the chain wait for the whole
/// command buffer (7.8 ms of an 8 ms landing). BB_CHAIN_PREP=<hash>,... replaces the list
/// (BB_CHAIN_PREP=0: none).
constexpr u32 ChainPrepDefaultHash = 0x67921bad;
bool ChainPrepHash(u32 h) {
    static const std::vector<u32> hashes = [] {
        std::vector<u32> list;
        const char* env = std::getenv("BB_CHAIN_PREP");
        if (!env) {
            list.push_back(ChainPrepDefaultHash);
        } else {
            for (const char* p = env; *p;) {
                char* end;
                const u64 value = std::strtoull(p, &end, 16);
                if (end == p) {
                    break;
                }
                list.push_back(u32(value));
                p = *end == ',' ? end + 1 : end;
            }
        }
        return list;
    }();
    return std::find(hashes.begin(), hashes.end(), h) != hashes.end();
}

/// A 64-dword copy writing what the chain's first dispatch read before opens the chain itself.
/// U1 before "Sanctuary?": the raycaster's 512-byte inputs are copied from CPU-written guest
/// memory (never GPU-written) on the graphics queue right before the chain, which then waited
/// ~8 ms for that command buffer. On by default (BB_CHAIN_FEED_COPY=0: off).
bool ChainFeedCopyOn() {
    static const bool on = [] {
        const char* env = std::getenv("BB_CHAIN_FEED_COPY");
        return !(env && env[0] == '0');
    }();
    return on;
}

/// The latest 256 distinct ranges the chain's first dispatch read, oldest replaced first: the
/// raycaster's buffers move as the game goes on (a list that only filled up stopped learning
/// after a while of play).
std::mutex chain_input_mutex;
std::array<std::pair<VAddr, u64>, 256> chain_inputs{};
u32 chain_input_next = 0;

void NoteChainInput(VAddr address, u64 size) {
    if (!ChainFeedCopyOn() || !address || !size) {
        return;
    }
    std::scoped_lock lk{chain_input_mutex};
    for (const auto& [a, s] : chain_inputs) {
        if (a == address && s == size) {
            return;
        }
    }
    chain_inputs[chain_input_next++ % chain_inputs.size()] = {address, size};
}

bool FeedsChain(VAddr address, u64 size) {
    std::scoped_lock lk{chain_input_mutex};
    for (const auto& [a, s] : chain_inputs) {
        if (s && address < a + s && a < address + size) {
            return true;
        }
    }
    return false;
}

bool AsyncChainDispatch(Vulkan::Scheduler& scheduler, u64 hash) {
    if (!scheduler.ChainAvailable() || BbToggle::Disabled2(BbToggle::AsyncChain)) {
        return false;
    }
    const u32 h = static_cast<u32>(hash);
    return h == ChainStartHash || h == ChainSkinHash || ChainPrepHash(h) ||
           (scheduler.ChainOpen() && (h == ChainMidHash || h == u32(Copy64ShaderHash)));
}

/// Ends a chain dispatch (BeginAsyncChain) when it goes out of scope; the copy closes the chain.
struct ChainScope {
    Vulkan::Scheduler* scheduler;
    u32 hash;
    ~ChainScope() {
        if (!scheduler) {
            return;
        }
        scheduler->EndChainDispatch();
        if (hash == u32(Copy64ShaderHash)) {
            scheduler->CloseChain(Vulkan::Scheduler::ChainCloseEnd);
        }
    }
};
} // namespace

bool Rasterizer::NoteCopy64Readback(const Shader::Info& stage) {
    if (stage.pgm_hash != Copy64ShaderHash || !Copy64EopReadback() || stage.buffers.size() != 2) {
        return false;
    }
    const auto ud = stage.UserData();
    if (ud.size() <= 6) {
        return false;
    }
    // dst[i] = src[i] for i < min(groups * 64, ud[6]); writes past dst's records are dropped.
    const auto dst = stage.buffers[1].GetSharp(stage);
    if (dst.GetStride() != 4 || !dst.base_address) {
        return false;
    }
    const u64 count = std::min<u64>({u64(CsRegs().dim_x) * 64, u64(ud[6]), u64(dst.num_records)});
    const u64 size = count * 4;
    if (size == 0 || size > Copy64ReadbackMax) {
        return false;
    }
    std::scoped_lock lk{small_written_mutex};
    for (const auto& [address, bytes] : copy64_readbacks) {
        if (address == dst.base_address && bytes == size) {
            return true;
        }
    }
    if (copy64_readbacks.size() >= Copy64ReadbackRanges) {
        static std::atomic<bool> told{false};
        if (!told.exchange(true, std::memory_order_relaxed)) {
            std::printf("COPY64EOP: more than %zu copies before an end-of-pipe event, the rest "
                        "not read back\n", Copy64ReadbackRanges);
        }
        return false;
    }
    copy64_readbacks.emplace_back(dst.base_address, static_cast<u32>(size));
    return Copy64Gated();
}

void Rasterizer::ReadBackSmallWrittenBuffers() {
    std::vector<std::pair<VAddr, u32>> ranges;
    std::vector<std::pair<VAddr, u32>> copy64;
    {
        std::scoped_lock lk{small_written_mutex};
        ranges.swap(small_written_buffers);
        copy64.swap(copy64_readbacks);
    }
    // The read back waits for the whole GPU queue (U3 pub: 27 instead of 46 FPS with the other
    // run of the pair at the same time). The bytes land on the landing thread instead, once the
    // work that wrote them is done, and the end-of-pipe label waits for them (landing_gate.h):
    // the guest sees the same data in the same order without a thread waiting for the GPU.
    // BB_READBACK_SMALL_DEFER=0: wait here as before.
    static const bool defer = [] {
        const char* env = std::getenv("BB_READBACK_SMALL_DEFER");
        return !(env && env[0] == '0');
    }();
    // Gated: the end-of-pipe label waits for the landing, i.e. for the GPU to finish that work
    // (the guest then never reads it early, but loses the overlap with the GPU: U3 pub 46 of 60
    // FPS). Default: the bytes land when the GPU is done and the label does not wait.
    // BB_READBACK_SMALL_GATE=1: gated.
    static const bool gated = [] {
        const char* env = std::getenv("BB_READBACK_SMALL_GATE");
        return env && env[0] == '1';
    }();
    for (const auto& [address, size] : ranges) {
        if (defer) {
            if (!buffer_cache.IsRangeGpuWritten(address, size)) {
                continue; // none of these bytes is GPU data, the guest copy is current
            }
            if (buffer_cache.DeferGuestCopy(address, address, size, false, gated)) {
                continue;
            }
        }
        buffer_cache.ReadMemory(address, size, false, true);
    }
    // BB_COPY64_EOP_READBACK (NoteCopy64Readback): gated with BB_COPY64_EOP_GATE=1.
    static const bool copy64_gated = Copy64Gated();
    for (const auto& [address, size] : copy64) {
        if (!buffer_cache.IsRangeGpuWritten(address, size)) {
            continue; // nothing GPU-written there: the guest copy is current
        }
        if (defer && buffer_cache.DeferGuestCopy(address, address, size, false, copy64_gated)) {
            continue;
        }
        buffer_cache.ReadMemory(address, size, false, true);
    }
}

/// bbport (AsyncChainDispatch): opens or continues the chain for this dispatch, recorded into a
/// command buffer submitted on a queue of its own; true then. Inputs written by graphics work
/// still running are waited for; what an earlier dispatch of the same chain wrote is ordered
/// inside it. Any other dispatch closes an open chain. `extra`/`extra_size`: a further input
/// (indirect arguments).
/// The thread recording opens, fills and closes it: the draw recording thread for pipelined
/// dispatches, in order with the draws, or the GPU command thread once the pipe is drained
/// (never both at once), so its dispatches do not drain the pipe.
bool Rasterizer::BeginAsyncChain(const Shader::Info& cs, VAddr extra, u64 extra_size) {
    // A copy feeding the chain opens it (ChainFeedCopyOn; the copy closes it again,
    // ChainScope), so the chain's first dispatch finds its input on the chain queue.
    const auto feeds_chain = [&] {
        if (!ChainFeedCopyOn() || u32(cs.pgm_hash) != u32(Copy64ShaderHash) ||
            cs.buffers.size() != 2 || scheduler.ChainOpen() || !scheduler.ChainAvailable() ||
            BbToggle::Disabled2(BbToggle::AsyncChain)) {
            return false;
        }
        const auto src = cs.buffers[0].GetSharp(cs);
        const auto dst = cs.buffers[1].GetSharp(cs);
        const u64 bytes = std::min<u64>(src.GetSize(), dst.GetSize());
        return bytes && FeedsChain(dst.base_address, bytes);
    };
    if (!IsGpuSideThread() || !cs.images.empty() ||
        (!AsyncChainDispatch(scheduler, cs.pgm_hash) && !feeds_chain())) {
        if (scheduler.ChainOpen()) {
            scheduler.CloseChain(Vulkan::Scheduler::ChainCloseDispatch);
        }
        return false;
    }
    // Write ticks are the timeline value once done: the writing command buffer's + 1. Ticks of
    // the open chain itself are ordered inside it; those of earlier chains on its queue.
    const u64 own_tick = scheduler.ChainOpen() ? scheduler.CurrentTick() : ~u64{0};
    u64 wait_tick = 0;
    const auto input = [&](VAddr address, u64 size) {
        const u64 done = buffer_cache.LatestGpuWriteTick(address, size);
        const u64 tick = done ? done - 1 : 0;
        if (tick && tick < own_tick && !scheduler.IsChainTick(tick) && !scheduler.IsFree(tick)) {
            wait_tick = std::max(wait_tick, tick);
        }
    };
    if (extra_size) {
        input(extra, extra_size);
    }
    for (const auto& desc : cs.buffers) {
        if (desc.IsSpecial()) {
            continue;
        }
        const auto sharp = desc.GetSharp(cs);
        if (sharp.base_address && sharp.GetSize() != 0) {
            if (!desc.is_written && u32(cs.pgm_hash) == ChainStartHash) {
                NoteChainInput(sharp.base_address, sharp.GetSize());
            }
            input(sharp.base_address, sharp.GetSize());
        }
    }
    scheduler.BeginChainDispatch(wait_tick);
    return true;
}

void Rasterizer::DispatchDirect() {
    RENDERER_TRACE;
    BbStats::dispatches.fetch_add(1, std::memory_order_relaxed);
    // bbport: like draws, handed to the draw recording thread after the pipeline selection.
    const bool pipelined = UseDrawPipe() && !BbToggle::Disabled(BbToggle::PipelinedDispatch);
    if (!pipelined) {
        DrainDrawPipe();
    }
    const ComputePipeline* pipeline = pipeline_cache.GetComputePipeline();
    if (!pipeline) {
        return;
    }
    if (pipelined &&
        !IsGuestMemoryShaderHLE(pipeline->GetStage(Shader::SwStage::Compute).pgm_hash)) {
        PostDraw(pipeline, nullptr, false, 0, &CsRegs());
        return;
    }
    DrainDrawPipe();
    DispatchRecord(pipeline);
}

void Rasterizer::DispatchRecord(const ComputePipeline* pipeline) {
    FrameCapture::Poll();
    gbuffer_draw = false;

    scheduler.PopPendingOperations();

    const auto& cs_program = CsRegs();

    const auto& cs = pipeline->GetStage(Shader::SwStage::Compute);
    if (SkipShader(cs.pgm_hash)) {
        return;
    }
    // After the resource binding: its transfers (image uploads, downloads) mark themselves.
    const auto mark = [&] {
        if (auto* profiler = GpuProfiler::Get()) {
            profiler->Mark(cs.pgm_hash ^ 0xD15Aull, [&] {
                return fmt::format("dispatch cs {:016x} ({}x{}x{} groups)", cs.pgm_hash,
                                   cs_program.dim_x, cs_program.dim_y, cs_program.dim_z);
            });
        }
    };
    // bbport (AsyncChainDispatch): the raycaster's chain on a queue of its own.
    ChainScope chain_scope{BeginAsyncChain(cs, 0, 0) ? &scheduler : nullptr,
                           static_cast<u32>(cs.pgm_hash)};
    if (upscaler->Enabled()) {
        upscaler->OnDispatch(cs.pgm_hash);
    }
    if (ExecuteShaderHLE(cs, Regs(), cs_program, *this)) {
        return;
    }
    // bbport diagnosis: BB_TRACE_CS=<hash>: that compute shader's buffers (first 200 dispatches),
    // with the buffer cache's view of them before binding.
    static const u64 trace_cs = [] {
        const char* env = std::getenv("BB_TRACE_CS");
        return env ? std::strtoull(env, nullptr, 16) : 0ull;
    }();
    if (trace_cs && u32(cs.pgm_hash) == u32(trace_cs)) {
        static std::atomic<u32> traced{0};
        if (traced.load() == 0) {
            std::printf("Trace cs %08x: workgroup %ux%ux%u, LDS %u bytes, subgroup %u; lane id %d, "
                        "shuffle %d, ballot %d, quad %d, readconst %d, dma %d\n",
                        u32(cs.pgm_hash), cs_program.num_thread_x.full, cs_program.num_thread_y.full,
                        cs_program.num_thread_z.full, cs_program.SharedMemSize(),
                        instance.SubgroupSize(), int(cs.uses_lane_id), int(cs.uses_group_shuffle),
                        int(cs.uses_group_ballot), int(cs.uses_group_quad), int(cs.has_readconst),
                        int(cs.uses_dma));
        }
        if (traced.fetch_add(1) < 200) {
            for (u32 i = 0; i < cs.buffers.size(); ++i) {
                const auto& desc = cs.buffers[i];
                if (desc.IsSpecial()) continue;
                const auto sharp = desc.GetSharp(cs);
                std::printf("Trace cs %08x buffer %u: %#llx size %u stride %u written %d gpu %d "
                            "cpu %d\n",
                            u32(cs.pgm_hash), i,
                            static_cast<unsigned long long>(sharp.base_address),
                            u32(sharp.GetSize()), u32(sharp.GetStride()), int(desc.is_written),
                            int(buffer_cache.IsRegionGpuModified(sharp.base_address,
                                                                 sharp.GetSize())),
                            int(buffer_cache.IsRegionCpuModified(sharp.base_address,
                                                                 sharp.GetSize())));
            }
        }
    }

    if (!BindResources(pipeline)) {
        return;
    }
    NoteSmallWrittenBuffers(cs);
    // Gated (BB_COPY64_EOP_GATE=1): submitted at once below, so the landing waits for this dispatch alone.
    const bool copy64_readback = NoteCopy64Readback(cs);
    if (StaleCheckEnabled()) {
        VAddr slot = ~VAddr{0};
        u64 slot_size = 0;
        u32 slot_stride = 0;
        for (const auto& desc : cs.buffers) {
            if (!desc.IsSpecial() && desc.is_written) {
                const auto sharp = desc.GetSharp(cs);
                if (sharp.base_address < slot) {
                    slot = sharp.base_address;
                    slot_size = sharp.GetSize();
                    slot_stride = sharp.GetStride();
                }
            }
        }
        if (slot_size) {
            VAddr input = 0;
            for (const auto& desc : cs.buffers) {
                if (!desc.IsSpecial() && !desc.is_written) {
                    input = desc.GetSharp(cs).base_address;
                    break;
                }
            }
            NoteComputeSlot(slot, slot_size, slot_stride, u32(cs.pgm_hash), input);
        }
    }
    // bbport diagnosis: BB_CS_BONE_CHECK=<cs hash>: that compute shader's small read-only
    // buffers of 3x4 matrices (multiples of 48 bytes up to 64 KiB) with values no transform has
    // (NaN, infinity, beyond 1e5) or all-zero matrices, in guest memory at the dispatch.
    static const u64 cs_bone_check = [] {
        const char* env = std::getenv("BB_CS_BONE_CHECK");
        return env ? std::strtoull(env, nullptr, 16) : 0ull;
    }();
    if (cs_bone_check && u32(cs.pgm_hash) == u32(cs_bone_check)) {
        static u64 checked = 0, reports = 0;
        for (u32 b = 0; b < cs.buffers.size(); ++b) {
            const auto& desc = cs.buffers[b];
            if (desc.IsSpecial() || desc.is_written) continue;
            const auto sharp = desc.GetSharp(cs);
            const u32 size = sharp.GetSize();
            const VAddr address = sharp.base_address;
            if (size < 48 || size > 65536 || size % 48 || !memory->IsValidGpuMapping(address, 0) ||
                memory->ClampRangeSize(address, size) != size) {
                continue;
            }
            ++checked;
            const auto* f = reinterpret_cast<const float*>(address);
            u32 bad = 0, zero_matrices = 0;
            for (u32 i = 0; i < size / 4; ++i) {
                bad += !(std::fabs(f[i]) < 1e5f);
            }
            for (u32 m = 0; m < size / 48; ++m) {
                bool zero = true;
                for (u32 i = 0; i < 12 && zero; ++i) zero = f[m * 12 + i] == 0.0f;
                zero_matrices += zero;
            }
            if ((bad || zero_matrices) && reports++ < 300) {
                std::string where;
                for (u32 m = 0, listed = 0; m < size / 48 && listed < 6; ++m) {
                    for (u32 i = 0; i < 12; ++i) {
                        if (!(std::fabs(f[m * 12 + i]) < 1e5f)) {
                            where += fmt::format(" m{}[{}]={:g}", m, i, f[m * 12 + i]);
                            ++listed;
                            break;
                        }
                    }
                }
                std::printf("CS bone check: frame %llu buffer %u at %#llx (%u bytes): %u bad floats, "
                            "%u of %u matrices zero, gpu modified %d (%llu checked):%s\n",
                            static_cast<unsigned long long>(BbStats::gpu_frames.load()), b,
                            static_cast<unsigned long long>(address), size, bad, zero_matrices,
                            size / 48, int(buffer_cache.IsRegionGpuModified(address, size)),
                            static_cast<unsigned long long>(checked), where.c_str());
            }
            // With BB_STALE_CHECK (flip-delimited frames): each instance's matrices against the
            // previous frame (instance = mesh, the first input buffer, and its ordinal in the
            // frame). One matrix jumping while the others barely move is printed.
            if (!StaleCheckEnabled() || cs.buffers.empty()) {
                continue;
            }
            static std::unordered_map<u64, std::vector<float>> previous;
            static std::unordered_map<VAddr, u32> ordinals;
            static u64 ordinals_frame = ~0ull, jumps = 0;
            const u64 frame = Stale().frames;
            if (frame != ordinals_frame) {
                ordinals.clear();
                ordinals_frame = frame;
            }
            const VAddr mesh = cs.buffers[0].GetSharp(cs).base_address;
            const u64 key = (mesh << 8) ^ ordinals[mesh]++;
            auto& last = previous[key];
            const u32 matrices = size / 48;
            if (last.size() == size / 4) {
                float largest = 0.0f, typical = 0.0f;
                u32 largest_at = 0;
                for (u32 m = 0; m < matrices; ++m) {
                    float diff = 0.0f;
                    for (u32 i = 0; i < 12; ++i) {
                        diff = std::max(diff, std::fabs(f[m * 12 + i] - last[m * 12 + i]));
                    }
                    if (diff > largest) {
                        largest = diff;
                        largest_at = m;
                    }
                    typical += diff / matrices;
                }
                if (largest > 1.0f && largest > 8.0f * typical && jumps++ < 300) {
                    std::printf("CS bone jump: frame %llu mesh %#llx instance %u matrix %u of %u "
                                "moved %.2f (others %.3f on average) at %#llx\n",
                                static_cast<unsigned long long>(frame),
                                static_cast<unsigned long long>(mesh), ordinals[mesh] - 1,
                                largest_at, matrices, largest, typical,
                                static_cast<unsigned long long>(address));
                }
            }
            last.assign(f, f + size / 4);
        }
    }

    if (needs_barrier || runtime.TrackerFull()) {
        runtime.FlushBarriers();
    }

    scheduler.EndRendering();
    mark();
    pipeline->BindResources(set_writes, push_data);

    const vk::Pipeline handle = pipeline->Handle();
    // bbport: workgroups compiled as smaller ones (Shader::WorkgroupSplit): that many times the
    // workgroups in X.
    const Shader::HwComputeRuntimeInfo hw_cs = {
        .workgroup_size = {cs_program.num_thread_x.full, cs_program.num_thread_y.full,
                           cs_program.num_thread_z.full},
        .indirect = false,
    };
    const u32 workgroup_split = Shader::WorkgroupSplit(cs.cs_split_eligible, hw_cs);
    const u32 dim_x = cs_program.dim_x * workgroup_split, dim_y = cs_program.dim_y,
              dim_z = cs_program.dim_z;
    if (FrameCapture::Active()) {
        FrameCapture::Dispatch(cs.pgm_hash, dim_x, dim_y, dim_z);
    }
    // bbport diagnosis: BB_FULL_BARRIER=1 — every dispatch is followed by a barrier from all
    // commands to all commands (a missing compute -> later read dependency shows as gone);
    // BB_FULL_BARRIER=2 also precedes it with one (earlier reads -> its writes).
    static const int full_barrier = [] {
        const char* env = std::getenv("BB_FULL_BARRIER");
        return env ? std::atoi(env) : 0;
    }();
    const void* checkpoint = NoteCheckpoint("dispatch", cs.pgm_hash, 0, dim_x, dim_y, dim_z, 0);
    scheduler.Record([=](vk::CommandBuffer cmdbuf) {
        const vk::MemoryBarrier2 barrier = {
            .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite | vk::AccessFlagBits2::eMemoryRead,
            .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
        };
        const vk::DependencyInfo dependency{
            .memoryBarrierCount = 1,
            .pMemoryBarriers = &barrier,
        };
        if (full_barrier >= 2) {
            cmdbuf.pipelineBarrier2(dependency);
        }
        if (checkpoint) {
            cmdbuf.setCheckpointNV(checkpoint);
        }
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, handle);
        cmdbuf.dispatch(dim_x, dim_y, dim_z);
        if (full_barrier >= 1) {
            cmdbuf.pipelineBarrier2(dependency);
        }
    });
    DebugState.IncDispatch();

    ResetBindings(true);
    scheduler.KickRecording();
    if (copy64_readback) {
        scheduler.Flush();
    }
}

void Rasterizer::DispatchIndirect(VAddr address, u32 offset, u32 size) {
    RENDERER_TRACE;
    // bbport: handed to the recording thread like direct dispatches.
    const bool pipelined = UseDrawPipe() && !BbToggle::Disabled(BbToggle::PipelinedIndirectDraws);
    if (!pipelined) {
        DrainDrawPipe();
    }
    const ComputePipeline* pipeline = pipeline_cache.GetComputePipeline(true);
    if (!pipeline) {
        return;
    }
    if (pipelined) {
        const IndirectDraw indirect = {address + offset, 0, size, 1};
        PostDraw(pipeline, nullptr, false, 0, &CsRegs(), &indirect);
        return;
    }
    DispatchIndirectRecord(pipeline, address + offset, size);
}

void Rasterizer::DispatchIndirectRecord(const ComputePipeline* pipeline, VAddr address,
                                        u32 size) {
    const auto& cs = pipeline->GetStage(Shader::SwStage::Compute);
    ChainScope chain_scope{BeginAsyncChain(cs, address, size) ? &scheduler : nullptr,
                           static_cast<u32>(cs.pgm_hash)};
    scheduler.PopPendingOperations();
    const u32 offset = 0;

    if (!BindResources(pipeline)) {
        return;
    }

    const auto [buffer, base] = buffer_cache.ObtainBuffer(address + offset, size, false);
    needs_barrier |= runtime.IsBufferAccessed(buffer, base, size);

    if (needs_barrier) {
        runtime.FlushBarriers();
    }

    scheduler.EndRendering();
    pipeline->BindResources(set_writes, push_data);

    const vk::Pipeline handle = pipeline->Handle();
    const vk::Buffer args = buffer->Handle();
    const u64 args_offset = base;
    const void* checkpoint =
        NoteCheckpoint("indirect dispatch", pipeline->GetStage(Shader::SwStage::Compute).pgm_hash,
                       0, size, 0, 0, address + offset);
    scheduler.Record([=](vk::CommandBuffer cmdbuf) {
        if (checkpoint) {
            cmdbuf.setCheckpointNV(checkpoint);
        }
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, handle);
        cmdbuf.dispatchIndirect(args, args_offset);
    });
    DebugState.IncDispatch();

    ResetBindings(true);
    scheduler.KickRecording();
}

void Rasterizer::MaybeSubmitEarly() {
    // bbport (from the Bloodborne port, 5571243 and 453c6c5): the GPU thread submitted a frame's
    // work once, at its end, so the GPU began only after the whole frame was recorded, and the
    // read backs of Uncharted 2's fixes waited for all of it. Now what is recorded goes at least
    // every millisecond and 48 draws. Off on AMD, where it was slower in Bloodborne (RX 9070 XT:
    // 106 -> 90 FPS); BB_EARLY_SUBMIT=force turns it on there too, 0 off everywhere. On by
    // default: U3 Cartagena square (RTX 5080) 94.7 -> 102.4 FPS median, slowest 5 s 59.7 -> 94.3;
    // U2 on an RTX 4070 Laptop 56.3 -> 67.9 (mato215).
    static const bool enabled = [this] {
        const char* env = std::getenv("BB_EARLY_SUBMIT");
        const bool force = env && std::strcmp(env, "force") == 0;
        if (env && env[0] == '0') {
            std::printf("Early submit: off (BB_EARLY_SUBMIT=0)\n");
            return false;
        }
        if (instance.GetVendorID() == 0x1002 && !force) {
            std::printf("Early submit: off on AMD (slower there; BB_EARLY_SUBMIT=force turns it on)\n");
            return false;
        }
        std::printf("Early submit: on\n");
        return true;
    }();
    if (!enabled) {
        return;
    }
    // At least a millisecond of recording and a few draws per part: each submission waits for
    // the recording thread, so many small ones would cost more than the GPU gains.
    constexpr u32 MinDraws = 48;
    constexpr auto MinTime = std::chrono::microseconds(1000);
    if (++draws_since_submit < MinDraws) {
        return;
    }
    if (std::chrono::steady_clock::now() - last_submit < MinTime) {
        return;
    }
    Flush();
}

u64 Rasterizer::Flush() {
    draws_since_submit = 0;
    last_submit = std::chrono::steady_clock::now();
    DrainDrawPipe();
    const u64 current_tick = scheduler.CurrentTick();
    SubmitInfo info{};
    scheduler.Flush(info);
    return current_tick;
}

void Rasterizer::Finish() {
    DrainDrawPipe();
    scheduler.Finish();
}

void Rasterizer::OnSubmit() {
    DrainDrawPipe();
    // bbport: with the draw pipe drained, nothing else binds arena memory meanwhile.
    buffer_cache.ReclaimArenaMemory();
    if (fault_process_pending) {
        fault_process_pending = false;
        buffer_cache.ProcessFaultBuffer();
    }
    texture_cache.ProcessDownloadImages();
    texture_cache.UpdateButtonPrompts();
    texture_cache.RunGarbageCollector();
    runtime.TickFrame();
}

const PreparedStage* Rasterizer::FindPreparedStage(const Shader::Info& stage) const {
    // Sharps a draw-preparation worker read from the same flattened user data.
    if (!bind_prepared || BbToggle::Disabled(BbToggle::PreparedResources)) {
        return nullptr;
    }
    for (u32 i = 0; i < bind_prepared->num_stages; ++i) {
        const auto& candidate = bind_prepared->stages[i];
        if (&candidate.program->info == &stage &&
            candidate.num_images == stage.images.size() &&
            candidate.num_samplers == stage.samplers.size() &&
            candidate.num_buffers == stage.buffers.size()) {
            return &candidate;
        }
    }
    return nullptr;
}

bool Rasterizer::BindHelperWanted() {
    // A spinning helper pays off only with cores to spare (the recording thread spins too).
    const char* env = std::getenv("BB_TEXTURE_HELPER");
    if (env && env[0]) {
        return env[0] == '1';
    }
    // Measured neutral on 16 threads (docs/parallel_gpu.md): opt-in.
    return false;
}

bool Rasterizer::DrawsToDisplayForIcons() const {
    if (!FrameCapture::CollectingIcons()) {
        return false;
    }
    const auto& regs = Regs();
    return regs.color_buffers[0] && FrameCapture::IsDisplayBuffer(regs.color_buffers[0].Address());
}

bool Rasterizer::HelperEligible(const Pipeline* pipeline) const {
    if (pipeline->IsCompute() || !bind_helper.Available() || FrameCapture::Active() ||
        DrawsToDisplayForIcons() ||
        BbToggle::Disabled(BbToggle::TextureBindHelper) ||
        BbToggle::Disabled(BbToggle::TextureBindingMemo) ||
        BbToggle::Disabled(BbToggle::UpdateImageFastPath)) {
        return false;
    }
    for (const auto* stage : pipeline->GetStages()) {
        if (!stage) {
            continue;
        }
        // Mip arrays make the descriptor layout depend on the T#s.
        for (const auto& image : stage->images) {
            if (image.mip_fallback_mode != Shader::MipStorageFallbackMode::None) {
                return false;
            }
        }
        // Storage writes invalidate cached images from the buffer side.
        for (const auto& buffer : stage->buffers) {
            if (!buffer.IsSpecial() && buffer.is_written) {
                return false;
            }
        }
    }
    return true;
}

bool Rasterizer::TexturesBindableOnHelper(const Shader::Info& stage,
                                          const PreparedStage* prepared) {
    const u64 generation = texture_cache.RegistryGeneration();
    for (u32 image_index = 0; image_index < stage.images.size(); ++image_index) {
        const auto& image_desc = stage.images[image_index];
        if (image_desc.is_written) {
            return false;
        }
        const auto tsharp =
            prepared ? prepared->image_sharps[image_index] : image_desc.GetSharp(stage);
        const auto data_fmt = tsharp.GetDataFmt();
        const auto num_fmt = tsharp.GetNumberFmt();
        if (tsharp.Address() == 0 || data_fmt == AmdGpu::DataFormat::FormatInvalid ||
            !memory->IsValidGpuMapping(tsharp.Address(), 0) ||
            !IsKnownFormat(data_fmt, num_fmt)) {
            continue; // null descriptor
        }
        const auto& entry =
            prepared ? CachedImageDescEntry(tsharp, image_desc, prepared->image_hashes[image_index])
                     : CachedImageDescEntry(tsharp, image_desc);
        if (entry.found_generation != generation) {
            return false;
        }
        VideoCore::ImageId image_id = entry.found_id;
        auto* image = &texture_cache.GetImage(image_id);
        if (const auto depth_image_id =
                texture_cache.GetAssociatedDepth(*image, entry.found_desc.view_info.format)) {
            image_id = depth_image_id;
            image = &texture_cache.GetImage(image_id);
        }
        if (image->binding.needs_rebind || !texture_cache.IsUpToDate(image_id) ||
            scene_targets->Tracks(image->image_uid) ||
            (upscaler->Enabled() && upscaler->RedirectsSampled(image_id))) {
            return false;
        }
    }
    return true;
}

void Rasterizer::RunTextureTask(void* context) {
    auto& self = *static_cast<Rasterizer*>(context);
    auto& task = self.texture_task;
    for (u32 i = 0; i < task.count; ++i) {
        auto& stage = task.stages[i];
        if (!self.TexturesBindableOnHelper(*stage.info, stage.prepared)) {
            return;
        }
        auto binding = stage.binding;
        u32 write_index = stage.write_index;
        self.BindTextures(*stage.info, stage.prepared, binding, write_index, task.barrier, true);
        task.completed = i + 1;
    }
}

void Rasterizer::JoinBindHelper(void* context) {
    if (!BindHelper::OnHelper()) {
        static_cast<Rasterizer*>(context)->bind_helper.Join();
    }
}

bool Rasterizer::BindResources(const Pipeline* pipeline) {
    if (IsComputeImageCopy(pipeline) || IsComputeMetaClear(pipeline) ||
        IsComputeImageClear(pipeline)) {
        return false;
    }

    set_write_index = 0;
    set_writes.clear();
    buffer_infos.clear();
    image_infos.clear();
    // bbport: G-buffer passes sample material textures for a scene rendered below the output
    // size; the temporal upscaler restores the detail of the output's mip level (FSR guide:
    // log2(render / output)). Shadows, post-processing and UI keep the guest's bias.
    sampler_lod_bias = 0.0f;
    if (!pipeline->IsCompute() && !BbToggle::Disabled(BbToggle::SceneMipBias) &&
        std::popcount(static_cast<const GraphicsPipeline*>(pipeline)->GetGraphicsKey().mrt_mask &
                      0xff) >= 5) {
        sampler_lod_bias = upscaler->SceneMipBias();
        static float reported = 0.0f;
        if (sampler_lod_bias != reported) {
            reported = sampler_lod_bias;
            std::printf("Upscaler: scene texture LOD bias %.2f\n", sampler_lod_bias);
        }
    }

    bool uses_dma = false;

    static const bool stats = std::getenv("BB_FRAME_STATS") != nullptr;
    if (stats && ((helper_full + helper_partial + helper_serial) & 1023) == 0) {
        static auto window = std::chrono::steady_clock::now();
        const auto now = std::chrono::steady_clock::now();
        if (now - window >= std::chrono::seconds(5)) {
            window = now;
            const double forks = std::max<double>(1, helper_full + helper_partial);
            std::printf("Texture helper: %llu binds in parallel, %llu partly, %llu serial; "
                        "per fork %.0f cycles helper task, %.0f cycles GPU thread wait\n",
                        static_cast<unsigned long long>(helper_full),
                        static_cast<unsigned long long>(helper_partial),
                        static_cast<unsigned long long>(helper_serial),
                        bind_helper.task_cycles.exchange(0) / forks,
                        bind_helper.wait_cycles / forks);
            bind_helper.wait_cycles = 0;
            helper_full = helper_partial = helper_serial = 0;
        }
    }

    // Bind resource buffers and textures.
    Shader::Backend::Bindings binding{};
    push_data = MakeUserData(Regs());
    if (!HelperEligible(pipeline)) {
        ++helper_serial;
        for (const auto* stage : pipeline->GetStages()) {
            if (!stage) {
                continue;
            }
            set_writes.resize(set_writes.size() + stage->buffers.size() + stage->images.size() +
                              stage->samplers.size());
            stage->PushUd(binding, push_data);
            const PreparedStage* prepared = FindPreparedStage(*stage);
            BindBuffers(*stage, prepared, binding, push_data, set_write_index);
            BindTextures(*stage, prepared, binding, set_write_index, needs_barrier);
            uses_dma |= stage->uses_dma;
        }
    } else {
        // bbport: textures on the helper, buffers here. Without mip arrays every stage's
        // descriptors are [buffers][images][samplers], one each, so both sides know their
        // binding numbers and descriptor write slots up front.
        struct BufferStage {
            const Shader::Info* info;
            const PreparedStage* prepared;
            Shader::Backend::Bindings binding;
            u32 write_index;
        };
        std::array<BufferStage, Shader::MaxStageTypes> buffer_stages;
        auto& task = texture_task;
        task.count = 0;
        task.completed = 0;
        task.barrier = false;
        for (const auto* stage : pipeline->GetStages()) {
            if (!stage) {
                continue;
            }
            const u32 num_buffers = static_cast<u32>(stage->buffers.size());
            const u32 num_descriptors =
                num_buffers + static_cast<u32>(stage->images.size() + stage->samplers.size());
            set_writes.resize(set_writes.size() + num_descriptors);
            stage->PushUd(binding, push_data);
            const PreparedStage* prepared = FindPreparedStage(*stage);
            buffer_stages[task.count] = {stage, prepared, binding, set_write_index};
            auto texture_binding = binding;
            texture_binding.buffer += num_buffers;
            texture_binding.unified += num_buffers;
            task.stages[task.count] = {stage, prepared, texture_binding,
                                       set_write_index + num_buffers};
            ++task.count;
            binding.buffer += num_buffers;
            binding.unified += num_descriptors;
            set_write_index += num_descriptors;
            uses_dma |= stage->uses_dma;
        }
        bind_helper.Fork(&RunTextureTask, this);
        for (u32 i = 0; i < task.count; ++i) {
            auto& stage = buffer_stages[i];
            BindBuffers(*stage.info, stage.prepared, stage.binding, push_data, stage.write_index);
        }
        if (draw_inputs.pending && !BbToggle::Disabled(BbToggle::EarlyDrawInputs)) {
            ResolveVertexBuffers(draw_inputs.pipeline, draw_inputs.prepared);
            if (draw_inputs.is_indexed) {
                ResolveIndexBuffer(draw_inputs.index_offset);
            }
            draw_inputs.resolved = true;
        }
        bind_helper.Join();
        needs_barrier |= task.barrier;
        ++(task.completed == task.count ? helper_full
                                        : task.completed ? helper_partial : helper_serial);
        // Stages the helper left (an image needing work that records commands).
        for (u32 i = task.completed; i < task.count; ++i) {
            auto& stage = task.stages[i];
            u32 write_index = stage.write_index;
            BindTextures(*stage.info, stage.prepared, stage.binding, write_index, needs_barrier);
        }
    }

    if (uses_dma) {
        buffer_cache.SynchronizeDmaBuffers();
        fault_process_pending = true;
    }

    return true;
}

void Rasterizer::BindVertexBuffers(const GraphicsPipeline* pipeline, const PreparedDraw* prepared) {
    ResolveVertexBuffers(pipeline, prepared);
    EmitVertexBuffers();
}

void Rasterizer::EmitVertexBuffers() {
    // bbport: only the used entries go into the recording chunk (the static vectors hold 32 of
    // each: ~3 KiB copied per draw).
    auto& v = vertex_binds;
    const bool dynamic_input = instance.IsVertexInputDynamicState();
    const u32 num_buffers = v.num_buffers;
    scheduler.ReserveRecordData(
        v.bindings.size() * sizeof(v.bindings[0]) + v.attributes.size() * sizeof(v.attributes[0]) +
        num_buffers * (sizeof(vk::Buffer) + 3 * sizeof(vk::DeviceSize)) + 128);
    if (dynamic_input) {
        scheduler.Record([bindings = scheduler.RecordData(std::span<const vk::VertexInputBindingDescription2EXT>{v.bindings.data(), v.bindings.size()}),
                          attributes = scheduler.RecordData(std::span<const vk::VertexInputAttributeDescription2EXT>{
                              v.attributes.data(), v.attributes.size()})](
                             vk::CommandBuffer cmdbuf) {
            cmdbuf.setVertexInputEXT(bindings, attributes);
        });
    }
    if (num_buffers == 0) {
        return;
    }
    const auto buffers = scheduler.RecordData(std::span<const vk::Buffer>{v.host_buffers.data(), num_buffers});
    const auto offsets = scheduler.RecordData(std::span<const vk::DeviceSize>{v.host_offsets.data(), num_buffers});
    if (dynamic_input) {
        scheduler.Record([num_buffers, buffers, offsets](vk::CommandBuffer cmdbuf) {
            cmdbuf.bindVertexBuffers(0, num_buffers, buffers.data(), offsets.data());
        });
        return;
    }
    const auto sizes = scheduler.RecordData(std::span<const vk::DeviceSize>{v.host_sizes.data(), num_buffers});
    const auto strides = scheduler.RecordData(std::span<const vk::DeviceSize>{v.host_strides.data(), num_buffers});
    scheduler.Record([num_buffers, buffers, offsets, sizes, strides](vk::CommandBuffer cmdbuf) {
        cmdbuf.bindVertexBuffers2(0, num_buffers, buffers.data(), offsets.data(), sizes.data(),
                                  strides.data());
    });
}

void Rasterizer::ResolveVertexBuffers(const GraphicsPipeline* pipeline,
                                      const PreparedDraw* prepared) {
    const auto& regs = Regs();
    auto& v = vertex_binds;
    v.num_buffers = 0;
    v.host_buffers.clear();
    v.host_offsets.clear();
    v.host_sizes.clear();
    v.host_strides.clear();
    auto& attributes = v.attributes;
    auto& bindings = v.bindings;
    attributes.clear();
    bindings.clear();
    VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT> divisors;
    VertexInputs<AmdGpu::Buffer> guest_buffers;
    // Inputs a draw-preparation worker read from the same registers and (verified) user data.
    const auto& fetch = pipeline->GetFetchShader();
    const PreparedVertexInputs* ready =
        prepared && prepared->vertex.valid && instance.IsVertexInputDynamicState() && fetch &&
                fetch->attributes.size() == prepared->vertex.count && !FrameCapture::Active() &&
                !BbToggle::Disabled(BbToggle::PreparedResources)
            ? &prepared->vertex
            : nullptr;
    if (ready) {
        attributes.assign(ready->attributes, ready->attributes + ready->count);
        bindings.assign(ready->bindings, ready->bindings + ready->count);
        guest_buffers.assign(ready->buffers, ready->buffers + ready->count);
    } else {
        pipeline->GetVertexInputs(attributes, bindings, divisors, guest_buffers,
                                  regs.vgt_instance_step_rate_0, regs.vgt_instance_step_rate_1);
    }

    if (bindings.empty()) {
        // If there are no bindings, there is nothing further to do.
        return;
    }
    if (StaleCheckEnabled()) {
        for (const auto& vb : guest_buffers) {
            CheckStaleRead(vb.base_address, vb.GetSize(),
                           u32(pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash));
        }
    }
    if (motion_draw && !guest_buffers.empty()) {
        // Include every stream: identical position buffers can be paired with different
        // skinning/instance data. Index topology and base offsets are matched separately.
        motion_geometry = ready ? ready->buffers_hash
                                : XXH3_64bits(guest_buffers.data(),
                                              guest_buffers.size() * sizeof(AmdGpu::Buffer));
    }
    // Object motion research: vertex streams of G-buffer draws.
    if (FrameCapture::Active() && gbuffer_draw) {
        for (const auto& vb : guest_buffers) {
            char note[128];
            std::snprintf(note, sizeof(note), "\n  gb vb at %#llx size %u stride %u",
                          (unsigned long long)vb.base_address, u32(vb.GetSize()),
                          u32(vb.GetStride()));
            FrameCapture::Note(note);
        }
    }

    struct BufferRange {
        VAddr base_address;
        VAddr end_address;
        const VideoCore::Buffer* buffer;
        u64 offset;

        [[nodiscard]] size_t GetSize() const {
            return end_address - base_address;
        }
    };

    // Build list of ranges covering the requested buffers
    VertexInputs<BufferRange> ranges{};
    VertexInputs<BufferRange> ranges_merged{};
    if (ready) {
        for (u32 i = 0; i < ready->num_ranges; ++i) {
            ranges_merged.emplace_back(ready->ranges[i].base, ready->ranges[i].end);
        }
    } else {
        for (const auto& buffer : guest_buffers) {
            if (buffer.base_address != 0 && buffer.GetSize() > 0) {
                ranges.emplace_back(buffer.base_address, buffer.base_address + buffer.GetSize());
            }
        }
    }

    // Merge connecting ranges together
    if (!ranges.empty()) {
        std::ranges::sort(ranges, [](const BufferRange& lhv, const BufferRange& rhv) {
            return lhv.base_address < rhv.base_address;
        });
        ranges_merged.emplace_back(ranges[0]);
        for (auto range : ranges) {
            auto& prev_range = ranges_merged.back();
            if (prev_range.end_address < range.base_address) {
                ranges_merged.emplace_back(range);
            } else {
                prev_range.end_address = std::max(prev_range.end_address, range.end_address);
            }
        }
    }

    // Map buffers for merged ranges
    static const bool force_vb_upload = std::getenv("BB_FORCE_VB_UPLOAD") != nullptr;
    const bool force_this_draw =
        force_vb_upload || (ForceUploadVs(false) && ForceUploadVs(false) == current_vs_hash);
    for (auto& range : ranges_merged) {
        const u64 size = memory->ClampRangeSize(range.base_address, range.GetSize());
        if (force_this_draw) {
            buffer_cache.ForceUpload(range.base_address, size);
        }
        std::tie(range.buffer, range.offset) =
            buffer_cache.ObtainBuffer(range.base_address, size, false);
        needs_barrier |= runtime.IsBufferAccessed(range.buffer, range.offset, size);
    }

    // Bind vertex buffers
    auto& host_buffers = v.host_buffers;
    auto& host_offsets = v.host_offsets;
    auto& host_sizes = v.host_sizes;
    auto& host_strides = v.host_strides;
    u32 stream_with_memory = 0;
    for (const auto& buffer : guest_buffers) {
        if (buffer.base_address != 0 && buffer.GetSize() > 0) {
            const auto host_buffer_info =
                ready ? ranges_merged.begin() + ready->range_index[stream_with_memory++]
                      : std::ranges::find_if(ranges_merged, [&](const BufferRange& range) {
                            return buffer.base_address >= range.base_address &&
                                   buffer.base_address < range.end_address;
                        });
            ASSERT(host_buffer_info != ranges_merged.cend());
            host_buffers.emplace_back(host_buffer_info->buffer->Handle());
            host_offsets.push_back(host_buffer_info->offset + buffer.base_address -
                                   host_buffer_info->base_address);
        } else {
            host_buffers.emplace_back(VK_NULL_HANDLE);
            host_offsets.push_back(0);
        }
        host_sizes.push_back(buffer.GetSize());
        host_strides.push_back(LiverpoolToVK::VertexInputStride(buffer));
    }

    v.num_buffers = static_cast<u32>(guest_buffers.size());
}

void Rasterizer::BindIndexBuffer(u32 index_offset) {
    ResolveIndexBuffer(index_offset);
    EmitIndexBuffer();
}

void Rasterizer::EmitIndexBuffer() {
    scheduler.Record([handle = index_bind.handle, offset = index_bind.offset,
                      type = index_bind.type](vk::CommandBuffer cmdbuf) {
        cmdbuf.bindIndexBuffer(handle, offset, type);
    });
}

void Rasterizer::ResolveIndexBuffer(u32 index_offset) {
    const auto& regs = Regs();

    // Figure out index type and size.
    const bool is_index16 = regs.index_buffer_type.index_type == AmdGpu::IndexType::Index16;
    const vk::IndexType index_type = is_index16 ? vk::IndexType::eUint16 : vk::IndexType::eUint32;
    const u32 index_size = is_index16 ? sizeof(u16) : sizeof(u32);
    const VAddr index_address =
        regs.index_base_address.Address<VAddr>() + index_offset * index_size;

    // Bind index buffer.
    const u32 index_buffer_size = regs.num_indices * index_size;
    static const bool force_ib_upload = std::getenv("BB_FORCE_VB_UPLOAD") != nullptr;
    if (force_ib_upload || (ForceUploadVs(true) && ForceUploadVs(true) == current_vs_hash)) {
        buffer_cache.ForceUpload(index_address, index_buffer_size);
    }
    const auto [buffer, offset] =
        buffer_cache.ObtainBuffer(index_address, index_buffer_size, false);
    needs_barrier |= runtime.IsBufferAccessed(buffer, offset, index_buffer_size);
    index_bind = {buffer->Handle(), offset, index_type};
}

void Rasterizer::ResetBindings(bool is_compute) {
    for (auto& image_id : bound_images) {
        texture_cache.GetImage(image_id).binding = {};
    }
    // bbport (UntrackedStreamReads): the stream buffer is written by the host only, at a new
    // offset every time, and never by the GPU; its reads need no barrier tracking (U1 chapter 2:
    // the read inserts were ~7% of the draw recording thread).
    const VideoCore::Buffer* stream =
        BbToggle::Disabled(BbToggle::UntrackedStreamReads) ? nullptr
                                                           : &buffer_cache.GetStreamBuffer();
    for (const auto [buffer, offset, size, is_written] : bound_buffers) {
        if (buffer == stream && !is_written) {
            continue;
        }
        const auto dst_stage = is_compute ? vk::PipelineStageFlagBits2::eComputeShader
                                          : vk::PipelineStageFlagBits2::eAllGraphics;
        const auto write_flag =
            is_written ? vk::AccessFlagBits2::eShaderWrite : vk::AccessFlagBits2::eNone;
        runtime.AccessBuffer(buffer, offset, size, dst_stage,
                             vk::AccessFlagBits2::eShaderRead | write_flag);
    }
    bound_images.clear();
    bound_buffers.clear();
    num_checkpoint_buffers = 0;
    needs_barrier = false;
}

bool Rasterizer::IsComputeMetaClear(const Pipeline* pipeline) {
    if (!pipeline->IsCompute()) {
        return false;
    }

    // Most of the time when a metadata is updated with a shader it gets cleared. It means
    // we can skip the whole dispatch and update the tracked state instead. Also, it is not
    // intended to be consumed and in such rare cases (e.g. HTile introspection, CRAA) we
    // will need its full emulation anyways.
    const auto& info = pipeline->GetStage(Shader::SwStage::Compute);

    // Assume if a shader reads metadata, it is a copy shader.
    for (const auto& desc : info.buffers) {
        const VAddr address = desc.GetSharp(info).base_address;
        if (!desc.IsSpecial() && !desc.is_written && texture_cache.IsMeta(address)) {
            return false;
        }
    }

    // Metadata surfaces are tiled and thus need address calculation to be written properly.
    // If a shader wants to encode HTILE, for example, from a depth image it will have to compute
    // proper tile address from dispatch invocation id. This address calculation contains an xor
    // operation so use it as a heuristic for metadata writes that are probably not clears.
    if (!info.has_bitwise_xor) {
        // Assume if a shader writes metadata without address calculation, it is a clear shader.
        for (const auto& desc : info.buffers) {
            const VAddr address = desc.GetSharp(info).base_address;
            if (!desc.IsSpecial() && desc.is_written && texture_cache.ClearMeta(address)) {
                // Assume all slices were updates
                LOG_TRACE(Render_Vulkan, "Metadata update skipped");
                return true;
            }
        }
    }
    return false;
}

bool Rasterizer::IsComputeImageCopy(const Pipeline* pipeline) {
    if (!pipeline->IsCompute()) {
        return false;
    }

    // Ensure shader only has 2 bound buffers
    const auto& cs_pgm = CsRegs();
    const auto& info = pipeline->GetStage(Shader::SwStage::Compute);
    if (cs_pgm.num_thread_x.full != 64 || info.buffers.size() != 2 || !info.images.empty()) {
        return false;
    }

    // Those 2 buffers must both be formatted. One must be source and another destination.
    const auto& desc0 = info.buffers[0];
    const auto& desc1 = info.buffers[1];
    if (!desc0.is_formatted || !desc1.is_formatted || desc0.is_written == desc1.is_written) {
        return false;
    }

    // Buffers must have the same size and each thread of the dispatch must copy 1 dword of data
    const AmdGpu::Buffer buf0 = desc0.GetSharp(info);
    const AmdGpu::Buffer buf1 = desc1.GetSharp(info);
    if (buf0.GetSize() != buf1.GetSize() || cs_pgm.dim_x != (buf0.GetSize() / 256)) {
        return false;
    }

    // Find images the buffer alias
    const auto image0_id = texture_cache.FindImageFromRange(buf0.base_address, buf0.GetSize());
    if (!image0_id) {
        return false;
    }
    const auto image1_id =
        texture_cache.FindImageFromRange(buf1.base_address, buf1.GetSize(), false);
    if (!image1_id) {
        return false;
    }

    // Image copy must be valid
    VideoCore::Image& image0 = texture_cache.GetImage(image0_id);
    VideoCore::Image& image1 = texture_cache.GetImage(image1_id);
    if (image0.info.guest_size != image1.info.guest_size ||
        image0.info.pitch != image1.info.pitch || image0.info.guest_size != buf0.GetSize() ||
        image0.info.num_bits != image1.info.num_bits) {
        return false;
    }

    // Perform image copy
    VideoCore::Image& src_image = desc0.is_written ? image1 : image0;
    VideoCore::Image& dst_image = desc0.is_written ? image0 : image1;
    runtime.CopyColorAndDepth(&src_image, &dst_image);
    return true;
}

bool Rasterizer::IsComputeImageClear(const Pipeline* pipeline) {
    if (!pipeline->IsCompute()) {
        return false;
    }

    // Ensure shader only has 2 bound buffers
    const auto& cs_pgm = CsRegs();
    const auto& info = pipeline->GetStage(Shader::SwStage::Compute);
    if (cs_pgm.num_thread_x.full != 64 || info.buffers.size() != 2 || !info.images.empty()) {
        return false;
    }

    // From those 2 buffers, first must hold the clear vector and second the image being cleared
    const auto& desc0 = info.buffers[0];
    const auto& desc1 = info.buffers[1];
    if (desc0.is_formatted || !desc1.is_formatted || desc0.is_written || !desc1.is_written) {
        return false;
    }

    // First buffer must have size of vec4 and second the size of a single layer
    const AmdGpu::Buffer buf0 = desc0.GetSharp(info);
    const AmdGpu::Buffer buf1 = desc1.GetSharp(info);
    const u32 buf1_bpp = AmdGpu::NumBitsPerBlock(buf1.GetDataFmt());
    if (buf0.GetSize() != 16 || (cs_pgm.dim_x * 128ULL * (buf1_bpp / 8)) != buf1.GetSize()) {
        return false;
    }

    // Find image the buffer alias
    const auto image1_id =
        texture_cache.FindImageFromRange(buf1.base_address, buf1.GetSize(), false);
    if (!image1_id) {
        return false;
    }

    // Image clear must be valid
    VideoCore::Image& image1 = texture_cache.GetImage(image1_id);
    if (image1.info.guest_size != buf1.GetSize() || image1.info.num_bits != buf1_bpp ||
        image1.info.props.is_depth) {
        return false;
    }

    // Perform image clear
    const float* values = reinterpret_cast<float*>(buf0.base_address);
    const vk::ClearValue clear = {
        .color = {.float32 = std::array<float, 4>{values[0], values[1], values[2], values[3]}},
    };
    const VideoCore::SubresourceRange range = {
        .base =
            {
                .level = 0,
                .layer = 0,
            },
        .extent = image1.info.resources,
    };
    runtime.ClearImage(&image1, range, clear);
    return true;
}

namespace {
/// bbport diagnosis: BB_WATCH_GPU_WRITE=<address>: GPU writes into the 4 KiB from there are printed.
VAddr WatchedGpuWrite() {
    static const VAddr value = [] {
        const char* env = std::getenv("BB_WATCH_GPU_WRITE");
        return env ? VAddr(std::strtoull(env, nullptr, 16)) : VAddr{0};
    }();
    return value;
}
} // namespace

void Rasterizer::BindBuffers(const Shader::Info& stage, const PreparedStage* prepared,
                             Shader::Backend::Bindings& binding,
                             Shader::PushData& push_data, u32& write_index) {
    const u64 alignment = instance.StorageMinAlignment();
    // bbport diagnosis: BB_TRACE_BUFFERS=<hash> prints the V# of every buffer binding of that
    // shader and the first bytes of guest memory behind it (first 6 draws).
    static const u64 trace_hash = [] {
        const char* env = std::getenv("BB_TRACE_BUFFERS");
        return env ? std::strtoull(env, nullptr, 16) : 0ull;
    }();
    if (trace_hash && u32(stage.pgm_hash) == u32(trace_hash)) {
        static std::atomic<u32> traced{0};
        if (traced.fetch_add(1, std::memory_order_relaxed) < 6) {
            for (u32 i = 0; i < stage.buffers.size(); ++i) {
                if (stage.buffers[i].IsSpecial()) {
                    continue;
                }
                const auto v = prepared ? prepared->buffer_sharps[i] : stage.buffers[i].GetSharp(stage);
                std::printf("Trace %08x buffer %u: at 0x%llx stride %u records %u dfmt %u nfmt %u "
                            "written %d:", u32(stage.pgm_hash), i,
                            static_cast<unsigned long long>(v.base_address), u32(v.GetStride()),
                            u32(v.num_records), u32(v.GetDataFmt()), u32(v.GetNumberFmt()),
                            int(stage.buffers[i].is_written));
                if (v.base_address && memory->IsValidGpuMapping(v.base_address, 64)) {
                    const auto* words = reinterpret_cast<const u32*>(v.base_address);
                    for (u32 w = 0; w < 15; ++w) {
                        std::printf(" %08x", words[w]);
                    }
                }
                std::printf("\n");
            }
            const auto ud = stage.UserData();
            std::printf("Trace %08x user data:", u32(stage.pgm_hash));
            for (u32 w = 0; w < ud.size() && w < 16; ++w) {
                std::printf(" %08x", ud[w]);
            }
            std::printf("\n");
            std::fflush(stdout);
        }
    }
    // bbport: the bytes of a written buffer tracked for barriers. Interleaved outputs (U2's
    // skinning shader: one V# per vertex attribute at +0/+12/+20, all with the same stride and
    // record count) each claim stride * records bytes from their own base, so the later
    // attributes reach up to a stride past the vertices, into the next mesh's output: each of
    // ~1200 dispatches a frame got a full barrier against the one before. Such a view only
    // writes its attribute inside each record, so its range ends where the records of the
    // lowest view end. Toggle bit InterleavedWriteRanges: the full range as before.
    const auto tracked_size = [&](u32 index, const auto& v, u64 size) -> u64 {
        if (!stage.buffers[index].is_written || v.GetStride() == 0 ||
            BbToggle::Disabled(BbToggle::InterleavedWriteRanges)) {
            return size;
        }
        VAddr lowest = v.base_address;
        for (u32 i = 0; i < stage.buffers.size(); ++i) {
            const auto& other = stage.buffers[i];
            if (i == index || other.IsSpecial() || !other.is_written) {
                continue;
            }
            const auto o = prepared ? prepared->buffer_sharps[i] : other.GetSharp(stage);
            if (o.GetStride() == v.GetStride() && o.num_records == v.num_records &&
                o.base_address < lowest && v.base_address - o.base_address < v.GetStride()) {
                lowest = o.base_address;
            }
        }
        const u64 shift = v.base_address - lowest;
        return shift < size ? size - shift : size;
    };
    for (u32 buffer_index = 0; buffer_index < stage.buffers.size(); ++buffer_index) {
        const auto& desc = stage.buffers[buffer_index];
        const RingBinding* ring = num_ring_stages ? FindRingBinding(stage, buffer_index) : nullptr;
        if (ring) {
            // Copied by the GPU command thread into the constant ring (read-only).
            static const bool ring_check = std::getenv("BB_RING_CHECK") != nullptr;
            if (ring_check && !desc.IsSpecial() && memory->IsValidGpuMapping(ring->address, 0)) {
                const u8* copied = constant_ring->Data(ring->offset);
                const u8* now = reinterpret_cast<const u8*>(ring->address);
                if (std::memcmp(copied, now, ring->size) != 0) {
                    u32 first = 0, count = 0;
                    for (u32 b = 0; b < ring->size; b += 4) {
                        if (std::memcmp(copied + b, now + b, 4) != 0) {
                            first = count++ ? first : b;
                        }
                    }
                    static std::atomic<u32> reports{0};
                    if (reports.fetch_add(1) < 400) {
                        std::printf("Ring check: shader %08x buffer %u at %#llx size %u: %u words "
                                    "changed since the copy (first at +%u)\n",
                                    u32(stage.pgm_hash), buffer_index,
                                    static_cast<unsigned long long>(ring->address), ring->size,
                                    count, first);
                    }
                }
            }
            if (!desc.IsSpecial()) {
                if (ring->size == 864 && gbuffer_draw &&
                    memory->IsValidGpuMapping(ring->address, 0)) {
                    camera_motion->OnConstants(reinterpret_cast<const float*>(ring->address));
                }
                // Frame captures: constants copied into the ring (most per-pass constants).
                if (FrameCapture::Active() && ring->size <= 1024) {
                    FrameCapture::Buffer(stage.pgm_hash, binding.buffer, ring->address,
                                         constant_ring->Data(ring->offset), ring->size);
                }
                push_data.AddOffset(binding.buffer, 0);
            }
            buffer_infos.emplace_back(constant_ring->Handle(), ring->offset, ring->size);
        } else if (desc.IsSpecial()) {
            if (desc.buffer_type == Shader::BufferType::GdsBuffer) {
                const auto* gds_buf = buffer_cache.GetGdsBuffer();
                buffer_infos.emplace_back(gds_buf->Handle(), 0, gds_buf->SizeBytes());
                needs_barrier |= runtime.IsBufferAccessed(gds_buf, 0, gds_buf->SizeBytes());
            } else if (desc.buffer_type == Shader::BufferType::Flatbuf) {
                auto& vk_buffer = buffer_cache.GetStreamBuffer();
                const u32 ubo_size = stage.FlatUserData().size() * sizeof(u32);
                if (FrameCapture::Active()) {
                    FrameCapture::Buffer(stage.pgm_hash, binding.buffer, 0,
                                         stage.FlatUserData().data(), ubo_size);
                }
                const u64 offset =
                    vk_buffer.Copy(stage.FlatUserData().data(), ubo_size, alignment);
                buffer_infos.emplace_back(vk_buffer.Handle(), offset, ubo_size);
            } else if (desc.buffer_type == Shader::BufferType::ClipPlanes) {
                // Permutations compiled without enabled planes never read the buffer, so the
                // declared binding is satisfied with a null descriptor instead of a copy.
                if (Regs().clipper_control.user_clip_plane_enable == 0) {
                    buffer_infos.emplace_back(VK_NULL_HANDLE, 0, VK_WHOLE_SIZE);
                } else {
                    auto& vk_buffer = buffer_cache.GetStreamBuffer();
                    std::array<float, AmdGpu::NUM_CLIP_PLANES * 4> planes{};
                    for (u32 i = 0; i < AmdGpu::NUM_CLIP_PLANES; ++i) {
                        const auto& plane = Regs().clip_user_data[i];
                        planes[i * 4 + 0] = std::bit_cast<float>(plane.data_x);
                        planes[i * 4 + 1] = std::bit_cast<float>(plane.data_y);
                        planes[i * 4 + 2] = std::bit_cast<float>(plane.data_z);
                        planes[i * 4 + 3] = std::bit_cast<float>(plane.data_w);
                    }
                    const u32 ubo_size = static_cast<u32>(sizeof(planes));
                    const u64 offset = vk_buffer.Copy(planes.data(), ubo_size, alignment);
                    buffer_infos.emplace_back(vk_buffer.Handle(), offset, ubo_size);
                }
            } else if (desc.buffer_type == Shader::BufferType::BdaPagetable) {
                const auto* bda_buffer = buffer_cache.GetBdaPageTableBuffer();
                buffer_infos.emplace_back(bda_buffer->Handle(), 0, bda_buffer->SizeBytes());
            } else if (desc.buffer_type == Shader::BufferType::FaultBuffer) {
                const auto* fault_buffer = buffer_cache.GetFaultBuffer();
                buffer_infos.emplace_back(fault_buffer->Handle(), 0, fault_buffer->SizeBytes());
            } else if (desc.buffer_type == Shader::BufferType::SharedMemory) {
                auto& lds_buffer = buffer_cache.GetStreamBuffer();
                const auto& cs_program = CsRegs();
                const auto lds_size = cs_program.SharedMemSize() * cs_program.NumWorkgroups();
                const auto [data, offset] = lds_buffer.Map(lds_size, alignment);
                std::memset(data, 0, lds_size);
                lds_buffer.Commit();
                buffer_infos.emplace_back(lds_buffer.Handle(), offset, lds_size);
            } else {
                UNREACHABLE_MSG("Unexpected buffer type {}", u32(desc.buffer_type));
            }
        } else {
            const auto vsharp =
                prepared ? prepared->buffer_sharps[buffer_index] : desc.GetSharp(stage);
            if (vsharp.GetSize() == 864 && gbuffer_draw &&
                memory->IsValidGpuMapping(vsharp.base_address, 0)) {
                camera_motion->OnConstants(reinterpret_cast<const float*>(vsharp.base_address));
            }
            // Object motion research: the vertex shader buffers of G-buffer draws.
            if (FrameCapture::Active() && gbuffer_draw && stage.sw_stage == Shader::SwStage::Vertex &&
                vsharp.base_address != 0 && memory->IsValidGpuMapping(vsharp.base_address, 0)) {
                const auto* f = reinterpret_cast<const float*>(vsharp.base_address);
                char note[192];
                std::snprintf(note, sizeof(note),
                              "\n  gb vs %08x slot %u at %#llx size %u stride %u: %g %g %g %g",
                              u32(stage.pgm_hash), binding.buffer,
                              (unsigned long long)vsharp.base_address, u32(vsharp.GetSize()),
                              u32(vsharp.GetStride()), f[0], f[1], f[2], f[3]);
                FrameCapture::Note(note);
            }
            if (FrameCapture::Active() && vsharp.base_address != 0 && vsharp.GetSize() != 0 &&
                memory->IsValidGpuMapping(vsharp.base_address, 0)) {
                FrameCapture::Buffer(stage.pgm_hash, binding.buffer, vsharp.base_address,
                                     reinterpret_cast<const void*>(vsharp.base_address),
                                     memory->ClampRangeSize(vsharp.base_address, vsharp.GetSize()));
            }
            if (vsharp.base_address == 0 || vsharp.GetSize() == 0) {
                buffer_infos.emplace_back(VK_NULL_HANDLE, 0, VK_WHOLE_SIZE);
            } else {
                const u64 size = memory->ClampRangeSize(vsharp.base_address, vsharp.GetSize());
                if (size != vsharp.GetSize()) {
                    LOG_ERROR(Render, "Clamped size from {} to {} for stage {:#x}",
                              vsharp.GetSize(), size, stage.pgm_hash);
                }
                static const bool force_upload = std::getenv("BB_FORCE_VB_UPLOAD") != nullptr;
                if ((force_upload || (ForceUploadVs(false) &&
                                      ForceUploadVs(false) == u32(stage.pgm_hash))) &&
                    !desc.is_written) {
                    buffer_cache.ForceUpload(vsharp.base_address, size);
                }
                const auto [buffer, offset] = buffer_cache.ObtainBuffer(
                    vsharp.base_address, size, desc.is_written, desc.is_formatted);
                const u64 offset_aligned = Common::AlignDown(offset, alignment);
                const u64 adjust = offset - offset_aligned;
                if (adjust % 4 != 0) {
                    LOG_WARNING(Render_Vulkan, "Buffer binding in shader {:#x} isn't dword aligned",
                                stage.pgm_hash);
                }
                push_data.AddOffset(binding.buffer, adjust);
                buffer_infos.emplace_back(buffer->Handle(), offset_aligned, size + adjust);
                const u64 tracked = tracked_size(buffer_index, vsharp, size);
                bound_buffers.emplace_back(buffer, offset, tracked, desc.is_written);
                if (g_gpu_checkpoints && num_checkpoint_buffers < std::size(checkpoint_buffers)) {
                    checkpoint_buffers[num_checkpoint_buffers++] = {
                        vsharp.base_address, static_cast<u32>(size), desc.is_written};
                }
                if (desc.is_written) {
                    // Raw storage-buffer writes can also make an aliased cached image stale.
                    texture_cache.InvalidateMemoryFromGPU(vsharp.base_address, size);
                }
                // The stream buffer holds no GPU writes (UntrackedStreamReads, ResetBindings).
                if (desc.is_written || BbToggle::Disabled(BbToggle::UntrackedStreamReads) ||
                    buffer != &buffer_cache.GetStreamBuffer()) {
                    needs_barrier |=
                        runtime.IsBufferAccessed(buffer, offset, tracked, desc.is_written);
                }
                if (const VAddr watch = WatchedGpuWrite();
                    watch && desc.is_written && vsharp.base_address < watch + 0x1000 &&
                    watch < vsharp.base_address + size) {
                    static std::atomic<u32> reported{0};
                    if (reported.fetch_add(1, std::memory_order_relaxed) < 20) {
                        std::printf("Watch: shader %016llx (stage %u) writes buffer 0x%llx+0x%llx\n",
                                    static_cast<unsigned long long>(stage.pgm_hash),
                                    u32(stage.sw_stage), static_cast<unsigned long long>(vsharp.base_address),
                                    static_cast<unsigned long long>(size));
                    }
                }
            }
        }

        auto& set_write = set_writes[write_index++];
        set_write.dstSet = VK_NULL_HANDLE;
        set_write.dstBinding = binding.unified++;
        set_write.dstArrayElement = 0;
        set_write.descriptorCount = 1;
        set_write.descriptorType = vk::DescriptorType::eStorageBuffer;
        set_write.pBufferInfo = &buffer_infos.back();
        ++binding.buffer;
    }
}

Rasterizer::ImageDescCacheEntry& Rasterizer::CachedImageDescEntry(const AmdGpu::Image& sharp,
                                                                   const Shader::ImageResource& res,
                                                                   u64 hash) {
    std::array<u64, 4> key;
    std::memcpy(key.data(), &sharp, sizeof(key));
    const u32 flags = u32(res.is_written) | u32(res.is_depth) << 1 | u32(res.is_array) << 2;
    // Two-way set associative: a frame binds a few thousand distinct T#s.
    auto* set = &image_desc_cache[(hash % (image_desc_cache.size() / 2)) * 2];
    const auto matches = [&](const ImageDescCacheEntry& e) {
        return e.flags == flags && e.sharp == key;
    };
    const bool disabled = BbToggle::Disabled(BbToggle::ImageDescCache);
    ImageDescCacheEntry* slot = nullptr;
    if (!disabled && matches(set[0])) {
        slot = &set[0];
    } else if (!disabled && matches(set[1])) {
        slot = &set[1];
    } else {
        // Replace the least recently used way that no binding of this call points at.
        slot = set[0].last_use <= set[1].last_use ? &set[0] : &set[1];
        if (slot->pinned == bind_epoch) {
            slot = slot == &set[0] ? &set[1] : &set[0];
        }
        if (slot->pinned == bind_epoch) {
            slot = &image_desc_overflow.emplace_back();
        }
    }
    slot->last_use = ++desc_use_counter;
    auto& entry = *slot;
    if (entry.flags != flags || entry.sharp != key ||
        BbToggle::Disabled(BbToggle::ImageDescCache)) {
        entry.desc = VideoCore::TextureCache::ImageDesc{sharp, res};
        entry.sharp = key;
        entry.flags = flags;
        entry.found_generation = ~0ULL;
        entry.view_memo = {};
    }
    return entry;
}

void Rasterizer::BindTextures(const Shader::Info& stage, const PreparedStage* prepared,
                              Shader::Backend::Bindings& binding, u32& write_index,
                              bool& barrier, bool on_helper) {
    const u32 first_image_idx = image_infos.size();
    // bbport diagnosis: BB_TRACE_SHADER=<hash> prints the T# of every texture binding of that
    // shader (first 8 draws).
    static const u64 env_trace_hash = [] {
        const char* env = std::getenv("BB_TRACE_SHADER");
        return env ? std::strtoull(env, nullptr, 16) : 0ull;
    }();
    u64 trace_hash = env_trace_hash;
    u32 trace_generation = 0;
    if (LiveShaderDebugFile()) {
        auto& live = LiveDebug();
        if (const u64 live_hash = live.trace.load(std::memory_order_relaxed)) {
            trace_hash = live_hash;
            trace_generation = live.trace_generation.load(std::memory_order_relaxed);
        }
    }
    if (trace_hash && u32(stage.pgm_hash) == u32(trace_hash)) {
        // The frame with the draw is dumped too (BB_FRAME_DUMP_TRIGGER, at most every 300 ms).
        static auto last_dump = std::chrono::steady_clock::time_point{};
        static std::atomic<u32> dumps{0};
        if (const char* trigger = std::getenv("BB_FRAME_DUMP_TRIGGER");
            trigger && std::chrono::steady_clock::now() - last_dump > std::chrono::milliseconds(300) &&
            dumps.fetch_add(1, std::memory_order_relaxed) < 12) {
            last_dump = std::chrono::steady_clock::now();
            if (FILE* f = std::fopen(trigger, "wb")) {
                std::fclose(f);
            }
        }
        static std::atomic<u32> traced{0}, traced_generation{0};
        if (traced_generation.exchange(trace_generation, std::memory_order_relaxed) !=
            trace_generation) {
            traced.store(0, std::memory_order_relaxed);
        }
        if (traced.fetch_add(1, std::memory_order_relaxed) < 8) {
            for (u32 i = 0; i < stage.images.size(); ++i) {
                const auto t = prepared ? prepared->image_sharps[i] : stage.images[i].GetSharp(stage);
                std::printf("Trace %08x image %u: at 0x%llx %ux%u data %u num %u dst_sel %u%u%u%u "
                            "levels %u-%u type %u written %d\n",
                            u32(stage.pgm_hash), i, static_cast<unsigned long long>(t.Address()),
                            u32(t.width + 1), u32(t.height + 1), u32(t.data_format),
                            u32(t.num_format), u32(t.dst_sel_x), u32(t.dst_sel_y), u32(t.dst_sel_z),
                            u32(t.dst_sel_w), u32(t.base_level), u32(t.last_level), u32(t.type),
                            int(stage.images[i].is_written));
            }
            // The constant blocks behind the user data pointer (SGPR0-1): its words, and the
            // first 16 floats of the blocks its pointer pairs 2/3, 4/5 and 6/7 lead to.
            const auto ud = stage.UserData();
            if (ud.size() >= 2) {
                const VAddr p = VAddr(ud[0]) | VAddr(ud[1]) << 32;
                if (memory->IsValidGpuMapping(p, 32)) {
                    const auto* pw = reinterpret_cast<const u32*>(p);
                    std::printf("Trace %08x user data pointer 0x%llx:", u32(stage.pgm_hash),
                                static_cast<unsigned long long>(p));
                    for (u32 w = 0; w < 8; ++w) {
                        std::printf(" %08x", pw[w]);
                    }
                    std::printf("\n");
                    for (u32 pair = 2; pair < 8; pair += 2) {
                        const VAddr q = VAddr(pw[pair]) | VAddr(pw[pair + 1]) << 32;
                        if (!memory->IsValidGpuMapping(q, 64)) {
                            continue;
                        }
                        const auto* qf = reinterpret_cast<const float*>(q);
                        std::printf("Trace %08x block %u/%u at 0x%llx (gpu modified %d):",
                                    u32(stage.pgm_hash), pair, pair + 1,
                                    static_cast<unsigned long long>(q),
                                    int(buffer_cache.IsRegionGpuModified(q, 64)));
                        for (u32 w = 0; w < 16; ++w) {
                            std::printf(" %g", qf[w]);
                        }
                        std::printf("\n");
                    }
                }
            }
            for (u32 i = 0; i < stage.samplers.size(); ++i) {
                const auto s = stage.samplers[i].GetSharp(stage);
                std::printf("Trace %08x sampler %u: raw %016llx %016llx lod bias %.2f min %.2f max "
                            "%.2f mip filter %u min/mag %u/%u aniso %u perf_mip %u\n",
                            u32(stage.pgm_hash), i, static_cast<unsigned long long>(s.raw0),
                            static_cast<unsigned long long>(s.raw1), s.LodBias(), s.MinLod(),
                            s.MaxLod(), u32(s.mip_filter.Value()), u32(s.xy_min_filter.Value()),
                            u32(s.xy_mag_filter.Value()), u32(s.max_aniso.Value()),
                            u32(s.perf_mip.Value()));
            }
            std::fflush(stdout);
        }
    }
    // BB_ICON_COLLECT=1: the HUD and prompt pictures, drawn straight into a display buffer.
    const bool collect_icons =
        !on_helper && stage.sw_stage != Shader::SwStage::Compute && DrawsToDisplayForIcons();
    TextureSet* set_slot = nullptr;
    if (!on_helper && !collect_icons &&
        BindTexturesFromSet(stage, prepared, first_image_idx, barrier, set_slot)) {
        // Descriptor writes: one per image (no mip arrays in a memoized set).
        for (u32 i = 0; i < stage.images.size(); ++i) {
            auto& set_write = set_writes[write_index++];
            set_write.dstSet = VK_NULL_HANDLE;
            set_write.dstBinding = binding.unified++;
            set_write.dstArrayElement = 0;
            set_write.descriptorCount = 1;
            set_write.descriptorType = vk::DescriptorType::eSampledImage;
            set_write.pImageInfo = &image_infos[first_image_idx + i];
        }
        BindSamplers(stage, prepared, binding, write_index);
        return;
    }
    image_bindings.clear();
    image_binding_entries.clear();
    image_desc_overflow.clear();
    image_desc_storage.clear();
    ++bind_epoch;
    // To emulate storing to explicit mip levels, build a descriptor array with each mip level.
    boost::container::small_vector<u32, 8> image_descriptor_array_sizes;
    // TextureSetMemo: what this call resolves, to remember when the set qualifies.
    std::array<TextureSetEntry, TextureSet::MaxImages> resolved{};
    bool set_ok = set_slot != nullptr;
    // SampleSceneProxies: bindings that may read a reduced scene proxy instead of the native
    // image (normalized sampling only; see Shader::ImageResource::needs_native).
    boost::container::small_vector<bool, 16> binding_proxy_ok;
    const bool sample_proxies = !BbToggle::Disabled(BbToggle::SampleSceneProxies) &&
                                !on_helper && scene_targets->Reduced();

    for (u32 image_index = 0; image_index < stage.images.size(); ++image_index) {
        const auto& image_desc = stage.images[image_index];
        const auto tsharp =
            prepared ? prepared->image_sharps[image_index] : image_desc.GetSharp(stage);
        // bbport: a hash lookup per texture per draw for a diagnostic only.
        static const bool warn_meta = std::getenv("BB_WARN_META_TEXTURE") != nullptr;
        if (warn_meta && texture_cache.IsMeta(tsharp.Address())) {
            LOG_WARNING(Render_Vulkan, "Unexpected metadata read by a shader (texture)");
        }

        const auto data_fmt = tsharp.GetDataFmt();
        const auto num_fmt = tsharp.GetNumberFmt();
        if (tsharp.Address() == 0 || data_fmt == AmdGpu::DataFormat::FormatInvalid) {
            image_bindings.emplace_back(VideoCore::ImageId{}, &image_desc_storage.emplace_back());
            image_binding_entries.push_back(nullptr);
            binding_proxy_ok.push_back(false);
            image_descriptor_array_sizes.push_back(1);
            continue;
        }

        if (!memory->IsValidGpuMapping(tsharp.Address(), 0) ||
            !IsKnownFormat(data_fmt, num_fmt)) {
            LOG_WARNING(Render_Vulkan,
                        "Rejecting invalid T# address={:#x}, pitch={}, width={}, "
                        "data_format={}, num_format={}",
                        tsharp.Address(), tsharp.pitch, tsharp.width, static_cast<u32>(data_fmt),
                        static_cast<u32>(num_fmt));
            image_bindings.emplace_back(VideoCore::ImageId{}, &image_desc_storage.emplace_back());
            image_binding_entries.push_back(nullptr);
            binding_proxy_ok.push_back(false);
            image_descriptor_array_sizes.push_back(1);
            continue;
        }

        const Shader::MipStorageFallbackMode mip_fallback_mode = image_desc.mip_fallback_mode;
        // Same as image_desc.NumBindings(stage), without fetching the T# again. Levels reversed (a
        // broken T#): 1, not the ~4e9 the unsigned difference gives (BilalReloaded's port 0.8.3, via
        // El Dorado 778cc70c; like layout_count above).
        const u32 num_bindings =
            mip_fallback_mode == Shader::MipStorageFallbackMode::DynamicIndex
                ? Shader::ImageResource::MipBindingCount(tsharp)
                : 1u;
        const bool proxy_candidate = sample_proxies && num_bindings == 1 &&
                                     !image_desc.needs_native && !image_desc.is_written &&
                                     mip_fallback_mode == Shader::MipStorageFallbackMode::None;

        auto& desc_entry =
            prepared ? CachedImageDescEntry(tsharp, image_desc, prepared->image_hashes[image_index])
                     : CachedImageDescEntry(tsharp, image_desc);
        // BB_SCENE_DEBUG: proxied scene targets this binding reads at the native size, and why.
        const auto debug_native = [&](const VideoCore::Image& image) {
            if (!scene_debug_frame || proxy_candidate || !image.scene_proxy) return;
            std::printf("Scene native read: %s %016llx %s %ux%u needs_native %d written %d "
                        "bindings %u mip_fallback %d\n",
                        stage.sw_stage == Shader::SwStage::Compute ? "cs" : "gfx",
                        (unsigned long long)stage.pgm_hash,
                        vk::to_string(image.info.pixel_format).c_str(), image.info.size.width,
                        image.info.size.height, int(image_desc.needs_native),
                        int(image_desc.is_written), num_bindings, int(mip_fallback_mode));
        };
        for (auto i = 0; i < num_bindings; i++) {
            // bbport: a plain binding (no mip override) of the same T# resolves to the same image
            // while no image was registered or unregistered.
            if (mip_fallback_mode == Shader::MipStorageFallbackMode::None &&
                desc_entry.found_generation == texture_cache.RegistryGeneration() &&
                !BbToggle::Disabled(BbToggle::TextureBindingMemo)) {
                desc_entry.pinned = bind_epoch;
                auto& [image_id, _] =
                    image_bindings.emplace_back(desc_entry.found_id, &desc_entry.found_desc);
                image_binding_entries.push_back(&desc_entry);
                binding_proxy_ok.push_back(proxy_candidate);
                texture_cache.MarkFound(image_id);
                auto* image = &texture_cache.GetImage(image_id);
                if (auto depth_image_id = texture_cache.GetAssociatedDepth(
                        *image, desc_entry.found_desc.view_info.format)) {
                    image_id = depth_image_id;
                    image = &texture_cache.GetImage(image_id);
                }
                debug_native(*image);
                if (image->binding.is_bound) {
                    image->binding.force_general |= image_desc.is_written;
                }
                image->binding.is_bound = 1u;
                continue;
            }
            auto& desc = image_desc_storage.emplace_back(desc_entry.desc);
            auto& [image_id, _] = image_bindings.emplace_back(VideoCore::ImageId{}, &desc);
            image_binding_entries.push_back(nullptr);
            binding_proxy_ok.push_back(proxy_candidate);

            if (mip_fallback_mode == Shader::MipStorageFallbackMode::ConstantIndex) {
                ASSERT(num_bindings == 1);
                desc.view_info.range.base.level += image_desc.constant_mip_index;
                desc.view_info.range.extent.levels = 1;
            } else if (mip_fallback_mode == Shader::MipStorageFallbackMode::DynamicIndex) {
                desc.view_info.range.base.level += i;
                desc.view_info.range.extent.levels = 1;
            }

            const u64 generation = texture_cache.RegistryGeneration();
            image_id = texture_cache.FindImage(desc);
            if (mip_fallback_mode == Shader::MipStorageFallbackMode::None &&
                generation == texture_cache.RegistryGeneration() &&
                desc_entry.pinned != bind_epoch) {
                desc_entry.found_generation = generation;
                desc_entry.found_id = image_id;
                desc_entry.found_desc = desc;
                desc_entry.view_memo = {};
            }
            auto* image = &texture_cache.GetImage(image_id);
            if (auto depth_image_id =
                    texture_cache.GetAssociatedDepth(*image, desc.view_info.format)) {
                // If this image has an associated depth image, it's a stencil attachment.
                // Redirect the access to the actual depth-stencil buffer.
                image_id = depth_image_id;
                image = &texture_cache.GetImage(image_id);
            }
            debug_native(*image);
            if (image->binding.is_bound) {
                // The image is already bound. In case if it is about to be used as storage we
                // need to force general layout on it.
                image->binding.force_general |= image_desc.is_written;
            }
            image->binding.is_bound = 1u;
        }

        image_descriptor_array_sizes.push_back(num_bindings);
    }

    // Second pass to re-bind images that were updated after binding
    for (u32 binding_index = 0; binding_index < image_bindings.size(); ++binding_index) {
        auto& [image_id, desc_ptr] = image_bindings[binding_index];
        auto* memo_entry = image_binding_entries[binding_index];
        const auto& desc = *desc_ptr;
        bool is_storage = desc.type == VideoCore::TextureCache::BindingType::Storage;
        if (!image_id) {
            image_infos.emplace_back(VK_NULL_HANDLE, VK_NULL_HANDLE, vk::ImageLayout::eGeneral);
        } else {
            if (auto& old_image = texture_cache.GetImage(image_id);
                old_image.binding.needs_rebind) {
                old_image.binding = {};
                auto& rebind_desc = image_desc_storage.emplace_back(desc);
                desc_ptr = &rebind_desc;
                image_id = texture_cache.FindImage(rebind_desc);
                memo_entry = nullptr;
                set_ok = false;
            }

            bound_images.emplace_back(image_id);

            auto& image = texture_cache.GetImage(image_id);
            auto& image_view = texture_cache.FindTexture(
                image_id, desc, memo_entry ? &memo_entry->view_memo : nullptr, !on_helper);
            if (FrameCapture::Active() && !is_storage) {
                FrameCapture::DumpTexture(runtime, image);
            }
            if (collect_icons && !is_storage) {
                FrameCapture::CollectIcon(runtime, image);
            }
            const auto binding = image.binding;

            // bbport: a proxied scene image sampled with normalized coordinates reads the proxy:
            // no resample to the native size (the native image is not touched).
            if (binding_proxy_ok[binding_index] && !is_storage && !binding.force_general &&
                !binding.is_target &&
                !(upscaler->Enabled() && upscaler->RedirectsSampled(image_id))) {
                if (const auto proxy = scene_targets->SampleProxy(image, desc.view_info)) {
                    image.usage.texture = 1u;
                    image_infos.emplace_back(VK_NULL_HANDLE, proxy->view, proxy->layout);
                    if (set_ok && binding_index < resolved.size()) {
                        resolved[binding_index] = {image_id, proxy->view, image.backing,
                                                   desc.view_info.range, true};
                    }
                    ++proxy_samples;
                    continue;
                }
            }
            // The image is either bound as storage in a separate descriptor or bound as render
            // target in feedback loop. Depth images are excluded because they can't be bound as
            // storage and feedback loop doesn't make sense for them
            if ((binding.force_general || binding.is_target) && !image.info.props.is_depth) {
                if (instance.IsAttachmentFeedbackLoopLayoutSupported() && image.binding.is_target) {
                    barrier |= runtime.Transit(
                        &image, vk::ImageLayout::eAttachmentFeedbackLoopOptimalEXT,
                        vk::PipelineStageFlagBits2::eAllGraphics, vk::AccessFlagBits2::eShaderRead);
                } else {
                    barrier |= runtime.Transit(
                        &image, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eAllCommands,
                        vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite);
                }
            } else {
                if (is_storage) {
                    barrier |= runtime.Transit(
                        &image, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eAllCommands,
                        vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
                        desc.view_info.range);
                } else {
                    const auto new_layout = image.info.props.is_depth
                                                ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                                                : vk::ImageLayout::eShaderReadOnlyOptimal;
                    // bbport: a depth image sampled while it is this draw's depth target keeps the
                    // attachment's stages and accesses in its state: recorded as a shader read only,
                    // the render pass's depth/stencil store was lost to the next barrier, which then
                    // waited for shader reads alone (sync validation: WRITE_AFTER_WRITE on the layout
                    // transition after vkCmdEndRendering, READ_AFTER_WRITE on the next pass's depth
                    // load; U3's 1720x720 half-resolution depth at 3440x1440, every frame).
                    // BB_DEPTH_TARGET_STATE=0: as before (A/B).
                    static const bool depth_target_state = [] {
                        const char* env = std::getenv("BB_DEPTH_TARGET_STATE");
                        return !(env && env[0] == '0');
                    }();
                    const bool depth_target = depth_target_state && image.info.props.is_depth && binding.is_target;
                    const auto stage = depth_target
                                           ? vk::PipelineStageFlagBits2::eAllCommands |
                                                 vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                                                 vk::PipelineStageFlagBits2::eLateFragmentTests
                                           : vk::PipelineStageFlags2(vk::PipelineStageFlagBits2::eAllCommands);
                    const auto access = depth_target
                                            ? vk::AccessFlagBits2::eShaderRead |
                                                  vk::AccessFlagBits2::eDepthStencilAttachmentRead |
                                                  vk::AccessFlagBits2::eDepthStencilAttachmentWrite
                                            : vk::AccessFlags2(vk::AccessFlagBits2::eShaderRead);
                    barrier |= runtime.Transit(&image, new_layout, stage, access, desc.view_info.range);
                }
            }
            image.usage.storage |= is_storage;
            image.usage.texture |= !is_storage;
            if (FrameCapture::Active()) {
                FrameCapture::Sampled(image.info, is_storage);
            }

            vk::ImageView view = *image_view.image_view;
            vk::ImageLayout layout = image.backing->state.layout;
            if (upscaler->Enabled()) {
                // bbport: the display pass reads the upscaled frame (scaled presets).
                upscaler->RedirectSampled(image_id, image_view.info, view, layout);
            }
            image_infos.emplace_back(VK_NULL_HANDLE, view, layout);
            if (set_ok && binding_index < resolved.size()) {
                const bool exact = image.info.guest_address == desc.info.guest_address &&
                                   image.info.guest_size == desc.info.guest_size &&
                                   image.info.size == desc.info.size &&
                                   image.info.pixel_format == desc.info.pixel_format;
                resolved[binding_index] = {image_id, *image_view.image_view, image.backing,
                                           desc.view_info.range, false, exact, image.image_uid};
                set_ok = !is_storage && !binding.force_general && !binding.is_target;
            }
        }
    }
    if (set_ok && image_bindings.size() == stage.images.size()) {
        // Remember the set: the same T#s resolve the same way while no image is (un)registered.
        set_slot->generation = texture_cache.RegistryGeneration();
        set_slot->scene_generation = scene_targets->Generation();
        set_slot->count = static_cast<u32>(stage.images.size());
        std::copy_n(resolved.begin(), set_slot->count, set_slot->entries.begin());
    } else if (set_slot) {
        set_slot->key = 0;
    }

    u32 image_info_idx = first_image_idx;
    u32 image_binding_idx = 0;
    for (u32 array_size : image_descriptor_array_sizes) {
        const auto& desc = *image_bindings[image_binding_idx].second;
        const bool is_storage = desc.type == VideoCore::TextureCache::BindingType::Storage;
        auto& set_write = set_writes[write_index++];
        set_write.dstSet = VK_NULL_HANDLE;
        set_write.dstBinding = binding.unified;
        set_write.dstArrayElement = 0;
        set_write.descriptorCount = array_size;
        set_write.descriptorType =
            is_storage ? vk::DescriptorType::eStorageImage : vk::DescriptorType::eSampledImage;
        set_write.pImageInfo = &image_infos[image_info_idx];

        image_info_idx += array_size;
        image_binding_idx += array_size;
        binding.unified += array_size;
    }

    BindSamplers(stage, prepared, binding, write_index);
}

void Rasterizer::BindSamplers(const Shader::Info& stage, const PreparedStage* prepared,
                              Shader::Backend::Bindings& binding, u32& write_index) {
    for (u32 sampler_index = 0; sampler_index < stage.samplers.size(); ++sampler_index) {
        const auto& sampler = stage.samplers[sampler_index];
        auto ssharp =
            prepared ? prepared->sampler_sharps[sampler_index] : sampler.GetSharp(stage);
        const auto vk_sampler = texture_cache.GetSampler(
            ssharp, Regs().ta_bc_base, sampler.is_depth, sampler.is_depth ? 0.0f : sampler_lod_bias);
        image_infos.emplace_back(vk_sampler, VK_NULL_HANDLE, vk::ImageLayout::eGeneral);
        auto& set_write = set_writes[write_index++];
        set_write.dstSet = VK_NULL_HANDLE;
        set_write.dstBinding = binding.unified++;
        set_write.dstArrayElement = 0;
        set_write.descriptorCount = 1;
        set_write.descriptorType = vk::DescriptorType::eSampler;
        set_write.pImageInfo = &image_infos.back();
    }
}

Rasterizer::BeginSignature Rasterizer::MakeBeginSignature(const GraphicsPipeline* pipeline) const {
    const auto& key = pipeline->GetGraphicsKey();
    const auto& regs = Regs();
    BeginSignature sig;
    const u32 num_color = std::bit_width(key.mrt_mask);
    for (u32 cb = 0; cb < num_color && cb < AmdGpu::NUM_COLOR_BUFFERS; ++cb) {
        sig.ids[cb] = cb_descs[cb].first;
        if (cb_descs[cb].first) {
            sig.views[cb] = cb_descs[cb].second.view_info;
        }
        sig.color_samples[cb] = key.color_samples[cb];
    }
    sig.ids[AmdGpu::NUM_COLOR_BUFFERS] = db_desc.first;
    if (db_desc.first) {
        sig.views[AmdGpu::NUM_COLOR_BUFFERS] = db_desc.second.view_info;
    }
    sig.mrt_mask = key.mrt_mask;
    sig.num_samples = key.num_samples;
    sig.motion = key.motion_vectors;
    sig.scene_started = scene_started;
    sig.raster_scaling = upscaler->RasterScaling();
    sig.upscaler_state = upscaler->RedirectState();
    sig.generation = texture_cache.RegistryGeneration();
    std::memcpy(&sig.depth_control, &regs.depth_control, sizeof(u32));
    sig.depth_valid = regs.depth_buffer.DepthValid();
    sig.stencil_valid = regs.depth_buffer.StencilValid();
    return sig;
}

bool Rasterizer::BindTexturesFromSet(const Shader::Info& stage, const PreparedStage* prepared,
                                     u32 first_image_idx, bool& barrier, TextureSet*& slot) {
    const u32 count = static_cast<u32>(stage.images.size());
    if (!prepared || count == 0 || count > TextureSet::MaxImages ||
        BbToggle::Disabled(BbToggle::TextureSetMemo) || FrameCapture::Active()) {
        return false;
    }
    for (const auto& image : stage.images) {
        if (image.is_written || image.mip_fallback_mode != Shader::MipStorageFallbackMode::None) {
            return false;
        }
    }
    u64 key = XXH3_64bits_withSeed(prepared->image_hashes, count * sizeof(u64),
                                   reinterpret_cast<u64>(&stage));
    key |= 1; // 0 marks an empty slot
    auto& set = texture_sets[key % texture_sets.size()];
    slot = &set;
    const u64 generation = texture_cache.RegistryGeneration();
    // bbport: any image (un)registration changes the generation (U2: ~37 % of the lookups
    // missed, nearly all for this). A set whose images are all exact matches of their T#s and
    // still registered resolves the same way (FindImage keeps such matches too).
    bool generation_ok = set.generation == generation;
    if (!generation_ok && set.key == key && set.stage == &stage && set.count == count &&
        set.generation != ~0ull && !BbToggle::Disabled2(BbToggle::TextureSetExact)) {
        generation_ok = true;
        for (u32 i = 0; i < count && generation_ok; ++i) {
            const auto& entry = set.entries[i];
            if (!entry.id) {
                continue;
            }
            const auto* image = entry.exact ? texture_cache.TryGetImage(entry.id, entry.uid) : nullptr;
            generation_ok = image && True(image->flags & VideoCore::ImageFlagBits::Registered);
        }
        if (generation_ok) {
            set.generation = generation;
            ++texture_set_revalidated;
        }
    }
    const bool match = set.key == key && set.stage == &stage && set.count == count &&
                       generation_ok &&
                       set.scene_generation == scene_targets->Generation() &&
                       std::equal(set.hashes.begin(), set.hashes.begin() + count,
                                  prepared->image_hashes);
    if (!match) {
        ++texture_set_why[set.key != key ? 0 : set.generation != generation ? 1 : 3];
        ++texture_set_misses;
        set.key = key;
        set.stage = &stage;
        set.count = 0;
        set.generation = ~0ull;
        std::copy_n(prepared->image_hashes, count, set.hashes.begin());
        return false;
    }
    // Every image still has the backing its view belongs to and needs no refresh.
    for (u32 i = 0; i < count; ++i) {
        const auto& entry = set.entries[i];
        if (!entry.id) {
            continue;
        }
        const auto& image = texture_cache.GetImage(entry.id);
        // Proxy entries need a current proxy; native entries of a proxied image go through
        // BindTextures, which may sample the proxy instead.
        const bool proxies_on = !BbToggle::Disabled(BbToggle::SampleSceneProxies);
        if (image.backing != entry.backing || image.binding.needs_rebind ||
            image.binding.is_target || !texture_cache.IsUpToDate(entry.id) ||
            (entry.proxy ? !proxies_on ||
                               !scene_targets->ProxyCurrent(image, entry.range.base.level,
                                                            entry.range.extent.levels)
                         : image.scene_proxy && proxies_on) ||
            (upscaler->Enabled() && upscaler->RedirectsSampled(entry.id))) {
            ++texture_set_why[2];
            ++texture_set_misses;
            set.generation = ~0ull;
            return false;
        }
    }
    ++texture_set_hits;
    slot = nullptr;
    for (u32 i = 0; i < count; ++i) {
        const auto& entry = set.entries[i];
        if (!entry.id) {
            image_infos.emplace_back(VK_NULL_HANDLE, VK_NULL_HANDLE, vk::ImageLayout::eGeneral);
            continue;
        }
        texture_cache.MarkFound(entry.id);
        auto& image = texture_cache.GetImage(entry.id);
        image.binding.is_bound = 1u;
        bound_images.emplace_back(entry.id);
        image.usage.texture = 1u;
        if (entry.proxy) {
            image_infos.emplace_back(VK_NULL_HANDLE, entry.view,
                                     scene_targets->PrepareSample(image, entry.range.base.level));
            ++proxy_samples;
            continue;
        }
        const auto new_layout = image.info.props.is_depth
                                    ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                                    : vk::ImageLayout::eShaderReadOnlyOptimal;
        barrier |= runtime.Transit(&image, new_layout, vk::PipelineStageFlagBits2::eAllCommands,
                                   vk::AccessFlagBits2::eShaderRead, entry.range);
        image_infos.emplace_back(VK_NULL_HANDLE, entry.view, image.backing->state.layout);
    }
    (void)first_image_idx;
    return true;
}

RenderState Rasterizer::BeginRendering(const GraphicsPipeline* pipeline) {
    // bbport: RenderStateMemo (see BeginMemo).
    const bool memo_on = !BbToggle::Disabled(BbToggle::RenderStateMemo) && !FrameCapture::Active();
    if (BbStats::enabled && ((begin_memo_hits + begin_memo_misses) & 0x3FFFF) == 0x3FFFF) {
        std::printf("Render state memo: %llu hits, %llu misses; texture sets: %llu hits, %llu "
                    "misses\n",
                    static_cast<unsigned long long>(begin_memo_hits),
                    static_cast<unsigned long long>(begin_memo_misses),
                    static_cast<unsigned long long>(texture_set_hits),
                    static_cast<unsigned long long>(texture_set_misses));
        std::printf("  texture set misses: other key %llu, generation %llu, image check %llu, "
                    "other %llu; reused after a generation change %llu\n",
                    (unsigned long long)texture_set_why[0], (unsigned long long)texture_set_why[1],
                    (unsigned long long)texture_set_why[2], (unsigned long long)texture_set_why[3],
                    (unsigned long long)texture_set_revalidated);
        std::printf("  scene proxies sampled directly: %llu bindings\n",
                    static_cast<unsigned long long>(proxy_samples));
        proxy_samples = 0;
        texture_set_why = {};
        begin_memo_hits = begin_memo_misses = texture_set_hits = texture_set_misses = 0;
    }
    BeginSignature signature;
    if (memo_on) {
        signature = MakeBeginSignature(pipeline);
        const auto& regs = Regs();
        bool usable = begin_memo.valid && scheduler.IsRenderingWith(begin_memo.state) &&
                      begin_memo.meta_clears == texture_cache.MetaClears() &&
                      !regs.depth_render_control.depth_clear_enable &&
                      !regs.depth_render_control.stencil_clear_enable &&
                      signature == begin_memo.signature;
        for (const auto id : signature.ids) {
            if (usable && id) {
                const auto& image = texture_cache.GetImage(id);
                usable = !image.binding.is_bound && !image.binding.needs_rebind;
            }
        }
        if (usable) {
            ++begin_memo_hits;
            attachment_feedback_loop = false;
            push_data.scene_size = begin_memo.scene_size;
            target_scale = begin_memo.target_scale;
            return begin_memo.state;
        }
        ++begin_memo_misses;
    }
    begin_memo.valid = false;
    RenderState state = BeginRenderingFull(pipeline);
    if (memo_on && !attachment_feedback_loop) {
        // (is_clear of the depth attachment shares its bytes with has_depth.)
        bool clears = state.depth_stencil_attachment.depth_clear ||
                      state.depth_stencil_attachment.stencil_clear;
        for (u32 i = 0; i < state.num_color_attachments; ++i) {
            clears |= state.color_attachments[i].is_clear != 0;
        }
        if (!clears) {
            // Recomputed after the full path: it may have started the scene (scene_started).
            begin_memo = {true, MakeBeginSignature(pipeline), state, push_data.scene_size,
                          target_scale, texture_cache.MetaClears()};
        }
    }
    return state;
}

RenderState Rasterizer::BeginRenderingFull(const GraphicsPipeline* pipeline) {
    attachment_feedback_loop = false;
    using VulkanUpscalerTarget = TemporalUpscaler::Target;
    VulkanUpscalerTarget redirect{};
    bool color_redirected = false, depth_redirected = false;
    std::pair<u32, u32> guest_extent{1, 1};
    std::pair<vk::ImageView, vk::ImageLayout> original_color{};
    const auto& regs = Regs();
    const auto& key = pipeline->GetGraphicsKey();
    if (std::popcount(key.mrt_mask & 0x7f) >= 5 && db_desc.first &&
        scene_targets->EligibleScene(texture_cache.GetImage(db_desc.first))) scene_started = true;
    // A proxy attachment cannot represent MSAA or a feedback loop that reads the
    // same image through the guest's native descriptor during this draw.
    bool reduced = scene_started && upscaler->RasterScaling() && key.num_samples == 1;
    // BB_SCENE_DEBUG=<file>: once the file exists, why the passes of one frame keep the
    // native size (see NoteFrameStart).
    const bool debug_pass = scene_debug_frame && scene_started;
    std::string why;
    if (debug_pass) {
        why = fmt::format("pass vs {:08x} ps {:08x} mrt {:#x} samples {} raster_scaling {}:",
                          pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash,
                          key.mrt_mask ? pipeline->GetStage(Shader::SwStage::Fragment).pgm_hash
                                       : 0,
                          key.mrt_mask, u32(key.num_samples), upscaler->RasterScaling());
    }
    // Only this pass's attachments: slots past the mask's width keep earlier passes' targets,
    // often the G-buffer images the lighting passes sample (bound), which kept those native.
    const u32 num_attachments = BbToggle::Disabled(BbToggle::SceneAttachmentsOnly)
                                    ? u32(cb_descs.size())
                                    : u32(std::bit_width(key.mrt_mask));
    // All attachments of a reduced pass share one proxy size (scene or half resolution).
    std::optional<SceneResolution::Size> pass_size;
    const auto same_size = [&](const VideoCore::Image& image, u32 level) {
        const auto proxy = scene_targets->ProxySize(image, level);
        if (!pass_size) pass_size = proxy;
        return *pass_size == proxy;
    };
    for (u32 cb = 0; cb < num_attachments; ++cb) {
        const auto& [id, desc] = cb_descs[cb];
        if (id) {
            const auto& image = texture_cache.GetImage(id);
            // Mip levels of eligible chains have their own proxies (SceneTargets::Get).
            if (!scene_targets->Eligible(image) || image.binding.is_bound ||
                image.binding.needs_rebind || desc.view_info.range.base.layer ||
                !same_size(image, desc.view_info.range.base.level)) reduced = false;
            if (debug_pass) {
                why += fmt::format(" [{} {}x{} eligible {} bound {} rebind {} level {} layer {}]",
                                   vk::to_string(image.info.pixel_format), image.info.size.width,
                                   image.info.size.height, scene_targets->Eligible(image),
                                   u32(image.binding.is_bound), u32(image.binding.needs_rebind),
                                   desc.view_info.range.base.level,
                                   desc.view_info.range.base.layer);
            }
        }
    }
    if (db_desc.first && (!scene_targets->Eligible(texture_cache.GetImage(db_desc.first)) ||
                          !same_size(texture_cache.GetImage(db_desc.first), 0))) {
        reduced = false;
    }
    if (debug_pass) {
        if (db_desc.first) {
            const auto& depth = texture_cache.GetImage(db_desc.first);
            why += fmt::format(" depth [{} {}x{} eligible {}]",
                               vk::to_string(depth.info.pixel_format), depth.info.size.width,
                               depth.info.size.height, scene_targets->Eligible(depth));
        }
        std::printf("Scene pass: reduced %d %s\n", reduced, why.c_str());
    }
    push_data.scene_size = reduced ? SceneResolution::Pack(scene_targets->Size()) : 0;
    if (BbStats::enabled) {
        BbStats::reduced_draws.fetch_add(reduced, std::memory_order_relaxed);
        BbStats::scene_draws.fetch_add(scene_started, std::memory_order_relaxed);
    }
    RenderState state;
    state.width = instance.GetMaxFramebufferWidth();
    state.height = instance.GetMaxFramebufferHeight();
    state.num_layers = std::numeric_limits<u16>::max();
    state.num_color_attachments = std::bit_width(key.mrt_mask);
    for (auto cb = 0u; cb < state.num_color_attachments; ++cb) {
        auto& [image_id, desc] = cb_descs[cb];
        if (!image_id) {
            state.color_attachments[cb] = {};
            continue;
        }
        auto* image = &texture_cache.GetImage(image_id);
        if (image->binding.needs_rebind) {
            last_targets[cb].generation = ~0ULL; // FindImage may rewrite the description
            image_id = bound_images.emplace_back(texture_cache.FindImage(desc));
            image = &texture_cache.GetImage(image_id);
        }
        texture_cache.UpdateImage(image_id);
        runtime.SetBackingSamples(image, key.color_samples[cb]);
        const auto& image_view = texture_cache.FindRenderTarget(image_id, desc);
        const auto slice = image_view.info.range.base.layer;
        const auto mip = image_view.info.range.base.level;

        const auto& col_buf = regs.color_buffers[cb];
        const bool is_clear = texture_cache.IsMetaCleared(col_buf.CmaskAddress(), slice);
        texture_cache.TouchMeta(col_buf.CmaskAddress(), slice, false);

        if (reduced) {
            // The native image is resolved lazily when a shader/copy actually reads it.
        } else if (image->binding.is_bound) {
            ASSERT_MSG(!image->binding.force_general,
                       "Having image both as storage and render target is unsupported");
            runtime.FlushBarriers();
            needs_barrier |=
                runtime.Transit(image,
                                instance.IsAttachmentFeedbackLoopLayoutSupported()
                                    ? vk::ImageLayout::eAttachmentFeedbackLoopOptimalEXT
                                    : vk::ImageLayout::eGeneral,
                                vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                vk::AccessFlagBits2::eColorAttachmentWrite |
                                    vk::AccessFlagBits2::eColorAttachmentRead);
            attachment_feedback_loop = true;
        } else {
            needs_barrier |= runtime.Transit(image, vk::ImageLayout::eColorAttachmentOptimal,
                                             vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                             vk::AccessFlagBits2::eColorAttachmentWrite |
                                                 vk::AccessFlagBits2::eColorAttachmentRead,
                                             desc.view_info.range);
        }

        state.width = std::min<u32>(state.width, std::max(image->info.size.width >> mip, 1u));
        state.height = std::min<u32>(state.height, std::max(image->info.size.height >> mip, 1u));
        state.num_layers = std::min<u32>(state.num_layers, image_view.info.range.extent.layers);

        const auto clear_value =
            is_clear ? LiverpoolToVK::ColorBufferClearValue(col_buf) : vk::ClearValue{};
        auto& attachment = state.color_attachments[cb];
        attachment.image_view = *image_view.image_view;
        attachment.image_layout = image->backing->state.layout;
        attachment.clear_value = clear_value.color.uint32;
        attachment.is_clear = is_clear;

        if (reduced) {
            const auto target = scene_targets->Attachment(image_id, desc.view_info);
            attachment.image_view = target.view;
            attachment.image_layout = target.layout;
        }
        image->usage.render_target = 1u;
        if (cb == 0 && upscaler->Enabled()) {
            color_redirected = upscaler->RedirectColor(image_id, desc.view_info, redirect);
            if (color_redirected) {
                guest_extent = {image->info.size.width, image->info.size.height};
                original_color = {attachment.image_view, attachment.image_layout};
                attachment.image_view = redirect.view;
                attachment.image_layout = redirect.layout;
            }
        }
    }
    for (u32 cb = state.num_color_attachments; cb < state.color_attachments.size(); ++cb) {
        state.color_attachments[cb] = {};
    }

    if (auto image_id = db_desc.first; image_id) {
        auto& desc = db_desc.second;
        const auto htile_address = regs.depth_htile_data_base.GetAddress();
        const auto& image_view = texture_cache.FindDepthTarget(image_id, desc);
        auto& image = texture_cache.GetImage(image_id);

        const auto slice = image_view.info.range.base.layer;
        const bool is_depth_clear =
            (regs.depth_render_control.depth_clear_enable && regs.depth_control.depth_enable &&
             regs.depth_control.depth_write_enable) ||
            texture_cache.IsMetaCleared(htile_address, slice);
        const bool is_stencil_clear = regs.depth_render_control.stencil_clear_enable;
        texture_cache.TouchMeta(htile_address, slice, false);
        ASSERT(desc.view_info.range.extent.levels == 1 && !image.binding.needs_rebind);

        const bool has_stencil = image.info.props.has_stencil;
        // Stencil writes can be enabled while depth writes are off.
        const bool stencil_write =
            has_stencil && regs.depth_control.stencil_enable && !desc.view_info.is_storage;
        const auto new_layout = desc.view_info.is_storage
                                    ? has_stencil ? vk::ImageLayout::eDepthStencilAttachmentOptimal
                                                  : vk::ImageLayout::eDepthAttachmentOptimal
                                : stencil_write
                                    ? vk::ImageLayout::eDepthReadOnlyStencilAttachmentOptimal
                                : has_stencil ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                                              : vk::ImageLayout::eDepthReadOnlyOptimal;
        if (!reduced) needs_barrier |= runtime.Transit(&image, new_layout,
                                         vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                                             vk::PipelineStageFlagBits2::eLateFragmentTests,
                                         vk::AccessFlagBits2::eDepthStencilAttachmentWrite |
                                             vk::AccessFlagBits2::eDepthStencilAttachmentRead,
                                         desc.view_info.range);

        state.width = std::min<u32>(state.width, image.info.size.width);
        state.height = std::min<u32>(state.height, image.info.size.height);
        state.num_layers = std::min<u32>(state.num_layers, image_view.info.range.extent.layers);

        auto& attachment = state.depth_stencil_attachment;
        attachment.image_view = *image_view.image_view;
        attachment.image_layout = image.backing->state.layout;
        attachment.clear_value = {};
        attachment.is_clear = 0;

        if (regs.depth_buffer.DepthValid()) {
            attachment.clear_value[0] = is_depth_clear ? std::bit_cast<u32>(regs.depth_clear) : 0u;
            attachment.has_depth = true;
            attachment.depth_clear = is_depth_clear;
        }
        if (regs.depth_buffer.StencilValid()) {
            attachment.clear_value[1] = is_stencil_clear ? regs.stencil_clear : 0u;
            attachment.has_stencil = true;
            attachment.stencil_clear = is_stencil_clear;
        }

        if (reduced) {
            const auto target = scene_targets->Attachment(image_id, desc.view_info);
            attachment.image_view = target.view;
            attachment.image_layout = target.layout;
        }
        image.usage.depth_target = true;
        if (upscaler->Enabled()) {
            VulkanUpscalerTarget depth_redirect;
            depth_redirected = upscaler->RedirectDepth(image_id, depth_redirect);
            if (depth_redirected) {
                guest_extent = {image.info.size.width, image.info.size.height};
                attachment.image_view = depth_redirect.view;
                attachment.image_layout = depth_redirect.layout;
                redirect = depth_redirect;
            }
        }
    } else {
        state.depth_stencil_attachment = {};
    }

    // bbport: a pass drawn into the upscaler's output-size images (UI, display pass): every
    // attachment must be redirected, viewports and scissors are scaled.
    target_scale = {1.0f, 1.0f};
    if (color_redirected || depth_redirected) {
        u32 color_targets = 0;
        for (u32 cb = 0; cb < state.num_color_attachments; ++cb) {
            color_targets += state.color_attachments[cb].image_view ? 1 : 0;
        }
        const bool has_depth = bool(db_desc.first);
        if ((color_targets > 0 && !color_redirected) || (has_depth && !depth_redirected) ||
            color_targets > 1) {
            static u32 warned = 0;
            if (warned < 8) {
                ++warned;
                const auto describe = [&](VideoCore::ImageId id) {
                    if (!id) {
                        return std::string{"-"};
                    }
                    const auto& info = texture_cache.GetImage(id).info;
                    return fmt::format("{:#x} {}x{} {}", info.guest_address, info.size.width,
                                       info.size.height, vk::to_string(info.pixel_format));
                };
                std::printf("Upscaler: pass not redirected (color %s: %s, depth %s: %s, %u "
                            "targets)\n",
                            color_redirected ? "yes" : "no", describe(cb_descs[0].first).c_str(),
                            depth_redirected ? "yes" : "no", describe(db_desc.first).c_str(),
                            state.num_color_attachments);
            }
            if (color_redirected) {
                state.color_attachments[0].image_view = original_color.first;
                state.color_attachments[0].image_layout = original_color.second;
            }
            if (depth_redirected) {
                auto& depth_image = texture_cache.GetImage(db_desc.first);
                state.depth_stencil_attachment.image_view =
                    *texture_cache.FindDepthTarget(db_desc.first, db_desc.second).image_view;
                state.depth_stencil_attachment.image_layout = depth_image.backing->state.layout;
            }
        } else {
            state.width = redirect.width;
            state.height = redirect.height;
            // The UI movie viewport is now 1920x1080 even when the scene is 960x540.
            // A native viewport (or native window-space UI vertices) must not be doubled
            // again. The final display copy still uses the guest render-size coordinates.
            const auto& viewport = regs.viewports[0];
            const bool native_coordinates = redirect.native_ui &&
                (UiComposition::NativeViewport(viewport.xscale * 2, viewport.yscale * 2) ||
                 (regs.IsClipDisabled() && !regs.viewport_control.xscale_enable &&
                  !regs.viewport_control.yscale_enable));
            target_scale = UiComposition::Scale(guest_extent.first, guest_extent.second,
                                                redirect.width, redirect.height,
                                                native_coordinates);
        }
    }

    if (state.num_layers == std::numeric_limits<u16>::max()) {
        state.num_layers = 1;
    }

    if (reduced) {
        // Half-resolution passes keep the scene's factor (proxy / native = scene / 1920).
        const auto size = scene_targets->Size();
        const auto proxy = pass_size.value_or(size);
        state.width = proxy.width;
        state.height = proxy.height;
        target_scale = {float(size.width) / 1920.0f, float(size.height) / 1080.0f};
    }
    if (FrameCapture::Active()) {
        std::array<const VideoCore::ImageInfo*, AmdGpu::NUM_COLOR_BUFFERS> colors{};
        for (u32 cb = 0; cb < state.num_color_attachments; ++cb) {
            if (cb_descs[cb].first) {
                colors[cb] = &texture_cache.GetImage(cb_descs[cb].first).info;
            }
        }
        const auto* depth =
            db_desc.first ? &texture_cache.GetImage(db_desc.first).info : nullptr;
        FrameCapture::BeginPass(colors.data(), state.num_color_attachments, depth);
    }
    // bbport: object motion vector attachment of G-buffer pipelines.
    if (key.motion_vectors) {
        object_motion->Attach(state, state.width, state.height);
    }
    return state;
}

void Rasterizer::Resolve() {
    const auto& mrt0_hint = CbExtent(0);
    const auto& mrt1_hint = CbExtent(1);
    VideoCore::TextureCache::ImageDesc mrt0_desc{Regs().color_buffers[0], mrt0_hint};
    VideoCore::TextureCache::ImageDesc mrt1_desc{Regs().color_buffers[1], mrt1_hint};
    auto& mrt0_image = texture_cache.GetImage(texture_cache.FindImage(mrt0_desc, true));
    auto& mrt1_image = texture_cache.GetImage(texture_cache.FindImage(mrt1_desc, true));

    ScopeMarkerBegin(fmt::format("Resolve:MRT0={:#x}:MRT1={:#x}",
                                 Regs().color_buffers[0].Address(),
                                 Regs().color_buffers[1].Address()));
    runtime.ResolveImage(&mrt0_image, &mrt1_image, mrt0_desc.view_info.range,
                         mrt1_desc.view_info.range);
    ScopeMarkerEnd();
}

void Rasterizer::DepthStencilCopy(bool is_depth, bool is_stencil) {
    auto& regs = Regs();

    auto read_desc = VideoCore::TextureCache::ImageDesc(
        regs.depth_buffer, regs.depth_view, regs.depth_control,
        regs.depth_htile_data_base.GetAddress(), DbExtent(), false);
    auto write_desc = VideoCore::TextureCache::ImageDesc(
        regs.depth_buffer, regs.depth_view, regs.depth_control,
        regs.depth_htile_data_base.GetAddress(), DbExtent(), true);

    auto& read_image = texture_cache.GetImage(texture_cache.FindImage(read_desc));
    auto& write_image = texture_cache.GetImage(texture_cache.FindImage(write_desc));

    VideoCore::SubresourceRange sub_range;
    sub_range.base.layer = Regs().depth_view.slice_start;
    sub_range.extent.layers = Regs().depth_view.NumSlices() - sub_range.base.layer;

    ScopeMarkerBegin(fmt::format(
        "DepthStencilCopy:DR={:#x}:SR={:#x}:DW={:#x}:SW={:#x}", regs.depth_buffer.DepthAddress(),
        regs.depth_buffer.StencilAddress(), regs.depth_buffer.DepthWriteAddress(),
        regs.depth_buffer.StencilWriteAddress()));

    runtime.CopyDepthStencil(&read_image, &write_image, sub_range);

    ScopeMarkerEnd();
}

void Rasterizer::FillBuffer(VAddr address, u32 num_bytes, u32 value, bool is_gds) {
    DrainDrawPipe();
    ASSERT_MSG(address % 4 == 0 && num_bytes % 4 == 0,
               "FillBuffer address and size must be a multiple of 4 bytes");
    if (!is_gds) {
        texture_cache.ClearMeta(address);
        if (!buffer_cache.IsRegionGpuModified(address, num_bytes)) {
            u32* buffer = std::bit_cast<u32*>(address);
            std::fill(buffer, buffer + (num_bytes / sizeof(u32)), value);
            return;
        }
    }
    const auto [buffer, offset] = [&] -> std::pair<const VideoCore::Buffer*, u64> {
        if (is_gds) {
            return {buffer_cache.GetGdsBuffer(), address};
        }
        return buffer_cache.ObtainBuffer(address, num_bytes, true);
    }();
    runtime.FillBuffer(buffer, offset, num_bytes, value);
}

void Rasterizer::CopyBuffer(VAddr dst, VAddr src, u32 num_bytes, bool dst_gds, bool src_gds) {
    DrainDrawPipe();
    if (const VAddr watch = WatchedGpuWrite(); watch && !dst_gds && dst < watch + 0x1000 && watch < dst + num_bytes) {
        static std::atomic<u32> reported{0};
        if (reported.fetch_add(1, std::memory_order_relaxed) < 20) {
            std::printf("Watch: DMA copy 0x%llx <- 0x%llx (%u bytes), dst gpu modified %d, src gpu "
                        "modified %d\n", static_cast<unsigned long long>(dst),
                        static_cast<unsigned long long>(src), num_bytes,
                        int(buffer_cache.IsRegionGpuModified(dst, num_bytes)),
                        int(!src_gds && buffer_cache.IsRegionGpuModified(src, num_bytes)));
        }
    }
    if (!dst_gds && !buffer_cache.IsRegionGpuModified(dst, num_bytes)) {
        if (!src_gds && !buffer_cache.IsRegionGpuModified(src, num_bytes) &&
            !texture_cache.FindImageFromRange(src, num_bytes)) {
            // Both buffers were not transferred to GPU yet. Can safely copy in host memory.
            std::memcpy(std::bit_cast<void*>(dst), std::bit_cast<void*>(src), num_bytes);
            return;
        }
    }
    if (!dst_gds) {
        // bbport: the copy writes exactly this range; textures the game moves this way can sit
        // anywhere in it (#38: blue/white textures until re-uploaded).
        texture_cache.InvalidateMemoryFromGPU(dst, num_bytes, true);
    }
    const auto* gds_buffer = buffer_cache.GetGdsBuffer();
    const auto [src_buffer, src_offset] = [&] -> std::pair<const VideoCore::Buffer*, u64> {
        if (src_gds) {
            return {gds_buffer, src};
        }
        return buffer_cache.ObtainBuffer(src, num_bytes, false, true);
    }();
    const auto [dst_buffer, dst_offset] = [&] -> std::pair<const VideoCore::Buffer*, u64> {
        if (dst_gds) {
            return {gds_buffer, dst};
        }
        return buffer_cache.ObtainBuffer(dst, num_bytes, true, true);
    }();
    const vk::BufferCopy copy = {
        .srcOffset = src_offset,
        .dstOffset = dst_offset,
        .size = num_bytes,
    };
    runtime.CopyBuffer(src_buffer, dst_buffer, std::span{&copy, 1});
}

u32 Rasterizer::ReadDataFromGds(u32 gds_offset) {
    DrainDrawPipe();
    auto* gds_buf = buffer_cache.GetGdsBuffer();
    u32 value;
    std::memcpy(&value, gds_buf->mapped_data.data() + gds_offset, sizeof(u32));
    return value;
}

bool Rasterizer::InvalidateMemory(VAddr addr, u64 size, bool assume_locks) {
    DrainDrawPipe();
    if (!IsMapped(addr, size)) {
        // Not GPU mapped memory, can skip invalidation logic entirely.
        return false;
    }
    buffer_cache.InvalidateMemory(addr, size, assume_locks);
    texture_cache.InvalidateMemory(addr, size);
    return true;
}

bool Rasterizer::OnWriteFault(VAddr addr, bool assume_locks) {
    DrainDrawPipe();
    if (!InvalidateMemory(addr, 8, assume_locks)) {
        return false;
    }
    buffer_cache.ExtendWriteFault(addr);
    return true;
}

bool Rasterizer::ReadMemory(VAddr addr, u64 size, bool assume_locks) {
    DrainDrawPipe();
    if (!IsMapped(addr, size)) {
        // Not GPU mapped memory, can skip invalidation logic entirely.
        return false;
    }
    buffer_cache.ReadMemory(addr, size, false, assume_locks);
    return true;
}

void Rasterizer::OnGuestFlip() {
    // The age of GPU data in the buffer cache's pages (BufferCache::InvalidateMemory).
    VideoCore::g_guest_frames.fetch_add(1, std::memory_order_relaxed);
    if (StaleCheckEnabled()) {
        CheckComputeOutputs();
        auto& t = Stale();
        t.slots.clear();
        ++t.frames;
    }
}

void Rasterizer::CheckComputeOutputs() {
    static const u64 every = [] {
        const char* env = std::getenv("BB_OUTPUT_CHECK");
        return env ? std::strtoull(env, nullptr, 10) : 0ull;
    }();
    if (!every || !StaleCheckEnabled()) {
        return;
    }
    static u64 checked = 0, reports = 0;
    if (Stale().frames % every) {
        return;
    }
    auto& t = Stale();
    VAddr low = ~VAddr{0}, high = 0;
    for (const auto& slot : t.slots) {
        low = std::min(low, slot.start);
        high = std::max(high, slot.end);
    }
    if (high <= low || !memory->IsValidGpuMapping(low, high - low)) {
        return;
    }
    // GPU-written vertices only exist on the GPU: copied back first (waits for the GPU).
    buffer_cache.ReadMemory(low, high - low, false, true);
    for (const auto& [start, end, stride, cs_hash, input] : t.slots) {
        if (stride < 12) {
            continue;
        }
        ++checked;
        u32 bad = 0, zero = 0, first = ~0u, count = 0;
        float sample[3]{};
        // Interleaved vertices, the position first (U3's deformed vertex streams).
        for (VAddr a = start; a + stride <= end; a += stride, ++count) {
            const auto* f = reinterpret_cast<const float*>(a);
            const bool insane = !(std::fabs(f[0]) < 1e5f && std::fabs(f[1]) < 1e5f &&
                                  std::fabs(f[2]) < 1e5f);
            const bool is_zero = f[0] == 0.0f && f[1] == 0.0f && f[2] == 0.0f;
            if ((insane || is_zero) && first == ~0u) {
                first = count;
                std::memcpy(sample, f, sizeof(sample));
            }
            bad += insane;
            zero += is_zero;
        }
        if ((bad || zero) && reports++ < 300) {
            std::printf("Output check: frame %llu cs %08x slot %#llx (%u vertices, stride %u): %u "
                        "impossible, %u zero, first at %u (%g %g %g) (%llu slots checked)\n",
                        static_cast<unsigned long long>(t.frames), cs_hash,
                        static_cast<unsigned long long>(start), count, stride, bad, zero, first,
                        sample[0], sample[1], sample[2], static_cast<unsigned long long>(checked));
        }
    }
}

void Rasterizer::ProcessDownloadImages() {
    DrainDrawPipe();
    texture_cache.ProcessDownloadImages();
}

bool Rasterizer::IsMapped(VAddr addr, u64 size) {
    if (size == 0) {
        // There is no memory, so not mapped.
        return false;
    }
    if (static_cast<u64>(addr) > std::numeric_limits<u64>::max() - size) {
        // Memory range wrapped the address space, cannot be mapped.
        return false;
    }
    const auto range = decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);

    Common::RecursiveSharedLock lock{mapped_ranges_mutex};
    return boost::icl::contains(mapped_ranges, range);
}

void Rasterizer::MapMemory(VAddr addr, u64 size) {
    {
        std::scoped_lock lock{mapped_ranges_mutex};
        mapped_ranges += decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);
    }
}

void Rasterizer::RegisterMemory(VAddr addr, u64 size) {
    page_manager.OnGpuMap(addr, size);
}

void Rasterizer::UnmapMemory(VAddr addr, u64 size) {
    // bbport: guest threads unmap memory (games that move their pages do it hundreds of times
    // per level load). The caches are changed on the command processor thread, between draws:
    // a texture freed while that thread was preparing a draw with it reached the GPU destroyed
    // (device lost reading an invalid address).
    const auto unmap = [this, addr, size] {
        DrainDrawPipe();
        buffer_cache.InvalidateMemory(addr, size, true);
        texture_cache.UnmapMemory(addr, size);
    };
    if (AmdGpu::Liverpool::OnProcessorThread()) {
        unmap();
    } else {
        liverpool->SendCommand<true>(unmap);
    }
    {
        std::scoped_lock lock{mapped_ranges_mutex};
        mapped_ranges -= decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);
    }
}

void Rasterizer::UpdateDynamicState(const GraphicsPipeline* pipeline, const bool is_indexed) const {
    UpdateViewportScissorState();
    UpdateDepthStencilState();
    UpdatePrimitiveState(is_indexed);
    UpdateRasterizationState();
    UpdateColorBlendingState(pipeline);

    auto& dynamic_state = scheduler.GetDynamicState();
    dynamic_state.CommitWith(instance.IsDepthBoundsSupported(),
                             instance.IsDynamicColorWriteMaskSupported(),
                             instance.IsAttachmentFeedbackLoopLayoutSupported(),
                             [&](auto&& command) { scheduler.Record(std::move(command)); });
}

void Rasterizer::UpdateViewportScissorState() const {
    const auto& regs = Regs();

    const auto combined_scissor_value_tl = [](s16 scr, s16 win, s16 gen, s16 win_offset) {
        return std::max({scr, s16(win + win_offset), s16(gen + win_offset)});
    };
    const auto combined_scissor_value_br = [](s16 scr, s16 win, s16 gen, s16 win_offset) {
        return std::min({scr, s16(win + win_offset), s16(gen + win_offset)});
    };
    const bool enable_offset = !regs.window_scissor.window_offset_disable;

    AmdGpu::Scissor scsr{};
    scsr.top_left_x = combined_scissor_value_tl(
        regs.screen_scissor.top_left_x, s16(regs.window_scissor.top_left_x),
        s16(regs.generic_scissor.top_left_x),
        enable_offset ? regs.window_offset.window_x_offset : 0);
    scsr.top_left_y = combined_scissor_value_tl(
        regs.screen_scissor.top_left_y, s16(regs.window_scissor.top_left_y),
        s16(regs.generic_scissor.top_left_y),
        enable_offset ? regs.window_offset.window_y_offset : 0);
    scsr.bottom_right_x = combined_scissor_value_br(
        regs.screen_scissor.bottom_right_x, regs.window_scissor.bottom_right_x,
        regs.generic_scissor.bottom_right_x,
        enable_offset ? regs.window_offset.window_x_offset : 0);
    scsr.bottom_right_y = combined_scissor_value_br(
        regs.screen_scissor.bottom_right_y, regs.window_scissor.bottom_right_y,
        regs.generic_scissor.bottom_right_y,
        enable_offset ? regs.window_offset.window_y_offset : 0);

    boost::container::static_vector<vk::Viewport, AmdGpu::NUM_VIEWPORTS> viewports;
    boost::container::static_vector<vk::Rect2D, AmdGpu::NUM_VIEWPORTS> scissors;

    if (regs.polygon_control.enable_window_offset &&
        (regs.window_offset.window_x_offset != 0 || regs.window_offset.window_y_offset != 0)) {
        LOG_ERROR(Render_Vulkan,
                  "PA_SU_SC_MODE_CNTL.VTX_WINDOW_OFFSET_ENABLE support is not yet implemented.");
    }

    const auto& vp_ctl = regs.viewport_control;
    for (u32 i = 0; i < AmdGpu::NUM_VIEWPORTS; i++) {
        const auto& vp = regs.viewports[i];
        const auto& vp_d = regs.viewport_depths[i];
        if (vp.xscale == 0) {
            continue;
        }

        const auto zoffset = vp_ctl.zoffset_enable ? vp.zoffset : 0.f;
        const auto zscale = vp_ctl.zscale_enable ? vp.zscale : 1.f;

        vk::Viewport viewport{};

        // https://gitlab.freedesktop.org/mesa/mesa/-/blob/209a0ed/src/amd/vulkan/radv_pipeline_graphics.c#L688-689
        // https://gitlab.freedesktop.org/mesa/mesa/-/blob/209a0ed/src/amd/vulkan/radv_cmd_buffer.c#L3103-3109
        // When the clip space is ranged [-1...1], the zoffset is centered.
        // By reversing the above viewport calculations, we get the following:
        if (regs.clipper_control.clip_space == AmdGpu::ClipSpace::MinusWToW) {
            viewport.minDepth = zoffset - zscale;
            viewport.maxDepth = zoffset + zscale;
        } else {
            viewport.minDepth = zoffset;
            viewport.maxDepth = zoffset + zscale;
        }

        if (!instance.IsDepthRangeUnrestrictedSupported()) {
            // Unrestricted depth range not supported by device. Restrict to valid range.
            viewport.minDepth = std::max(viewport.minDepth, 0.f);
            viewport.maxDepth = std::min(viewport.maxDepth, 1.f);
        }

        if (regs.IsClipDisabled()) {
            // In case if clipping is disabled we patch the shader to convert vertex position
            // from screen space coordinates to NDC by defining a render space as full hardware
            // window range [0..16383, 0..16383] and setting the viewport to its size.
            viewport.x = 0.f;
            viewport.y = 0.f;
            viewport.width = float(std::min<u32>(instance.GetMaxViewportWidth(), 16_KB));
            viewport.height = float(std::min<u32>(instance.GetMaxViewportHeight(), 16_KB));
        } else {
            const auto xoffset = vp_ctl.xoffset_enable ? vp.xoffset : 0.f;
            const auto xscale = vp_ctl.xscale_enable ? vp.xscale : 1.f;
            const auto yoffset = vp_ctl.yoffset_enable ? vp.yoffset : 0.f;
            const auto yscale = vp_ctl.yscale_enable ? vp.yscale : 1.f;

            // bbport: sub-pixel jitter of scene geometry for the temporal upscaler; the same
            // shift as jittering the projection.
            viewport.x = (xoffset - xscale) * target_scale[0] + draw_jitter[0];
            viewport.y = (yoffset - yscale) * target_scale[1] + draw_jitter[1];
            viewport.width = xscale * 2.0f * target_scale[0];
            viewport.height = yscale * 2.0f * target_scale[1];
        }

        viewports.push_back(viewport);

        auto vp_scsr = scsr;
        if (regs.mode_control.vport_scissor_enable) {
            vp_scsr.top_left_x =
                std::max(vp_scsr.top_left_x, s16(regs.viewport_scissors[i].top_left_x));
            vp_scsr.top_left_y =
                std::max(vp_scsr.top_left_y, s16(regs.viewport_scissors[i].top_left_y));
            vp_scsr.bottom_right_x = std::min(AmdGpu::Scissor::Clamp(vp_scsr.bottom_right_x),
                                              regs.viewport_scissors[i].bottom_right_x);
            vp_scsr.bottom_right_y = std::min(AmdGpu::Scissor::Clamp(vp_scsr.bottom_right_y),
                                              regs.viewport_scissors[i].bottom_right_y);
        }
        if (target_scale[0] != 1.0f || target_scale[1] != 1.0f) {
            const auto scale = [](s32 v, float f) { return s32(std::lround(float(v) * f)); };
            const s32 x0 = scale(vp_scsr.top_left_x, target_scale[0]);
            const s32 y0 = scale(vp_scsr.top_left_y, target_scale[1]);
            const s32 x1 = scale(vp_scsr.top_left_x + s32(vp_scsr.GetWidth()), target_scale[0]);
            const s32 y1 = scale(vp_scsr.top_left_y + s32(vp_scsr.GetHeight()), target_scale[1]);
            scissors.push_back({
                .offset = {x0, y0},
                .extent = {u32(std::max(x1 - x0, 0)), u32(std::max(y1 - y0, 0))},
            });
        } else {
            scissors.push_back({
                .offset = {vp_scsr.top_left_x, vp_scsr.top_left_y},
                .extent = {vp_scsr.GetWidth(), vp_scsr.GetHeight()},
            });
        }
    }

    if (viewports.empty()) {
        // Vulkan requires providing at least one viewport.
        constexpr vk::Viewport empty_viewport = {
            .x = -1.0f,
            .y = -1.0f,
            .width = 1.0f,
            .height = 1.0f,
            .minDepth = 0.0f,
            .maxDepth = 1.0f,
        };
        constexpr vk::Rect2D empty_scissor = {
            .offset = {0, 0},
            .extent = {1, 1},
        };
        viewports.push_back(empty_viewport);
        scissors.push_back(empty_scissor);
    }

    auto& dynamic_state = scheduler.GetDynamicState();
    dynamic_state.SetViewports(viewports);
    dynamic_state.SetScissors(scissors);
}

void Rasterizer::UpdateDepthStencilState() const {
    const auto& regs = Regs();
    auto& dynamic_state = scheduler.GetDynamicState();

    const auto depth_test_enabled =
        regs.depth_control.depth_enable && regs.depth_buffer.DepthValid();
    dynamic_state.SetDepthTestEnabled(depth_test_enabled);
    if (depth_test_enabled) {
        dynamic_state.SetDepthWriteEnabled(regs.depth_control.depth_write_enable &&
                                           !regs.depth_render_control.depth_clear_enable);
        dynamic_state.SetDepthCompareOp(LiverpoolToVK::CompareOp(regs.depth_control.depth_func));
    }

    const auto depth_bounds_test_enabled = regs.depth_control.depth_bounds_enable;
    dynamic_state.SetDepthBoundsTestEnabled(depth_bounds_test_enabled);
    if (depth_bounds_test_enabled) {
        dynamic_state.SetDepthBounds(regs.depth_bounds_min, regs.depth_bounds_max);
    }

    const auto depth_bias_enabled = regs.polygon_control.NeedsBias();
    dynamic_state.SetDepthBiasEnabled(depth_bias_enabled);
    if (depth_bias_enabled) {
        const bool front = regs.polygon_control.enable_polygon_offset_front;
        dynamic_state.SetDepthBias(
            front ? regs.poly_offset.front_offset : regs.poly_offset.back_offset,
            regs.poly_offset.depth_bias,
            (front ? regs.poly_offset.front_scale : regs.poly_offset.back_scale) / 16.f);
    }

    const auto stencil_test_enabled =
        regs.depth_control.stencil_enable && regs.depth_buffer.StencilValid();
    dynamic_state.SetStencilTestEnabled(stencil_test_enabled);
    if (stencil_test_enabled) {
        const StencilOps front_ops{
            .fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_fail_front),
            .pass_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zpass_front),
            .depth_fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zfail_front),
            .compare_op = LiverpoolToVK::CompareOp(regs.depth_control.stencil_ref_func),
        };
        // A rect list has no back face on the GPU, so it always takes the front stencil state.
        // Its tessellation emulation can come out back-facing on the host.
        const bool use_back = regs.depth_control.backface_enable &&
                              regs.primitive_type != AmdGpu::PrimitiveType::RectList;
        const StencilOps back_ops = use_back ? StencilOps{
            .fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_fail_back),
            .pass_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zpass_back),
            .depth_fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zfail_back),
            .compare_op = LiverpoolToVK::CompareOp(regs.depth_control.stencil_bf_func),
        } : front_ops;
        dynamic_state.SetStencilOps(front_ops, back_ops);

        const bool stencil_clear = regs.depth_render_control.stencil_clear_enable;
        const auto front = regs.stencil_ref_front;
        const auto back = use_back ? regs.stencil_ref_back : regs.stencil_ref_front;
        // GCN REPLACE_OP writes DB_STENCILREFMASK.STENCILOPVAL, so a face whose stencil ops
        // include ReplaceOp takes its Vulkan reference from op_val.
        const auto& sc = regs.stencil_control;
        const auto uses_op_val = [](AmdGpu::StencilFunc fail, AmdGpu::StencilFunc zpass,
                                    AmdGpu::StencilFunc zfail) {
            return fail == AmdGpu::StencilFunc::ReplaceOp ||
                   zpass == AmdGpu::StencilFunc::ReplaceOp ||
                   zfail == AmdGpu::StencilFunc::ReplaceOp;
        };
        const bool front_op =
            uses_op_val(sc.stencil_fail_front, sc.stencil_zpass_front, sc.stencil_zfail_front);
        const bool back_op =
            use_back ? uses_op_val(sc.stencil_fail_back, sc.stencil_zpass_back, sc.stencil_zfail_back)
                     : front_op;
        const auto ref_conflict = [](AmdGpu::CompareFunc func, const AmdGpu::StencilRefMask& ref) {
            return func != AmdGpu::CompareFunc::Always && func != AmdGpu::CompareFunc::Never &&
                   ref.stencil_test_val != ref.stencil_op_val;
        };
        if ((front_op && ref_conflict(regs.depth_control.stencil_ref_func, front)) ||
            (back_op && use_back &&
             ref_conflict(regs.depth_control.stencil_bf_func, back))) {
            LOG_WARNING(Render_Vulkan, "Stencil test requires test_val while ReplaceOp requires "
                                       "op_val; the stencil test will use op_val");
        }
        dynamic_state.SetStencilReferences(front_op ? front.stencil_op_val : front.stencil_test_val,
                                           back_op ? back.stencil_op_val : back.stencil_test_val);
        dynamic_state.SetStencilWriteMasks(!stencil_clear ? front.stencil_write_mask : 0U,
                                           !stencil_clear ? back.stencil_write_mask : 0U);
        dynamic_state.SetStencilCompareMasks(front.stencil_mask, back.stencil_mask);
    }
}

void Rasterizer::UpdatePrimitiveState(const bool is_indexed) const {
    const auto& regs = Regs();
    auto& dynamic_state = scheduler.GetDynamicState();

    const auto is_list_topology = [](const AmdGpu::PrimitiveType type) {
        const auto topology = LiverpoolToVK::PrimitiveType(type);
        return topology == vk::PrimitiveTopology::ePointList ||
               topology == vk::PrimitiveTopology::eLineList ||
               topology == vk::PrimitiveTopology::eTriangleList ||
               topology == vk::PrimitiveTopology::eLineListWithAdjacency ||
               topology == vk::PrimitiveTopology::eTriangleListWithAdjacency;
    };
    const auto is_patch_list_topology = [](const AmdGpu::PrimitiveType type) {
        // Quad and rect lists are emulated using tessellation.
        return type == AmdGpu::PrimitiveType::PatchPrimitive ||
               type == AmdGpu::PrimitiveType::QuadList || type == AmdGpu::PrimitiveType::RectList;
    };

    const auto prim_restart =
        (regs.enable_primitive_restart & 1) != 0 &&
        (instance.IsListRestartSupported() || !is_list_topology(regs.primitive_type)) &&
        (instance.IsPatchListRestartSupported() || !is_patch_list_topology(regs.primitive_type));
    ASSERT_MSG(!is_indexed || !prim_restart || regs.primitive_restart_index == 0xFFFF ||
                   regs.primitive_restart_index == 0xFFFFFFFF,
               "Primitive restart index other than -1 is not supported yet");

    const auto cull_mode = LiverpoolToVK::IsPrimitiveCulled(regs.primitive_type)
                               ? LiverpoolToVK::CullMode(regs.polygon_control.CullingMode())
                               : vk::CullModeFlagBits::eNone;
    const auto front_face = LiverpoolToVK::FrontFace(regs.polygon_control.front_face);

    dynamic_state.SetPrimitiveRestartEnabled(prim_restart);
    dynamic_state.SetRasterizerDiscardEnabled(regs.clipper_control.dx_rasterization_kill);
    dynamic_state.SetCullMode(cull_mode);
    dynamic_state.SetFrontFace(front_face);
}

void Rasterizer::UpdateRasterizationState() const {
    const auto& regs = Regs();
    auto& dynamic_state = scheduler.GetDynamicState();
    dynamic_state.SetLineWidth(regs.line_control.Width());
}

void Rasterizer::UpdateColorBlendingState(const GraphicsPipeline* pipeline) const {
    const auto& regs = Regs();
    auto& dynamic_state = scheduler.GetDynamicState();
    dynamic_state.SetBlendConstants(regs.blend_constants);
    dynamic_state.SetColorWriteMasks(pipeline->GetGraphicsKey().write_masks);
    dynamic_state.SetAttachmentFeedbackLoopEnabled(attachment_feedback_loop);
}

void Rasterizer::ScopeMarkerBegin(const std::string_view& str, bool from_guest) {
    DrainDrawPipe();
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.beginDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
        .pLabelName = str.data(),
    });
}

void Rasterizer::ScopeMarkerEnd(bool from_guest) {
    DrainDrawPipe();
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.endDebugUtilsLabelEXT();
}

void Rasterizer::ScopedMarkerInsert(const std::string_view& str, bool from_guest) {
    DrainDrawPipe();
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.insertDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
        .pLabelName = str.data(),
    });
}

void Rasterizer::ScopedMarkerInsertColor(const std::string_view& str, const u32 color,
                                         bool from_guest) {
    DrainDrawPipe();
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.insertDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
        .pLabelName = str.data(),
        .color = std::array<f32, 4>(
            {(f32)((color >> 16) & 0xff) / 255.0f, (f32)((color >> 8) & 0xff) / 255.0f,
             (f32)(color & 0xff) / 255.0f, (f32)((color >> 24) & 0xff) / 255.0f})});
}

std::thread::id Rasterizer::GetGpuCommandProcessorThread() {
    return liverpool->GetGpuCommandProcessorThread();
}

#if defined(__linux__) || defined(_WIN32)
u32 Rasterizer::GetGpuCommandProcessorThreadId() {
    return liverpool->GetGpuCommandProcessorThreadId();
}
#endif

} // namespace Vulkan

namespace Vulkan {

void Rasterizer::MarkPass(const GraphicsPipeline* pipeline, const RenderState& state) {
    auto* profiler = GpuProfiler::Get();
    if (!profiler || !scheduler.WillBeginRendering(state)) {
        return;
    }
    const auto& vs = pipeline->GetStage(Shader::SwStage::Vertex);
    const auto* ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
    std::array<u64, AmdGpu::NUM_COLOR_BUFFERS + 6> parts{};
    parts[0] = state.width | u64(state.height) << 32;
    parts[1] = vs.pgm_hash;
    parts[2] = ps ? ps->pgm_hash : 0;
    parts[3] = db_desc.first ? u64(texture_cache.GetImage(db_desc.first).info.pixel_format) : 0;
    for (u32 cb = 0; cb < state.num_color_attachments && cb < AmdGpu::NUM_COLOR_BUFFERS; ++cb) {
        parts[4 + cb] = cb_descs[cb].first
                            ? u64(texture_cache.GetImage(cb_descs[cb].first).info.pixel_format) + 1
                            : 0;
    }
    const u64 key = XXH3_64bits(parts.data(), sizeof(parts));
    profiler->Mark(key, [&] {
        std::string targets;
        for (u32 cb = 0; cb < state.num_color_attachments; ++cb) {
            targets += cb_descs[cb].first
                           ? vk::to_string(texture_cache.GetImage(cb_descs[cb].first).info.pixel_format)
                           : std::string{"-"};
            targets += ' ';
        }
        return fmt::format("pass {}x{} [{}] depth {} vs {:016x} ps {:016x}", state.width,
                           state.height, targets,
                           db_desc.first ? vk::to_string(
                                               texture_cache.GetImage(db_desc.first).info.pixel_format)
                                         : std::string{"-"},
                           vs.pgm_hash, ps ? ps->pgm_hash : 0);
    });
}

void Rasterizer::NoteFrameStart() {
    if (auto* profiler = GpuProfiler::Get()) {
        profiler->BeginFrame();
    }
    const u64 frame = BbStats::gpu_frames.fetch_add(1, std::memory_order_relaxed) + 1;
    // BB_BUFFER_STATS=1: how many earlier frames the GPU has not finished when the GPU thread
    // starts a frame — the lag that decides whether guest memory can be read in place.
    static const bool stats = [] {
        const char* value = std::getenv("BB_BUFFER_STATS");
        return value && value[0] == '1';
    }();
    if (!stats) {
        return;
    }
    static std::array<u64, 16> frame_ticks{};
    static std::array<u64, 17> lag_histogram{};
    u32 lag = 0;
    for (u32 back = 1; back < frame_ticks.size() && back < frame; ++back) {
        const u64 tick = frame_ticks[(frame - back) % frame_ticks.size()];
        if (tick && !scheduler.IsFree(tick)) {
            lag = back;
        }
    }
    ++lag_histogram[lag];
    frame_ticks[frame % frame_ticks.size()] = scheduler.CurrentTick();
    if (frame % 600 == 0) {
        std::printf("GPU lag at frame start (frames not finished: count):");
        for (u32 i = 0; i < lag_histogram.size(); ++i) {
            if (lag_histogram[i]) {
                std::printf(" %u:%llu", i, static_cast<unsigned long long>(lag_histogram[i]));
            }
        }
        std::printf("\n");
        lag_histogram = {};
    }
}

} // namespace Vulkan
