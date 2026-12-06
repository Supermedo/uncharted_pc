// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "videodec2_impl.h"

#include "common/alignment.h"
#include "common/assert.h"
#include "common/logging/log.h"
#include "video_utils.h"
#include "videodec_error.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <cstdio>

#include "common/support/avdec.h"

namespace Libraries::Videodec2 {

// The games read the chroma plane after luma rows padded to 64 (1088 for 1080p; 1472 for 1440p).
static constexpr u32 kHeightAlignment = 64;

// Frames fitted into a game display size (BB_GAME_RES) use the display's own row length (3440 for
// 3440x1440), which the games take as the pitch of the movie planes; others the usual 64.
static u32 PitchAlignment() {
    s32 w = 0, h = 0;
    GameResolution(w, h);
    return w ? 16 : 64;
}

VdecDecoder::VdecDecoder(const OrbisVideodec2DecoderConfigInfo& config_info,
                         const OrbisVideodec2DecoderMemoryInfo& memory_info) {
    const AVCodec* codec = avcodec_find_decoder(
        config_info.codec_type == OrbisVideodec2CodecType::Avc ? AV_CODEC_ID_H264
                                                               : AV_CODEC_ID_HEVC);
    ASSERT(codec);

    m_codec_context = avcodec_alloc_context3(codec);
    ASSERT(m_codec_context);
    m_codec_context->width = config_info.max_frame_width;
    m_codec_context->height = config_info.max_frame_height;
    m_codec_context->flags |= AV_CODEC_FLAG_COPY_OPAQUE;

    avcodec_open2(m_codec_context, codec, nullptr);
}

VdecDecoder::~VdecDecoder() {
    avcodec_free_context(&m_codec_context);
    sws_freeContext(m_sws_context);
    sws_freeContext(m_fit_context);
    av_frame_free(&m_fit_canvas);
}

s32 VdecDecoder::Decode(const OrbisVideodec2InputData& input_data,
                        OrbisVideodec2FrameBuffer& frame_buffer,
                        OrbisVideodec2OutputInfo& output_info) {
    frame_buffer.is_accepted = false;
    output_info.is_valid = false;
    output_info.picture_count = 0;

    if (!input_data.au_data) {
        LOG_ERROR(Lib_Vdec2, "ORBIS_VIDEODEC2_ERROR_ACCESS_UNIT_POINTER");
        return ORBIS_VIDEODEC2_ERROR_ACCESS_UNIT_POINTER;
    }
    if (input_data.au_size == 0) {
        LOG_ERROR(Lib_Vdec2, "ORBIS_VIDEODEC2_ERROR_ACCESS_UNIT_SIZE");
        return ORBIS_VIDEODEC2_ERROR_ACCESS_UNIT_SIZE;
    }

    AVPacket* packet = av_packet_alloc();
    if (!packet) {
        LOG_ERROR(Lib_Vdec2, "Failed to allocate packet");
        return ORBIS_VIDEODEC2_ERROR_API_FAIL;
    }

    packet->data = (u8*)input_data.au_data;
    packet->size = input_data.au_size;
    packet->pts = input_data.pts_data;
    packet->dts = input_data.dts_data;
    packet->opaque = reinterpret_cast<void*>(input_data.attached_data);

    int ret = avcodec_send_packet(m_codec_context, packet);
    if (ret == AVERROR_EOF) {
        // Attempt to flush buffers and try again.
        avcodec_flush_buffers(m_codec_context);
        ret = avcodec_send_packet(m_codec_context, packet);
    }
    if (ret < 0) {
        LOG_ERROR(Lib_Vdec2, "Error sending packet to decoder: {}", ret);
        av_packet_free(&packet);
        return ORBIS_VIDEODEC2_ERROR_API_FAIL;
    }

    AVFrame* frame = av_frame_alloc();
    if (frame == nullptr) {
        LOG_ERROR(Lib_Vdec2, "Failed to allocate frame");
        av_packet_free(&packet);
        return ORBIS_VIDEODEC2_ERROR_API_FAIL;
    }

    ret = avcodec_receive_frame(m_codec_context, frame);
    if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
        LOG_TRACE(Lib_Vdec2, "AVERROR_EOF or AVERROR(EAGAIN)");
        av_packet_free(&packet);
        av_frame_free(&frame);
        return ORBIS_OK;
    } else if (ret < 0) {
        LOG_ERROR(Lib_Vdec2, "Error receiving frame from decoder: {}", ret);
        av_packet_free(&packet);
        av_frame_free(&frame);
        return ORBIS_VIDEODEC2_ERROR_API_FAIL;
    }

