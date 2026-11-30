#include "stdafx.h"

#if defined(SUPPORT_DX) && defined(SUPPORT_DX11)

#include "dx11depthcapture.h"

#include "depth_common.h"

#include "../Misc/Config.h"

#include <MinHook.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <cmath>

// Defined in dx11compositor.cpp
ID3DBlob* d3d_compile_shader(const char* hlsl, const char* entrypoint, const char* target);

int DX11DepthCapture::internalCalls = 0;

static DX11DepthCapture* g_capture = nullptr;
void RecheckDepthHooks(DX11DepthCapture* cap);

// ---------------------------------------------------------------------------------------------------------------------
// Formats

static bool DepthFormats(DXGI_FORMAT f, DXGI_FORMAT& typeless, DXGI_FORMAT& srv)
{
	switch (f) {
	case DXGI_FORMAT_D32_FLOAT:
	case DXGI_FORMAT_R32_TYPELESS:
	case DXGI_FORMAT_R32_FLOAT:
		typeless = DXGI_FORMAT_R32_TYPELESS;
		srv = DXGI_FORMAT_R32_FLOAT;
		return true;
	case DXGI_FORMAT_D24_UNORM_S8_UINT:
	case DXGI_FORMAT_R24G8_TYPELESS:
	case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
		typeless = DXGI_FORMAT_R24G8_TYPELESS;
		srv = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
		return true;
	case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
	case DXGI_FORMAT_R32G8X24_TYPELESS:
	case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
		typeless = DXGI_FORMAT_R32G8X24_TYPELESS;
		srv = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
		return true;
	case DXGI_FORMAT_D16_UNORM:
	case DXGI_FORMAT_R16_TYPELESS:
	case DXGI_FORMAT_R16_UNORM:
		typeless = DXGI_FORMAT_R16_TYPELESS;
		srv = DXGI_FORMAT_R16_UNORM;
		return true;
	default:
		return false;
	}
}

// ---------------------------------------------------------------------------------------------------------------------
// Hooks

namespace {
// ID3D11DeviceContext vtable indices
enum {
	VT_DrawIndexed = 12,
	VT_Draw = 13,
	VT_DrawIndexedInstanced = 20,
	VT_DrawInstanced = 21,
	VT_OMSetRenderTargets = 33,
	VT_OMSetRenderTargetsAndUnorderedAccessViews = 34,
	VT_DrawAuto = 38,
	VT_DrawIndexedInstancedIndirect = 39,
	VT_DrawInstancedIndirect = 40,
	VT_CopySubresourceRegion = 46,
	VT_CopyResource = 47,
	VT_ClearDepthStencilView = 53,
	VT_ResolveSubresource = 57,
};

typedef void(STDMETHODCALLTYPE* PFN_DrawIndexed)(ID3D11DeviceContext*, UINT, UINT, INT);
typedef void(STDMETHODCALLTYPE* PFN_Draw)(ID3D11DeviceContext*, UINT, UINT);
typedef void(STDMETHODCALLTYPE* PFN_DrawIndexedInstanced)(ID3D11DeviceContext*, UINT, UINT, UINT, INT, UINT);
typedef void(STDMETHODCALLTYPE* PFN_DrawInstanced)(ID3D11DeviceContext*, UINT, UINT, UINT, UINT);
typedef void(STDMETHODCALLTYPE* PFN_OMSetRenderTargets)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*);
typedef void(STDMETHODCALLTYPE* PFN_OMSetRenderTargetsAndUAVs)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*,
    UINT, UINT, ID3D11UnorderedAccessView* const*, const UINT*);
typedef void(STDMETHODCALLTYPE* PFN_DrawAuto)(ID3D11DeviceContext*);
typedef void(STDMETHODCALLTYPE* PFN_DrawIndirect)(ID3D11DeviceContext*, ID3D11Buffer*, UINT);
typedef void(STDMETHODCALLTYPE* PFN_ClearDepthStencilView)(ID3D11DeviceContext*, ID3D11DepthStencilView*, UINT, FLOAT, UINT8);
typedef void(STDMETHODCALLTYPE* PFN_CopySubresourceRegion)(ID3D11DeviceContext*, ID3D11Resource*, UINT, UINT, UINT, UINT, ID3D11Resource*, UINT, const D3D11_BOX*);
typedef void(STDMETHODCALLTYPE* PFN_CopyResource)(ID3D11DeviceContext*, ID3D11Resource*, ID3D11Resource*);
typedef void(STDMETHODCALLTYPE* PFN_ResolveSubresource)(ID3D11DeviceContext*, ID3D11Resource*, UINT, ID3D11Resource*, UINT, DXGI_FORMAT);


// The D3D11 runtime rewrites the immediate context's vtable entries itself, switching each method between several
// implementations (here several times a frame, eg around SwapDeviceContextState calls). Patching the vtable loses
// calls whenever that happens, so instead every implementation a slot is seen pointing at gets an inline detour
// (MinHook), which keeps working whichever one the vtable happens to use.
constexpr int VT_MAX = 64;
constexpr int MAX_VARIANTS = 6;

void* g_tramp[VT_MAX][MAX_VARIANTS] = {}; // trampolines that call the original functions
void* g_targets[VT_MAX][MAX_VARIANTS] = {}; // the functions we detoured (or failed to)
int g_targetCount[VT_MAX] = {};
bool g_mhInit = false;

