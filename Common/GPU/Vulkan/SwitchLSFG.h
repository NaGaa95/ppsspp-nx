#pragma once

#include <vulkan/vulkan_core.h>

// Lossless.dll: the one in sdmc:/config/lsfg/, the folder homebrew share, else the one in PPSSPP's own folder.
const char* SwitchLSFG_DllPath();
bool SwitchLSFG_DllInstalled();
// Moves PPSSPP's own Lossless.dll to sdmc:/config/lsfg/, unless one is there already.
void SwitchLSFG_ShareDll();

void SwitchLSFG_Configure(bool prepared, float flowScale, bool performanceMode, bool deko3d = false);
// Published by emulation frame timing; render threads consume this atomically.
void SwitchLSFG_SetFastForward(bool fastForward);

struct SwitchLSFGDekoState {
	bool enabled = false, active = false, resetSession = false;
	uint32_t speedControlState = 0;
	float flowScale = 0.25f;
	bool performance = true;
	bool highRefresh = false;  // the 120 Hz output option (Switch 2)
};
SwitchLSFGDekoState SwitchLSFG_PollDeko();
void SwitchLSFG_SetDekoStatus(bool available, bool highRate);

bool SwitchLSFG_PrepareDeviceFeatures(VkPhysicalDevice physicalDevice, void*& featureChain,
	VkPhysicalDeviceTimelineSemaphoreFeatures& timelineFeature);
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
bool SwitchLSFG_IsEnabled();
bool SwitchLSFG_IsHighRatePassthrough();
// Whether frame generation doubles a game at sourceFPS: 30 FPS, and 50/60 FPS at 120 Hz (Switch 2).
bool SwitchLSFG_DoublesSourceRate(float sourceFPS);
bool SwitchLSFG_RequestEnabled(bool enabled, float sourceFPS);
void SwitchLSFG_ResetSession();