    if (frame->flags & AV_FRAME_FLAG_INTERLACED) {
        LOG_ERROR(Lib_Vdec2, "Interlaced video output is not suported.");
    }

    if (frame->format != AV_PIX_FMT_NV12) {
        AVFrame* nv12_frame = ConvertNV12Frame(*frame);
        ASSERT(nv12_frame);
        av_frame_free(&frame);
        frame = nv12_frame;
    }
    frame = FitToDisplay(frame);

    const bool is_avc = m_codec_context->codec_id == AV_CODEC_ID_H264;
    const u64 info_size =
        is_avc ? sizeof(OrbisVideodec2AvcPictureInfo) : sizeof(OrbisVideodec2HevcPictureInfo);
    Videodec::CopyNV12Data((u8*)frame_buffer.frame_buffer,
                           frame_buffer.frame_buffer_size - info_size, *frame, kHeightAlignment, PitchAlignment());
    frame_buffer.is_accepted = true;

    const auto width = Common::AlignUp<u32>(frame->width, 16);
    const auto pitch = Common::AlignUp<u32>(frame->width, PitchAlignment());
    const auto height = Common::AlignUp<u32>(frame->height, kHeightAlignment);

    output_info.is_valid = true;
    output_info.is_error_frame = false;
    output_info.picture_count = 1; // TODO: 2 pictures for interlaced video
    output_info.codec_type = is_avc ? OrbisVideodec2CodecType::Avc : OrbisVideodec2CodecType::Hevc;
    output_info.frame_width = width;
    output_info.frame_pitch = pitch;
    output_info.frame_height = height;
    output_info.frame_buffer = frame_buffer.frame_buffer;
    output_info.frame_buffer_size = (pitch * height * 3) / 2;

    // Only set frameFormat and framePitchInBytes if the game uses the newer struct version.
    if (output_info.this_size == sizeof(OrbisVideodec2OutputInfo)) {
        output_info.frame_format = 0;
        output_info.frame_pitch_in_bytes = pitch;
    }

    if (is_avc) {
        auto& picture_info = *(OrbisVideodec2AvcPictureInfo*)((u8*)output_info.frame_buffer +
                                                              output_info.frame_buffer_size);

        picture_info = {};
        picture_info.is_valid = true;

        picture_info.pts_data = frame->pts;
        picture_info.dts_data = frame->pkt_dts;
        picture_info.attached_data = reinterpret_cast<u64>(frame->opaque);

        picture_info.frame_crop_top_offset = 0;
        picture_info.frame_crop_left_offset = 0;
        picture_info.frame_crop_right_offset = pitch - frame->width;
        picture_info.frame_crop_bottom_offset = height - frame->height;
    } else {
        auto& picture_info = *(OrbisVideodec2HevcPictureInfo*)((u8*)output_info.frame_buffer +
                                                               output_info.frame_buffer_size);
        picture_info = {};
        picture_info.is_valid = true;

        picture_info.pts_data = frame->pts;
        picture_info.dts_data = frame->pkt_dts;
        picture_info.attached_data = reinterpret_cast<u64>(frame->opaque);

        picture_info.frame_crop_top_offset = 0;
        picture_info.frame_crop_left_offset = 0;
        picture_info.frame_crop_right_offset = pitch - frame->width;
        picture_info.frame_crop_bottom_offset = height - frame->height;
    }

