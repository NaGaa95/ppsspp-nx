#include "Common/GPU/Vulkan/SwitchLSFG.h"
#include "Core/Config.h"
#include "Common/Log.h"
#include "Common/System/System.h"
#include "Core/System.h"

#include "Common/GPU/Vulkan/VulkanLoader.h"
#include "Common/GPU/Vulkan/lsfg/lsfg_bridge.h"
#if defined(__SWITCH2__)
#include "Common/nx2_platform.h"
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include <lsfg/dll.hpp>
#include <sys/stat.h>
#include <unistd.h>

namespace
{
constexpr const char* kShaderDllPath = "/switch/ppsspp-nx/lsfg/Lossless.dll";
// The folder homebrew share Lossless.dll in: looked in first.
constexpr const char* kSharedShaderDllPath = "sdmc:/config/lsfg/Lossless.dll";
#if defined(__SWITCH2__)
constexpr const char* kVkPipelineCachePath = "/switch/ppsspp-nx/cache/lsfg-vk-pipeline-cache-nx2.bin";
#else
constexpr const char* kVkPipelineCachePath = "/switch/ppsspp-nx/cache/lsfg-vk-pipeline-cache.bin";
#endif

std::atomic_bool s_prepared{false};
std::atomic_bool s_installed{false};
std::atomic_bool s_available{false};
std::atomic_bool s_preparing{false};
std::atomic_bool s_enabledRequested{false};
std::atomic_int s_sessionOverride{-1};
std::atomic_bool s_highRatePassthrough{false};
std::atomic_bool s_resetSessionRequested{false};
std::atomic_bool s_deko3d{false};
std::atomic_bool s_fp16Configured{false};
std::atomic_uint32_t s_lastGeneratedCount{0};
std::atomic_uint64_t s_uniqueFrameSeq{0};
std::atomic_uint64_t s_saltyLastUniqueSeq{0};
// Bit 0 is fast-forward; the remaining bits count speed-control transitions.
std::atomic_uint32_t s_speedControlState{0};

float s_flowScale = 0.25f;
bool s_performanceMode = true;
bool s_lsfg4 = false;
uint32_t s_runtimeCapacity = 0;
bool s_runtimeFp16 = false;
bool s_deviceFeatureEnabled = false;
bool s_deviceFp16Enabled = false;
VkInstance s_instance = VK_NULL_HANDLE;
VkPhysicalDevice s_physicalDevice = VK_NULL_HANDLE;
VkDevice s_device = VK_NULL_HANDLE;
VkQueue s_queue = VK_NULL_HANDLE;
uint32_t s_queueFamily = VK_QUEUE_FAMILY_IGNORED;
PFN_vkGetInstanceProcAddr s_getInstanceProcAddr = nullptr;

VkSwapchainKHR s_swapchain = VK_NULL_HANDLE;
VkExtent2D s_extent{};
std::vector<VkImage> s_swapchainImages;
bool s_swapchainCompatible = false;
LsfgNxRuntime* s_runtime = nullptr;
bool s_initAttempted = false;
bool s_generatedLast = false;
uint64_t s_vkLastUniqueSeq = 0;

SwitchLSFGScheduler s_scheduler;

// The optical-flow resolution: quarter, half or full.
float FlowScale(float configured) {
	return configured >= 1.0f ? 1.0f : configured >= 0.5f ? 0.5f : 0.25f;
}

SwitchLSFGMode ConfiguredMode() {
	return g_Config.iSwitchFrameGenerationMode == static_cast<int>(SwitchLSFGMode::Fixed)
		? SwitchLSFGMode::Fixed
		: SwitchLSFGMode::Adaptive;
}

uint32_t ConfiguredMultiplier() {
	return static_cast<uint32_t>(std::clamp(g_Config.iSwitchFrameGenerationMultiplier, 2, 4));
}

uint32_t ConfiguredTargetFps() {
	const int configured = g_Config.iSwitchFrameGenerationTargetFps;
	if (configured <= 0)
		return 0u;
#if defined(__SWITCH2__)
	return static_cast<uint32_t>(std::clamp(configured, 40, 120));
#else
	return static_cast<uint32_t>(std::clamp(configured, 40, 60));
#endif
}

bool ConfiguredFp16() {
#if defined(__SWITCH2__)
	return g_Config.bSwitchFrameGenerationFp16;
#else
	return false;
#endif
}

bool FileReadable(const char* path)
{
	FILE* file = std::fopen(path, "rb");
	if (!file)
		return false;
	std::fclose(file);
	return true;
}

bool EnableNvkNoCbuf()
{
	const char* current = std::getenv("NVK_DEBUG");
	if (current && std::strstr(current, "no_cbuf"))
		return true;
	const std::string value = current && *current ? std::string(current) + ",no_cbuf" : "no_cbuf";
	return setenv("NVK_DEBUG", value.c_str(), 1) == 0;
}

void DestroyRuntime()
{
	if (!s_runtime)
		return;
	lsfg_nx_destroy(s_runtime);
	s_runtime = nullptr;
	s_runtimeCapacity = 0;
	s_generatedLast = false;
}

void ResetTiming()
{
	s_scheduler.Reset();
	s_generatedLast = false;
	s_highRatePassthrough.store(false, std::memory_order_release);
}

void ResetSwapchain()
{
	DestroyRuntime();
	s_swapchain = VK_NULL_HANDLE;
	s_extent = {};
	s_swapchainImages.clear();
	s_swapchainCompatible = false;
	s_initAttempted = false;
	s_available.store(false, std::memory_order_release);
	ResetTiming();
}

uint64_t MonotonicNs()
{
	return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
		std::chrono::steady_clock::now().time_since_epoch()).count());
}

