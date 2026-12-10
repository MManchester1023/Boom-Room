#include "render/renderer.h"

#include "sim/material.h"

#include <imgui.h>
#include <imgui_impl_vulkan.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

namespace {
const uint32_t kRaymarchSpv[] =
#include "raymarch.comp.inc"
    ;

struct PushConstants {
    float camPos[4];
    float camFwd[4];
    float camRight[4];
    float camUp[4];
    int32_t grid[4];
    int32_t hover[4];
    int32_t view[4];
    float sunDir[4];
};
static_assert(sizeof(PushConstants) == 128, "push constants must fit the guaranteed 128 bytes");
}  // namespace

void Renderer::init(VkContext& ctx, int nx, int ny, int nz) {
    ctx_ = &ctx;
    nx_ = nx; ny_ = ny; nz_ = nz;
    VkDevice dev = ctx.device;

    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = ctx.queueFamily;
    VK_CHECK(vkCreateCommandPool(dev, &pci, nullptr, &pool_));

    VkDescriptorSetLayoutBinding binds[3]{};
    for (int i = 0; i < 3; ++i) {
        binds[i].binding = uint32_t(i);
        binds[i].descriptorType = i < 2 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        binds[i].descriptorCount = 1;
        binds[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo lci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    lci.bindingCount = 3;
    lci.pBindings = binds;
    VK_CHECK(vkCreateDescriptorSetLayout(dev, &lci, nullptr, &setLayout_));

    VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 4}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2}};
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpci.maxSets = 2;  // one per frame in flight: each has its own debris buffer
    dpci.poolSizeCount = 2;
    dpci.pPoolSizes = ps;
    VK_CHECK(vkCreateDescriptorPool(dev, &dpci, nullptr, &descPool_));

    VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(PushConstants)};
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &setLayout_;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &pcr;
    VK_CHECK(vkCreatePipelineLayout(dev, &plci, nullptr, &layout_));

    VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smci.codeSize = sizeof(kRaymarchSpv);
    smci.pCode = kRaymarchSpv;
    VkShaderModule mod;
    VK_CHECK(vkCreateShaderModule(dev, &smci, nullptr, &mod));
    VkComputePipelineCreateInfo cpci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cpci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpci.stage.module = mod;
    cpci.stage.pName = "main";
    cpci.layout = layout_;
    // Two variants of the shader (specialization constant 0, DEBRIS_LOOP): debris through the
    // coarse grid of piece lists, and the old every-piece loop. Separate pipelines because
    // keeping both paths in one shader costs ~0.25 ms a frame even with no debris.
    // The other constants carry the registered materials' looks (common.glsl): 1 and 2 bit masks
    // of the transparent and wood-grain materials, 3 the material count, then 7 floats for each
    // material i at ids 8 + 7i: art RGB, surface noise, lab RGB.
    std::vector<VkSpecializationMapEntry> sme;
    std::vector<uint32_t> spec;
    auto add = [&](uint32_t id, uint32_t value) {
        sme.push_back({id, uint32_t(spec.size() * 4), 4});
        spec.push_back(value);
    };
    auto addf = [&](uint32_t id, float value) {
        uint32_t bits;
        std::memcpy(&bits, &value, 4);
        add(id, bits);
    };
    add(0, VK_FALSE);
    uint32_t transparent = 0, grain = 0;
    for (int m = 0; m < material_count(); ++m) {
        if (material(uint8_t(m)).flags & kMatTransparent) transparent |= 1u << m;
        if (material(uint8_t(m)).flags & kMatWoodGrain) grain |= 1u << m;
    }
    add(1, transparent);
    add(2, grain);
    add(3, uint32_t(material_count()));
    for (int m = 1; m < material_count(); ++m) {
        const Material& mt = material(uint8_t(m));
        const float look[7] = {mt.baseColor[0], mt.baseColor[1], mt.baseColor[2], mt.noiseAmp,
                               mt.labColor[0], mt.labColor[1], mt.labColor[2]};
        for (int k = 0; k < 7; ++k) addf(uint32_t(8 + 7 * m + k), look[k]);
    }
    for (int loop = 0; loop < 2; ++loop) {
        spec[0] = loop ? VK_TRUE : VK_FALSE;
        const VkSpecializationInfo si{uint32_t(sme.size()), sme.data(), spec.size() * 4, spec.data()};
        cpci.stage.pSpecializationInfo = &si;
        VK_CHECK(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpci, nullptr, loop ? &pipelineLoop_ : &pipeline_));
    }
    vkDestroyShaderModule(dev, mod, nullptr);
    // The grid's cell table must fit the list budget; otherwise always use the loop.
    const uint32_t nCells = uint32_t((nx + kDebrisCoarse - 1) / kDebrisCoarse) * uint32_t((ny + kDebrisCoarse - 1) / kDebrisCoarse) *
                            uint32_t((nz + kDebrisCoarse - 1) / kDebrisCoarse);
    gridFits_ = nCells + 1 + uint32_t(kMaxDebris) <= kDebrisListWords;

    VkQueryPoolCreateInfo qpci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qpci.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qpci.queryCount = 6;
    VK_CHECK(vkCreateQueryPool(dev, &qpci, nullptr, &queries_));

    // Voxel grid as a 3D image, read with imageLoad.
    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.imageType = VK_IMAGE_TYPE_3D;
    ici.format = VK_FORMAT_R8G8B8A8_UINT;
    ici.extent = {uint32_t(nx), uint32_t(ny), uint32_t(nz)};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VmaAllocationCreateInfo aci{};
    aci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    VK_CHECK(vmaCreateImage(ctx.allocator, &ici, &aci, &voxels_.image, &voxels_.alloc, nullptr));
    voxels_.extent = ici.extent;
    VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vci.image = voxels_.image;
    vci.viewType = VK_IMAGE_VIEW_TYPE_3D;
    vci.format = ici.format;
    vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VK_CHECK(vkCreateImageView(dev, &vci, nullptr, &voxels_.view));

    const VkDeviceSize voxelBytes = VkDeviceSize(nx) * ny * nz * 4;
    for (Frame& f : frames_) {
        VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cai.commandPool = pool_;
        cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cai.commandBufferCount = 1;
        VK_CHECK(vkAllocateCommandBuffers(dev, &cai, &f.cmd));
        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        VK_CHECK(vkCreateFence(dev, &fci, nullptr, &f.fence));
        VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        VK_CHECK(vkCreateSemaphore(dev, &sci, nullptr, &f.acquired));
        f.staging = create_buffer(voxelBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, false);
        f.debris = create_buffer(VkDeviceSize(kDebrisHeaderWords + kDebrisListWords + kDebrisCellWords) * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false);
        std::memset(f.debris.mapped, 0, kDebrisHeaderWords * 4);
        VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        dai.descriptorPool = descPool_;
        dai.descriptorSetCount = 1;
        dai.pSetLayouts = &setLayout_;
        VK_CHECK(vkAllocateDescriptorSets(dev, &dai, &f.set));
        VkDescriptorBufferInfo bi{f.debris.buffer, 0, VK_WHOLE_SIZE};
        VkWriteDescriptorSet wr{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        wr.dstSet = f.set;
        wr.dstBinding = 2;
        wr.descriptorCount = 1;
        wr.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        wr.pBufferInfo = &bi;
        vkUpdateDescriptorSets(dev, 1, &wr, 0, nullptr);
    }
    if (ctx.swapchain) on_swapchain_recreated();
}

