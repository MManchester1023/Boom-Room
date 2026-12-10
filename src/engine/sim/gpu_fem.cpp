#include "sim/gpu_fem.h"

#include <vulkan/vulkan.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <stdexcept>

#include "sim/fem.h"
#include "sim/material.h"

namespace {

// One SPIR-V build of shaders/fem.comp per kernel (KERNEL = 1..10).
const uint32_t kSpv1[] =
#include "fem1.comp.inc"
    ;
const uint32_t kSpv2[] =
#include "fem2.comp.inc"
    ;
const uint32_t kSpv3[] =
#include "fem3.comp.inc"
    ;
const uint32_t kSpv4[] =
#include "fem4.comp.inc"
    ;
const uint32_t kSpv5[] =
#include "fem5.comp.inc"
    ;
const uint32_t kSpv6[] =
#include "fem6.comp.inc"
    ;
const uint32_t kSpv7[] =
#include "fem7.comp.inc"
    ;
const uint32_t kSpv8[] =
#include "fem8.comp.inc"
    ;
const uint32_t kSpv9[] =
#include "fem9.comp.inc"
    ;
const uint32_t kSpv10[] =
#include "fem10.comp.inc"
    ;

enum Kernel { K_ELEM = 1, K_GATHER, K_INIT, K_RESTRICT, K_PROLONG, K_COARSE, K_CGUPDATE, K_REDUCE, K_DOT, K_PUPDATE, K_COUNT };

// Must match fem.comp.
// Scalars: doubles (index in doubles), then two ints (index in words); partial sums are
// doubles from word 64, two rows of kPMax.
constexpr int S_RR = 2, S_TOL2F2 = 5, S_DONE = 12, S_ITS = 13;
constexpr int kScalarWords = 16;
constexpr size_t kPartialBase = 64, kPMax = 4096;
constexpr int kCoarseIters = 60;       // as FemSolver::coarse_solve
constexpr float kCoarseRel2 = 1e-4f;
 constexpr int kEllSlots = 27;           // a hex-grid node touches at most 27 nodes; must match fem.comp
constexpr int kBatch = 8;                 // CG iterations per submit when there is room

struct Push {
    uint32_t n = 0, mode = 0, np = 0, flags = 0;
    int32_t o[16] = {};
    float c[8] = {};
};

void check(VkResult r, const char* what) {
    if (r != VK_SUCCESS) throw std::runtime_error(std::string("Vulkan: ") + what + " failed (" + std::to_string(int(r)) + ")");
}

uint32_t groups(size_t n, size_t per = 256) { return uint32_t((n + per - 1) / per); }

}  // namespace

struct GpuFem::Impl {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice gpu = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t family = 0;
    VkPhysicalDeviceMemoryProperties memProps{};
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmdUpload = VK_NULL_HANDLE, cmdRestart = VK_NULL_HANDLE, cmdIter1 = VK_NULL_HANDLE,
                    cmdIterK = VK_NULL_HANDLE, cmdRead = VK_NULL_HANDLE, cmdTol = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipes[K_COUNT] = {};
    VkDescriptorPool dpool = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
    // BOOM_GPU_PROFILE: timestamps around every dispatch of one iteration (cmdIter1).
    VkQueryPool queries = VK_NULL_HANDLE;
    bool profile = false, profiling = false;
    float tsPeriod = 1;
    std::vector<std::string> tags;
    std::string tag;

    struct Buf {
        VkBuffer buf = VK_NULL_HANDLE;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        size_t bytes = 0;
        void* map = nullptr;
    };
    Buf arena, staging, readback;

    // Arena layout of the current upload (word offsets).
    struct Lv {
        size_t ne = 0, nn = 0;
        int32_t nodes = 0, info = 0, scale = 0, slots = 0, fixed = 0, diag = 0;
        int32_t x = 0, b = 0, r = 0, d = 0;
        int32_t pNode = 0, pW = 0, rStart = 0, rFine = 0, rW = 0;
        int32_t ellCol = 0, ellVal = 0;  // coarsest level matrix, 27 slots per node
        float invTheta = 1, c1 = 0, c2 = 0;
    };
    std::vector<Lv> lv;
    // ke, scratch: floats for the V-cycle; keD, scaleD, scratchD, u, f, r, p, ap: doubles.
    int32_t ke = 0, scratch = 0, keD = 0, scaleD = 0, scratchD = 0, u = 0, f = 0, r = 0, p = 0, ap = 0;
    size_t ndof = 0, words = 0;
    double fNorm = 0;
    double tol2f2 = -1;
    int itsRead = 0;
    bool uploaded = false;

    uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want) const {
        for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i)
            if ((bits & (1u << i)) && (memProps.memoryTypes[i].propertyFlags & want) == want) return i;
        return UINT32_MAX;
    }
    void make_buffer(Buf& b, size_t bytes, VkBufferUsageFlags usage, VkMemoryPropertyFlags want, VkMemoryPropertyFlags nice) {
        destroy(b);
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = bytes;
        bci.usage = usage;
        check(vkCreateBuffer(dev, &bci, nullptr, &b.buf), "vkCreateBuffer");
        VkMemoryRequirements req;
        vkGetBufferMemoryRequirements(dev, b.buf, &req);
        uint32_t t = mem_type(req.memoryTypeBits, want | nice);
        if (t == UINT32_MAX) t = mem_type(req.memoryTypeBits, want);
        if (t == UINT32_MAX) throw std::runtime_error("no suitable GPU memory type");
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = t;
        check(vkAllocateMemory(dev, &mai, nullptr, &b.mem), "vkAllocateMemory");
        check(vkBindBufferMemory(dev, b.buf, b.mem, 0), "vkBindBufferMemory");
        if (want & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) check(vkMapMemory(dev, b.mem, 0, VK_WHOLE_SIZE, 0, &b.map), "vkMapMemory");
        b.bytes = bytes;
    }
    void destroy(Buf& b) {
        if (b.map) vkUnmapMemory(dev, b.mem);
        if (b.buf) vkDestroyBuffer(dev, b.buf, nullptr);
        if (b.mem) vkFreeMemory(dev, b.mem, nullptr);
        b = Buf{};
    }

    void submit(VkCommandBuffer cb) {
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cb;
        check(vkQueueSubmit(queue, 1, &si, fence), "vkQueueSubmit");
        check(vkWaitForFences(dev, 1, &fence, VK_TRUE, UINT64_MAX), "vkWaitForFences");
        vkResetFences(dev, 1, &fence);
    }
    void begin(VkCommandBuffer cb) {
        vkResetCommandBuffer(cb, 0);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        check(vkBeginCommandBuffer(cb, &bi), "vkBeginCommandBuffer");
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, nullptr);
    }
    static void barrier(VkCommandBuffer cb, VkPipelineStageFlags src, VkAccessFlags srcA, VkPipelineStageFlags dst,
                        VkAccessFlags dstA) {
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = srcA;
        mb.dstAccessMask = dstA;
        vkCmdPipelineBarrier(cb, src, dst, 0, 1, &mb, 0, nullptr, 0, nullptr);
    }
    void run(VkCommandBuffer cb, Kernel k, const Push& pc, uint32_t g) {
        if (profiling && tags.empty()) vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, queries, 0);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipes[k]);
        vkCmdPushConstants(cb, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push), &pc);
        vkCmdDispatch(cb, std::max(g, 1u), 1, 1);
        barrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        if (profiling && tags.size() < 255) {
            tags.push_back(tag + " k" + std::to_string(int(k)));
            // Note: on the RX 6650 XT the coarsest-level solve (K_COARSE) shows up under the
            // preceding restrict ("L<n> k4"); its own "k6" entry reads ~10 us.
            vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, queries, uint32_t(tags.size()));
        }
    }
    void read_scalars(VkCommandBuffer cb) {
        barrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_ACCESS_TRANSFER_READ_BIT);
        VkBufferCopy c{0, 0, kScalarWords * 4};
        vkCmdCopyBuffer(cb, arena.buf, readback.buf, 1, &c);
        barrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                VK_ACCESS_HOST_READ_BIT);
    }

    // y = A x on level l into the element scratch, then the gather in `mode`. Gather modes 0
    // and 4 are the level-0 CG products and run in doubles.
    void matvec(VkCommandBuffer cb, size_t l, int32_t in, uint32_t mode, Push g) {
        const Lv& L = lv[l];
        const bool dbl = mode == 0 || mode == 4;
        Push e;
        e.n = uint32_t(L.ne);
        e.mode = dbl ? 1 : 0;
        e.o[0] = L.nodes; e.o[1] = L.info; e.o[2] = dbl ? scaleD : L.scale; e.o[3] = dbl ? keD : ke; e.o[4] = in;
        e.o[5] = dbl ? scratchD : scratch;
        run(cb, K_ELEM, e, groups(L.ne));
        g.n = uint32_t(L.nn);
        g.mode = mode;
        g.flags = l == 0 ? 1 : 0;
        g.o[0] = L.slots; g.o[1] = dbl ? scratchD : scratch; g.o[2] = L.fixed; g.o[9] = L.diag;
        run(cb, K_GATHER, g, groups(L.nn));
    }
    Push smooth_push(const Lv& L) {
        Push g;
        g.o[5] = L.b; g.o[6] = L.r; g.o[7] = L.d; g.o[8] = L.x;
        g.c[0] = L.c1; g.c[1] = L.c2; g.c[2] = L.invTheta;
        return g;
    }
    void vcycle(VkCommandBuffer cb, size_t l) {
        const Lv& L = lv[l];
        tag = "L" + std::to_string(l);
        if (l + 1 == lv.size()) {
            Push c;
            c.n = uint32_t(L.nn);
            c.mode = kCoarseIters;
            c.o[1] = L.ellCol; c.o[2] = L.ellVal; c.o[3] = L.b; c.o[4] = L.x; c.o[5] = L.diag; c.o[6] = L.fixed;
            c.c[0] = kCoarseRel2;
            run(cb, K_COARSE, c, 1);
            return;
        }
        const Push sp = smooth_push(L);
        if (l == 0) {
            Push i = sp;
            i.n = uint32_t(L.nn);
            i.o[2] = L.fixed; i.o[9] = L.diag;
            run(cb, K_INIT, i, groups(L.nn));
        }
        matvec(cb, l, L.d, 1, sp);   // Chebyshev step
        matvec(cb, l, L.d, 2, sp);   // last step: residual only
        const Lv& C = lv[l + 1];
        Push rs;
        rs.n = uint32_t(C.nn);
        rs.mode = l + 2 == lv.size() ? 0 : 1;
        rs.o[0] = C.rStart; rs.o[1] = C.rFine; rs.o[2] = C.rW; rs.o[3] = L.r; rs.o[4] = C.fixed; rs.o[5] = C.b;
        rs.o[6] = C.r; rs.o[7] = C.d; rs.o[8] = C.x; rs.o[9] = C.diag;
        rs.c[2] = C.invTheta;
        run(cb, K_RESTRICT, rs, groups(C.nn));
        vcycle(cb, l + 1);
        tag = "L" + std::to_string(l);
        Push pr;
        pr.n = uint32_t(L.nn);
        pr.o[0] = L.pNode; pr.o[1] = L.pW; pr.o[2] = L.fixed; pr.o[3] = C.x; pr.o[4] = L.x;
        run(cb, K_PROLONG, pr, groups(L.nn));
        matvec(cb, l, L.x, 3, sp);   // r = b - A x, first Chebyshev update
        matvec(cb, l, L.d, 1, sp);
    }
    void iteration(VkCommandBuffer cb) {
        const Lv& L = lv[0];
        tag = "CG";
        Push g;
        g.o[3] = ap; g.o[4] = p;
        matvec(cb, 0, p, 0, g);
        Push red;
        red.np = groups(L.nn);
        red.mode = 0;
        run(cb, K_REDUCE, red, 1);
        Push up;
        up.n = uint32_t(ndof);
        up.o[0] = u; up.o[1] = r; up.o[2] = p; up.o[3] = ap; up.o[4] = L.x;
        run(cb, K_CGUPDATE, up, groups(ndof));
        red.np = groups(ndof);
        red.mode = 1;
        run(cb, K_REDUCE, red, 1);
        vcycle(cb, 0);
        tag = "CG";
        Push dot;
        dot.n = uint32_t(ndof);
        dot.o[0] = r; dot.o[1] = L.x;
        run(cb, K_DOT, dot, groups(ndof));
        red.mode = 2;
        run(cb, K_REDUCE, red, 1);
        Push pu;
        pu.n = uint32_t(ndof);
        pu.o[0] = p; pu.o[1] = L.x;
        run(cb, K_PUPDATE, pu, groups(ndof));
    }
    void record() {
        const Lv& L = lv[0];
        // Restart: r = f - A u, z = M r, p = z, rz = r.z.
        begin(cmdRestart);
        vkCmdFillBuffer(cmdRestart, arena.buf, S_DONE * 4, 8, 0);  // done, iterations (adjacent)
        barrier(cmdRestart, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        Push g;
        g.o[5] = f; g.o[6] = r;
        matvec(cmdRestart, 0, u, 4, g);
        Push red;
        red.np = groups(L.nn);
        red.mode = 3;
        run(cmdRestart, K_REDUCE, red, 1);
        vcycle(cmdRestart, 0);
        Push dot;
        dot.n = uint32_t(ndof);
        dot.o[0] = r; dot.o[1] = L.x;
        run(cmdRestart, K_DOT, dot, groups(ndof));
        red.np = groups(ndof);
        red.mode = 4;
        run(cmdRestart, K_REDUCE, red, 1);
        Push pu;
        pu.n = uint32_t(ndof);
        pu.mode = 1;
        pu.o[0] = p; pu.o[1] = L.x;
        run(cmdRestart, K_PUPDATE, pu, groups(ndof));
        read_scalars(cmdRestart);
        check(vkEndCommandBuffer(cmdRestart), "record restart");

        begin(cmdIter1);
        if (profile) {
            vkCmdResetQueryPool(cmdIter1, queries, 0, 256);
            profiling = true;
            tags.clear();
        }
        iteration(cmdIter1);
        profiling = false;
        read_scalars(cmdIter1);
        check(vkEndCommandBuffer(cmdIter1), "record iteration");
        begin(cmdIterK);
        for (int k = 0; k < kBatch; ++k) iteration(cmdIterK);
        read_scalars(cmdIterK);
        check(vkEndCommandBuffer(cmdIterK), "record iterations");

        begin(cmdRead);
        barrier(cmdRead, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_ACCESS_TRANSFER_READ_BIT);
        VkBufferCopy c{size_t(u) * 4, kScalarWords * 4, ndof * 8};
        vkCmdCopyBuffer(cmdRead, arena.buf, readback.buf, 1, &c);
        barrier(cmdRead, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                VK_ACCESS_HOST_READ_BIT);
        check(vkEndCommandBuffer(cmdRead), "record read");
    }
    double scalar_d(int s) const {
        double v;
        std::memcpy(&v, static_cast<const char*>(readback.map) + s * 8, 8);
        return v;
    }
    int scalar_int(int s) const {
        int v;
        std::memcpy(&v, static_cast<const char*>(readback.map) + s * 4, 4);
        return v;
    }
};

