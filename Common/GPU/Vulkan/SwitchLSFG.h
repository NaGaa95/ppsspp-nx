#pragma once

#include <cstdint>
#include <vulkan/vulkan_core.h>

#include "Common/GPU/SwitchLSFGScheduler.h"

// Lossless.dll: the one in sdmc:/config/lsfg/, the folder homebrew share, else the one in PPSSPP's own folder.
const char* SwitchLSFG_DllPath();
bool SwitchLSFG_DllInstalled();
// Whether it has shaders in half precision: Lossless Scaling 3.3 and later do not. Reads the file.
bool SwitchLSFG_DllHasFp16();
// Moves PPSSPP's own Lossless.dll to sdmc:/config/lsfg/, unless one is there already.
void SwitchLSFG_ShareDll();

void SwitchLSFG_Configure(bool prepared, float flowScale, bool performanceMode, bool deko3d = false, bool fp16 = false);
// Published by emulation frame timing; render threads consume this atomically.
void SwitchLSFG_SetFastForward(bool fastForward);
// Published by sceDisplay when a distinct (really dirty) PSP frame is flipped.
void SwitchLSFG_NoteUniqueFrame();
uint64_t SwitchLSFG_GetUniqueFrameCount();
// Returns true if the current present is a distinct frame (or outside gameplay), updating `lastSeq`.
bool SwitchLSFG_ConsumeUniqueFrame(uint64_t& lastSeq);
// Convenience wrapper for SaltyNX reporting (tracks its own sequence and passes through outside gameplay).
bool SwitchLSFG_ShouldReportSaltyNX();

struct SwitchLSFGDekoState {
	bool enabled = false, active = false, resetSession = false;
	uint32_t speedControlState = 0;
	float flowScale = 0.25f;
	bool performance = true;
	bool lsfg4 = false;  // LSFG 4 if Lossless.dll has it, else LSFG 3.1
	bool highRefresh = false;  // the 120 Hz output option (Switch 2)
	SwitchLSFGMode mode = SwitchLSFGMode::Adaptive;
	uint32_t multiplier = 2;
	uint32_t targetFps = 0;
	bool fp16 = false;
};
SwitchLSFGDekoState SwitchLSFG_PollDeko();
void SwitchLSFG_SetDekoStatus(bool available, bool highRate, bool preparing = false);

// Open MAKO post-processing settings (independent of LSFG and Lossless.dll).
struct SwitchMakoPostConfig {
	bool scalerEnabled = false;
	uint32_t scalerSharpness = 50;  // 0..100
	bool smaaEnabled = false;
};
SwitchMakoPostConfig SwitchLSFG_GetMakoPostConfig();

void SwitchLSFG_SetLastGeneratedCount(uint32_t count);
uint32_t SwitchLSFG_TakeLastGeneratedCount();

bool SwitchLSFG_WantsFp16();
bool SwitchLSFG_PrepareDeviceFeatures(VkPhysicalDevice physicalDevice, void*& featureChain,
	VkPhysicalDeviceTimelineSemaphoreFeatures& timelineFeature,
	VkPhysicalDeviceShaderFloat16Int8Features* fp16Feature = nullptr,
	bool fp16ExtensionEnabled = false);
void SwitchLSFG_SetDevice(VkInstance instance, VkPhysicalDevice physicalDevice, VkDevice device,
	VkQueue queue, uint32_t queueFamily, PFN_vkGetInstanceProcAddr getInstanceProcAddr);
void SwitchLSFG_ResetDevice();

bool SwitchLSFG_AdjustSwapchainCreateInfo(bool mainWindow, VkSwapchainCreateInfoKHR& createInfo,
	const VkSurfaceCapabilitiesKHR& capabilities);
void SwitchLSFG_AttachSwapchain(bool mainWindow, VkSwapchainKHR swapchain, VkExtent2D extent,
	const VkImage* images, uint32_t imageCount, bool compatible);
void SwitchLSFG_DetachSwapchain(VkSwapchainKHR swapchain);

bool SwitchLSFG_Present(VkQueue queue, const VkPresentInfoKHR& presentInfo, VkResult& result);

bool SwitchLSFG_IsPrepared();
bool SwitchLSFG_IsInstalled();
bool SwitchLSFG_IsAvailable();
bool SwitchLSFG_IsPreparing();
bool SwitchLSFG_IsEnabled();
bool SwitchLSFG_IsHighRatePassthrough();
SwitchLSFGMode SwitchLSFG_GetMode();
uint32_t SwitchLSFG_GetMultiplier();
uint32_t SwitchLSFG_GetTargetFps();
bool SwitchLSFG_RequestEnabled(bool enabled);
void SwitchLSFG_ResetSession();