// Calls per vtable slot made on the game's context this frame (diagnostics)
uint32_t g_slotCalls[VT_MAX] = {};

inline bool Watching(ID3D11DeviceContext* ctx)
{
	return g_capture && DX11DepthCapture::internalCalls == 0 && ctx == g_capture->GetContext();
}

inline void Count(ID3D11DeviceContext* c, int idx)
{
	if (g_capture && c == g_capture->GetContext())
		g_slotCalls[idx]++;
}

#define TRAMP(type, slot) ((type)g_tramp[slot][V])

template <int V>
void STDMETHODCALLTYPE d_DrawIndexed(ID3D11DeviceContext* c, UINT a, UINT b, INT d)
{
	Count(c, VT_DrawIndexed);
	if (Watching(c))
		g_capture->HookDraw();
	TRAMP(PFN_DrawIndexed, VT_DrawIndexed)(c, a, b, d);
}
template <int V>
void STDMETHODCALLTYPE d_Draw(ID3D11DeviceContext* c, UINT a, UINT b)
{
	Count(c, VT_Draw);
	if (Watching(c))
		g_capture->HookDraw();
	TRAMP(PFN_Draw, VT_Draw)(c, a, b);
}
template <int V>
void STDMETHODCALLTYPE d_DrawIndexedInstanced(ID3D11DeviceContext* c, UINT a, UINT b, UINT d, INT e, UINT f)
{
	Count(c, VT_DrawIndexedInstanced);
	if (Watching(c))
		g_capture->HookDraw();
	TRAMP(PFN_DrawIndexedInstanced, VT_DrawIndexedInstanced)(c, a, b, d, e, f);
}
template <int V>
void STDMETHODCALLTYPE d_DrawInstanced(ID3D11DeviceContext* c, UINT a, UINT b, UINT d, UINT e)
{
	Count(c, VT_DrawInstanced);
	if (Watching(c))
		g_capture->HookDraw();
	TRAMP(PFN_DrawInstanced, VT_DrawInstanced)(c, a, b, d, e);
}
template <int V>
void STDMETHODCALLTYPE d_DrawAuto(ID3D11DeviceContext* c)
{
	Count(c, VT_DrawAuto);
	if (Watching(c))
		g_capture->HookDraw();
	TRAMP(PFN_DrawAuto, VT_DrawAuto)(c);
}
template <int V>
void STDMETHODCALLTYPE d_DrawIndexedInstancedIndirect(ID3D11DeviceContext* c, ID3D11Buffer* b, UINT o)
{
	Count(c, VT_DrawIndexedInstancedIndirect);
	if (Watching(c))
		g_capture->HookDraw();
	TRAMP(PFN_DrawIndirect, VT_DrawIndexedInstancedIndirect)(c, b, o);
}
template <int V>
void STDMETHODCALLTYPE d_DrawInstancedIndirect(ID3D11DeviceContext* c, ID3D11Buffer* b, UINT o)
{
	Count(c, VT_DrawInstancedIndirect);
	if (Watching(c))
		g_capture->HookDraw();
	TRAMP(PFN_DrawIndirect, VT_DrawInstancedIndirect)(c, b, o);
}
template <int V>
void STDMETHODCALLTYPE d_OMSetRenderTargets(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv)
{
	Count(c, VT_OMSetRenderTargets);
	TRAMP(PFN_OMSetRenderTargets, VT_OMSetRenderTargets)(c, n, rtvs, dsv);
	if (Watching(c))
		g_capture->HookSetTargets(c, n, rtvs, dsv);
}
template <int V>
void STDMETHODCALLTYPE d_OMSetRenderTargetsAndUAVs(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv,
    UINT uavStart, UINT numUavs, ID3D11UnorderedAccessView* const* uavs, const UINT* counts)
{
	Count(c, VT_OMSetRenderTargetsAndUnorderedAccessViews);
	TRAMP(PFN_OMSetRenderTargetsAndUAVs, VT_OMSetRenderTargetsAndUnorderedAccessViews)(c, n, rtvs, dsv, uavStart, numUavs, uavs, counts);
	if (n != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL && Watching(c))
		g_capture->HookSetTargets(c, n, rtvs, dsv);
}
template <int V>
void STDMETHODCALLTYPE d_ClearDepthStencilView(ID3D11DeviceContext* c, ID3D11DepthStencilView* dsv, UINT flags, FLOAT depth, UINT8 stencil)
{
	Count(c, VT_ClearDepthStencilView);
	// Copy the finished pass before the clear wipes it
	if (Watching(c))
		g_capture->HookClearDepth(dsv, flags, depth);
	TRAMP(PFN_ClearDepthStencilView, VT_ClearDepthStencilView)(c, dsv, flags, depth, stencil);
}
// The game copying/resolving into a texture it submits as an eye marks the end of that eye's rendering
template <int V>
void STDMETHODCALLTYPE d_CopySubresourceRegion(ID3D11DeviceContext* c, ID3D11Resource* dst, UINT dstSub, UINT x, UINT y, UINT z,
    ID3D11Resource* src, UINT srcSub, const D3D11_BOX* box)
{
	Count(c, VT_CopySubresourceRegion);
	if (Watching(c))
		g_capture->HookColourOut(dst, "CopySubresourceRegion");
	TRAMP(PFN_CopySubresourceRegion, VT_CopySubresourceRegion)(c, dst, dstSub, x, y, z, src, srcSub, box);
}
template <int V>
void STDMETHODCALLTYPE d_CopyResource(ID3D11DeviceContext* c, ID3D11Resource* dst, ID3D11Resource* src)
{
	Count(c, VT_CopyResource);
	if (Watching(c))
		g_capture->HookColourOut(dst, "CopyResource");
	TRAMP(PFN_CopyResource, VT_CopyResource)(c, dst, src);
}
template <int V>
void STDMETHODCALLTYPE d_ResolveSubresource(ID3D11DeviceContext* c, ID3D11Resource* dst, UINT dstSub, ID3D11Resource* src, UINT srcSub, DXGI_FORMAT fmt)
{
	Count(c, VT_ResolveSubresource);
	if (Watching(c))
		g_capture->HookColourOut(dst, "ResolveSubresource");
	TRAMP(PFN_ResolveSubresource, VT_ResolveSubresource)(c, dst, dstSub, src, srcSub, fmt);
}

