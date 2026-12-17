// Switch LSFG processor, adapted from captainamericanx/ca_lsfg_presenter.cpp.
//
// The SDK presenter hands every final presentation of the game's swapchain to this adapter
// through the engine-owned C presentation port. The frame on screen after FSR, upscale and UI is
// captured into the backend's alternating source images, the backend generates the requested intermediate
// frames and presents them in order before the captured real image.
//
// Only one swapchain image is acquired at a time: Horizon's WSI allows a single acquired framebuffer,
// so the generated frame is presented first and the image for the real frame is acquired afterwards,
// from resources the adapter owns.
//
// Failure rules: the original present's semaphore is consumed as soon as the frame's first
// submission waits on it. After that the adapter must produce a present result itself - it never
// falls back to the original path. A result it can still reason about (out of date, suboptimal,
// device loss) is returned. A submission, fence or backend failure may leave GPU work pending, so the
// process is terminated after logging instead of unwinding live Vulkan resources.
//
// This translation unit must not include the SDK device or Vulkan-Hpp: the LSFG wrappers define
// their own vk:: types.
#include "lsfg_context.h"
#ifdef __SWITCH__
#include <hz_input_probe.h>
#endif
#include "hz_wsi_diag.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>


#include <lsfg-vk-backend/lsfgvk.hpp>
#include <lsfg-vk-common/vulkan/command_buffer.hpp>
#include <lsfg-vk-common/vulkan/fence.hpp>
#include <lsfg-vk-common/vulkan/semaphore.hpp>
#include <lsfg-vk-common/vulkan/vulkan.hpp>

#include "frame_history.h"
#include "output_sequence.h"
#include "pause_direct.h"

namespace rsx::lsfg {
namespace {

using Clock = std::chrono::steady_clock;

// (fp3) PS3RECOMP_PRESENT_STATS: what the output sequence spends on the generated presents (acquire, copy, submit and
// present of every output after the first, and of the restore present), cumulative, and how many there were. Written
// by the thread that presents (the recording worker when the renderer's present runs there), read by the backend's
// 10 s line through rsx_present_processor_gen_stats. Relaxed atomics: a diagnostic only.
uint64_t g_gen_ns = 0;
uint64_t g_gen_count = 0;
uint64_t NowNs() {
  return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count());
}

// Accepted real frames between two summary lines.
constexpr uint64_t kFramesPerSummary = 300;
// Frame slots: one original present uses exactly one, and only original presents touch them.
constexpr size_t kFrameSlotCount = 3;
// The backend alternates between two source images.
constexpr size_t kSourceImageCount = 2;

VkImageMemoryBarrier ImageBarrier(VkImage image, VkAccessFlags source_access,
                                  VkAccessFlags destination_access, VkImageLayout before,
                                  VkImageLayout after) {
  VkImageMemoryBarrier barrier{};
  barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  barrier.srcAccessMask = source_access;
  barrier.dstAccessMask = destination_access;
  barrier.oldLayout = before;
  barrier.newLayout = after;
  barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.image = image;
  barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  return barrier;
}

std::string FormatDouble(double value) {
  char text[32];
  std::snprintf(text, sizeof(text), "%.2f", value);
  return text;
}

// Fatal failure the adapter cannot recover from: GPU work may be pending, so nothing is destroyed.
using FailFatallyCallback = std::function<void(const char* reason, VkResult result)>;

// One recorded submission: a command buffer, its completion fence, and whether it is still pending.
class CommandSlot {
 public:
  CommandSlot(const vk::Vulkan& vulkan, FailFatallyCallback fail_fatally)
      : vulkan_(vulkan),
        fail_fatally_(std::move(fail_fatally)),
        command_buffer_(vulkan),
        fence_(vulkan) {}

  // Waits for this slot's submission. A fence that does not signal inside the routine bound leaves
  // the slot's GPU resources in an unknown state, so callers that are mid-frame treat it as fatal.
  bool WaitForCompletion() {
    if (!is_pending_) {
      return true;
    }
    bool signaled = false;
    try {
      signaled = fence_.wait(vulkan(), kRoutineWaitTimeoutNanoseconds);
    } catch (const std::exception&) {
      signaled = false;
    }
    if (signaled) {
      is_pending_ = false;
    }
    return signaled;
  }

  // The queue has already been drained, so this must not block; it only settles the flag.
  void AwaitCompletionNoThrow() noexcept { is_pending_ = false; }

  // Resets the fence the next submission signals, after the previous one completed.
  void Prepare() {
    if (!WaitForCompletion()) {
      fail_fatally_("a frame fence", VK_TIMEOUT);
    }
    fence_.reset(vulkan());
  }

  vk::CommandBuffer& command_buffer() { return command_buffer_; }

  // Submits through the backend's own wrapper inside the queue callback, which holds the device
  // queue lock for the submit alone. The callback itself must not fail.
  void Submit(const WithQueue& with_queue, std::vector<VkSemaphore> wait_semaphores,
              std::vector<VkSemaphore> signal_semaphores) {
    const VkResult reached = with_queue([&](VkQueue) {
      try {
        // The wrapper takes the inverse-signalled fence and submits on the backend's borrowed
        // queue, which is this same queue; the queue lock is held by the callback.
        command_buffer_.submit(vulkan(), std::move(wait_semaphores), VK_NULL_HANDLE, 0,
                               std::move(signal_semaphores), VK_NULL_HANDLE, 0, fence_.handle());
      } catch (const std::exception&) {
        fail_fatally_("the LSFG frame submission", VK_ERROR_UNKNOWN);
      }
      return VK_SUCCESS;
    });
    if (reached != VK_SUCCESS) {
      fail_fatally_("reaching the graphics queue", reached);
    }
    is_pending_ = true;
  }

  ~CommandSlot() noexcept { AwaitCompletionNoThrow(); }

 private:
  const vk::Vulkan& vulkan() const { return vulkan_; }

  const vk::Vulkan& vulkan_;
  FailFatallyCallback fail_fatally_;
  vk::CommandBuffer command_buffer_;
  vk::Fence fence_;
  bool is_pending_ = false;
};

// A semaphore of the adapter's own, used for image acquisition and for presenting.
class OwnedSemaphore {
 public:
  explicit OwnedSemaphore(const vk::Vulkan& vulkan) : semaphore_(vulkan) {}
  VkSemaphore handle() const { return semaphore_.handle(); }

