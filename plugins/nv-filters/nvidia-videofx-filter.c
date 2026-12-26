#include <obs-module.h>
#include <util/threading.h>
#include <util/platform.h>
#include <pthread.h>
#include <dxgi.h>
#include <d3d11.h>
#include <d3d11_1.h>
#include "nvvfx-load.h"
/* -------------------------------------------------------- */

#define do_log(level, format, ...) \
	blog(level, "[NVIDIA Video Effect: '%s'] " format, obs_source_get_name(filter->context), ##__VA_ARGS__)

#define warn(format, ...) do_log(LOG_WARNING, format, ##__VA_ARGS__)
#define info(format, ...) do_log(LOG_INFO, format, ##__VA_ARGS__)
#define error(format, ...) do_log(LOG_ERROR, format, ##__VA_ARGS__)

#ifdef _DEBUG
#define debug(format, ...) do_log(LOG_DEBUG, format, ##__VA_ARGS__)
#else
#define debug(format, ...)
#endif

/* -------------------------------------------------------- */
#define S_MODE "mode"
#define S_MODE_QUALITY 0
#define S_MODE_PERF 1
#define S_MODE_QUALITY_CHAIR 2
#define S_MODE_PERF_CHAIR 3
#define S_THRESHOLDFX "threshold"
#define S_THRESHOLDFX_DEFAULT 1.0
#define S_PROCESSING "processing_interval"

/* Performance & VRAM lifecycle settings */
#define S_AI_MAX_HEIGHT "ai_max_height"
#define S_AI_MAX_HEIGHT_DEFAULT 0
#define S_MAX_AI_FPS "max_ai_fps"
#define S_MAX_AI_FPS_DEFAULT 0
#define S_IDLE_UNLOAD_SEC "idle_unload_sec"
#define S_IDLE_UNLOAD_DEFAULT 15
#define S_ASYNC_DOUBLE_BUFFER "async_double_buffer"

#define MT_ obs_module_text
#define TEXT_MODE MT_("Nvvfx.Method.Greenscreen.Mode")
#define TEXT_MODE_QUALITY MT_("Nvvfx.Method.Greenscreen.Quality")
#define TEXT_MODE_PERF MT_("Nvvfx.Method.Greenscreen.Performance")
#define TEXT_MODE_QUALITY_CHAIR MT_("Nvvfx.Method.Greenscreen.Quality.Chair")
#define TEXT_MODE_PERF_CHAIR MT_("Nvvfx.Method.Greenscreen.Performance.Chair")
#define TEXT_MODE_THRESHOLD MT_("Nvvfx.Method.Greenscreen.Threshold")
#define TEXT_DEPRECATION MT_("Nvvfx.OutdatedSDK")
#define TEXT_PROCESSING MT_("Nvvfx.Method.Greenscreen.Processing")
#define TEXT_PROCESSING_HINT MT_("Nvvfx.Method.Greenscreen.Processing.Hint")

#define TEXT_AI_RES MT_("Nvvfx.AiResolution")
#define TEXT_AI_RES_HINT MT_("Nvvfx.AiResolution.Hint")
#define TEXT_AI_RES_NATIVE MT_("Nvvfx.AiResolution.Native")
#define TEXT_AI_RES_720 MT_("Nvvfx.AiResolution.720p")
#define TEXT_AI_RES_540 MT_("Nvvfx.AiResolution.540p")
#define TEXT_AI_RES_360 MT_("Nvvfx.AiResolution.360p")
#define TEXT_AI_RES_288 MT_("Nvvfx.AiResolution.288p")

#define TEXT_MAX_AI_FPS MT_("Nvvfx.MaxAiFps")
#define TEXT_MAX_AI_FPS_HINT MT_("Nvvfx.MaxAiFps.Hint")
#define TEXT_MAX_AI_FPS_NATIVE MT_("Nvvfx.MaxAiFps.Native")
#define TEXT_MAX_AI_FPS_30 MT_("Nvvfx.MaxAiFps.30")
#define TEXT_MAX_AI_FPS_20 MT_("Nvvfx.MaxAiFps.20")
#define TEXT_MAX_AI_FPS_15 MT_("Nvvfx.MaxAiFps.15")

#define TEXT_IDLE_UNLOAD MT_("Nvvfx.IdleUnload")
#define TEXT_IDLE_UNLOAD_HINT MT_("Nvvfx.IdleUnload.Hint")
#define TEXT_IDLE_UNLOAD_NEVER MT_("Nvvfx.IdleUnload.Never")
#define TEXT_IDLE_UNLOAD_15 MT_("Nvvfx.IdleUnload.15s")
#define TEXT_IDLE_UNLOAD_30 MT_("Nvvfx.IdleUnload.30s")
#define TEXT_IDLE_UNLOAD_60 MT_("Nvvfx.IdleUnload.60s")

/* Blur & background blur FX */
#define S_STRENGTH "intensity"
#define S_STRENGTH_DEFAULT 0.5
#define TEXT_MODE_BLUR_STRENGTH MT_("Nvvfx.Method.Blur.Strength")

/* Jitter tolerance for max_ai_fps cap (1.5ms in nanoseconds) */
#define NVVFX_FPS_JITTER_NS 1500000ULL
#define NVVFX_MAX_CUDA_RESETS 3

enum nvvfx_fx_id { S_FX_AIGS, S_FX_BLUR, S_FX_BG_BLUR };

volatile bool nvvfx_loaded = false;
static bool nvvfx_available = false;
static bool nvvfx_load_attempted = false;
static bool nvvfx_load_mutex_initialized = false;
static pthread_mutex_t nvvfx_load_mutex;

/* clang-format off */
struct nvvfx_data {
	obs_source_t *context;
	bool images_allocated;
	bool initial_render;
	volatile bool processing_stop;
	bool processed_frame;
	bool target_valid;
	bool logged_size_error;

	/* Async frame deduplication */
	uint64_t last_frame_ts;     // async video thread only
	volatile long frame_seq;    // incremented atomically in filter_video
	long rendered_frame_seq;    // last frame_seq rendered into filter->render
	long processed_frame_seq;   // last frame_seq consumed by AI
	bool has_valid_render;      // filter->render contains a valid native frame
	bool has_valid_mask;        // alpha_texture/blur_texture has valid AI output

	/* Lazy lifecycle & idle VRAM teardown */
	bool fx_initialized;        // CUDA stream + NvVFX handles + state allocated
	bool fx_loaded;             // NvVFX_Load(handle) succeeded
	bool blur_loaded;           // NvVFX_Load(handle_blur) succeeded
	bool needs_fx_reload;       // mode changed -> reload handle on graphics thread
	bool needs_blur_reload;     // strength changed -> reload handle_blur on graphics thread
	bool needs_image_reinit;    // dims or proc dims changed
	bool reset_temporal_state;  // call NvVFX_ResetState before next AIGS inference
	bool is_showing;
	bool is_active;
	bool rendered_this_tick;    // handles Filters preview dialog on hidden sources
	bool signal_connected;
	float idle_seconds;
	int idle_unload_sec;        // 0 = Never, default 15s
	int cuda_reset_count;

	/* Thread-safe pending settings from update() / enable signal */
	pthread_mutex_t settings_mutex;
	bool settings_mutex_init;
	bool settings_dirty;
	bool pending_reset_state;
	int pending_mode;
	float pending_strength;
	float pending_threshold;
	int pending_processing_interval;
	uint32_t pending_ai_max_height;
	int pending_max_ai_fps;
	int pending_idle_unload_sec;
	bool pending_async_double_buffer;

	/* RTX SDK vars */
	NvVFX_Handle handle;
	CUstream stream;            // CUDA stream
	int mode;                   // 0 = quality, 1 = performance, etc.
	NvCVImage *src_img;         // D3D11 wrapper for render_unorm texture
	NvCVImage *BGR_src_img;     // src img in BGR on GPU (proc_width x proc_height)
	NvCVImage *A_dst_img;       // mask img on GPU (proc_width x proc_height)
	NvCVImage *dst_img[2];      // Ping-pong D3D11 wrappers for alpha_texture[2]
	NvCVImage *transfer_tmp;    // persistent temp buffer for NvCVImage_Transfer (zero per-frame cudaMalloc)
	unsigned int version;
	NvVFX_StateObjectHandle stateObjectHandle;
	bool cuda_graph_enabled;
	bool cuda_graph_disabled_fallback;

	/* alpha mask / blur effect */
	gs_effect_t *effect;
	gs_texrender_t *render;         // native resolution (width x height)
	gs_texrender_t *render_unorm;   // AI input resolution (proc_width x proc_height)
	gs_texture_t *alpha_texture[2]; // Ping-pong AI mask textures (proc_width x proc_height)
	int read_buf_idx;               // Texture slot sampled by D3D11 composite this frame
	int write_buf_idx;              // Texture slot written asynchronously by CUDA
	bool pending_ai_buf;            // True when write_buf_idx holds a newly queued async AI output
	bool async_double_buffer;       // Non-blocking ping-pong mode (0 ms render-thread CUDA stall)
	uint32_t width;                 // native source width
	uint32_t height;                // native source height
	uint32_t proc_width;            // AI processing width
	uint32_t proc_height;           // AI processing height
	uint32_t ai_max_height;         // 0 = Native, 720, 540, 360, 288
	enum gs_color_space space;
	gs_eparam_t *mask_param;
	gs_eparam_t *image_param;
	gs_eparam_t *threshold_param;
	gs_eparam_t *multiplier_param;
	float threshold;

	/* Rate control */
	int processing_interval;    // >= 1 (AIGS and BG_BLUR)
	int processing_counter;
	int max_ai_fps;             // 0 = Match Camera/Canvas, 30, 20, 15
	uint64_t last_ai_run_ns;

	/* blur specific */
	enum nvvfx_fx_id filter_id;
	NvVFX_Handle handle_blur;
	float strength;              // from 0 to 1, default = 0.5
	NvCVImage *blur_BGR_dst_img; // dst img of blur FX (BGR, chunky, u8)
	NvCVImage *RGBA_dst_img;     // lazy fallback tmp img only if direct transfer unsupported
	NvCVImage *blur_dst_img[2];  // Ping-pong D3D11 wrappers for blur_texture[2]
	bool blur_direct_transfer_failed;
	gs_texture_t *blur_texture[2];
	gs_eparam_t *blur_param;
};
/* clang-format on */

static bool ensure_nvvfx_loaded(void);

static const char *nv_greenscreen_filter_name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return obs_module_text("Nvvfx.Method.Greenscreen");
}

static const char *nv_blur_filter_name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return obs_module_text("Nvvfx.Method.BlurFilter");
}

static const char *nv_background_blur_filter_name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return obs_module_text("Nvvfx.Method.BackgroundBlurFilter");
}

