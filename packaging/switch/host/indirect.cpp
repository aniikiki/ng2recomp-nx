// Exercise late-filled indexed draws in the isolated Vulkan smoke target.
#include "../instance_bounds.h"
#include <cstddef>
#include <plume_vulkan.h>

namespace plume {
void DrawSmokeIndexedIndirect(RenderCommandList* cmd, RenderBuffer* args, uint64_t offset) {
  using Packet = ng2::nx::InstanceCommand;
  static_assert(sizeof(Packet) == sizeof(VkDrawIndexedIndirectCommand));
  static_assert(offsetof(Packet, instanceCount) == offsetof(VkDrawIndexedIndirectCommand, instanceCount));
  auto* list = static_cast<VulkanCommandList*>(cmd);
  list->checkActiveRenderPass();
  vkCmdDrawIndexedIndirect(list->vk, static_cast<VulkanBuffer*>(args)->vk, offset, 1, sizeof(Packet));
}
}  // namespace plume
