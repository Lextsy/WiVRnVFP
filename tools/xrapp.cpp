// Minimal raw-Vulkan OpenXR application: clears the left eye red and the right
// eye green.
//
// WiVRn's server composites frames for an attached OpenXR application only:
// with nothing attached, Monado's main loop runs, the compositor renders
// nothing, and the wire to the headset carries control traffic alone. This is
// therefore the smoke test that proves the server encodes video, and it needs
// no headset-side client to be built.
//
// Build (one command, split here for readability; the loader's
// active_runtime.json lookup does not find the WiVRn driver, so point
// XR_RUNTIME_JSON at the build's manifest):
//
//	g++ -std=c++20 -O1 -DXR_USE_GRAPHICS_API_VULKAN
//	    -DXR_EXTENSION_PROTOTYPES tools/xrapp.cpp
//	    -o xrapp -lopenxr_loader -lvulkan
//
//	XR_RUNTIME_JSON=<build-server>/openxr_wivrn-dev.json ./xrapp [rate]
//
// Start the server first, then this: xrGetSystem blocks until a headset system
// exists, that is until a client is connected. `rate` (default 75) is the
// display refresh rate requested through XR_FB_display_refresh_rate: the
// server drives the encoder from the application's requested rate.

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#include <vulkan/vulkan.h>

#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

namespace
{

void log(const char * fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	std::vfprintf(stderr, fmt, ap);
	va_end(ap);
	std::fputc('\n', stderr);
	std::fflush(stderr);
}

[[noreturn]] void fail(const char * what, XrResult r)
{
	std::fprintf(stderr, "%s: XrResult %d\n", what, int(r));
	std::fflush(stderr);
	std::exit(EXIT_FAILURE);
}

[[noreturn]] void fail_vk(const char * what, VkResult r)
{
	std::fprintf(stderr, "%s: VkResult %d\n", what, int(r));
	std::fflush(stderr);
	std::exit(EXIT_FAILURE);
}

void check(XrResult r, const char * what)
{
	if (XR_FAILED(r))
		fail(what, r);
}

void check_vk(VkResult r, const char * what)
{
	if (r != VK_SUCCESS)
		fail_vk(what, r);
}

// The runtime extension entry points are not exported by the loader: they have
// to come from xrGetInstanceProcAddr.
using get_string_fn = XrResult(XRAPI_PTR *)(XrInstance, XrSystemId, uint32_t, uint32_t *, char *);

// The runtime hands Vulkan extensions as one space separated string.
std::vector<std::string> split_extensions(get_string_fn get, XrInstance instance, XrSystemId system)
{
	std::vector<std::string> result;
	if (get == nullptr)
		return result;
	uint32_t length = 0;
	if (XR_FAILED(get(instance, system, 0, &length, nullptr)) or length == 0)
		return result;
	std::vector<char> buffer(length);
	if (XR_FAILED(get(instance, system, length, &length, buffer.data())))
		return result;
	const char * start = buffer.data();
	for (const char * p = start;; ++p)
		if (*p == ' ' or *p == '\0')
		{
			if (p != start)
				result.emplace_back(start, p);
			start = p + 1;
			if (*p == '\0')
				break;
		}
	return result;
}

std::vector<const char *> pointers(const std::vector<std::string> & strings)
{
	std::vector<const char *> result;
	result.reserve(strings.size());
	for (const auto & s: strings)
		result.push_back(s.c_str());
	return result;
}

// Clear an image to `color`, taking it UNDEFINED -> TRANSFER_DST ->
// SHADER_READ_ONLY so the compositor can sample it after the release.
void clear_image(VkCommandBuffer cmdbuf, VkImage image, const std::array<float, 4> & color)
{
	VkImageSubresourceRange range{
	    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
	    .baseMipLevel = 0,
	    .levelCount = 1,
	    .baseArrayLayer = 0,
	    .layerCount = 1,
	};

	VkImageMemoryBarrier to_transfer{
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .pNext = nullptr,
	    .srcAccessMask = 0,
	    .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
	    .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
	    .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .image = image,
	    .subresourceRange = range,
	};
	vkCmdPipelineBarrier(cmdbuf, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
	                     nullptr, 1, &to_transfer);

	vkCmdClearColorImage(cmdbuf, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	                     reinterpret_cast<const VkClearColorValue *>(color.data()), 1, &range);

	VkImageMemoryBarrier to_read{
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .pNext = nullptr,
	    .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
	    .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
	    .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	    .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
	    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .image = image,
	    .subresourceRange = range,
	};
	vkCmdPipelineBarrier(cmdbuf, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
	                     nullptr, 1, &to_read);
}

} // namespace