#undef TRAMP

#define VARIANTS(fn) { (void*)&fn<0>, (void*)&fn<1>, (void*)&fn<2>, (void*)&fn<3>, (void*)&fn<4>, (void*)&fn<5> }

struct SlotDetours {
	int idx;
	void* fns[MAX_VARIANTS];
};

const SlotDetours g_slots[] = {
	{ VT_DrawIndexed, VARIANTS(d_DrawIndexed) },
	{ VT_Draw, VARIANTS(d_Draw) },
	{ VT_DrawIndexedInstanced, VARIANTS(d_DrawIndexedInstanced) },
	{ VT_DrawInstanced, VARIANTS(d_DrawInstanced) },
	{ VT_OMSetRenderTargets, VARIANTS(d_OMSetRenderTargets) },
	{ VT_OMSetRenderTargetsAndUnorderedAccessViews, VARIANTS(d_OMSetRenderTargetsAndUAVs) },
	{ VT_DrawAuto, VARIANTS(d_DrawAuto) },
	{ VT_DrawIndexedInstancedIndirect, VARIANTS(d_DrawIndexedInstancedIndirect) },
	{ VT_DrawInstancedIndirect, VARIANTS(d_DrawInstancedIndirect) },
	{ VT_ClearDepthStencilView, VARIANTS(d_ClearDepthStencilView) },
	{ VT_CopySubresourceRegion, VARIANTS(d_CopySubresourceRegion) },
	{ VT_CopyResource, VARIANTS(d_CopyResource) },
	{ VT_ResolveSubresource, VARIANTS(d_ResolveSubresource) },
};

#undef VARIANTS

// Detour any implementation the context's vtable points at that we haven't seen yet. Returns true if it found one.
bool EnsureHooked(ID3D11DeviceContext* ctx)
{
	if (!g_mhInit) {
		MH_STATUS st = MH_Initialize();
		if (st != MH_OK && st != MH_ERROR_ALREADY_INITIALIZED) {
			OOVR_LOGF("Depth capture: MinHook failed to initialise (%d)", (int)st);
			return false;
		}
		g_mhInit = true;
	}

	void** vtbl = *(void***)ctx;
	bool added = false;
	for (const SlotDetours& s : g_slots) {
		void* target = vtbl[s.idx];
		int n = g_targetCount[s.idx];

		bool known = false;
		for (int i = 0; i < n && !known; i++)
			known = g_targets[s.idx][i] == target;
		for (void* fn : s.fns)
			known = known || fn == target; // someone copied one of our detours into the vtable
		if (known)
			continue;

		if (n >= MAX_VARIANTS) {
			OOVR_LOG_ONCEF("Depth capture: vtable slot %d uses more than %d implementations, not hooking more", s.idx, MAX_VARIANTS);
			continue;
		}

		MH_STATUS st = MH_CreateHook(target, s.fns[n], &g_tramp[s.idx][n]);
		if (st == MH_OK)
			st = MH_EnableHook(target);

		HMODULE mod = nullptr;
		GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)target, &mod);
		char modName[MAX_PATH] = "?";
		if (mod)
			GetModuleFileNameA(mod, modName, sizeof(modName));
		const char* base = strrchr(modName, '\\');
		OOVR_LOGF("Depth capture: %s slot %d implementation %d: %s+%llx", st == MH_OK ? "detoured" : "FAILED to detour", s.idx, n,
		    base ? base + 1 : modName, (unsigned long long)((uintptr_t)target - (uintptr_t)mod));

		// Remember it either way, so a failure isn't retried every call
		g_targets[s.idx][n] = target;
		g_targetCount[s.idx]++;
		added = true;
	}
	return added;
}
} // namespace

void InstallDepthHooks(DX11DepthCapture* cap)
{
	// Our detours live in this DLL, so make sure it's never unloaded while d3d11 still jumps into them
	HMODULE self;
	GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, (LPCWSTR)&InstallDepthHooks, &self);

	EnsureHooked(cap->context);
	cap->hooksInstalled = true;
	OOVR_LOG("Depth capture: hooked the D3D11 immediate context");

	// Pick up whatever is bound right now, so the first pass isn't missed
	ID3D11RenderTargetView* rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
	ID3D11DepthStencilView* dsv = nullptr;
	cap->context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, &dsv);
	cap->HookSetTargets(cap->context, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, dsv);
	for (auto* r : rtvs)
		if (r)
			r->Release();
	if (dsv)
		dsv->Release();
}

