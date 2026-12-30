/******************************************************************************
    Copyright (C) 2023 by Lain Bailey <lain@obsproject.com>

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <http://www.gnu.org/licenses/>.
******************************************************************************/

#include "ffmpeg-decode.h"
#include "obs-ffmpeg-compat.h"
#include <obs-avc.h>
#ifdef ENABLE_HEVC
#include <obs-hevc.h>
#endif
#ifdef _WIN32
#define COBJMACROS
#include <d3d11.h>
#include <dxgi.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
#ifdef __AVX2__
#include <immintrin.h>
#endif
static const GUID dshow_IID_IDXGIDevice1 = {
	0x77db970f, 0x6276, 0x48ba, {0xba, 0x28, 0x07, 0x01, 0x43, 0xb4, 0x39, 0x2c}};
#endif

enum AVHWDeviceType hw_priority[] = {
	AV_HWDEVICE_TYPE_D3D11VA,
	AV_HWDEVICE_TYPE_DXVA2,
	AV_HWDEVICE_TYPE_QSV,
	AV_HWDEVICE_TYPE_NONE,
};

static bool has_hw_type(const AVCodec *c, enum AVHWDeviceType type)
{
	for (int i = 0;; i++) {
		const AVCodecHWConfig *config = avcodec_get_hw_config(c, i);
		if (!config) {
			break;
		}

		if (config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX && config->device_type == type)
			return true;
	}

	return false;
}

static void init_hw_decoder(struct ffmpeg_decode *d)
{
	enum AVHWDeviceType *priority = hw_priority;
	AVBufferRef *hw_ctx = NULL;
	enum AVHWDeviceType chosen_type = AV_HWDEVICE_TYPE_NONE;

	while (*priority != AV_HWDEVICE_TYPE_NONE) {
		if (has_hw_type(d->codec, *priority)) {
			int ret = -1;
#ifdef _WIN32
			if (*priority == AV_HWDEVICE_TYPE_D3D11VA) {
				struct obs_video_info ovi;
				if (obs_get_video_info(&ovi)) {
					char dev_str[16];
					snprintf(dev_str, sizeof(dev_str), "%u", ovi.adapter);
					ret = av_hwdevice_ctx_create(&hw_ctx, *priority, dev_str, NULL, 0);
				}
			}
#endif
			if (ret != 0 || !hw_ctx)
				ret = av_hwdevice_ctx_create(&hw_ctx, *priority, NULL, NULL, 0);
			if (ret == 0 && hw_ctx) {
				chosen_type = *priority;
				break;
			}
		}

		priority++;
	}

	if (hw_ctx) {
#ifdef _WIN32
		if (chosen_type == AV_HWDEVICE_TYPE_D3D11VA && hw_ctx->data) {
			AVHWDeviceContext *hwdev = (AVHWDeviceContext *)hw_ctx->data;
			AVD3D11VADeviceContext *d3d11_ctx = (AVD3D11VADeviceContext *)hwdev->hwctx;
			if (d3d11_ctx && d3d11_ctx->device) {
				IDXGIDevice1 *dxgi_dev1 = NULL;
				if (SUCCEEDED(ID3D11Device_QueryInterface(d3d11_ctx->device, &dshow_IID_IDXGIDevice1,
									  (void **)&dxgi_dev1)) &&
				    dxgi_dev1) {
					IDXGIDevice1_SetMaximumFrameLatency(dxgi_dev1, 1);
					IDXGIDevice1_Release(dxgi_dev1);
				}
			}
		}
#else
		UNUSED_PARAMETER(chosen_type);
#endif
		d->hw_device_ctx = hw_ctx;
		d->decoder->hw_device_ctx = av_buffer_ref(hw_ctx);
		d->decoder->extra_hw_frames = 2;
		d->hw = true;
	}
}