static void compute_proc_dimensions(const struct nvvfx_data *filter, uint32_t src_w, uint32_t src_h, uint32_t *out_w,
				    uint32_t *out_h)
{
	uint32_t pw = src_w;
	uint32_t ph = src_h;

	if (filter->ai_max_height > 0 && src_h > filter->ai_max_height) {
		ph = filter->ai_max_height;
		pw = (uint32_t)(((uint64_t)src_w * ph + (src_h / 2)) / src_h);
		pw = (pw + 1u) & ~1u;
		ph = (ph + 1u) & ~1u;
	}

	if (filter->filter_id != S_FX_BLUR) {
		/* Respect SDK 512x288 floor for AIGS / Background Blur */
		if (pw < 512) {
			pw = 512;
			if (src_w > 0) {
				uint32_t scaled_h = (uint32_t)(((uint64_t)src_h * pw + (src_w / 2)) / src_w);
				if (scaled_h > ph)
					ph = scaled_h;
			}
		}
		if (ph < 288) {
			ph = 288;
			if (src_h > 0) {
				uint32_t scaled_w = (uint32_t)(((uint64_t)src_w * ph + (src_h / 2)) / src_h);
				if (scaled_w > pw)
					pw = scaled_w;
			}
		}
		pw = (pw + 1u) & ~1u;
		ph = (ph + 1u) & ~1u;
		if (pw > src_w)
			pw = src_w;
		if (ph > src_h)
			ph = src_h;
		if (pw < 512)
			pw = 512;
		if (ph < 288)
			ph = 288;
	} else {
		if (pw < 2)
			pw = 2;
		if (ph < 2)
			ph = 2;
		if (pw > src_w)
			pw = src_w;
		if (ph > src_h)
			ph = src_h;
	}

	*out_w = pw;
	*out_h = ph;
}

/* Deterministic resource teardown:
 * Caller MUST hold the OBS graphics context!
 * ALWAYS destroys CUDA D3D11 wrapper NvCVImages BEFORE destroying D3D11 textures/texrenders. */
static void release_vfx_images(struct nvvfx_data *filter)
{
	if (NvCVImage_Destroy) {
		/* 1. Unregister/destroy D3D11-backed CUDA wrapper NvCVImages FIRST */
		if (filter->src_img) {
			NvCVImage_Destroy(filter->src_img);
			filter->src_img = NULL;
		}
		for (int i = 0; i < 2; i++) {
			if (filter->dst_img[i]) {
				NvCVImage_Destroy(filter->dst_img[i]);
				filter->dst_img[i] = NULL;
			}
			if (filter->blur_dst_img[i]) {
				NvCVImage_Destroy(filter->blur_dst_img[i]);
				filter->blur_dst_img[i] = NULL;
			}
		}

		/* 2. Destroy GPU-allocated NvCVImages */
		if (filter->BGR_src_img) {
			NvCVImage_Destroy(filter->BGR_src_img);
			filter->BGR_src_img = NULL;
		}
		if (filter->A_dst_img) {
			NvCVImage_Destroy(filter->A_dst_img);
			filter->A_dst_img = NULL;
		}
		if (filter->blur_BGR_dst_img) {
			NvCVImage_Destroy(filter->blur_BGR_dst_img);
			filter->blur_BGR_dst_img = NULL;
		}
		if (filter->RGBA_dst_img) {
			NvCVImage_Destroy(filter->RGBA_dst_img);
			filter->RGBA_dst_img = NULL;
		}
		if (filter->transfer_tmp) {
			NvCVImage_Destroy(filter->transfer_tmp);
			filter->transfer_tmp = NULL;
		}
	}

	/* 3. Now safe to destroy underlying D3D11 textures and texrenders */
	for (int i = 0; i < 2; i++) {
		if (filter->alpha_texture[i]) {
			gs_texture_destroy(filter->alpha_texture[i]);
			filter->alpha_texture[i] = NULL;
		}
		if (filter->blur_texture[i]) {
			gs_texture_destroy(filter->blur_texture[i]);
			filter->blur_texture[i] = NULL;
		}
	}
	if (filter->render) {
		gs_texrender_destroy(filter->render);
		filter->render = NULL;
	}
	if (filter->render_unorm) {
		gs_texrender_destroy(filter->render_unorm);
		filter->render_unorm = NULL;
	}

	filter->images_allocated = false;
	filter->initial_render = false;
	filter->has_valid_render = false;
	filter->has_valid_mask = false;
	filter->read_buf_idx = 0;
	filter->write_buf_idx = 0;
	filter->pending_ai_buf = false;
}

static void release_vfx_handles(struct nvvfx_data *filter)
{
	if (filter->handle) {
		if (filter->stateObjectHandle && NvVFX_DeallocateState) {
			NvVFX_DeallocateState(filter->handle, filter->stateObjectHandle);
			filter->stateObjectHandle = NULL;
		}
		if (NvVFX_DestroyEffect)
			NvVFX_DestroyEffect(filter->handle);
		filter->handle = NULL;
	}
	if (filter->handle_blur) {
		if (NvVFX_DestroyEffect)
			NvVFX_DestroyEffect(filter->handle_blur);
		filter->handle_blur = NULL;
	}
	if (filter->stream) {
		if (NvVFX_CudaStreamDestroy)
			NvVFX_CudaStreamDestroy(filter->stream);
		filter->stream = NULL;
	}

	filter->fx_initialized = false;
	filter->fx_loaded = false;
	filter->blur_loaded = false;
	filter->cuda_graph_enabled = false;
	filter->reset_temporal_state = false;
}

/* Caller MUST hold the OBS graphics context! */
static void release_vfx_all_resources(struct nvvfx_data *filter)
{
	release_vfx_images(filter);
	release_vfx_handles(filter);
}

static void nvvfx_filter_enable_cb(void *data, calldata_t *cd)
{
	struct nvvfx_data *filter = (struct nvvfx_data *)data;
	if (!filter || !filter->settings_mutex_init)
		return;

	const bool enabled = calldata_bool(cd, "enabled");
	if (enabled) {
		pthread_mutex_lock(&filter->settings_mutex);
		filter->pending_reset_state = true;
		pthread_mutex_unlock(&filter->settings_mutex);
	}
}

static void nvvfx_filter_show(void *data)
{
	struct nvvfx_data *filter = (struct nvvfx_data *)data;
	filter->is_showing = true;
	filter->idle_seconds = 0.0f;
	if (filter->fx_initialized)
		filter->reset_temporal_state = true;
}

static void nvvfx_filter_hide(void *data)
{
	struct nvvfx_data *filter = (struct nvvfx_data *)data;
	filter->is_showing = false;
}

static void nvvfx_filter_activate(void *data)
{
	struct nvvfx_data *filter = (struct nvvfx_data *)data;
	filter->is_active = true;
	filter->idle_seconds = 0.0f;
	if (filter->fx_initialized)
		filter->reset_temporal_state = true;
}

static void nvvfx_filter_deactivate(void *data)
{
	struct nvvfx_data *filter = (struct nvvfx_data *)data;
	filter->is_active = false;
}

/* Zero-stall update: only captures settings under settings_mutex; actual GPU/TRT
 * reloads are executed safely on the graphics thread in nvvfx_filter_tick(). */
static void nvvfx_filter_update(void *data, obs_data_t *settings)
{
	struct nvvfx_data *filter = (struct nvvfx_data *)data;
	const enum nvvfx_fx_id id = filter->filter_id;

	const float threshold = (float)obs_data_get_double(settings, S_THRESHOLDFX);
	int interval = (int)obs_data_get_int(settings, S_PROCESSING);
	if (interval < 1)
		interval = 1;

	const float strength = (float)obs_data_get_double(settings, S_STRENGTH);
	const int mode = (id == S_FX_BG_BLUR) ? (int)S_MODE_PERF : (int)obs_data_get_int(settings, S_MODE);

	int ai_max_h = (int)obs_data_get_int(settings, S_AI_MAX_HEIGHT);
	if (ai_max_h < 0)
		ai_max_h = 0;

	int max_fps = (int)obs_data_get_int(settings, S_MAX_AI_FPS);
	if (max_fps < 0)
		max_fps = 0;

	int idle_sec = (int)obs_data_get_int(settings, S_IDLE_UNLOAD_SEC);
	if (idle_sec < 0)
		idle_sec = 0;

	const bool async_db = obs_data_get_bool(settings, S_ASYNC_DOUBLE_BUFFER);

	if (filter->settings_mutex_init)
		pthread_mutex_lock(&filter->settings_mutex);

	filter->pending_threshold = threshold;
	filter->pending_processing_interval = interval;
	filter->pending_strength = strength;
	filter->pending_mode = mode;
	filter->pending_ai_max_height = (uint32_t)ai_max_h;
	filter->pending_max_ai_fps = max_fps;
	filter->pending_idle_unload_sec = idle_sec;
	filter->pending_async_double_buffer = async_db;
	filter->settings_dirty = true;

	if (filter->settings_mutex_init)
		pthread_mutex_unlock(&filter->settings_mutex);
}

static void nvvfx_filter_actual_destroy(void *data)
{
	struct nvvfx_data *filter = (struct nvvfx_data *)data;
	if (!filter)
		return;

	os_atomic_set_bool(&filter->processing_stop, true);

	obs_enter_graphics();
	release_vfx_all_resources(filter);
	if (filter->effect) {
		gs_effect_destroy(filter->effect);
		filter->effect = NULL;
	}
	obs_leave_graphics();

	if (filter->settings_mutex_init) {
		pthread_mutex_destroy(&filter->settings_mutex);
		filter->settings_mutex_init = false;
	}

	bfree(filter);
}

static void nvvfx_filter_destroy(void *data)
{
	struct nvvfx_data *filter = (struct nvvfx_data *)data;
	if (!filter)
		return;

	os_atomic_set_bool(&filter->processing_stop, true);

	/* Disconnect signal synchronously before filter->context is destroyed */
	if (filter->signal_connected) {
		signal_handler_t *sh = obs_source_get_signal_handler(filter->context);
		if (sh)
			signal_handler_disconnect(sh, "enable", nvvfx_filter_enable_cb, filter);
		filter->signal_connected = false;
	}

	obs_queue_task(OBS_TASK_GRAPHICS, nvvfx_filter_actual_destroy, data, false);
}

//---------------------------------------------------------------------------//
// filter creation & lazy handle initialization //