 private:
  vk::Semaphore semaphore_;
};

// The fence protects both the command buffer and the semaphore consumed by that submission.
struct CopySlot {
  CopySlot(const vk::Vulkan& vulkan, const FailFatallyCallback& fail_fatally)
      : copy(vulkan, fail_fatally), acquire(vulkan) {}
  CommandSlot copy;
  OwnedSemaphore acquire;
};

struct FrameSlot {
  FrameSlot(const vk::Vulkan& vulkan, const FailFatallyCallback& fail_fatally, unsigned multiplier)
      : capture(vulkan, fail_fatally) {
    // Each output after the first has its own submission. Recording the next copy need not
    // block the CPU on the preceding output's command fence.
    for (unsigned i = 1; i < multiplier; ++i)
      copies.push_back(std::make_unique<CopySlot>(vulkan, fail_fatally));
  }
  CommandSlot capture;
  std::vector<std::unique_ptr<CopySlot>> copies;
};

// The SDK records immediately from const vector references. The serialized
// presenter can reuse these two lists after each SDK call returns.
class ImageBarrierLists {
 public:
  ImageBarrierLists() {
    before_.reserve(kBarriersPerList);
    after_.reserve(kBarriersPerList);
  }

  const std::vector<vk::Barrier>& Before(std::initializer_list<vk::Barrier> barriers) {
    before_.assign(barriers);
    return before_;
  }

  const std::vector<vk::Barrier>& After(std::initializer_list<vk::Barrier> barriers) {
    after_.assign(barriers);
    return after_;
  }

 private:
  static constexpr size_t kBarriersPerList = 2;
  std::vector<vk::Barrier> before_;
  std::vector<vk::Barrier> after_;
};

// The backend context for one connection, from Configure to Reset.
class BackendConnection {
 public:
  BackendConnection(lsfgvk::backend::Instance& instance, VkDevice device, VkSwapchainKHR swapchain,
                    VkExtent2D extent, VkExtent2D hud_corner, unsigned output_multiplier)
      : swapchain_(swapchain), extent_(extent), hud_corner_(hud_corner), instance_(instance) {
    context_ = &instance_.openLocalContext(extent.width, extent.height, false, 1.0f / kFlowScale,
                                           true, output_multiplier - 1);
    const vk::Vulkan& vulkan_instance = instance_.vulkan();
    uint32_t image_count = 0;
    VkResult result =
        vulkan_instance.df().GetSwapchainImagesKHR(device, swapchain, &image_count, nullptr);
    if (result != VK_SUCCESS || image_count == 0) {
      throw lsfgvk::backend::error("cannot enumerate the swapchain images");
    }
    images_.resize(image_count);
    result =
        vulkan_instance.df().GetSwapchainImagesKHR(device, swapchain, &image_count, images_.data());
    if (result != VK_SUCCESS) {
      throw lsfgvk::backend::error("cannot read the swapchain images");
    }
    images_.resize(image_count);
  }

  lsfgvk::backend::Context& context() { return *context_; }
  VkSwapchainKHR swapchain() const { return swapchain_; }
  VkExtent2D extent() const { return extent_; }
  VkExtent2D hud_corner() const { return hud_corner_; }
  const std::vector<VkImage>& images() const { return images_; }

  VkImage source_image(size_t index) const { return instance_.sourceImage(*context_, index); }

  VkImage destination_image(size_t index) const {
    return instance_.destinationImage(*context_, index);
  }

  void record_generation(const vk::CommandBuffer& command_buffer) {
    instance_.recordFrame(*context_, command_buffer);
  }

  // Closes the backend context exactly once; called before the instance is destroyed.
  void close_context() {
    if (!context_) {
      return;
    }
    instance_.closeContext(*context_);
    context_ = nullptr;
  }

 private:
  VkSwapchainKHR swapchain_;
  VkExtent2D extent_;
  VkExtent2D hud_corner_;
  lsfgvk::backend::Instance& instance_;
  lsfgvk::backend::Context* context_ = nullptr;
  std::vector<VkImage> images_;
};

// Periodic counters. Bounded: no per-frame history is kept.
struct Counters {
  uint64_t real_frames = 0;
  uint64_t generated_presents = 0;
  uint64_t capture_warmups = 0;
  uint64_t bypasses = 0;
  uint64_t accepted_in_window = 0;
  uint64_t real_interval_count = 0;
  double real_interval_total_ms = 0.0;
  double real_interval_min_ms = std::numeric_limits<double>::max();
  double real_interval_max_ms = 0.0;
  double processing_total_ms = 0.0;
  uint64_t processing_in_window = 0;

  void AddRealInterval(double milliseconds) {
    real_interval_count += 1;
    real_interval_total_ms += milliseconds;
    real_interval_min_ms = std::min(real_interval_min_ms, milliseconds);
    real_interval_max_ms = std::max(real_interval_max_ms, milliseconds);
  }

  double MeanRealInterval() const {
    return real_interval_count == 0 ? 0.0 : real_interval_total_ms / double(real_interval_count);
  }

  double MeanProcessing() const {
    return processing_in_window == 0 ? 0.0 : processing_total_ms / double(processing_in_window);
  }

  void ClearWindow() {
    accepted_in_window = 0;
    real_interval_count = 0;
    real_interval_total_ms = 0.0;
    real_interval_min_ms = std::numeric_limits<double>::max();
    real_interval_max_ms = 0.0;
    processing_total_ms = 0.0;
    processing_in_window = 0;
  }
};

// Times one present, in CPU wall time. These are not GPU times or display timestamps.
class PresentStopwatch {
 public:
  PresentStopwatch() : started_(Clock::now()) {}

  double ElapsedMilliseconds() const {
    return std::chrono::duration<double, std::milli>(Clock::now() - started_).count();
  }

  Clock::time_point started() const { return started_; }

 private:
  Clock::time_point started_;
};

class LsfgProcessor final {
 public:
  explicit LsfgProcessor(DeviceContext context)
      : context_(std::move(context)),
        fail_fatally_([this](const char* reason, VkResult result) noexcept {
          FailFatally(reason, result);
        }) {
  }

  ~LsfgProcessor() { ResetInternal(); }

  VkImageUsageFlags RequestedSwapchainUsage() const {
    return VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  }

  bool Configure(const Description& description);

  VkResult Present(const VkPresentInfoKHR& original_present_info, uint64_t guest_frame_serial,
                   bool interpolation_allowed);

  void Reset(uint64_t swapchain_generation) {
    (void)swapchain_generation;
    ResetInternal();
  }