Renderer::Buffer Renderer::create_buffer(VkDeviceSize size, VkBufferUsageFlags usage, bool hostRead) {
    Buffer b;
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = size;
    bci.usage = usage;
    VmaAllocationCreateInfo aci{};
    aci.usage = VMA_MEMORY_USAGE_AUTO;
    aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT |
                (hostRead ? VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT : VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT);
    VmaAllocationInfo info;
    VK_CHECK(vmaCreateBuffer(ctx_->allocator, &bci, &aci, &b.buffer, &b.alloc, &info));
    b.mapped = info.pMappedData;
    return b;
}

void Renderer::create_output(uint32_t w, uint32_t h) {
    if (output_.image && output_.extent.width == w && output_.extent.height == h) return;
    vkDeviceWaitIdle(ctx_->device);
    destroy_image(output_);
    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = VK_FORMAT_R8G8B8A8_UNORM;
    ici.extent = {w, h, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    VmaAllocationCreateInfo aci{};
    aci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    VK_CHECK(vmaCreateImage(ctx_->allocator, &ici, &aci, &output_.image, &output_.alloc, nullptr));
    output_.extent = ici.extent;
    VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vci.image = output_.image;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = ici.format;
    vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VK_CHECK(vkCreateImageView(ctx_->device, &vci, nullptr, &output_.view));

    VkDescriptorImageInfo ii[2] = {{VK_NULL_HANDLE, output_.view, VK_IMAGE_LAYOUT_GENERAL},
                                   {VK_NULL_HANDLE, voxels_.view, VK_IMAGE_LAYOUT_GENERAL}};
    VkWriteDescriptorSet wr[4]{};
    for (int f = 0; f < 2; ++f)
        for (int i = 0; i < 2; ++i) {
            VkWriteDescriptorSet& w = wr[f * 2 + i];
            w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w.dstSet = frames_[f].set;
            w.dstBinding = uint32_t(i);
            w.descriptorCount = 1;
            w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            w.pImageInfo = &ii[i];
        }
    vkUpdateDescriptorSets(ctx_->device, 4, wr, 0, nullptr);
}

void Renderer::destroy_image(Image& img) {
    if (img.view) vkDestroyImageView(ctx_->device, img.view, nullptr);
    if (img.image) vmaDestroyImage(ctx_->allocator, img.image, img.alloc);
    img = Image{};
}

void Renderer::on_swapchain_recreated() {
    create_output(ctx_->swapExtent.width, ctx_->swapExtent.height);
    for (VkSemaphore s : renderDone_) vkDestroySemaphore(ctx_->device, s, nullptr);
    renderDone_.resize(ctx_->swapImages.size());
    for (VkSemaphore& s : renderDone_) {
        VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        VK_CHECK(vkCreateSemaphore(ctx_->device, &sci, nullptr, &s));
    }
    if (imgui_) ImGui_ImplVulkan_SetMinImageCount(ctx_->minImageCount);
}

void Renderer::init_imgui() {
    ImGui_ImplVulkan_InitInfo ii{};
    ii.ApiVersion = VK_API_VERSION_1_3;
    ii.Instance = ctx_->instance;
    ii.PhysicalDevice = ctx_->gpu;
    ii.Device = ctx_->device;
    ii.QueueFamily = ctx_->queueFamily;
    ii.Queue = ctx_->queue;
    ii.DescriptorPoolSize = 16;
    ii.MinImageCount = ctx_->minImageCount;
    ii.ImageCount = uint32_t(ctx_->swapImages.size());
    ii.UseDynamicRendering = true;
    ii.PipelineInfoMain.PipelineRenderingCreateInfo = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    ii.PipelineInfoMain.PipelineRenderingCreateInfo.colorAttachmentCount = 1;
    ii.PipelineInfoMain.PipelineRenderingCreateInfo.pColorAttachmentFormats = &ctx_->swapFormat;
    ImGui_ImplVulkan_Init(&ii);
    imgui_ = true;
}

void Renderer::set_voxels(const std::vector<uint32_t>& voxels) {
    if (voxels.size() != size_t(nx_) * ny_ * nz_) return;
    pending_ = voxels;
    uploadPending_ = true;
}

void Renderer::set_debris(const std::vector<DebrisPose>& debris) { debris_ = debris; }

// Writes the debris pieces into this frame's buffer: word 0 = count; from word 4, 24 words per
// piece (position, cell offset, three rows of the world -> local rotation with the grid size
// beside them, centre of mass, bounding radius). After the headers, the coarse grid of piece
// lists: word 1 = its start (0 = none), word 2 = number of "loose" pieces, tested by every ray
// (not wholly inside the grid, or past the list budget). The pieces' cells follow at
// kDebrisHeaderWords + kDebrisListWords.
void Renderer::write_debris(Frame& f) {
    uint32_t* w = static_cast<uint32_t*>(f.debris.mapped);
    auto fl = [](float x) { uint32_t u; std::memcpy(&u, &x, 4); return u; };
    const int cx = (nx_ + kDebrisCoarse - 1) / kDebrisCoarse, cy = (ny_ + kDebrisCoarse - 1) / kDebrisCoarse,
              cz = (nz_ + kDebrisCoarse - 1) / kDebrisCoarse;
    const uint32_t nCells = uint32_t(cx) * cy * cz;
    boxes_.clear();
    uint32_t count = 0, cellWord = kDebrisHeaderWords + kDebrisListWords;
    for (const DebrisPose& d : debris_) {
        if (count >= uint32_t(kMaxDebris) || !d.cells) break;
        const uint32_t n = uint32_t(d.cells->size());
        if (n != uint32_t(d.dim[0]) * uint32_t(d.dim[1]) * uint32_t(d.dim[2])) continue;
        if (cellWord + n > kDebrisHeaderWords + kDebrisListWords + kDebrisCellWords) break;
        std::memcpy(w + cellWord, d.cells->data(), size_t(n) * 4);
        // Rotation local -> world from the quaternion; the shader needs its transpose (world -> local).
        const float qw = d.quat[0], qx = d.quat[1], qy = d.quat[2], qz = d.quat[3];
        const float R[9] = {1 - 2 * (qy * qy + qz * qz), 2 * (qx * qy - qw * qz), 2 * (qx * qz + qw * qy),
                            2 * (qx * qy + qw * qz), 1 - 2 * (qx * qx + qz * qz), 2 * (qy * qz - qw * qx),
                            2 * (qx * qz - qw * qy), 2 * (qy * qz + qw * qx), 1 - 2 * (qx * qx + qy * qy)};
        float radius = 0;
        for (int a = 0; a < 3; ++a) radius += (float(d.dim[a]) * 0.5f) * (float(d.dim[a]) * 0.5f);
        radius = std::sqrt(radius) + 1.0f;
        uint32_t* h = w + 4 + count * 24;
        h[0] = fl(d.pos[0]); h[1] = fl(d.pos[1]); h[2] = fl(d.pos[2]); h[3] = cellWord;
        for (int row = 0; row < 3; ++row) {
            h[4 + row * 4 + 0] = fl(R[0 * 3 + row]);  // row `row` of R^T is column `row` of R
            h[4 + row * 4 + 1] = fl(R[1 * 3 + row]);
            h[4 + row * 4 + 2] = fl(R[2 * 3 + row]);
            h[4 + row * 4 + 3] = uint32_t(d.dim[row]);
        }
        h[16] = fl(d.com[0]); h[17] = fl(d.com[1]); h[18] = fl(d.com[2]); h[19] = fl(radius);
        // World box of the piece's local grid, in coarse cells: lo xyz, hi xyz; lo x = -1 = loose.
        std::array<int, 6> b{};
        bool inside = true;
        for (int i = 0; i < 3; ++i) {
            float c = d.pos[i], e = 0.02f;
            for (int j = 0; j < 3; ++j) {
                c += R[i * 3 + j] * (float(d.dim[j]) * 0.5f - d.com[j]);
                e += std::fabs(R[i * 3 + j]) * float(d.dim[j]) * 0.5f;
            }
            const int lim = i == 0 ? cx : (i == 1 ? cy : cz);
            const float lo = std::floor((c - e) / float(kDebrisCoarse)), hi = std::floor((c + e) / float(kDebrisCoarse));
            if (!(lo >= 0.f) || !(hi < float(lim))) { inside = false; continue; }  // also catches NaN
            b[i] = int(lo);
            b[3 + i] = int(hi);
        }
        if (!inside) b[0] = -1;
        boxes_.push_back(b);
        cellWord += n;
        ++count;
    }
    w[0] = count;

    // Coarse grid: counting sort of (cell, piece) pairs, built in list_ and then copied (the
    // mapped buffer is write-combined: reading it back is slow). Layout from listBase: nCells + 1
    // start offsets into the index list, then the index list: the loose pieces first, then each
    // cell's pieces.
    const uint32_t listBase = kDebrisHeaderWords;
    w[3] = 0;
    if (!gridFits_) {
        w[1] = 0;  // grid too large for the list budget: record_scene uses the loop pipeline
        w[2] = 0;
    } else {
        list_.assign(nCells + 1, 0u);
        uint32_t* start = list_.data();
        const uint32_t budget = kDebrisListWords - (nCells + 1) - uint32_t(kMaxDebris);
        uint32_t total = 0, loose = 0;
        auto cell = [&](int x, int y, int z) { return uint32_t(x) + uint32_t(cx) * (uint32_t(y) + uint32_t(cy) * uint32_t(z)); };
        for (auto& b : boxes_) {
            if (b[0] >= 0) {
                const uint32_t k = uint32_t(b[3] - b[0] + 1) * uint32_t(b[4] - b[1] + 1) * uint32_t(b[5] - b[2] + 1);
                if (total + k > budget) b[0] = -1;
                else total += k;
            }
            if (b[0] < 0) { ++loose; continue; }
            for (int z = b[2]; z <= b[5]; ++z)
                for (int y = b[1]; y <= b[4]; ++y)
                    for (int x = b[0]; x <= b[3]; ++x) ++start[cell(x, y, z) + 1];
        }
        start[0] = loose;
        for (uint32_t c = 0; c < nCells; ++c) start[c + 1] += start[c];
        fillPos_.assign(start, start + nCells);
        list_.resize(nCells + 1 + loose + total);
        uint32_t* idx = list_.data() + nCells + 1;
        uint32_t nl = 0;
        for (uint32_t i = 0; i < count; ++i) {
            const auto& b = boxes_[i];
            if (b[0] < 0) { idx[nl++] = i; continue; }
            for (int z = b[2]; z <= b[5]; ++z)
                for (int y = b[1]; y <= b[4]; ++y)
                    for (int x = b[0]; x <= b[3]; ++x) idx[fillPos_[cell(x, y, z)]++] = i;
        }
        w[1] = listBase;
        w[2] = loose;
        std::memcpy(w + listBase, list_.data(), list_.size() * 4);
    }
    vmaFlushAllocation(ctx_->allocator, f.debris.alloc, 0, VK_WHOLE_SIZE);
}

void Renderer::record_scene(VkCommandBuffer cmd, const View& v, Frame& frame, uint32_t queryBase) {
    Buffer& staging = frame.staging;
    write_debris(frame);
    vkCmdResetQueryPool(cmd, queries_, queryBase, 2);
    if (uploadPending_) {
        std::memcpy(staging.mapped, pending_.data(), pending_.size() * 4);
        vmaFlushAllocation(ctx_->allocator, staging.alloc, 0, VK_WHOLE_SIZE);
        image_barrier(cmd, voxels_.image, voxelsInitialized_ ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED,
                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, 0,
                      VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = voxels_.extent;
        vkCmdCopyBufferToImage(cmd, staging.buffer, voxels_.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        image_barrier(cmd, voxels_.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                      VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                      VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
        voxelsInitialized_ = true;
        uploadPending_ = false;
    }
    if (!voxelsInitialized_) {
        // Nothing uploaded yet: clear to air so the shader reads defined data.
        image_barrier(cmd, voxels_.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_NONE, 0,
                      VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        VkClearColorValue zero{};
        VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(cmd, voxels_.image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &range);
        image_barrier(cmd, voxels_.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_CLEAR_BIT,
                      VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
        voxelsInitialized_ = true;
    }
    image_barrier(cmd, output_.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                  VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, 0, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                  VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);

    PushConstants pc{};
    const float aspect = float(output_.extent.width) / float(output_.extent.height);
    for (int i = 0; i < 3; ++i) {
        pc.camPos[i] = v.camPos[i];
        pc.camFwd[i] = v.fwd[i];
        pc.camRight[i] = v.right[i];
        pc.camUp[i] = v.up[i];
        pc.hover[i] = v.hover[i];
        pc.sunDir[i] = v.sunDir[i];
    }
    pc.camPos[3] = v.tanHalfFov;
    pc.camFwd[3] = aspect;
    pc.camRight[3] = v.time;
    pc.camUp[3] = v.brushRadius;
    pc.grid[0] = nx_; pc.grid[1] = ny_; pc.grid[2] = nz_; pc.grid[3] = v.mode;
    pc.hover[3] = v.hoverValid ? 1 : 0;
    pc.view[0] = v.labView;

    vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, queries_, queryBase);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, v.debrisLoop || !gridFits_ ? pipelineLoop_ : pipeline_);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout_, 0, 1, &frame.set, 0, nullptr);
    vkCmdPushConstants(cmd, layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
    vkCmdDispatch(cmd, (output_.extent.width + 7) / 8, (output_.extent.height + 7) / 8, 1);
    vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, queries_, queryBase + 1);

    image_barrier(cmd, output_.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                  VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                  VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
}

void Renderer::read_timestamps(uint32_t queryBase) {
    uint64_t ts[2];
    if (vkGetQueryPoolResults(ctx_->device, queries_, queryBase, 2, sizeof(ts), ts, sizeof(uint64_t),
                              VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
        gpuMs_ = float(double(ts[1] - ts[0]) * ctx_->props.limits.timestampPeriod * 1e-6);
}

bool Renderer::draw_frame(const View& view, ImDrawData* ui) {
    Frame& f = frames_[frameIndex_];
    VkDevice dev = ctx_->device;
    VK_CHECK(vkWaitForFences(dev, 1, &f.fence, VK_TRUE, UINT64_MAX));
    if (f.queried) read_timestamps(2 * frameIndex_);

    uint32_t imageIndex = 0;
    VkResult acq = vkAcquireNextImageKHR(dev, ctx_->swapchain, UINT64_MAX, f.acquired, VK_NULL_HANDLE, &imageIndex);
    if (acq == VK_ERROR_OUT_OF_DATE_KHR) return false;
    if (acq != VK_SUCCESS && acq != VK_SUBOPTIMAL_KHR) VK_CHECK(acq);
    VK_CHECK(vkResetFences(dev, 1, &f.fence));

    VkCommandBuffer cmd = f.cmd;
    VK_CHECK(vkResetCommandBuffer(cmd, 0));
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VK_CHECK(vkBeginCommandBuffer(cmd, &bi));
    record_scene(cmd, view, f, 2 * frameIndex_);

    VkImage swapImg = ctx_->swapImages[imageIndex];
    image_barrier(cmd, swapImg, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                  VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, 0, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                  VK_ACCESS_2_TRANSFER_WRITE_BIT);
    VkImageBlit blit{};
    blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.dstSubresource = blit.srcSubresource;
    blit.srcOffsets[1] = {int32_t(output_.extent.width), int32_t(output_.extent.height), 1};
    blit.dstOffsets[1] = {int32_t(ctx_->swapExtent.width), int32_t(ctx_->swapExtent.height), 1};
    vkCmdBlitImage(cmd, output_.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, swapImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   1, &blit, VK_FILTER_NEAREST);
    image_barrier(cmd, swapImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                  VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                  VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                  VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    if (ui) {
        VkRenderingAttachmentInfo att{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        att.imageView = ctx_->swapViews[imageIndex];
        att.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, ctx_->swapExtent};
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &att;
        vkCmdBeginRendering(cmd, &ri);
        ImGui_ImplVulkan_RenderDrawData(ui, cmd);
        vkCmdEndRendering(cmd);
    }
    image_barrier(cmd, swapImg, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                  VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                  VK_PIPELINE_STAGE_2_NONE, 0);
    VK_CHECK(vkEndCommandBuffer(cmd));

    VkSemaphoreSubmitInfo wait{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    wait.semaphore = f.acquired;
    wait.stageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
    VkSemaphoreSubmitInfo signal{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    signal.semaphore = renderDone_[imageIndex];
    signal.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    VkCommandBufferSubmitInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cbi.commandBuffer = cmd;
    VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.waitSemaphoreInfoCount = 1;
    si.pWaitSemaphoreInfos = &wait;
    si.commandBufferInfoCount = 1;
    si.pCommandBufferInfos = &cbi;
    si.signalSemaphoreInfoCount = 1;
    si.pSignalSemaphoreInfos = &signal;
    VK_CHECK(vkQueueSubmit2(ctx_->queue, 1, &si, f.fence));
    f.queried = true;

    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &renderDone_[imageIndex];
    pi.swapchainCount = 1;
    pi.pSwapchains = &ctx_->swapchain;
    pi.pImageIndices = &imageIndex;
    VkResult pr = vkQueuePresentKHR(ctx_->queue, &pi);
    frameIndex_ = (frameIndex_ + 1) % 2;
    if (pr == VK_ERROR_OUT_OF_DATE_KHR || pr == VK_SUBOPTIMAL_KHR) return false;
    if (pr != VK_SUCCESS) VK_CHECK(pr);
    return true;
}

void Renderer::render_offscreen(const View& view, uint32_t w, uint32_t h, std::vector<uint8_t>& rgba) {
    create_output(w, h);
    Buffer readback = create_buffer(VkDeviceSize(w) * h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true);
    Frame& f = frames_[0];
    VK_CHECK(vkWaitForFences(ctx_->device, 1, &f.fence, VK_TRUE, UINT64_MAX));
    VK_CHECK(vkResetFences(ctx_->device, 1, &f.fence));
    VK_CHECK(vkResetCommandBuffer(f.cmd, 0));
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VK_CHECK(vkBeginCommandBuffer(f.cmd, &bi));
    record_scene(f.cmd, view, f, 4);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {w, h, 1};
    vkCmdCopyImageToBuffer(f.cmd, output_.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback.buffer, 1, &region);
    VK_CHECK(vkEndCommandBuffer(f.cmd));
    VkCommandBufferSubmitInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cbi.commandBuffer = f.cmd;
    VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.commandBufferInfoCount = 1;
    si.pCommandBufferInfos = &cbi;
    VK_CHECK(vkQueueSubmit2(ctx_->queue, 1, &si, f.fence));
    VK_CHECK(vkWaitForFences(ctx_->device, 1, &f.fence, VK_TRUE, UINT64_MAX));
    read_timestamps(4);
    vmaInvalidateAllocation(ctx_->allocator, readback.alloc, 0, VK_WHOLE_SIZE);
    rgba.resize(size_t(w) * h * 4);
    std::memcpy(rgba.data(), readback.mapped, rgba.size());
    vmaDestroyBuffer(ctx_->allocator, readback.buffer, readback.alloc);
}

void Renderer::shutdown() {
    if (!ctx_) return;
    VkDevice dev = ctx_->device;
    vkDeviceWaitIdle(dev);
    if (imgui_) ImGui_ImplVulkan_Shutdown();
    for (Frame& f : frames_) {
        vkDestroyFence(dev, f.fence, nullptr);
        vkDestroySemaphore(dev, f.acquired, nullptr);
        vmaDestroyBuffer(ctx_->allocator, f.staging.buffer, f.staging.alloc);
        vmaDestroyBuffer(ctx_->allocator, f.debris.buffer, f.debris.alloc);
    }
    for (VkSemaphore s : renderDone_) vkDestroySemaphore(dev, s, nullptr);
    destroy_image(output_);
    destroy_image(voxels_);
    vkDestroyQueryPool(dev, queries_, nullptr);
    vkDestroyPipeline(dev, pipeline_, nullptr);
    vkDestroyPipeline(dev, pipelineLoop_, nullptr);
    vkDestroyPipelineLayout(dev, layout_, nullptr);
    vkDestroyDescriptorPool(dev, descPool_, nullptr);
    vkDestroyDescriptorSetLayout(dev, setLayout_, nullptr);
    vkDestroyCommandPool(dev, pool_, nullptr);
    ctx_ = nullptr;
}