// A 50/60 FPS game is doubled only at 120 Hz (handheld): Vulkan keeps the TV's mode docked (the 120 Hz option is Drako3D's).
uint32_t CurrentDisplayRefreshHz()
{
#if defined(__SWITCH2__)
	return static_cast<uint32_t>(std::max(60, nx2DisplayRefreshRate()));
#else
	return 60u;
#endif
}

bool TryCreateRuntime(VkQueue queue, float flowScale, bool performanceMode, bool lsfg4, uint32_t capacity)
{
#if defined(__SWITCH2__)
	const bool allowFp16 = s_fp16Configured.load(std::memory_order_acquire) && s_deviceFp16Enabled;
#else
	const bool allowFp16 = false;
#endif
	if (s_runtime &&
		(s_runtimeCapacity != capacity || s_flowScale != flowScale ||
			s_performanceMode != performanceMode || s_lsfg4 != lsfg4 || s_runtimeFp16 != allowFp16))
	{
		DestroyRuntime();
		s_initAttempted = false;
	}
	if (s_runtime)
		return true;
	if (s_initAttempted || !s_swapchainCompatible || queue != s_queue ||
		!s_instance || !s_physicalDevice || !s_device || !s_getInstanceProcAddr ||
		s_swapchainImages.size() < 3)
		return false;

	s_initAttempted = true;
	LsfgNxCreateInfo info{
		.instance = s_instance,
		.physical_device = s_physicalDevice,
		.device = s_device,
		.queue = s_queue,
		.queue_family_index = s_queueFamily,
		.get_instance_proc_addr = s_getInstanceProcAddr,
		.swapchain = s_swapchain,
		.extent = s_extent,
		.swapchain_images = s_swapchainImages.data(),
		.swapchain_image_count = static_cast<uint32_t>(s_swapchainImages.size()),
		.shader_dll_path = SwitchLSFG_DllPath(),
		.pipeline_cache_path = kVkPipelineCachePath,
		.flow_scale = flowScale,
		.performance_mode = performanceMode,
		.max_generated_frames = capacity,
		.allow_fp16 = allowFp16,
		.allow_lsfg4 = lsfg4,
	};
	s_runtime = lsfg_nx_create(&info);
	if (s_runtime)
	{
		s_flowScale = flowScale;
		s_performanceMode = performanceMode;
		s_lsfg4 = lsfg4;
		s_runtimeCapacity = capacity;
		s_runtimeFp16 = allowFp16;
	}
	return s_runtime != nullptr;
}
} // namespace

