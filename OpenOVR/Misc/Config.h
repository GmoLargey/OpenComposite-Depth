#pragma once

class Config {
public:
	Config();
	~Config();

	bool RenderCustomHands() const { return renderCustomHands; }
	vr::HmdColor_t HandColour() const { return handColour; }
	float SupersampleRatio() const { return supersampleRatio; }
	bool Haptics() const { return haptics; }
	bool AdmitUnknownProps() const { return admitUnknownProps; }
	inline bool LogGetTrackedProperty() const { return logGetTrackedProperty; }
	inline bool StopOnSoftAbort() const { return stopOnSoftAbort; }
	inline bool DX10Mode() const { return dx10Mode; }
	inline bool EnableHiddenMeshFix() const { return enableHiddenMeshFix; }
	inline bool InvertUsingShaders() const { return invertUsingShaders; }
	inline bool InitUsingVulkan() const { return initUsingVulkan; }
	float HiddenMeshVerticalScale() const { return hiddenMeshVerticalScale; }
	inline bool LogAllOpenVRCalls() const { return logAllOpenVRCalls; }
	inline bool StickDeflectPressesTouchpad() const { return stickDeflectPressesTouchpad; }
	inline bool ControllersAtStartup() const { return controllersAtStartup; }
	inline bool BackgroundAsScene() const { return backgroundAsScene; }
	inline bool HmdAsIndex() const { return hmdAsIndex; }

	// Depth submission (XR_KHR_composition_layer_depth)
	inline bool DepthSubmit() const { return depthSubmit; }
	inline bool DepthCapture() const { return depthCapture; }
	inline int DepthMinDraws() const { return (int)depthMinDraws; }
	inline float DepthNear() const { return depthNear; }
	inline float DepthFar() const { return depthFar; }
	inline int DepthReversed() const { return (int)depthReversed; }
	inline bool DepthLog() const { return depthLog; }

private:
	static int ini_handler(
	    void* user, const char* section,
	    const char* name, const char* value,
	    int lineno);

	bool renderCustomHands = true;
	vr::HmdColor_t handColour = vr::HmdColor_t{ 0.3f, 0.3f, 0.3f, 1 };
	float supersampleRatio = 1.0f;
	bool haptics = true;
	bool admitUnknownProps = false;
	bool logGetTrackedProperty = false;
	bool stopOnSoftAbort = false;
	bool dx10Mode = false;
	bool enableHiddenMeshFix = true;
	bool invertUsingShaders = false;
	bool initUsingVulkan = false;
	float hiddenMeshVerticalScale = 1.0f;
	bool logAllOpenVRCalls = false;
	bool stickDeflectPressesTouchpad = false;
	bool controllersAtStartup = false;
	bool backgroundAsScene = false;
	bool hmdAsIndex = false;

	bool depthSubmit = true; // send depth to the runtime when we have it
	bool depthCapture = true; // capture the game's depth buffer (D3D11) when it doesn't submit one itself
	float depthMinDraws = 20; // a depth pass needs at least this many draws to be a candidate
	float depthNear = 0; // override near plane (metres), 0 = use the game's GetProjectionMatrix value
	float depthFar = 0; // override far plane (metres), 0 = use the game's GetProjectionMatrix value
	float depthReversed = -1; // -1 auto (from depth clear value), 0 standard, 1 reversed-Z
	bool depthLog = false; // log the D3D11 depth pass sequence every 600 frames
};

extern Config oovr_global_configuration;
