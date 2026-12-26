/*
 * Copyright (c) 2023 Lain Bailey <lain@obsproject.com>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#include "decode.h"

#include "media-playback.h"
#include "media.h"
#include <libavutil/hwcontext.h>
#include <libavutil/mastering_display_metadata.h>
#ifdef _WIN32
#define COBJMACROS
#include <d3d11.h>
#include <dxgi.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <obs.h>
#ifdef __AVX2__
#include <immintrin.h>
#endif
#endif

enum AVHWDeviceType hw_priority[] = {
#ifdef _WIN32
	AV_HWDEVICE_TYPE_D3D11VA, AV_HWDEVICE_TYPE_DXVA2, AV_HWDEVICE_TYPE_QSV,
	AV_HWDEVICE_TYPE_CUDA,    AV_HWDEVICE_TYPE_NONE,
#else
	AV_HWDEVICE_TYPE_CUDA,  AV_HWDEVICE_TYPE_D3D11VA, AV_HWDEVICE_TYPE_DXVA2,        AV_HWDEVICE_TYPE_VAAPI,
	AV_HWDEVICE_TYPE_VDPAU, AV_HWDEVICE_TYPE_QSV,     AV_HWDEVICE_TYPE_VIDEOTOOLBOX, AV_HWDEVICE_TYPE_NONE,
#endif
};

#define MAX_SHARED_HW_CTXS 8

struct shared_hw_ctx_entry {
	enum AVHWDeviceType type;
	AVBufferRef *ctx;
	int refs;
};

static pthread_mutex_t shared_hw_ctx_mutex = PTHREAD_MUTEX_INITIALIZER;
static struct shared_hw_ctx_entry shared_hw_ctxs[MAX_SHARED_HW_CTXS];

static AVBufferRef *acquire_shared_hw_ctx(enum AVHWDeviceType type)
{
	AVBufferRef *ref = NULL;
	struct shared_hw_ctx_entry *free_slot = NULL;

	pthread_mutex_lock(&shared_hw_ctx_mutex);

	for (size_t i = 0; i < MAX_SHARED_HW_CTXS; i++) {
		if (shared_hw_ctxs[i].ctx) {
			if (shared_hw_ctxs[i].type == type) {
				ref = av_buffer_ref(shared_hw_ctxs[i].ctx);
				if (ref)
					shared_hw_ctxs[i].refs++;
				pthread_mutex_unlock(&shared_hw_ctx_mutex);
				return ref;
			}
		} else if (!free_slot) {
			free_slot = &shared_hw_ctxs[i];
		}
	}

	AVBufferRef *new_ctx = NULL;
	int ret = -1;
#ifdef _WIN32
	if (type == AV_HWDEVICE_TYPE_D3D11VA) {
		/* Match OBS's exact GPU adapter so NVDEC/VCN/QSV never crosses PCIe */
		struct obs_video_info ovi;
		if (obs_get_video_info(&ovi)) {
			char dev_str[16];
			snprintf(dev_str, sizeof(dev_str), "%u", ovi.adapter);
			ret = av_hwdevice_ctx_create(&new_ctx, type, dev_str, NULL, 0);
		}
	}
#endif
	if (ret != 0 || !new_ctx) {
		ret = av_hwdevice_ctx_create(&new_ctx, type, NULL, NULL, 0);
	}
	if (ret != 0 || !new_ctx) {
		pthread_mutex_unlock(&shared_hw_ctx_mutex);
		return NULL;
	}

#ifdef _WIN32
	if (type == AV_HWDEVICE_TYPE_D3D11VA && new_ctx && new_ctx->data) {
		AVHWDeviceContext *hwdev = (AVHWDeviceContext *)new_ctx->data;
		AVD3D11VADeviceContext *d3d11_ctx = (AVD3D11VADeviceContext *)hwdev->hwctx;
		if (d3d11_ctx && d3d11_ctx->device) {
			IDXGIDevice1 *dxgi_dev1 = NULL;
			if (SUCCEEDED(ID3D11Device_QueryInterface(d3d11_ctx->device, &IID_IDXGIDevice1,
								  (void **)&dxgi_dev1)) &&
			    dxgi_dev1) {
				IDXGIDevice1_SetMaximumFrameLatency(dxgi_dev1, 1);
				IDXGIDevice1_Release(dxgi_dev1);
			}
		}
	}
