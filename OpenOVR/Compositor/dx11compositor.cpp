#include "stdafx.h"

#if defined(SUPPORT_DX) && defined(SUPPORT_DX11)

#include "dx11compositor.h"
#include "depth_common.h"
#include "dx11depthcapture.h"

#include <algorithm>
#include <cmath>

#include "../Misc/Config.h"
#include "../Misc/xr_ext.h"

#include <d3dcompiler.h> // For compiling shaders! D3DCompile

#pragma comment(lib, "d3dcompiler.lib")

constexpr char fs_shader_code[] = R"_(
Texture2D shaderTexture : register(t0);

SamplerState SampleType : register(s0);

struct psIn {
	float4 pos : SV_POSITION;
	float2 tex : TEXCOORD0;
};

psIn vs_fs(uint vI : SV_VERTEXID)
{
	psIn output;
    output.tex = float2(vI&1,vI>>1);
    output.pos = float4((output.tex.x-0.5f)*2,-(output.tex.y-0.5f)*2,0,1);
	output.tex.y = 1.0f - output.tex.y;
	return output;
}

float4 ps_fs(psIn inputPS) : SV_TARGET
{
	float4 textureColor = shaderTexture.Sample(SampleType, inputPS.tex);
	return textureColor;
})_";

static void XTrace(LPCSTR lpszFormat, ...)
{
	va_list args;
	va_start(args, lpszFormat);
	int nBuf;
	char szBuffer[512]; // get rid of this hard-coded buffer
	nBuf = _vsnprintf_s(szBuffer, 511, lpszFormat, args);
	OutputDebugStringA(szBuffer);
	OOVR_LOG(szBuffer);
	va_end(args);
}

#define ERR(msg)                                                                                                                                       \
	{                                                                                                                                                  \
		std::string str = "Hit DX11-related error " + string(msg) + " at " __FILE__ ":" + std::to_string(__LINE__) + " func " + std::string(__func__); \
		OOVR_LOG(str.c_str());                                                                                                                         \
		OOVR_MESSAGE(str.c_str(), "Errored func!");                                                                                                    \
		/**((int*)NULL) = 0;*/                                                                                                                         \
		throw str;                                                                                                                                     \
	}

void DX11Compositor::ThrowIfFailed(HRESULT test)
{
	if ((test) != S_OK) {
		OOVR_FAILED_DX_ABORT(device->GetDeviceRemovedReason());
		throw "ThrowIfFailed err";
	}
}

ID3DBlob* d3d_compile_shader(const char* hlsl, const char* entrypoint, const char* target)
{
	DWORD flags = D3DCOMPILE_PACK_MATRIX_COLUMN_MAJOR | D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_WARNINGS_ARE_ERRORS;
#ifdef _DEBUG
	flags |= D3DCOMPILE_SKIP_OPTIMIZATION | D3DCOMPILE_DEBUG;
#else
	flags |= D3DCOMPILE_OPTIMIZATION_LEVEL3;
#endif

	ID3DBlob *compiled, *errors;
	if (FAILED(D3DCompile(hlsl, strlen(hlsl), nullptr, nullptr, nullptr, entrypoint, target, flags, 0, &compiled, &errors)))
		OOVR_ABORTF("Error: D3DCompile failed %s", (char*)errors->GetBufferPointer());
	if (errors)
		errors->Release();

	return compiled;
}

ID3D11RenderTargetView* d3d_make_rtv(ID3D11Device* d3d_device, XrBaseInStructure& swapchain_img, const DXGI_FORMAT& format)
{
	ID3D11RenderTargetView* result = nullptr;

	// Get information about the swapchain image that OpenXR made for us
	XrSwapchainImageD3D11KHR& d3d_swapchain_img = (XrSwapchainImageD3D11KHR&)swapchain_img;

	// Create a render target view resource for the swapchain image
	D3D11_RENDER_TARGET_VIEW_DESC target_desc = {};
	target_desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
	target_desc.Format = format;
	target_desc.Texture2D.MipSlice = 0;
	OOVR_FAILED_DX_ABORT(d3d_device->CreateRenderTargetView(d3d_swapchain_img.texture, &target_desc, &result));

	return result;
}

DX11Compositor::DX11Compositor(ID3D11Texture2D* initial)
{
	initial->GetDevice(&device);
	device->GetImmediateContext(&context);

	// Shaders for inverting copy
	ID3DBlob* fs_vert_shader_blob = d3d_compile_shader(fs_shader_code, "vs_fs", "vs_5_0");
	ID3DBlob* fs_pixel_shader_blob = d3d_compile_shader(fs_shader_code, "ps_fs", "ps_5_0");
	OOVR_FAILED_DX_ABORT(device->CreateVertexShader(fs_vert_shader_blob->GetBufferPointer(), fs_vert_shader_blob->GetBufferSize(), nullptr, &fs_vshader));
	OOVR_FAILED_DX_ABORT(device->CreatePixelShader(fs_pixel_shader_blob->GetBufferPointer(), fs_pixel_shader_blob->GetBufferSize(), nullptr, &fs_pshader));

	// Create a texture sampler state description.
	D3D11_SAMPLER_DESC samplerDesc;
	samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
	samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
	samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
	samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	samplerDesc.MipLODBias = 0.0f;
	samplerDesc.MaxAnisotropy = 4;
	samplerDesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
	samplerDesc.BorderColor[0] = 0;
	samplerDesc.BorderColor[1] = 0;
	samplerDesc.BorderColor[2] = 0;
	samplerDesc.BorderColor[3] = 0;
	samplerDesc.MinLOD = 0;
	samplerDesc.MaxLOD = 0;

	// Create the texture sampler state.
	OOVR_FAILED_DX_ABORT(device->CreateSamplerState(&samplerDesc, &quad_sampleState));
}