int main(int argc, char * * argv)
{
	float requested_rate = argc > 1 ? std::strtof(argv[1], nullptr) : 75.0f;

	// ---- instance -----------------------------------------------------------

	// xrGetVulkanGraphicsDevice2KHR/xrCreateVulkanDeviceKHR are XR_KHR_vulkan_enable2
	// entry points; enabling only the deprecated XR_KHR_vulkan_enable leaves them NULL.
	// Enable both: the extension-list queries the app uses come from the old one.
	std::vector<const char *> extensions{};
	std::vector<XrExtensionProperties> available;
	{
		uint32_t count = 0;
		check(xrEnumerateInstanceExtensionProperties(nullptr, 0, &count, nullptr),
		      "xrEnumerateInstanceExtensionProperties");
		available.resize(count);
		for (auto & e: available)
			e.type = XR_TYPE_EXTENSION_PROPERTIES;
		check(xrEnumerateInstanceExtensionProperties(nullptr, count, &count, available.data()),
		      "xrEnumerateInstanceExtensionProperties");

		auto offered = [&](const char * wanted) {
			for (const auto & e: available)
				if (std::strcmp(e.extensionName, wanted) == 0)
					return true;
			return false;
		};
		for (const auto & e: available)
			log("runtime extension: %s", e.extensionName);
		if (offered("XR_KHR_vulkan_enable2"))
			extensions.push_back("XR_KHR_vulkan_enable2");
		if (offered("XR_KHR_vulkan_enable"))
			extensions.push_back("XR_KHR_vulkan_enable");
		if (extensions.empty())
		{
			// The loader would refuse the instance anyway; say which half is missing.
			log("the runtime offers no Vulkan graphics binding");
			return EXIT_FAILURE;
		}
		if (offered("XR_FB_display_refresh_rate"))
			extensions.push_back("XR_FB_display_refresh_rate");
		else
			// Without it the server keeps its default pacing: worth a warning,
			// not worth refusing to start.
			log("XR_FB_display_refresh_rate unsupported: the server keeps its default pacing");
	}

	XrApplicationInfo application{};
	application.apiVersion = XR_CURRENT_API_VERSION;
	std::strncpy(application.applicationName, "xrapp", XR_MAX_APPLICATION_NAME_SIZE - 1);
	application.applicationVersion = 1;
	std::strncpy(application.engineName, "none", XR_MAX_ENGINE_NAME_SIZE - 1);

	XrInstanceCreateInfo instance_create{
	    .type = XR_TYPE_INSTANCE_CREATE_INFO,
	    .applicationInfo = application,
	    .enabledExtensionCount = uint32_t(extensions.size()),
	    .enabledExtensionNames = extensions.data(),
	};

	XrInstance instance{XR_NULL_HANDLE};
	check(xrCreateInstance(&instance_create, &instance), "xrCreateInstance");
	const bool has_refresh_rate = [&] {
		for (const char * e: extensions)
			if (std::strcmp(e, "XR_FB_display_refresh_rate") == 0)
				return true;
		return false;
	}();
	log("instance created, refresh-rate control: %s", has_refresh_rate ? "yes" : "no");

	auto load = [&](const char * name) {
		PFN_xrVoidFunction function = nullptr;
		if (XR_FAILED(xrGetInstanceProcAddr(instance, name, &function)))
			log("%s unavailable in this runtime", name);
		return function;
	};
	auto get_instance_extensions =
	    reinterpret_cast<PFN_xrGetVulkanInstanceExtensionsKHR>(load("xrGetVulkanInstanceExtensionsKHR"));
	auto get_device_extensions =
	    reinterpret_cast<PFN_xrGetVulkanDeviceExtensionsKHR>(load("xrGetVulkanDeviceExtensionsKHR"));
	auto create_vk_instance = reinterpret_cast<PFN_xrCreateVulkanInstanceKHR>(load("xrCreateVulkanInstanceKHR"));
	auto get_graphics_device =
	    reinterpret_cast<PFN_xrGetVulkanGraphicsDevice2KHR>(load("xrGetVulkanGraphicsDevice2KHR"));
	auto create_vk_device = reinterpret_cast<PFN_xrCreateVulkanDeviceKHR>(load("xrCreateVulkanDeviceKHR"));
	auto enumerate_rates = has_refresh_rate
	                           ? reinterpret_cast<PFN_xrEnumerateDisplayRefreshRatesFB>(
		                             load("xrEnumerateDisplayRefreshRatesFB"))
	                           : nullptr;
	auto request_rate = has_refresh_rate
	                        ? reinterpret_cast<PFN_xrRequestDisplayRefreshRateFB>(load("xrRequestDisplayRefreshRateFB"))
	                        : nullptr;
	if (!create_vk_instance or !get_graphics_device or !create_vk_device)
	{
		log("the runtime implements no XR_KHR_vulkan_enable2 device binding, cannot run a "
		    "Vulkan application");
		return EXIT_FAILURE;
	}

	// ---- system -------------------------------------------------------------

	XrSystemId system{XR_NULL_SYSTEM_ID};
	// Blocks until a headset system exists, that is until a client is connected.
	for (;;)
	{
		XrSystemGetInfo system_get{
		    .type = XR_TYPE_SYSTEM_GET_INFO,
		    .formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY,
		};
		XrResult r = xrGetSystem(instance, &system_get, &system);
		if (r == XR_SUCCESS)
			break;
		if (r != XR_ERROR_FORM_FACTOR_UNAVAILABLE)
			fail("xrGetSystem", r);
		std::this_thread::sleep_for(std::chrono::seconds(1));
	}
	log("headset system available");

	// Monado fills the system's Vulkan instance-proc-address in the graphics
	// requirements query; skipping it makes xrGetVulkanGraphicsDevice2KHR fail with
	// the validation error "sys->vk_get_instance_proc_addr == NULL".
	{
		auto get_requirements =
		    reinterpret_cast<PFN_xrGetVulkanGraphicsRequirements2KHR>(load("xrGetVulkanGraphicsRequirements2KHR"));
		if (!get_requirements)
		{
			log("the runtime implements no XR_KHR_vulkan_enable2 requirements query");
			return EXIT_FAILURE;
		}
		XrGraphicsRequirementsVulkanKHR requirements{XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN_KHR, nullptr, 0, 0};
		check(get_requirements(instance, system, &requirements), "xrGetVulkanGraphicsRequirements2KHR");
		log("runtime Vulkan API min %u.%u.%u, max %u.%u.%u", XR_VERSION_MAJOR(requirements.minApiVersionSupported),
		    XR_VERSION_MINOR(requirements.minApiVersionSupported), XR_VERSION_PATCH(requirements.minApiVersionSupported),
		    XR_VERSION_MAJOR(requirements.maxApiVersionSupported), XR_VERSION_MINOR(requirements.maxApiVersionSupported),
		    XR_VERSION_PATCH(requirements.maxApiVersionSupported));
	}

	// ---- Vulkan device ------------------------------------------------------

	VkInstance vk_instance{VK_NULL_HANDLE};
	{
		auto instance_extensions = split_extensions(get_instance_extensions, instance, system);
		auto extension_names = pointers(instance_extensions);
		for (const auto & e: instance_extensions)
			log("runtime instance extension: %s", e.c_str());

		VkApplicationInfo app{
		    .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
		    .pNext = nullptr,
		    .pApplicationName = "xrapp",
		    .apiVersion = VK_API_VERSION_1_1,
		};
		VkInstanceCreateInfo vk_instance_create{
		    .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
		    .pNext = nullptr,
		    .pApplicationInfo = &app,
		    .enabledExtensionCount = uint32_t(extension_names.size()),
		    .ppEnabledExtensionNames = extension_names.data(),
		};
		// Monado's enable2 path only records the system's instance-proc-address and
		// its suggested physical device when the VkInstance itself comes from the
		// runtime; a plain vkCreateInstance leaves xrGetVulkanGraphicsDevice2KHR
		// failing with "sys->vk_get_instance_proc_addr == NULL".
		const XrVulkanInstanceCreateInfoKHR xr_vk_instance_create{
		    .type = XR_TYPE_VULKAN_INSTANCE_CREATE_INFO_KHR,
		    .systemId = system,
		    .createFlags = 0,
		    .pfnGetInstanceProcAddr = vkGetInstanceProcAddr,
		    .vulkanCreateInfo = &vk_instance_create,
		    .vulkanAllocator = nullptr,
		};
		VkResult vk_instance_result = VK_SUCCESS;
		check(create_vk_instance(instance, &xr_vk_instance_create, &vk_instance, &vk_instance_result),
		      "xrCreateVulkanInstanceKHR");
		check_vk(vk_instance_result, "xrCreateVulkanInstanceKHR result");
	}

	VkPhysicalDevice physical{VK_NULL_HANDLE};
	{
		const XrVulkanGraphicsDeviceGetInfoKHR get_info{
		    .type = XR_TYPE_VULKAN_GRAPHICS_DEVICE_GET_INFO_KHR,
		    .systemId = system,
		    .vulkanInstance = vk_instance,
		};
		check(get_graphics_device(instance, &get_info, &physical), "xrGetVulkanGraphicsDevice2KHR");
	}

	// The session queue has to be graphics capable; the first family that offers
	// it is good enough for a single-queue application.
	uint32_t queue_family = 0;
	{
		uint32_t count = 0;
		vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, nullptr);
		std::vector<VkQueueFamilyProperties> families(count);
		vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, families.data());
		bool found = false;
		for (uint32_t i = 0; i < count; ++i)
			if (families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)
			{
				queue_family = i;
				found = true;
				break;
			}
		if (!found)
			fail("no graphics queue family", XR_ERROR_GRAPHICS_DEVICE_INVALID);
	}
	const uint32_t queue_index = 0;

	VkDevice vk_device{VK_NULL_HANDLE};
	{
		auto device_extensions = split_extensions(get_device_extensions, instance, system);
		auto extension_names = pointers(device_extensions);
		const float priority = 1.0f;
		const VkDeviceQueueCreateInfo queue_create{
		    .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
		    .pNext = nullptr,
		    .queueFamilyIndex = queue_family,
		    .queueCount = 1,
		    .pQueuePriorities = &priority,
		};
		VkDeviceCreateInfo vk_device_create{
		    .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
		    .pNext = nullptr,
		    .queueCreateInfoCount = 1,
		    .pQueueCreateInfos = &queue_create,
		    .enabledExtensionCount = uint32_t(extension_names.size()),
		    .ppEnabledExtensionNames = extension_names.data(),
		};
		// No xrGetVulkanDeviceFeaturesKHR in this runtime API: the device is
		// created with the implementation defaults, which a clear-only
		// application does not push on.

		const XrVulkanDeviceCreateInfoKHR device_info{
		    .type = XR_TYPE_VULKAN_DEVICE_CREATE_INFO_KHR,
		    .systemId = system,
		    .createFlags = 0,
		    .pfnGetInstanceProcAddr = vkGetInstanceProcAddr,
		    .vulkanPhysicalDevice = physical,
		    .vulkanCreateInfo = &vk_device_create,
		};
		VkResult vk_result = VK_SUCCESS;
		check(create_vk_device(instance, &device_info, &vk_device, &vk_result), "xrCreateVulkanDeviceKHR");
		check_vk(vk_result, "xrCreateVulkanDeviceKHR result");
	}
	for (const auto & e: split_extensions(get_device_extensions, instance, system))
		log("runtime device extension: %s", e.c_str());

	VkQueue queue{VK_NULL_HANDLE};
	vkGetDeviceQueue(vk_device, queue_family, queue_index, &queue);
	log("Vulkan device ready (queue %u:%u)", queue_family, queue_index);

	VkCommandPoolCreateInfo pool_create{
	    .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
	    .pNext = nullptr,
	    .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
	    .queueFamilyIndex = queue_family,
	};
	VkCommandPool command_pool{VK_NULL_HANDLE};
	check_vk(vkCreateCommandPool(vk_device, &pool_create, nullptr, &command_pool), "vkCreateCommandPool");

	const VkCommandBufferAllocateInfo cmdbuf_alloc{
	    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
	    .pNext = nullptr,
	    .commandPool = command_pool,
	    .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
	    .commandBufferCount = 1,
	};
	VkCommandBuffer cmdbuf{VK_NULL_HANDLE};
	check_vk(vkAllocateCommandBuffers(vk_device, &cmdbuf_alloc, &cmdbuf), "vkAllocateCommandBuffers");

	const VkFenceCreateInfo fence_create{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr};
	VkFence fence{VK_NULL_HANDLE};
	check_vk(vkCreateFence(vk_device, &fence_create, nullptr, &fence), "vkCreateFence");

	// ---- session ------------------------------------------------------------

	XrGraphicsBindingVulkan2KHR binding{
	    .type = XR_TYPE_GRAPHICS_BINDING_VULKAN2_KHR,
	    .next = nullptr,
	    .instance = vk_instance,
	    .physicalDevice = physical,
	    .device = vk_device,
	    .queueFamilyIndex = queue_family,
	    .queueIndex = queue_index,
	};
	const XrSessionCreateInfo session_create{
	    .type = XR_TYPE_SESSION_CREATE_INFO,
	    .next = &binding,
	    .systemId = system,
	};
	XrSession session{XR_NULL_HANDLE};
	check(xrCreateSession(instance, &session_create, &session), "xrCreateSession");

	if (enumerate_rates and request_rate and requested_rate > 0)
	{
		uint32_t count = 0;
		check(enumerate_rates(session, 0, &count, nullptr), "xrEnumerateDisplayRefreshRatesFB");
		std::vector<float> rates(count);
		check(enumerate_rates(session, count, &count, rates.data()), "xrEnumerateDisplayRefreshRatesFB");
		if (count)
			log("display offers %.1f Hz, requesting %.1f Hz (the server encodes at this rate)", rates[0],
			    requested_rate);
		else
			log("the runtime offers no refresh rate, requesting %.1f Hz anyway", requested_rate);
		// A Wave shim accepts the request as a no-op and paces on its own panel
		// rate; what matters is the refresh_rate_changed event it forwards.
		if (XR_FAILED(request_rate(session, requested_rate)))
			log("xrRequestDisplayRefreshRateFB(%.1f) failed", requested_rate);
	}

	// ---- swapchains ---------------------------------------------------------

	uint32_t view_count = 0;
	check(xrEnumerateViewConfigurationViews(instance, system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &view_count,
	                                        nullptr),
	      "xrEnumerateViewConfigurationViews (count)");
	if (view_count != 2)
		fail("expected a stereo view configuration", XR_ERROR_VIEW_CONFIGURATION_TYPE_UNSUPPORTED);

	std::vector<XrViewConfigurationView> views(view_count);
	for (auto & v: views)
		v.type = XR_TYPE_VIEW_CONFIGURATION_VIEW;
	check(xrEnumerateViewConfigurationViews(instance, system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, view_count,
	                                        &view_count, views.data()),
	      "xrEnumerateViewConfigurationViews");

	std::vector<VkFormat> formats;
	{
		uint32_t count = 0;
		check(xrEnumerateSwapchainFormats(session, 0, &count, nullptr), "xrEnumerateSwapchainFormats");
		std::vector<int64_t> offered(count);
		check(xrEnumerateSwapchainFormats(session, count, &count, offered.data()), "xrEnumerateSwapchainFormats");
		// 8-bit RGBA first: the compositor samples it without a conversion, and
		// an HDR float format would only cost bandwidth on the wire.
		const std::array<VkFormat, 4> preference{
		    VK_FORMAT_R8G8B8A8_SRGB,
		    VK_FORMAT_R8G8B8A8_UNORM,
		    VK_FORMAT_B8G8R8A8_SRGB,
		    VK_FORMAT_B8G8R8A8_UNORM,
		};
		for (VkFormat want: preference)
			for (int64_t have: offered)
				if (int64_t(want) == have)
				{
					formats.push_back(want);
					break;
				}
		for (int64_t have: offered) // positive ids are Vulkan formats
			if (have > 0 and std::find(formats.begin(), formats.end(), VkFormat(have)) == formats.end())
				formats.push_back(VkFormat(have));
		if (formats.empty())
			fail("the runtime offers no Vulkan swapchain format", XR_ERROR_SWAPCHAIN_FORMAT_UNSUPPORTED);
	}

	std::vector<XrSwapchain> swapchains(view_count, XR_NULL_HANDLE);
	std::vector<std::vector<XrSwapchainImageVulkan2KHR>> images(view_count);
	VkFormat used_format = VK_FORMAT_UNDEFINED;
	for (VkFormat format: formats)
	{
		bool ok = true;
		for (uint32_t i = 0; i < view_count and ok; ++i)
		{
			const XrSwapchainCreateInfo swapchain_create{
			    .type = XR_TYPE_SWAPCHAIN_CREATE_INFO,
			    .next = nullptr,
			    .createFlags = 0,
			    .usageFlags = XR_SWAPCHAIN_USAGE_SAMPLED_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT,
			    .format = int64_t(format),
			    .sampleCount = views[i].recommendedSwapchainSampleCount,
			    .width = views[i].recommendedImageRectWidth,
			    .height = views[i].recommendedImageRectHeight,
			    .faceCount = 1,
			    .arraySize = 1,
			    .mipCount = 1,
			};
			if (XR_FAILED(xrCreateSwapchain(session, &swapchain_create, &swapchains[i])))
				ok = false;
		}
		if (ok)
		{
			used_format = format;
			break;
		}
		for (auto & s: swapchains)
			if (s != XR_NULL_HANDLE)
			{
				xrDestroySwapchain(s);
				s = XR_NULL_HANDLE;
			}
	}
	if (used_format == VK_FORMAT_UNDEFINED)
		fail("no offered swapchain format was accepted", XR_ERROR_SWAPCHAIN_FORMAT_UNSUPPORTED);

	for (uint32_t i = 0; i < view_count; ++i)
	{
		uint32_t count = 0;
		check(xrEnumerateSwapchainImages(swapchains[i], 0, &count, nullptr), "xrEnumerateSwapchainImages (count)");
		images[i].resize(count);
		for (auto & im: images[i])
			im.type = XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR;
		check(xrEnumerateSwapchainImages(swapchains[i], count, &count,
		                                 reinterpret_cast<XrSwapchainImageBaseHeader *>(images[i].data())),
		      "xrEnumerateSwapchainImages");
		log("view %u: %ux%u, %u images", i, views[i].recommendedImageRectWidth, views[i].recommendedImageRectHeight,
		    count);
	}
	log("swapchain format %d", int(used_format));

	// ---- frame loop ---------------------------------------------------------

	// A STAGE space needs a stage transform; without one Monado reports every
	// located view as invalid, which from the outside looks exactly like a dead
	// stream. Pick with XRAPP_SPACE=stage|local (default STAGE, like a room-scale
	// app) and fall back to LOCAL below if STAGE never yields a valid view.
	XrReferenceSpaceType space_type = XR_REFERENCE_SPACE_TYPE_STAGE;
	if (const char * s = getenv("XRAPP_SPACE"); s and std::strcmp(s, "local") == 0)
		space_type = XR_REFERENCE_SPACE_TYPE_LOCAL;
	auto make_space = [&](XrReferenceSpaceType type) {
		const XrReferenceSpaceCreateInfo info{
		        .type = XR_TYPE_REFERENCE_SPACE_CREATE_INFO,
		        .next = nullptr,
		        .referenceSpaceType = type,
		        .poseInReferenceSpace = {{0, 0, 0, 1}, {0, 0, 0}},
		};
		XrSpace s{XR_NULL_HANDLE};
		check(xrCreateReferenceSpace(session, &info, &s), "xrCreateReferenceSpace");
		return s;
	};
	XrSpace space = make_space(space_type);
	log("reference space: %s", space_type == XR_REFERENCE_SPACE_TYPE_STAGE ? "STAGE" : "LOCAL");

	std::array<XrView, 2> view_poses{};
	for (auto & v: view_poses)
		v.type = XR_TYPE_VIEW;
	std::array<XrCompositionLayerProjectionView, 2> projection{};
	for (auto & p: projection)
		p.type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
	XrCompositionLayerProjection layer{};
	layer.type = XR_TYPE_COMPOSITION_LAYER_PROJECTION;
	layer.space = space;
	const XrCompositionLayerBaseHeader * layers[1] = {reinterpret_cast<const XrCompositionLayerBaseHeader *>(&layer)};
	const std::array<std::array<float, 4>, 2> colors{
	    std::array<float, 4>{1, 0, 0, 1}, // left eye red
	    std::array<float, 4>{0, 1, 0, 1}, // right eye green
	};

	XrEventDataBuffer event{XR_TYPE_EVENT_DATA_BUFFER};
	const XrSessionBeginInfo session_begin{
	    XR_TYPE_SESSION_BEGIN_INFO,
	    nullptr,
	    XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
	};
	const XrSwapchainImageAcquireInfo acquire_info{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO, nullptr};
	const XrSwapchainImageWaitInfo wait_info{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO, nullptr, XR_INFINITE_DURATION};
	const XrSwapchainImageReleaseInfo release_info{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO, nullptr};

	bool running = true;
	bool session_running = false;
	bool exiting = false;
	uint64_t frames = 0;
	uint64_t loops = 0; // traced separately: skipped frames are not submissions
	uint64_t invalid_views = 0; // consecutive frames without a valid view pose
	const auto started = std::chrono::steady_clock::now();
	auto reported = started;

	while (running)
	{
		++loops;
		while (xrPollEvent(instance, &event) == XR_SUCCESS)
		{
			if (event.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED)
			{
				const auto * state = reinterpret_cast<const XrEventDataSessionStateChanged *>(&event);
				log("session state %d", int(state->state));
				switch (state->state)
				{
				case XR_SESSION_STATE_READY:
					check(xrBeginSession(session, &session_begin), "xrBeginSession");
					session_running = true;
					break;
				case XR_SESSION_STATE_STOPPING:
					if (session_running)
					{
						vkDeviceWaitIdle(vk_device);
						check(xrEndSession(session), "xrEndSession");
						session_running = false;
					}
					break;
				case XR_SESSION_STATE_EXITING:
				case XR_SESSION_STATE_LOSS_PENDING:
					exiting = true;
					break;
				default:
					break;
				}
			}
			else if (event.type == XR_TYPE_EVENT_DATA_EVENTS_LOST)
				log("OpenXR events lost");
			event.type = XR_TYPE_EVENT_DATA_BUFFER;
		}

		// Nothing may render before the session runs; idle cheaply so state
		// changes are still picked up promptly.
		if (!session_running)
		{
			if (exiting)
				break;
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
			continue;
		}
		if (exiting)
			break;

		XrFrameState frame_state{XR_TYPE_FRAME_STATE, nullptr, 0, XR_FALSE, 0};
		const bool trace = loops <= 8;
		if (trace)
			log("frame %lu: xrWaitFrame", frames);
		check(xrWaitFrame(session, nullptr, &frame_state), "xrWaitFrame");
		if (trace)
			log("frame %lu: waited, shouldRender=%d displayTime=%lld", frames, int(frame_state.shouldRender),
			    (long long)frame_state.predictedDisplayTime);
		check(xrBeginFrame(session, nullptr), "xrBeginFrame");

		if (frame_state.shouldRender == XR_FALSE)
		{
			// This Monado rev refuses xrEndFrame(session, NULL) even to skip a
			// frame; an empty layer list is the portable way to end one.
			const XrFrameEndInfo skip{XR_TYPE_FRAME_END_INFO, nullptr, frame_state.predictedDisplayTime,
			                          XR_ENVIRONMENT_BLEND_MODE_OPAQUE, 0, nullptr};
			check(xrEndFrame(session, &skip), "xrEndFrame (empty)");
			if (trace)
				log("frame %lu: ended empty", frames);
			continue;
		}

		XrViewLocateInfo view_locate{
		    XR_TYPE_VIEW_LOCATE_INFO,
		    nullptr,
		    XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
		    frame_state.predictedDisplayTime,
		    space,
		};
		XrViewState view_state{XR_TYPE_VIEW_STATE, nullptr, 0};
		uint32_t located = 0;
		XrResult locate = xrLocateViews(session, &view_locate, &view_state, uint32_t(view_poses.size()), &located,
		                                view_poses.data());
		if (XR_FAILED(locate) or not(view_state.viewStateFlags & XR_VIEW_STATE_POSITION_VALID_BIT) or
		    not(view_state.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT))
		{
			// Predicted display time has no pose yet; end the frame empty.
			const XrFrameEndInfo skip{XR_TYPE_FRAME_END_INFO, nullptr, frame_state.predictedDisplayTime,
			                          XR_ENVIRONMENT_BLEND_MODE_OPAQUE, 0, nullptr};
			check(xrEndFrame(session, &skip), "xrEndFrame (empty)");
			if (trace)
				log("frame %lu: locate incomplete (result %d flags %#x), ended empty", frames, int(locate),
				    unsigned(view_state.viewStateFlags));
			if (++invalid_views == 60 and space_type == XR_REFERENCE_SPACE_TYPE_STAGE)
			{
				log("60 frames without a valid view on a STAGE space: this session has no stage "
				    "transform, recreating the reference space as LOCAL");
				xrDestroySpace(space);
				space_type = XR_REFERENCE_SPACE_TYPE_LOCAL;
				space = make_space(space_type);
				invalid_views = 0;
			}
			continue;
		}
		invalid_views = 0;

		std::array<uint32_t, 2> acquired_index{};
		std::array<VkImage, 2> cleared{};
		for (uint32_t i = 0; i < located; ++i)
		{
			check(xrAcquireSwapchainImage(swapchains[i], &acquire_info, &acquired_index[i]),
			      "xrAcquireSwapchainImage");
			check(xrWaitSwapchainImage(swapchains[i], &wait_info), "xrWaitSwapchainImage");
			cleared[i] = images[i][acquired_index[i]].image;
		}
		if (trace)
			log("frame %lu: located %u, acquired %u/%u", frames, located, acquired_index[0], acquired_index[1]);

		check_vk(vkResetFences(vk_device, 1, &fence), "vkResetFences");
		check_vk(vkResetCommandBuffer(cmdbuf, 0), "vkResetCommandBuffer");
		const VkCommandBufferBeginInfo begin{
		    VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
		check_vk(vkBeginCommandBuffer(cmdbuf, &begin), "vkBeginCommandBuffer");
		for (uint32_t i = 0; i < located; ++i)
			clear_image(cmdbuf, cleared[i], colors[i]);
		check_vk(vkEndCommandBuffer(cmdbuf), "vkEndCommandBuffer");

		const VkSubmitInfo submit{
		    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
		    .pNext = nullptr,
		    .waitSemaphoreCount = 0,
		    .pWaitSemaphores = nullptr,
		    .pWaitDstStageMask = nullptr,
		    .commandBufferCount = 1,
		    .pCommandBuffers = &cmdbuf,
		    .signalSemaphoreCount = 0,
		    .pSignalSemaphores = nullptr,
		};
		check_vk(vkQueueSubmit(queue, 1, &submit, fence), "vkQueueSubmit");
		check_vk(vkWaitForFences(vk_device, 1, &fence, VK_TRUE, UINT64_MAX), "vkWaitForFences");
		if (trace)
			log("frame %lu: gpu done", frames);

		for (uint32_t i = 0; i < located; ++i)
			check(xrReleaseSwapchainImage(swapchains[i], &release_info), "xrReleaseSwapchainImage");

		// The runtime takes the image the application last waited on, so the
		// sub image names the swapchain only.
		for (uint32_t i = 0; i < located; ++i)
		{
			projection[i].pose = view_poses[i].pose;
			projection[i].fov = view_poses[i].fov;
			projection[i].subImage.swapchain = swapchains[i];
			projection[i].subImage.imageRect.offset = {0, 0};
			projection[i].subImage.imageRect.extent = {int32_t(views[i].recommendedImageRectWidth),
			                                           int32_t(views[i].recommendedImageRectHeight)};
			projection[i].subImage.imageArrayIndex = 0;
		}
		layer.viewCount = located;
		layer.views = projection.data();

		const XrFrameEndInfo frame_end{
		    XR_TYPE_FRAME_END_INFO,
		    nullptr,
		    frame_state.predictedDisplayTime,
		    XR_ENVIRONMENT_BLEND_MODE_OPAQUE,
		    1,
		    layers,
		};
		check(xrEndFrame(session, &frame_end), "xrEndFrame");
		if (trace)
			log("frame %lu: endFrame with %u views", frames, located);

		++frames;
		const auto now = std::chrono::steady_clock::now();
		if (now - reported >= std::chrono::seconds(5))
		{
			const double seconds = std::chrono::duration<double>(now - started).count();
			log("%lu frames submitted, %.1f Hz", frames, double(frames) / seconds);
			reported = now;
		}
	}

	vkDeviceWaitIdle(vk_device);
	for (auto s: swapchains)
		if (s != XR_NULL_HANDLE)
			xrDestroySwapchain(s);
	xrDestroySpace(space);
	xrDestroySession(session);
	vkDestroyFence(vk_device, fence, nullptr);
	vkDestroyCommandPool(vk_device, command_pool, nullptr);
	vkDestroyDevice(vk_device, nullptr);
	vkDestroyInstance(vk_instance, nullptr);
	xrDestroyInstance(instance);
	log("exit after %lu frames", frames);
	return EXIT_SUCCESS;
}