const char* SwitchLSFG_DllPath()
{
	return !FileReadable(kSharedShaderDllPath) && FileReadable(kShaderDllPath) ? kShaderDllPath : kSharedShaderDllPath;
}

bool SwitchLSFG_DllInstalled()
{
	return FileReadable(kSharedShaderDllPath) || FileReadable(kShaderDllPath);
}

bool SwitchLSFG_DllHasFp16()
{
	return lsfg::dll_has_half_precision(SwitchLSFG_DllPath());
}

void SwitchLSFG_ShareDll()
{
	if (FileReadable(kSharedShaderDllPath) || !FileReadable(kShaderDllPath))
		return;
	mkdir("sdmc:/config", 0777);
	mkdir("sdmc:/config/lsfg", 0777);
	if (std::rename(kShaderDllPath, kSharedShaderDllPath) == 0)
		rmdir("/switch/ppsspp-nx/lsfg");  // stays when something else is in it
}

void SwitchLSFG_Configure(bool prepared, float flowScale, bool performanceMode, bool deko3d, bool fp16) {
	s_flowScale = FlowScale(flowScale);
	s_performanceMode = performanceMode;
#if defined(__SWITCH2__)
	s_fp16Configured.store(fp16, std::memory_order_release);
#else
	(void)fp16;
	s_fp16Configured.store(false, std::memory_order_release);
#endif
	const bool installed = SwitchLSFG_DllInstalled();
	s_installed.store(installed, std::memory_order_release);
	s_deko3d.store(deko3d, std::memory_order_release);
	prepared = prepared && installed && (deko3d || EnableNvkNoCbuf());
	s_prepared.store(prepared, std::memory_order_release);
	s_sessionOverride.store(-1, std::memory_order_release);
	s_enabledRequested.store(false, std::memory_order_release);
	s_available.store(deko3d && prepared, std::memory_order_release);
	s_preparing.store(false, std::memory_order_release);
	s_highRatePassthrough.store(false, std::memory_order_release);
	s_resetSessionRequested.store(false, std::memory_order_release);
	s_speedControlState.store(0, std::memory_order_release);
	s_lastGeneratedCount.store(0, std::memory_order_release);
	s_uniqueFrameSeq.store(0, std::memory_order_release);
	s_saltyLastUniqueSeq.store(0, std::memory_order_release);
	s_vkLastUniqueSeq = 0;
	s_scheduler.Reset();
}

void SwitchLSFG_SetFastForward(bool fastForward) {
	uint32_t state = s_speedControlState.load(std::memory_order_relaxed);
	while (((state & 1) != 0) != fastForward) {
		const uint32_t next = ((state + 2) & ~1u) | (fastForward ? 1u : 0u);
		if (s_speedControlState.compare_exchange_weak(state, next, std::memory_order_release, std::memory_order_relaxed)) {
			break;
		}
	}
}

void SwitchLSFG_NoteUniqueFrame() {
	s_uniqueFrameSeq.fetch_add(1, std::memory_order_release);
}

uint64_t SwitchLSFG_GetUniqueFrameCount() {
	return s_uniqueFrameSeq.load(std::memory_order_acquire);
}

bool SwitchLSFG_ConsumeUniqueFrame(uint64_t& lastSeq) {
	const uint64_t seq = s_uniqueFrameSeq.load(std::memory_order_acquire);
	if (seq == 0) {
		lastSeq = 0;
		return true;
	}
	if (seq == lastSeq) {
		return false;
	}
	lastSeq = seq;
	return true;
}