#endif

	if (free_slot) {
		ref = av_buffer_ref(new_ctx);
		if (!ref) {
			av_buffer_unref(&new_ctx);
			pthread_mutex_unlock(&shared_hw_ctx_mutex);
			return NULL;
		}
		free_slot->type = type;
		free_slot->ctx = new_ctx;
		free_slot->refs = 1;
	} else {
		ref = new_ctx;
	}

	pthread_mutex_unlock(&shared_hw_ctx_mutex);
	return ref;
}

static void release_shared_hw_ctx(AVBufferRef **hw_ctx)
{
	if (!hw_ctx || !*hw_ctx)
		return;

	uint8_t *data = (*hw_ctx)->data;
	enum AVHWDeviceType type = ((AVHWDeviceContext *)data)->type;
	AVBufferRef *master_to_free = NULL;

	pthread_mutex_lock(&shared_hw_ctx_mutex);
	for (size_t i = 0; i < MAX_SHARED_HW_CTXS; i++) {
		if (shared_hw_ctxs[i].ctx && shared_hw_ctxs[i].type == type && shared_hw_ctxs[i].ctx->data == data) {
			if (--shared_hw_ctxs[i].refs <= 0) {
				master_to_free = shared_hw_ctxs[i].ctx;
				shared_hw_ctxs[i].ctx = NULL;
				shared_hw_ctxs[i].type = AV_HWDEVICE_TYPE_NONE;
				shared_hw_ctxs[i].refs = 0;
			}
			break;
		}
	}
	pthread_mutex_unlock(&shared_hw_ctx_mutex);

	av_buffer_unref(hw_ctx);
	if (master_to_free)
		av_buffer_unref(&master_to_free);
}

static bool has_hw_type(const AVCodec **c, enum AVHWDeviceType type, enum AVPixelFormat *hw_format)
{
	const AVCodec *codec = NULL;
	void *iterator = NULL;
	while ((codec = av_codec_iterate(&iterator))) {
		if (codec->id != (*c)->id || codec->type != AVMEDIA_TYPE_VIDEO || !av_codec_is_decoder(codec))
			continue;

		for (int i = 0;; i++) {
			const AVCodecHWConfig *config = avcodec_get_hw_config(codec, i);
			if (!config) {
				break;
			}

			if (config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX && config->device_type == type) {
				*hw_format = config->pix_fmt;
				*c = codec;
				return true;
			}
		}
	}

	return false;
}

static void init_hw_decoder(struct mp_decode *d, AVBufferRef **hw_ctx)
{
	enum AVHWDeviceType *priority = hw_priority;

	while (*priority != AV_HWDEVICE_TYPE_NONE) {
		if (has_hw_type(&d->codec, *priority, &d->hw_format)) {
			*hw_ctx = acquire_shared_hw_ctx(*priority);
			if (*hw_ctx)
				break;
		}

		priority++;
	}
}

static int mp_open_codec(struct mp_decode *d, bool hw)
{
	AVBufferRef *hw_ctx = NULL;
	if (hw)
		init_hw_decoder(d, &hw_ctx);

	AVCodecContext *c;
	int ret;

	c = avcodec_alloc_context3(d->codec);
	if (!c) {
		release_shared_hw_ctx(&hw_ctx);
		blog(LOG_WARNING, "MP: Failed to allocate context");
		return -1;
	}

	ret = avcodec_parameters_to_context(c, d->stream->codecpar);
	if (ret < 0)
		goto fail;

	d->hw = false;
	if (hw_ctx) {
		c->hw_device_ctx = av_buffer_ref(hw_ctx);
		c->opaque = d;
		d->hw_ctx = hw_ctx;
		d->hw = true;
	}

	if (d->hw) {
		c->thread_count = 1;
		/* Keep D3D11VA / NVDEC surface pool tight to cut idle VRAM */
		c->extra_hw_frames = 2;
	} else if (!d->audio && c->thread_count <= 1 && c->codec_id != AV_CODEC_ID_PNG &&
		   c->codec_id != AV_CODEC_ID_TIFF && c->codec_id != AV_CODEC_ID_JPEG2000 &&
		   c->codec_id != AV_CODEC_ID_MPEG4 && c->codec_id != AV_CODEC_ID_WEBP) {
		c->thread_count = (c->width > 1920) ? 6 : 4;
	}

	ret = avcodec_open2(c, d->codec, NULL);
	if (ret < 0)
		goto fail;

	d->decoder = c;
	return ret;

fail:
	if (d->hw_ctx == hw_ctx)
		d->hw_ctx = NULL;
	d->hw = false;
	avcodec_free_context(&c);
	avcodec_free_context(&d->decoder);
	release_shared_hw_ctx(&hw_ctx);

	return ret;
}

