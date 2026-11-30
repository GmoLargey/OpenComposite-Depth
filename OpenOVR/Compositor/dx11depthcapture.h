#pragma once

#if defined(SUPPORT_DX) && defined(SUPPORT_DX11)

#include <d3d11_1.h>

#include <cstdint>
#include <unordered_map>
#include <vector>

/**
 * A sampleable copy of a depth pass, ready to be written into an OpenXR depth swapchain.
 * Valid until the frame finishes (both eyes submitted).
 */
struct DepthSource {
	ID3D11ShaderResourceView* srv = nullptr;
	UINT width = 0, height = 0, samples = 1;
	uint32_t draws = 0;
	float clearValue = 1.0f;
	bool clearKnown = false;
};

/**
 * Captures the depth buffer a D3D11 game renders each eye with, for games that don't pass depth to
 * IVRCompositor::Submit.
 *
 * It hooks the immediate context (vtable patch) and splits the work done on every depth buffer into "passes",
 * each running from one ClearDepthStencilView to the next. A pass that had enough draws, on a depth buffer with
 * the eye texture's aspect ratio, is copied before it gets cleared, so games that reuse one depth buffer for
 * both eyes still work. When an eye is submitted, the pass rendered for it is picked: one whose colour target
 * was the submitted texture if there is one, otherwise by order (the first eye takes the first half of the
 * frame's passes, the second eye the rest).
 */
class DX11DepthCapture {
public:
	/**
	 * Get the capture for this device, creating it the first time. With installHooks it also starts watching
	 * the game's rendering (otherwise only game-provided depth textures can be used).
	 */
	static DX11DepthCapture* Get(ID3D11Device* device, bool installHooks);

	/**
	 * Called when the game submits an eye. If provided is set (Submit_TextureWithDepth) that texture is used,
	 * otherwise the captured pass for this eye. Returns false if there's no depth for this eye.
	 */
	bool OnSubmit(int eye, ID3D11Texture2D* colour, ID3D11Texture2D* provided, DepthSource& out);

	/**
	 * Write a depth source into a depth-stencil view (an OpenXR depth swapchain image) of size dstW x dstH.
	 * srcRect is the normalised (u0, v0, u1, v1) region of the source to use, flipV flips it vertically.
	 * Leaves the game's pipeline state untouched.
	 */
	void Draw(const DepthSource& src, ID3D11DepthStencilView* dst, UINT dstW, UINT dstH, const float srcRect[4], bool flipV);

	// Set while OpenComposite itself is using the context, so our own calls aren't tracked
	static int internalCalls;

	// Hook bodies
	void HookSetTargets(ID3D11DeviceContext* ctx, UINT numViews, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv);
	void HookDraw();
	void HookClearDepth(ID3D11DepthStencilView* dsv, UINT flags, float depth);
	void HookColourOut(ID3D11Resource* dst, const char* how);

	ID3D11DeviceContext* GetContext() { return context; }

private:
	DX11DepthCapture(ID3D11Device* device);
	~DX11DepthCapture() = delete;

	struct Entry {
		ID3D11Texture2D* tex = nullptr; // referenced
		D3D11_TEXTURE2D_DESC desc{};
		DXGI_FORMAT typeless = DXGI_FORMAT_UNKNOWN, srvFormat = DXGI_FORMAT_UNKNOWN;
		uint32_t draws = 0;
		uint64_t passStart = 0;
		float clearValue = 1.0f;
		bool clearKnown = false;
		std::vector<ID3D11Resource*> colours; // colour targets drawn to during this pass (not referenced)
		uint32_t snappedDraws = 0; // draw count when this pass was last copied
		uint64_t lastSeenFrame = 0;
	};

	struct Snapshot {
		ID3D11Texture2D* tex = nullptr;
		ID3D11ShaderResourceView* srv = nullptr;
		UINT width = 0, height = 0, samples = 1;
		UINT quality = 0; // MSAA quality level: CopyResource does nothing unless it matches the source's
		DXGI_FORMAT typeless = DXGI_FORMAT_UNKNOWN;
		bool inUse = false;

		ID3D11Resource* source = nullptr; // not referenced, only for logging
		uint64_t passStart = 0;
		uint32_t draws = 0;
		float clearValue = 1.0f;
		bool clearKnown = false;
		std::vector<ID3D11Resource*> colours;
		uint64_t createdAt = 0; // submit counter when it was taken
		uint64_t createdSeq = 0; // order the snapshots were taken in
	};

	Entry* Track(ID3D11Resource* res);
	bool Matches(const Entry& e) const;
	int TakeSnapshot(Entry& e);
	int AllocSnapshot(UINT w, UINT h, UINT samples, UINT quality, DXGI_FORMAT typeless, DXGI_FORMAT srvFormat);
	void ResetFrame();
	bool CreateDrawResources();
	bool VerboseFrame() const { return verbose; }

	ID3D11Device* device = nullptr;
	ID3D11DeviceContext* context = nullptr;
	ID3D11DeviceContext1* context1 = nullptr;

	std::unordered_map<ID3D11Resource*, Entry> entries;
	Entry* bound = nullptr;
	std::vector<ID3D11Resource*> boundColours;
	bool boundColoursDirty = false;

	std::vector<Snapshot> pool;
	std::vector<int> frameSnaps;

	uint64_t seq = 0;
	uint64_t frame = 0;
	uint64_t submitCount = 0;
	uint64_t snapCounter = 0;

	// Textures the game has submitted as eyes, and the last eye-shaped depth buffer it bound
	std::vector<ID3D11Resource*> eyeTextures;
	Entry* lastMatching = nullptr;
	int eyesThisFrame = 0;
	int firstEyePick = -1;
	uint64_t firstEyeSubmit = 0;

	UINT eyeW = 0, eyeH = 0;

	bool hooksInstalled = false;
	bool verbose = false;
	int verboseLines = 0;
	int lastPick[2] = { -2, -2 };

	// Drawing into the depth swapchain
	bool drawResourcesOk = false;
	bool drawResourcesTried = false;
	ID3DDeviceContextState* drawState = nullptr;
	ID3D11VertexShader* vs = nullptr;
	ID3D11PixelShader* ps = nullptr;
	ID3D11PixelShader* psMS = nullptr;
	ID3D11Buffer* cb = nullptr;
	ID3D11DepthStencilState* dss = nullptr;
	ID3D11RasterizerState* rs = nullptr;

	friend void InstallDepthHooks(DX11DepthCapture* cap);
	friend void RecheckDepthHooks(DX11DepthCapture* cap);
};

#endif