bool SwitchLSFG_ShouldReportSaltyNX() {
	if (GetUIState() != UISTATE_INGAME) {
		return true;
	}
	const uint64_t seq = s_uniqueFrameSeq.load(std::memory_order_acquire);
	if (seq == 0) {
		s_saltyLastUniqueSeq.store(0, std::memory_order_relaxed);
		return true;
	}
	const uint64_t prev = s_saltyLastUniqueSeq.exchange(seq, std::memory_order_acq_rel);
	return seq != prev;
}

SwitchMakoPostConfig SwitchLSFG_GetMakoPostConfig() {
	SwitchMakoPostConfig cfg;
	cfg.scalerEnabled = g_Config.bSwitchMakoScaler;
	cfg.scalerSharpness = static_cast<uint32_t>(std::clamp(g_Config.iSwitchMakoScalerSharpness, 0, 100));
	cfg.smaaEnabled = g_Config.bSwitchMakoSMAA;
	return cfg;
}

void SwitchLSFG_SetLastGeneratedCount(uint32_t count) {
	s_lastGeneratedCount.store(count, std::memory_order_release);
}

uint32_t SwitchLSFG_TakeLastGeneratedCount() {
	return s_lastGeneratedCount.exchange(0, std::memory_order_acq_rel);
}

bool SwitchLSFG_WantsFp16() {
#if defined(__SWITCH2__)
	return s_prepared.load(std::memory_order_acquire) && s_fp16Configured.load(std::memory_order_acquire);
#else
	return false;
#endif
}

bool SwitchLSFG_PrepareDeviceFeatures(VkPhysicalDevice physicalDevice, void*& featureChain,
	VkPhysicalDeviceTimelineSemaphoreFeatures& timelineFeature,
	VkPhysicalDeviceShaderFloat16Int8Features* fp16Feature,
	bool fp16ExtensionEnabled)
{
	s_deviceFeatureEnabled = false;
	s_deviceFp16Enabled = false;
	if (!s_prepared.load(std::memory_order_acquire) || s_deko3d.load(std::memory_order_acquire)) {
		return false;
	}

	VkPhysicalDeviceProperties properties{};
	vkGetPhysicalDeviceProperties(physicalDevice, &properties);
	if (properties.apiVersion < VK_API_VERSION_1_2)
		return false;

	VkPhysicalDeviceTimelineSemaphoreFeatures supported{
		.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES,
	};
	VkPhysicalDeviceShaderFloat16Int8Features supportedFp16{
		.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES,
	};
#if defined(__SWITCH2__)
	const bool wantFp16 = fp16Feature != nullptr && SwitchLSFG_WantsFp16();
	if (wantFp16) {
		supported.pNext = &supportedFp16;
	}
#else
	(void)fp16Feature;
	(void)fp16ExtensionEnabled;
#endif
	VkPhysicalDeviceFeatures2 features{
		.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
		.pNext = &supported,
	};
	vkGetPhysicalDeviceFeatures2(physicalDevice, &features);
	if (!supported.timelineSemaphore)
		return false;

	timelineFeature = {
		.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES,
		.pNext = featureChain,
		.timelineSemaphore = VK_TRUE,
	};
	featureChain = &timelineFeature;

#if defined(__SWITCH2__)
	if (wantFp16 && supportedFp16.shaderFloat16 &&
		(properties.apiVersion >= VK_API_VERSION_1_2 || fp16ExtensionEnabled)) {
		*fp16Feature = {
			.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES,
			.pNext = featureChain,
			.shaderFloat16 = VK_TRUE,
			.shaderInt8 = VK_FALSE,
		};
		featureChain = fp16Feature;
		s_deviceFp16Enabled = true;
	}
#endif
	s_deviceFeatureEnabled = true;
	return true;
}

void SwitchLSFG_SetDevice(VkInstance instance, VkPhysicalDevice physicalDevice, VkDevice device,
	VkQueue queue, uint32_t queueFamily, PFN_vkGetInstanceProcAddr getInstanceProcAddr)
{
	s_instance = instance;
	s_physicalDevice = physicalDevice;
	s_device = device;
	s_queue = queue;
	s_queueFamily = queueFamily;
	s_getInstanceProcAddr = getInstanceProcAddr;
	if (!s_deviceFeatureEnabled)
		s_available.store(false, std::memory_order_release);
}

