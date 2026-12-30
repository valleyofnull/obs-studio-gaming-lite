#include "nvenc-internal.h"
#include "nvenc-helpers.h"

/*
 * NVENC implementation using Direct3D 11 context and textures
 */

/* ------------------------------------------------------------------------- */
/* D3D11 Context/Device management                                           */

static HANDLE get_lib(struct nvenc_data *enc, const char *lib)
{
	HMODULE mod = GetModuleHandleA(lib);
	if (mod)
		return mod;

	mod = LoadLibraryA(lib);
	if (!mod)
		error("Failed to load %s", lib);
	return mod;
}

typedef HRESULT(WINAPI *CREATEDXGIFACTORY1PROC)(REFIID, void **);

static bool get_obs_adapter_luid(LUID *luid_out)
{
	bool found = false;

	obs_enter_graphics();
	if (gs_get_device_type() == GS_DEVICE_DIRECT3D_11) {
		ID3D11Device *obs_dev = (ID3D11Device *)gs_get_device_obj();
		if (obs_dev) {
			IDXGIDevice *dxgi_dev = NULL;
			if (SUCCEEDED(obs_dev->lpVtbl->QueryInterface(obs_dev, &IID_IDXGIDevice, (void **)&dxgi_dev)) &&
			    dxgi_dev) {
				IDXGIAdapter *obs_adapter = NULL;
				if (SUCCEEDED(dxgi_dev->lpVtbl->GetAdapter(dxgi_dev, &obs_adapter)) && obs_adapter) {
					DXGI_ADAPTER_DESC desc;
					if (SUCCEEDED(obs_adapter->lpVtbl->GetDesc(obs_adapter, &desc))) {
						*luid_out = desc.AdapterLuid;
						found = true;
					}
					obs_adapter->lpVtbl->Release(obs_adapter);
				}
				dxgi_dev->lpVtbl->Release(dxgi_dev);
			}
		}
	}
	obs_leave_graphics();

	return found;
}

/* ------------------------------------------------------------------------- */
/* Shared D3D11 Device Pool (1 shared ID3D11Device per GPU LUID)             */
/* Avoids spawning 2-5 separate WDDM devices in Enhanced Broadcasting /      */
/* simultaneous Stream + Recording setups.                                   */

#define MAX_SHARED_NVENC_DEVICES 8

struct shared_nvenc_d3d11 {
	LUID luid;
	bool has_luid;
	ID3D11Device *device;
	ID3D11DeviceContext *context;
	CRITICAL_SECTION ctx_lock;
	uint32_t refcount;
};

static INIT_ONCE g_nvenc_pool_once = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION g_nvenc_pool_lock;
static struct shared_nvenc_d3d11 g_nvenc_pool[MAX_SHARED_NVENC_DEVICES];

static BOOL CALLBACK init_nvenc_pool_lock_cb(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
	UNUSED_PARAMETER(once);
	UNUSED_PARAMETER(param);
	UNUSED_PARAMETER(ctx);
	InitializeCriticalSection(&g_nvenc_pool_lock);
	return TRUE;
}

static inline void lock_nvenc_pool(void)
{
	InitOnceExecuteOnce(&g_nvenc_pool_once, init_nvenc_pool_lock_cb, NULL, NULL);
	EnterCriticalSection(&g_nvenc_pool_lock);
}

static inline void unlock_nvenc_pool(void)
{
	LeaveCriticalSection(&g_nvenc_pool_lock);
}

static inline bool luid_equal(LUID a, LUID b)
{
	return a.LowPart == b.LowPart && a.HighPart == b.HighPart;
}