static bool nvvfx_init_fx_handles(struct nvvfx_data *filter)
{
	NvCV_Status vfxErr = NVCV_SUCCESS;
	const enum nvvfx_fx_id id = filter->filter_id;

	/* 1. Create FX handle(s) */
	switch (id) {
	case S_FX_AIGS:
		vfxErr = NvVFX_CreateEffect(NVVFX_FX_GREEN_SCREEN, &filter->handle);
		break;
	case S_FX_BLUR:
		vfxErr = NvVFX_CreateEffect(NVVFX_FX_BGBLUR, &filter->handle_blur);
		break;
	case S_FX_BG_BLUR:
		vfxErr = NvVFX_CreateEffect(NVVFX_FX_GREEN_SCREEN, &filter->handle);
		if (NVCV_SUCCESS != vfxErr)
			goto fail;
		vfxErr = NvVFX_CreateEffect(NVVFX_FX_BGBLUR, &filter->handle_blur);
		break;
	default:
		return false;
	}
	if (NVCV_SUCCESS != vfxErr)
		goto fail;

#ifdef _DEBUG
	if (id == S_FX_AIGS || id == S_FX_BG_BLUR) {
		const char *info2 = NULL;
		if (NvVFX_GetString(filter->handle, NVVFX_INFO, &info2) == NVCV_SUCCESS && info2)
			blog(LOG_DEBUG, "aigs fx settings :%s", info2);
	}
	if (id == S_FX_BLUR || id == S_FX_BG_BLUR) {
		const char *info_str = NULL;
		if (NvVFX_GetString(filter->handle_blur, NVVFX_INFO, &info_str) == NVCV_SUCCESS && info_str)
			blog(LOG_DEBUG, "blur fx settings :%s", info_str);
	}
#endif

	/* 2. Initialize CUDA stream & set model directory */
	vfxErr = NvVFX_CudaStreamCreate(&filter->stream);
	if (NVCV_SUCCESS != vfxErr)
		goto fail;

	if (id == S_FX_AIGS || id == S_FX_BG_BLUR) {
		char buffer[MAX_PATH];
		char modelDir[MAX_PATH];
		if (!nvvfx_get_sdk_path(buffer, MAX_PATH)) {
			vfxErr = NVCV_ERR_FILE;
			goto fail;
		}
		snprintf(modelDir, sizeof(modelDir), "%s\\models", buffer);
		vfxErr = NvVFX_SetString(filter->handle, NVVFX_MODEL_DIRECTORY, modelDir);
		if (NVCV_SUCCESS != vfxErr)
			goto fail;
		vfxErr = NvVFX_SetCudaStream(filter->handle, NVVFX_CUDA_STREAM, filter->stream);
		if (NVCV_SUCCESS != vfxErr)
			goto fail;

		/* Allocate temporal state for AIGS & background blur */
		if (get_lib_version() >= MIN_VFX_LOGGER_VERSION) {
			vfxErr = NvVFX_AllocateState(filter->handle, &filter->stateObjectHandle);
			if (NVCV_SUCCESS != vfxErr)
				goto fail;
			vfxErr = NvVFX_SetStateObjectHandleArray(filter->handle, NVVFX_STATE,
								 &filter->stateObjectHandle);
			if (NVCV_SUCCESS != vfxErr)
				goto fail;
		}
	}

	if (id == S_FX_BLUR || id == S_FX_BG_BLUR) {
		vfxErr = NvVFX_SetCudaStream(filter->handle_blur, NVVFX_CUDA_STREAM, filter->stream);
		if (NVCV_SUCCESS != vfxErr)
			goto fail;
	}

	filter->fx_initialized = true;
	return true;

fail:
	error("Error creating NVIDIA Video FX; error %i: %s", vfxErr,
	      NvCV_GetErrorStringFromCode ? NvCV_GetErrorStringFromCode(vfxErr) : "unknown");
	release_vfx_handles(filter);
	return false;
}

static void nvvfx_logger_callback(void *data, const char *msg)
{
	UNUSED_PARAMETER(data);
	blog(LOG_ERROR, "[NVIDIA Video Effect: '%s']", msg);
}

static void *nvvfx_filter_create(obs_data_t *settings, obs_source_t *context, enum nvvfx_fx_id id)
{
	if (!nvvfx_available)
		return NULL;

	struct nvvfx_data *filter = (struct nvvfx_data *)bzalloc(sizeof(*filter));
	filter->context = context;
	filter->filter_id = id;
	filter->mode = -1;
	filter->strength = -1.0f;
	filter->processing_interval = 1;
	filter->processing_counter = 0;
	filter->idle_unload_sec = S_IDLE_UNLOAD_DEFAULT;
	filter->async_double_buffer = true;
	filter->processed_frame = true;
	os_atomic_set_bool(&filter->processing_stop, false);

	filter->settings_mutex_init = (pthread_mutex_init(&filter->settings_mutex, NULL) == 0);
	if (!filter->settings_mutex_init) {
		bfree(filter);
		return NULL;
	}

	/* Load lightweight HLSL effect only; defer CUDA/NvVFX handle creation & TRT load
	 * until the filter is enabled and visible with valid source dimensions. */
	char *effect_path = obs_module_file(id != S_FX_AIGS ? "rtx_blur.effect" : "rtx_greenscreen.effect");
	obs_enter_graphics();
	filter->effect = gs_effect_create_from_file(effect_path, NULL);
	bfree(effect_path);
	if (filter->effect) {
		if (id == S_FX_AIGS) {
			filter->threshold_param = gs_effect_get_param_by_name(filter->effect, "threshold");
		} else {
			filter->blur_param = gs_effect_get_param_by_name(filter->effect, "blurred");
		}
		filter->mask_param = gs_effect_get_param_by_name(filter->effect, "mask");
		filter->image_param = gs_effect_get_param_by_name(filter->effect, "image");
		filter->multiplier_param = gs_effect_get_param_by_name(filter->effect, "multiplier");
	}
	obs_leave_graphics();

	if (!filter->effect) {
		nvvfx_filter_destroy(filter);
		return NULL;
	}

	signal_handler_t *sh = obs_source_get_signal_handler(filter->context);
	if (sh) {
		signal_handler_connect(sh, "enable", nvvfx_filter_enable_cb, filter);
		filter->signal_connected = true;
	}

	nvvfx_filter_update(filter, settings);
	return filter;
}

static void *nv_greenscreen_filter_create(obs_data_t *settings, obs_source_t *context)
{
	return nvvfx_filter_create(settings, context, S_FX_AIGS);
}

static void *nv_blur_filter_create(obs_data_t *settings, obs_source_t *context)
{
	return nvvfx_filter_create(settings, context, S_FX_BLUR);
}

static void *nv_background_blur_filter_create(obs_data_t *settings, obs_source_t *context)
{
	return nvvfx_filter_create(settings, context, S_FX_BG_BLUR);
}

/* Called on the graphics thread (holding graphics context) upon CUDA error */
static void nvvfx_filter_reset(struct nvvfx_data *filter)
{
	release_vfx_all_resources(filter);
	filter->needs_image_reinit = true;

	if (++filter->cuda_reset_count > NVVFX_MAX_CUDA_RESETS) {
		error("NVIDIA Video FX exceeded max consecutive CUDA recovery attempts; stopping.");
		os_atomic_set_bool(&filter->processing_stop, true);
	}
}

//---------------------------------------------------------------------------//
// initialization of images //

static bool create_alpha_texture(struct nvvfx_data *filter)
{
	NvCV_Status vfxErr;
	const uint32_t width = filter->proc_width;
	const uint32_t height = filter->proc_height;

	for (int i = 0; i < 2; i++) {
		filter->alpha_texture[i] = gs_texture_create(width, height, GS_A8, 1, NULL, GS_NO_RAM_BACKUP);
		if (!filter->alpha_texture[i]) {
			error("Alpha texture %d couldn't be created", i);
			return false;
		}
		struct ID3D11Texture2D *d11texture =
			(struct ID3D11Texture2D *)gs_texture_get_obj(filter->alpha_texture[i]);
		if (!d11texture) {
			error("Alpha ID3D11Texture2D %d couldn't be retrieved", i);
			return false;
		}

		/* Create empty 0x0 wrapper descriptor (no throwaway GPU alloc before InitFromD3D11Texture) */
		vfxErr = NvCVImage_Create(0, 0, NVCV_A, NVCV_U8, NVCV_CHUNKY, NVCV_GPU, 1, &filter->dst_img[i]);
		if (vfxErr != NVCV_SUCCESS) {
			error("Error creating dst NvCVImage %d; error %i: %s", i, vfxErr,
			      NvCV_GetErrorStringFromCode(vfxErr));
			return false;
		}
		vfxErr = NvCVImage_InitFromD3D11Texture(filter->dst_img[i], d11texture);
		if (vfxErr != NVCV_SUCCESS) {
			error("Error passing dst ID3D11Texture %d to img; error %i: %s", i, vfxErr,
			      NvCV_GetErrorStringFromCode(vfxErr));
			return false;
		}
	}

	return true;
}

static bool create_blur_texture(struct nvvfx_data *filter)
{
	NvCV_Status vfxErr;
	const uint32_t width = filter->proc_width;
	const uint32_t height = filter->proc_height;

	for (int i = 0; i < 2; i++) {
		filter->blur_texture[i] = gs_texture_create(width, height, GS_RGBA_UNORM, 1, NULL, GS_NO_RAM_BACKUP);
		if (!filter->blur_texture[i]) {
			error("Blur texture %d couldn't be created", i);
			return false;
		}
		struct ID3D11Texture2D *d11texture =
			(struct ID3D11Texture2D *)gs_texture_get_obj(filter->blur_texture[i]);
		if (!d11texture) {
			error("Blur ID3D11Texture2D %d couldn't be retrieved", i);
			return false;
		}

		/* Create empty 0x0 wrapper descriptor (no throwaway GPU alloc before InitFromD3D11Texture) */
		vfxErr = NvCVImage_Create(0, 0, NVCV_RGBA, NVCV_U8, NVCV_CHUNKY, NVCV_GPU, 1, &filter->blur_dst_img[i]);
		if (vfxErr != NVCV_SUCCESS) {
			error("Error creating blur dst NvCVImage %d; error %i: %s", i, vfxErr,
			      NvCV_GetErrorStringFromCode(vfxErr));
			return false;
		}
		vfxErr = NvCVImage_InitFromD3D11Texture(filter->blur_dst_img[i], d11texture);
		if (vfxErr != NVCV_SUCCESS) {
			error("Error passing blur dst ID3D11Texture %d to img; error %i: %s", i, vfxErr,
			      NvCV_GetErrorStringFromCode(vfxErr));
			return false;
		}
	}

	return true;
}

static bool create_texrenders(struct nvvfx_data *filter)
{
	filter->render = gs_texrender_create(gs_get_format_from_space(filter->space), GS_ZS_NONE);
	if (!filter->render) {
		error("Failed to create render texrenderer");
		return false;
	}
	filter->render_unorm = gs_texrender_create(GS_BGRA_UNORM, GS_ZS_NONE);
	if (!filter->render_unorm) {
		error("Failed to create render_unorm texrenderer");
		return false;
	}

	return true;
}