std::unique_ptr<GpuFem> GpuFem::create(std::string* why) {
    std::unique_ptr<GpuFem> g(new GpuFem);
    g->d_ = std::make_unique<Impl>();
    Impl& d = *g->d_;
    try {
        if (std::getenv("BOOM_CPU_SOLVE")) throw std::runtime_error("BOOM_CPU_SOLVE is set");
        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.pApplicationName = "Boom Room sim";
        app.apiVersion = VK_API_VERSION_1_2;
        VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        ici.pApplicationInfo = &app;
        const char* layer = "VK_LAYER_KHRONOS_validation";
        if (std::getenv("BOOM_GPU_VALIDATION")) {
            ici.enabledLayerCount = 1;
            ici.ppEnabledLayerNames = &layer;
        }
        check(vkCreateInstance(&ici, nullptr, &d.instance), "vkCreateInstance");
        uint32_t count = 0;
        vkEnumeratePhysicalDevices(d.instance, &count, nullptr);
        std::vector<VkPhysicalDevice> gpus(count);
        vkEnumeratePhysicalDevices(d.instance, &count, gpus.data());
        int best = -1;
        for (VkPhysicalDevice pd : gpus) {
            VkPhysicalDeviceSubgroupProperties sub{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES};
            VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
            p2.pNext = &sub;
            vkGetPhysicalDeviceProperties2(pd, &p2);
            const auto& p = p2.properties;
            if (p.apiVersion < VK_API_VERSION_1_2) continue;
            if (!(sub.supportedStages & VK_SHADER_STAGE_COMPUTE_BIT)) continue;
            if (!(sub.supportedOperations & VK_SUBGROUP_FEATURE_ARITHMETIC_BIT)) continue;
            if (p.limits.maxComputeWorkGroupInvocations < 1024 || p.limits.maxComputeSharedMemorySize < 26 * 1024) continue;
            if (p.limits.maxPushConstantsSize < sizeof(Push)) continue;
            VkPhysicalDeviceFeatures feat;
            vkGetPhysicalDeviceFeatures(pd, &feat);
            if (!feat.shaderFloat64) continue;
            uint32_t qn = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(pd, &qn, nullptr);
            std::vector<VkQueueFamilyProperties> qf(qn);
            vkGetPhysicalDeviceQueueFamilyProperties(pd, &qn, qf.data());
            int fam = -1;
            for (uint32_t i = 0; i < qn; ++i)  // a compute-only family runs beside the renderer
                if ((qf[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && !(qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) { fam = int(i); break; }
            if (fam < 0)
                for (uint32_t i = 0; i < qn; ++i)
                    if (qf[i].queueFlags & VK_QUEUE_COMPUTE_BIT) { fam = int(i); break; }
            if (fam < 0) continue;
            const int score = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 2 : 1;
            if (score > best) {
                best = score;
                d.gpu = pd;
                d.family = uint32_t(fam);
                g->name_ = p.deviceName;
            }
        }
        if (!d.gpu) throw std::runtime_error("no GPU with Vulkan 1.2 compute, subgroup arithmetic and 64-bit floats");
        vkGetPhysicalDeviceMemoryProperties(d.gpu, &d.memProps);
        const float prio = 1.0f;
        VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        qci.queueFamilyIndex = d.family;
        qci.queueCount = 1;
        qci.pQueuePriorities = &prio;
        VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        dci.queueCreateInfoCount = 1;
        dci.pQueueCreateInfos = &qci;
        VkPhysicalDeviceFeatures want{};
        want.shaderFloat64 = VK_TRUE;
        dci.pEnabledFeatures = &want;
        check(vkCreateDevice(d.gpu, &dci, nullptr, &d.dev), "vkCreateDevice");
        vkGetDeviceQueue(d.dev, d.family, 0, &d.queue);

        VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        cpci.queueFamilyIndex = d.family;
        check(vkCreateCommandPool(d.dev, &cpci, nullptr, &d.pool), "vkCreateCommandPool");
        VkCommandBuffer cbs[6];
        VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cai.commandPool = d.pool;
        cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cai.commandBufferCount = 6;
        check(vkAllocateCommandBuffers(d.dev, &cai, cbs), "vkAllocateCommandBuffers");
        d.cmdUpload = cbs[0]; d.cmdRestart = cbs[1]; d.cmdIter1 = cbs[2]; d.cmdIterK = cbs[3]; d.cmdRead = cbs[4]; d.cmdTol = cbs[5];
        if (std::getenv("BOOM_GPU_PROFILE")) {
            VkQueryPoolCreateInfo qpci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
            qpci.queryType = VK_QUERY_TYPE_TIMESTAMP;
            qpci.queryCount = 256;
            check(vkCreateQueryPool(d.dev, &qpci, nullptr, &d.queries), "vkCreateQueryPool");
            VkPhysicalDeviceProperties p;
            vkGetPhysicalDeviceProperties(d.gpu, &p);
            d.tsPeriod = p.limits.timestampPeriod;
            d.profile = true;
        }
        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        check(vkCreateFence(d.dev, &fci, nullptr, &d.fence), "vkCreateFence");

        VkDescriptorSetLayoutBinding b[3] = {};  // the arena as floats, ints and doubles
        for (int i = 0; i < 3; ++i) {
            b[i].binding = uint32_t(i);
            b[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            b[i].descriptorCount = 1;
            b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        }
        VkDescriptorSetLayoutCreateInfo dlci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        dlci.bindingCount = 3;
        dlci.pBindings = b;
        check(vkCreateDescriptorSetLayout(d.dev, &dlci, nullptr, &d.dsl), "vkCreateDescriptorSetLayout");
        VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)};
        VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        plci.setLayoutCount = 1;
        plci.pSetLayouts = &d.dsl;
        plci.pushConstantRangeCount = 1;
        plci.pPushConstantRanges = &pcr;
        check(vkCreatePipelineLayout(d.dev, &plci, nullptr, &d.layout), "vkCreatePipelineLayout");
        const std::pair<const uint32_t*, size_t> spv[K_COUNT] = {
            {nullptr, 0},           {kSpv1, sizeof(kSpv1)}, {kSpv2, sizeof(kSpv2)}, {kSpv3, sizeof(kSpv3)},
            {kSpv4, sizeof(kSpv4)}, {kSpv5, sizeof(kSpv5)}, {kSpv6, sizeof(kSpv6)}, {kSpv7, sizeof(kSpv7)},
            {kSpv8, sizeof(kSpv8)}, {kSpv9, sizeof(kSpv9)}, {kSpv10, sizeof(kSpv10)}};
        for (int k = 1; k < K_COUNT; ++k) {
            VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
            smci.codeSize = spv[k].second;
            smci.pCode = spv[k].first;
            VkShaderModule mod;
            check(vkCreateShaderModule(d.dev, &smci, nullptr, &mod), "vkCreateShaderModule");
            VkComputePipelineCreateInfo cci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
            cci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
            cci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
            cci.stage.module = mod;
            cci.stage.pName = "main";
            cci.layout = d.layout;
            const VkResult r = vkCreateComputePipelines(d.dev, VK_NULL_HANDLE, 1, &cci, nullptr, &d.pipes[k]);
            vkDestroyShaderModule(d.dev, mod, nullptr);
            check(r, "vkCreateComputePipelines");
        }
        VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3};
        VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        dpci.maxSets = 1;
        dpci.poolSizeCount = 1;
        dpci.pPoolSizes = &ps;
        check(vkCreateDescriptorPool(d.dev, &dpci, nullptr, &d.dpool), "vkCreateDescriptorPool");
        VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        dsai.descriptorPool = d.dpool;
        dsai.descriptorSetCount = 1;
        dsai.pSetLayouts = &d.dsl;
        check(vkAllocateDescriptorSets(d.dev, &dsai, &d.set), "vkAllocateDescriptorSets");
    } catch (const std::exception& e) {
        if (why) *why = e.what();
        return nullptr;
    }
    return g;
}

GpuFem::~GpuFem() {
    if (!d_) return;
    Impl& d = *d_;
    if (d.dev) {
        vkDeviceWaitIdle(d.dev);
        d.destroy(d.arena);
        d.destroy(d.staging);
        d.destroy(d.readback);
        for (VkPipeline p : d.pipes)
            if (p) vkDestroyPipeline(d.dev, p, nullptr);
        if (d.dpool) vkDestroyDescriptorPool(d.dev, d.dpool, nullptr);
        if (d.layout) vkDestroyPipelineLayout(d.dev, d.layout, nullptr);
        if (d.dsl) vkDestroyDescriptorSetLayout(d.dev, d.dsl, nullptr);
        if (d.fence) vkDestroyFence(d.dev, d.fence, nullptr);
        if (d.queries) vkDestroyQueryPool(d.dev, d.queries, nullptr);
        if (d.pool) vkDestroyCommandPool(d.dev, d.pool, nullptr);
        vkDestroyDevice(d.dev, nullptr);
    }
    if (d.instance) vkDestroyInstance(d.instance, nullptr);
}

bool GpuFem::upload(const FemSolver& s) {
    using Clock = std::chrono::steady_clock;
    const auto t0 = Clock::now();
    Impl& d = *d_;
    d.uploaded = false;
    const auto& levels = s.levels_;
    if (levels.size() < 2) return false;
    const auto& L0 = levels[0];
    const size_t nn0 = L0.nodeGrid.size();
    d.ndof = nn0 * 3;
    if (groups(d.ndof) > kPMax) return false;
    if (levels.back().nodeGrid.size() > 1536) return false;  // K_COARSE shared memory

    // Lay out the arena.
    size_t at = kPartialBase + 4 * kPMax;
    auto alloc = [&](size_t words) {
        at = (at + 15) & ~size_t(15);
        const int32_t o = int32_t(at);
        at += std::max<size_t>(words, 1);
        return o;
    };
    d.lv.assign(levels.size(), {});
    const size_t nKe = s.ke_.size();  // one per registered material
    d.ke = alloc(nKe * 576);
    d.keD = alloc(nKe * 576 * 2);
    d.scaleD = alloc(L0.elemNodes.size() * 2);
    d.scratchD = alloc(L0.elemNodes.size() * 24 * 2);
    size_t maxNe = 0;
    d.u = alloc(d.ndof * 2); d.f = alloc(d.ndof * 2); d.r = alloc(d.ndof * 2); d.p = alloc(d.ndof * 2); d.ap = alloc(d.ndof * 2);
    std::vector<std::map<int32_t, std::array<double, 9>>> bsr;  // coarsest level blocks
    for (size_t l = 0; l < levels.size(); ++l) {
        const auto& L = levels[l];
        Impl::Lv& G = d.lv[l];
        G.ne = L.elemNodes.size();
        G.nn = L.nodeGrid.size();
        const bool coarsest = l + 1 == levels.size();
        G.fixed = alloc(G.nn);
        G.diag = alloc(G.nn * 3);
        G.x = alloc(G.nn * 3);
        G.b = l == 0 ? d.r : alloc(G.nn * 3);
        if (!coarsest) {
            G.r = alloc(G.nn * 3);
            G.d = alloc(G.nn * 3);
            G.nodes = alloc(G.ne * 8);
            G.info = alloc(G.ne);
            G.scale = alloc(G.ne);
            G.slots = alloc(G.nn * 8);
            G.pNode = alloc(G.nn * 8);
            G.pW = alloc(G.nn * 8);
            maxNe = std::max(maxNe, G.ne);
            double invTheta, c1, c2;
            s.cheb_coeffs(L, invTheta, c1, c2);
            G.invTheta = float(invTheta); G.c1 = float(c1); G.c2 = float(c2);
        }
        if (l > 0) {
            G.rStart = alloc(G.nn + 1);
            G.rFine = alloc(L.rFine.size());
            G.rW = alloc(L.rW.size());
        }
        if (coarsest) {
            bsr.assign(G.nn, {});
            for (size_t e = 0; e < G.ne; ++e) {
                const int32_t dn = L.elemDense[e];
                for (int a = 0; a < 8; ++a)
                    for (int b = 0; b < 8; ++b) {
                        auto& blk = bsr[size_t(L.elemNodes[e][a])][L.elemNodes[e][b]];
                        for (int i = 0; i < 3; ++i)
                            for (int j = 0; j < 3; ++j) {
                                const size_t rr = size_t(3 * a + i), cc = size_t(3 * b + j);
                                blk[size_t(3 * i + j)] += dn < 0 ? L.elemScale[e] * s.ke_[L.elemKe[e]][rr * 24 + cc]
                                                                 : double(L.elemK[size_t(dn) * 576 + rr * 24 + cc]);
                            }
                    }
            }
            for (const auto& row : bsr)
                if (row.size() > size_t(kEllSlots)) return false;  // not a hex grid
            G.ellCol = alloc(kEllSlots * G.nn);
            G.ellVal = alloc(kEllSlots * G.nn * 9);
        }
    }
    // Dense coarse element blocks.
    std::vector<int32_t> denseAt(levels.size(), 0);
    for (size_t l = 1; l + 1 < levels.size(); ++l) denseAt[l] = alloc(levels[l].elemK.size());
    d.scratch = alloc(maxNe * 24);
    d.words = at;

    // Buffers (grown as needed).
    const size_t bytes = d.words * 4;
    if (d.arena.bytes < bytes) {
        const size_t cap = bytes + bytes / 2;
        d.make_buffer(d.arena, cap,
                      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
        d.make_buffer(d.staging, cap, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0);
        VkDescriptorBufferInfo bi{d.arena.buf, 0, VK_WHOLE_SIZE};
        VkWriteDescriptorSet w[3] = {};
        for (int i = 0; i < 3; ++i) {
            w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w[i].dstSet = d.set;
            w[i].dstBinding = uint32_t(i);
            w[i].descriptorCount = 1;
            w[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            w[i].pBufferInfo = &bi;
        }
        vkUpdateDescriptorSets(d.dev, 3, w, 0, nullptr);
    }
    const size_t rbBytes = kScalarWords * 4 + d.ndof * 8;
    if (d.readback.bytes < rbBytes)
        d.make_buffer(d.readback, rbBytes + rbBytes / 2, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                      VK_MEMORY_PROPERTY_HOST_CACHED_BIT);

    // Fill the staging buffer in place. Only the arrays the solve reads are written and
    // copied (`ranges`); scratch vectors and the CG vectors other than u and f are
    // computed on the GPU, so their words are never uploaded.
    const auto tFill0 = Clock::now();
    uint32_t* const img = static_cast<uint32_t*>(d.staging.map);
    std::vector<std::pair<size_t, size_t>> ranges;  // [first word, word count)
    auto use = [&](int32_t o, size_t words) { if (words) ranges.emplace_back(size_t(o), words); };
    std::memset(img, 0, kPartialBase * 4);
    use(0, kPartialBase);
    auto putf = [&](int32_t o, size_t i, double v) {
        const float f = float(v);
        std::memcpy(&img[size_t(o) + i], &f, 4);
    };
    auto puti = [&](int32_t o, size_t i, int32_t v) { std::memcpy(&img[size_t(o) + i], &v, 4); };
    auto putd = [&](int32_t o, size_t i, double v) { std::memcpy(&img[size_t(o) + 2 * i], &v, 8); };
    use(d.ke, nKe * 576);
    use(d.keD, nKe * 576 * 2);
    use(d.scaleD, L0.elemNodes.size() * 2);
    use(d.u, d.ndof * 2);
    use(d.f, d.ndof * 2);
    for (size_t l = 0; l < levels.size(); ++l) {
        const auto& L = levels[l];
        const Impl::Lv& G = d.lv[l];
        use(G.fixed, G.nn);
        use(G.diag, G.nn * 3);
        if (l + 1 < levels.size()) {
            use(G.nodes, G.ne * 8);
            use(G.info, G.ne);
            use(G.scale, G.ne);
            use(G.slots, G.nn * 8);
            use(G.pNode, G.nn * 8);
            use(G.pW, G.nn * 8);
            if (l > 0) use(denseAt[l], L.elemK.size());
        }
        if (l > 0) {
            use(G.rStart, L.rStart.size());
            use(G.rFine, L.rFine.size());
            use(G.rW, L.rW.size());
        }
        if (l + 1 == levels.size()) {
            use(G.ellCol, kEllSlots * G.nn);
            use(G.ellVal, kEllSlots * G.nn * 9);
            std::memset(&img[size_t(G.ellVal)], 0, kEllSlots * G.nn * 9 * 4);  // unused slots stay zero
        }
    }
    for (size_t m = 0; m < nKe; ++m)
        for (size_t i = 0; i < 576; ++i) {
            putf(d.ke, size_t(m) * 576 + i, s.ke_[size_t(m)][i]);
            putd(d.keD, size_t(m) * 576 + i, s.ke_[size_t(m)][i]);
        }
    for (size_t e = 0; e < L0.elemNodes.size(); ++e) putd(d.scaleD, e, L0.elemScale[e]);
    for (size_t i = 0; i < d.ndof; ++i) {
        putd(d.u, i, s.u_[i]);
        putd(d.f, i, s.f_[i]);
    }
    for (size_t l = 0; l < levels.size(); ++l) {
        const auto& L = levels[l];
        const Impl::Lv& G = d.lv[l];
        const bool coarsest = l + 1 == levels.size();
        for (size_t n = 0; n < G.nn; ++n) {
            puti(G.fixed, n, L.fixed[n] ? 1 : 0);
            for (int k = 0; k < 3; ++k) putf(G.diag, n * 3 + size_t(k), L.diagInv[n * 3 + size_t(k)]);
        }
        if (!coarsest) {
            for (size_t e = 0; e < G.ne; ++e) {
                for (int k = 0; k < 8; ++k) puti(G.nodes, e * 8 + size_t(k), L.elemNodes[e][size_t(k)]);
                const int32_t dn = L.elemDense[e];
                puti(G.info, e, dn >= 0 ? denseAt[l] + dn * 576 : -1 - int32_t(L.elemKe[e]));
                putf(G.scale, e, dn >= 0 ? 0.0 : L.elemScale[e]);
            }
            for (size_t n = 0; n < G.nn; ++n)
                for (int k = 0; k < 8; ++k) {
                    puti(G.slots, n * 8 + size_t(k), L.nodeSlots[n][size_t(k)]);
                    puti(G.pNode, n * 8 + size_t(k), L.pNode[n][size_t(k)]);
                    putf(G.pW, n * 8 + size_t(k), L.pW[n][size_t(k)]);
                }
            if (l > 0) std::memcpy(&img[size_t(denseAt[l])], L.elemK.data(), L.elemK.size() * 4);
        }
        if (l > 0) {
            for (size_t i = 0; i < L.rStart.size(); ++i) puti(G.rStart, i, L.rStart[i]);
            for (size_t i = 0; i < L.rFine.size(); ++i) puti(G.rFine, i, L.rFine[i]);
            for (size_t i = 0; i < L.rW.size(); ++i) putf(G.rW, i, L.rW[i]);
        }
        if (coarsest) {
            // ELL, slot-major so neighbouring nodes read neighbouring words: slot k of node n
            // has its column node at k nn + n and its 3x3 block (row-major) at 9 (k nn + n).
            // Unused slots point at the node itself with zero values.
            for (size_t n = 0; n < G.nn; ++n) {
                size_t k = 0;
                for (const auto& [col, blk] : bsr[n]) {
                    puti(G.ellCol, k * G.nn + n, col);
                    for (int i = 0; i < 9; ++i) putf(G.ellVal, 9 * (k * G.nn + n) + size_t(i), blk[size_t(i)]);
                    ++k;
                }
                for (; k < size_t(kEllSlots); ++k) puti(G.ellCol, k * G.nn + n, int32_t(n));
            }
        }
    }
    d.fNorm = s.fNorm_;
    putd(0, S_TOL2F2, -1.0);
    d.tol2f2 = -1;
    const auto tFill1 = Clock::now();

    // Copy the written ranges (sorted and merged where they touch).
    std::sort(ranges.begin(), ranges.end());
    std::vector<VkBufferCopy> copies;
    size_t copied = 0;
    for (const auto& [first, count] : ranges) {
        if (!copies.empty() && copies.back().srcOffset + copies.back().size >= first * 4) {
            VkBufferCopy& back = copies.back();
            const size_t end = std::max<size_t>(back.srcOffset + back.size, (first + count) * 4);
            copied += end - (back.srcOffset + back.size);
            back.size = end - back.srcOffset;
        } else {
            copies.push_back({first * 4, first * 4, count * 4});
            copied += count * 4;
        }
    }
    vkResetCommandBuffer(d.cmdUpload, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    check(vkBeginCommandBuffer(d.cmdUpload, &bi), "begin upload");
    vkCmdCopyBuffer(d.cmdUpload, d.staging.buf, d.arena.buf, uint32_t(copies.size()), copies.data());
    check(vkEndCommandBuffer(d.cmdUpload), "end upload");
    d.submit(d.cmdUpload);
    const auto tCopy1 = Clock::now();
    d.record();
    d.uploaded = true;
    uploadMs_ = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
    if (std::getenv("BOOM_UPLOAD_PROFILE")) {
        auto ms = [](Clock::time_point a, Clock::time_point b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
        std::fprintf(stderr, "[upload] words %zu, copied %zu | layout %.1f fill %.1f copy %.1f record %.1f ms\n", d.words,
                     copied / 4, ms(t0, tFill0), ms(tFill0, tFill1), ms(tFill1, tCopy1), ms(tCopy1, Clock::now()));
    }
    return true;
}

double GpuFem::restart() {
    Impl& d = *d_;
    d.submit(d.cmdRestart);
    d.itsRead = 0;
    return d.fNorm > 0 ? std::sqrt(std::max(0.0, d.scalar_d(S_RR))) / d.fNorm : 0.0;
}

int GpuFem::iterate(int maxIters, double tol, double& relRes, bool& converged) {
    Impl& d = *d_;
    const double t2 = tol * tol * d.fNorm * d.fNorm;
    if (t2 != d.tol2f2) {
        // New tolerance: store it, and let a solve that stopped at the old one go on.
        d.tol2f2 = t2;
        vkResetCommandBuffer(d.cmdTol, 0);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        check(vkBeginCommandBuffer(d.cmdTol, &bi), "begin tol");
        vkCmdUpdateBuffer(d.cmdTol, d.arena.buf, S_TOL2F2 * 8, 8, &t2);
        if (d.scalar_int(S_DONE) == 1) {
            const int zero = 0;
            vkCmdUpdateBuffer(d.cmdTol, d.arena.buf, S_DONE * 4, 4, &zero);
        }
        check(vkEndCommandBuffer(d.cmdTol), "end tol");
        d.submit(d.cmdTol);
    }
    int done = 0;
    while (done < maxIters) {
        const bool one = maxIters - done < kBatch;
        d.submit(one ? d.cmdIter1 : d.cmdIterK);
        if (one && d.profile && !d.tags.empty()) {
            std::vector<uint64_t> ts(d.tags.size() + 1);
            vkGetQueryPoolResults(d.dev, d.queries, 0, uint32_t(ts.size()), ts.size() * 8, ts.data(), 8,
                                  VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
            std::map<std::string, double> sum;
            for (size_t i = 0; i < d.tags.size(); ++i) sum[d.tags[i]] += double(ts[i + 1] - ts[i]) * d.tsPeriod * 1e-3;
            std::fprintf(stderr, "[gpu profile] one iteration %.1f us:", double(ts.back() - ts[0]) * d.tsPeriod * 1e-3);
            for (const auto& [k, v] : sum) std::fprintf(stderr, " %s=%.0f", k.c_str(), v);
            std::fprintf(stderr, "%c", 10);
        }
        const int its = d.scalar_int(S_ITS);
        done += its - d.itsRead;
        d.itsRead = its;
        if (d.scalar_int(S_DONE) != 0) break;
    }
    relRes = d.fNorm > 0 ? std::sqrt(std::max(0.0, d.scalar_d(S_RR))) / d.fNorm : 0.0;
    converged = relRes < tol;
    return done;
}

void GpuFem::download_u(std::vector<double>& u) {
    Impl& d = *d_;
    d.submit(d.cmdRead);
    u.resize(d.ndof);
    std::memcpy(u.data(), static_cast<const char*>(d.readback.map) + kScalarWords * 4, d.ndof * 8);
}