int ffmpeg_decode_init(struct ffmpeg_decode *decode, enum AVCodecID id, bool use_hw)
{
	int ret;

	memset(decode, 0, sizeof(*decode));
	decode->use_hw_requested = use_hw;

	decode->codec = avcodec_find_decoder(id);
	if (!decode->codec)
		return -1;

	decode->decoder = avcodec_alloc_context3(decode->codec);
	if (!decode->decoder)
		return -1;

	if (use_hw)
		init_hw_decoder(decode);

	decode->decoder->thread_count = decode->hw ? 1 : 4;

	ret = avcodec_open2(decode->decoder, decode->codec, NULL);
	if (ret < 0) {
		ffmpeg_decode_free(decode);
		return ret;
	}

	decode->packet = av_packet_alloc();
	if (!decode->packet) {
		ffmpeg_decode_free(decode);
		return -1;
	}

	return 0;
}

void ffmpeg_decode_free(struct ffmpeg_decode *decode)
{
	if (decode->packet)
		av_packet_free(&decode->packet);

	if (decode->hw_frame)
		av_frame_free(&decode->hw_frame);

	if (decode->decoder)
		avcodec_free_context(&decode->decoder);

	if (decode->frame)
		av_frame_free(&decode->frame);

	if (decode->hw_device_ctx)
		av_buffer_unref(&decode->hw_device_ctx);

#ifdef _WIN32
	if (decode->d3d11_stage) {
		ID3D11Texture2D_Release((ID3D11Texture2D *)decode->d3d11_stage);
		decode->d3d11_stage = NULL;
	}
#endif

	if (decode->packet_buffer)
		bfree(decode->packet_buffer);

	memset(decode, 0, sizeof(*decode));
}

static inline enum video_format convert_pixel_format(int f)
{
	switch (f) {
	case AV_PIX_FMT_NONE:
		return VIDEO_FORMAT_NONE;
	case AV_PIX_FMT_GRAY8:
		return VIDEO_FORMAT_Y800;
	case AV_PIX_FMT_YUV420P:
	case AV_PIX_FMT_YUVJ420P:
		return VIDEO_FORMAT_I420;
	case AV_PIX_FMT_NV12:
		return VIDEO_FORMAT_NV12;
	case AV_PIX_FMT_YUYV422:
		return VIDEO_FORMAT_YUY2;
	case AV_PIX_FMT_YVYU422:
		return VIDEO_FORMAT_YVYU;
	case AV_PIX_FMT_UYVY422:
		return VIDEO_FORMAT_UYVY;
	case AV_PIX_FMT_YUV422P:
	case AV_PIX_FMT_YUVJ422P:
		return VIDEO_FORMAT_I422;
	case AV_PIX_FMT_RGBA:
		return VIDEO_FORMAT_RGBA;
	case AV_PIX_FMT_BGRA:
		return VIDEO_FORMAT_BGRA;
	case AV_PIX_FMT_YUV420P10LE:
		return VIDEO_FORMAT_I010;
	case AV_PIX_FMT_BGR0:
		return VIDEO_FORMAT_BGRX;
	case AV_PIX_FMT_P010LE:
		return VIDEO_FORMAT_P010;
	default:;
	}

	return VIDEO_FORMAT_NONE;
}

static inline enum audio_format convert_sample_format(int f)
{
	switch (f) {
	case AV_SAMPLE_FMT_U8:
		return AUDIO_FORMAT_U8BIT;
	case AV_SAMPLE_FMT_S16:
		return AUDIO_FORMAT_16BIT;
	case AV_SAMPLE_FMT_S32:
		return AUDIO_FORMAT_32BIT;
	case AV_SAMPLE_FMT_FLT:
		return AUDIO_FORMAT_FLOAT;
	case AV_SAMPLE_FMT_U8P:
		return AUDIO_FORMAT_U8BIT_PLANAR;
	case AV_SAMPLE_FMT_S16P:
		return AUDIO_FORMAT_16BIT_PLANAR;
	case AV_SAMPLE_FMT_S32P:
		return AUDIO_FORMAT_32BIT_PLANAR;
	case AV_SAMPLE_FMT_FLTP:
		return AUDIO_FORMAT_FLOAT_PLANAR;
	default:;
	}

	return AUDIO_FORMAT_UNKNOWN;
}