void SwitchLSFG_ResetDevice()
{
	ResetSwapchain();
	s_instance = VK_NULL_HANDLE;
	s_physicalDevice = VK_NULL_HANDLE;
	s_device = VK_NULL_HANDLE;
	s_queue = VK_NULL_HANDLE;
	s_queueFamily = VK_QUEUE_FAMILY_IGNORED;
	s_getInstanceProcAddr = nullptr;
	s_deviceFeatureEnabled = false;
	s_deviceFp16Enabled = false;
	s_enabledRequested.store(false, std::memory_order_release);
	s_preparing.store(false, std::memory_order_release);
}

bool SwitchLSFG_AdjustSwapchainCreateInfo(bool mainWindow, VkSwapchainCreateInfoKHR& createInfo,
	const VkSurfaceCapabilitiesKHR& capabilities)
{
	if (!mainWindow || !s_prepared.load(std::memory_order_acquire) || !s_deviceFeatureEnabled ||
		!s_installed.load(std::memory_order_acquire))
		return false;

	constexpr VkImageUsageFlags transferUsage =
		VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
	if ((capabilities.supportedUsageFlags & transferUsage) != transferUsage)
		return false;

	VkFormatProperties swapchainProperties{};
	VkFormatProperties rgbaProperties{};
	vkGetPhysicalDeviceFormatProperties(s_physicalDevice, createInfo.imageFormat, &swapchainProperties);
	vkGetPhysicalDeviceFormatProperties(s_physicalDevice, VK_FORMAT_R8G8B8A8_UNORM, &rgbaProperties);
	constexpr VkFormatFeatureFlags copyFeatures =
		VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
	if ((swapchainProperties.optimalTilingFeatures & copyFeatures) != copyFeatures ||
		(rgbaProperties.optimalTilingFeatures & copyFeatures) != copyFeatures)
		return false;

	createInfo.imageUsage |= transferUsage;
	uint32_t desiredImages = createInfo.minImageCount + 2;
	if (capabilities.maxImageCount)
		desiredImages = std::min(desiredImages, capabilities.maxImageCount);
	createInfo.minImageCount = std::max(createInfo.minImageCount, desiredImages);
	createInfo.presentMode = VK_PRESENT_MODE_FIFO_KHR;
	return true;
}

void SwitchLSFG_AttachSwapchain(bool mainWindow, VkSwapchainKHR swapchain, VkExtent2D extent,
	const VkImage* images, uint32_t imageCount, bool compatible)
{
	if (!mainWindow)
		return;
	ResetSwapchain();
	s_swapchain = swapchain;
	s_extent = extent;
	s_swapchainCompatible = compatible && imageCount >= 3;
	if (images && imageCount)
		s_swapchainImages.assign(images, images + imageCount);
	s_available.store(s_swapchainCompatible, std::memory_order_release);
}

void SwitchLSFG_DetachSwapchain(VkSwapchainKHR swapchain)
{
	if (swapchain && swapchain == s_swapchain)
		ResetSwapchain();
}

