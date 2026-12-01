#pragma once
#include "../OpenOVR/Drivers/Backend.h"

// Since we're not importing stdafx, add another nasty little hack
#ifndef _WIN32
#include "../OpenOVR/linux_funcs.h"
#endif

namespace DrvOpenXR {
IBackend* CreateOpenXRBackend(const char* startupInfo);
void GetXRAppName(char (&appName)[128]);

// The view an eye will be submitted with this frame, for OC_GetSubmitView: space handle, display time,
// pose as qx qy qz qw px py pz, FOV as left right up down (radians). False if not settled yet.
bool GetSubmitView(int eye, uint64_t* space, int64_t* time, float pose[7], float fov[4]);
}; // namespace DrvOpenXR