bool d3d11_init(struct nvenc_data *enc, obs_data_t *settings)
{
	HMODULE dxgi = get_lib(enc, "DXGI.dll");
	HMODULE d3d11 = get_lib(enc, "D3D11.dll");
	CREATEDXGIFACTORY1PROC create_dxgi;
	PFN_D3D11_CREATE_DEVICE create_device;
	IDXGIFactory1 *factory;
	IDXGIAdapter *adapter = NULL;
	ID3D11Device *device = NULL;
	ID3D11DeviceContext *context = NULL;
	LUID obs_luid = {0, 0};
	bool has_obs_luid;
	HRESULT hr;

	UNUSED_PARAMETER(settings);

	if (!dxgi || !d3d11) {
		return false;
	}

	has_obs_luid = get_obs_adapter_luid(&obs_luid);

	/* 1. Try reusing an existing healthy shared D3D11 device on the same GPU LUID */
	lock_nvenc_pool();
	for (size_t i = 0; i < MAX_SHARED_NVENC_DEVICES; i++) {
		struct shared_nvenc_d3d11 *slot = &g_nvenc_pool[i];
		if (slot->refcount > 0 && slot->device && slot->context && slot->has_luid == has_obs_luid &&
		    (!has_obs_luid || luid_equal(slot->luid, obs_luid))) {
			if (slot->device->lpVtbl->GetDeviceRemovedReason(slot->device) == S_OK) {
				slot->refcount++;
				slot->device->lpVtbl->AddRef(slot->device);
				slot->context->lpVtbl->AddRef(slot->context);
				enc->shared_dev = slot;
				enc->device = slot->device;
				enc->context = slot->context;
				info("Reusing shared NVENC D3D11 device (active sessions on GPU: %u)", slot->refcount);
				unlock_nvenc_pool();
				return true;
			}
		}
	}
	unlock_nvenc_pool();

	/* 2. Create a new D3D11 device matched to OBS's adapter LUID */
	create_dxgi = (CREATEDXGIFACTORY1PROC)GetProcAddress(dxgi, "CreateDXGIFactory1");
	create_device = (PFN_D3D11_CREATE_DEVICE)GetProcAddress(d3d11, "D3D11CreateDevice");

	if (!create_dxgi || !create_device) {
		error("Failed to load D3D11/DXGI procedures");
		return false;
	}

	hr = create_dxgi(&IID_IDXGIFactory1, &factory);
	if (FAILED(hr)) {
		error_hr("CreateDXGIFactory1 failed");
		return false;
	}

	if (has_obs_luid) {
		IDXGIAdapter1 *adapter1 = NULL;
		for (UINT i = 0; factory->lpVtbl->EnumAdapters1(factory, i, &adapter1) != DXGI_ERROR_NOT_FOUND; i++) {
			DXGI_ADAPTER_DESC1 desc1;
			if (SUCCEEDED(adapter1->lpVtbl->GetDesc1(adapter1, &desc1)) &&
			    luid_equal(desc1.AdapterLuid, obs_luid)) {
				adapter = (IDXGIAdapter *)adapter1;
				break;
			}
			adapter1->lpVtbl->Release(adapter1);
			adapter1 = NULL;
		}
	}

	if (!adapter) {
		hr = factory->lpVtbl->EnumAdapters(factory, 0, &adapter);
		if (FAILED(hr)) {
			factory->lpVtbl->Release(factory);
			error_hr("EnumAdapters failed");
			return false;
		}
	}

	factory->lpVtbl->Release(factory);

	hr = create_device(adapter, D3D_DRIVER_TYPE_UNKNOWN, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &device, NULL,
			   &context);
	adapter->lpVtbl->Release(adapter);
	if (FAILED(hr)) {
		error_hr("D3D11CreateDevice failed");
		return false;
	}

	/* Enable D3D11 multithread protection (required when sharing 1 device across NVENC sessions) */
	{
		ID3D11Multithread *mt = NULL;
		if (SUCCEEDED(device->lpVtbl->QueryInterface(device, &IID_ID3D11Multithread, (void **)&mt)) && mt) {
			mt->lpVtbl->SetMultithreadProtected(mt, TRUE);
			mt->lpVtbl->Release(mt);
		}
	}

	{
		IDXGIDevice1 *dxgi_dev1 = NULL;
		if (SUCCEEDED(device->lpVtbl->QueryInterface(device, &IID_IDXGIDevice1, (void **)&dxgi_dev1)) &&
		    dxgi_dev1) {
			HRESULT prio_hr = dxgi_dev1->lpVtbl->SetGPUThreadPriority(dxgi_dev1, 1);
			if (FAILED(prio_hr) && prio_hr != E_ACCESSDENIED) {
				debug("SetGPUThreadPriority failed: 0x%08lX", (unsigned long)prio_hr);
			}
			dxgi_dev1->lpVtbl->SetMaximumFrameLatency(dxgi_dev1, 1);
			dxgi_dev1->lpVtbl->Release(dxgi_dev1);
		}
	}

	/* 3. Publish in shared pool (handling race if another thread created one concurrently) */
	lock_nvenc_pool();
	struct shared_nvenc_d3d11 *free_slot = NULL;
	for (size_t i = 0; i < MAX_SHARED_NVENC_DEVICES; i++) {
		struct shared_nvenc_d3d11 *slot = &g_nvenc_pool[i];
		if (slot->refcount > 0 && slot->device && slot->context && slot->has_luid == has_obs_luid &&
		    (!has_obs_luid || luid_equal(slot->luid, obs_luid)) &&
		    slot->device->lpVtbl->GetDeviceRemovedReason(slot->device) == S_OK) {
			slot->refcount++;
			slot->device->lpVtbl->AddRef(slot->device);
			slot->context->lpVtbl->AddRef(slot->context);
			enc->shared_dev = slot;
			enc->device = slot->device;
			enc->context = slot->context;
			unlock_nvenc_pool();
			context->lpVtbl->Release(context);
			device->lpVtbl->Release(device);
			return true;
		}
		if (slot->refcount == 0 && !free_slot) {
			free_slot = slot;
		}
	}

	if (free_slot) {
		free_slot->luid = obs_luid;
		free_slot->has_luid = has_obs_luid;
		free_slot->device = device;
		free_slot->context = context;
		InitializeCriticalSection(&free_slot->ctx_lock);
		free_slot->refcount = 1;
		/* Pool holds 1 ref; enc holds 1 ref */
		device->lpVtbl->AddRef(device);
		context->lpVtbl->AddRef(context);
		enc->shared_dev = free_slot;
	}
	unlock_nvenc_pool();

	enc->device = device;
	enc->context = context;
	return true;
}