void RecheckDepthHooks(DX11DepthCapture* cap)
{
	EnsureHooked(cap->context);
}

// ---------------------------------------------------------------------------------------------------------------------
// Capture

DX11DepthCapture::DX11DepthCapture(ID3D11Device* dev)
{
	device = dev;
	device->AddRef();
	device->GetImmediateContext(&context);
	context->QueryInterface(__uuidof(ID3D11DeviceContext1), (void**)&context1);
}

DX11DepthCapture* DX11DepthCapture::Get(ID3D11Device* device, bool installHooks)
{
	if (g_capture && g_capture->device != device) {
		// The game made a new device. Leak the old capture (it's small, and this is rare) and start again.
		OOVR_LOG("Depth capture: game switched to a new D3D11 device");
		g_capture = nullptr;
	}

	if (!g_capture)
		g_capture = new DX11DepthCapture(device);

	if (installHooks && !g_capture->hooksInstalled)
		InstallDepthHooks(g_capture);

	return g_capture;
}

DX11DepthCapture::Entry* DX11DepthCapture::Track(ID3D11Resource* res)
{
	auto it = entries.find(res);
	if (it != entries.end()) {
		it->second.lastSeenFrame = frame;
		return &it->second;
	}

	Entry e;
	ID3D11Texture2D* tex = nullptr;
	if (FAILED(res->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&tex)) || !tex)
		return nullptr;
	tex->GetDesc(&e.desc);
	if (!DepthFormats(e.desc.Format, e.typeless, e.srvFormat)) {
		tex->Release();
		// Remember it anyway (with no texture) so we don't query it again every time it's bound
		e.typeless = DXGI_FORMAT_UNKNOWN;
		e.lastSeenFrame = frame;
		return &(entries[res] = e);
	}
	e.tex = tex; // keep the reference, so this pointer can't be reused by another texture while we track it
	e.lastSeenFrame = frame;
	e.passStart = ++seq;

	OOVR_LOGF("Depth capture: new depth buffer %p %ux%u format %d samples %u quality %u array %u",
	    (void*)res, e.desc.Width, e.desc.Height, (int)e.desc.Format, e.desc.SampleDesc.Count, e.desc.SampleDesc.Quality, e.desc.ArraySize);

	return &(entries[res] = e);
}

bool DX11DepthCapture::Matches(const Entry& e) const
{
	if (!e.tex || eyeW == 0 || eyeH == 0)
		return false;

	// Same aspect ratio as the submitted eye texture, and at least half its width
	float eyeAspect = (float)eyeW / (float)eyeH;
	float aspect = (float)e.desc.Width / (float)e.desc.Height;
	return std::fabs(aspect / eyeAspect - 1.0f) < 0.02f && e.desc.Width * 2 >= eyeW;
}

void DX11DepthCapture::HookSetTargets(ID3D11DeviceContext* ctx, UINT numViews, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv)
{
	// The runtime swaps some of its vtable entries back now and then, so re-check on every bind
	EnsureHooked(context);

	Entry* prev = bound;
	bound = nullptr;
	if (dsv) {
		ID3D11Resource* res = nullptr;
		dsv->GetResource(&res);
		if (res) {
			Entry* e = Track(res);
			if (e && e->tex)
				bound = e;
			res->Release();
		}
	}

	boundColours.clear();
	if (rtvs) {
		for (UINT i = 0; i < numViews && i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; i++) {
			if (!rtvs[i])
				continue;
			ID3D11Resource* res = nullptr;
			rtvs[i]->GetResource(&res);
			if (res) {
				boundColours.push_back(res);
				res->Release();
			}
		}
	}
	boundColoursDirty = true;
	if (bound && Matches(*bound))
		lastMatching = bound;

	if (verbose && verboseLines < 400 && (bound != prev)) {
		verboseLines++;
		D3D11_TEXTURE2D_DESC cd{};
		if (!boundColours.empty()) {
			ID3D11Texture2D* ct = nullptr;
			if (SUCCEEDED(boundColours[0]->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&ct)) && ct) {
				ct->GetDesc(&cd);
				ct->Release();
			}
		}
		OOVR_LOGF("Depth capture [%llu] bind depth %p (%ux%u s%u) colour %p (%ux%u fmt %d) of %u",
		    (unsigned long long)seq, bound ? (void*)bound->tex : nullptr, bound ? bound->desc.Width : 0, bound ? bound->desc.Height : 0,
		    bound ? bound->desc.SampleDesc.Count : 0, boundColours.empty() ? nullptr : (void*)boundColours[0], cd.Width, cd.Height,
		    (int)cd.Format, (unsigned)boundColours.size());
	}
}

