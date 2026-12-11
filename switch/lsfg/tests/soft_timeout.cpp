#include "../output_sequence.h"
#include <cassert>
#include <cstdio>
#include <vector>
using namespace rsx::lsfg;

int main() {
  unsigned checks = 0;
  const VkResult errors[] = {VK_TIMEOUT, VK_NOT_READY, VK_ERROR_SURFACE_LOST_KHR,
      VK_ERROR_OUT_OF_DATE_KHR, VK_ERROR_DEVICE_LOST, VK_SUCCESS};
  for (unsigned m = 2; m <= 4; ++m)
    for (bool soft : {false, true})
      for (unsigned fail = 0; fail < m; ++fail)
        for (VkResult error : errors)
          for (unsigned sub = 0; sub <= m; ++sub) {
            std::vector<unsigned> seen;
            auto callback = [&](unsigned i) {
              seen.push_back(i);
              if (i == fail && error != VK_SUCCESS) return error;
              return i == sub ? VK_SUBOPTIMAL_KHR : VK_SUCCESS;
            };
            auto result = PresentOutputSequence(m, callback, [&] { return callback(m - 1); }, soft);
            bool failed = error != VK_SUCCESS;
            unsigned want_calls = failed ? fail + 1 : m;
            assert(seen.size() == want_calls);
            for (unsigned i = 0; i < seen.size(); ++i) assert(seen[i] == i);
            bool dropped = soft && fail > 0 && (error == VK_TIMEOUT || error == VK_NOT_READY);
            VkResult want = failed && !dropped ? error :
                (sub < (failed ? fail : m) ? VK_SUBOPTIMAL_KHR : VK_SUCCESS);
            assert(result == want);
            // Every extra acquisition failure terminates the sequence: no restore
            // retry and no wait on the unsignalled acquisition semaphore.
            ++checks;
          }
  std::printf("soft timeout: %u exhaustive sequence cases passed\n", checks);
}