static inline enum speaker_layout convert_speaker_layout(uint8_t channels)
{
	switch (channels) {
	case 0:
		return SPEAKERS_UNKNOWN;
	case 1:
		return SPEAKERS_MONO;
	case 2:
		return SPEAKERS_STEREO;
	case 3:
		return SPEAKERS_2POINT1;
	case 4:
		return SPEAKERS_4POINT0;
	case 5:
		return SPEAKERS_4POINT1;
	case 6:
		return SPEAKERS_5POINT1;
	case 8:
		return SPEAKERS_7POINT1;
	default:
		return SPEAKERS_UNKNOWN;
	}
}

static inline void copy_data(struct ffmpeg_decode *decode, uint8_t *data, size_t size)
{
	size_t new_size = size + INPUT_BUFFER_PADDING_SIZE;

	if (decode->packet_size < new_size) {
		decode->packet_buffer = brealloc(decode->packet_buffer, new_size);
		decode->packet_size = new_size;
	}

	memset(decode->packet_buffer + size, 0, INPUT_BUFFER_PADDING_SIZE);
	memcpy(decode->packet_buffer, data, size);
}

bool ffmpeg_decode_audio(struct ffmpeg_decode *decode, uint8_t *data, size_t size, struct obs_source_audio *audio,
			 bool *got_output)
{
	int got_frame = false;
	int ret = 0;

	*got_output = false;

	copy_data(decode, data, size);

	if (!decode->frame) {
		decode->frame = av_frame_alloc();
		if (!decode->frame)
			return false;
	}

	if (data && size) {
		av_packet_unref(decode->packet);
		decode->packet->data = decode->packet_buffer;
		decode->packet->size = (int)size;

		ret = avcodec_send_packet(decode->decoder, decode->packet);

		av_packet_unref(decode->packet);
	}
	if (ret == 0)
		ret = avcodec_receive_frame(decode->decoder, decode->frame);

	got_frame = (ret == 0);

	if (ret == AVERROR_EOF || ret == AVERROR(EAGAIN))
		ret = 0;

	if (ret < 0)
		return false;
	else if (!got_frame)
		return true;

	for (size_t i = 0; i < MAX_AV_PLANES; i++)
		audio->data[i] = decode->frame->data[i];

	audio->samples_per_sec = decode->frame->sample_rate;
	audio->format = convert_sample_format(decode->frame->format);
	audio->speakers = convert_speaker_layout((uint8_t)decode->decoder->ch_layout.nb_channels);

	audio->frames = decode->frame->nb_samples;

	if (audio->format == AUDIO_FORMAT_UNKNOWN)
		return false;

	*got_output = true;
	return true;
}

static enum video_colorspace convert_color_space(enum AVColorSpace s, enum AVColorTransferCharacteristic trc,
						 enum AVColorPrimaries color_primaries)
{
	switch (s) {
	case AVCOL_SPC_BT709:
		return (trc == AVCOL_TRC_IEC61966_2_1) ? VIDEO_CS_SRGB : VIDEO_CS_709;
	case AVCOL_SPC_FCC:
	case AVCOL_SPC_BT470BG:
	case AVCOL_SPC_SMPTE170M:
	case AVCOL_SPC_SMPTE240M:
		return VIDEO_CS_601;
	case AVCOL_SPC_BT2020_NCL:
		return (trc == AVCOL_TRC_ARIB_STD_B67) ? VIDEO_CS_2100_HLG : VIDEO_CS_2100_PQ;
	default:
		return (color_primaries == AVCOL_PRI_BT2020)
			       ? ((trc == AVCOL_TRC_ARIB_STD_B67) ? VIDEO_CS_2100_HLG : VIDEO_CS_2100_PQ)
			       : VIDEO_CS_DEFAULT;
	}
}

