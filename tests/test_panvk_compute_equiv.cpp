#include <vulkan/vulkan.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "test_spirv_shaders.h"

#define CHECK(expr)                                                                         \
  do {                                                                                      \
    if (!(expr)) {                                                                          \
      std::fprintf(stderr, "CHECK FAILED at %s:%d: %s\n", __FILE__, __LINE__, #expr);       \
      std::abort();                                                                         \
    }                                                                                       \
  } while (0)

namespace {

uint32_t findMemoryType(VkPhysicalDevice phys, uint32_t type_bits, VkMemoryPropertyFlags props) {
  VkPhysicalDeviceMemoryProperties mp{};
  vkGetPhysicalDeviceMemoryProperties(phys, &mp);
  for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
    if ((type_bits & (1U << i)) && (mp.memoryTypes[i].propertyFlags & props) == props) {
      return i;
    }
  }
  return 0U;
}

}  // namespace

int main() {
  const char *mode = std::getenv("PANTHOR_PRELOAD_MODE");
  const char *prof = std::getenv("PANTHOR_KBASE_PROFILE");
  std::printf("[M3 test_panvk_compute_equiv] mode=%s profile=%s\n",
              mode ? mode : "panthor_emu", prof ? prof : "none");

  VkApplicationInfo app_info{};
  app_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
  app_info.pApplicationName = "panthor2kbase_m3_compute";
  app_info.apiVersion = VK_API_VERSION_1_3;

  VkInstanceCreateInfo inst_ci{};
  inst_ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
  inst_ci.pApplicationInfo = &app_info;

  VkInstance instance = VK_NULL_HANDLE;
  CHECK(vkCreateInstance(&inst_ci, nullptr, &instance) == VK_SUCCESS);

  uint32_t dev_count = 0;
  CHECK(vkEnumeratePhysicalDevices(instance, &dev_count, nullptr) == VK_SUCCESS && dev_count >= 1);
  std::vector<VkPhysicalDevice> devs(dev_count);
  CHECK(vkEnumeratePhysicalDevices(instance, &dev_count, devs.data()) == VK_SUCCESS);
  VkPhysicalDevice phys = devs[0];

  VkPhysicalDeviceProperties props{};
  vkGetPhysicalDeviceProperties(phys, &props);
  CHECK(std::strstr(props.deviceName, "Mali") != nullptr);

  uint32_t qf_count = 0;
  vkGetPhysicalDeviceQueueFamilyProperties(phys, &qf_count, nullptr);
  CHECK(qf_count >= 1);
  std::vector<VkQueueFamilyProperties> qfs(qf_count);
  vkGetPhysicalDeviceQueueFamilyProperties(phys, &qf_count, qfs.data());
  uint32_t compute_qf = 0;
  for (uint32_t i = 0; i < qf_count; ++i) {
    if (qfs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) {
      compute_qf = i;
      break;
    }
  }

  float q_prio = 1.0f;
  VkDeviceQueueCreateInfo q_ci{};
  q_ci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
  q_ci.queueFamilyIndex = compute_qf;
  q_ci.queueCount = 1;
  q_ci.pQueuePriorities = &q_prio;

  VkDeviceCreateInfo dev_ci{};
  dev_ci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
  dev_ci.queueCreateInfoCount = 1;
  dev_ci.pQueueCreateInfos = &q_ci;

  VkDevice device = VK_NULL_HANDLE;
  CHECK(vkCreateDevice(phys, &dev_ci, nullptr, &device) == VK_SUCCESS);

  VkQueue queue = VK_NULL_HANDLE;
  vkGetDeviceQueue(device, compute_qf, 0, &queue);
  CHECK(queue != VK_NULL_HANDLE);

  // Allocate a 4 KiB storage buffer bound to set=0, binding=0.
  VkBufferCreateInfo buf_ci{};
  buf_ci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
  buf_ci.size = 4096;
  buf_ci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
  buf_ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  VkBuffer buf = VK_NULL_HANDLE;
  CHECK(vkCreateBuffer(device, &buf_ci, nullptr, &buf) == VK_SUCCESS);

  VkMemoryRequirements mem_req{};
  vkGetBufferMemoryRequirements(device, buf, &mem_req);
  VkMemoryAllocateInfo alloc_i{};
  alloc_i.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
  alloc_i.allocationSize = mem_req.size;
  alloc_i.memoryTypeIndex = findMemoryType(
      phys, mem_req.memoryTypeBits,
      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
  VkDeviceMemory mem = VK_NULL_HANDLE;
  CHECK(vkAllocateMemory(device, &alloc_i, nullptr, &mem) == VK_SUCCESS);
  CHECK(vkBindBufferMemory(device, buf, mem, 0) == VK_SUCCESS);

  VkDescriptorSetLayoutBinding dslb{};
  dslb.binding = 0;
  dslb.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  dslb.descriptorCount = 1;
  dslb.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

  VkDescriptorSetLayoutCreateInfo dsl_ci{};
  dsl_ci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
  dsl_ci.bindingCount = 1;
  dsl_ci.pBindings = &dslb;
  VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
  CHECK(vkCreateDescriptorSetLayout(device, &dsl_ci, nullptr, &dsl) == VK_SUCCESS);

  VkDescriptorPoolSize dps{};
  dps.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  dps.descriptorCount = 1;
  VkDescriptorPoolCreateInfo dp_ci{};
  dp_ci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
  dp_ci.maxSets = 1;
  dp_ci.poolSizeCount = 1;
  dp_ci.pPoolSizes = &dps;
  VkDescriptorPool dpool = VK_NULL_HANDLE;
  CHECK(vkCreateDescriptorPool(device, &dp_ci, nullptr, &dpool) == VK_SUCCESS);

  VkDescriptorSetAllocateInfo ds_ai{};
  ds_ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
  ds_ai.descriptorPool = dpool;
  ds_ai.descriptorSetCount = 1;
  ds_ai.pSetLayouts = &dsl;
  VkDescriptorSet dset = VK_NULL_HANDLE;
  CHECK(vkAllocateDescriptorSets(device, &ds_ai, &dset) == VK_SUCCESS);

  VkDescriptorBufferInfo dbi{buf, 0, 4096};
  VkWriteDescriptorSet wds{};
  wds.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
  wds.dstSet = dset;
  wds.dstBinding = 0;
  wds.descriptorCount = 1;
  wds.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  wds.pBufferInfo = &dbi;
  vkUpdateDescriptorSets(device, 1, &wds, 0, nullptr);

  VkShaderModuleCreateInfo sm_ci{};
  sm_ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
  sm_ci.codeSize = sizeof(kTestM3ComputeSpv);
  sm_ci.pCode = kTestM3ComputeSpv;
  VkShaderModule sm = VK_NULL_HANDLE;
  CHECK(vkCreateShaderModule(device, &sm_ci, nullptr, &sm) == VK_SUCCESS);

  VkPipelineLayoutCreateInfo pl_ci{};
  pl_ci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
  pl_ci.setLayoutCount = 1;
  pl_ci.pSetLayouts = &dsl;
  VkPipelineLayout playout = VK_NULL_HANDLE;
  CHECK(vkCreatePipelineLayout(device, &pl_ci, nullptr, &playout) == VK_SUCCESS);

  VkComputePipelineCreateInfo cp_ci{};
  cp_ci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
  cp_ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  cp_ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
  cp_ci.stage.module = sm;
  cp_ci.stage.pName = "main";
  cp_ci.layout = playout;
  VkPipeline pipe = VK_NULL_HANDLE;
  CHECK(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &cp_ci, nullptr, &pipe) == VK_SUCCESS);

  VkCommandPoolCreateInfo cmdp_ci{};
  cmdp_ci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
  cmdp_ci.queueFamilyIndex = compute_qf;
  VkCommandPool cmdp = VK_NULL_HANDLE;
  CHECK(vkCreateCommandPool(device, &cmdp_ci, nullptr, &cmdp) == VK_SUCCESS);

  VkCommandBufferAllocateInfo cb_ai{};
  cb_ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
  cb_ai.commandPool = cmdp;
  cb_ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  cb_ai.commandBufferCount = 1;
  VkCommandBuffer cb = VK_NULL_HANDLE;
  CHECK(vkAllocateCommandBuffers(device, &cb_ai, &cb) == VK_SUCCESS);

  VkCommandBufferBeginInfo cbb{};
  cbb.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
  cbb.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  CHECK(vkBeginCommandBuffer(cb, &cbb) == VK_SUCCESS);
  vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
  vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, playout, 0, 1, &dset, 0, nullptr);
  vkCmdDispatch(cb, 4, 2, 1);
  CHECK(vkEndCommandBuffer(cb) == VK_SUCCESS);

  VkFenceCreateInfo f_ci{};
  f_ci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
  VkFence fence = VK_NULL_HANDLE;
  CHECK(vkCreateFence(device, &f_ci, nullptr, &fence) == VK_SUCCESS);

  VkSubmitInfo sub{};
  sub.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
  sub.commandBufferCount = 1;
  sub.pCommandBuffers = &cb;
  CHECK(vkQueueSubmit(queue, 1, &sub, fence) == VK_SUCCESS);
  CHECK(vkWaitForFences(device, 1, &fence, VK_TRUE, 5000000000ULL) == VK_SUCCESS);
  CHECK(vkQueueWaitIdle(queue) == VK_SUCCESS);

  vkDestroyFence(device, fence, nullptr);
  vkDestroyCommandPool(device, cmdp, nullptr);
  vkDestroyPipeline(device, pipe, nullptr);
  vkDestroyPipelineLayout(device, playout, nullptr);
  vkDestroyShaderModule(device, sm, nullptr);
  vkDestroyDescriptorPool(device, dpool, nullptr);
  vkDestroyDescriptorSetLayout(device, dsl, nullptr);
  vkDestroyBuffer(device, buf, nullptr);
  vkFreeMemory(device, mem, nullptr);
  vkDestroyDevice(device, nullptr);
  vkDestroyInstance(instance, nullptr);

  std::printf("[M3 test_panvk_compute_equiv] PASS (%s / %s): vkCmdDispatch(4,2,1) completed\n",
              mode ? mode : "panthor_emu", prof ? prof : "none");
  return 0;
}