    av_packet_free(&packet);
    av_frame_free(&frame);
    return ORBIS_OK;
}

s32 VdecDecoder::Flush(OrbisVideodec2FrameBuffer& frame_buffer,
                       OrbisVideodec2OutputInfo& output_info) {
    frame_buffer.is_accepted = false;
    output_info.is_valid = false;
    output_info.picture_count = 0;

    AVFrame* frame = av_frame_alloc();
    if (!frame) {
        LOG_ERROR(Lib_Vdec2, "Failed to allocate frame");
        return ORBIS_VIDEODEC2_ERROR_API_FAIL;
    }

    avcodec_send_packet(m_codec_context, nullptr);
    int ret = avcodec_receive_frame(m_codec_context, frame);
    if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
        av_frame_free(&frame);
        return ORBIS_OK;
    } else if (ret < 0) {
        LOG_ERROR(Lib_Vdec2, "Error receiving frame from decoder: {}", ret);
        av_frame_free(&frame);
        return ORBIS_VIDEODEC2_ERROR_API_FAIL;
    }

    if (frame->format != AV_PIX_FMT_NV12) {
        AVFrame* nv12_frame = ConvertNV12Frame(*frame);
        ASSERT(nv12_frame);
        av_frame_free(&frame);
        frame = nv12_frame;
    }
    frame = FitToDisplay(frame);

    const bool is_avc = m_codec_context->codec_id == AV_CODEC_ID_H264;
    const u64 info_size =
        is_avc ? sizeof(OrbisVideodec2AvcPictureInfo) : sizeof(OrbisVideodec2HevcPictureInfo);
    Videodec::CopyNV12Data((u8*)frame_buffer.frame_buffer,
                           frame_buffer.frame_buffer_size - info_size, *frame, kHeightAlignment, PitchAlignment());
    frame_buffer.is_accepted = true;

    const auto width = Common::AlignUp<u32>(frame->width, 16);
    const auto pitch = Common::AlignUp<u32>(frame->width, PitchAlignment());
    const auto height = Common::AlignUp<u32>(frame->height, kHeightAlignment);

    output_info.is_valid = true;
    output_info.is_error_frame = false;
    output_info.picture_count = 1; // TODO: 2 pictures for interlaced video
    output_info.codec_type = is_avc ? OrbisVideodec2CodecType::Avc : OrbisVideodec2CodecType::Hevc;
    output_info.frame_width = width;
    output_info.frame_pitch = pitch;
    output_info.frame_height = height;
    output_info.frame_buffer = frame_buffer.frame_buffer;
    output_info.frame_buffer_size = (pitch * height * 3) / 2;

    // Only set frameFormat and framePitchInBytes if the game uses the newer struct version.
    if (output_info.this_size == sizeof(OrbisVideodec2OutputInfo)) {
        output_info.frame_format = 0;
        output_info.frame_pitch_in_bytes = pitch;
    }

    if (m_codec_context->codec_id == AV_CODEC_ID_H264) {
        auto& picture_info = *(OrbisVideodec2AvcPictureInfo*)((u8*)output_info.frame_buffer +
                                                              output_info.frame_buffer_size);

        picture_info = {};
        picture_info.is_valid = true;

        picture_info.pts_data = frame->pts;
        picture_info.dts_data = frame->pkt_dts;
        picture_info.attached_data = reinterpret_cast<u64>(frame->opaque);

        picture_info.frame_crop_top_offset = 0;
        picture_info.frame_crop_left_offset = 0;
        picture_info.frame_crop_right_offset = pitch - frame->width;
        picture_info.frame_crop_bottom_offset = height - frame->height;
    } else {
        auto& picture_info = *(OrbisVideodec2HevcPictureInfo*)((u8*)output_info.frame_buffer +
                                                               output_info.frame_buffer_size);
        picture_info = {};
        picture_info.is_valid = true;

        picture_info.pts_data = frame->pts;
        picture_info.dts_data = frame->pkt_dts;
        picture_info.attached_data = reinterpret_cast<u64>(frame->opaque);

        picture_info.frame_crop_top_offset = 0;
        picture_info.frame_crop_left_offset = 0;
        picture_info.frame_crop_right_offset = pitch - frame->width;
        picture_info.frame_crop_bottom_offset = height - frame->height;
    }

    av_frame_free(&frame);
    return ORBIS_OK;
}