static uint16_t get_max_luminance(const AVStream *stream)
{
	uint32_t max_luminance = 0;

	for (int i = 0; i < stream->codecpar->nb_coded_side_data; i++) {
		const AVPacketSideData *const sd = &stream->codecpar->coded_side_data[i];
		switch (sd->type) {
		case AV_PKT_DATA_MASTERING_DISPLAY_METADATA: {
			const AVMasteringDisplayMetadata *mastering = (AVMasteringDisplayMetadata *)sd->data;
			if (mastering->has_luminance) {
				max_luminance = (uint32_t)(av_q2d(mastering->max_luminance) + 0.5);
			}

			break;
		}
		case AV_PKT_DATA_CONTENT_LIGHT_LEVEL: {
			const AVContentLightMetadata *const md = (AVContentLightMetadata *)sd->data;
			max_luminance = md->MaxCLL;
			break;
		}
		default:
			break;
		}
	}

	return max_luminance;
}

bool mp_decode_init(mp_media_t *m, enum AVMediaType type, bool hw)
{
	struct mp_decode *d = type == AVMEDIA_TYPE_VIDEO ? &m->v : &m->a;
	enum AVCodecID id;
	AVStream *stream;
	int ret;

	memset(d, 0, sizeof(*d));
	d->m = m;
	d->audio = type == AVMEDIA_TYPE_AUDIO;

	ret = av_find_best_stream(m->fmt, type, -1, -1, NULL, 0);
	if (ret < 0)
		return false;
	stream = d->stream = m->fmt->streams[ret];
	id = stream->codecpar->codec_id;

	if (type == AVMEDIA_TYPE_VIDEO)
		d->max_luminance = get_max_luminance(stream);

	if (id == AV_CODEC_ID_VP8 || id == AV_CODEC_ID_VP9) {
		AVDictionaryEntry *tag = NULL;
		tag = av_dict_get(stream->metadata, "alpha_mode", tag, AV_DICT_IGNORE_SUFFIX);

		if (tag && strcmp(tag->value, "1") == 0) {
			char *codec = (id == AV_CODEC_ID_VP8) ? "libvpx" : "libvpx-vp9";
			d->codec = avcodec_find_decoder_by_name(codec);
		}
	}

	if (!d->codec)
		d->codec = avcodec_find_decoder(id);

	if (!d->codec) {
		blog(LOG_WARNING, "MP: Failed to find %s codec", av_get_media_type_string(type));
		return false;
	}

	ret = mp_open_codec(d, hw);
	if (ret < 0) {
		blog(LOG_WARNING, "MP: Failed to open %s decoder: %s", av_get_media_type_string(type), av_err2str(ret));
		return false;
	}

	d->sw_frame = av_frame_alloc();
	if (!d->sw_frame) {
		blog(LOG_WARNING, "MP: Failed to allocate %s frame", av_get_media_type_string(type));
		return false;
	}

	if (d->hw) {
		d->hw_frame = av_frame_alloc();
		if (!d->hw_frame) {
			blog(LOG_WARNING, "MP: Failed to allocate %s hw frame", av_get_media_type_string(type));
			return false;
		}

		d->in_frame = d->hw_frame;
	} else {
		d->in_frame = d->sw_frame;
	}

	d->orig_pkt = av_packet_alloc();
	d->pkt = av_packet_alloc();

	return true;
}

extern void mp_media_free_packet(mp_media_t *m, AVPacket *pkt);

void mp_decode_clear_packets(struct mp_decode *d)
{
	if (d->packet_pending) {
		av_packet_unref(d->orig_pkt);
		d->packet_pending = false;
	}

	while (d->packets.size) {
		AVPacket *pkt;
		deque_pop_front(&d->packets, &pkt, sizeof(pkt));
		mp_media_free_packet(d->m, pkt);
	}
}

