#pragma once
#include <vulkan/vulkan.h>

#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

#include "vk_mem_alloc.h"

struct SDL_Window;

#define VK_CHECK(x)                                                                         \
    do {                                                                                    \
        VkResult r_ = (x);                                                                  \
        if (r_ != VK_SUCCESS) throw std::runtime_error(std::string(#x) + " failed: " + std::to_string(int(r_))); \
    } while (0)

// Instance, device, queue, allocator and (when a window is given) the swapchain.
// One queue family that does graphics, compute and present, which every desktop GPU has.
class VkContext {
public:
    struct Options {
        bool validation = false;
        bool vsync = true;
    };

    // window may be null for headless use (self-test): no surface or swapchain.
    void init(SDL_Window* window, const Options& opt);
    void shutdown();

    // (Re)creates the swapchain at the window's current pixel size. Returns false if minimized.
    bool create_swapchain();
    void destroy_swapchain();

    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice gpu = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t queueFamily = 0;
    VmaAllocator allocator = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties props{};
    std::string gpuName;

    SDL_Window* window = nullptr;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkFormat swapFormat = VK_FORMAT_B8G8R8A8_UNORM;
    VkExtent2D swapExtent{};
    std::vector<VkImage> swapImages;
    std::vector<VkImageView> swapViews;
    uint32_t minImageCount = 2;

private:
    VkDebugUtilsMessengerEXT messenger_ = VK_NULL_HANDLE;
    Options opt_;
};

// Image layout transition with synchronization2.
void image_barrier(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to,
                   VkPipelineStageFlags2 srcStage, VkAccessFlags2 srcAccess,
                   VkPipelineStageFlags2 dstStage, VkAccessFlags2 dstAccess);