void DX11DepthCapture::HookColourOut(ID3D11Resource* dst, const char* how)
{
	if (!dst || std::find(eyeTextures.begin(), eyeTextures.end(), dst) == eyeTextures.end())
		return;

	// The eye's rendering is done, so the depth buffer it used holds exactly this eye: copy it now, before the
	// game clears it for the other eye
	Entry* e = (bound && Matches(*bound)) ? bound : lastMatching;
	if (verbose && verboseLines < 400) {
		verboseLines++;
		OOVR_LOGF("Depth capture [%llu] %s into eye texture %p, depth %p (%u draws)", (unsigned long long)seq, how, (void*)dst,
		    e ? (void*)e->tex : nullptr, e ? e->draws : 0);
	}
	if (!e)
		return;

	int idx = TakeSnapshot(*e);
	if (idx >= 0) {
		pool[idx].colours.clear();
		pool[idx].colours.push_back(dst);
	}
}

void DX11DepthCapture::HookDraw()
{
	if (!bound)
		return;
	bound->draws++;
	if (boundColoursDirty) {
		boundColoursDirty = false;
		for (ID3D11Resource* c : boundColours) {
			if (bound->colours.size() >= 8)
				break;
			if (std::find(bound->colours.begin(), bound->colours.end(), c) == bound->colours.end())
				bound->colours.push_back(c);
		}
	}
}

void DX11DepthCapture::HookClearDepth(ID3D11DepthStencilView* dsv, UINT flags, float depth)
{
	if (!dsv || !(flags & D3D11_CLEAR_DEPTH))
		return;

	ID3D11Resource* res = nullptr;
	dsv->GetResource(&res);
	if (!res)
		return;
	Entry* e = Track(res);
	res->Release();
	if (!e || !e->tex)
		return;

	if (verbose && verboseLines < 400) {
		verboseLines++;
		OOVR_LOGF("Depth capture [%llu] clear depth %p to %f after %u draws (match %d)", (unsigned long long)seq,
		    (void*)e->tex, depth, e->draws, (int)Matches(*e));
	}

	if (e->draws >= (uint32_t)oovr_global_configuration.DepthMinDraws() && e->draws != e->snappedDraws && Matches(*e))
		TakeSnapshot(*e);

	// Start a new pass on this buffer
	e->draws = 0;
	e->snappedDraws = 0;
	e->passStart = ++seq;
	e->clearValue = depth;
	e->clearKnown = true;
	e->colours.clear();
	if (bound == e)
		boundColoursDirty = true;
}

int DX11DepthCapture::AllocSnapshot(UINT w, UINT h, UINT samples, UINT quality, DXGI_FORMAT typeless, DXGI_FORMAT srvFormat)
{
	for (size_t i = 0; i < pool.size(); i++) {
		Snapshot& s = pool[i];
		if (!s.inUse && s.width == w && s.height == h && s.samples == samples && s.quality == quality && s.typeless == typeless) {
			s.inUse = true;
			return (int)i;
		}
	}

	if (pool.size() >= 16) {
		// Something odd is going on, don't eat all the VRAM
		OOVR_LOG_ONCE("Depth capture: snapshot pool full");
		return -1;
	}

	Snapshot s;
	s.width = w;
	s.height = h;
	s.samples = samples;
	s.quality = quality;
	s.typeless = typeless;

	D3D11_TEXTURE2D_DESC td{};
	td.Width = w;
	td.Height = h;
	td.MipLevels = 1;
	td.ArraySize = 1;
	td.Format = typeless;
	td.SampleDesc.Count = samples;
	td.SampleDesc.Quality = quality;
	td.Usage = D3D11_USAGE_DEFAULT;
	td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	if (FAILED(device->CreateTexture2D(&td, nullptr, &s.tex))) {
		OOVR_LOGF("Depth capture: couldn't create a %ux%u x%u (quality %u) snapshot texture (format %d)", w, h, samples, quality, (int)typeless);
		return -1;
	}

	D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
	sd.Format = srvFormat;
	if (samples > 1) {
		sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMS;
	} else {
		sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		sd.Texture2D.MipLevels = 1;
	}
	if (FAILED(device->CreateShaderResourceView(s.tex, &sd, &s.srv))) {
		OOVR_LOGF("Depth capture: couldn't create snapshot SRV (format %d)", (int)srvFormat);
		s.tex->Release();
		return -1;
	}

	OOVR_LOGF("Depth capture: new snapshot texture %ux%u x%u quality %u format %d (pool %d)", w, h, samples, quality, (int)typeless, (int)pool.size() + 1);

	s.inUse = true;
	pool.push_back(s);
	return (int)pool.size() - 1;
}

int DX11DepthCapture::TakeSnapshot(Entry& e)
{
	if (frameSnaps.size() >= 12) {
		// Too many passes without a submit (eg frames not being submitted while the headset sleeps):
		// recycle the oldest so stale depth is never picked later
		int oldest = frameSnaps.front();
		pool[oldest].inUse = false;
		frameSnaps.erase(frameSnaps.begin());
		if (firstEyePick == oldest)
			firstEyePick = -1;
	}
	if (e.desc.ArraySize != 1 || e.desc.MipLevels != 1) {
		OOVR_LOG_ONCE("Depth capture: skipping array/mipmapped depth buffer (not supported)");
		return -1;
	}

	int idx = AllocSnapshot(e.desc.Width, e.desc.Height, e.desc.SampleDesc.Count, e.desc.SampleDesc.Quality, e.typeless, e.srvFormat);
	if (idx < 0)
		return -1;

	Snapshot& s = pool[idx];
	internalCalls++;
	context->CopyResource(s.tex, e.tex);
	internalCalls--;

	s.source = e.tex;
	s.passStart = e.passStart;
	s.draws = e.draws;
	s.clearValue = e.clearValue;
	s.clearKnown = e.clearKnown;
	s.colours = e.colours;
	s.createdAt = submitCount;
	s.createdSeq = ++snapCounter;
	e.snappedDraws = e.draws;

	frameSnaps.push_back(idx);
	return idx;
}