DX11Compositor::~DX11Compositor()
{
	for (auto&& rtv : swapchain_rtvs)
		rtv->Release();

	swapchain_rtvs.clear();

	for (auto&& tex : resolvedMSAATextures)
		tex->Release();

	resolvedMSAATextures.clear();

	DestroyDepthSwapChain();

	context->Release();
	device->Release();
}

void DX11Compositor::CheckCreateSwapChain(const vr::Texture_t* texture, const vr::VRTextureBounds_t* bounds, bool cube)
{
	XrSwapchainCreateInfo& desc = createInfo;

	auto* src = (ID3D11Texture2D*)texture->handle;

	D3D11_TEXTURE2D_DESC srcDesc;
	src->GetDesc(&srcDesc);

	if (bounds) {
		if (std::fabs(bounds->uMax - bounds->uMin) > 0.1)
			srcDesc.Width = uint32_t(float(srcDesc.Width) * std::fabs(bounds->uMax - bounds->uMin));
		if (std::fabs(bounds->vMax - bounds->vMin) > 0.1)
			srcDesc.Height = uint32_t(float(srcDesc.Height) * std::fabs(bounds->vMax - bounds->vMin));
	}

	if (cube) {
		// LibOVR can only use square cubemaps, while SteamVR can use any shape
		// Note we use CopySubresourceRegion later on, so this won't cause problems with that
		srcDesc.Height = srcDesc.Width = std::min(srcDesc.Height, srcDesc.Width);
	}

	bool usable = chain == NULL ? false : CheckChainCompatible(srcDesc, texture->eColorSpace);

	if (!usable) {
		OOVR_LOG("Generating new swap chain");

		if (bounds)
			OOVR_LOGF("Bounds: uMin %f uMax %f vMin %f vMax %f", bounds->uMin, bounds->uMax, bounds->vMin, bounds->vMax);
		OOVR_LOGF("Texture desc format: %d", srcDesc.Format);
		OOVR_LOGF("Texture desc bind flags: %d", srcDesc.BindFlags);
		OOVR_LOGF("Texture desc MiscFlags: %d", srcDesc.MiscFlags);
		OOVR_LOGF("Texture desc Usage: %d", srcDesc.Usage);
		OOVR_LOGF("Texture desc width: %d", srcDesc.Width);
		OOVR_LOGF("Texture desc height: %d", srcDesc.Height);

		// First, delete the old chain if necessary
		if (chain) {
			OOVR_FAILED_XR_ABORT(xrDestroySwapchain(chain));
			chain = XR_NULL_HANDLE;
		}

		for (auto&& rtv : swapchain_rtvs)
			rtv->Release();

		swapchain_rtvs.clear();

		for (auto&& tex : resolvedMSAATextures)
			tex->Release();

		resolvedMSAATextures.clear();

		// Figure out what format we need to use
		DxgiFormatInfo info = {};
		if (!GetFormatInfo(srcDesc.Format, info)) {
			// A block compressed skybox or overlay lands here (Maquette submits BC3). It cannot go in
			// a swapchain, so leave the chain null and let the caller drop the texture
			OOVR_LOGF("Unknown (by OC) DXGI texture format %d, skipping this texture", srcDesc.Format);
			return;
		}
		bool useLinearFormat;
		switch (texture->eColorSpace) {
		case vr::ColorSpace_Gamma:
			useLinearFormat = false;
			break;
		case vr::ColorSpace_Linear:
			useLinearFormat = true;
			break;
		default:
			// As per the docs for the auto mode, at eight bits per channel or less it assumes gamma
			// (using such small channels for linear colour would result in significant banding)
			useLinearFormat = info.bpc > 8;
			break;
		}

		DXGI_FORMAT type = useLinearFormat ? info.linear : info.srgb;

		if (type == DXGI_FORMAT_UNKNOWN) {
			OOVR_ABORTF("Invalid DXGI target format found: useLinear=%d type=DXGI_FORMAT_UNKNOWN fmt=%d", useLinearFormat, srcDesc.Format);
		}

		// Set aside the old format for checking later
		createInfoFormat = srcDesc.Format;

		// Make eye render buffer
		desc = { XR_TYPE_SWAPCHAIN_CREATE_INFO };
		// TODO desc.Type = cube ? ovrTexture_Cube : ovrTexture_2D;
		desc.faceCount = cube ? 6 : 1;
		desc.width = srcDesc.Width;
		desc.height = srcDesc.Height;
		desc.format = type;
		desc.mipCount = srcDesc.MipLevels;
		desc.sampleCount = 1;
		desc.arraySize = 1;
		desc.usageFlags = XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;

		XrResult result = xrCreateSwapchain(xr_session.get(), &desc, &chain);
		if (!XR_SUCCEEDED(result))
			OOVR_ABORTF("Cannot create DX texture swap chain: err %d", result);

		// Go through the images and retrieve them - this will be used later in Invoke, since OpenXR doesn't
		// have a convenient way to request one specific image.
		uint32_t imageCount;
		OOVR_FAILED_XR_ABORT(xrEnumerateSwapchainImages(chain, 0, &imageCount, nullptr));

		imagesHandles = std::vector<XrSwapchainImageD3D11KHR>(imageCount, { XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR });
		OOVR_FAILED_XR_ABORT(xrEnumerateSwapchainImages(chain,
		    imagesHandles.size(), &imageCount, (XrSwapchainImageBaseHeader*)imagesHandles.data()));

		OOVR_FALSE_ABORT(imageCount == imagesHandles.size());

		swapchain_rtvs.resize(imageCount, nullptr);

		for (uint32_t i = 0; i < imageCount; i++) {
			swapchain_rtvs[i] = d3d_make_rtv(device, (XrBaseInStructure&)imagesHandles[i], type);
		}

		if (srcDesc.SampleDesc.Count > 1) {
			OOVR_LOGF("Creating resolver textures for MSAA source with sample count x%d", srcDesc.SampleDesc.Count);
			D3D11_TEXTURE2D_DESC resDesc = srcDesc;
			resDesc.SampleDesc.Count = 1;

			resolvedMSAATextures.resize(imageCount, nullptr);

			for (uint32_t i = 0; i < imageCount; i++) {
				device->CreateTexture2D(&resDesc, nullptr, &resolvedMSAATextures[i]);
			}
		}

		// TODO do we need to release the images at some point, or does the swapchain do that for us?
	}
}