 private:
  // Queued and present results, with the generated and acquisition sub-results folded in.
  VkResult PresentFrame(const VkPresentInfoKHR& original_present_info, uint64_t guest_frame_serial,
                        bool interpolation_allowed);
  VkResult PresentInterpolated(const VkPresentInfoKHR& original_present_info, bool should_generate,
                               bool prioritize_action, uint32_t source_index);
  VkResult SubmitCapture(FrameSlot& slot, uint32_t image_index, uint32_t source_index,
                         bool should_generate, std::vector<VkSemaphore> original_waits);
  VkResult SubmitCopyAndPresent(CopySlot& slot, const VkPresentInfoKHR& original,
                                VkImage image_to_copy, VkImage real_source);
  void CopyHudCorner(vk::CommandBuffer& commands, VkImage real_source, VkImage output);

  bool ConfigureConnection(const Description& description);
  bool ValidateDescription(const Description& description, std::string& reason) const;
  bool HasRequiredBlitSupport(VkFormat swapchain_format, std::string& reason) const;
  void ResetInternal();
  void ResetResources();
  void LogSummaryIfDue();
  void Log(const std::string& line) const;
  // Logs and terminates: GPU work may still be pending, so nothing is destroyed.
  [[noreturn]] void FailFatally(const char* reason, VkResult result) const noexcept;

  VkResult PresentToQueue(const VkPresentInfoKHR& info, const char* phase,
                          uint64_t* queue_ns = nullptr) const;