#ifdef _WIN32
static inline void dshow_copy_wc_row(uint8_t *dst, const uint8_t *src, size_t bytes)
{
#ifdef __AVX2__
	size_t i = 0;
	uintptr_t src_addr = (uintptr_t)src;
	size_t misalign = (32u - (src_addr & 31u)) & 31u;
	if (misalign > bytes)
		misalign = bytes;
	if (misalign) {
		memcpy(dst, src, misalign);
		i = misalign;
	}
	for (; (i + 64) <= bytes; i += 64) {
		__m256i v0 = _mm256_stream_load_si256((const __m256i *)(src + i));
		__m256i v1 = _mm256_stream_load_si256((const __m256i *)(src + i + 32));
		_mm256_storeu_si256((__m256i *)(dst + i), v0);
		_mm256_storeu_si256((__m256i *)(dst + i + 32), v1);
	}
	for (; (i + 32) <= bytes; i += 32) {
		__m256i v0 = _mm256_stream_load_si256((const __m256i *)(src + i));
		_mm256_storeu_si256((__m256i *)(dst + i), v0);
	}
	if (i < bytes) {
		memcpy(dst + i, src + i, bytes - i);
	}
#else
	memcpy(dst, src, bytes);
#endif
}

static bool dshow_transfer_d3d11va_fast(struct ffmpeg_decode *d)
{
	if (d->hw_frame->format != AV_PIX_FMT_D3D11 || !d->hw_frame->hw_frames_ctx || !d->hw_frame->data[0])
		return false;

	AVHWFramesContext *frames_ctx = (AVHWFramesContext *)d->hw_frame->hw_frames_ctx->data;
	if (!frames_ctx || !frames_ctx->device_ctx || !frames_ctx->device_ctx->hwctx)
		return false;

	enum AVPixelFormat sw_fmt = frames_ctx->sw_format;
	if (sw_fmt != AV_PIX_FMT_NV12 && sw_fmt != AV_PIX_FMT_P010)
		return false;

	AVD3D11VADeviceContext *d3d11_ctx = (AVD3D11VADeviceContext *)frames_ctx->device_ctx->hwctx;
	if (!d3d11_ctx->device || !d3d11_ctx->device_context)
		return false;

	ID3D11Texture2D *src_tex = (ID3D11Texture2D *)d->hw_frame->data[0];
	UINT subresource = (UINT)(intptr_t)d->hw_frame->data[1];

	D3D11_TEXTURE2D_DESC src_desc;
	ID3D11Texture2D_GetDesc(src_tex, &src_desc);

	const uint32_t w = (uint32_t)d->hw_frame->width;
	const uint32_t h = (uint32_t)d->hw_frame->height;
	if (!w || !h || w > src_desc.Width || h > src_desc.Height)
		return false;

	if (!d->d3d11_stage || d->d3d11_stage_w != src_desc.Width || d->d3d11_stage_h != src_desc.Height ||
	    d->d3d11_stage_fmt != (int)src_desc.Format) {
		if (d->d3d11_stage) {
			ID3D11Texture2D_Release((ID3D11Texture2D *)d->d3d11_stage);
			d->d3d11_stage = NULL;
		}
		D3D11_TEXTURE2D_DESC stage_desc = {0};
		stage_desc.Width = src_desc.Width;
		stage_desc.Height = src_desc.Height;
		stage_desc.MipLevels = 1;
		stage_desc.ArraySize = 1;
		stage_desc.Format = src_desc.Format;
		stage_desc.SampleDesc.Count = 1;
		stage_desc.Usage = D3D11_USAGE_STAGING;
		stage_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

		ID3D11Texture2D *new_stage = NULL;
		if (FAILED(ID3D11Device_CreateTexture2D(d3d11_ctx->device, &stage_desc, NULL, &new_stage)))
			return false;
		d->d3d11_stage = new_stage;
		d->d3d11_stage_w = src_desc.Width;
		d->d3d11_stage_h = src_desc.Height;
		d->d3d11_stage_fmt = (int)src_desc.Format;
	}

	if (d->frame->format != sw_fmt || d->frame->width != (int)w || d->frame->height != (int)h || !d->frame->buf[0] ||
	    !av_frame_is_writable(d->frame)) {
		av_frame_unref(d->frame);
		d->frame->format = sw_fmt;
		d->frame->width = (int)w;
		d->frame->height = (int)h;
		if (av_frame_get_buffer(d->frame, 32) < 0)
			return false;
	}

	ID3D11Texture2D *stage_tex = (ID3D11Texture2D *)d->d3d11_stage;
	D3D11_MAPPED_SUBRESOURCE mapped = {0};

	if (d3d11_ctx->lock)
		d3d11_ctx->lock(d3d11_ctx->lock_ctx);

	D3D11_BOX box = {0, 0, 0, w, h, 1};
	ID3D11DeviceContext_CopySubresourceRegion(d3d11_ctx->device_context, (ID3D11Resource *)stage_tex, 0, 0, 0, 0,
						  (ID3D11Resource *)src_tex, subresource, &box);

	HRESULT hr = ID3D11DeviceContext_Map(d3d11_ctx->device_context, (ID3D11Resource *)stage_tex, 0, D3D11_MAP_READ,
					     0, &mapped);
	if (SUCCEEDED(hr)) {
		const size_t bpp = (sw_fmt == AV_PIX_FMT_P010) ? 2 : 1;
		const size_t row_bytes = (size_t)w * bpp;
		const uint8_t *src_y = (const uint8_t *)mapped.pData;
		uint8_t *dst_y = d->frame->data[0];
		if ((size_t)mapped.RowPitch == row_bytes && (size_t)d->frame->linesize[0] == row_bytes) {
			dshow_copy_wc_row(dst_y, src_y, (size_t)h * row_bytes);
		} else {
			for (uint32_t y = 0; y < h; y++) {
				dshow_copy_wc_row(dst_y + (size_t)y * d->frame->linesize[0],
						  src_y + (size_t)y * mapped.RowPitch, row_bytes);
			}
		}
		const uint8_t *src_uv = src_y + (size_t)src_desc.Height * mapped.RowPitch;
		uint8_t *dst_uv = d->frame->data[1];
		const uint32_t uv_h = h / 2;
		if ((size_t)mapped.RowPitch == row_bytes && (size_t)d->frame->linesize[1] == row_bytes) {
			dshow_copy_wc_row(dst_uv, src_uv, (size_t)uv_h * row_bytes);
		} else {
			for (uint32_t y = 0; y < uv_h; y++) {
				dshow_copy_wc_row(dst_uv + (size_t)y * d->frame->linesize[1],
						  src_uv + (size_t)y * mapped.RowPitch, row_bytes);
			}
		}
		ID3D11DeviceContext_Unmap(d3d11_ctx->device_context, (ID3D11Resource *)stage_tex, 0);
	}

	if (d3d11_ctx->unlock)
		d3d11_ctx->unlock(d3d11_ctx->lock_ctx);

	if (FAILED(hr))
		return false;

	while (d->frame->nb_side_data > 0) {
		av_frame_remove_side_data(d->frame, d->frame->side_data[0]->type);
	}
	if (av_frame_copy_props(d->frame, d->hw_frame) < 0)
		return false;

	av_frame_unref(d->hw_frame);
	return true;
}
#endif