bool SwitchLSFG_Present(VkQueue queue, const VkPresentInfoKHR& presentInfo, VkResult& result)
{
	const bool resetSession = s_resetSessionRequested.exchange(false, std::memory_order_acq_rel);
	if (resetSession)
	{
		DestroyRuntime();
		s_initAttempted = false;
		s_vkLastUniqueSeq = 0;
		ResetTiming();
	}

	const bool generatedLast = std::exchange(s_generatedLast, false);
	if (!s_swapchainCompatible || presentInfo.swapchainCount != 1 || !presentInfo.pSwapchains ||
		presentInfo.pSwapchains[0] != s_swapchain)
		return false;

	const int sessionOverride = s_sessionOverride.load(std::memory_order_acquire);
	const bool enabled = s_prepared.load(std::memory_order_acquire) &&
		(sessionOverride == 1 || (sessionOverride != 0 && g_Config.bSwitchFrameGeneration));
	const bool inGame = GetUIState() == UISTATE_INGAME;
	const uint32_t speedControlState = s_speedControlState.load(std::memory_order_acquire);
	const bool fastForward = (speedControlState & 1) != 0;
	const bool requested = enabled && inGame && !fastForward;
	const float flowScale = FlowScale(g_Config.fSwitchFrameGenerationFlowScale);
	const bool performanceMode = g_Config.bSwitchFrameGenerationPerformance;

	SwitchLSFGSchedulerConfig schedCfg;
	schedCfg.mode = ConfiguredMode();
	schedCfg.multiplier = ConfiguredMultiplier();
	schedCfg.targetFps = ConfiguredTargetFps();
	schedCfg.displayRefreshHz = CurrentDisplayRefreshHz();
	s_scheduler.Configure(schedCfg);

	s_enabledRequested.store(enabled, std::memory_order_release);

	const bool newRealFrame = !inGame ? true : SwitchLSFG_ConsumeUniqueFrame(s_vkLastUniqueSeq);
	const double nowSec = static_cast<double>(MonotonicNs()) * 1e-9;
	const SwitchLSFGFramePlan plan = s_scheduler.Evaluate(
		nowSec, requested, newRealFrame, speedControlState, resetSession);

	if (!requested)
	{
		if (!enabled || !inGame) {
			DestroyRuntime();
			s_initAttempted = false;
		} else if (s_runtime && plan.resetHistory) {
			lsfg_nx_reset_history(s_runtime);
		}
		s_highRatePassthrough.store(false, std::memory_order_release);
		SwitchLSFG_SetLastGeneratedCount(0);
		return false;
	}

	if (plan.highRatePassthrough && !plan.updateHistory)
	{
		s_highRatePassthrough.store(true, std::memory_order_release);
		SwitchLSFG_SetLastGeneratedCount(0);
		return false;
	}

	if (!plan.updateHistory)
	{
		s_highRatePassthrough.store(plan.highRatePassthrough, std::memory_order_release);
		SwitchLSFG_SetLastGeneratedCount(0);
		return false;
	}

	s_highRatePassthrough.store(plan.highRatePassthrough, std::memory_order_release);
	const uint32_t capacity = SwitchLSFGScheduler::RequiredGeneratedCapacity(schedCfg);
	const bool freshRuntime = !s_runtime;
	if (!TryCreateRuntime(queue, flowScale, performanceMode, g_Config.iSwitchFrameGenerationModel == 1, capacity))
	{
		s_available.store(false, std::memory_order_release);
		s_enabledRequested.store(false, std::memory_order_release);
		SwitchLSFG_SetLastGeneratedCount(0);
		return false;
	}
	if (!freshRuntime && (!generatedLast || plan.resetHistory)) {
		lsfg_nx_reset_history(s_runtime);
	}

	uint32_t generatedPresented = 0;
	if (lsfg_nx_present(s_runtime, queue, &presentInfo,
			plan.count > 0u ? plan.timestamps.data() : nullptr, plan.count,
			&generatedPresented, &result))
	{
		if (result == VK_ERROR_INITIALIZATION_FAILED) {
			DestroyRuntime();
			s_available.store(false, std::memory_order_release);
			s_enabledRequested.store(false, std::memory_order_release);
			SwitchLSFG_SetLastGeneratedCount(0);
			result = VK_ERROR_OUT_OF_DATE_KHR;
			return true;
		}
		SwitchLSFG_SetLastGeneratedCount(generatedPresented);
		s_generatedLast = true;
		return true;
	}

	SwitchLSFG_SetLastGeneratedCount(0);
	s_available.store(false, std::memory_order_release);
	s_enabledRequested.store(false, std::memory_order_release);
	return false;
}

bool SwitchLSFG_IsPrepared()
{
	return s_prepared.load(std::memory_order_acquire);
}

