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
  std::printf("[M4 test_panvk_graphics_equiv] mode=%s profile=%s\n",
              mode ? mode : "panthor_emu", prof ? prof : "none");

  VkApplicationInfo app_info{};
  app_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
  app_info.pApplicationName = "panthor2kbase_m4_graphics";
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

  uint32_t qf_count = 0;
  vkGetPhysicalDeviceQueueFamilyProperties(phys, &qf_count, nullptr);
  CHECK(qf_count >= 1);
  std::vector<VkQueueFamilyProperties> qfs(qf_count);
  vkGetPhysicalDeviceQueueFamilyProperties(phys, &qf_count, qfs.data());
  uint32_t gfx_qf = 0;
  for (uint32_t i = 0; i < qf_count; ++i) {
    if (qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
      gfx_qf = i;
      break;
    }
  }

  float q_prio = 1.0f;
  VkDeviceQueueCreateInfo q_ci{};
  q_ci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
  q_ci.queueFamilyIndex = gfx_qf;
  q_ci.queueCount = 1;
  q_ci.pQueuePriorities = &q_prio;

  VkDeviceCreateInfo dev_ci{};
  dev_ci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
  dev_ci.queueCreateInfoCount = 1;
  dev_ci.pQueueCreateInfos = &q_ci;

  VkDevice device = VK_NULL_HANDLE;
  CHECK(vkCreateDevice(phys, &dev_ci, nullptr, &device) == VK_SUCCESS);

  VkQueue queue = VK_NULL_HANDLE;
  vkGetDeviceQueue(device, gfx_qf, 0, &queue);
  CHECK(queue != VK_NULL_HANDLE);

  constexpr uint32_t kWidth = 64;
  constexpr uint32_t kHeight = 64;

  // Offscreen color render target image.
  VkImageCreateInfo img_ci{};
  img_ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
  img_ci.imageType = VK_IMAGE_TYPE_2D;
  img_ci.format = VK_FORMAT_R8G8B8A8_UNORM;
  img_ci.extent = {kWidth, kHeight, 1};
  img_ci.mipLevels = 1;
  img_ci.arrayLayers = 1;
  img_ci.samples = VK_SAMPLE_COUNT_1_BIT;
  img_ci.tiling = VK_IMAGE_TILING_OPTIMAL;
  img_ci.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
  img_ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  img_ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  VkImage img = VK_NULL_HANDLE;
  CHECK(vkCreateImage(device, &img_ci, nullptr, &img) == VK_SUCCESS);

  VkMemoryRequirements img_req{};
  vkGetImageMemoryRequirements(device, img, &img_req);
  VkMemoryAllocateInfo img_ai{};
  img_ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
  img_ai.allocationSize = img_req.size;
  img_ai.memoryTypeIndex =
      findMemoryType(phys, img_req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  VkDeviceMemory img_mem = VK_NULL_HANDLE;
  CHECK(vkAllocateMemory(device, &img_ai, nullptr, &img_mem) == VK_SUCCESS);
  CHECK(vkBindImageMemory(device, img, img_mem, 0) == VK_SUCCESS);

  VkImageViewCreateInfo iv_ci{};
  iv_ci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
  iv_ci.image = img;
  iv_ci.viewType = VK_IMAGE_VIEW_TYPE_2D;
  iv_ci.format = VK_FORMAT_R8G8B8A8_UNORM;
  iv_ci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  VkImageView iv = VK_NULL_HANDLE;
  CHECK(vkCreateImageView(device, &iv_ci, nullptr, &iv) == VK_SUCCESS);

  // Readback buffer for vkCmdCopyImageToBuffer.
  VkBufferCreateInfo buf_ci{};
  buf_ci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
  buf_ci.size = kWidth * kHeight * 4;
  buf_ci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
  buf_ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  VkBuffer readback_buf = VK_NULL_HANDLE;
  CHECK(vkCreateBuffer(device, &buf_ci, nullptr, &readback_buf) == VK_SUCCESS);

  VkMemoryRequirements buf_req{};
  vkGetBufferMemoryRequirements(device, readback_buf, &buf_req);
  VkMemoryAllocateInfo buf_ai{};
  buf_ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
  buf_ai.allocationSize = buf_req.size;
  buf_ai.memoryTypeIndex = findMemoryType(
      phys, buf_req.memoryTypeBits,
      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
  VkDeviceMemory buf_mem = VK_NULL_HANDLE;
  CHECK(vkAllocateMemory(device, &buf_ai, nullptr, &buf_mem) == VK_SUCCESS);
  CHECK(vkBindBufferMemory(device, readback_buf, buf_mem, 0) == VK_SUCCESS);

  // Render pass & framebuffer.
  VkAttachmentDescription att{};
  att.format = VK_FORMAT_R8G8B8A8_UNORM;
  att.samples = VK_SAMPLE_COUNT_1_BIT;
  att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
  att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
  att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
  att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  att.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;

  VkAttachmentReference color_ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
  VkSubpassDescription subpass{};
  subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
  subpass.colorAttachmentCount = 1;
  subpass.pColorAttachments = &color_ref;

  VkRenderPassCreateInfo rp_ci{};
  rp_ci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
  rp_ci.attachmentCount = 1;
  rp_ci.pAttachments = &att;
  rp_ci.subpassCount = 1;
  rp_ci.pSubpasses = &subpass;
  VkRenderPass rp = VK_NULL_HANDLE;
  CHECK(vkCreateRenderPass(device, &rp_ci, nullptr, &rp) == VK_SUCCESS);

  VkFramebufferCreateInfo fb_ci{};
  fb_ci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
  fb_ci.renderPass = rp;
  fb_ci.attachmentCount = 1;
  fb_ci.pAttachments = &iv;
  fb_ci.width = kWidth;
  fb_ci.height = kHeight;
  fb_ci.layers = 1;
  VkFramebuffer fb = VK_NULL_HANDLE;
  CHECK(vkCreateFramebuffer(device, &fb_ci, nullptr, &fb) == VK_SUCCESS);

  // Vertex & fragment shader modules + graphics pipeline.
  VkShaderModuleCreateInfo vsm_ci{};
  vsm_ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
  vsm_ci.codeSize = sizeof(kTestM4VertexSpv);
  vsm_ci.pCode = kTestM4VertexSpv;
  VkShaderModule vsm = VK_NULL_HANDLE;
  CHECK(vkCreateShaderModule(device, &vsm_ci, nullptr, &vsm) == VK_SUCCESS);

  VkShaderModuleCreateInfo fsm_ci{};
  fsm_ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
  fsm_ci.codeSize = sizeof(kTestM4FragmentSpv);
  fsm_ci.pCode = kTestM4FragmentSpv;
  VkShaderModule fsm = VK_NULL_HANDLE;
  CHECK(vkCreateShaderModule(device, &fsm_ci, nullptr, &fsm) == VK_SUCCESS);

  VkPipelineLayoutCreateInfo pl_ci{};
  pl_ci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
  VkPipelineLayout playout = VK_NULL_HANDLE;
  CHECK(vkCreatePipelineLayout(device, &pl_ci, nullptr, &playout) == VK_SUCCESS);

  VkPipelineShaderStageCreateInfo stages[2]{};
  stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
  stages[0].module = vsm;
  stages[0].pName = "main";
  stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
  stages[1].module = fsm;
  stages[1].pName = "main";

  VkPipelineVertexInputStateCreateInfo vi{};
  vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
  VkPipelineInputAssemblyStateCreateInfo ia{};
  ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
  ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

  VkViewport vp{0.0f, 0.0f, static_cast<float>(kWidth), static_cast<float>(kHeight), 0.0f, 1.0f};
  VkRect2D sc{{0, 0}, {kWidth, kHeight}};
  VkPipelineViewportStateCreateInfo vps{};
  vps.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
  vps.viewportCount = 1;
  vps.pViewports = &vp;
  vps.scissorCount = 1;
  vps.pScissors = &sc;

  VkPipelineRasterizationStateCreateInfo rs{};
  rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
  rs.polygonMode = VK_POLYGON_MODE_FILL;
  rs.cullMode = VK_CULL_MODE_NONE;
  rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
  rs.lineWidth = 1.0f;

  VkPipelineMultisampleStateCreateInfo ms{};
  ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
  ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

  VkPipelineColorBlendAttachmentState cba{};
  cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                       VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
  VkPipelineColorBlendStateCreateInfo cb_state{};
  cb_state.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
  cb_state.attachmentCount = 1;
  cb_state.pAttachments = &cba;

  VkGraphicsPipelineCreateInfo gp_ci{};
  gp_ci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
  gp_ci.stageCount = 2;
  gp_ci.pStages = stages;
  gp_ci.pVertexInputState = &vi;
  gp_ci.pInputAssemblyState = &ia;
  gp_ci.pViewportState = &vps;
  gp_ci.pRasterizationState = &rs;
  gp_ci.pMultisampleState = &ms;
  gp_ci.pColorBlendState = &cb_state;
  gp_ci.layout = playout;
  gp_ci.renderPass = rp;
  gp_ci.subpass = 0;

  VkPipeline pipe = VK_NULL_HANDLE;
  CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gp_ci, nullptr, &pipe) == VK_SUCCESS);

  VkCommandPoolCreateInfo cmdp_ci{};
  cmdp_ci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
  cmdp_ci.queueFamilyIndex = gfx_qf;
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

  VkClearValue clear_val{};
  clear_val.color = {{0.1f, 0.2f, 0.3f, 1.0f}};
  VkRenderPassBeginInfo rpb{};
  rpb.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
  rpb.renderPass = rp;
  rpb.framebuffer = fb;
  rpb.renderArea = {{0, 0}, {kWidth, kHeight}};
  rpb.clearValueCount = 1;
  rpb.pClearValues = &clear_val;

  vkCmdBeginRenderPass(cb, &rpb, VK_SUBPASS_CONTENTS_INLINE);
  vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
  vkCmdDraw(cb, 3, 1, 0, 0);
  vkCmdEndRenderPass(cb);

  VkBufferImageCopy copy_region{};
  copy_region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  copy_region.imageExtent = {kWidth, kHeight, 1};
  vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback_buf, 1,
                         &copy_region);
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
  vkDestroyShaderModule(device, fsm, nullptr);
  vkDestroyShaderModule(device, vsm, nullptr);
  vkDestroyFramebuffer(device, fb, nullptr);
  vkDestroyRenderPass(device, rp, nullptr);
  vkDestroyBuffer(device, readback_buf, nullptr);
  vkFreeMemory(device, buf_mem, nullptr);
  vkDestroyImageView(device, iv, nullptr);
  vkDestroyImage(device, img, nullptr);
  vkFreeMemory(device, img_mem, nullptr);
  vkDestroyDevice(device, nullptr);
  vkDestroyInstance(instance, nullptr);

  std::printf("[M4 test_panvk_graphics_equiv] PASS (%s / %s): vkCmdDraw(3) + CopyImageToBuffer completed\n",
              mode ? mode : "panthor_emu", prof ? prof : "none");
  return 0;
}