  const DeviceContext context_;
  // The logger the wiring injected, captured for the fatal path used from deep inside a frame.
  FailFatallyCallback fail_fatally_;
  // Semaphores the adapter signals for its two presentations of a frame. Created with the
  // connection, which is the only time the backend's Vulkan wrapper is available.
  std::vector<std::unique_ptr<OwnedSemaphore>> capture_output_;
  std::vector<std::unique_ptr<OwnedSemaphore>> restore_output_;
  std::unique_ptr<lsfgvk::backend::Instance> backend_;
  std::unique_ptr<BackendConnection> connection_;
  std::vector<std::unique_ptr<FrameSlot>> slots_;
  // Valid only while a connection exists; cleared on reset so it can never be used afterwards.
  const vk::Vulkan* vulkan_ = nullptr;
  ImageBarrierLists barriers_;
  FrameHistory history_;
  OutputPacing pacing_{context_.options.pacing};
  PauseDirect pause_direct_;
  Counters counters_;
  Clock::time_point last_real_frame_time_{};
  uint64_t submitted_dispatches_ = 0;
  uint64_t test_extra_acquires_ = 0;
  bool has_last_real_frame_time_ = false;
  bool has_logged_generated_ = false;
  PFN_vkQueueWaitIdle queue_wait_idle_ = nullptr;
};

// Purely advisory limits; the capability checks that decide are the Vulkan format and feature ones.
bool LsfgProcessor::ValidateDescription(const Description& description,
                                                      std::string& reason) const {
  if (!description.fifo_presentation) {
    reason = "the swapchain does not present with vsync (FIFO or FIFO relaxed)";
    return false;
  }
  if (!description.swapchain_images || description.swapchain_images->empty() ||
      description.swapchain == VK_NULL_HANDLE) {
    reason = "the swapchain has no images";
    return false;
  }
  if (description.present_queue_family != context_.handles.queue_family) {
    reason = "the present and graphics queue families differ";
    return false;
  }
  if (description.swapchain_extent.width == 0 || description.swapchain_extent.height == 0) {
    reason = "the swapchain extent is empty";
    return false;
  }
  if (description.swapchain_extent.width > kMaxExtentWidth ||
      description.swapchain_extent.height > kMaxExtentHeight) {
    reason = "the swapchain extent is larger than 1280x720";
    return false;
  }
  if (!IsSupportedSwapchainFormat(description.swapchain_format)) {
    reason = "the swapchain format is not R8G8B8A8 or B8G8R8A8 UNORM";
    return false;
  }
  const VkImageUsageFlags requested = RequestedSwapchainUsage();
  if ((description.swapchain_usage & requested) != requested) {
    reason = "the swapchain was not created with the transfer usages the adapter needs";
    return false;
  }
  return true;
}

// The adapter blits the swapchain image to and from the RGBA8 backend images, so the swapchain format
// needs both blit directions and RGBA8 needs both as well.
bool LsfgProcessor::HasRequiredBlitSupport(VkFormat swapchain_format,
                                                         std::string& reason) const {
  if (!context_.handles.get_instance_proc_addr) {
    reason = "the loader has no vkGetInstanceProcAddr";
    return false;
  }
  const auto get_physical_device_format_properties =
      reinterpret_cast<PFN_vkGetPhysicalDeviceFormatProperties>(
          context_.handles.get_instance_proc_addr(context_.handles.instance,
                                                  "vkGetPhysicalDeviceFormatProperties"));
  if (!get_physical_device_format_properties) {
    reason = "vkGetPhysicalDeviceFormatProperties is not available";
    return false;
  }
  const auto has_blit_flags = [&](VkFormat format, VkFormatFeatureFlags required) {
    VkFormatProperties properties{};
    get_physical_device_format_properties(context_.handles.physical_device, format, &properties);
    return (properties.optimalTilingFeatures & required) == required;
  };

  if (!has_blit_flags(swapchain_format,
                      VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT)) {
    reason = "the swapchain format has no optimal-tiling blit source and destination support";
    return false;
  }
  if (!has_blit_flags(VK_FORMAT_R8G8B8A8_UNORM,
                      VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT)) {
    reason = "R8G8B8A8_UNORM has no optimal-tiling blit source and destination support";
    return false;
  }
  return true;
}

bool LsfgProcessor::Configure(const Description& description) {
  try {
    return ConfigureConnection(description);
  } catch (const std::exception& error) {
    FailFatally(error.what(), VK_ERROR_UNKNOWN);
  } catch (...) {
    FailFatally("an unknown exception while configuring", VK_ERROR_UNKNOWN);
  }
}

bool LsfgProcessor::ConfigureConnection(const Description& description) {
  ResetInternal();

  std::string reason;
  if (!ValidateDescription(description, reason)) {
    Log("[LSFG] not used for this swapchain: " + reason);
    return false;
  }
  // shaderStorageImageExtendedFormats is enabled on the device by the wiring layer; a device without
  // it would make the backend's compute passes invalid, so this is checked before any resource.
  if (!HasRequiredBlitSupport(description.swapchain_format, reason)) {
    Log("[LSFG] not used for this swapchain: " + reason);
    return false;
  }

  // The backend creates its own device resources and may submit while initializing, so both it and
  // the context are built inside the synchronized queue callback.
  bool is_initialized = false;
  std::string initialization_error;
  const VkResult reached = context_.with_queue([&](VkQueue) {
    try {
      lsfgvk::backend::BorrowedDevice borrowed{};
      borrowed.instance = context_.handles.instance;
      borrowed.physicalDevice = context_.handles.physical_device;
      borrowed.device = context_.handles.device;
      borrowed.queueFamilyIndex = context_.handles.queue_family;
      borrowed.queue = context_.handles.queue;
      borrowed.getInstanceProcAddr = context_.handles.get_instance_proc_addr;
      if (!context_.options.pipeline_cache_path.empty()) {
        borrowed.pipelineCachePath = std::filesystem::path(context_.options.pipeline_cache_path);
      }
      backend_ = std::make_unique<lsfgvk::backend::Instance>(
          borrowed, std::filesystem::path(context_.options.shader_dll_path), false);
      connection_ = std::make_unique<BackendConnection>(*backend_, context_.handles.device,
                                                        description.swapchain,
                                                        description.swapchain_extent, description.hud_corner,
                                                        context_.options.output_multiplier);
      for (size_t index = 0; index < kFrameSlotCount; ++index) {
        slots_.push_back(std::make_unique<FrameSlot>(backend_->vulkan(), fail_fatally_,
                                                    context_.options.output_multiplier));
      }
      // Index present semaphores by acquired image, so reuse follows swapchain reacquisition.
      for (size_t index = 0; index < description.swapchain_images->size(); ++index) {
        capture_output_.push_back(std::make_unique<OwnedSemaphore>(backend_->vulkan()));
        restore_output_.push_back(std::make_unique<OwnedSemaphore>(backend_->vulkan()));
      }
      vulkan_ = &backend_->vulkan();
      is_initialized = true;
    } catch (const std::exception& error) {
      initialization_error = error.what();
    }
    return VK_SUCCESS;
  });
  if (reached != VK_SUCCESS) {
    Log("[LSFG] disabled: the graphics queue could not be reached");
    return false;
  }

  if (!is_initialized) {
    // A failure here may or may not have submitted work. The backend either unwound itself or did
    // not get far enough to own a queue submission; the process cannot tell them apart safely, so a
    // backend that fails after the device was touched is fatal rather than silently continuing.
    if (backend_) {
      FailFatally(initialization_error.c_str(), VK_ERROR_INITIALIZATION_FAILED);
    }
    Log("[LSFG] disabled: " + initialization_error);
    ResetInternal();
    return false;
  }

  history_.Reset();
  pacing_ = OutputPacing(context_.options.pacing);
  pause_direct_ = {};
  counters_ = Counters{};
  submitted_dispatches_ = 0;
  has_last_real_frame_time_ = false;
  has_logged_generated_ = false;

  char line[192];
  std::snprintf(line, sizeof(line),
                "[LSFG] enabled: %ux, motion %.0f%%, performance mode, %ux%u output, %u swapchain "
                "images",
                context_.options.output_multiplier, kFlowScale * 100.0f, description.swapchain_extent.width,
                description.swapchain_extent.height,
                unsigned(description.swapchain_images->size()));
  Log(line);
  if (pacing_.adaptive()) {
    std::snprintf(line, sizeof(line),
                  "[LSFG-pacing] mode=%s slow_ms=%u consecutive=%u burst=%u warmup=%u",
                  pacing_.name(), unsigned(OutputPacing::kSlowRestoreNs / 1000000),
                  OutputPacing::kRequiredStalls, OutputPacing::kDirectFrames, kAcceptedFramesPerWarmup);
    Log(line);
  } else if (pacing_.enabled()) {
    Log("[LSFG-pacing] mode=real diagnostic: original images only");
  }
  return true;
}

VkResult LsfgProcessor::Present(const VkPresentInfoKHR& original_present_info,
                                              uint64_t guest_frame_serial,
                                              bool interpolation_allowed) {
  try {
    const VkResult result = PresentFrame(original_present_info, guest_frame_serial, interpolation_allowed);
    if (pacing_.Finish(result == VK_SUCCESS)) {
      const auto& c = pacing_.counts();
      char line[256];
      std::snprintf(line, sizeof(line),
                    "[LSFG-pacing] mode=%s frames=%llu restores=%llu slow=%llu triggers=%llu direct=%llu resumes=%llu",
                    pacing_.name(), (unsigned long long)c.frames, (unsigned long long)c.restores,
                    (unsigned long long)c.slow, (unsigned long long)c.triggers, (unsigned long long)c.direct,
                    (unsigned long long)c.resumes);
      Log(line);
    }
    return result;
  } catch (const std::exception& error) {
    FailFatally(error.what(), VK_ERROR_UNKNOWN);
  } catch (...) {
    FailFatally("an unknown exception while presenting", VK_ERROR_UNKNOWN);
  }
}

VkResult LsfgProcessor::PresentFrame(const VkPresentInfoKHR& original_present_info,
                                                   uint64_t guest_frame_serial,
                                                   bool interpolation_allowed) {
  // Without a connection the adapter must not present at all: the SDK only calls Present while the
  // processor is configured for the connection, so this is a contract break, not a fallback.
  if (!connection_ || !vulkan_) {
    FailFatally("a present without a configured connection", VK_ERROR_UNKNOWN);
  }

  // The adapter only ever handles the swapchain it was configured for. Anything else is a contract
  // violation the SDK documents as impossible, and guessing a fallback would desynchronize the
  // backend's source parity from the policy's.
  if (original_present_info.swapchainCount != 1 || !original_present_info.pSwapchains ||
      original_present_info.pSwapchains[0] != connection_->swapchain() ||
      !original_present_info.pImageIndices ||
      original_present_info.pImageIndices[0] >= connection_->images().size()) {
    FailFatally("a present outside the configured swapchain", VK_ERROR_UNKNOWN);
  }
  if (original_present_info.pNext != nullptr) {
    // An extension chain the adapter cannot inspect would be dropped from its own presents, changing
    // what the presentation means. The presenter does not use one; treat it as a contract break.
    FailFatally("a present with an extension chain", VK_ERROR_UNKNOWN);
  }
  // Dropping a wait would present an image the renderer has not finished writing, so a count without
  // its pointer is fatal before anything is observed or submitted.
  if (original_present_info.waitSemaphoreCount > 0 && !original_present_info.pWaitSemaphores) {
    FailFatally("a present with waits but no wait semaphores", VK_ERROR_UNKNOWN);
  }

  const PresentStopwatch stopwatch;
  const uint64_t now_milliseconds = uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                 stopwatch.started().time_since_epoch())
                                                 .count());

  // Exactly one history decision per frame, before anything can be submitted for it.