void mp_decode_free(struct mp_decode *d)
{
	mp_decode_clear_packets(d);
	deque_free(&d->packets);

	av_packet_free(&d->pkt);
	av_packet_free(&d->orig_pkt);

	if (d->hw_frame) {
		av_frame_unref(d->hw_frame);
		av_free(d->hw_frame);
	}

	if (d->decoder)
		avcodec_free_context(&d->decoder);

	if (d->sw_frame) {
		av_frame_unref(d->sw_frame);
		av_free(d->sw_frame);
	}

	if (d->hw_ctx) {
		release_shared_hw_ctx(&d->hw_ctx);
	}
#ifdef _WIN32
	if (d->d3d11_stage) {
		ID3D11Texture2D_Release((ID3D11Texture2D *)d->d3d11_stage);
		d->d3d11_stage = NULL;
	}
#endif

	memset(d, 0, sizeof(*d));
}

void mp_decode_push_packet(struct mp_decode *decode, AVPacket *packet)
{
	deque_push_back(&decode->packets, &packet, sizeof(packet));
}

static inline int64_t get_estimated_duration(struct mp_decode *d, int64_t last_pts)
{
	if (d->audio) {
		return av_rescale_q(d->in_frame->nb_samples, (AVRational){1, d->in_frame->sample_rate},
				    (AVRational){1, 1000000000});
	} else {
		if (last_pts)
			return d->frame_pts - last_pts;

		if (d->last_duration)
			return d->last_duration;

		return av_rescale_q(d->decoder->time_base.num, d->decoder->time_base, (AVRational){1, 1000000000});
	}
}

#ifdef _WIN32
static inline void copy_wc_row(uint8_t *dst, const uint8_t *src, size_t bytes)
{
#ifdef __AVX2__
	/* MOVNTDQA (_mm256_stream_load_si256) reads Write-Combined D3D11 staging
	 * memory 3x-6x faster than standard memcpy/cacheable loads. */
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

static bool transfer_d3d11va_fast(struct mp_decode *d)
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

	/* Reuse persistent staging texture (avoids per-frame CreateTexture2D/Release) */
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

	/* Reuse persistent sw_frame buffer to eliminate 180+ MB/s heap alloc/free churn */
	if (d->sw_frame->format != sw_fmt || d->sw_frame->width != (int)w || d->sw_frame->height != (int)h ||
	    !d->sw_frame->buf[0] || !av_frame_is_writable(d->sw_frame)) {
		av_frame_unref(d->sw_frame);
		d->sw_frame->format = sw_fmt;
		d->sw_frame->width = (int)w;
		d->sw_frame->height = (int)h;
		if (av_frame_get_buffer(d->sw_frame, 32) < 0)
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
		uint8_t *dst_y = d->sw_frame->data[0];
		if ((size_t)mapped.RowPitch == row_bytes && (size_t)d->sw_frame->linesize[0] == row_bytes) {
			copy_wc_row(dst_y, src_y, (size_t)h * row_bytes);
		} else {
			for (uint32_t y = 0; y < h; y++) {
				copy_wc_row(dst_y + (size_t)y * d->sw_frame->linesize[0],
					    src_y + (size_t)y * mapped.RowPitch, row_bytes);
			}
		}
		const uint8_t *src_uv = src_y + (size_t)src_desc.Height * mapped.RowPitch;
		uint8_t *dst_uv = d->sw_frame->data[1];
		const uint32_t uv_h = h / 2;
		if ((size_t)mapped.RowPitch == row_bytes && (size_t)d->sw_frame->linesize[1] == row_bytes) {
			copy_wc_row(dst_uv, src_uv, (size_t)uv_h * row_bytes);
		} else {
			for (uint32_t y = 0; y < uv_h; y++) {
				copy_wc_row(dst_uv + (size_t)y * d->sw_frame->linesize[1],
					    src_uv + (size_t)y * mapped.RowPitch, row_bytes);
			}
		}
		ID3D11DeviceContext_Unmap(d3d11_ctx->device_context, (ID3D11Resource *)stage_tex, 0);
	}

	if (d3d11_ctx->unlock)
		d3d11_ctx->unlock(d3d11_ctx->lock_ctx);

	if (FAILED(hr))
		return false;

	/* Clear prior side_data before av_frame_copy_props() on reused sw_frame */
	while (d->sw_frame->nb_side_data > 0) {
		av_frame_remove_side_data(d->sw_frame, d->sw_frame->side_data[0]->type);
	}
	if (av_frame_copy_props(d->sw_frame, d->hw_frame) < 0)
		return false;

	av_frame_unref(d->hw_frame);
	return true;
}
#endif

