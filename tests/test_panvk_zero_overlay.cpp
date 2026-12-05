#include <vulkan/vulkan.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#define CHECK(expr)                                                                         \
  do {                                                                                      \
    if (!(expr)) {                                                                          \
      std::fprintf(stderr, "CHECK FAILED at %s:%d: %s\n", __FILE__, __LINE__, #expr);       \
      std::abort();                                                                         \
    }                                                                                       \
  } while (0)

int main() {
  const char *mode = std::getenv("PANTHOR_PRELOAD_MODE");
  std::printf("[M1 test_panvk_zero_overlay] mode=%s\n", mode ? mode : "panthor_emu");

  VkApplicationInfo app_info{};
  app_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
  app_info.pApplicationName = "panthor2kbase_m1_zero_overlay";
  app_info.apiVersion = VK_API_VERSION_1_3;

  VkInstanceCreateInfo inst_ci{};
  inst_ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
  inst_ci.pApplicationInfo = &app_info;

  VkInstance instance = VK_NULL_HANDLE;
  VkResult res = vkCreateInstance(&inst_ci, nullptr, &instance);
  CHECK(res == VK_SUCCESS && instance != VK_NULL_HANDLE);

  uint32_t dev_count = 0;
  res = vkEnumeratePhysicalDevices(instance, &dev_count, nullptr);
  CHECK(res == VK_SUCCESS && dev_count >= 1);

  std::vector<VkPhysicalDevice> devs(dev_count);
  res = vkEnumeratePhysicalDevices(instance, &dev_count, devs.data());
  CHECK(res == VK_SUCCESS);

  VkPhysicalDeviceProperties props{};
  vkGetPhysicalDeviceProperties(devs[0], &props);
  std::printf("[M1 test_panvk_zero_overlay] Enumerated GPU: %s (vendor=0x%x device=0x%x)\n",
              props.deviceName, props.vendorID, props.deviceID);
  CHECK(std::strstr(props.deviceName, "Mali") != nullptr);

  uint32_t qf_count = 0;
  vkGetPhysicalDeviceQueueFamilyProperties(devs[0], &qf_count, nullptr);
  CHECK(qf_count >= 1);

  float q_prio = 1.0f;
  VkDeviceQueueCreateInfo q_ci{};
  q_ci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
  q_ci.queueFamilyIndex = 0;
  q_ci.queueCount = 1;
  q_ci.pQueuePriorities = &q_prio;

  VkDeviceCreateInfo dev_ci{};
  dev_ci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
  dev_ci.queueCreateInfoCount = 1;
  dev_ci.pQueueCreateInfos = &q_ci;

  VkDevice device = VK_NULL_HANDLE;
  res = vkCreateDevice(devs[0], &dev_ci, nullptr, &device);
  CHECK(res == VK_SUCCESS && device != VK_NULL_HANDLE);

  VkQueue queue = VK_NULL_HANDLE;
  vkGetDeviceQueue(device, 0, 0, &queue);
  CHECK(queue != VK_NULL_HANDLE);

  vkDestroyDevice(device, nullptr);
  vkDestroyInstance(instance, nullptr);
  std::printf("[M1 test_panvk_zero_overlay] PASS (%s): vkCreateInstance + vkEnumeratePhysicalDevices + vkCreateDevice\n",
              mode ? mode : "panthor_emu");
  return 0;
}