bool ffmpeg_decode_video(struct ffmpeg_decode *decode, uint8_t *data, size_t size, long long *ts,
			 enum video_colorspace cs, enum video_range_type range, struct obs_source_frame2 *frame,
			 bool *got_output)
{
	int got_frame = false;
	AVFrame *out_frame;
	int ret;

	*got_output = false;

	copy_data(decode, data, size);

	if (!decode->frame) {
		decode->frame = av_frame_alloc();
		if (!decode->frame)
			return false;

		if (decode->hw && !decode->hw_frame) {
			decode->hw_frame = av_frame_alloc();
			if (!decode->hw_frame)
				return false;
		}
	}

	out_frame = decode->hw ? decode->hw_frame : decode->frame;

	av_packet_unref(decode->packet);
	decode->packet->data = decode->packet_buffer;
	decode->packet->size = (int)size;
	decode->packet->pts = *ts;

	switch (decode->codec->id) {
	case AV_CODEC_ID_H264:
		if (obs_avc_keyframe(data, size))
			decode->packet->flags |= AV_PKT_FLAG_KEY;
#ifdef ENABLE_HEVC
		break;
	case AV_CODEC_ID_HEVC:
		if (obs_hevc_keyframe(data, size))
			decode->packet->flags |= AV_PKT_FLAG_KEY;
#endif
	}

	ret = avcodec_send_packet(decode->decoder, decode->packet);
	if (ret == 0) {
		ret = avcodec_receive_frame(decode->decoder, out_frame);
	}

	av_packet_unref(decode->packet);

	got_frame = (ret == 0);

	if (ret == AVERROR_EOF || ret == AVERROR(EAGAIN))
		ret = 0;

	if (ret < 0)
		return false;
	else if (!got_frame)
		return true;

	/* Hidden source inter-frame decode path: keep decoder reference state intact
	 * without burning GPU->CPU staging readback or memcpy bandwidth. */
	if (!frame) {
		if (decode->hw)
			av_frame_unref(decode->hw_frame);
		return true;
	}

	if (got_frame && decode->hw) {
#ifdef _WIN32
		if (!dshow_transfer_d3d11va_fast(decode))
#endif
		{
			ret = av_hwframe_transfer_data(decode->frame, out_frame, 0);
			av_frame_unref(decode->hw_frame);
			if (ret < 0) {
				return false;
			}
		}
	}

	for (size_t i = 0; i < MAX_AV_PLANES; i++) {
		frame->data[i] = decode->frame->data[i];
		frame->linesize[i] = decode->frame->linesize[i];
	}

	const enum video_format format = convert_pixel_format(decode->frame->format);
	frame->format = format;

	if (range == VIDEO_RANGE_DEFAULT) {
		range = (decode->frame->color_range == AVCOL_RANGE_JPEG) ? VIDEO_RANGE_FULL : VIDEO_RANGE_PARTIAL;
	}

	if (cs == VIDEO_CS_DEFAULT) {
		cs = convert_color_space(decode->frame->colorspace, decode->frame->color_trc,
					 decode->frame->color_primaries);
	}

	const bool success = video_format_get_parameters_for_format(cs, range, format, frame->color_matrix,
								    frame->color_range_min, frame->color_range_max);
	if (!success) {
		blog(LOG_ERROR,
		     "Failed to get video format "
		     "parameters for video format %u",
		     cs);
		return false;
	}

	frame->range = range;

	*ts = decode->frame->pts;

	frame->width = decode->frame->width;
	frame->height = decode->frame->height;
	frame->flip = false;

	switch (decode->frame->color_trc) {
	case AVCOL_TRC_BT709:
	case AVCOL_TRC_GAMMA22:
	case AVCOL_TRC_GAMMA28:
	case AVCOL_TRC_SMPTE170M:
	case AVCOL_TRC_SMPTE240M:
	case AVCOL_TRC_IEC61966_2_1:
		frame->trc = VIDEO_TRC_SRGB;
		break;
	case AVCOL_TRC_SMPTE2084:
		frame->trc = VIDEO_TRC_PQ;
		break;
	case AVCOL_TRC_ARIB_STD_B67:
		frame->trc = VIDEO_TRC_HLG;
		break;
	default:
		frame->trc = VIDEO_TRC_DEFAULT;
	}

	if (frame->format == VIDEO_FORMAT_NONE)
		return false;

	*got_output = true;
	return true;
}
