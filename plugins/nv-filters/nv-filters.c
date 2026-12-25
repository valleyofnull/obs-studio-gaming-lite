#include <obs-module.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <dxgi.h>
#include <d3d11.h>
#endif

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("nv-filters", "en-US")
MODULE_EXPORT const char *obs_module_description(void)
{
	return "NVIDIA filters";
}

#ifdef LIBNVAFX_ENABLED
extern struct obs_source_info nvidia_audiofx_filter;
extern bool load_nvidia_afx(void);
extern void unload_nvidia_afx(void);
#endif
#ifdef LIBNVVFX_ENABLED
extern struct obs_source_info nvidia_greenscreen_filter_info;
extern struct obs_source_info nvidia_blur_filter_info;
extern struct obs_source_info nvidia_background_blur_filter_info;
extern bool load_nvidia_vfx(void);
extern void unload_nvidia_vfx(void);
#endif

#if defined(_WIN32) && (defined(LIBNVAFX_ENABLED) || defined(LIBNVVFX_ENABLED))
#define NVIDIA_PCI_VENDOR_ID 0x10DEu

static const GUID nv_IID_IDXGIDevice = {0x54ec77fa, 0x1377, 0x44e6, {0x8c, 0x32, 0x88, 0xfd, 0x5f, 0x44, 0xc8, 0x4c}};
#ifdef LIBNVAFX_ENABLED
static const GUID nv_IID_IDXGIFactory1 = {
	0x770aae78, 0xf26f, 0x4dba, {0xa8, 0x29, 0x25, 0x3c, 0x83, 0xd1, 0xb3, 0x87}};
#endif

/* Must be called while holding the OBS graphics context on a D3D11 device. */
static bool is_d3d11_device_nvidia(void)
{
	ID3D11Device *d3d_dev = (ID3D11Device *)gs_get_device_obj();
	if (!d3d_dev)
		return false;

	bool is_nvidia = false;
	IDXGIDevice *dxgi_dev = NULL;
	if (SUCCEEDED(d3d_dev->lpVtbl->QueryInterface(d3d_dev, &nv_IID_IDXGIDevice, (void **)&dxgi_dev)) && dxgi_dev) {
		IDXGIAdapter *adapter = NULL;
		if (SUCCEEDED(dxgi_dev->lpVtbl->GetAdapter(dxgi_dev, &adapter)) && adapter) {
			DXGI_ADAPTER_DESC desc;
			if (SUCCEEDED(adapter->lpVtbl->GetDesc(adapter, &desc)))
				is_nvidia = (desc.VendorId == NVIDIA_PCI_VENDOR_ID);
			adapter->lpVtbl->Release(adapter);
		}
		dxgi_dev->lpVtbl->Release(dxgi_dev);
	}
	return is_nvidia;
}

#ifdef LIBNVAFX_ENABLED
typedef HRESULT(WINAPI *CreateDXGIFactory1_t)(REFIID riid, void **ppFactory);

static bool has_any_nvidia_gpu(void)
{
	HMODULE dxgi_mod = LoadLibraryA("dxgi.dll");
	if (!dxgi_mod)
		return false;

	bool found = false;
	CreateDXGIFactory1_t create_factory = (CreateDXGIFactory1_t)GetProcAddress(dxgi_mod, "CreateDXGIFactory1");
	if (create_factory) {
		IDXGIFactory1 *factory = NULL;
		if (SUCCEEDED(create_factory(&nv_IID_IDXGIFactory1, (void **)&factory)) && factory) {
			IDXGIAdapter1 *adapter = NULL;
			for (UINT idx = 0;
			     !found && factory->lpVtbl->EnumAdapters1(factory, idx, &adapter) != DXGI_ERROR_NOT_FOUND;
			     idx++) {
				if (adapter) {
					DXGI_ADAPTER_DESC1 desc;
					if (SUCCEEDED(adapter->lpVtbl->GetDesc1(adapter, &desc))) {
						if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0 &&
						    desc.VendorId == NVIDIA_PCI_VENDOR_ID) {
							found = true;
						}
					}
					adapter->lpVtbl->Release(adapter);
					adapter = NULL;
				}
			}
			factory->lpVtbl->Release(factory);
		}
	}

	FreeLibrary(dxgi_mod);
	return found;
}
#endif
#endif

bool obs_module_load(void)
{
#if defined(_WIN32) && (defined(LIBNVAFX_ENABLED) || defined(LIBNVVFX_ENABLED))
	obs_enter_graphics();
	const bool direct3d = gs_get_device_type() == GS_DEVICE_DIRECT3D_11;
	const bool d3d11_nvidia = direct3d ? is_d3d11_device_nvidia() : false;
	obs_leave_graphics();

#ifdef LIBNVAFX_ENABLED
	if ((d3d11_nvidia || has_any_nvidia_gpu()) && load_nvidia_afx())
		obs_register_source(&nvidia_audiofx_filter);
#endif
#ifdef LIBNVVFX_ENABLED
	if (direct3d && d3d11_nvidia && load_nvidia_vfx()) {
		obs_register_source(&nvidia_greenscreen_filter_info);
		obs_register_source(&nvidia_blur_filter_info);
		obs_register_source(&nvidia_background_blur_filter_info);
	}
#endif
#endif
	return true;
}

void obs_module_unload(void)
{
#ifdef LIBNVAFX_ENABLED
	unload_nvidia_afx();
#endif
#ifdef LIBNVVFX_ENABLED
	unload_nvidia_vfx();
#endif
}