static int decode_packet(struct mp_decode *d, int *got_frame)
{
	int ret;
	*got_frame = 0;

	ret = avcodec_receive_frame(d->decoder, d->in_frame);
	if (ret != 0 && ret != AVERROR(EAGAIN)) {
		if (ret == AVERROR_EOF)
			ret = 0;
		return ret;
	}

	if (ret != 0) {
		ret = avcodec_send_packet(d->decoder, d->pkt);
		if (ret != 0 && ret != AVERROR(EAGAIN)) {
			if (ret == AVERROR_EOF)
				ret = 0;
			return ret;
		}

		ret = avcodec_receive_frame(d->decoder, d->in_frame);
		if (ret != 0 && ret != AVERROR(EAGAIN)) {
			if (ret == AVERROR_EOF)
				ret = 0;
			return ret;
		}

		*got_frame = (ret == 0);
		ret = d->pkt->size;
	} else {
		ret = 0;
		*got_frame = 1;
	}

	if (*got_frame && d->hw) {
		if (d->hw_frame->format != d->hw_format) {
			d->frame = d->hw_frame;
			return ret;
		}

#ifdef _WIN32
		if (transfer_d3d11va_fast(d)) {
			d->frame = d->sw_frame;
			return ret;
		}
#endif

		av_frame_unref(d->sw_frame);

		int err = av_hwframe_transfer_data(d->sw_frame, d->hw_frame, 0);
		if (err == 0) {
			err = av_frame_copy_props(d->sw_frame, d->hw_frame);
		}
		av_frame_unref(d->hw_frame);
		if (err) {
			ret = 0;
			*got_frame = false;
		}
	}

	d->frame = d->sw_frame;
	return ret;
}

bool mp_decode_next(struct mp_decode *d)
{
	bool eof = d->m->eof;
	int got_frame;
	int ret;

	d->frame_ready = false;

	if (!eof && !d->packets.size)
		return true;

	while (!d->frame_ready) {
		if (!d->packet_pending) {
			if (!d->packets.size) {
				if (eof) {
					d->pkt->data = NULL;
					d->pkt->size = 0;
				} else {
					return true;
				}
			} else {
				mp_media_free_packet(d->m, d->orig_pkt);
				deque_pop_front(&d->packets, &d->orig_pkt, sizeof(d->orig_pkt));
				av_packet_ref(d->pkt, d->orig_pkt);
				d->packet_pending = true;
			}
		}

		ret = decode_packet(d, &got_frame);

		if (!got_frame && ret == 0) {
			d->eof = true;
			return true;
		}
		if (ret < 0) {
#ifdef DETAILED_DEBUG_INFO
			blog(LOG_DEBUG, "MP: decode failed: %s", av_err2str(ret));
#endif

			if (d->packet_pending) {
				av_packet_unref(d->orig_pkt);
				av_packet_unref(d->pkt);
				d->packet_pending = false;
			}
			return true;
		}

		d->frame_ready = !!got_frame;

		if (d->packet_pending) {
			if (d->pkt->size) {
				d->pkt->data += ret;
				d->pkt->size -= ret;
			}

			if (d->pkt->size <= 0) {
				av_packet_unref(d->orig_pkt);
				av_packet_unref(d->pkt);
				d->packet_pending = false;
			}
		}
	}

	if (d->frame_ready) {
		int64_t last_pts = d->frame_pts;

		if (d->frame->best_effort_timestamp == AV_NOPTS_VALUE)
			d->frame_pts = d->next_pts;
		else
			d->frame_pts = av_rescale_q(d->frame->best_effort_timestamp, d->stream->time_base,
						    (AVRational){1, 1000000000});

		int64_t duration = d->frame->duration;
		if (!duration)
			duration = get_estimated_duration(d, last_pts);
		else
			duration = av_rescale_q(duration, d->stream->time_base, (AVRational){1, 1000000000});

		if (d->m->speed != 100) {
			d->frame_pts = av_rescale_q(d->frame_pts, (AVRational){1, d->m->speed}, (AVRational){1, 100});
			duration = av_rescale_q(duration, (AVRational){1, d->m->speed}, (AVRational){1, 100});
		}

		d->last_duration = duration;
		d->next_pts = d->frame_pts + duration;
	}

	return true;
}

void mp_decode_flush(struct mp_decode *d)
{
	avcodec_flush_buffers(d->decoder);
	mp_decode_clear_packets(d);
	if (d->hw_frame)
		av_frame_unref(d->hw_frame);
	if (d->sw_frame)
		av_frame_unref(d->sw_frame);
	d->eof = false;
	d->frame_pts = 0;
	d->frame_ready = false;
	d->next_pts = 0;
}