#ifdef __SWITCH__
  const bool direct_action = interpolation_allowed && guest_frame_serial && hz_action_direct_frame();
  const bool paused_guest = context_.options.pause_direct && interpolation_allowed &&
                            guest_frame_serial && hz_input_enabled() && hz_input_paused();
  const bool direct_pause = pause_direct_.Observe(
      guest_frame_serial, paused_guest ? uint32_t(hz_input_stamp() >> 32) : 0,
      paused_guest ? hz_pause_epoch() : 0);
#else
  const bool direct_action = false;
  const bool direct_pause = false;
#endif
#ifdef __SWITCH__
  const bool early_action = pacing_.adaptive() && hz_action_real_frame();
  const bool priority = early_action || (pacing_.adaptive() && hz_input_paused());
#else
  const bool priority = false;
#endif
  const bool pacing_direct = pacing_.Begin(guest_frame_serial, now_milliseconds,
                                            interpolation_allowed && !direct_action && !direct_pause, priority);
  // Use the existing direct-action history rule. It keeps capture parity
  // and requires two fresh source dispatches before interpolation resumes.
  const bool direct = direct_action || direct_pause || pacing_direct;
  const PresentationPlan plan =
      history_.Observe(guest_frame_serial, interpolation_allowed, now_milliseconds, direct);

  if (plan.decision == PresentationDecision::kPassthrough) {
    const VkResult result = PresentToQueue(original_present_info,
        direct_pause ? "lsfg-pause-direct-present" :
        direct_action ? "lsfg-action-direct-present" :
        pacing_direct ? "lsfg-pacing-real-present" : "lsfg-passthrough");
    const bool is_presented = result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR;
    if (is_presented) {
      counters_.bypasses += 1;
      counters_.processing_total_ms += stopwatch.ElapsedMilliseconds();
      counters_.processing_in_window += 1;
      LogSummaryIfDue();
    }
    // Only a repeated serial of the frame last accepted is the same guest refresh, so only that
    // keeps the continuous-motion baseline. UI, inactive and stale frames all break the motion the
    // interval mean describes.
    const bool is_repeated_accepted_serial =
        is_presented && !direct && interpolation_allowed && guest_frame_serial != 0 &&
        history_.has_accepted_serial() && guest_frame_serial == history_.last_accepted_serial();
    if (!is_repeated_accepted_serial) {
      has_last_real_frame_time_ = false;
    }
    return result;
  }

  const bool continuous = plan.decision == PresentationDecision::kGenerate;
#ifdef __SWITCH__
  const bool prioritize_action = continuous && (early_action || hz_action_real_frame());
#else
  const bool prioritize_action = false;
#endif
  const bool should_generate = continuous && !prioritize_action;
  const VkResult result = PresentInterpolated(original_present_info, should_generate, prioritize_action,
                                              uint32_t(plan.source_index));
  const bool is_presented = result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR;
  if (!is_presented) {
    // The real frame did not reach the host, so it is not an accepted frame and the baseline breaks.
    has_last_real_frame_time_ = false;
    return result;
  }

  counters_.real_frames += 1;
  counters_.accepted_in_window += 1;
  if (has_last_real_frame_time_) {
    const double elapsed_milliseconds =
        std::chrono::duration<double, std::milli>(stopwatch.started() - last_real_frame_time_)
            .count();
    // A gap longer than a continuous interval (a menu, a pause) or a clock regression is not motion
    // the interval mean should describe, so it is counted as a frame but not as an interval.
    if (elapsed_milliseconds >= 0.0 &&
        elapsed_milliseconds <= double(kMaxContinuousIntervalMilliseconds)) {
      counters_.AddRealInterval(elapsed_milliseconds);
    }
  }
  last_real_frame_time_ = stopwatch.started();
  has_last_real_frame_time_ = true;
  if (!continuous) {
    counters_.capture_warmups += 1;
  }
  counters_.processing_total_ms += stopwatch.ElapsedMilliseconds();
  counters_.processing_in_window += 1;
  LogSummaryIfDue();

  return result;
}

VkResult LsfgProcessor::PresentToQueue(const VkPresentInfoKHR& info, const char* phase,
                                      uint64_t* queue_ns) const {
  hz_wsi_phase(phase);
  VkResult presented = VK_SUCCESS;
#ifdef __SWITCH__
  const uint64_t start_ns = hz_input_enabled() ? hz_input_now_ns() : 0;
#endif
  const VkResult reached = context_.with_queue([&](VkQueue queue) {
    hz_wsi_begin();
    const uint64_t queued_at = queue_ns ? NowNs() : 0;
    presented = vulkan_->df().QueuePresentKHR(queue, &info);
    if (queue_ns) *queue_ns = NowNs() - queued_at;
    if (presented == VK_ERROR_OUT_OF_DATE_KHR && hz_wsi_session_closed())
      presented = VK_ERROR_SURFACE_LOST_KHR;
    if (presented != VK_SUCCESS)
      hz_wsi_report("vkQueuePresentKHR(LSFG)", int(presented), "return-to-renderer");
    return presented;
  });
  hz_wsi_phase("idle");
  const VkResult result = reached != VK_SUCCESS ? reached : presented;
#ifdef __SWITCH__
  if (start_ns) hz_input_queue_image(phase, start_ns, (int)result,
      info.swapchainCount == 1 && info.pImageIndices ? info.pImageIndices[0] : UINT32_MAX);
#endif
  return result;
}