static bool init_blur_images(struct nvvfx_data *filter)
{
	NvCV_Status vfxErr;
	const uint32_t width = filter->proc_width;
	const uint32_t height = filter->proc_height;
	const enum nvvfx_fx_id id = filter->filter_id;

	/* 1. Create Blur BGR NvCVImage (NvCVImage_Create already allocates GPU memory) */
	vfxErr = NvCVImage_Create(width, height, NVCV_BGR, NVCV_U8, NVCV_CHUNKY, NVCV_GPU, 1,
				  &filter->blur_BGR_dst_img);
	if (vfxErr != NVCV_SUCCESS) {
		error("Error creating blur BGR dst img; error %i: %s", vfxErr, NvCV_GetErrorStringFromCode(vfxErr));
		return false;
	}

	/* 2. Only allocate RGBA_dst_img if direct BGR->D3D11 RGBA transfer previously failed */
	if (filter->blur_direct_transfer_failed) {
		vfxErr = NvCVImage_Create(width, height, NVCV_RGBA, NVCV_U8, NVCV_CHUNKY, NVCV_GPU, 1,
					  &filter->RGBA_dst_img);
		if (vfxErr != NVCV_SUCCESS) {
			error("Error creating fallback RGBA dst img; error %i: %s", vfxErr,
			      NvCV_GetErrorStringFromCode(vfxErr));
			return false;
		}
	}

	/* 3. Set strength, input & output images for nv blur FX, then load ONCE */
	vfxErr = NvVFX_SetF32(filter->handle_blur, NVVFX_STRENGTH, filter->strength);
	if (vfxErr != NVCV_SUCCESS) {
		error("Error setting blur strength; error %i: %s", vfxErr, NvCV_GetErrorStringFromCode(vfxErr));
		return false;
	}
	NvVFX_SetImage(filter->handle_blur, NVVFX_INPUT_IMAGE, filter->BGR_src_img);
	NvVFX_SetImage(filter->handle_blur, NVVFX_INPUT_IMAGE_1, id != S_FX_BLUR ? filter->A_dst_img : NULL);
	NvVFX_SetImage(filter->handle_blur, NVVFX_OUTPUT_IMAGE, filter->blur_BGR_dst_img);

	vfxErr = NvVFX_Load(filter->handle_blur);
	if (vfxErr != NVCV_SUCCESS) {
		error("Error loading blur FX; error %i: %s", vfxErr, NvCV_GetErrorStringFromCode(vfxErr));
		return false;
	}

	filter->blur_loaded = true;
	return true;
}

/* Caller MUST hold the OBS graphics context! */
static void init_images(struct nvvfx_data *filter)
{
	NvCV_Status vfxErr;
	const uint32_t width = filter->proc_width;
	const uint32_t height = filter->proc_height;

	/* Deterministically tear down any previous images (CUDA wrappers BEFORE D3D11 textures) */
	release_vfx_images(filter);

	/* 1. Create persistent empty transfer_tmp buffer to eliminate per-frame cudaMalloc/cudaFree */
	vfxErr = NvCVImage_Create(0, 0, NVCV_RGBA, NVCV_U8, NVCV_CHUNKY, NVCV_GPU, 1, &filter->transfer_tmp);
	if (vfxErr != NVCV_SUCCESS) {
		error("Error creating transfer_tmp img; error %i: %s", vfxErr, NvCV_GetErrorStringFromCode(vfxErr));
		goto fail;
	}

	/* 2. Create alpha texture & associated NvCVImage */
	if (filter->filter_id == S_FX_BG_BLUR || filter->filter_id == S_FX_AIGS) {
		if (!create_alpha_texture(filter))
			goto fail;
	}

	/* 3. Create blur texture & associated NvCVImage */
	if (filter->filter_id == S_FX_BG_BLUR || filter->filter_id == S_FX_BLUR) {
		if (!create_blur_texture(filter))
			goto fail;
	}

	/* 4. Create texrenders */
	if (!create_texrenders(filter))
		goto fail;

	/* 5. Create BGR NvCVImage (NvCVImage_Create already allocates GPU memory) */
	vfxErr = NvCVImage_Create(width, height, NVCV_BGR, NVCV_U8, NVCV_CHUNKY, NVCV_GPU, 1, &filter->BGR_src_img);
	if (vfxErr != NVCV_SUCCESS) {
		error("Error creating BGR src img; error %i: %s", vfxErr, NvCV_GetErrorStringFromCode(vfxErr));
		goto fail;
	}

	/* 6. Create Alpha NvCVImage ONLY for AIGS / Background Blur (not pure Blur!) */
	if (filter->filter_id != S_FX_BLUR) {
		vfxErr = NvCVImage_Create(width, height, NVCV_A, NVCV_U8, NVCV_CHUNKY, NVCV_GPU, 1, &filter->A_dst_img);
		if (vfxErr != NVCV_SUCCESS) {
			error("Error creating Alpha dst img; error %i: %s", vfxErr,
			      NvCV_GetErrorStringFromCode(vfxErr));
			goto fail;
		}
	}

	/* 7. Init blur images & load blur FX */
	if (filter->filter_id == S_FX_BLUR || filter->filter_id == S_FX_BG_BLUR) {
		if (!init_blur_images(filter))
			goto fail;
	}

	/* 8. Configure AIGS (AI Greenscreen) FX & load ONCE */
	if (filter->filter_id == S_FX_BG_BLUR || filter->filter_id == S_FX_AIGS) {
		vfxErr = NvVFX_SetU32(filter->handle, NVVFX_MODE, (unsigned int)filter->mode);
		if (vfxErr != NVCV_SUCCESS) {
			error("Error setting AIGS mode; error %i: %s", vfxErr, NvCV_GetErrorStringFromCode(vfxErr));
			goto fail;
		}

		/* Best-effort CUDA Graph enable (reduces CPU kernel launch overhead) */
		if (!filter->cuda_graph_disabled_fallback) {
			NvCV_Status graphErr = NvVFX_SetU32(filter->handle, NVVFX_CUDA_GRAPH, 1);
			filter->cuda_graph_enabled = (graphErr == NVCV_SUCCESS);
		} else {
			NvVFX_SetU32(filter->handle, NVVFX_CUDA_GRAPH, 0);
			filter->cuda_graph_enabled = false;
		}

		NvVFX_SetImage(filter->handle, NVVFX_INPUT_IMAGE, filter->BGR_src_img);
		NvVFX_SetImage(filter->handle, NVVFX_OUTPUT_IMAGE, filter->A_dst_img);
		if (width)
			NvVFX_SetU32(filter->handle, NVVFX_MAX_INPUT_WIDTH, width);
		if (height)
			NvVFX_SetU32(filter->handle, NVVFX_MAX_INPUT_HEIGHT, height);

		vfxErr = NvVFX_Load(filter->handle);
		if (NVCV_SUCCESS != vfxErr) {
			error("Error loading AI Greenscreen FX; error %i: %s", vfxErr,
			      NvCV_GetErrorStringFromCode(vfxErr));
			goto fail;
		}
		filter->fx_loaded = true;
	}

	filter->images_allocated = true;
	return;

fail:
	error("Error during allocation of images");
	release_vfx_images(filter);
	os_atomic_set_bool(&filter->processing_stop, true);
}

//---------------------------------------------------------------------------//
// video processing functions //
enum nvvfx_run_mode { SYNC = 0, ASYNC = 1 };