void DX11DepthCapture::ResetFrame()
{
	if (verbose) {
		OOVR_LOGF("Depth capture: calls this frame: OMSetRenderTargets %u/%u, Draw %u, DrawIndexed %u, DrawIndexedInstanced %u, DrawInstanced %u, "
		          "ClearDepth %u, Resolve %u, CopyResource %u, CopySubresourceRegion %u",
		    g_slotCalls[VT_OMSetRenderTargets], g_slotCalls[VT_OMSetRenderTargetsAndUnorderedAccessViews], g_slotCalls[VT_Draw],
		    g_slotCalls[VT_DrawIndexed], g_slotCalls[VT_DrawIndexedInstanced], g_slotCalls[VT_DrawInstanced], g_slotCalls[VT_ClearDepthStencilView],
		    g_slotCalls[VT_ResolveSubresource], g_slotCalls[VT_CopyResource], g_slotCalls[VT_CopySubresourceRegion]);
	}
	memset(g_slotCalls, 0, sizeof(g_slotCalls));

	for (int idx : frameSnaps)
		pool[idx].inUse = false;
	frameSnaps.clear();
	eyesThisFrame = 0;
	firstEyePick = -1;
	frame++;

	// Logging: two consecutive frames once at startup-ish, and every 600 frames with depthLog
	bool wantVerbose = frame == 300 || frame == 301 || (oovr_global_configuration.DepthLog() && (frame % 600 == 0 || frame % 600 == 1));
	if (wantVerbose && !verbose)
		OOVR_LOGF("Depth capture: ---- logging frame %llu ----", (unsigned long long)frame);
	verbose = wantVerbose;
	verboseLines = 0;

	// Forget depth buffers the game hasn't used for a while (eg after changing resolution)
	if (frame % 120 == 0) {
		for (auto it = entries.begin(); it != entries.end();) {
			if (it->second.lastSeenFrame + 600 < frame) {
				if (bound == &it->second)
					bound = nullptr;
				if (lastMatching == &it->second)
					lastMatching = nullptr;
				if (it->second.tex)
					it->second.tex->Release();
				it = entries.erase(it);
			} else {
				++it;
			}
		}
	}
}

