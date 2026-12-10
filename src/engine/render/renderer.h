#pragma once
#include <array>
#include <cstdint>
#include <vector>

#include "render/vk_context.h"
#include "sim/debris_types.h"

struct ImDrawData;

// Draws the voxel grid with a compute-shader ray marcher into an image, blits it to the
// swapchain and draws ImGui on top. Also renders offscreen for the scripted self-test.
class Renderer {
public:
    struct View {
        float camPos[3];        // voxel units
        float fwd[3], right[3], up[3];
        float tanHalfFov = 0.7f;
        float time = 0;
        float brushRadius = 0;  // voxels
        int mode = 0;           // 0 art, 1 lab
        int labView = 0;        // 0 load, 1 health, 2 material
        int hover[3] = {0, 0, 0};
        bool hoverValid = false;
        bool debrisLoop = false;  // test every debris piece on every ray (old path, for comparison)
        float sunDir[3] = {0.45f, 0.80f, 0.30f};
    };

    // Register the game's materials (set_materials) first: their looks are built into the shader here.
    void init(VkContext& ctx, int nx, int ny, int nz);
    void init_imgui();          // after ImGui::CreateContext and the SDL3 backend
    void shutdown();

    // Copies the voxel data (RGBA8 per voxel, see Simulation::Snapshot) for the next frame.
    void set_voxels(const std::vector<uint32_t>& voxels);
    // Rotating debris pieces drawn on top of the grid (STATUS #11); replaces the previous list.
    // Pieces beyond kMaxDebris, or past the cell budget, are not drawn.
    void set_debris(const std::vector<DebrisPose>& debris);
    // Rested pieces stay in the list too (STATUS #34), so a big collapse can hold several hundred.
    static constexpr int kMaxDebris = 1024;
    static constexpr uint32_t kDebrisHeaderWords = 4 + 24 * kMaxDebris;  // count + per-piece headers (24 words each)
    // Cells of all pieces together (bounding boxes, air included): 2M words = 8 MB per frame,
    // ~45x the intact room's solid voxels.
    static constexpr uint32_t kDebrisCellWords = 1u << 21;
    // Coarse grid of piece lists so a ray only tests pieces near it: cells of kDebrisCoarse voxels
    // (must match DEBRIS_COARSE in raymarch.comp); per-cell start table plus piece indices.
    static constexpr int kDebrisCoarse = 8;
    static constexpr uint32_t kDebrisListWords = 1u << 18;

    // Window path. Returns false when the swapchain must be recreated.
    bool draw_frame(const View& view, ImDrawData* ui);
    void on_swapchain_recreated();

    // Headless path: renders one frame at w x h and returns RGBA8 pixels.
    void render_offscreen(const View& view, uint32_t w, uint32_t h, std::vector<uint8_t>& rgba);

    float gpu_ms() const { return gpuMs_; }

private:
    struct Image {
        VkImage image = VK_NULL_HANDLE;
        VmaAllocation alloc = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkExtent3D extent{};
    };
    struct Buffer {
        VkBuffer buffer = VK_NULL_HANDLE;
        VmaAllocation alloc = VK_NULL_HANDLE;
        void* mapped = nullptr;
    };
    struct Frame {
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        VkSemaphore acquired = VK_NULL_HANDLE;
        Buffer staging;
        Buffer debris;                 // debris headers and cells, read by the shader
        VkDescriptorSet set = VK_NULL_HANDLE;
        bool queried = false;
    };

    void create_output(uint32_t w, uint32_t h);
    void destroy_image(Image& img);
    Buffer create_buffer(VkDeviceSize size, VkBufferUsageFlags usage, bool hostRead);
    void record_scene(VkCommandBuffer cmd, const View& view, Frame& frame, uint32_t queryBase);
    void write_debris(Frame& frame);
    void read_timestamps(uint32_t queryBase);

    VkContext* ctx_ = nullptr;
    int nx_ = 0, ny_ = 0, nz_ = 0;
    VkCommandPool pool_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout setLayout_ = VK_NULL_HANDLE;
    VkDescriptorPool descPool_ = VK_NULL_HANDLE;
    std::vector<DebrisPose> debris_;
    std::vector<std::array<int, 6>> boxes_;  // write_debris scratch: coarse-cell box per piece
    std::vector<uint32_t> fillPos_, list_;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkPipeline pipeline_ = VK_NULL_HANDLE;       // debris through the coarse grid
    VkPipeline pipelineLoop_ = VK_NULL_HANDLE;   // debris: every piece on every ray (old path)
    bool gridFits_ = true;
    VkQueryPool queries_ = VK_NULL_HANDLE;
    Image voxels_, output_;
    bool voxelsInitialized_ = false;
    std::vector<uint32_t> pending_;
    bool uploadPending_ = false;
    Frame frames_[2];
    uint32_t frameIndex_ = 0;
    std::vector<VkSemaphore> renderDone_;
    float gpuMs_ = 0;
    bool imgui_ = false;
};
