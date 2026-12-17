// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdlib>

#include "shader_recompiler/ir/basic_block.h"
#include "shader_recompiler/ir/passes/resource_pass.h"
#include "shader_recompiler/ir/program.h"

namespace Shader {
struct Profile;
void InjectClipDistanceAttributes(IR::Program& program, RuntimeInfo& runtime_info);

/// bbport: SharedMemoryBarrierPass also covers workgroups larger than one 64-lane wave.
/// BB_WAVE_LDS_BARRIERS=0: only workgroups of exactly one wave, as before (part of the shader
/// cache version, so a change rebuilds the cache).
inline bool WaveLdsBarriers() {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_WAVE_LDS_BARRIERS");
        return !(env && env[0] == '0');
    }();
    return enabled;
}

/// bbport: shared memory accesses beyond the workgroup's allocation behave as on GCN (reads 0,
/// writes dropped). BB_LDS_RANGE=0: unchecked, as before (part of the shader cache version, so
/// a change rebuilds the cache).
inline bool LdsOutOfRange() {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_LDS_RANGE");
        return !(env && env[0] == '0');
    }();
    return enabled;
}
} // namespace Shader

namespace Shader::Optimization {

void SsaRewritePass(IR::Program& program);
void SsaRepairPass(IR::Program& program);
void PhiSimplificationPass(IR::Program& program);
void InverseBallotEliminationPass(IR::Program& program);
void LowerWave64BallotPass(IR::Program& program, const RuntimeInfo& runtime_info,
                           const Profile& profile);
void LowerHardwareIntrinsics(IR::Program& program);
void LowerPhisToRegsPass(IR::Program& program);
void DeadCodeEliminationPass(IR::Program& program);
/// bbport: exact integers from interpolated float varyings on GPUs without manual interpolation.
void InterpolatedIntegerPass(IR::Program& program);
void ConstantPropagationPass(IR::BlockList& program);
void FlattenExtendedUserdataPass(IR::Program& program);
void ReadLaneEliminationPass(IR::Program& program);
ResourceDiscoveryList ResourceDiscoverPass(IR::Program& program, const Profile& profile);
void ResourcePatchingPass(Shader::Info& info, const ResourceDiscoveryList& sharp_usages,
                          const Profile& profile);
void CollectShaderInfoPass(IR::Program& program, const Profile& profile);
void LowerBufferFormatToRaw(IR::Program& program);
/// bbport (Mevlock, from BilalReloaded's port): clamps the loop bound of the effect/crowd skinning
/// shaders and a shadow filter (effect_loop_clamp_pass.cpp); EffectLoopClamp tells whether a shader
/// gets it (cache names).
void EffectLoopClampPass(IR::Program& program);
bool EffectLoopClamp(u64 pgm_hash);
void LowerUserClipPlanes(IR::Program& program, const RuntimeInfo& runtime_info);
void LowerFp64ToFp32(IR::Program& program);
void RingAccessElimination(const IR::Program& program, const RuntimeInfo& runtime_info);
void TessellationPreprocess(IR::Program& program, RuntimeInfo& runtime_info);
void HullShaderTransform(IR::Program& program, const RuntimeInfo& runtime_info);
void DomainShaderTransform(const IR::Program& program, const RuntimeInfo& runtime_info);
/// bbport (BilalReloaded): shaders that get barriers between the halves of a 64-lane wave.
bool MultiwaveLdsBarriers(u64 pgm_hash);
void SharedMemoryBarrierPass(IR::Program& program, const RuntimeInfo& runtime_info,
                             const Profile& profile);
void SharedMemorySimplifyPass(IR::Program& program, const Profile& profile);
void SharedMemoryToStoragePass(IR::Program& program, const RuntimeInfo& runtime_info,
                               const Profile& profile);
void SharedMemoryRangePass(IR::Program& program, const RuntimeInfo& runtime_info,
                           const Profile& profile);

} // namespace Shader::Optimization