void DX11Compositor::CopyToSwapchain(const vr::Texture_t* texture, const vr::VRTextureBounds_t* bounds, std::optional<XruEye> eye, vr::EVRSubmitFlags submitFlags)
{
	auto* src = (ID3D11Texture2D*)texture->handle;

	// OpenXR swap chain doesn't support weird formats like DXGI_FORMAT_BC1_TYPELESS
	D3D11_TEXTURE2D_DESC srcDesc;
	src->GetDesc(&srcDesc);
	if (srcDesc.Format == DXGI_FORMAT_BC1_TYPELESS) {
		if (chain) {
			OOVR_FAILED_XR_ABORT(xrDestroySwapchain(chain));
			chain = XR_NULL_HANDLE;
		}
		return;
	}

	CheckCreateSwapChain(texture, bounds, false);

	// The format was one that cannot go in a swapchain
	if (!chain)
		return;

	// First reserve an image from the swapchain
	XrSwapchainImageAcquireInfo acquireInfo{ XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
	uint32_t currentIndex = 0;
	OOVR_FAILED_XR_ABORT(xrAcquireSwapchainImage(chain, &acquireInfo, &currentIndex));

	// Wait until the swapchain is ready - this makes sure the compositor isn't writing to it
	// We don't have to pass in currentIndex since it uses the oldest acquired-but-not-waited-on
	// image, so we should be careful with concurrency here.
	// XR_TIMEOUT_EXPIRED is considered successful but swapchain still can't be used so need to handle that
	XrSwapchainImageWaitInfo waitInfo{ XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
	waitInfo.timeout = 500000000; // time out in nano seconds - 500ms
	XrResult res;
	OOVR_FAILED_XR_ABORT(res = xrWaitSwapchainImage(chain, &waitInfo));

	if (res == XR_TIMEOUT_EXPIRED)
		OOVR_ABORTF("xrWaitSwapchainImage timeout");

	// Copy the source to the destination image
	D3D11_BOX sourceRegion;
	if (bounds) {
		sourceRegion.left = bounds->uMin == 0.0f ? 0 : createInfo.width;
		sourceRegion.right = bounds->uMin == 0.0f ? createInfo.width : createInfo.width * 2;
	} else {
		sourceRegion.left = 0;
		sourceRegion.right = createInfo.width;
	}
	sourceRegion.top = 0;
	sourceRegion.bottom = createInfo.height;
	sourceRegion.front = 0;
	sourceRegion.back = 1;

	// Bounds describe an inverted image so copy texture using pixel shader inverting on copy
	if (bounds && bounds->vMin > bounds->vMax && oovr_global_configuration.InvertUsingShaders() && !swapchain_rtvs.empty()) {
		auto* src = (ID3D11Texture2D*)texture->handle;

		OOVR_FAILED_DX_ABORT(device->CreateShaderResourceView(src, nullptr, &quad_texture_view));

		float blend_factor[4] = { 1.f, 1.f, 1.f, 1.f };
		context->OMSetBlendState(nullptr, nullptr, 0xffffffff);

		UINT numViewPorts;
		context->RSGetViewports(&numViewPorts, nullptr);
		std::vector<D3D11_VIEWPORT> viewports;
		viewports.resize(numViewPorts);
		context->RSGetViewports(&numViewPorts, viewports.data());

		UINT numScissors;
		context->RSGetScissorRects(&numScissors, nullptr);
		std::vector<D3D11_RECT> scissors;
		scissors.resize(numScissors);
		context->RSGetScissorRects(&numScissors, scissors.data());

		ID3D11RasterizerState* pRSState;
		context->RSGetState(&pRSState);
		context->RSSetState(nullptr);

		D3D11_VIEWPORT viewport = CD3D11_VIEWPORT(src, swapchain_rtvs[currentIndex]);
		context->RSSetViewports(1, &viewport);
		D3D11_RECT rects[1];
		rects[0].top = 0;
		rects[0].left = 0;
		rects[0].bottom = createInfo.height;
		rects[0].right = createInfo.width;
		context->RSSetScissorRects(1, rects);

		// Set up for rendering
		context->OMSetRenderTargets(1, &swapchain_rtvs[currentIndex], nullptr);
		float clear_colour[4] = { 0.f, 0.f, 0.f, 0.f };
		context->ClearRenderTargetView(swapchain_rtvs[currentIndex], clear_colour);

		// Set the active shaders and constant buffers.
		context->PSSetShaderResources(0, 1, &quad_texture_view);
		context->VSSetShader(fs_vshader, nullptr, 0);
		context->PSSetShader(fs_pshader, nullptr, 0);
		context->PSSetSamplers(0, 1, &quad_sampleState);

		// Set up the mesh's information
		D3D11_PRIMITIVE_TOPOLOGY currTopology;
		context->IAGetPrimitiveTopology(&currTopology);
		context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
		context->Draw(4, 0);
		context->IASetPrimitiveTopology(currTopology);
		quad_texture_view->Release();

		if (numViewPorts)
			context->RSSetViewports(numViewPorts, viewports.data());
		if (numScissors)
			context->RSSetScissorRects(numScissors, scissors.data());

		context->RSSetState(pRSState);
	} else {
		// Apparently SteamVR supports apps just sending array textures without specifying what's what.
		const int arrayIndex = (srcDesc.ArraySize > 1 && eye.has_value()) ? static_cast<int>(*eye) : 0;
		if (srcDesc.SampleDesc.Count > 1) {
			D3D11_TEXTURE2D_DESC resDesc = srcDesc;
			resDesc.SampleDesc.Count = 1;
			context->ResolveSubresource(resolvedMSAATextures[currentIndex], 0, src, arrayIndex, resDesc.Format);
			context->CopySubresourceRegion(imagesHandles[currentIndex].texture, 0, 0, 0, 0, resolvedMSAATextures[currentIndex], arrayIndex, &sourceRegion);
		} else {
			context->CopySubresourceRegion(imagesHandles[currentIndex].texture, 0, 0, 0, 0, src, arrayIndex, &sourceRegion);
		}
	}

	// Release the swapchain - OpenXR will use the last-released image in a swapchain
	XrSwapchainImageReleaseInfo releaseInfo{ XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
	OOVR_FAILED_XR_ABORT(xrReleaseSwapchainImage(chain, &releaseInfo));
}

// ---------------------------------------------------------------------------------------------------------------------
// Depth

void DX11Compositor::DestroyDepthSwapChain()
{
	for (auto* dsv : depthDSVs)
		if (dsv)
			dsv->Release();
	depthDSVs.clear();
	depthImages.clear();
	lastDepthImage = -1;
	if (depthChain) {
		xrDestroySwapchain(depthChain);
		depthChain = XR_NULL_HANDLE;
	}
}

bool DX11Compositor::CheckCreateDepthSwapChain()
{
	if (depthChain && depthChainWidth == createInfo.width && depthChainHeight == createInfo.height)
		return true;

	DestroyDepthSwapChain();

	// Pick a depth format the runtime supports
	uint32_t count = 0;
	if (XR_FAILED(xrEnumerateSwapchainFormats(xr_session.get(), 0, &count, nullptr))) {
		depthFailed = true;
		return false;
	}
	std::vector<int64_t> formats(count);
	xrEnumerateSwapchainFormats(xr_session.get(), count, &count, formats.data());

	const DXGI_FORMAT preferred[] = { DXGI_FORMAT_D32_FLOAT, DXGI_FORMAT_D24_UNORM_S8_UINT, DXGI_FORMAT_D32_FLOAT_S8X24_UINT, DXGI_FORMAT_D16_UNORM };
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
	for (DXGI_FORMAT f : preferred) {
		if (std::find(formats.begin(), formats.end(), (int64_t)f) != formats.end()) {
			format = f;
			break;
		}
	}
	if (format == DXGI_FORMAT_UNKNOWN) {
		OOVR_LOG("Depth: the runtime offers no depth swapchain format, depth submission disabled");
		depthFailed = true;
		return false;
	}

	XrSwapchainCreateInfo desc{ XR_TYPE_SWAPCHAIN_CREATE_INFO };
	desc.usageFlags = XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
	desc.format = format;
	desc.sampleCount = 1;
	desc.width = createInfo.width;
	desc.height = createInfo.height;
	desc.faceCount = 1;
	desc.arraySize = 1;
	desc.mipCount = 1;

	XrResult res = xrCreateSwapchain(xr_session.get(), &desc, &depthChain);
	if (XR_FAILED(res)) {
		OOVR_LOGF("Depth: couldn't create the depth swapchain (format %d, %ux%u): %d - depth submission disabled", (int)format, desc.width,
		    desc.height, (int)res);
		depthChain = XR_NULL_HANDLE;
		depthFailed = true;
		return false;
	}

	uint32_t imageCount = 0;
	xrEnumerateSwapchainImages(depthChain, 0, &imageCount, nullptr);
	depthImages = std::vector<XrSwapchainImageD3D11KHR>(imageCount, { XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR });
	xrEnumerateSwapchainImages(depthChain, imageCount, &imageCount, (XrSwapchainImageBaseHeader*)depthImages.data());

	depthDSVs.resize(imageCount, nullptr);
	for (uint32_t i = 0; i < imageCount; i++) {
		D3D11_DEPTH_STENCIL_VIEW_DESC dd{};
		dd.Format = format;
		dd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
		if (FAILED(device->CreateDepthStencilView(depthImages[i].texture, &dd, &depthDSVs[i]))) {
			OOVR_LOG("Depth: couldn't create a DSV for the depth swapchain - depth submission disabled");
			DestroyDepthSwapChain();
			depthFailed = true;
			return false;
		}
	}

	depthChainWidth = desc.width;
	depthChainHeight = desc.height;
	depthChainFormat = format;
	OOVR_LOGF("Depth: created %ux%u depth swapchain, format %d, %u images", desc.width, desc.height, (int)format, imageCount);
	return true;
}

// Distance in metres at which a projection matrix gives the depth value d. The game's matrix maps a point at distance
// dist along the view axis to depth (m22*z + m23) / (m32*z + m33), with z = -dist for a right-handed view (m32 < 0)
// and +dist for a left-handed one. Infinity when that depth is only reached at infinity, NaN when never.
static float DepthToDistance(const vr::HmdMatrix44_t& p, float d)
{
	float s = p.m[3][2] < 0 ? -1.0f : 1.0f;
	float num = d * p.m[3][3] - p.m[2][3];
	float den = s * (p.m[2][2] - d * p.m[3][2]);
	if (std::fabs(den) < 1e-12f)
		return std::fabs(num) < 1e-12f ? NAN : INFINITY;
	float dist = num / den;
	if (dist > 0)
		return dist;

	// Not reached at any distance. If it lies past the depth at infinity (going from near to far), it means infinitely
	// far: eg. a matrix whose depth only approaches 0.95 at infinity, with the sky cleared to 1
	auto at = [&](float m) { return (p.m[2][2] * s * m + p.m[2][3]) / (p.m[3][2] * s * m + p.m[3][3]); };
	float dNear = at(1e-3f), dFar = at(1e7f);
	if (dFar > dNear ? d >= dFar : d <= dFar)
		return INFINITY;
	return NAN;
}

// The depth range the game last described with its own projection (Submit_TextureWithDepth), kept for the frames it
// submits without depth, where we capture its depth buffer instead: it is drawn with the same projection
static bool matrixKnown[2] = { false, false };
static float matrixNearZ[2], matrixFarZ[2], matrixMinDepth[2], matrixMaxDepth[2];

bool DX11Compositor::InvokeDepth(const vr::Texture_t* texture, const vr::VRTextureBounds_t* bounds, XruEye eye,
    vr::EVRSubmitFlags submitFlags, const XrSwapchainSubImage& colourSubImage, XrCompositionLayerDepthInfoKHR& out)
{
	if (!oc_depth::extensionEnabled || depthFailed || !chain || (int)eye < 0 || (int)eye > 1)
		return false;

	const Config& cfg = oovr_global_configuration;

	// Depth texture the game passed to Submit, if any
	ID3D11Texture2D* provided = nullptr;
	float providedNear = 0, providedFar = 0, minDepth = 0, maxDepth = 1;
	if (submitFlags & vr::Submit_TextureWithDepth) {
		const vr::VRTextureDepthInfo_t& di = (submitFlags & vr::Submit_TextureWithPose)
		    ? ((const vr::VRTextureWithPoseAndDepth_t*)texture)->depth
		    : ((const vr::VRTextureWithDepth_t*)texture)->depth;
		provided = (ID3D11Texture2D*)di.handle;

		// D3D projection: m[2][2] = -f/(f-n), m[2][3] = -fn/(f-n), so n = m23/m22 and f = m23/(m22+1)
		float a = di.mProjection.m[2][2], b = di.mProjection.m[2][3];
		if (std::fabs(a) > 1e-9f)
			providedNear = b / a;
		providedFar = std::fabs(a + 1) > 1e-9f ? b / (a + 1) : INFINITY;
		if (di.vRange.v[1] > di.vRange.v[0]) {
			minDepth = di.vRange.v[0];
			maxDepth = di.vRange.v[1];
		}
		OOVR_LOG_ONCEF("Depth: game submits its own depth (near %f far %f range %f-%f)", providedNear, providedFar, minDepth, maxDepth);

		// The same matrix read without assuming its layout: the distances at the range's two ends are exactly what
		// XrCompositionLayerDepthInfoKHR::nearZ/farZ mean (nearZ > farZ is reversed-Z, infinity is an infinite plane)
		float zMin = DepthToDistance(di.mProjection, minDepth), zMax = DepthToDistance(di.mProjection, maxDepth);
		// An end that is only reached past infinity (Half-Life: Alyx's depth tops out at 0.95, with the sky cleared to 1)
		// is described exactly by moving that end of the range to the depth at infinity, with an infinite plane there.
		// Leaving it at 1 would make consumers that interpolate 1/z across the range read most distances wrong.
		float mMin = minDepth, mMax = maxDepth;
		if (std::fabs(di.mProjection.m[3][2]) > 1e-9f) {
			float dInf = di.mProjection.m[2][2] / di.mProjection.m[3][2];
			if (dInf > minDepth && dInf < maxDepth) {
				if (std::isinf(zMax))
					mMax = dInf;
				else if (std::isinf(zMin))
					mMin = dInf;
			}
		}
		bool valid = !std::isnan(zMin) && !std::isnan(zMax) && zMin != zMax;
		bool changed = !matrixKnown[eye] || (valid && (matrixNearZ[eye] != zMin || matrixFarZ[eye] != zMax));
		static int matrixLogs = 0;
		if (changed && matrixLogs < 12) {
			matrixLogs++;
			const vr::HmdMatrix44_t& p = di.mProjection;
			OOVR_LOGF("Depth: eye %d game projection [%g %g %g %g] [%g %g %g %g] [%g %g %g %g] [%g %g %g %g], range %g-%g", (int)eye,
			    p.m[0][0], p.m[0][1], p.m[0][2], p.m[0][3], p.m[1][0], p.m[1][1], p.m[1][2], p.m[1][3],
			    p.m[2][0], p.m[2][1], p.m[2][2], p.m[2][3], p.m[3][0], p.m[3][1], p.m[3][2], p.m[3][3], minDepth, maxDepth);
			OOVR_LOGF("Depth: eye %d game projection means depth %g is %f m and depth %g is %f m (%s)", (int)eye, mMin, zMin, mMax, zMax,
			    !valid ? "can't use it" : zMin > zMax ? "reversed-Z" : "standard");
		}
		if (valid) {
			matrixKnown[eye] = true;
			matrixNearZ[eye] = zMin;
			matrixFarZ[eye] = zMax;
			matrixMinDepth[eye] = mMin;
			matrixMaxDepth[eye] = mMax;
		}
	}

	// How often the game hands over its depth, logged now and then
	static uint64_t submitsWithDepth = 0, submitsWithout = 0;
	(provided ? submitsWithDepth : submitsWithout)++;
	if ((submitsWithDepth + submitsWithout) % 3000 == 1)
		OOVR_LOGF("Depth: %llu submits with the game's depth, %llu without", (unsigned long long)submitsWithDepth, (unsigned long long)submitsWithout);

	if (!provided && !cfg.DepthCapture())
		return false;

	DX11DepthCapture* cap = DX11DepthCapture::Get(device, !provided);
	DepthSource src;
	if (!cap->OnSubmit((int)eye, (ID3D11Texture2D*)texture->handle, provided, src)) {
		// No depth for this eye this frame: repeat the last one for a little while rather than dropping depth,
		// which would make depth-based layers flicker
		if (lastDepthImage < 0 || ++framesWithoutDepth > 30 || !depthChain || depthChainWidth != createInfo.width || depthChainHeight != createInfo.height)
			return false;

		XrSwapchainImageAcquireInfo acquireInfo{ XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
		uint32_t index = 0;
		if (XR_FAILED(xrAcquireSwapchainImage(depthChain, &acquireInfo, &index)))
			return false;
		XrSwapchainImageWaitInfo waitInfo{ XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
		waitInfo.timeout = 500000000;
		if (xrWaitSwapchainImage(depthChain, &waitInfo) != XR_SUCCESS)
			return false;
		if ((int)index != lastDepthImage) {
			DX11DepthCapture::internalCalls++;
			context->CopyResource(depthImages[index].texture, depthImages[lastDepthImage].texture);
			DX11DepthCapture::internalCalls--;
		}
		XrSwapchainImageReleaseInfo releaseInfo{ XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
		xrReleaseSwapchainImage(depthChain, &releaseInfo);
		lastDepthImage = (int)index;

		out = lastDepthInfo;
		out.subImage.imageRect = colourSubImage.imageRect;
		return true;
	}
	framesWithoutDepth = 0;

	if (!CheckCreateDepthSwapChain())
		return false;

	XrSwapchainImageAcquireInfo acquireInfo{ XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
	uint32_t index = 0;
	if (XR_FAILED(xrAcquireSwapchainImage(depthChain, &acquireInfo, &index)))
		return false;
	XrSwapchainImageWaitInfo waitInfo{ XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
	waitInfo.timeout = 500000000;
	XrResult res = xrWaitSwapchainImage(depthChain, &waitInfo);
	if (res != XR_SUCCESS) {
		OOVR_LOGF("Depth: xrWaitSwapchainImage returned %d", (int)res);
		return false;
	}

	// Same layout as the colour swapchain: that holds the whole game texture unless the shader-invert path
	// cropped and flipped it to the bounds.
	if (bounds && bounds->vMin == 0.0f && bounds->vMax == 1.0f && bounds->uMin == 0.0f && bounds->uMax == 1.0f)
		bounds = nullptr;
	float rect[4] = { 0, 0, 1, 1 };
	bool flip = false;
	if (bounds && cfg.InvertUsingShaders()) {
		rect[0] = bounds->uMin;
		rect[2] = bounds->uMax;
		rect[1] = std::min(bounds->vMin, bounds->vMax);
		rect[3] = std::max(bounds->vMin, bounds->vMax);
		flip = bounds->vMin > bounds->vMax;
	}

	cap->Draw(src, depthDSVs[index], depthChainWidth, depthChainHeight, rect, flip);
	lastDepthImage = (int)index;

	// Depth probe: every 600 left-eye frames, copy what we send so it can be logged with the planes (below), to
	// check the planes against things at a known distance, like a steering wheel
	static ID3D11Texture2D* probeTex = nullptr;
	static int probeCounter = 0;
	bool probeNow = false;
	if (eye == 0 && ++probeCounter % 600 == 300) {
		D3D11_TEXTURE2D_DESC pd;
		depthImages[index].texture->GetDesc(&pd);
		if (pd.Format == DXGI_FORMAT_D32_FLOAT || pd.Format == DXGI_FORMAT_R32_TYPELESS || pd.Format == DXGI_FORMAT_R32_FLOAT) {
			D3D11_TEXTURE2D_DESC have{};
			if (probeTex)
				probeTex->GetDesc(&have);
			if (!probeTex || have.Width != pd.Width || have.Height != pd.Height) {
				if (probeTex)
					probeTex->Release();
				probeTex = nullptr;
				D3D11_TEXTURE2D_DESC sd{};
				sd.Width = pd.Width;
				sd.Height = pd.Height;
				sd.MipLevels = 1;
				sd.ArraySize = 1;
				sd.Format = DXGI_FORMAT_R32_TYPELESS;
				sd.SampleDesc.Count = 1;
				sd.Usage = D3D11_USAGE_STAGING;
				sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
				if (FAILED(device->CreateTexture2D(&sd, nullptr, &probeTex)))
					probeTex = nullptr;
			}
			if (probeTex) {
				DX11DepthCapture::internalCalls++;
				context->CopySubresourceRegion(probeTex, 0, 0, 0, 0, depthImages[index].texture, 0, nullptr);
				DX11DepthCapture::internalCalls--;
				probeNow = true;
			}
		} else {
			OOVR_LOG_ONCEF("Depth probe: depth swapchain format %d can't be read back", (int)pd.Format);
		}
	}

	XrSwapchainImageReleaseInfo releaseInfo{ XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
	xrReleaseSwapchainImage(depthChain, &releaseInfo);

	// Near/far planes: ini override, then what the game told us, then a guess
	float n, f;
	if (provided && providedNear > 0) {
		n = std::min(providedNear, providedFar);
		f = std::max(providedNear, providedFar);
	} else {
		n = oc_depth::gameNear[eye];
		f = oc_depth::gameFar[eye];
	}
	if (cfg.DepthNear() > 0)
		n = cfg.DepthNear();
	if (cfg.DepthFar() > 0)
		f = cfg.DepthFar();
	if (!(n > 0) || !(f > 0) || n == f) {
		OOVR_LOG_ONCE("Depth: game never gave its near/far planes - guessing 0.05 m / 5000 m. Set depthNear/depthFar in opencomposite.ini");
		n = 0.05f;
		f = 5000.0f;
	}
	float lo = std::min(n, f), hi = std::max(n, f);

	// Reversed-Z (near plane at depth 1): ini override, else the game's projection, else the value it clears depth to
	bool reversed;
	if (cfg.DepthReversed() >= 0)
		reversed = cfg.DepthReversed() == 1;
	else if (provided && providedNear > 0)
		reversed = providedNear > providedFar;
	else
		reversed = (src.clearKnown && src.clearValue < 0.5f) || oc_depth::gameNear[eye] > oc_depth::gameFar[eye];

	out = { XR_TYPE_COMPOSITION_LAYER_DEPTH_INFO_KHR };
	out.next = nullptr;
	out.subImage.swapchain = depthChain;
	out.subImage.imageRect = colourSubImage.imageRect;
	out.subImage.imageArrayIndex = 0;
	out.minDepth = minDepth;
	out.maxDepth = maxDepth;
	out.nearZ = reversed ? hi : lo;
	out.farZ = reversed ? lo : hi;

	// The game's own projection describes its depth exactly, so it wins unless the ini sets anything
	bool iniOverride = cfg.DepthNear() > 0 || cfg.DepthFar() > 0 || cfg.DepthReversed() >= 0;
	if (matrixKnown[eye]) {
		if (iniOverride) {
			OOVR_LOG_ONCEF("Depth: using the opencomposite.ini planes instead of the game's projection (nearZ %f farZ %f). "
			               "Remove depthNear/depthFar/depthReversed to use the game's",
			    matrixNearZ[eye], matrixFarZ[eye]);
		} else {
			out.nearZ = matrixNearZ[eye];
			out.farZ = matrixFarZ[eye];
			out.minDepth = matrixMinDepth[eye];
			out.maxDepth = matrixMaxDepth[eye];
			OOVR_LOG_ONCEF("Depth: using the game's projection, depth %f-%f is nearZ %f farZ %f", out.minDepth, out.maxDepth, out.nearZ, out.farZ);
		}
	}

	lastDepthInfo = out;
	OOVR_LOG_ONCEF("Depth: submitting depth, nearZ %f farZ %f (reversed %d)", out.nearZ, out.farZ, (int)reversed);

	if (probeNow) {
		D3D11_MAPPED_SUBRESOURCE m;
		if (SUCCEEDED(context->Map(probeTex, 0, D3D11_MAP_READ, 0, &m))) {
			D3D11_TEXTURE2D_DESC pd;
			probeTex->GetDesc(&pd);
			auto raw = [&](float u, float v) {
				UINT x = std::min(pd.Width - 1, (UINT)(u * pd.Width)), y = std::min(pd.Height - 1, (UINT)(v * pd.Height));
				return ((const float*)((const char*)m.pData + (size_t)y * m.RowPitch))[x];
			};
			// The same decode depth consumers use: 1/z is linear across minDepth..maxDepth
			float range = out.maxDepth - out.minDepth;
			auto metres = [&](float d) {
				float t = range != 0 ? (d - out.minDepth) / range : 0;
				float inv = (1 - t) / out.nearZ + (std::isinf(out.farZ) ? 0 : t / out.farZ);
				return inv > 0 ? 1 / inv : INFINITY;
			};
			static const float pts[][2] = { { 0.5f, 0.5f }, { 0.5f, 0.6f }, { 0.5f, 0.7f }, { 0.5f, 0.8f }, { 0.5f, 0.9f }, { 0.3f, 0.6f }, { 0.7f, 0.6f } };
			std::string s;
			char b[96];
			for (auto& p : pts) {
				float d = raw(p[0], p[1]);
				snprintf(b, sizeof b, " (%.1f,%.1f) %.6f = %.3f m;", p[0], p[1], d, metres(d));
				s += b;
			}
			// The nearest surfaces: the smallest raw values over a grid (largest for reversed-Z), ignoring the clear value
			bool rev = out.nearZ > out.farZ;
			std::vector<float> vals;
			for (UINT y = 0; y < pd.Height; y += 16)
				for (UINT x = 0; x < pd.Width; x += 16) {
					float d = ((const float*)((const char*)m.pData + (size_t)y * m.RowPitch))[x];
					if (d > 0.0f && d < 1.0f)
						vals.push_back(d);
				}
			std::sort(vals.begin(), vals.end());
			if (rev)
				std::reverse(vals.begin(), vals.end());
			if (!vals.empty()) {
				float p1 = vals[vals.size() / 100], p10 = vals[vals.size() / 10], p50 = vals[vals.size() / 2];
				snprintf(b, sizeof b, " nearest 1%% %.6f = %.3f m, 10%% %.6f = %.3f m, median %.6f = %.3f m", p1, metres(p1), p10, metres(p10), p50,
				    metres(p50));
				s += b;
			}
			OOVR_LOGF("Depth probe (nearZ %g farZ %g, depth %g-%g):%s", out.nearZ, out.farZ, out.minDepth, out.maxDepth, s.c_str());
			context->Unmap(probeTex, 0);
		}
	}
	return true;
}

void DX11Compositor::InvokeCubemap(const vr::Texture_t* textures)
{
	CheckCreateSwapChain(&textures[0], nullptr, true);

#ifdef OC_XR_PORT
	ID3D11Texture2D* tex = nullptr;
	ERR("TODO cubemap");
#else
	int currentIndex = 0;
	OOVR_FAILED_OVR_ABORT(ovr_GetTextureSwapChainCurrentIndex(OVSS, chain, &currentIndex));

	OOVR_FAILED_OVR_ABORT(ovr_GetTextureSwapChainBufferDX(OVSS, chain, currentIndex, IID_PPV_ARGS(&tex)));
#endif

	ID3D11Texture2D* faceSrc;

	// Front
	faceSrc = (ID3D11Texture2D*)textures[0].handle;
	context->CopySubresourceRegion(tex, 5, 0, 0, 0, faceSrc, 0, nullptr);

	// Back
	faceSrc = (ID3D11Texture2D*)textures[1].handle;
	context->CopySubresourceRegion(tex, 4, 0, 0, 0, faceSrc, 0, nullptr);

	// Left
	faceSrc = (ID3D11Texture2D*)textures[2].handle;
	context->CopySubresourceRegion(tex, 0, 0, 0, 0, faceSrc, 0, nullptr);

	// Right
	faceSrc = (ID3D11Texture2D*)textures[3].handle;
	context->CopySubresourceRegion(tex, 1, 0, 0, 0, faceSrc, 0, nullptr);

	// Top
	faceSrc = (ID3D11Texture2D*)textures[4].handle;
	context->CopySubresourceRegion(tex, 2, 0, 0, 0, faceSrc, 0, nullptr);

	// Bottom
	faceSrc = (ID3D11Texture2D*)textures[5].handle;
	context->CopySubresourceRegion(tex, 3, 0, 0, 0, faceSrc, 0, nullptr);

	tex->Release();
}

bool DX11Compositor::CheckChainCompatible(D3D11_TEXTURE2D_DESC& inputDesc, vr::EColorSpace colourSpace)
{
	bool usable = true;
#define FAIL(name)                             \
	do {                                       \
		usable = false;                        \
		OOVR_LOG("Resource mismatch: " #name); \
	} while (0);
#define CHECK(name, chainName)                  \
	if (inputDesc.name != createInfo.chainName) \
		FAIL(name);

	CHECK(Width, width)
	CHECK(Height, height)
	CHECK(MipLevels, mipCount)

	if (inputDesc.Format != createInfoFormat) {
		FAIL("Format");
	}

	// CHECK_ADV(SampleDesc.Count, SampleCount);
	// CHECK_ADV(SampleDesc.Quality);
#undef CHECK
#undef FAIL

	return usable;
}

bool DX11Compositor::GetFormatInfo(DXGI_FORMAT format, DX11Compositor::DxgiFormatInfo& out)
{
#define DEF_FMT_BASE(typeless, linear, srgb, bpp, bpc, channels)            \
	{                                                                       \
		out = DxgiFormatInfo{ srgb, linear, typeless, bpp, bpc, channels }; \
		return true;                                                        \
	}

#define DEF_FMT_NOSRGB(name, bpp, bpc, channels) \
	case name##_TYPELESS:                        \
	case name##_UNORM:                           \
		DEF_FMT_BASE(name##_TYPELESS, name##_UNORM, DXGI_FORMAT_UNKNOWN, bpp, bpc, channels)

#define DEF_FMT(name, bpp, bpc, channels) \
	case name##_TYPELESS:                 \
	case name##_UNORM:                    \
	case name##_UNORM_SRGB:               \
		DEF_FMT_BASE(name##_TYPELESS, name##_UNORM, name##_UNORM_SRGB, bpp, bpc, channels)

#define DEF_FMT_UNORM(linear, bpp, bpc, channels) \
	case linear:                                  \
		DEF_FMT_BASE(DXGI_FORMAT_UNKNOWN, linear, DXGI_FORMAT_UNKNOWN, bpp, bpc, channels)

	// Note that this *should* have pretty much all the types we'll ever see in games
	// Filtering out the non-typeless and non-unorm/srgb types, this is all we're left with
	// (note that types that are only typeless and don't have unorm/srgb variants are dropped too)
	switch (format) {
		// The relatively traditional 8bpp 32-bit types
		DEF_FMT(DXGI_FORMAT_R8G8B8A8, 32, 8, 4)
		DEF_FMT(DXGI_FORMAT_B8G8R8A8, 32, 8, 4)
		DEF_FMT(DXGI_FORMAT_B8G8R8X8, 32, 8, 3)

		// Some larger linear-only types
		DEF_FMT_NOSRGB(DXGI_FORMAT_R16G16B16A16, 64, 16, 4)
		DEF_FMT_NOSRGB(DXGI_FORMAT_R10G10B10A2, 32, 10, 4)

		// A jumble of other weird types
		DEF_FMT_UNORM(DXGI_FORMAT_B5G6R5_UNORM, 16, 5, 3)
		DEF_FMT_UNORM(DXGI_FORMAT_B5G5R5A1_UNORM, 16, 5, 4)
		DEF_FMT_UNORM(DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM, 32, 10, 4)
		DEF_FMT_UNORM(DXGI_FORMAT_B4G4R4A4_UNORM, 16, 4, 4)
		// BC1 is deliberately absent: a block compressed format cannot be a render target, so a
		// swapchain made in it fails at the render target view (The Thrill of the Fight submits one)

	default:
		// Unknown type
		return false;
	}

#undef DEF_FMT
#undef DEF_FMT_NOSRGB
#undef DEF_FMT_BASE
#undef DEF_FMT_UNORM
}

#endif