bool DX11DepthCapture::OnSubmit(int eye, ID3D11Texture2D* colour, ID3D11Texture2D* provided, DepthSource& out)
{
	if (eye < 0 || eye > 1 || !colour)
		return false;

	// The context may have moved to another vtable since the last frame (see EnsureHooked)
	if (hooksInstalled)
		RecheckDepthHooks(this);

	// Frames are paired by the backend's first-eye flag, so a frame where one eye was skipped can't leave us
	// treating the second eye of one frame and the first of the next as a pair
	if (oc_depth::submitIsFirstEye) {
		eyesThisFrame = 0;
		firstEyePick = -1;
	} else if (eyesThisFrame & (1 << eye)) {
		ResetFrame();
	}

	submitCount++;

	D3D11_TEXTURE2D_DESC cd;
	colour->GetDesc(&cd);
	if (std::find(eyeTextures.begin(), eyeTextures.end(), (ID3D11Resource*)colour) == eyeTextures.end()) {
		eyeTextures.push_back(colour);
		if (eyeTextures.size() > 8)
			eyeTextures.erase(eyeTextures.begin());
	}
	if (cd.Width != eyeW || cd.Height != eyeH) {
		OOVR_LOGF("Depth capture: eye texture is %ux%u", cd.Width, cd.Height);
		eyeW = cd.Width;
		eyeH = cd.Height;
	}

	int pick = -1;
	const char* why = "";

	if (provided) {
		// The game gave us its depth texture
		Entry* e = Track(provided);
		if (e && e->tex && e->desc.ArraySize == 1) {
			int idx = AllocSnapshot(e->desc.Width, e->desc.Height, e->desc.SampleDesc.Count, e->desc.SampleDesc.Quality, e->typeless, e->srvFormat);
			if (idx >= 0) {
				Snapshot& s = pool[idx];
				internalCalls++;
				context->CopyResource(s.tex, e->tex);
				internalCalls--;
				s.source = e->tex;
				s.draws = 0;
				s.clearKnown = false;
				s.createdAt = submitCount;
				s.createdSeq = ++snapCounter;
				frameSnaps.push_back(idx);
				pick = idx;
				why = "provided by game";
			}
		} else {
			OOVR_LOG_ONCE("Depth capture: game-provided depth texture has an unsupported format or layout");
		}
	} else if (hooksInstalled) {
		// Copy the passes that are still running (not cleared yet), so they can be picked too
		uint32_t minDraws = (uint32_t)oovr_global_configuration.DepthMinDraws();
		for (auto& kv : entries) {
			Entry& e = kv.second;
			if (e.tex && e.draws >= minDraws && e.draws != e.snappedDraws && e.lastSeenFrame == frame && Matches(e))
				TakeSnapshot(e);
		}

		std::vector<int> cands = frameSnaps;
		std::sort(cands.begin(), cands.end(), [this](int a, int b) { return pool[a].createdSeq < pool[b].createdSeq; });

		auto bestOf = [this](const std::vector<int>& list) {
			int best = -1;
			for (int i : list)
				if (best < 0 || pool[i].draws > pool[best].draws)
					best = i;
			return best;
		};

		// 1. A pass that drew into the texture being submitted
		std::vector<int> direct;
		for (int i : cands)
			if (std::find(pool[i].colours.begin(), pool[i].colours.end(), (ID3D11Resource*)colour) != pool[i].colours.end())
				direct.push_back(i);
		if (!direct.empty()) {
			pick = direct.back(); // the latest copy made for this texture
			why = "drew into the eye texture";
		} else if (eyesThisFrame == 0) {
			// 2a. First eye of the frame: biggest pass in the first half of the frame's passes
			size_t half = (cands.size() + 1) / 2;
			std::vector<int> first(cands.begin(), cands.begin() + half);
			pick = bestOf(first);
			why = "first eye, by order";
		} else {
			// 2b. Second eye: passes made since the first eye was submitted, or else those after the first eye's pass
			std::vector<int> newer;
			for (int i : cands)
				if (pool[i].createdAt > firstEyeSubmit && i != firstEyePick)
					newer.push_back(i);
			pick = bestOf(newer);
			why = "second eye, rendered after the first was submitted";
			if (pick < 0 && firstEyePick >= 0) {
				// Games that draw both eyes before submitting reuse the first eye's depth buffer for the second, so take
				// that buffer's next pass. Picking by draw count alone can land on a buffer that is never cleared,
				// whose count only grows (Automobilista 2)
				for (int i : cands) {
					if (pool[i].createdSeq > pool[firstEyePick].createdSeq && pool[i].source == pool[firstEyePick].source) {
						pick = i;
						why = "second eye, the first eye's buffer drawn again";
						break;
					}
				}
			}
			if (pick < 0 && firstEyePick >= 0) {
				std::vector<int> later;
				for (int i : cands)
					if (pool[i].createdSeq > pool[firstEyePick].createdSeq)
						later.push_back(i);
				pick = bestOf(later);
				why = "second eye, by order";
			}
			if (pick < 0) {
				pick = firstEyePick;
				why = "second eye, reusing the first eye's depth";
			}
		}

		if (verbose) {
			for (int i : cands)
				OOVR_LOGF("Depth capture:   candidate %d: buffer %p %ux%u pass %llu draws %u clear %f colours %u", i, (void*)pool[i].source,
				    pool[i].width, pool[i].height, (unsigned long long)pool[i].passStart, pool[i].draws, pool[i].clearValue,
				    (unsigned)pool[i].colours.size());
		}
	}

	if (verbose || (pick >= 0) != (lastPick[eye] >= 0)) {
		if (pick >= 0)
			OOVR_LOGF("Depth capture: eye %d (texture %p %ux%u) <- buffer %p %ux%u x%u, %u draws, clear %f (%s)", eye, (void*)colour, cd.Width,
			    cd.Height, (void*)pool[pick].source, pool[pick].width, pool[pick].height, pool[pick].samples, pool[pick].draws,
			    pool[pick].clearValue, why);
		else
			OOVR_LOGF("Depth capture: eye %d (texture %p %ux%u): no depth found (%u passes this frame)", eye, (void*)colour, cd.Width, cd.Height,
			    (unsigned)frameSnaps.size());
	}
	lastPick[eye] = pick;

	if (eyesThisFrame == 0) {
		firstEyePick = pick;
		firstEyeSubmit = submitCount;
	}

	if (pick >= 0) {
		const Snapshot& s = pool[pick];
		out.srv = s.srv;
		out.width = s.width;
		out.height = s.height;
		out.samples = s.samples;
		out.draws = s.draws;
		out.clearValue = s.clearValue;
		out.clearKnown = s.clearKnown;
	}

	eyesThisFrame |= 1 << eye;
	if (!oc_depth::submitIsFirstEye || eyesThisFrame == 3) {
		// The compositor draws from the snapshot right after we return, before the game can use the context again,
		// so the slots can be recycled now.
		ResetFrame();
	}

	return pick >= 0;
}

// ---------------------------------------------------------------------------------------------------------------------
// Writing into the depth swapchain

static const char depth_copy_hlsl[] = R"_(
cbuffer Params : register(b0)
{
	float4 srcRect; // source region in pixels: x0, y0, x1, y1
	float4 dstInfo; // destination width, height, flip vertically, unused
};

Texture2D<float> depthTex : register(t0);
Texture2DMS<float> depthTexMS : register(t1);

float4 vs_main(uint id : SV_VertexID) : SV_Position
{
	float2 uv = float2((id << 1) & 2, id & 2);
	return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}

int2 SrcPixel(float4 pos)
{
	float2 uv = pos.xy / dstInfo.xy;
	if (dstInfo.z > 0.5)
		uv.y = 1 - uv.y;
	return int2(srcRect.xy + uv * (srcRect.zw - srcRect.xy));
}

float ps_main(float4 pos : SV_Position) : SV_Depth
{
	return depthTex.Load(int3(SrcPixel(pos), 0));
}