void d3d11_free(struct nvenc_data *enc)
{
	for (size_t i = 0; i < enc->input_textures.num; i++) {
		ID3D11Texture2D *tex = enc->input_textures.array[i].tex;
		IDXGIKeyedMutex *km = enc->input_textures.array[i].km;
		tex->lpVtbl->Release(tex);
		km->lpVtbl->Release(km);
	}
	if (enc->context) {
		enc->context->lpVtbl->Release(enc->context);
		enc->context = NULL;
	}
	if (enc->device) {
		enc->device->lpVtbl->Release(enc->device);
		enc->device = NULL;
	}
	if (enc->shared_dev) {
		ID3D11Device *pool_dev = NULL;
		ID3D11DeviceContext *pool_ctx = NULL;
		lock_nvenc_pool();
		if (enc->shared_dev->refcount > 0 && --enc->shared_dev->refcount == 0) {
			pool_dev = enc->shared_dev->device;
			pool_ctx = enc->shared_dev->context;
			enc->shared_dev->device = NULL;
			enc->shared_dev->context = NULL;
			DeleteCriticalSection(&enc->shared_dev->ctx_lock);
		}
		unlock_nvenc_pool();
		if (pool_ctx) {
			pool_ctx->lpVtbl->Release(pool_ctx);
		}
		if (pool_dev) {
			pool_dev->lpVtbl->Release(pool_dev);
		}
		enc->shared_dev = NULL;
	}
}

/* ------------------------------------------------------------------------- */
/* D3D11 Surface management                                                  */

static bool d3d11_texture_init(struct nvenc_data *enc, struct nv_texture *nvtex)
{
	const bool p010 = obs_encoder_video_tex_active(enc->encoder, VIDEO_FORMAT_P010);

	D3D11_TEXTURE2D_DESC desc = {0};
	desc.Width = enc->cx;
	desc.Height = enc->cy;
	desc.MipLevels = 1;
	desc.ArraySize = 1;
	desc.Format = p010 ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
	desc.SampleDesc.Count = 1;
	desc.BindFlags = D3D11_BIND_RENDER_TARGET;

	ID3D11Device *const device = enc->device;
	ID3D11Texture2D *tex;
	HRESULT hr = device->lpVtbl->CreateTexture2D(device, &desc, NULL, &tex);
	if (FAILED(hr)) {
		error_hr("Failed to create texture");
		return false;
	}

	tex->lpVtbl->SetEvictionPriority(tex, DXGI_RESOURCE_PRIORITY_MAXIMUM);

	NV_ENC_REGISTER_RESOURCE res = {NV_ENC_REGISTER_RESOURCE_VER};
	res.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
	res.resourceToRegister = tex;
	res.width = enc->cx;
	res.height = enc->cy;
	res.bufferFormat = p010 ? NV_ENC_BUFFER_FORMAT_YUV420_10BIT : NV_ENC_BUFFER_FORMAT_NV12;

	if (NV_FAILED(nv.nvEncRegisterResource(enc->session, &res))) {
		tex->lpVtbl->Release(tex);
		return false;
	}

	nvtex->res = res.registeredResource;
	nvtex->tex = tex;
	nvtex->mapped_res = NULL;
	return true;
}

bool d3d11_init_textures(struct nvenc_data *enc)
{
	//blog(LOG_DEBUG, "buf count: %d", enc->buf_count);
	da_reserve(enc->textures, enc->buf_count);
	for (uint32_t i = 0; i < enc->buf_count; i++) {
		struct nv_texture texture;
		if (!d3d11_texture_init(enc, &texture)) {
			return false;
		}

		da_push_back(enc->textures, &texture);
	}

	return true;
}

