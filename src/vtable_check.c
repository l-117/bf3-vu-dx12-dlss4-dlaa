#define CINTERFACE
#define COBJMACROS
#include <windows.h>
#include <stddef.h>
#include <dxgi1_2.h>
#include <d3d11.h>

typedef char chk_fac_enum   [(offsetof(IDXGIFactory1Vtbl, EnumAdapters)          ==  7 * sizeof(void*)) ? 1 : -1];
typedef char chk_fac_sc     [(offsetof(IDXGIFactory1Vtbl, CreateSwapChain)       == 10 * sizeof(void*)) ? 1 : -1];
typedef char chk_fac_enum1  [(offsetof(IDXGIFactory1Vtbl, EnumAdapters1)         == 12 * sizeof(void*)) ? 1 : -1];
typedef char chk_fac2_hwnd  [(offsetof(IDXGIFactory2Vtbl, CreateSwapChainForHwnd)== 15 * sizeof(void*)) ? 1 : -1];

typedef char chk_adp_out    [(offsetof(IDXGIAdapter1Vtbl, EnumOutputs)           ==  7 * sizeof(void*)) ? 1 : -1];

typedef char chk_out_desc   [(offsetof(IDXGIOutputVtbl,   GetDesc)                ==  7 * sizeof(void*)) ? 1 : -1];
typedef char chk_out_modes  [(offsetof(IDXGIOutputVtbl,   GetDisplayModeList)     ==  8 * sizeof(void*)) ? 1 : -1];
typedef char chk_out_match  [(offsetof(IDXGIOutputVtbl,   FindClosestMatchingMode)==  9 * sizeof(void*)) ? 1 : -1];

typedef char chk_sc_rel     [(offsetof(IDXGISwapChainVtbl, Release)              ==  2 * sizeof(void*)) ? 1 : -1];
typedef char chk_sc_pres    [(offsetof(IDXGISwapChainVtbl, Present)              ==  8 * sizeof(void*)) ? 1 : -1];
typedef char chk_sc_buf     [(offsetof(IDXGISwapChainVtbl, GetBuffer)            ==  9 * sizeof(void*)) ? 1 : -1];
typedef char chk_sc_setfs   [(offsetof(IDXGISwapChainVtbl, SetFullscreenState)   == 10 * sizeof(void*)) ? 1 : -1];
typedef char chk_sc_getfs   [(offsetof(IDXGISwapChainVtbl, GetFullscreenState)   == 11 * sizeof(void*)) ? 1 : -1];
typedef char chk_sc_desc    [(offsetof(IDXGISwapChainVtbl, GetDesc)              == 12 * sizeof(void*)) ? 1 : -1];
typedef char chk_sc_resbuf  [(offsetof(IDXGISwapChainVtbl, ResizeBuffers)        == 13 * sizeof(void*)) ? 1 : -1];
typedef char chk_sc_restgt  [(offsetof(IDXGISwapChainVtbl, ResizeTarget)         == 14 * sizeof(void*)) ? 1 : -1];

typedef char chk_dev_rtv    [(offsetof(ID3D11DeviceVtbl,  CreateRenderTargetView)==  9 * sizeof(void*)) ? 1 : -1];
typedef char chk_dev_defctx [(offsetof(ID3D11DeviceVtbl,  CreateDeferredContext) == 27 * sizeof(void*)) ? 1 : -1];

typedef char chk_ctx_omrt   [(offsetof(ID3D11DeviceContextVtbl, OMSetRenderTargets)                         == 33 * sizeof(void*)) ? 1 : -1];
typedef char chk_ctx_omuav  [(offsetof(ID3D11DeviceContextVtbl, OMSetRenderTargetsAndUnorderedAccessViews)  == 34 * sizeof(void*)) ? 1 : -1];
typedef char chk_ctx_rsvp   [(offsetof(ID3D11DeviceContextVtbl, RSSetViewports)                             == 44 * sizeof(void*)) ? 1 : -1];

int VerifyVtableOffsets(void) { return 0; }