VkResult LsfgProcessor::PresentInterpolated(
    const VkPresentInfoKHR& original_present_info, bool should_generate, bool prioritize_action, uint32_t source_index) {
  const uint32_t image_index = original_present_info.pImageIndices[0];
  FrameSlot& slot = *slots_[size_t(image_index) % slots_.size()];

  // Every wait the original present carried is forwarded untruncated.
  std::vector<VkSemaphore> original_waits;
  if (original_present_info.waitSemaphoreCount > 0) {
    original_waits.assign(
        original_present_info.pWaitSemaphores,
        original_present_info.pWaitSemaphores + original_present_info.waitSemaphoreCount);
  }
  VkResult result =
      SubmitCapture(slot, image_index, source_index, should_generate, std::move(original_waits));
  if (result != VK_SUCCESS) {
    return result;
  }

  const VkSemaphore capture_output = capture_output_[image_index]->handle();
  VkPresentInfoKHR capture_present = original_present_info;
  capture_present.pWaitSemaphores = &capture_output;
  capture_present.waitSemaphoreCount = 1;
  if (!should_generate) {
    // Warmup: the capture was recorded and dispatched, the real image is presented as it is.
    return PresentToQueue(capture_present, prioritize_action ? "lsfg-action-real-present" : "lsfg-warmup-present");
  }

  const VkImage real_source = connection_->source_image(source_index);
  return PresentOutputSequence(context_.options.output_multiplier, [&](unsigned index) {
    // The original acquisition already holds destination zero. Subsequent outputs each
    // acquire one image after the preceding present, as required by the Horizon WSI.
    const uint64_t generated_start = index == 0 ? 0u : NowNs();
    const VkResult presented = index == 0
        ? PresentToQueue(capture_present, "lsfg-first-generated-present")
        : SubmitCopyAndPresent(*slot.copies[index - 1], original_present_info,
                               connection_->destination_image(index), real_source);
    if (index != 0) {
      __atomic_fetch_add(&g_gen_ns, NowNs() - generated_start, __ATOMIC_RELAXED);
      __atomic_fetch_add(&g_gen_count, 1u, __ATOMIC_RELAXED);
    }
    if (presented == VK_SUCCESS || presented == VK_SUBOPTIMAL_KHR) {
      ++counters_.generated_presents;
      if (!has_logged_generated_) {
        has_logged_generated_ = true;
        char line[128];
        std::snprintf(line, sizeof(line), "[LSFG] first generated frame presented at %ux%u",
                      connection_->extent().width, connection_->extent().height);
        Log(line);
      }
    }
    return presented;
  }, [&]() {
    const uint64_t restore_start = NowNs();
    const VkResult restored = SubmitCopyAndPresent(*slot.copies.back(), original_present_info, real_source, real_source);
    __atomic_fetch_add(&g_gen_ns, NowNs() - restore_start, __ATOMIC_RELAXED);
    return restored;
  }, context_.options.soft_timeout);
}