static bool process_texture(struct nvvfx_data *filter, int buf_idx)
{
	const enum nvvfx_fx_id id = filter->filter_id;
	CUstream process_stream = filter->stream;
	NvCV_Status vfxErr;
	NvCV_Status unmapErr;
	NvCVImage *dst_alpha_img = filter->dst_img[buf_idx];
	NvCVImage *dst_blur_img = filter->blur_dst_img[buf_idx];

	/* 1. Map src img holding render_unorm texture, convert to BGR, ALWAYS unmap. */
	vfxErr = NvCVImage_MapResource(filter->src_img, process_stream);
	if (vfxErr != NVCV_SUCCESS) {
		error("Error mapping resource for source texture; error %i: %s", vfxErr,
		      NvCV_GetErrorStringFromCode(vfxErr));
		goto fail;
	}

	vfxErr = NvCVImage_Transfer(filter->src_img, filter->BGR_src_img, 1.0f, process_stream, filter->transfer_tmp);
	unmapErr = NvCVImage_UnmapResource(filter->src_img, process_stream);
	if (vfxErr != NVCV_SUCCESS) {
		error("Error converting src to BGR img; error %i: %s", vfxErr, NvCV_GetErrorStringFromCode(vfxErr));
		goto fail;
	}
	if (unmapErr != NVCV_SUCCESS) {
		error("Error unmapping resource for src texture; error %i: %s", unmapErr,
		      NvCV_GetErrorStringFromCode(unmapErr));
		goto fail;
	}

	/* 2. Run AIGS (AI Greenscreen) FX asynchronously on filter->stream */
	if (id != S_FX_BLUR) {
		if (filter->reset_temporal_state) {
			if (filter->stateObjectHandle && NvVFX_ResetState) {
				NvCV_Status rstErr = NvVFX_ResetState(filter->handle, filter->stateObjectHandle);
				if (rstErr != NVCV_SUCCESS)
					warn("NvVFX_ResetState failed; error %i: %s", rstErr,
					     NvCV_GetErrorStringFromCode(rstErr));
			}
			filter->reset_temporal_state = false;
		}

		vfxErr = NvVFX_Run(filter->handle, ASYNC);
		/* 1-time fallback if CUDA Graph is unsupported at run time */
		if (vfxErr == NVCV_ERR_INITIALIZATION && filter->cuda_graph_enabled &&
		    !filter->cuda_graph_disabled_fallback) {
			warn("AIGS NvVFX_Run returned NVCV_ERR_INITIALIZATION with CUDA Graph; disabling CUDA Graph and retrying.");
			filter->cuda_graph_disabled_fallback = true;
			filter->cuda_graph_enabled = false;
			NvVFX_SetU32(filter->handle, NVVFX_CUDA_GRAPH, 0);
			vfxErr = NvVFX_Load(filter->handle);
			if (vfxErr == NVCV_SUCCESS)
				vfxErr = NvVFX_Run(filter->handle, ASYNC);
		}

		if (vfxErr != NVCV_SUCCESS) {
			error("Error running the AIGS FX; error %i: %s", vfxErr, NvCV_GetErrorStringFromCode(vfxErr));
			if (vfxErr == NVCV_ERR_CUDA) {
				nvvfx_filter_reset(filter);
				return false;
			}
			goto fail;
		}

		/* Map dst alpha texture, transfer mask, ALWAYS unmap */
		vfxErr = NvCVImage_MapResource(dst_alpha_img, process_stream);
		if (vfxErr != NVCV_SUCCESS) {
			error("Error mapping resource for dst texture; error %i: %s", vfxErr,
			      NvCV_GetErrorStringFromCode(vfxErr));
			goto fail;
		}

		vfxErr = NvCVImage_Transfer(filter->A_dst_img, dst_alpha_img, 1.0f, process_stream,
					    filter->transfer_tmp);
		unmapErr = NvCVImage_UnmapResource(dst_alpha_img, process_stream);
		if (vfxErr != NVCV_SUCCESS) {
			error("Error transferring mask to alpha texture; error %i: %s", vfxErr,
			      NvCV_GetErrorStringFromCode(vfxErr));
			goto fail;
		}
		if (unmapErr != NVCV_SUCCESS) {
			error("Error unmapping resource for dst texture; error %i: %s", unmapErr,
			      NvCV_GetErrorStringFromCode(unmapErr));
			goto fail;
		}
	}

	/* 3. Run BLUR FX asynchronously on filter->stream */
	if (id != S_FX_AIGS) {
		vfxErr = NvVFX_Run(filter->handle_blur, ASYNC);
		if (vfxErr != NVCV_SUCCESS) {
			error("Error running the BLUR FX; error %i: %s", vfxErr, NvCV_GetErrorStringFromCode(vfxErr));
			if (vfxErr == NVCV_ERR_CUDA) {
				nvvfx_filter_reset(filter);
				return false;
			}
			goto fail;
		}

		/* Prefer direct BGR -> D3D11 RGBA transfer (saves ~8.3 MB VRAM at 1080p);
		 * lazily fall back to RGBA_dst_img intermediate if unsupported on this SDK. */
		if (!filter->blur_direct_transfer_failed) {
			vfxErr = NvCVImage_MapResource(dst_blur_img, process_stream);
			if (vfxErr != NVCV_SUCCESS) {
				error("Error mapping resource for blur dst texture; error %i: %s", vfxErr,
				      NvCV_GetErrorStringFromCode(vfxErr));
				goto fail;
			}

			vfxErr = NvCVImage_Transfer(filter->blur_BGR_dst_img, dst_blur_img, 1.0f, process_stream,
						    filter->transfer_tmp);
			unmapErr = NvCVImage_UnmapResource(dst_blur_img, process_stream);
			if (unmapErr != NVCV_SUCCESS) {
				error("Error unmapping resource for blur dst texture; error %i: %s", unmapErr,
				      NvCV_GetErrorStringFromCode(unmapErr));
				goto fail;
			}

			if (vfxErr != NVCV_SUCCESS) {
				info("Direct blur BGR->D3D11 RGBA transfer returned error %i (%s); falling back to intermediate RGBA buffer.",
				     vfxErr, NvCV_GetErrorStringFromCode(vfxErr));
				filter->blur_direct_transfer_failed = true;
			}
		}

		if (filter->blur_direct_transfer_failed) {
			if (!filter->RGBA_dst_img) {
				vfxErr = NvCVImage_Create(filter->proc_width, filter->proc_height, NVCV_RGBA, NVCV_U8,
							  NVCV_CHUNKY, NVCV_GPU, 1, &filter->RGBA_dst_img);
				if (vfxErr != NVCV_SUCCESS) {
					error("Error creating fallback RGBA dst img; error %i: %s", vfxErr,
					      NvCV_GetErrorStringFromCode(vfxErr));
					goto fail;
				}
			}

			vfxErr = NvCVImage_Transfer(filter->blur_BGR_dst_img, filter->RGBA_dst_img, 1.0f,
						    process_stream, filter->transfer_tmp);
			if (vfxErr != NVCV_SUCCESS) {
				error("Error transferring blurred to intermediate RGBA img; error %i: %s", vfxErr,
				      NvCV_GetErrorStringFromCode(vfxErr));
				goto fail;
			}

			vfxErr = NvCVImage_MapResource(dst_blur_img, process_stream);
			if (vfxErr != NVCV_SUCCESS) {
				error("Error mapping resource for blur dst texture; error %i: %s", vfxErr,
				      NvCV_GetErrorStringFromCode(vfxErr));
				goto fail;
			}

			vfxErr = NvCVImage_Transfer(filter->RGBA_dst_img, dst_blur_img, 1.0f, process_stream,
						    filter->transfer_tmp);
			unmapErr = NvCVImage_UnmapResource(dst_blur_img, process_stream);
			if (vfxErr != NVCV_SUCCESS) {
				error("Error transferring RGBA blur to blur texture; error %i: %s", vfxErr,
				      NvCV_GetErrorStringFromCode(vfxErr));
				goto fail;
			}
			if (unmapErr != NVCV_SUCCESS) {
				error("Error unmapping resource for blur dst texture; error %i: %s", unmapErr,
				      NvCV_GetErrorStringFromCode(unmapErr));
				goto fail;
			}
		}
	}

	return true;

fail:
	os_atomic_set_bool(&filter->processing_stop, true);
	return false;
}

static struct obs_source_frame *nvvfx_filter_video(void *data, struct obs_source_frame *frame)
{
	struct nvvfx_data *filter = (struct nvvfx_data *)data;
	if (frame && (frame->timestamp != filter->last_frame_ts || frame->timestamp == 0)) {
		filter->last_frame_ts = frame->timestamp;
		os_atomic_inc_long(&filter->frame_seq);
	}
	return frame;
}

static void apply_pending_settings(struct nvvfx_data *filter)
{
	if (!filter->settings_mutex_init)
		return;

	pthread_mutex_lock(&filter->settings_mutex);
	const bool dirty = filter->settings_dirty;
	const bool reset_req = filter->pending_reset_state;
	const float threshold = filter->pending_threshold;
	const int interval = filter->pending_processing_interval;
	const float strength = filter->pending_strength;
	const int mode = filter->pending_mode;
	const uint32_t ai_max_height = filter->pending_ai_max_height;
	const int max_ai_fps = filter->pending_max_ai_fps;
	const int idle_unload_sec = filter->pending_idle_unload_sec;
	const bool async_db = filter->pending_async_double_buffer;
	filter->settings_dirty = false;
	filter->pending_reset_state = false;
	pthread_mutex_unlock(&filter->settings_mutex);

	if (reset_req && filter->fx_initialized)
		filter->reset_temporal_state = true;

	if (!dirty)
		return;

	filter->threshold = threshold;
	filter->processing_interval = interval < 1 ? 1 : interval;
	filter->max_ai_fps = max_ai_fps;
	filter->idle_unload_sec = idle_unload_sec;
	filter->async_double_buffer = async_db;

	if (filter->filter_id == S_FX_AIGS || filter->filter_id == S_FX_BG_BLUR) {
		if (filter->mode != mode) {
			filter->mode = mode;
			if (filter->fx_loaded)
				filter->needs_fx_reload = true;
		}
	}
	if (filter->filter_id == S_FX_BLUR || filter->filter_id == S_FX_BG_BLUR) {
		if (filter->strength != strength) {
			filter->strength = strength;
			if (filter->blur_loaded)
				filter->needs_blur_reload = true;
		}
	}
	if (filter->ai_max_height != ai_max_height) {
		filter->ai_max_height = ai_max_height;
		filter->needs_image_reinit = true;
	}
}

static void nvvfx_filter_tick(void *data, float t)
{
	struct nvvfx_data *filter = (struct nvvfx_data *)data;

	apply_pending_settings(filter);

	obs_source_t *const target = obs_filter_get_target(filter->context);
	obs_source_t *const parent = obs_filter_get_parent(filter->context);
	const bool enabled = obs_source_enabled(filter->context);
	const bool parent_visible = parent && (obs_source_showing(parent) || obs_source_active(parent));
	const bool visible = filter->is_showing || filter->is_active || parent_visible || filter->rendered_this_tick;
	filter->rendered_this_tick = false;

	const bool in_use = enabled && visible && target != NULL && parent != NULL;

	if (!in_use) {
		if (filter->fx_initialized || filter->images_allocated) {
			if (filter->idle_unload_sec > 0) {
				filter->idle_seconds += t;
				if (filter->idle_seconds >= (float)filter->idle_unload_sec) {
					info("Filter idle for %ds; releasing NVIDIA Video FX resources to reclaim VRAM.",
					     filter->idle_unload_sec);
					obs_enter_graphics();
					release_vfx_all_resources(filter);
					obs_leave_graphics();
					filter->idle_seconds = 0.0f;
				}
			}
		} else {
			filter->idle_seconds = 0.0f;
		}
		filter->processed_frame = false;
		return;
	}

	filter->idle_seconds = 0.0f;

	if (os_atomic_load_bool(&filter->processing_stop))
		return;

	const uint32_t cx = obs_source_get_base_width(target);
	const uint32_t cy = obs_source_get_base_height(target);

	/* Initially sizes may be 0 */
	if (!cx || !cy) {
		filter->target_valid = false;
		return;
	}

	/* Minimum size supported by SDK is (512, 288) for AIGS / Background Blur */
	if (filter->filter_id != S_FX_BLUR) {
		if (cx < 512 || cy < 288) {
			if (!filter->logged_size_error) {
				error("Size (%ux%u) must be at least (512,288)", cx, cy);
				filter->logged_size_error = true;
			}
			filter->target_valid = false;
			return;
		}
	}

	filter->logged_size_error = false;
	filter->target_valid = true;

	uint32_t proc_w = cx;
	uint32_t proc_h = cy;
	compute_proc_dimensions(filter, cx, cy, &proc_w, &proc_h);

	if (cx != filter->width || cy != filter->height || proc_w != filter->proc_width ||
	    proc_h != filter->proc_height) {
		filter->width = cx;
		filter->height = cy;
		filter->proc_width = proc_w;
		filter->proc_height = proc_h;
		filter->needs_image_reinit = true;
	}

	/* Lazy SDK load + handle creation (deferred until enabled & visible) */
	if (!filter->fx_initialized) {
		if (!ensure_nvvfx_loaded() || !nvvfx_init_fx_handles(filter)) {
			os_atomic_set_bool(&filter->processing_stop, true);
			return;
		}
		filter->needs_image_reinit = true;
	}

	/* Allocate/resize images and run NvVFX_Load ONCE */
	if (!filter->images_allocated || filter->needs_image_reinit) {
		obs_enter_graphics();
		init_images(filter);
		obs_leave_graphics();
		filter->needs_image_reinit = false;
		filter->needs_fx_reload = false;
		filter->needs_blur_reload = false;
	} else {
		/* Parameter-only reloads without reallocating textures/images */
		if (filter->needs_fx_reload && filter->handle) {
			NvCV_Status err = NvVFX_SetU32(filter->handle, NVVFX_MODE, (unsigned int)filter->mode);
			if (err == NVCV_SUCCESS)
				err = NvVFX_Load(filter->handle);
			if (err != NVCV_SUCCESS)
				error("Error reloading AI Greenscreen FX; error %i: %s", err,
				      NvCV_GetErrorStringFromCode(err));
			else
				filter->reset_temporal_state = true;
			filter->needs_fx_reload = false;
		}
		if (filter->needs_blur_reload && filter->handle_blur) {
			NvCV_Status err = NvVFX_SetF32(filter->handle_blur, NVVFX_STRENGTH, filter->strength);
			if (err == NVCV_SUCCESS)
				err = NvVFX_Load(filter->handle_blur);
			if (err != NVCV_SUCCESS)
				error("Error reloading blur FX; error %i: %s", err, NvCV_GetErrorStringFromCode(err));
			filter->needs_blur_reload = false;
		}
	}

	filter->processed_frame = false;
}