s32 VdecDecoder::Reset() {
    avcodec_flush_buffers(m_codec_context);
    return ORBIS_OK;
}

AVFrame* VdecDecoder::ConvertNV12Frame(AVFrame& frame) {
    AVFrame* nv12_frame = av_frame_alloc();
    nv12_frame->pts = frame.pts;
    nv12_frame->pkt_dts = frame.pkt_dts < 0 ? 0 : frame.pkt_dts;
    nv12_frame->format = AV_PIX_FMT_NV12;
    nv12_frame->width = frame.width;
    nv12_frame->height = frame.height;
    nv12_frame->sample_aspect_ratio = frame.sample_aspect_ratio;
    nv12_frame->crop_top = frame.crop_top;
    nv12_frame->crop_bottom = frame.crop_bottom;
    nv12_frame->crop_left = frame.crop_left;
    nv12_frame->crop_right = frame.crop_right;
    nv12_frame->opaque = frame.opaque;

    av_frame_get_buffer(nv12_frame, 0);

    if (m_sws_context == nullptr) {
        m_sws_context = sws_getContext(frame.width, frame.height, AVPixelFormat(frame.format),
                                       nv12_frame->width, nv12_frame->height, AV_PIX_FMT_NV12,
                                       SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);
    }

    const auto res = sws_scale(m_sws_context, frame.data, frame.linesize, 0, frame.height,
                               nv12_frame->data, nv12_frame->linesize);
    if (res < 0) {
        LOG_ERROR(Lib_Vdec2, "Could not convert to NV12: {}", av_err2str(res));
        return nullptr;
    }

    return nv12_frame;
}

void GameResolution(s32& width, s32& height) {
    static s32 w = -1, h = 0;
    if (w < 0) {
        w = 0;
        unsigned pw = 0, ph = 0;
        if (const char* res = std::getenv("BB_GAME_RES");
            res && std::sscanf(res, "%ux%u", &pw, &ph) == 2 && pw >= 640 && ph >= 360 &&
            !(pw == 1920 && ph == 1080)) {
            w = static_cast<s32>(pw & ~1u);
            h = static_cast<s32>(ph & ~1u);
        }
    }
    width = w;
    height = h;
}