VkResult LsfgProcessor::SubmitCapture(FrameSlot& slot, uint32_t image_index,
                                                    uint32_t source_index, bool should_generate,
                                                    std::vector<VkSemaphore> original_waits) {
  hz_wsi_phase("lsfg-capture-fence");
  slot.capture.Prepare();
  hz_wsi_phase("lsfg-capture-record");

  // The policy alternates capture parity once per submitted dispatch; a frame can only be captured
  // into the image its own parity names.
  const uint32_t expected_source_index = uint32_t(submitted_dispatches_ & 1u);
  if (source_index != expected_source_index) {
    FailFatally("the capture parity diverged from the submitted dispatches", VK_ERROR_UNKNOWN);
  }

  const vk::Vulkan& vulkan_instance = *vulkan_;
  const VkImage swapchain_image = connection_->images()[image_index];
  const VkImage source = connection_->source_image(source_index);
  const VkExtent2D extent = connection_->extent();

  // The source image still holds the previous frame, and the backend's last dispatch read it, so the
  // capture overwrites it only after both the transfer read and the shader read are visible.
  const VkImageMemoryBarrier to_transfer_src =
      ImageBarrier(swapchain_image, VK_ACCESS_MEMORY_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                   VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
  const VkImageMemoryBarrier back_to_present =
      ImageBarrier(swapchain_image, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT,
                   VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
  const VkImageMemoryBarrier source_to_dst =
      ImageBarrier(source, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT,
                   VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_GENERAL,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
  const VkImageMemoryBarrier source_back_to_read =
      ImageBarrier(source, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);

  vk::CommandBuffer& commands = slot.capture.command_buffer();
  commands.begin(vulkan_instance);
  // The SDK blit records ALL_COMMANDS -> TRANSFER with these image
  // transitions. A standalone insertBarriers adds a broader dependency.
  commands.blitImage(vulkan_instance, barriers_.Before({to_transfer_src, source_to_dst}),
                     {swapchain_image, source}, extent,
                     barriers_.After({back_to_present, source_back_to_read}));

  if (submitted_dispatches_ == 0) {
    // The first dispatch reads both source images; the other one starts as this frame's copy.
    const VkImage seed = connection_->source_image((source_index + 1) % kSourceImageCount);
    const VkImageMemoryBarrier seed_to_dst =
        ImageBarrier(seed, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT,
                     VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_GENERAL,
                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    const VkImageMemoryBarrier seed_back_to_read =
        ImageBarrier(seed, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
    commands.blitImage(vulkan_instance, barriers_.Before({to_transfer_src, seed_to_dst}),
                       {swapchain_image, seed}, extent,
                       barriers_.After({back_to_present, seed_back_to_read}));
  }

  // The backend records its own compute passes and the memory barriers between them.
  connection_->record_generation(commands);

  if (should_generate) {
    const VkImage generated = connection_->destination_image(0);
    commands.blitImage(
        vulkan_instance,
        barriers_.Before({
            ImageBarrier(generated, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                         VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL),
            ImageBarrier(swapchain_image, VK_ACCESS_MEMORY_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                         VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL),
        }),
        {generated, swapchain_image}, extent,
        barriers_.After({ImageBarrier(generated, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                      VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL),
         ImageBarrier(swapchain_image, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT,
                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR)}));
    CopyHudCorner(commands, source, swapchain_image);
  }
  commands.end(vulkan_instance);

  // The original present's semaphores are consumed by this submission; nothing presents the original
  // image after it, so the adapter reports the outcome itself from here on.
  hz_wsi_phase("lsfg-capture-submit");
  slot.capture.Submit(context_.with_queue, std::move(original_waits),
                      {capture_output_[image_index]->handle()});
  submitted_dispatches_ += 1;
  return VK_SUCCESS;
}

void LsfgProcessor::CopyHudCorner(vk::CommandBuffer& commands, VkImage real_source, VkImage output) {
  // Keep the text from the real frame sharp when the numeric values change.
  const VkExtent2D corner = connection_->hud_corner();
  if (corner.width && corner.height) {
    auto copy = [&](VkImage origin, VkExtent2D extent) {
      commands.blitImage(*vulkan_,
          barriers_.Before({ImageBarrier(origin, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                        VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL),
           ImageBarrier(output, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                        VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL)}),
          {origin, output}, extent,
          barriers_.After({ImageBarrier(origin, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT,
                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL),
           ImageBarrier(output, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT,
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR)}));
    };
    copy(real_source, corner);
#ifdef __SWITCH__
    if (hz_input_overlay_enabled() && corner.width >= 7 * 12) {
      // Only generated outputs use this method. Preserve the previous source ID
      // in field one, alongside the incoming source ID in field two.
      const unsigned previous = connection_->source_image(0) == real_source ? 1u : 0u;
      copy(connection_->source_image(previous), {7 * 12, corner.height});
    }
#endif
  }
}

VkResult LsfgProcessor::SubmitCopyAndPresent(CopySlot& slot, const VkPresentInfoKHR& original,
                                             VkImage source, VkImage real_source) {
  // The restore frame's image is acquired outside the queue lock: waiting for an image while holding
  // the queue lock would stall the renderer that has to present the frame releasing it.
  hz_wsi_phase("lsfg-extra-fence");
  slot.copy.Prepare();
  uint32_t restored_image = 0;
  hz_wsi_begin();
  const bool injected = context_.options.test_timeout_every != 0 &&
                        ++test_extra_acquires_ % context_.options.test_timeout_every == 0;
  hz_wsi_phase("lsfg-extra-acquire");
  VkResult acquired =
      injected ? VK_TIMEOUT
               : vulkan_->df().AcquireNextImageKHR(context_.handles.device, connection_->swapchain(),
                                                   kRoutineWaitTimeoutNanoseconds, slot.acquire.handle(),
                                                   VK_NULL_HANDLE, &restored_image);
  if (acquired == VK_ERROR_OUT_OF_DATE_KHR && hz_wsi_session_closed())
    acquired = VK_ERROR_SURFACE_LOST_KHR;
  if (acquired != VK_SUCCESS && acquired != VK_SUBOPTIMAL_KHR) {
    // No acquire semaphore was signalled and no image is held. Capture/history
    // already advanced together; retaining the connection preserves their parity.
    const bool drop = context_.options.soft_timeout &&
                      (acquired == VK_TIMEOUT || acquired == VK_NOT_READY);
    hz_wsi_report("vkAcquireNextImageKHR(LSFG-extra)", int(acquired),
                  drop ? "drop-remaining-outputs" : "return-to-renderer");
    hz_wsi_phase("idle");
    return acquired;
  }
  if (restored_image >= connection_->images().size()) {
    FailFatally("acquiring a swapchain image index out of range", VK_ERROR_UNKNOWN);
  }

  const vk::Vulkan& vulkan_instance = *vulkan_;
  const VkImage restored = connection_->images()[restored_image];
  const VkExtent2D extent = connection_->extent();

  hz_wsi_phase("lsfg-extra-record");
  vk::CommandBuffer& commands = slot.copy.command_buffer();
  commands.begin(vulkan_instance);
  // Capture wrote the source and the generation passes can read or write it.
  commands.blitImage(
      vulkan_instance,
      barriers_.Before({
          ImageBarrier(source,
                       VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT |
                           VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT,
                       VK_ACCESS_TRANSFER_READ_BIT, VK_IMAGE_LAYOUT_GENERAL,
                       VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL),
          ImageBarrier(restored, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL),
      }),
      {source, restored}, extent,
      barriers_.After({ImageBarrier(source, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL),
       ImageBarrier(restored, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR)}));
  if (source != real_source) CopyHudCorner(commands, real_source, restored);
  commands.end(vulkan_instance);

  const VkSemaphore output = restore_output_[restored_image]->handle();
  hz_wsi_phase("lsfg-extra-submit");
  slot.copy.Submit(context_.with_queue, {slot.acquire.handle()}, {output});
  VkPresentInfoKHR present = original;
  present.pImageIndices = &restored_image;
  present.pWaitSemaphores = &output;
  present.waitSemaphoreCount = 1;
  const bool measure = source == real_source && pacing_.MeasureRestore();
  uint64_t restore_ns = 0;
  const VkResult presented = PresentToQueue(
      present, source == real_source ? "lsfg-real-present" : "lsfg-extra-generated-present",
      measure ? &restore_ns : nullptr);
  if (measure && presented == VK_SUCCESS && acquired == VK_SUCCESS)
    pacing_.Restored(restore_ns);
  return presented == VK_SUCCESS ? acquired : presented;
}

void LsfgProcessor::ResetInternal() {
  try {
    ResetResources();
  } catch (const std::exception& error) {
    FailFatally(error.what(), VK_ERROR_UNKNOWN);
  } catch (...) {
    FailFatally("an unknown exception while resetting", VK_ERROR_UNKNOWN);
  }
}

void LsfgProcessor::ResetResources() {
  history_.Reset();
  pause_direct_ = {};
  if (!backend_ && !connection_) {
    return;
  }

  // Queue-idle cleanup is specific to the pinned Switch WSI: it retires the presentation semaphores
  // before they are destroyed. The ordinary command fences prove GPU submission completion only, not
  // display consumption.
  if (!queue_wait_idle_ && context_.handles.get_device_proc_addr) {
    queue_wait_idle_ = reinterpret_cast<PFN_vkQueueWaitIdle>(
        context_.handles.get_device_proc_addr(context_.handles.device, "vkQueueWaitIdle"));
  }
  if (!queue_wait_idle_) {
    // Without a way to drain the queue, freeing the semaphores would race work still in flight.
    FailFatally("vkQueueWaitIdle is not available", VK_ERROR_INITIALIZATION_FAILED);
  }
  VkResult waited = VK_SUCCESS;
  const VkResult reached = context_.with_queue([&](VkQueue) {
    waited = queue_wait_idle_(context_.handles.queue);
    return waited;
  });
  if (reached != VK_SUCCESS || waited != VK_SUCCESS) {
    FailFatally("waiting for the graphics queue to go idle", waited);
  }

  // Only now, with the queue drained, are the slots' fences and the semaphores guaranteed settled.
  capture_output_.clear();
  restore_output_.clear();
  slots_.clear();
  if (connection_) {
    connection_->close_context();
    connection_.reset();
  }
  backend_.reset();
  vulkan_ = nullptr;
  counters_ = Counters{};
  submitted_dispatches_ = 0;
  has_last_real_frame_time_ = false;
  has_logged_generated_ = false;
}

void LsfgProcessor::LogSummaryIfDue() {
  if (counters_.accepted_in_window < kFramesPerSummary) {
    return;
  }
  std::string line = "[LSFG] " + std::to_string(counters_.accepted_in_window) +
                     " accepted real frames: " + std::to_string(counters_.real_frames) +
                     " real, " + std::to_string(counters_.generated_presents) +
                     " generated presents, " + std::to_string(counters_.capture_warmups) +
                     " warmup, " + std::to_string(counters_.bypasses) + " bypass";
  if (counters_.real_interval_count != 0) {
    line += ", CPU accepted-frame interval mean " + FormatDouble(counters_.MeanRealInterval()) +
            " ms min " + FormatDouble(counters_.real_interval_min_ms) + " ms max " +
            FormatDouble(counters_.real_interval_max_ms) + " ms";
  }
  line += ", CPU processing mean " + FormatDouble(counters_.MeanProcessing()) + " ms";
  Log(line);
  counters_.ClearWindow();
}

void LsfgProcessor::Log(const std::string& line) const {
  if (context_.log) {
    context_.log(line.c_str());
  }
}

void LsfgProcessor::FailFatally(const char* reason, VkResult result) const noexcept {
  // Nothing here may throw: this runs while GPU work may still be pending, so the process must reach
  // std::_Exit even if formatting or the injected logger fails.
  hz_wsi_report(reason ? reason : "LSFG-fatal", int(result), "fatal-exit");
  char line[320];
  std::snprintf(line, sizeof(line),
                "[LSFG] %s failed (%d); exiting without freeing resources that may still be in "
                "flight",
                reason ? reason : "the LSFG adapter", int(result));
  bool is_logged = false;
  try {
    if (context_.log) {
      context_.log(line);
      is_logged = true;
    }
  } catch (...) {
    is_logged = false;
  }
  if (!is_logged) {
    std::fputs(line, stderr);
    std::fputc('\n', stderr);
    std::fflush(stderr);
  }
  std::_Exit(EXIT_FAILURE);
}

}  // namespace

} // namespace rsx::lsfg

#include "rsx_present_processor.h"
#include <cstring>
#include <unistd.h>

#ifndef HZ_LSFG_ASSET_DIR
#define HZ_LSFG_ASSET_DIR "sdmc:/switch/infamous2-port/lsfg"
#endif

struct rsx_present_processor {
    std::unique_ptr<rsx::lsfg::LsfgProcessor> implementation;
};
extern "C" int rsx_present_processor_requested(void) {
    const char *value = std::getenv("PS3RECOMP_LSFG");
    return value && std::strcmp(value, "1") == 0;
}
extern "C" rsx_present_processor *rsx_present_processor_create(
    const rsx_present_device *device, const rsx_present_swapchain *swapchain) {
    if (!device || !swapchain || !rsx_present_processor_requested()) return nullptr;
    constexpr const char *dll = HZ_LSFG_ASSET_DIR "/Lossless.dll";
    if (access(dll, R_OK) != 0) {
        if (device->log) device->log("[LSFG] disabled: Lossless.dll is missing or unreadable");
        return nullptr;
    }
    if (!device->instance || !device->physical_device || !device->device || !device->queue ||
        !device->get_instance_proc_addr || !device->get_device_proc_addr ||
        !swapchain->images || !swapchain->image_count || swapchain->image_count > 8) return nullptr;
    try {
        rsx::lsfg::DeviceContext context;
        context.handles = {device->instance, device->physical_device, device->device,
            device->queue_family, device->queue, device->get_instance_proc_addr, device->get_device_proc_addr};
        context.options.output_multiplier = rsx::lsfg::OutputMultiplier(std::getenv("PS3RECOMP_LSFG_MULTIPLIER"));
        context.options.pacing = rsx::lsfg::ParseOutputPacing(
            std::getenv("PS3RECOMP_LSFG_PACING"), context.options.output_multiplier);
        const char *pause_direct = std::getenv("HZ_PAUSE_DIRECT");
        context.options.pause_direct = pause_direct && std::strcmp(pause_direct, "1") == 0;
        static const bool soft_timeout = [] {
            const char *value = std::getenv("PS3RECOMP_LSFG_SOFT_TIMEOUT");
            return value && std::strcmp(value, "1") == 0;
        }();
        context.options.soft_timeout = soft_timeout;
        {
            const char *every = std::getenv("PS3RECOMP_LSFG_TEST_TIMEOUT_EVERY");
            const long n = every ? std::atol(every) : 0;
            context.options.test_timeout_every = n > 0 && n < 1000000 ? unsigned(n) : 0u;
            if (context.options.test_timeout_every && device->log) {
                char line[160];
                std::snprintf(line, sizeof(line), "[LSFG] TEST HOOK: every %u-th extra acquire reports VK_TIMEOUT (PS3RECOMP_LSFG_TEST_TIMEOUT_EVERY)",
                              context.options.test_timeout_every);
                device->log(line);
            }
        }
        static bool announced = false;
        if (soft_timeout && !announced) {
            announced = true;
            if (device->log) device->log("[LSFG] soft acquire timeout on: drop remaining outputs, retain swapchain (PS3RECOMP_LSFG_SOFT_TIMEOUT=1)");
        }
        context.options.shader_dll_path = dll;
        context.options.pipeline_cache_path = HZ_LSFG_ASSET_DIR "/pipeline-cache.bin";
        const VkQueue queue = device->queue;
        // The renderer's present owner serializes this entire transaction with queue work.
        context.with_queue = [queue](const rsx::lsfg::QueueOperation &operation) { return operation(queue); };
        context.log = device->log;
        auto processor = std::make_unique<rsx_present_processor>();
        processor->implementation = std::make_unique<rsx::lsfg::LsfgProcessor>(std::move(context));
        const std::vector<VkImage> images(swapchain->images, swapchain->images + swapchain->image_count);
        rsx::lsfg::Description description{swapchain->swapchain, swapchain->extent, swapchain->format,
            swapchain->usage, device->queue_family,
            swapchain->mode == VK_PRESENT_MODE_FIFO_KHR || swapchain->mode == VK_PRESENT_MODE_FIFO_RELAXED_KHR, &images, swapchain->hud_corner};
        if (!processor->implementation->Configure(description)) return nullptr;
        return processor.release();
    } catch (const std::exception &) {
        if (device->log) device->log("[LSFG] disabled: presentation setup could not be allocated");
        return nullptr;
    }
}
extern "C" VkResult rsx_present_processor_present(rsx_present_processor *processor,
    const VkPresentInfoKHR *info, uint64_t serial, int allowed) {
    return processor->implementation->Present(*info, serial, allowed != 0);
}
extern "C" void rsx_present_processor_destroy(rsx_present_processor *processor) { delete processor; }
// (fp3) PS3RECOMP_PRESENT_STATS: out[0] = nanoseconds spent presenting generated frames (and the restore present),
// out[1] = generated presents made, both since the process started (vk_present_stats.h reads them, weakly).
extern "C" void rsx_present_processor_gen_stats(uint64_t out[2]) {
    out[0] = __atomic_load_n(&rsx::lsfg::g_gen_ns, __ATOMIC_RELAXED);
    out[1] = __atomic_load_n(&rsx::lsfg::g_gen_count, __ATOMIC_RELAXED);
}