static const char *get_tech_name_and_multiplier(enum gs_color_space current_space, enum gs_color_space source_space,
						float *multiplier)
{
	const char *tech_name = "Draw";
	*multiplier = 1.f;

	switch (source_space) {
	case GS_CS_SRGB:
	case GS_CS_SRGB_16F:
		if (current_space == GS_CS_709_SCRGB) {
			tech_name = "DrawMultiply";
			*multiplier = obs_get_video_sdr_white_level() / 80.0f;
		}
		break;
	case GS_CS_709_EXTENDED:
		switch (current_space) {
		case GS_CS_SRGB:
		case GS_CS_SRGB_16F:
			tech_name = "DrawTonemap";
			break;
		case GS_CS_709_SCRGB:
			tech_name = "DrawMultiply";
			*multiplier = obs_get_video_sdr_white_level() / 80.0f;
			break;
		case GS_CS_709_EXTENDED:
			break;
		}
		break;
	case GS_CS_709_SCRGB:
		switch (current_space) {
		case GS_CS_SRGB:
		case GS_CS_SRGB_16F:
			tech_name = "DrawMultiplyTonemap";
			*multiplier = 80.0f / obs_get_video_sdr_white_level();
			break;
		case GS_CS_709_EXTENDED:
			tech_name = "DrawMultiply";
			*multiplier = 80.0f / obs_get_video_sdr_white_level();
			break;
		case GS_CS_709_SCRGB:
			break;
		}
		break;
	}

	return tech_name;
}

/* Directly composite from filter->render (native res) + alpha_texture/blur_texture (AI res),
 * eliminating obs_source_process_filter_begin_with_color_space() which double-rendered
 * async webcams + all upstream filters into a redundant filter_texrender. */
static void draw_greenscreen_blur(struct nvvfx_data *filter, bool has_blur)
{
	gs_texture_t *const src_tex = filter->render ? gs_texrender_get_texture(filter->render) : NULL;
	if (!src_tex || !filter->effect)
		return;

	const enum gs_color_space source_space = filter->space;
	float multiplier;
	const char *technique = get_tech_name_and_multiplier(gs_get_color_space(), source_space, &multiplier);
	gs_technique_t *tech = gs_effect_get_technique(filter->effect, technique);
	if (!tech)
		return;

	const bool previous_linear = gs_set_linear_srgb(true);
	const bool previous_srgb = gs_framebuffer_srgb_enabled();
	gs_enable_framebuffer_srgb(true);

	const int read_idx = filter->read_buf_idx;
	gs_effect_set_texture(filter->mask_param, filter->alpha_texture[read_idx]);
	if (has_blur) {
		gs_effect_set_texture_srgb(filter->blur_param, filter->blur_texture[read_idx]);
	} else {
		gs_effect_set_float(filter->threshold_param, filter->threshold < 0.95f ? filter->threshold : 0.95f);
	}
	gs_effect_set_texture_srgb(filter->image_param, src_tex);
	gs_effect_set_float(filter->multiplier_param, multiplier);

	gs_blend_state_push();
	gs_blend_function(GS_BLEND_ONE, GS_BLEND_INVSRCALPHA);

	const size_t passes = gs_technique_begin(tech);
	for (size_t i = 0; i < passes; i++) {
		gs_technique_begin_pass(tech, i);
		gs_draw_sprite(src_tex, 0, filter->width, filter->height);
		gs_technique_end_pass(tech);
	}
	gs_technique_end(tech);

	gs_blend_state_pop();
	gs_enable_framebuffer_srgb(previous_srgb);
	gs_set_linear_srgb(previous_linear);
}

static void nvvfx_filter_render(void *data, gs_effect_t *effect, bool has_blur)
{
	UNUSED_PARAMETER(effect);

	NvCV_Status vfxErr;
	struct nvvfx_data *filter = (struct nvvfx_data *)data;
	const enum nvvfx_fx_id id = filter->filter_id;

	/* Signal visibility so Filters dialog previews trigger lazy init on next tick */
	filter->rendered_this_tick = true;

	if (has_blur && filter->strength == 0.0f) {
		obs_source_skip_video_filter(filter->context);
		return;
	}

	if (os_atomic_load_bool(&filter->processing_stop)) {
		/* Privacy guard: never flash unmasked room for AIGS */
		if (id != S_FX_AIGS)
			obs_source_skip_video_filter(filter->context);
		return;
	}

	obs_source_t *const target = obs_filter_get_target(filter->context);
	obs_source_t *const parent = obs_filter_get_parent(filter->context);

	/* Skip/guard if target or lazy AI resources are not yet ready */
	if (!filter->target_valid || !target || !parent || !filter->fx_initialized || !filter->images_allocated ||
	    !filter->render || !filter->render_unorm) {
		if (id != S_FX_AIGS)
			obs_source_skip_video_filter(filter->context);
		return;
	}

	/* Re-draw cached composite if rendered multiple times in the same video frame */
	if (filter->processed_frame) {
		if (filter->has_valid_mask && filter->has_valid_render)
			draw_greenscreen_blur(filter, has_blur);
		else if (id != S_FX_AIGS)
			obs_source_skip_video_filter(filter->context);
		return;
	}

	const uint32_t target_flags = obs_source_get_output_flags(target);
	const uint32_t parent_flags = obs_source_get_output_flags(parent);

	const bool target_custom_draw = (target_flags & OBS_SOURCE_CUSTOM_DRAW) != 0;
	const bool target_async = (target_flags & OBS_SOURCE_ASYNC) != 0;
	const bool parent_async = (parent_flags & OBS_SOURCE_ASYNC) != 0;

	const enum gs_color_space preferred_spaces[] = {
		GS_CS_SRGB,
		GS_CS_SRGB_16F,
		GS_CS_709_EXTENDED,
	};

	const enum gs_color_space source_space =
		obs_source_get_color_space(target, OBS_COUNTOF(preferred_spaces), preferred_spaces);

	if (id == S_FX_BLUR && (source_space == GS_CS_709_EXTENDED || source_space == GS_CS_709_SCRGB)) {
		obs_source_skip_video_filter(filter->context);
		return;
	}

	/* SDR <-> HDR color space change: ONLY recreate filter->render if format changed;
	 * do NOT destroy CUDA images or re-run NvVFX_Load()! */
	if (filter->space != source_space) {
		filter->space = source_space;
		const enum gs_color_format needed_fmt = gs_get_format_from_space(source_space);
		if (!filter->render || gs_texrender_get_format(filter->render) != needed_fmt) {
			if (filter->render)
				gs_texrender_destroy(filter->render);
			filter->render = gs_texrender_create(needed_fmt, GS_ZS_NONE);
			if (!filter->render) {
				error("Failed to recreate render texrender for color space change");
				if (id != S_FX_AIGS)
					obs_source_skip_video_filter(filter->context);
				return;
			}
		}
		filter->has_valid_render = false;
	}

	const long cur_seq = os_atomic_load_long(&filter->frame_seq);
	const bool new_input_available = !parent_async || (cur_seq != filter->rendered_frame_seq);

	/* 1. Render upstream source into native filter->render ONLY when needed */
	const bool can_skip_render_target = (target == parent) && parent_async && !new_input_available &&
					    filter->has_valid_render &&
					    (obs_source_get_deinterlace_mode(parent) == OBS_DEINTERLACE_MODE_DISABLE);

	if (!can_skip_render_target) {
		gs_texrender_t *const render = filter->render;
		gs_texrender_reset(render);
		gs_blend_state_push();
		gs_blend_function_separate(GS_BLEND_SRCALPHA, GS_BLEND_INVSRCALPHA, GS_BLEND_ONE, GS_BLEND_INVSRCALPHA);

		if (gs_texrender_begin_with_color_space(render, filter->width, filter->height, source_space)) {
			struct vec4 clear_color;
			vec4_zero(&clear_color);
			gs_clear(GS_CLEAR_COLOR, &clear_color, 0.0f, 0);

			gs_ortho(0.0f, (float)filter->width, 0.0f, (float)filter->height, -100.0f, 100.0f);

			if (target == parent && !target_custom_draw && !target_async)
				obs_source_default_render(target);
			else
				obs_source_video_render(target);

			gs_texrender_end(render);
			filter->has_valid_render = true;
			filter->rendered_frame_seq = cur_seq;
		}
		gs_blend_state_pop();
	}

	gs_texture_t *const native_tex = filter->render ? gs_texrender_get_texture(filter->render) : NULL;
	if (!filter->has_valid_render || !native_tex) {
		if (id != S_FX_AIGS)
			obs_source_skip_video_filter(filter->context);
		return;
	}

	/* Promote previously queued async ping-pong AI output so D3D11 samples a
	 * completed mask/blur texture with zero pipeline stall while CUDA computes the next. */
	if (filter->pending_ai_buf) {
		filter->read_buf_idx = filter->write_buf_idx;
		filter->pending_ai_buf = false;
		filter->has_valid_mask = true;
	}

	/* 2. Decide whether AI inference should run on this frame */
	bool run_ai = false;
	const uint64_t now_ns = os_gettime_ns();
	const bool new_ai_input = !parent_async || (cur_seq != filter->processed_frame_seq);

	if (!filter->initial_render || !filter->has_valid_mask || filter->reset_temporal_state) {
		run_ai = true;
	} else if (new_ai_input) {
		bool fps_throttled = false;
		if (filter->max_ai_fps > 0 && filter->last_ai_run_ns != 0) {
			const uint64_t min_interval_ns = 1000000000ULL / (uint64_t)filter->max_ai_fps;
			const uint64_t threshold_ns =
				(min_interval_ns > NVVFX_FPS_JITTER_NS) ? (min_interval_ns - NVVFX_FPS_JITTER_NS) : 0;
			if ((now_ns - filter->last_ai_run_ns) < threshold_ns)
				fps_throttled = true;
		}

		if (!fps_throttled) {
			if (id != S_FX_BLUR && filter->processing_interval > 1) {
				if (filter->processing_counter % filter->processing_interval == 0) {
					run_ai = true;
					filter->processing_counter = 1;
				} else {
					filter->processing_counter++;
					filter->processed_frame_seq = cur_seq;
				}
			} else {
				run_ai = true;
			}
		}
	}

	/* 3. ONLY convert/downsample into render_unorm and invoke CUDA/TRT when run_ai == true */
	if (run_ai) {
		gs_texrender_t *const render_unorm = filter->render_unorm;
		gs_texrender_reset(render_unorm);
		bool unorm_ok = false;

		if (gs_texrender_begin_with_color_space(render_unorm, filter->proc_width, filter->proc_height,
							GS_CS_SRGB)) {
			const bool previous_srgb = gs_framebuffer_srgb_enabled();
			gs_enable_framebuffer_srgb(true);
			gs_enable_blending(false);

			gs_ortho(0.0f, (float)filter->proc_width, 0.0f, (float)filter->proc_height, -100.0f, 100.0f);

			const char *tech_name = "ConvertUnorm";
			float multiplier = 1.f;
			switch (source_space) {
			case GS_CS_709_EXTENDED:
				tech_name = "ConvertUnormTonemap";
				break;
			case GS_CS_709_SCRGB:
				tech_name = "ConvertUnormMultiplyTonemap";
				multiplier = 80.0f / obs_get_video_sdr_white_level();
				break;
			case GS_CS_SRGB:
			case GS_CS_SRGB_16F:
				break;
			}

			gs_effect_set_texture_srgb(filter->image_param, native_tex);
			gs_effect_set_float(filter->multiplier_param, multiplier);

			gs_load_vertexbuffer(NULL);
			gs_load_indexbuffer(NULL);

			while (gs_effect_loop(filter->effect, tech_name)) {
				gs_draw(GS_TRIS, 0, 3);
			}

			gs_texrender_end(render_unorm);

			gs_enable_blending(true);
			gs_enable_framebuffer_srgb(previous_srgb);
			unorm_ok = true;
		}

		if (!unorm_ok) {
			if (id != S_FX_AIGS)
				obs_source_skip_video_filter(filter->context);
			return;
		}

		/* Initialize src_img D3D11 wrapper once after render_unorm backing texture exists */
		if (!filter->initial_render) {
			gs_texture_t *unorm_tex = gs_texrender_get_texture(filter->render_unorm);
			struct ID3D11Texture2D *d11texture2 =
				unorm_tex ? (struct ID3D11Texture2D *)gs_texture_get_obj(unorm_tex) : NULL;
			if (!d11texture2) {
				error("Couldn't retrieve render_unorm ID3D11Texture2D.");
				if (id != S_FX_AIGS)
					obs_source_skip_video_filter(filter->context);
				return;
			}

			if (!filter->src_img) {
				/* Create empty 0x0 wrapper descriptor (no throwaway GPU allocation) */
				vfxErr = NvCVImage_Create(0, 0, NVCV_BGRA, NVCV_U8, NVCV_CHUNKY, NVCV_GPU, 1,
							  &filter->src_img);
				if (vfxErr != NVCV_SUCCESS) {
					error("Error creating src img; error %i: %s", vfxErr,
					      NvCV_GetErrorStringFromCode(vfxErr));
					os_atomic_set_bool(&filter->processing_stop, true);
					return;
				}
			}

			vfxErr = NvCVImage_InitFromD3D11Texture(filter->src_img, d11texture2);
			if (vfxErr != NVCV_SUCCESS) {
				error("Error passing src ID3D11Texture to img; error %i: %s", vfxErr,
				      NvCV_GetErrorStringFromCode(vfxErr));
				os_atomic_set_bool(&filter->processing_stop, true);
				return;
			}

			filter->initial_render = true;
		}

		const int dst_idx = (filter->async_double_buffer && filter->has_valid_mask) ? (1 - filter->read_buf_idx) : 0;
		if (process_texture(filter, dst_idx)) {
			if (filter->async_double_buffer && filter->has_valid_mask) {
				filter->write_buf_idx = dst_idx;
				filter->pending_ai_buf = true;
			} else {
				filter->read_buf_idx = dst_idx;
				filter->has_valid_mask = true;
				filter->pending_ai_buf = false;
			}
			filter->last_ai_run_ns = now_ns;
			filter->processed_frame_seq = cur_seq;
			filter->cuda_reset_count = 0;
		} else {
			if (id != S_FX_AIGS)
				obs_source_skip_video_filter(filter->context);
			return;
		}
	}

	/* 4. Draw final composite directly from native filter->render + AI mask/blur */
	if (filter->has_valid_mask) {
		draw_greenscreen_blur(filter, has_blur);
		filter->processed_frame = true;
	} else if (id != S_FX_AIGS) {
		obs_source_skip_video_filter(filter->context);
	}
}