static void d3d11_texture_free(struct nvenc_data *enc, struct nv_texture *nvtex)
{

	if (nvtex->res) {
		if (nvtex->mapped_res) {
			nv.nvEncUnmapInputResource(enc->session, nvtex->mapped_res);
		}
		nv.nvEncUnregisterResource(enc->session, nvtex->res);
		nvtex->tex->lpVtbl->Release(nvtex->tex);
	}
}

void d3d11_free_textures(struct nvenc_data *enc)
{
	for (size_t i = 0; i < enc->textures.num; i++) {
		d3d11_texture_free(enc, &enc->textures.array[i]);
	}
}

/* ------------------------------------------------------------------------- */
/* Actual encoding stuff                                                     */

static ID3D11Texture2D *get_tex_from_handle(struct nvenc_data *enc, uint32_t handle, IDXGIKeyedMutex **km_out)
{
	ID3D11Device *device = enc->device;
	IDXGIKeyedMutex *km;
	ID3D11Texture2D *input_tex;
	HRESULT hr;

	for (size_t i = 0; i < enc->input_textures.num; i++) {
		struct handle_tex *ht = &enc->input_textures.array[i];
		if (ht->handle == handle) {
			*km_out = ht->km;
			return ht->tex;
		}
	}

	hr = device->lpVtbl->OpenSharedResource(device, (HANDLE)(uintptr_t)handle, &IID_ID3D11Texture2D, &input_tex);
	if (FAILED(hr)) {
		error_hr("OpenSharedResource failed");
		return NULL;
	}

	hr = input_tex->lpVtbl->QueryInterface(input_tex, &IID_IDXGIKeyedMutex, &km);
	if (FAILED(hr)) {
		error_hr("QueryInterface(IDXGIKeyedMutex) failed");
		input_tex->lpVtbl->Release(input_tex);
		return NULL;
	}

	input_tex->lpVtbl->SetEvictionPriority(input_tex, DXGI_RESOURCE_PRIORITY_MAXIMUM);

	*km_out = km;

	struct handle_tex new_ht = {handle, input_tex, km};
	da_push_back(enc->input_textures, &new_ht);
	return input_tex;
}

bool d3d11_encode(void *data, struct encoder_texture *texture, int64_t pts, uint64_t lock_key, uint64_t *next_key,
		  struct encoder_packet *packet, bool *received_packet)
{
	struct nvenc_data *enc = data;
	ID3D11DeviceContext *context = enc->context;
	ID3D11Texture2D *input_tex;
	ID3D11Texture2D *output_tex;
	IDXGIKeyedMutex *km;
	struct nv_texture *nvtex;
	struct nv_bitstream *bs;

	if (texture->handle == GS_INVALID_HANDLE) {
		error("Encode failed: bad texture handle");
		*next_key = lock_key;
		return false;
	}

	bs = &enc->bitstreams.array[enc->next_bitstream];
	nvtex = &enc->textures.array[enc->next_bitstream];

	input_tex = get_tex_from_handle(enc, texture->handle, &km);
	output_tex = nvtex->tex;

	if (!input_tex) {
		*next_key = lock_key;
		return false;
	}

	deque_push_back(&enc->dts_list, &pts, sizeof(pts));

	/* ------------------------------------ */
	/* copy to output tex                   */

	if (enc->shared_dev) {
		EnterCriticalSection(&enc->shared_dev->ctx_lock);
	}

	km->lpVtbl->AcquireSync(km, lock_key, INFINITE);

	context->lpVtbl->CopyResource(context, (ID3D11Resource *)output_tex, (ID3D11Resource *)input_tex);

	km->lpVtbl->ReleaseSync(km, *next_key);

	if (enc->shared_dev) {
		LeaveCriticalSection(&enc->shared_dev->ctx_lock);
	}

	/* ------------------------------------ */
	/* map output tex so nvenc can use it   */

	NV_ENC_MAP_INPUT_RESOURCE map = {NV_ENC_MAP_INPUT_RESOURCE_VER};
	map.registeredResource = nvtex->res;
	if (NV_FAILED(nv.nvEncMapInputResource(enc->session, &map))) {
		return false;
	}

	nvtex->mapped_res = map.mappedResource;

	/* ------------------------------------ */
	/* do actual encode call                */

	return nvenc_encode_base(enc, bs, nvtex->mapped_res, pts, packet, received_packet);
}