float ps_ms(float4 pos : SV_Position) : SV_Depth
{
	return depthTexMS.Load(SrcPixel(pos), 0);
}
)_";

bool DX11DepthCapture::CreateDrawResources()
{
	if (drawResourcesTried)
		return drawResourcesOk;
	drawResourcesTried = true;

	if (!context1) {
		OOVR_LOG("Depth capture: ID3D11DeviceContext1 not available, can't write depth");
		return false;
	}

	ID3D11Device1* device1 = nullptr;
	if (FAILED(device->QueryInterface(__uuidof(ID3D11Device1), (void**)&device1)) || !device1) {
		OOVR_LOG("Depth capture: ID3D11Device1 not available, can't write depth");
		return false;
	}
	D3D_FEATURE_LEVEL level = device->GetFeatureLevel();
	UINT flags = (device->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED) ? D3D11_1_CREATE_DEVICE_CONTEXT_STATE_SINGLETHREADED : 0;
	HRESULT hr = device1->CreateDeviceContextState(flags, &level, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device), nullptr, &drawState);
	device1->Release();
	if (FAILED(hr)) {
		OOVR_LOGF("Depth capture: CreateDeviceContextState failed 0x%08x", (unsigned)hr);
		return false;
	}

	ID3DBlob* vsb = d3d_compile_shader(depth_copy_hlsl, "vs_main", "vs_5_0");
	ID3DBlob* psb = d3d_compile_shader(depth_copy_hlsl, "ps_main", "ps_5_0");
	ID3DBlob* psmsb = d3d_compile_shader(depth_copy_hlsl, "ps_ms", "ps_5_0");
	bool ok = SUCCEEDED(device->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs))
	    && SUCCEEDED(device->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps))
	    && SUCCEEDED(device->CreatePixelShader(psmsb->GetBufferPointer(), psmsb->GetBufferSize(), nullptr, &psMS));
	vsb->Release();
	psb->Release();
	psmsb->Release();

	D3D11_BUFFER_DESC bd{};
	bd.ByteWidth = 32;
	bd.Usage = D3D11_USAGE_DEFAULT;
	bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
	ok = ok && SUCCEEDED(device->CreateBuffer(&bd, nullptr, &cb));

	D3D11_DEPTH_STENCIL_DESC dd{};
	dd.DepthEnable = TRUE;
	dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
	dd.DepthFunc = D3D11_COMPARISON_ALWAYS;
	dd.StencilEnable = FALSE;
	ok = ok && SUCCEEDED(device->CreateDepthStencilState(&dd, &dss));

	D3D11_RASTERIZER_DESC rd{};
	rd.FillMode = D3D11_FILL_SOLID;
	rd.CullMode = D3D11_CULL_NONE;
	rd.DepthClipEnable = FALSE;
	ok = ok && SUCCEEDED(device->CreateRasterizerState(&rd, &rs));

	if (!ok)
		OOVR_LOG("Depth capture: failed to create the depth copy pipeline");
	drawResourcesOk = ok;
	return ok;
}

void DX11DepthCapture::Draw(const DepthSource& src, ID3D11DepthStencilView* dst, UINT dstW, UINT dstH, const float srcRect[4], bool flipV)
{
	if (!src.srv || !dst || !CreateDrawResources())
		return;

	internalCalls++;

	// Swap in our own pipeline state, so the game's state is restored untouched afterwards
	ID3DDeviceContextState* gameState = nullptr;
	context1->SwapDeviceContextState(drawState, &gameState);

	float params[8] = {
		srcRect[0] * src.width, srcRect[1] * src.height, srcRect[2] * src.width, srcRect[3] * src.height,
		(float)dstW, (float)dstH, flipV ? 1.0f : 0.0f, 0.0f
	};
	context->UpdateSubresource(cb, 0, nullptr, params, 0, 0);

	D3D11_VIEWPORT vp{ 0, 0, (float)dstW, (float)dstH, 0, 1 };
	context->RSSetViewports(1, &vp);
	context->RSSetState(rs);
	context->OMSetRenderTargets(0, nullptr, dst);
	context->OMSetDepthStencilState(dss, 0);
	context->OMSetBlendState(nullptr, nullptr, 0xffffffff);
	context->IASetInputLayout(nullptr);
	context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	context->VSSetShader(vs, nullptr, 0);
	context->PSSetShader(src.samples > 1 ? psMS : ps, nullptr, 0);
	context->PSSetConstantBuffers(0, 1, &cb);
	ID3D11ShaderResourceView* srv = src.srv;
	context->PSSetShaderResources(src.samples > 1 ? 1 : 0, 1, &srv);

	context->Draw(3, 0);

	// Unbind so the snapshot can be written again next frame, and the swapchain image can be released
	ID3D11ShaderResourceView* nullSrv = nullptr;
	context->PSSetShaderResources(src.samples > 1 ? 1 : 0, 1, &nullSrv);
	context->OMSetRenderTargets(0, nullptr, nullptr);

	context1->SwapDeviceContextState(gameState, nullptr);
	if (gameState)
		gameState->Release();

	// Swapping state objects can move the context onto another vtable
	if (hooksInstalled)
		RecheckDepthHooks(this);

	internalCalls--;
}

#endif
