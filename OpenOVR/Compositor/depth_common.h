#pragma once

// Shared state for depth submission (XR_KHR_composition_layer_depth).
// Platform-independent so DrvOpenXR and the HMD code can set it.

namespace oc_depth {

// True when XR_KHR_composition_layer_depth was enabled on the OpenXR instance.
extern bool extensionEnabled;

// The near/far planes the game last passed to IVRSystem::GetProjectionMatrix, per eye.
// Zero if the game never called it (eg it uses GetProjectionRaw and builds its own matrix).
extern float gameNear[2];
extern float gameFar[2];

// Set by the backend before each eye is handed to the compositor: true for the first eye of a frame
extern bool submitIsFirstEye;

} // namespace oc_depth
