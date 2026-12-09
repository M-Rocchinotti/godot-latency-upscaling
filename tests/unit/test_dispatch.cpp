// The dispatch layer's proxy vkGetInstanceProcAddr against the real Vulkan loader (vulkan-1.dll,
// which every NVIDIA/AMD/Intel driver installs; the test fails loudly without it).
//
// The proxy returns its own hooks for the few functions it intercepts, but only where the loader
// itself has an answer: a hooked name the loader does not provide must stay null, or the host
// would believe in a function that does not exist. With VK_NULL_HANDLE as the instance the loader
// only resolves global commands, which makes that case reachable without creating an instance.
#include "vk/dispatch.h"
#include "test_framework.h"

extern "C" VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL lu_proxy_vkGetInstanceProcAddr(VkInstance instance, const char *name);

namespace {

HMODULE load_real_loader(const void *) {
	return LoadLibraryW(L"vulkan-1.dll");
}

} // namespace

TEST(dispatch_proxy_keeps_the_loaders_not_available_answers) {
	const HMODULE module = lu::vk::on_loader_requested(&load_real_loader, nullptr);
	CHECK(module != nullptr); // needs vulkan-1.dll
	if (module == nullptr) {
		return;
	}
	CHECK(lu::vk::snapshot().loader_intercepted);
	// A global, hooked command: the proxy answers with its hook (so it is not trivially null).
	CHECK(lu_proxy_vkGetInstanceProcAddr(VK_NULL_HANDLE, "vkCreateInstance") != nullptr);
	CHECK(lu_proxy_vkGetInstanceProcAddr(VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties") != nullptr);
	// Hooked, but not global: without an instance the loader returns null, and so must the proxy.
	CHECK(lu_proxy_vkGetInstanceProcAddr(VK_NULL_HANDLE, "vkCreateDevice") == nullptr);
	CHECK(lu_proxy_vkGetInstanceProcAddr(VK_NULL_HANDLE, "vkQueuePresentKHR") == nullptr);
	CHECK(lu_proxy_vkGetInstanceProcAddr(VK_NULL_HANDLE, "vkCreateSwapchainKHR") == nullptr);
	// Unknown names stay null.
	CHECK(lu_proxy_vkGetInstanceProcAddr(VK_NULL_HANDLE, "vkNotARealFunction") == nullptr);
	CHECK(lu_proxy_vkGetInstanceProcAddr(VK_NULL_HANDLE, nullptr) == nullptr);
}

namespace {

template <typename Fn>
Fn proxy_function(VkInstance instance, const char *name) {
	return reinterpret_cast<Fn>(lu_proxy_vkGetInstanceProcAddr(instance, name));
}

VkInstanceCreateInfo plain_instance_info(VkApplicationInfo &app) {
	app = {};
	app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
	app.apiVersion = VK_API_VERSION_1_1;
	VkInstanceCreateInfo info{};
	info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
	info.pApplicationInfo = &app;
	return info;
}

} // namespace

// Real instance and devices (no window, no surface): the presenting-device state of the layer must
// follow the device's lifetime. Skipped, loudly, on a machine without a Vulkan device.
TEST(dispatch_presenting_device_state_follows_the_devices_lifetime) {
	const HMODULE module = lu::vk::on_loader_requested(&load_real_loader, nullptr);
	CHECK(module != nullptr);
	if (module == nullptr) {
		return;
	}
	const auto create_instance = proxy_function<PFN_vkCreateInstance>(VK_NULL_HANDLE, "vkCreateInstance");
	CHECK(create_instance != nullptr);
	VkApplicationInfo app;
	const VkInstanceCreateInfo instance_info = plain_instance_info(app);
	VkInstance instance = VK_NULL_HANDLE;
	if (create_instance == nullptr || create_instance(&instance_info, nullptr, &instance) != VK_SUCCESS) {
		std::printf("SKIP (no Vulkan instance on this machine): dispatch_presenting_device_state_follows_the_devices_lifetime\n");
		return;
	}
	const auto destroy_instance = proxy_function<PFN_vkDestroyInstance>(instance, "vkDestroyInstance");
	const auto enumerate = proxy_function<PFN_vkEnumeratePhysicalDevices>(instance, "vkEnumeratePhysicalDevices");
	const auto create_device = proxy_function<PFN_vkCreateDevice>(instance, "vkCreateDevice");
	const auto destroy_device = proxy_function<PFN_vkDestroyDevice>(instance, "vkDestroyDevice");
	uint32_t count = 1;
	VkPhysicalDevice physical_device = VK_NULL_HANDLE;
	enumerate(instance, &count, &physical_device); // VK_INCOMPLETE with several GPUs: the first one will do
	if (count == 0 || physical_device == VK_NULL_HANDLE) {
		std::printf("SKIP (no Vulkan device on this machine): dispatch_presenting_device_state_follows_the_devices_lifetime\n");
		destroy_instance(instance, nullptr);
		return;
	}
	const float priority = 1.0f;
	VkDeviceQueueCreateInfo queue{};
	queue.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
	queue.queueFamilyIndex = 0;
	queue.queueCount = 1;
	queue.pQueuePriorities = &priority;
	VkDeviceCreateInfo device_info{};
	device_info.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
	device_info.queueCreateInfoCount = 1;
	device_info.pQueueCreateInfos = &queue;

	const lu::vk::LayerSnapshot before = lu::vk::snapshot();
	CHECK_EQ(before.device_handle, uint64_t(0));

	// A device of an instance the layer never saw (created with the loader's own vkCreateInstance) is
	// passed through, and the status says so instead of staying silent.
	const HMODULE real_loader = LoadLibraryW(L"vulkan-1.dll");
	const auto real_create_instance = reinterpret_cast<PFN_vkCreateInstance>(reinterpret_cast<void *>(GetProcAddress(real_loader, "vkCreateInstance")));
	const auto real_destroy_instance = reinterpret_cast<PFN_vkDestroyInstance>(reinterpret_cast<void *>(GetProcAddress(real_loader, "vkDestroyInstance")));
	const auto real_enumerate = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(reinterpret_cast<void *>(GetProcAddress(real_loader, "vkEnumeratePhysicalDevices")));
	VkInstance unseen = VK_NULL_HANDLE;
	if (real_create_instance(&instance_info, nullptr, &unseen) == VK_SUCCESS) {
		uint32_t unseen_count = 1;
		VkPhysicalDevice unseen_physical = VK_NULL_HANDLE;
		real_enumerate(unseen, &unseen_count, &unseen_physical);
		VkDevice passed = VK_NULL_HANDLE;
		if (unseen_count == 1 && create_device(unseen_physical, &device_info, nullptr, &passed) == VK_SUCCESS) {
			const lu::vk::LayerSnapshot s = lu::vk::snapshot();
			CHECK(s.device_note.find("did not see being created") != std::string::npos);
			CHECK_EQ(s.devices_created, before.devices_created); // not the presenting device
			CHECK_EQ(s.device_handle, uint64_t(0));
			destroy_device(passed, nullptr);
		}
		real_destroy_instance(unseen, nullptr);
	}
	FreeLibrary(real_loader);

	// The first device through the layer is the presenting one.
	VkDevice first = VK_NULL_HANDLE;
	CHECK(create_device(physical_device, &device_info, nullptr, &first) == VK_SUCCESS);
	if (first == VK_NULL_HANDLE) {
		destroy_instance(instance, nullptr);
		return;
	}
	lu::vk::LayerSnapshot s = lu::vk::snapshot();
	CHECK_EQ(s.devices_created, before.devices_created + 1);
	CHECK_EQ(s.device_handle, reinterpret_cast<uint64_t>(first));
	CHECK(s.device_note.empty()); // the pass-through note does not outlive a real presenting device
	CHECK(!s.gpu_name.empty());

	// A second one while it lives is a local device; destroying that changes nothing.
	VkDevice local = VK_NULL_HANDLE;
	CHECK(create_device(physical_device, &device_info, nullptr, &local) == VK_SUCCESS);
	s = lu::vk::snapshot();
	CHECK_EQ(s.devices_created, before.devices_created + 1);
	CHECK_EQ(s.local_devices_created, before.local_devices_created + 1);
	CHECK_EQ(s.device_handle, reinterpret_cast<uint64_t>(first));
	destroy_device(local, nullptr);
	CHECK_EQ(lu::vk::snapshot().device_handle, reinterpret_cast<uint64_t>(first));

	// Destroying the presenting device clears what the status reports about it...
	destroy_device(first, nullptr);
	s = lu::vk::snapshot();
	CHECK_EQ(s.device_handle, uint64_t(0));
	CHECK(s.device_extensions.empty());
	CHECK(s.added_device_extensions.empty());

	// ...and the next device is the presenting one again, not a local device.
	VkDevice second = VK_NULL_HANDLE;
	CHECK(create_device(physical_device, &device_info, nullptr, &second) == VK_SUCCESS);
	s = lu::vk::snapshot();
	CHECK_EQ(s.devices_created, before.devices_created + 2);
	CHECK_EQ(s.local_devices_created, before.local_devices_created + 1);
	CHECK_EQ(s.device_handle, reinterpret_cast<uint64_t>(second));
	destroy_device(second, nullptr);
	CHECK_EQ(lu::vk::snapshot().device_handle, uint64_t(0));
	destroy_instance(instance, nullptr);
}