static void nv_greenscreen_filter_render(void *data, gs_effect_t *effect)
{
	nvvfx_filter_render(data, effect, false);
}

static void nv_blur_filter_render(void *data, gs_effect_t *effect)
{
	nvvfx_filter_render(data, effect, true);
}

static enum gs_color_space nvvfx_filter_get_color_space(void *data, size_t count,
							const enum gs_color_space *preferred_spaces)
{
	const enum gs_color_space potential_spaces[] = {
		GS_CS_SRGB,
		GS_CS_SRGB_16F,
		GS_CS_709_EXTENDED,
	};

	struct nvvfx_data *const filter = data;
	const enum gs_color_space source_space = obs_source_get_color_space(
		obs_filter_get_target(filter->context), OBS_COUNTOF(potential_spaces), potential_spaces);

	enum gs_color_space space = source_space;
	for (size_t i = 0; i < count; ++i) {
		space = preferred_spaces[i];
		if (space == source_space)
			break;
	}

	return space;
}

static obs_properties_t *nvvfx_filter_properties(void *data)
{
	struct nvvfx_data *filter = (struct nvvfx_data *)data;
	obs_properties_t *props = obs_properties_create();
	if (!filter)
		return props;

	if (filter->filter_id != S_FX_AIGS) {
		obs_properties_add_float_slider(props, S_STRENGTH, TEXT_MODE_BLUR_STRENGTH, 0, 1, 0.05);
		if (filter->filter_id == S_FX_BG_BLUR) {
			obs_property_t *partial =
				obs_properties_add_int_slider(props, S_PROCESSING, TEXT_PROCESSING, 1, 4, 1);
			obs_property_set_long_description(partial, TEXT_PROCESSING_HINT);
		}
	} else {
		obs_property_t *mode =
			obs_properties_add_list(props, S_MODE, TEXT_MODE, OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
		obs_property_list_add_int(mode, TEXT_MODE_QUALITY, S_MODE_QUALITY);
		obs_property_list_add_int(mode, TEXT_MODE_PERF, S_MODE_PERF);
		obs_property_list_add_int(mode, TEXT_MODE_QUALITY_CHAIR, S_MODE_QUALITY_CHAIR);
		obs_property_list_add_int(mode, TEXT_MODE_PERF_CHAIR, S_MODE_PERF_CHAIR);
		obs_properties_add_float_slider(props, S_THRESHOLDFX, TEXT_MODE_THRESHOLD, 0, 1, 0.05);
		obs_property_t *partial = obs_properties_add_int_slider(props, S_PROCESSING, TEXT_PROCESSING, 1, 4, 1);
		obs_property_set_long_description(partial, TEXT_PROCESSING_HINT);
	}

	/* Decoupled AI processing resolution */
	obs_property_t *ai_res = obs_properties_add_list(props, S_AI_MAX_HEIGHT, TEXT_AI_RES, OBS_COMBO_TYPE_LIST,
							 OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(ai_res, TEXT_AI_RES_NATIVE, 0);
	obs_property_list_add_int(ai_res, TEXT_AI_RES_720, 720);
	obs_property_list_add_int(ai_res, TEXT_AI_RES_540, 540);
	obs_property_list_add_int(ai_res, TEXT_AI_RES_360, 360);
	obs_property_list_add_int(ai_res, TEXT_AI_RES_288, 288);
	obs_property_set_long_description(ai_res, TEXT_AI_RES_HINT);

	/* Max AI update rate cap */
	obs_property_t *max_fps = obs_properties_add_list(props, S_MAX_AI_FPS, TEXT_MAX_AI_FPS, OBS_COMBO_TYPE_LIST,
							  OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(max_fps, TEXT_MAX_AI_FPS_NATIVE, 0);
	obs_property_list_add_int(max_fps, TEXT_MAX_AI_FPS_30, 30);
	obs_property_list_add_int(max_fps, TEXT_MAX_AI_FPS_20, 20);
	obs_property_list_add_int(max_fps, TEXT_MAX_AI_FPS_15, 15);
	obs_property_set_long_description(max_fps, TEXT_MAX_AI_FPS_HINT);

	/* Idle VRAM teardown timeout */
	obs_property_t *idle_prop = obs_properties_add_list(props, S_IDLE_UNLOAD_SEC, TEXT_IDLE_UNLOAD,
							    OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(idle_prop, TEXT_IDLE_UNLOAD_NEVER, 0);
	obs_property_list_add_int(idle_prop, TEXT_IDLE_UNLOAD_15, 15);
	obs_property_list_add_int(idle_prop, TEXT_IDLE_UNLOAD_30, 30);
	obs_property_list_add_int(idle_prop, TEXT_IDLE_UNLOAD_60, 60);
	obs_property_set_long_description(idle_prop, TEXT_IDLE_UNLOAD_HINT);

	obs_properties_add_bool(props, S_ASYNC_DOUBLE_BUFFER,
				"Async Double-Buffer (Zero Render Thread Stall)");

	unsigned int version = get_lib_version();
	if (version && version < MIN_VFX_SDK_VERSION) {
		obs_property_t *warning = obs_properties_add_text(props, "deprecation", NULL, OBS_TEXT_INFO);
		obs_property_text_set_info_type(warning, OBS_TEXT_INFO_WARNING);
		obs_property_set_long_description(warning, TEXT_DEPRECATION);
	}

	return props;
}

static void nvvfx_filter_defaults(obs_data_t *settings)
{
	obs_data_set_default_int(settings, S_MODE, S_MODE_QUALITY);
	obs_data_set_default_double(settings, S_THRESHOLDFX, S_THRESHOLDFX_DEFAULT);
	obs_data_set_default_int(settings, S_PROCESSING, 1);
	obs_data_set_default_double(settings, S_STRENGTH, S_STRENGTH_DEFAULT);
	obs_data_set_default_int(settings, S_AI_MAX_HEIGHT, S_AI_MAX_HEIGHT_DEFAULT);
	obs_data_set_default_int(settings, S_MAX_AI_FPS, S_MAX_AI_FPS_DEFAULT);
	obs_data_set_default_int(settings, S_IDLE_UNLOAD_SEC, S_IDLE_UNLOAD_DEFAULT);
	obs_data_set_default_bool(settings, S_ASYNC_DOUBLE_BUFFER, true);
}

static bool nvvfx_file_exists(const char *sdk_path, const char *filename)
{
	char path[MAX_PATH];
	if (_snprintf_s(path, _countof(path), _TRUNCATE, "%s\\%s", sdk_path, filename) < 0)
		return false;
	DWORD attr = GetFileAttributesA(path);
	return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

/* Lightweight startup probe: checks SDK DLL existence & version without loading
 * CUDA or initializing a 150-300 MB CUDA primary context at OBS startup. */
bool load_nvidia_vfx(void)
{
	unsigned int version = get_lib_version();
	uint8_t major = (version >> 24) & 0xff;
	uint8_t minor = (version >> 16) & 0x00ff;
	uint8_t build = (version >> 8) & 0x0000ff;
	uint8_t revision = (version >> 0) & 0x000000ff;
	if (version) {
		blog(LOG_INFO, "[NVIDIA VIDEO FX]: NVIDIA VIDEO FX version: %i.%i.%i.%i", major, minor, build,
		     revision);
		if (version < MIN_VFX_SDK_VERSION) {
			blog(LOG_INFO,
			     "[NVIDIA VIDEO FX]: NVIDIA VIDEO Effects SDK is outdated. Please update both audio & video SDK.");
		}
	}

	char sdk_path[MAX_PATH];
	if (!nvvfx_get_sdk_path(sdk_path, _countof(sdk_path)) || !nvvfx_file_exists(sdk_path, "NVCVImage.dll") ||
	    !nvvfx_file_exists(sdk_path, "NVVideoEffects.dll")) {
		blog(LOG_INFO, "[NVIDIA VIDEO FX]: FX disabled, redistributable not found or could not be loaded.");
		return false;
	}

	if (version >= MIN_ARM_VFX_SDK_VERSION) {
		if (!nvvfx_file_exists(sdk_path, "nvVFXGreenScreen.dll") ||
		    !nvvfx_file_exists(sdk_path, "nvVFXBackgroundBlur.dll")) {
			blog(LOG_INFO, "[NVIDIA VIDEO FX]: FX disabled, required SDK component DLLs not found.");
			return false;
		}
	}

	nvvfx_load_mutex_initialized = (pthread_mutex_init(&nvvfx_load_mutex, NULL) == 0);
	if (!nvvfx_load_mutex_initialized) {
		blog(LOG_ERROR, "[NVIDIA VIDEO FX]: Failed to initialize loader mutex.");
		return false;
	}

	nvvfx_available = true;
	blog(LOG_INFO, "[NVIDIA VIDEO FX]: redistributable found (deferred CUDA initialization)");
	return true;
}

/* Thread-safe lazy loader: loads SDK DLLs, resolves symbols, probes GPU support,
 * and configures the global VFX logger once on first enabled+visible filter init. */
static bool ensure_nvvfx_loaded(void)
{
	if (os_atomic_load_bool(&nvvfx_loaded))
		return true;
	if (!nvvfx_available || !nvvfx_load_mutex_initialized)
		return false;

	pthread_mutex_lock(&nvvfx_load_mutex);
	if (nvvfx_load_attempted) {
		const bool loaded = os_atomic_load_bool(&nvvfx_loaded);
		pthread_mutex_unlock(&nvvfx_load_mutex);
		return loaded;
	}
	nvvfx_load_attempted = true;

	unsigned int version = get_lib_version();
	if (!load_nv_vfx_libs(version)) {
		blog(LOG_INFO, "[NVIDIA VIDEO FX]: FX disabled, redistributable not found or could not be loaded.");
		goto unload_everything;
	}

#define LOAD_SYM_FROM_LIB(sym, lib, dll)                                                                      \
	if (!(sym = (sym##_t)GetProcAddress(lib, #sym))) {                                                    \
		DWORD err = GetLastError();                                                                   \
		blog(LOG_ERROR, "[NVIDIA VIDEO FX]: Couldn't load " #sym " from " dll ": %lu (0x%lx)", err,  \
		     err);                                                                                    \
		goto unload_everything;                                                                       \
	}

#define LOAD_SYM(sym) LOAD_SYM_FROM_LIB(sym, nv_videofx, "NVVideoEffects.dll")
	LOAD_SYM(NvVFX_GetVersion);
	LOAD_SYM(NvVFX_CreateEffect);
	LOAD_SYM(NvVFX_DestroyEffect);
	LOAD_SYM(NvVFX_SetU32);
	LOAD_SYM(NvVFX_SetS32);
	LOAD_SYM(NvVFX_SetF32);
	LOAD_SYM(NvVFX_SetF64);
	LOAD_SYM(NvVFX_SetU64);
	LOAD_SYM(NvVFX_SetObject);
	LOAD_SYM(NvVFX_SetCudaStream);
	LOAD_SYM(NvVFX_SetImage);
	LOAD_SYM(NvVFX_SetString);
	LOAD_SYM(NvVFX_GetU32);
	LOAD_SYM(NvVFX_GetS32);
	LOAD_SYM(NvVFX_GetF32);
	LOAD_SYM(NvVFX_GetF64);
	LOAD_SYM(NvVFX_GetU64);
	LOAD_SYM(NvVFX_GetObject);
	LOAD_SYM(NvVFX_GetCudaStream);
	LOAD_SYM(NvVFX_GetImage);
	LOAD_SYM(NvVFX_GetString);
	LOAD_SYM(NvVFX_Run);
	LOAD_SYM(NvVFX_Load);
	LOAD_SYM(NvVFX_CudaStreamCreate);
	LOAD_SYM(NvVFX_CudaStreamDestroy);
	LOAD_SYM(NvVFX_SetStateObjectHandleArray);
	LOAD_SYM(NvVFX_AllocateState);
	LOAD_SYM(NvVFX_DeallocateState);
	LOAD_SYM(NvVFX_ResetState);
	LOAD_SYM(NvVFX_ConfigureLogger);
#undef LOAD_SYM

#define LOAD_SYM(sym) LOAD_SYM_FROM_LIB(sym, nv_cvimage, "NVCVImage.dll")
	LOAD_SYM(NvCV_GetErrorStringFromCode);
	LOAD_SYM(NvCVImage_Init);
	LOAD_SYM(NvCVImage_Alloc);
	LOAD_SYM(NvCVImage_Realloc);
	LOAD_SYM(NvCVImage_Create);
	LOAD_SYM(NvCVImage_Destroy);
	LOAD_SYM(NvCVImage_Transfer);
	LOAD_SYM(NvCVImage_MapResource);
	LOAD_SYM(NvCVImage_UnmapResource);
	LOAD_SYM(NvCVImage_InitFromD3D11Texture);
#undef LOAD_SYM
#undef LOAD_SYM_FROM_LIB

	NvCV_Status err;
	NvVFX_Handle h = NULL;

	/* Probe GPU support once on first active filter use */
	err = NvVFX_CreateEffect(NVVFX_FX_GREEN_SCREEN, &h);
	if (err != NVCV_SUCCESS) {
		if (err == NVCV_ERR_UNSUPPORTEDGPU) {
			blog(LOG_INFO, "[NVIDIA VIDEO FX]: disabled, unsupported GPU");
		} else {
			blog(LOG_ERROR, "[NVIDIA VIDEO FX]: disabled, error %i", err);
		}
		goto unload_everything;
	}
	NvVFX_DestroyEffect(h);

	/* Configure global SDK logger once per module lifetime */
	if (version >= MIN_VFX_LOGGER_VERSION && NvVFX_ConfigureLogger)
		NvVFX_ConfigureLogger(NVCV_LOG_ERROR, NULL, &nvvfx_logger_callback, NULL);

	os_atomic_set_bool(&nvvfx_loaded, true);
	blog(LOG_INFO, "[NVIDIA VIDEO FX]: enabled");
	pthread_mutex_unlock(&nvvfx_load_mutex);
	return true;

unload_everything:
	os_atomic_set_bool(&nvvfx_loaded, false);
	blog(LOG_INFO, "[NVIDIA VIDEO FX]: disabled, redistributable not found or unsupported");
	release_vfx_lib();
	pthread_mutex_unlock(&nvvfx_load_mutex);
	return false;
}

void unload_nvidia_vfx(void)
{
	os_atomic_set_bool(&nvvfx_loaded, false);
	nvvfx_load_attempted = false;
	nvvfx_available = false;

	release_vfx_lib();

	if (nvvfx_load_mutex_initialized) {
		pthread_mutex_destroy(&nvvfx_load_mutex);
		nvvfx_load_mutex_initialized = false;
	}
}

struct obs_source_info nvidia_greenscreen_filter_info = {
	.id = "nv_greenscreen_filter",
	.type = OBS_SOURCE_TYPE_FILTER,
	.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_SRGB,
	.get_name = nv_greenscreen_filter_name,
	.create = nv_greenscreen_filter_create,
	.destroy = nvvfx_filter_destroy,
	.get_defaults = nvvfx_filter_defaults,
	.get_properties = nvvfx_filter_properties,
	.update = nvvfx_filter_update,
	.activate = nvvfx_filter_activate,
	.deactivate = nvvfx_filter_deactivate,
	.show = nvvfx_filter_show,
	.hide = nvvfx_filter_hide,
	.filter_video = nvvfx_filter_video,
	.video_render = nv_greenscreen_filter_render,
	.video_tick = nvvfx_filter_tick,
	.video_get_color_space = nvvfx_filter_get_color_space,
};

struct obs_source_info nvidia_blur_filter_info = {
	.id = "nv_blur_filter",
	.type = OBS_SOURCE_TYPE_FILTER,
	.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_SRGB,
	.get_name = nv_blur_filter_name,
	.create = nv_blur_filter_create,
	.destroy = nvvfx_filter_destroy,
	.get_defaults = nvvfx_filter_defaults,
	.get_properties = nvvfx_filter_properties,
	.update = nvvfx_filter_update,
	.activate = nvvfx_filter_activate,
	.deactivate = nvvfx_filter_deactivate,
	.show = nvvfx_filter_show,
	.hide = nvvfx_filter_hide,
	.filter_video = nvvfx_filter_video,
	.video_render = nv_blur_filter_render,
	.video_tick = nvvfx_filter_tick,
	.video_get_color_space = nvvfx_filter_get_color_space,
};

struct obs_source_info nvidia_background_blur_filter_info = {
	.id = "nv_background_blur_filter",
	.type = OBS_SOURCE_TYPE_FILTER,
	.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_SRGB,
	.get_name = nv_background_blur_filter_name,
	.create = nv_background_blur_filter_create,
	.destroy = nvvfx_filter_destroy,
	.get_defaults = nvvfx_filter_defaults,
	.get_properties = nvvfx_filter_properties,
	.update = nvvfx_filter_update,
	.activate = nvvfx_filter_activate,
	.deactivate = nvvfx_filter_deactivate,
	.show = nvvfx_filter_show,
	.hide = nvvfx_filter_hide,
	.filter_video = nvvfx_filter_video,
	.video_render = nv_blur_filter_render,
	.video_tick = nvvfx_filter_tick,
	.video_get_color_space = nvvfx_filter_get_color_space,
};