SwitchLSFGDekoState SwitchLSFG_PollDeko() {
	SwitchLSFGDekoState state;
	if (!s_deko3d.load(std::memory_order_acquire)) {
		return state;
	}
	const int sessionOverride = s_sessionOverride.load(std::memory_order_acquire);
	state.enabled = s_prepared.load(std::memory_order_acquire) &&
		(sessionOverride == 1 || (sessionOverride != 0 && g_Config.bSwitchFrameGeneration));
	state.speedControlState = s_speedControlState.load(std::memory_order_acquire);
	state.active = state.enabled && GetUIState() == UISTATE_INGAME && !(state.speedControlState & 1);
	state.flowScale = FlowScale(g_Config.fSwitchFrameGenerationFlowScale);
	state.performance = g_Config.bSwitchFrameGenerationPerformance;
	state.lsfg4 = g_Config.iSwitchFrameGenerationModel == 1;
	state.mode = ConfiguredMode();
	state.multiplier = ConfiguredMultiplier();
	state.targetFps = ConfiguredTargetFps();
	state.fp16 = ConfiguredFp16();
#if defined(__SWITCH2__)
	state.highRefresh = g_Config.bSwitchFrameGeneration120Hz;
#endif
	state.resetSession = s_resetSessionRequested.exchange(false, std::memory_order_acq_rel);
	s_enabledRequested.store(state.enabled, std::memory_order_release);
	return state;
}

void SwitchLSFG_SetDekoStatus(bool available, bool highRate, bool preparing) {
	if (!s_deko3d.load(std::memory_order_acquire)) {
		return;
	}
	s_available.store(available && s_prepared.load(std::memory_order_acquire), std::memory_order_release);
	s_highRatePassthrough.store(available && highRate, std::memory_order_release);
	s_preparing.store(available && preparing, std::memory_order_release);
	if (!available) {
		s_enabledRequested.store(false, std::memory_order_release);
		if (s_sessionOverride.load(std::memory_order_acquire) == 1) {
			s_sessionOverride.store(0, std::memory_order_release);
		}
	}
}

bool SwitchLSFG_IsInstalled()
{
	return s_installed.load(std::memory_order_acquire);
}

bool SwitchLSFG_IsAvailable()
{
	return s_available.load(std::memory_order_acquire);
}

bool SwitchLSFG_IsPreparing()
{
	return s_enabledRequested.load(std::memory_order_acquire) &&
		s_preparing.load(std::memory_order_acquire);
}

bool SwitchLSFG_IsEnabled()
{
	return s_enabledRequested.load(std::memory_order_acquire);
}

bool SwitchLSFG_IsHighRatePassthrough()
{
	return s_enabledRequested.load(std::memory_order_acquire) &&
		s_highRatePassthrough.load(std::memory_order_acquire);
}

SwitchLSFGMode SwitchLSFG_GetMode()
{
	return ConfiguredMode();
}

uint32_t SwitchLSFG_GetMultiplier()
{
	return ConfiguredMultiplier();
}

uint32_t SwitchLSFG_GetTargetFps()
{
	return ConfiguredTargetFps();
}

bool SwitchLSFG_RequestEnabled(bool enabled)
{
	if (enabled && !s_available.load(std::memory_order_acquire))
		return false;
	s_sessionOverride.store(enabled ? 1 : 0, std::memory_order_release);
	s_enabledRequested.store(enabled, std::memory_order_release);
	s_resetSessionRequested.store(true, std::memory_order_release);
	return true;
}

void SwitchLSFG_ResetSession()
{
	s_sessionOverride.store(-1, std::memory_order_release);
	s_enabledRequested.store(false, std::memory_order_release);
	s_preparing.store(false, std::memory_order_release);
	s_lastGeneratedCount.store(0, std::memory_order_release);
	s_uniqueFrameSeq.store(0, std::memory_order_release);
	s_saltyLastUniqueSeq.store(0, std::memory_order_release);
	s_resetSessionRequested.store(true, std::memory_order_release);
}
