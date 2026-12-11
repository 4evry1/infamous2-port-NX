#pragma once

#include <vulkan/vulkan_core.h>

namespace rsx::lsfg {

inline unsigned OutputMultiplier(const char* value) {
  if (value && value[0] >= '2' && value[0] <= '4' && value[1] == '\0')
    return static_cast<unsigned>(value[0] - '0');
  return 3;
}

template <typename PresentGenerated, typename PresentReal>
VkResult PresentOutputSequence(unsigned multiplier, PresentGenerated present_generated,
                               PresentReal present_real, bool soft_timeout = false) {
  bool suboptimal = false;
  for (unsigned index = 0; index < multiplier - 1; ++index) {
    const VkResult result = present_generated(index);
    // Output zero owns the renderer's acquisition. Only later outputs can fail
    // to acquire without consuming a semaphore or leaving an image held.
    if (soft_timeout && index != 0 && (result == VK_TIMEOUT || result == VK_NOT_READY))
      return suboptimal ? VK_SUBOPTIMAL_KHR : VK_SUCCESS;
    if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR) return result;
    suboptimal |= result == VK_SUBOPTIMAL_KHR;
  }
  const VkResult result = present_real();
  if (soft_timeout && (result == VK_TIMEOUT || result == VK_NOT_READY))
    return suboptimal ? VK_SUBOPTIMAL_KHR : VK_SUCCESS;
  return result == VK_SUCCESS && suboptimal ? VK_SUBOPTIMAL_KHR : result;
}

}  // namespace rsx::lsfg