AVFrame* VdecDecoder::FitToDisplay(AVFrame* frame) {
    s32 target_w = 0, target_h = 0;
    GameResolution(target_w, target_h);
    if (!target_w || !frame || frame->format != AV_PIX_FMT_NV12 ||
        (frame->width == target_w && frame->height == target_h)) {
        return frame;
    }
    // BB_MOVIE_GPU_SCALE: embed the native 1920x1080 frame at the top-left of the (16:9)
    // display-sized canvas instead of swscaling it on the CPU. The game still sees the same
    // W x H NV12 buffer, pitch and crop data; vk_shader_util.cpp retargets the compose shader's
    // UV constants (1920/W^2, 1080/H^2) so the GPU does the upscale when sampling it.
    const char *gpu = std::getenv("BB_MOVIE_GPU_SCALE");
    const bool embed = gpu && gpu[0] == '1' && frame->width == 1920 && frame->height == 1080 &&
                       target_w * 9 == target_h * 16;
    // 1ceb225 introduced this fit for BB_GAME_RES, but allocated, zeroed and scaled a fresh
    // 5-9 MB NV12 canvas for every movie frame. On a 1080p-decoded cutscene at 2560x1440 that
    // cost ~80 ms per frame on the CPU (GPU idle, 12-14 FPS cutscenes, issue #719). Keep one
    // canvas per (target/source) size instead and hand out a cheap reference to it.
    if (!m_fit_canvas || m_fit_canvas->width != target_w || m_fit_canvas->height != target_h ||
        m_fit_src_w != frame->width || m_fit_src_h != frame->height || m_fit_embed != embed) {
        av_frame_free(&m_fit_canvas);
        m_fit_canvas = av_frame_alloc();
        if (!m_fit_canvas) {
            return frame;
        }
        m_fit_canvas->format = AV_PIX_FMT_NV12;
        m_fit_canvas->width = target_w;
        m_fit_canvas->height = target_h;
        if (av_frame_get_buffer(m_fit_canvas, 0) < 0) {
            av_frame_free(&m_fit_canvas);
            return frame;
        }
        for (s32 y = 0; y < target_h; ++y) {
            std::memset(m_fit_canvas->data[0] + y * m_fit_canvas->linesize[0], 16, target_w);
        }
        for (s32 y = 0; y < target_h / 2; ++y) {
            std::memset(m_fit_canvas->data[1] + y * m_fit_canvas->linesize[1], 128, target_w);
        }
        m_fit_src_w = frame->width;
        m_fit_src_h = frame->height;
        m_fit_embed = embed;
        m_fit_context = nullptr;
    }

    AVFrame* out = av_frame_alloc();
    if (!out || av_frame_ref(out, m_fit_canvas) < 0) {
        av_frame_free(&out);
        return frame;
    }
    out->pts = frame->pts;
    out->pkt_dts = frame->pkt_dts < 0 ? 0 : frame->pkt_dts;
    out->opaque = frame->opaque;

    if (embed) {
        // The bars were filled once when the canvas was allocated. A 16:9 native frame fills it
        // exactly after the shader's retargeted UVs, so only row copies are needed here.
        for (s32 y = 0; y < 1080; ++y) {
            std::memcpy(out->data[0] + y * out->linesize[0],
                        frame->data[0] + y * frame->linesize[0], 1920);
        }
        for (s32 y = 0; y < 540; ++y) {
            std::memcpy(out->data[1] + y * out->linesize[1],
                        frame->data[1] + y * frame->linesize[1], 1920); /* 960 U + 960 V */
        }
    } else {
        // Fit inside the canvas keeping the movie's shape (even sizes: 4:2:0).
        const double scale = std::min(static_cast<double>(target_w) / frame->width,
                                      static_cast<double>(target_h) / frame->height);
        s32 fit_w = std::min(target_w, static_cast<s32>(frame->width * scale + 0.5) & ~1);
        s32 fit_h = std::min(target_h, static_cast<s32>(frame->height * scale + 0.5) & ~1);
        const s32 x0 = ((target_w - fit_w) / 2) & ~1, y0 = ((target_h - fit_h) / 2) & ~1;
        m_fit_context = sws_getCachedContext(m_fit_context, frame->width, frame->height,
                                             AV_PIX_FMT_NV12, fit_w, fit_h, AV_PIX_FMT_NV12,
                                             SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);
        if (!m_fit_context) {
            av_frame_free(&out);
            return frame;
        }
        u8* dst[4] = {out->data[0] + y0 * out->linesize[0] + x0,
                      out->data[1] + (y0 / 2) * out->linesize[1] + x0, nullptr, nullptr};
        const int dst_stride[4] = {out->linesize[0], out->linesize[1], 0, 0};
        sws_scale(m_fit_context, frame->data, frame->linesize, 0, frame->height, dst, dst_stride);
    }
    av_frame_free(&frame);
    return out;
}

} // namespace Libraries::Videodec2
