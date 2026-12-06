// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>
#include <vector>
#include "common/assert.h"
#include "shader_recompiler/runtime_info.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"

namespace Vulkan {

// bbport: swaps the object motion address stand-ins in a vertex shader (runtime_info.h,
// MotionVectors) for the session's buffer addresses. The cache stores the stand-ins.
static void PatchMotionAddresses(std::vector<u32>& code) {
    using Shader::MotionVectors;
    constexpr u32 OpConstant = 43;
    for (size_t at = 5; at < code.size();) {
        const u32 op = code[at] & 0xFFFF;
        const u32 words = code[at] >> 16;
        if (words == 0 || at + words > code.size()) {
            return;
        }
        if (op == OpConstant && words == 5) {
            const u64 value = u64(code[at + 3]) | u64(code[at + 4]) << 32;
            u64 patched = value;
            if (value - MotionVectors::ParamsPlaceholder <= 16) {
                patched = MotionVectors::params_address + (value - MotionVectors::ParamsPlaceholder);
            } else if (value == MotionVectors::PositionsPlaceholder) {
                patched = MotionVectors::positions_address;
            }
            if (patched != value) {
                code[at + 3] = u32(patched);
                code[at + 4] = u32(patched >> 32);
            }
        }
        at += words;
    }
}

// bbport: BB_GAME_RES (the game renders at another size than 1920x1080). The compute shader that
// composes the decoded movie frame maps each output pixel to the video texture with constants
// baked for 1920x1088: (x + 0.5) / 1920 and (y + 0.5) / 1088. With the movie fitted into a W x H
// canvas (videodec2_impl.cpp) the constants become 1 / W and 1 / H. The shader is found by those
// four floats, so every game and version is covered.
static bool PatchMovieScale(std::vector<u32>& code) {
    static const std::pair<u32, u32> size = [] {
        unsigned w = 0, h = 0;
        const char* res = std::getenv("BB_GAME_RES");
        if (!res || std::sscanf(res, "%ux%u", &w, &h) != 2 || w < 640 || h < 360 ||
            (w == 1920 && h == 1080)) {
            return std::pair<u32, u32>{0, 0};
        }
        return std::pair<u32, u32>{w & ~1u, h & ~1u};
    }();
    if (!size.first) {
        return false;
    }
    const auto bits = [](float f) {
        u32 v;
        std::memcpy(&v, &f, sizeof(v));
        return v;
    };
    const u32 from[4] = {bits(1.0f / 1920.0f), bits(0.5f / 1920.0f), bits(1.0f / 1088.0f),
                         bits(0.5f / 1088.0f)};
    // BB_MOVIE_GPU_SCALE: the decoder embeds the native 1920x1080 frame in the top-left of the
    // W x H canvas (16:9 only). Map output x to texture x * 1920/W, i.e. UV = (x+0.5)*1920/W^2;
    // the GPU samples/upscales the embedded frame instead of the CPU swscaling it.
    const char *gpu = std::getenv("BB_MOVIE_GPU_SCALE");
    const bool embed = gpu && gpu[0] == '1' && size.first * 9 == size.second * 16;
    const float kw = embed ? 1920.0f / (float(size.first) * float(size.first))
                           : 1.0f / float(size.first);
    const float kh = embed ? 1080.0f / (float(size.second) * float(size.second))
                           : 1.0f / float(size.second);
    const u32 to[4] = {bits(kw), bits(0.5f * kw), bits(kh), bits(0.5f * kh)};
    size_t found[4] = {~size_t{0}, ~size_t{0}, ~size_t{0}, ~size_t{0}};
    constexpr u32 OpConstant = 43;
    for (size_t at = 5; at < code.size();) {
        const u32 op = code[at] & 0xFFFF;
        const u32 words = code[at] >> 16;
        if (words == 0 || at + words > code.size()) {
            return false;
        }
        if (op == OpConstant && words == 4) {
            for (int i = 0; i < 4; ++i) {
                if (code[at + 3] == from[i]) {
                    found[i] = at + 3;
                }
            }
        }
        at += words;
    }
    for (int i = 0; i < 4; ++i) {
        if (found[i] == ~size_t{0}) {
            return false;
        }
    }
    for (int i = 0; i < 4; ++i) {
        code[found[i]] = to[i];
    }
    static bool printed = false;
    if (!printed) {
        printed = true;
        std::printf("Movie compose shader: video scale 1/%u x 1/%u\n", size.first, size.second);
    }
    return true;
}

vk::ShaderModule CompileSPV(std::span<const u32> code, vk::Device device) {
    // Test knob: BB_TEST_SPV_SALT=<n> changes the SPIR-V generator word of every module, so the
    // driver's own on-disk shader cache cannot hit (a cold-driver measurement on a used PC).
    static const char* salt_env = std::getenv("BB_TEST_SPV_SALT");
    std::vector<u32> patched;
    if (Shader::MotionVectors::positions_address != 0 && code.size() > 5) {
        // Cheap pre-check: only vertex shaders with the motion path contain the stand-ins.
        bool has_placeholder = false;
        for (size_t i = 5; i + 1 < code.size() && !has_placeholder; ++i) {
            has_placeholder = code[i + 1] == u32(Shader::MotionVectors::ParamsPlaceholder >> 32) &&
                              code[i] == u32(Shader::MotionVectors::ParamsPlaceholder);
        }
        if (has_placeholder) {
            patched.assign(code.begin(), code.end());
            PatchMotionAddresses(patched);
            code = patched;
        }
    }
    std::vector<u32> movie_patched;
    if (code.size() > 5 && std::getenv("BB_GAME_RES")) {
        // Cheap pre-check before copying: the 1 / 1920 constant.
        float inv = 1.0f / 1920.0f;
        u32 inv_bits;
        std::memcpy(&inv_bits, &inv, sizeof(inv_bits));
        bool has = false;
        for (size_t i = 5; i < code.size() && !has; ++i) {
            has = code[i] == inv_bits;
        }
        if (has) {
            std::vector<u32> scaled(code.begin(), code.end());
            if (PatchMovieScale(scaled)) {
                movie_patched = std::move(scaled);
                code = movie_patched;
            }
        }
    }
    std::vector<u32> salted;
    if (salt_env && code.size() > 5) {
        salted.assign(code.begin(), code.end());
        salted[2] ^= u32(std::strtoul(salt_env, nullptr, 0)) * 2654435761u;
        code = salted;
    }
    const vk::ShaderModuleCreateInfo shader_info = {
        .codeSize = code.size() * sizeof(u32),
        .pCode = code.data(),
    };

    auto [module_result, module] = device.createShaderModule(shader_info);
    ASSERT_MSG(module_result == vk::Result::eSuccess, "Failed to compile SPIR-V shader: {}",
               vk::to_string(module_result));
    return module;
}

} // namespace Vulkan
