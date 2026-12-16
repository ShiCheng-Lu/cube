#include "render/vulkan.hpp"
#include "render/fbx-loader.hpp"

#include <glm/gtc/matrix_transform.hpp>
#include <vulkan/vulkan_raii.hpp>
#include <GLFW/glfw3.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

#ifdef __linux__
#include <unistd.h>
#endif

namespace {

constexpr uint32_t kFramesInFlight = 2;

/// a buffer, mapped for its whole life if it's in host-visible memory
struct Buffer {
    vk::raii::Buffer buffer{nullptr};
    vk::raii::DeviceMemory memory{nullptr};
    void* mapped = nullptr;
};

// GPU-side vertex layouts (std430-friendly, matching skin.comp)
struct SourceVertex {
    glm::vec4 position;
    glm::vec4 normal;
    glm::uvec4 joints;
    glm::vec4 weights;
};
struct GpuSkinnedVertex {   // skin.comp output, read back as vertex attributes
    glm::vec4 position;
    glm::vec4 normal;
};

/// an image with its own memory and a view of all of it
struct Image {
    vk::raii::Image image{nullptr};
    vk::raii::DeviceMemory memory{nullptr};
    vk::raii::ImageView view{nullptr};
};

/// a screen drawn without a window system: the views are drawn into `color`,
/// then copied into the screen's buffer
struct Scanout {
    ScanoutTarget* target = nullptr;
    vk::Extent2D extent;
    uint32_t pitch = 0;          // bytes per row of the screen's buffers
    Image color;
    // imported: the screen's own buffers, one per buffer, which the GPU writes
    // directly. Otherwise one host-visible buffer the CPU copies from.
    std::vector<Buffer> buffers;
    bool imported = false;
    uint32_t current = 0;        // screen buffer being drawn this frame
};

struct Frame {
    vk::raii::CommandBuffer cmd{nullptr};
    vk::raii::Semaphore imageAvailable{nullptr};
    vk::raii::Fence inFlight{nullptr};
    Buffer bones;       // host-visible, written by the CPU each frame
    Buffer skinned;     // device-local, written by skin.comp, read by mesh.vert
    vk::raii::DescriptorSet skinDescriptors{nullptr};
    Buffer overlay;     // host-visible, this frame's overlay vertices
    size_t overlayCapacity = 0;   // in vertices
    Buffer text;        // host-visible, this frame's overlay text and picture vertices
    size_t textCapacity = 0;      // in vertices
    // Its copy of the overlay picture (setPicture), so changing it never
    // touches one a frame still in flight reads
    Image picture;
    glm::uvec2 pictureSize{0};
    Buffer pictureStaging;
    vk::raii::DescriptorPool picturePool{nullptr};
    vk::raii::DescriptorSet pictureSet{nullptr};
    uint64_t pictureVersion = 0;
    bool pictureUpload = false;   // copy pictureStaging into `picture` first thing this frame
};

/// the vertex shaders' push constants (mesh.vert, line.vert)
struct Push {
    glm::mat4 viewProj;
    std::array<glm::vec4, 4> clip{};   // planes in clip space
};
static_assert(sizeof(Push) == 128, "the most push constants every device takes");

/// `viewProj` with a view's world-space clip planes, carried into its clip space
Push viewPush(const glm::mat4& viewProj, const std::array<glm::vec4, 4>& worldClip,
              const glm::mat4& worldToClip) {
    Push push{viewProj, {}};
    bool any = false;
    for (const glm::vec4& plane : worldClip) any = any || plane != glm::vec4(0.0f);
    if (any) {
        // dot(plane, world) = dot(inverse(M)^T plane, M world)
        glm::mat4 toClip = glm::transpose(glm::inverse(worldToClip));
        for (size_t i = 0; i < worldClip.size(); ++i) push.clip[i] = toClip * worldClip[i];
    }
    return push;
}

/// where one Overlay's vertices are in the frame's overlay buffer
struct OverlayDraw {
    uint32_t target;
    glm::ivec4 rect;
    glm::vec2 space;
    std::optional<glm::mat4> toClip;
    std::array<glm::vec4, 4> clip;
    uint32_t firstTriangle, triangleVertices;
    uint32_t firstLine, lineVertices;
    uint32_t firstText, textVertices;   // in the frame's text buffer
    uint32_t firstPicture, pictureVertices;   // the same
};

uint32_t findMemoryType(const vk::raii::PhysicalDevice& physical, uint32_t typeBits,
                        vk::MemoryPropertyFlags properties) {
    vk::PhysicalDeviceMemoryProperties memory = physical.getMemoryProperties();
    for (uint32_t i = 0; i < memory.memoryTypeCount; ++i) {
        if ((typeBits & (1u << i)) && (memory.memoryTypes[i].propertyFlags & properties) == properties) {
            return i;
        }
    }
    throw std::runtime_error("no suitable Vulkan memory type");
}

std::vector<uint32_t> readSpirv(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) throw std::runtime_error("can't open shader " + path.string());
    size_t size = size_t(file.tellg());
    std::vector<uint32_t> code(size / sizeof(uint32_t));
    file.seekg(0);
    file.read(reinterpret_cast<char*>(code.data()), std::streamsize(code.size() * sizeof(uint32_t)));
    return code;
}

VKAPI_ATTR VkBool32 VKAPI_CALL debugCallback(VkDebugUtilsMessageSeverityFlagBitsEXT,
                                             VkDebugUtilsMessageTypeFlagsEXT,
                                             const VkDebugUtilsMessengerCallbackDataEXT* data, void*) {
    std::fprintf(stderr, "vulkan: %s\n", data->pMessage);
    return VK_FALSE;
}

} // namespace

struct Renderer::Impl {
    GLFWwindow* window = nullptr;   // null when drawing onto screens

    vk::raii::Context context;
    vk::raii::Instance instance{nullptr};
    vk::raii::DebugUtilsMessengerEXT messenger{nullptr};
    vk::raii::SurfaceKHR surface{nullptr};
    vk::raii::PhysicalDevice physical{nullptr};
    uint32_t queueFamily = 0;
    vk::raii::Device device{nullptr};
    vk::raii::Queue queue{nullptr};

    vk::SurfaceFormatKHR surfaceFormat;
    vk::Format colorFormat = vk::Format::eUndefined;
    vk::Format depthFormat = vk::Format::eUndefined;
    vk::Extent2D extent;
    vk::raii::SwapchainKHR swapchain{nullptr};
    std::vector<vk::Image> images;
    std::vector<vk::raii::ImageView> imageViews;
    std::vector<vk::raii::Semaphore> renderFinished;   // one per swapchain image
    Image depth;   // shared by every view and screen, as big as the largest

    bool dmaBuf = false;   // the GPU can write into the screens' buffers directly
    std::vector<Scanout> scanouts;

    vk::raii::DescriptorSetLayout skinSetLayout{nullptr};
    vk::raii::PipelineLayout skinPipelineLayout{nullptr};
    vk::raii::Pipeline skinPipeline{nullptr};
    vk::raii::PipelineLayout meshPipelineLayout{nullptr};   // shared by the line pipeline
    vk::raii::Pipeline meshPipeline{nullptr};
    vk::raii::Pipeline linePipeline{nullptr};        // overlay: on top of everything
    vk::raii::Pipeline sceneLinePipeline{nullptr};   // depth-tested like the model
    vk::raii::Pipeline overlayTrianglePipeline{nullptr};   // 2D overlays: filled, no culling
    vk::raii::DescriptorSetLayout fontSetLayout{nullptr};
    vk::raii::PipelineLayout textPipelineLayout{nullptr};
    vk::raii::Pipeline textPipeline{nullptr};              // 2D overlay text, blended
    vk::raii::Pipeline picturePipeline{nullptr};           // 2D overlay pictures
    std::vector<uint8_t> picturePixels;                    // the latest setPicture, RGBA
    glm::uvec2 pictureSize{0};
    uint64_t pictureVersion = 0;                           // counts setPicture calls
    vk::raii::Sampler fontSampler{nullptr};
    Image font;                                            // the atlas, once setFont has been called
    vk::raii::DescriptorPool fontPool{nullptr};
    vk::raii::DescriptorSet fontSet{nullptr};
    vk::raii::DescriptorPool descriptorPool{nullptr};
    vk::raii::CommandPool commandPool{nullptr};

    Buffer sources;     // static skinning input, read by skin.comp
    Buffer colors;      // static per-vertex color, read by mesh.vert
    Buffer indices;
    Buffer lines;
    uint32_t lineVertexCount = 0;
    Buffer sceneLines;
    uint32_t sceneLineVertexCount = 0;
    uint32_t vertexCount = 0;
    uint32_t indexCount = 0;
    uint32_t boneCount = 0;

    std::array<Frame, kFramesInFlight> frames;
    uint32_t frameIndex = 0;
    std::vector<OverlayDraw> overlayDraws;   // this frame's, in frames[frameIndex].overlay

    void createInstance();
    void pickPhysicalDevice();
    void createDevice();
    void createSwapchain();
    void createScanouts();
    void createResources(const AnimatedModel& model, std::span<const LineVertex> sceneLines,
                         std::span<const LineVertex> overlay);
    Image createImage(vk::Extent2D size, vk::Format format, vk::ImageUsageFlags usage,
                      vk::ImageAspectFlags aspect);
    Buffer importBuffer(int fd, vk::DeviceSize size);
    void createPipelines(const std::filesystem::path& shaderDir);
    vk::raii::Pipeline createGraphicsPipeline(const std::filesystem::path& shaderDir, const char* vert,
                                              const char* frag,
                                              const vk::PipelineVertexInputStateCreateInfo& vertexInput,
                                              vk::PrimitiveTopology topology, bool depthTest,
                                              bool cull = true, vk::PipelineLayout layout = nullptr,
                                              bool blend = false);
    Buffer createBuffer(vk::DeviceSize size, vk::BufferUsageFlags usage, const void* data = nullptr,
                        bool hostVisible = true);
    void recordCommands(Frame& frame, uint32_t imageIndex, std::span<const View> views);
    void recordViews(vk::raii::CommandBuffer& cmd, vk::Image image, vk::ImageView view, vk::Extent2D size,
                     std::span<const View> views, uint32_t target, vk::Buffer overlay);

    using View = Renderer::View;
    using LineVertex = Renderer::LineVertex;
    using TextVertex = Renderer::TextVertex;
};

void Renderer::Impl::createInstance() {
    vk::ApplicationInfo app("cube", 1, "cube", 1, VK_API_VERSION_1_3);

    std::vector<const char*> extensions;
    if (window) {
        uint32_t glfwCount = 0;
        const char** glfwExtensions = glfwGetRequiredInstanceExtensions(&glfwCount);
        if (!glfwExtensions) throw std::runtime_error("GLFW found no Vulkan support");
        extensions.assign(glfwExtensions, glfwExtensions + glfwCount);
    }
    std::vector<const char*> layers;
    vk::InstanceCreateFlags flags;

#ifdef __APPLE__
    extensions.push_back(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
    flags |= vk::InstanceCreateFlagBits::eEnumeratePortabilityKHR;
#endif

    bool validation = false;
#ifdef DEBUG
    for (const vk::LayerProperties& layer : context.enumerateInstanceLayerProperties()) {
        if (std::strcmp(layer.layerName, "VK_LAYER_KHRONOS_validation") == 0) validation = true;
    }
    if (validation) {
        layers.push_back("VK_LAYER_KHRONOS_validation");
        extensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
    } else {
        std::fprintf(stderr, "validation layer not installed, running without it\n");
    }
#endif

    instance = vk::raii::Instance(context, vk::InstanceCreateInfo(flags, &app, layers, extensions));

    if (validation) {
        using Severity = vk::DebugUtilsMessageSeverityFlagBitsEXT;
        using Type = vk::DebugUtilsMessageTypeFlagBitsEXT;
        messenger = vk::raii::DebugUtilsMessengerEXT(instance, vk::DebugUtilsMessengerCreateInfoEXT(
            {}, Severity::eWarning | Severity::eError,
            Type::eGeneral | Type::eValidation | Type::ePerformance, debugCallback));
    }

    if (!window) return;
    VkSurfaceKHR rawSurface;
    if (glfwCreateWindowSurface(*instance, window, nullptr, &rawSurface) != VK_SUCCESS) {
        throw std::runtime_error("failed to create window surface");
    }
    surface = vk::raii::SurfaceKHR(instance, rawSurface);
}

void Renderer::Impl::pickPhysicalDevice() {
    vk::raii::PhysicalDevices devices(instance);
    int bestScore = -1;
    for (vk::raii::PhysicalDevice& candidate : devices) {
        vk::PhysicalDeviceProperties properties = candidate.getProperties();
        if (properties.apiVersion < VK_API_VERSION_1_3) continue;

        bool hasSwapchain = false;
        for (const vk::ExtensionProperties& ext : candidate.enumerateDeviceExtensionProperties()) {
            if (std::strcmp(ext.extensionName, VK_KHR_SWAPCHAIN_EXTENSION_NAME) == 0) hasSwapchain = true;
        }
        if (window && !hasSwapchain) continue;

        auto families = candidate.getQueueFamilyProperties();
        for (uint32_t i = 0; i < families.size(); ++i) {
            vk::QueueFlags needed = vk::QueueFlagBits::eGraphics | vk::QueueFlagBits::eCompute;
            if ((families[i].queueFlags & needed) != needed) continue;
            if (window && !candidate.getSurfaceSupportKHR(i, *surface)) continue;

            // prefer real GPUs over software rasterizers
            int score = properties.deviceType == vk::PhysicalDeviceType::eDiscreteGpu   ? 3
                      : properties.deviceType == vk::PhysicalDeviceType::eIntegratedGpu ? 2
                      : properties.deviceType == vk::PhysicalDeviceType::eCpu          ? 0
                                                                                       : 1;
            if (score > bestScore) {
                bestScore = score;
                physical = std::move(candidate);
                queueFamily = i;
            }
            break;
        }
    }
    if (bestScore < 0) {
        throw std::runtime_error(window ? "no Vulkan 1.3 GPU that can present to the window"
                                        : "no Vulkan 1.3 GPU with graphics and compute");
    }
    std::printf("GPU: %s\n", physical.getProperties().deviceName.data());
}

void Renderer::Impl::createDevice() {
    float priority = 1.0f;
    vk::DeviceQueueCreateInfo queueInfo({}, queueFamily, 1, &priority);
    std::vector<const char*> extensions;
    if (window) {
        extensions.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    } else {
        // To copy each frame straight into the screens' buffers (dma-bufs)
        bool fd = false, dmaBufExt = false;
        for (const vk::ExtensionProperties& ext : physical.enumerateDeviceExtensionProperties()) {
            if (std::strcmp(ext.extensionName, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME) == 0) fd = true;
            if (std::strcmp(ext.extensionName, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME) == 0) dmaBufExt = true;
        }
        dmaBuf = fd && dmaBufExt;
        if (dmaBuf) {
            extensions.push_back(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME);
            extensions.push_back(VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME);
        }
    }

    // Clip distances limit a view to what's seen through one panel
    if (!physical.getFeatures().shaderClipDistance) {
        throw std::runtime_error("the GPU doesn't support clip distances (shaderClipDistance)");
    }
    vk::PhysicalDeviceFeatures features;
    features.shaderClipDistance = VK_TRUE;
    vk::StructureChain<vk::DeviceCreateInfo, vk::PhysicalDeviceVulkan13Features> chain{
        vk::DeviceCreateInfo({}, queueInfo, {}, extensions, &features),
        vk::PhysicalDeviceVulkan13Features()};
    chain.get<vk::PhysicalDeviceVulkan13Features>().dynamicRendering = VK_TRUE;

    device = vk::raii::Device(physical, chain.get<vk::DeviceCreateInfo>());
    queue = vk::raii::Queue(device, queueFamily, 0);

    if (window) {
        std::vector<vk::SurfaceFormatKHR> formats = physical.getSurfaceFormatsKHR(*surface);
        surfaceFormat = formats.front();
        for (const vk::SurfaceFormatKHR& format : formats) {
            if ((format.format == vk::Format::eB8G8R8A8Srgb || format.format == vk::Format::eR8G8B8A8Srgb) &&
                format.colorSpace == vk::ColorSpaceKHR::eSrgbNonlinear) {
                surfaceFormat = format;
                break;
            }
        }
        colorFormat = surfaceFormat.format;
    } else {
        // B G R A bytes, as the screens' XRGB8888 buffers lay them out
        colorFormat = vk::Format::eB8G8R8A8Srgb;
        vk::FormatFeatureFlags needed =
            vk::FormatFeatureFlagBits::eColorAttachment | vk::FormatFeatureFlagBits::eTransferSrc;
        if ((physical.getFormatProperties(colorFormat).optimalTilingFeatures & needed) != needed) {
            throw std::runtime_error("the GPU can't render B8G8R8A8_SRGB");
        }
    }

    for (vk::Format format : {vk::Format::eD32Sfloat, vk::Format::eD16Unorm}) {
        if (physical.getFormatProperties(format).optimalTilingFeatures &
            vk::FormatFeatureFlagBits::eDepthStencilAttachment) {
            depthFormat = format;
            break;
        }
    }
    if (depthFormat == vk::Format::eUndefined) throw std::runtime_error("no depth format");
}

void Renderer::Impl::createSwapchain() {
    int width = 0, height = 0;
    glfwGetFramebufferSize(window, &width, &height);
    while (width == 0 || height == 0) {   // minimized: wait until there's something to draw
        glfwWaitEvents();
        glfwGetFramebufferSize(window, &width, &height);
    }
    device.waitIdle();

    vk::SurfaceCapabilitiesKHR caps = physical.getSurfaceCapabilitiesKHR(*surface);
    if (caps.currentExtent.width != std::numeric_limits<uint32_t>::max()) {
        extent = caps.currentExtent;
    } else {
        extent = vk::Extent2D(
            std::clamp(uint32_t(width), caps.minImageExtent.width, caps.maxImageExtent.width),
            std::clamp(uint32_t(height), caps.minImageExtent.height, caps.maxImageExtent.height));
    }

    uint32_t imageCount = caps.minImageCount + 1;
    if (caps.maxImageCount > 0) imageCount = std::min(imageCount, caps.maxImageCount);

    vk::CompositeAlphaFlagBitsKHR alpha = vk::CompositeAlphaFlagBitsKHR::eOpaque;
    if (!(caps.supportedCompositeAlpha & alpha)) alpha = vk::CompositeAlphaFlagBitsKHR::eInherit;

    vk::SwapchainCreateInfoKHR info(
        {}, *surface, imageCount, surfaceFormat.format, surfaceFormat.colorSpace, extent, 1,
        vk::ImageUsageFlagBits::eColorAttachment, vk::SharingMode::eExclusive, {},
        caps.currentTransform, alpha, vk::PresentModeKHR::eFifo, VK_TRUE, *swapchain);
    swapchain = vk::raii::SwapchainKHR(device, info);

    images.clear();
    for (VkImage image : swapchain.getImages()) images.emplace_back(image);

    imageViews.clear();
    renderFinished.clear();
    for (vk::Image image : images) {
        imageViews.emplace_back(device, vk::ImageViewCreateInfo(
            {}, image, vk::ImageViewType::e2D, surfaceFormat.format, {},
            {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}));
        renderFinished.emplace_back(device, vk::SemaphoreCreateInfo());
    }

    depth = {};
    depth = createImage(extent, depthFormat, vk::ImageUsageFlagBits::eDepthStencilAttachment,
                        vk::ImageAspectFlagBits::eDepth);
}

Image Renderer::Impl::createImage(vk::Extent2D size, vk::Format format, vk::ImageUsageFlags usage,
                                  vk::ImageAspectFlags aspect) {
    Image result;
    result.image = vk::raii::Image(device, vk::ImageCreateInfo(
        {}, vk::ImageType::e2D, format, vk::Extent3D(size, 1), 1, 1,
        vk::SampleCountFlagBits::e1, vk::ImageTiling::eOptimal, usage));
    vk::MemoryRequirements requirements = result.image.getMemoryRequirements();
    result.memory = vk::raii::DeviceMemory(device, vk::MemoryAllocateInfo(
        requirements.size,
        findMemoryType(physical, requirements.memoryTypeBits, vk::MemoryPropertyFlagBits::eDeviceLocal)));
    result.image.bindMemory(*result.memory, 0);
    result.view = vk::raii::ImageView(device, vk::ImageViewCreateInfo(
        {}, *result.image, vk::ImageViewType::e2D, format, {}, {aspect, 0, 1, 0, 1}));
    return result;
}

void Renderer::Impl::createScanouts() {
    vk::Extent2D largest(1, 1);
    for (size_t i = 0; i < scanouts.size(); ++i) {
        Scanout& s = scanouts[i];
        glm::uvec2 size = s.target->size();
        s.extent = vk::Extent2D(size.x, size.y);
        s.pitch = s.target->pitch();
        if (s.pitch % 4 != 0 || s.pitch < 4 * size.x) throw std::runtime_error("screen buffer rows don't fit");
        s.color = createImage(s.extent, colorFormat,
                              vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eTransferSrc,
                              vk::ImageAspectFlagBits::eColor);
        largest = vk::Extent2D(std::max(largest.width, s.extent.width), std::max(largest.height, s.extent.height));

        vk::DeviceSize bytes = vk::DeviceSize(s.pitch) * s.extent.height;
        if (dmaBuf) {
            try {
                for (uint32_t b = 0; b < s.target->bufferCount(); ++b) {
                    int fd = s.target->exportBuffer(b);
                    if (fd < 0) throw std::runtime_error("the screen can't share its buffers");
                    s.buffers.push_back(importBuffer(fd, bytes));
                }
                s.imported = true;
            } catch (const std::exception& e) {
                std::fprintf(stderr, "screen %zu: %s\n", i, e.what());
                s.buffers.clear();
            }
        }
        if (!s.imported) s.buffers.push_back(createBuffer(bytes, vk::BufferUsageFlagBits::eTransferDst));
        std::printf("screen %zu: %ux%u, %s\n", i, s.extent.width, s.extent.height,
                    s.imported ? "GPU writes into the screen's buffers" : "copied by the CPU (slower)");
    }
    depth = createImage(largest, depthFormat, vk::ImageUsageFlagBits::eDepthStencilAttachment,
                        vk::ImageAspectFlagBits::eDepth);
}

Buffer Renderer::Impl::importBuffer(int fd, vk::DeviceSize size) {
#ifdef __linux__
    bool owned = true;   // until Vulkan takes the fd
    try {
        constexpr auto kDmaBuf = vk::ExternalMemoryHandleTypeFlagBits::eDmaBufEXT;
        Buffer b;
        vk::StructureChain<vk::BufferCreateInfo, vk::ExternalMemoryBufferCreateInfo> bufferInfo{
            vk::BufferCreateInfo({}, size, vk::BufferUsageFlagBits::eTransferDst),
            vk::ExternalMemoryBufferCreateInfo(kDmaBuf)};
        b.buffer = vk::raii::Buffer(device, bufferInfo.get<vk::BufferCreateInfo>());
        vk::MemoryRequirements requirements = b.buffer.getMemoryRequirements();
        uint32_t types = requirements.memoryTypeBits & device.getMemoryFdPropertiesKHR(kDmaBuf, fd).memoryTypeBits;
        if (types == 0) throw std::runtime_error("no GPU memory type can use the screen's buffers");

        vk::StructureChain<vk::MemoryAllocateInfo, vk::ImportMemoryFdInfoKHR, vk::MemoryDedicatedAllocateInfo> info{
            vk::MemoryAllocateInfo(requirements.size, uint32_t(std::countr_zero(types))),
            vk::ImportMemoryFdInfoKHR(kDmaBuf, fd),
            vk::MemoryDedicatedAllocateInfo({}, *b.buffer)};
        b.memory = vk::raii::DeviceMemory(device, info.get<vk::MemoryAllocateInfo>());
        owned = false;
        b.buffer.bindMemory(*b.memory, 0);
        return b;
    } catch (...) {
        if (owned) close(fd);
        throw;
    }
#else
    (void)fd;
    (void)size;
    throw std::runtime_error("dma-buf needs Linux");
#endif
}

void Renderer::Impl::createPipelines(const std::filesystem::path& shaderDir) {
    auto loadShader = [&](const char* name) {
        std::vector<uint32_t> code = readSpirv(shaderDir / name);
        return vk::raii::ShaderModule(device, vk::ShaderModuleCreateInfo({}, code));
    };

    // ---- skinning (compute): bones + source vertices -> skinned vertices
    std::array<vk::DescriptorSetLayoutBinding, 3> bindings;
    for (uint32_t i = 0; i < bindings.size(); ++i) {
        bindings[i] = vk::DescriptorSetLayoutBinding(i, vk::DescriptorType::eStorageBuffer, 1,
                                                     vk::ShaderStageFlagBits::eCompute);
    }
    skinSetLayout = vk::raii::DescriptorSetLayout(device, vk::DescriptorSetLayoutCreateInfo({}, bindings));
    vk::PushConstantRange skinPush(vk::ShaderStageFlagBits::eCompute, 0, sizeof(uint32_t));
    skinPipelineLayout = vk::raii::PipelineLayout(
        device, vk::PipelineLayoutCreateInfo({}, *skinSetLayout, skinPush));

    vk::raii::ShaderModule comp = loadShader("skin.comp.spv");
    skinPipeline = vk::raii::Pipeline(device, nullptr, vk::ComputePipelineCreateInfo(
        {}, vk::PipelineShaderStageCreateInfo({}, vk::ShaderStageFlagBits::eCompute, *comp, "main"),
        *skinPipelineLayout));

    // ---- mesh (graphics): skinned vertices -> one view
    vk::PushConstantRange meshPush(vk::ShaderStageFlagBits::eVertex, 0, sizeof(Push));
    meshPipelineLayout = vk::raii::PipelineLayout(device, vk::PipelineLayoutCreateInfo({}, {}, meshPush));

    std::array meshBindings{
        vk::VertexInputBindingDescription(0, sizeof(GpuSkinnedVertex), vk::VertexInputRate::eVertex),
        vk::VertexInputBindingDescription(1, sizeof(glm::vec3), vk::VertexInputRate::eVertex),
    };
    std::array meshAttributes{
        vk::VertexInputAttributeDescription(0, 0, vk::Format::eR32G32B32Sfloat, offsetof(GpuSkinnedVertex, position)),
        vk::VertexInputAttributeDescription(1, 0, vk::Format::eR32G32B32Sfloat, offsetof(GpuSkinnedVertex, normal)),
        vk::VertexInputAttributeDescription(2, 1, vk::Format::eR32G32B32Sfloat, 0),
    };
    meshPipeline = createGraphicsPipeline(shaderDir, "mesh.vert.spv", "mesh.frag.spv",
                                          vk::PipelineVertexInputStateCreateInfo({}, meshBindings, meshAttributes),
                                          vk::PrimitiveTopology::eTriangleList, true);

    // ---- lines (graphics): overlay drawn on top of everything
    vk::VertexInputBindingDescription lineBinding(0, sizeof(LineVertex), vk::VertexInputRate::eVertex);
    std::array lineAttributes{
        vk::VertexInputAttributeDescription(0, 0, vk::Format::eR32G32B32Sfloat, offsetof(LineVertex, position)),
        vk::VertexInputAttributeDescription(1, 0, vk::Format::eR32G32B32Sfloat, offsetof(LineVertex, color)),
    };
    linePipeline = createGraphicsPipeline(shaderDir, "line.vert.spv", "line.frag.spv",
                                          vk::PipelineVertexInputStateCreateInfo({}, lineBinding, lineAttributes),
                                          vk::PrimitiveTopology::eLineList, false);
    sceneLinePipeline = createGraphicsPipeline(shaderDir, "line.vert.spv", "line.frag.spv",
                                               vk::PipelineVertexInputStateCreateInfo({}, lineBinding, lineAttributes),
                                               vk::PrimitiveTopology::eLineList, true);
    overlayTrianglePipeline = createGraphicsPipeline(
        shaderDir, "line.vert.spv", "line.frag.spv",
        vk::PipelineVertexInputStateCreateInfo({}, lineBinding, lineAttributes),
        vk::PrimitiveTopology::eTriangleList, false, /*cull=*/false);

    // ---- text (graphics): overlay glyphs cut from the font atlas
    vk::DescriptorSetLayoutBinding fontBinding(0, vk::DescriptorType::eCombinedImageSampler, 1,
                                               vk::ShaderStageFlagBits::eFragment);
    fontSetLayout = vk::raii::DescriptorSetLayout(device, vk::DescriptorSetLayoutCreateInfo({}, fontBinding));
    textPipelineLayout = vk::raii::PipelineLayout(
        device, vk::PipelineLayoutCreateInfo({}, *fontSetLayout, meshPush));
    vk::VertexInputBindingDescription textBinding(0, sizeof(Renderer::TextVertex), vk::VertexInputRate::eVertex);
    std::array textAttributes{
        vk::VertexInputAttributeDescription(0, 0, vk::Format::eR32G32B32Sfloat, offsetof(Renderer::TextVertex, position)),
        vk::VertexInputAttributeDescription(1, 0, vk::Format::eR32G32Sfloat, offsetof(Renderer::TextVertex, uv)),
        vk::VertexInputAttributeDescription(2, 0, vk::Format::eR32G32B32Sfloat, offsetof(Renderer::TextVertex, color)),
    };
    textPipeline = createGraphicsPipeline(
        shaderDir, "text.vert.spv", "text.frag.spv",
        vk::PipelineVertexInputStateCreateInfo({}, textBinding, textAttributes),
        vk::PrimitiveTopology::eTriangleList, false, /*cull=*/false, *textPipelineLayout, /*blend=*/true);
    picturePipeline = createGraphicsPipeline(
        shaderDir, "text.vert.spv", "picture.frag.spv",
        vk::PipelineVertexInputStateCreateInfo({}, textBinding, textAttributes),
        vk::PrimitiveTopology::eTriangleList, false, /*cull=*/false, *textPipelineLayout);
    fontSampler = vk::raii::Sampler(device, vk::SamplerCreateInfo(
        {}, vk::Filter::eLinear, vk::Filter::eLinear, vk::SamplerMipmapMode::eNearest,
        vk::SamplerAddressMode::eClampToEdge, vk::SamplerAddressMode::eClampToEdge,
        vk::SamplerAddressMode::eClampToEdge));
}

vk::raii::Pipeline Renderer::Impl::createGraphicsPipeline(
    const std::filesystem::path& shaderDir, const char* vertName, const char* fragName,
    const vk::PipelineVertexInputStateCreateInfo& vertexInput, vk::PrimitiveTopology topology, bool depthTest,
    bool cull, vk::PipelineLayout layout, bool blend) {
    std::vector<uint32_t> vertCode = readSpirv(shaderDir / vertName);
    std::vector<uint32_t> fragCode = readSpirv(shaderDir / fragName);
    vk::raii::ShaderModule vert(device, vk::ShaderModuleCreateInfo({}, vertCode));
    vk::raii::ShaderModule frag(device, vk::ShaderModuleCreateInfo({}, fragCode));
    std::array stages{
        vk::PipelineShaderStageCreateInfo({}, vk::ShaderStageFlagBits::eVertex, *vert, "main"),
        vk::PipelineShaderStageCreateInfo({}, vk::ShaderStageFlagBits::eFragment, *frag, "main"),
    };

    vk::PipelineInputAssemblyStateCreateInfo inputAssembly({}, topology);
    vk::PipelineViewportStateCreateInfo viewport({}, 1, nullptr, 1, nullptr);
    // Back faces are culled: models need counter-clockwise front faces
    vk::PipelineRasterizationStateCreateInfo raster(
        {}, VK_FALSE, VK_FALSE, vk::PolygonMode::eFill,
        cull ? vk::CullModeFlagBits::eBack : vk::CullModeFlagBits::eNone,
        vk::FrontFace::eCounterClockwise, VK_FALSE, 0, 0, 0, 1.0f);
    vk::PipelineMultisampleStateCreateInfo multisample({}, vk::SampleCountFlagBits::e1);
    vk::PipelineDepthStencilStateCreateInfo depth({}, depthTest, depthTest, vk::CompareOp::eLess);
    vk::PipelineColorBlendAttachmentState blendAttachment;
    if (blend) {   // straight alpha
        blendAttachment = vk::PipelineColorBlendAttachmentState(
            VK_TRUE, vk::BlendFactor::eSrcAlpha, vk::BlendFactor::eOneMinusSrcAlpha, vk::BlendOp::eAdd,
            vk::BlendFactor::eOne, vk::BlendFactor::eOneMinusSrcAlpha, vk::BlendOp::eAdd);
    }
    blendAttachment.colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                                     vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA;
    vk::PipelineColorBlendStateCreateInfo blendState({}, VK_FALSE, vk::LogicOp::eCopy, blendAttachment);
    std::array dynamicStates{vk::DynamicState::eViewport, vk::DynamicState::eScissor};
    vk::PipelineDynamicStateCreateInfo dynamic({}, dynamicStates);

    vk::StructureChain<vk::GraphicsPipelineCreateInfo, vk::PipelineRenderingCreateInfo> chain{
        vk::GraphicsPipelineCreateInfo({}, stages, &vertexInput, &inputAssembly, nullptr, &viewport,
                                       &raster, &multisample, &depth, &blendState, &dynamic,
                                       layout ? layout : *meshPipelineLayout),
        vk::PipelineRenderingCreateInfo(0, colorFormat, depthFormat)};
    return vk::raii::Pipeline(device, nullptr, chain.get<vk::GraphicsPipelineCreateInfo>());
}

Buffer Renderer::Impl::createBuffer(vk::DeviceSize size, vk::BufferUsageFlags usage, const void* data,
                                    bool hostVisible) {
    Buffer b;
    b.buffer = vk::raii::Buffer(device, vk::BufferCreateInfo({}, size, usage));
    vk::MemoryRequirements requirements = b.buffer.getMemoryRequirements();
    vk::MemoryPropertyFlags properties = hostVisible
        ? vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent
        : vk::MemoryPropertyFlags(vk::MemoryPropertyFlagBits::eDeviceLocal);
    uint32_t type;
    try {   // cached memory is much faster for the CPU to read back
        type = findMemoryType(physical, requirements.memoryTypeBits,
                              hostVisible ? properties | vk::MemoryPropertyFlagBits::eHostCached : properties);
    } catch (const std::runtime_error&) {
        type = findMemoryType(physical, requirements.memoryTypeBits, properties);
    }
    b.memory = vk::raii::DeviceMemory(device, vk::MemoryAllocateInfo(requirements.size, type));
    b.buffer.bindMemory(*b.memory, 0);
    if (hostVisible) {
        b.mapped = b.memory.mapMemory(0, size);
        if (data) std::memcpy(b.mapped, data, size);
    }
    return b;
}

void Renderer::Impl::recordViews(vk::raii::CommandBuffer& cmd, vk::Image image, vk::ImageView imageView,
                                 vk::Extent2D size, std::span<const View> views, uint32_t target,
                                 vk::Buffer overlay) {
    // The image's previous contents (last frame, copied out or presented) aren't needed
    vk::ImageMemoryBarrier toAttachment(
        {}, vk::AccessFlagBits::eColorAttachmentWrite, vk::ImageLayout::eUndefined,
        vk::ImageLayout::eColorAttachmentOptimal, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
        image, {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1});
    vk::ImageMemoryBarrier depthBarrier(
        vk::AccessFlagBits::eDepthStencilAttachmentWrite, vk::AccessFlagBits::eDepthStencilAttachmentWrite,
        vk::ImageLayout::eUndefined, vk::ImageLayout::eDepthAttachmentOptimal,
        VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
        *depth.image, {vk::ImageAspectFlagBits::eDepth, 0, 1, 0, 1});
    cmd.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput | vk::PipelineStageFlagBits::eTransfer,
                        vk::PipelineStageFlagBits::eColorAttachmentOutput, {}, {}, {}, toAttachment);
    cmd.pipelineBarrier(vk::PipelineStageFlagBits::eLateFragmentTests,
                        vk::PipelineStageFlagBits::eEarlyFragmentTests, {}, {}, {}, depthBarrier);

    vk::RenderingAttachmentInfo color(
        imageView, vk::ImageLayout::eColorAttachmentOptimal, {}, {}, {},
        vk::AttachmentLoadOp::eClear, vk::AttachmentStoreOp::eStore,
        vk::ClearColorValue(std::array<float, 4>{0.02f, 0.02f, 0.03f, 1.0f}));
    vk::RenderingAttachmentInfo depthAttachment(
        *depth.view, vk::ImageLayout::eDepthAttachmentOptimal, {}, {}, {},
        vk::AttachmentLoadOp::eClear, vk::AttachmentStoreOp::eDontCare,
        vk::ClearDepthStencilValue(1.0f, 0));
    cmd.beginRendering(vk::RenderingInfo({}, vk::Rect2D({0, 0}, size), 1, 0, color, &depthAttachment));

    // Views don't overlap, so one depth clear serves them all
    auto setView = [&](const View& view) {
        if (view.target != target) return false;
        int x0 = std::clamp(view.rect.x, 0, int(size.width));
        int y0 = std::clamp(view.rect.y, 0, int(size.height));
        int x1 = std::clamp(view.rect.x + view.rect.z, 0, int(size.width));
        int y1 = std::clamp(view.rect.y + view.rect.w, 0, int(size.height));
        if (x1 <= x0 || y1 <= y0) return false;

        // negative height flips Vulkan's y-down clip space to GLM's y-up
        cmd.setViewport(0, vk::Viewport(float(view.rect.x), float(view.rect.y + view.rect.w),
                                        float(view.rect.z), -float(view.rect.w), 0.0f, 1.0f));
        cmd.setScissor(0, vk::Rect2D({x0, y0}, {uint32_t(x1 - x0), uint32_t(y1 - y0)}));
        return true;
    };

    cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, *meshPipeline);
    cmd.bindVertexBuffers(0, {*frames[frameIndex].skinned.buffer, *colors.buffer}, {0, 0});
    cmd.bindIndexBuffer(*indices.buffer, 0, vk::IndexType::eUint32);
    for (const View& view : views) {
        if (!view.mesh || !setView(view)) continue;
        cmd.pushConstants<Push>(*meshPipelineLayout, vk::ShaderStageFlagBits::eVertex, 0,
                                viewPush(view.viewProj * view.model, view.clip, view.viewProj));
        cmd.drawIndexed(indexCount, 1, 0, 0, 0);
    }

    if (sceneLineVertexCount > 0) {
        cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, *sceneLinePipeline);
        cmd.bindVertexBuffers(0, *sceneLines.buffer, {0});
        for (const View& view : views) {
            if (!view.mesh || !setView(view)) continue;
            cmd.pushConstants<Push>(*meshPipelineLayout, vk::ShaderStageFlagBits::eVertex, 0,
                                    viewPush(view.viewProj, view.clip, view.viewProj));
            cmd.draw(sceneLineVertexCount, 1, 0, 0);
        }
    }

    if (lineVertexCount > 0) {
        cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, *linePipeline);
        cmd.bindVertexBuffers(0, *lines.buffer, {0});
        for (const View& view : views) {
            if (!view.lines || !setView(view)) continue;
            cmd.pushConstants<Push>(*meshPipelineLayout, vk::ShaderStageFlagBits::eVertex, 0,
                                    viewPush(view.viewProj, view.clip, view.viewProj));
            cmd.draw(lineVertexCount, 1, 0, 0);
        }
    }

    // 2D overlays last, each over its rectangle (y down)
    for (const OverlayDraw& o : overlayDraws) {
        View area;
        area.rect = o.rect.z > 0 && o.rect.w > 0 ? o.rect : glm::ivec4(0, 0, int(size.width), int(size.height));
        area.target = target;
        if (o.target != target || !setView(area)) continue;
        glm::vec2 space = o.space.x > 0.0f && o.space.y > 0.0f ? o.space : glm::vec2(area.rect.z, area.rect.w);
        glm::mat4 pixels = o.toClip ? *o.toClip : glm::ortho(0.0f, space.x, space.y, 0.0f, -1.0f, 1.0f);
        cmd.bindVertexBuffers(0, overlay, {0});
        cmd.pushConstants<Push>(*meshPipelineLayout, vk::ShaderStageFlagBits::eVertex, 0,
                                viewPush(pixels, o.clip, pixels));
        if (o.triangleVertices > 0) {
            cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, *overlayTrianglePipeline);
            cmd.draw(o.triangleVertices, 1, o.firstTriangle, 0);
        }
        if (o.pictureVertices > 0 && *frames[frameIndex].pictureSet) {
            cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, *picturePipeline);
            cmd.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *textPipelineLayout, 0,
                                   *frames[frameIndex].pictureSet, {});
            cmd.bindVertexBuffers(0, *frames[frameIndex].text.buffer, {0});
            cmd.pushConstants<Push>(*textPipelineLayout, vk::ShaderStageFlagBits::eVertex, 0,
                                    viewPush(pixels, o.clip, pixels));
            cmd.draw(o.pictureVertices, 1, o.firstPicture, 0);
            cmd.bindVertexBuffers(0, overlay, {0});   // back to the shapes' vertices for the lines
        }
        if (o.lineVertices > 0) {
            cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, *linePipeline);
            cmd.draw(o.lineVertices, 1, o.firstLine, 0);
        }
        if (o.textVertices > 0 && *fontSet) {
            cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, *textPipeline);
            cmd.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *textPipelineLayout, 0, *fontSet, {});
            cmd.bindVertexBuffers(0, *frames[frameIndex].text.buffer, {0});
            cmd.pushConstants<Push>(*textPipelineLayout, vk::ShaderStageFlagBits::eVertex, 0,
                                    viewPush(pixels, o.clip, pixels));
            cmd.draw(o.textVertices, 1, o.firstText, 0);
        }
    }
    cmd.endRendering();
}

void Renderer::Impl::recordCommands(Frame& frame, uint32_t imageIndex, std::span<const View> views) {
    vk::raii::CommandBuffer& cmd = frame.cmd;
    cmd.reset();
    cmd.begin(vk::CommandBufferBeginInfo(vk::CommandBufferUsageFlagBits::eOneTimeSubmit));

    // A new overlay picture: its whole image is replaced, so what was there doesn't matter
    if (frame.pictureUpload) {
        vk::ImageSubresourceRange whole(vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1);
        cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTopOfPipe, vk::PipelineStageFlagBits::eTransfer, {}, {},
                            {},
                            vk::ImageMemoryBarrier({}, vk::AccessFlagBits::eTransferWrite,
                                                   vk::ImageLayout::eUndefined, vk::ImageLayout::eTransferDstOptimal,
                                                   VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
                                                   *frame.picture.image, whole));
        cmd.copyBufferToImage(*frame.pictureStaging.buffer, *frame.picture.image,
                              vk::ImageLayout::eTransferDstOptimal,
                              vk::BufferImageCopy(0, 0, 0, {vk::ImageAspectFlagBits::eColor, 0, 0, 1}, {0, 0, 0},
                                                  {frame.pictureSize.x, frame.pictureSize.y, 1}));
        cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eFragmentShader, {},
                            {}, {},
                            vk::ImageMemoryBarrier(vk::AccessFlagBits::eTransferWrite,
                                                   vk::AccessFlagBits::eShaderRead,
                                                   vk::ImageLayout::eTransferDstOptimal,
                                                   vk::ImageLayout::eShaderReadOnlyOptimal, VK_QUEUE_FAMILY_IGNORED,
                                                   VK_QUEUE_FAMILY_IGNORED, *frame.picture.image, whole));
    }

    // Skin every vertex once; all views below share the result
    cmd.bindPipeline(vk::PipelineBindPoint::eCompute, *skinPipeline);
    cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *skinPipelineLayout, 0, *frame.skinDescriptors, {});
    cmd.pushConstants<uint32_t>(*skinPipelineLayout, vk::ShaderStageFlagBits::eCompute, 0, vertexCount);
    cmd.dispatch((vertexCount + 63) / 64, 1, 1);
    vk::MemoryBarrier skinned(vk::AccessFlagBits::eShaderWrite, vk::AccessFlagBits::eVertexAttributeRead);
    cmd.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader, vk::PipelineStageFlagBits::eVertexInput,
                        {}, skinned, {}, {});

    if (window) {
        recordViews(cmd, images[imageIndex], *imageViews[imageIndex], extent, views, 0, *frame.overlay.buffer);
        vk::ImageMemoryBarrier toPresent(
            vk::AccessFlagBits::eColorAttachmentWrite, {}, vk::ImageLayout::eColorAttachmentOptimal,
            vk::ImageLayout::ePresentSrcKHR, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
            images[imageIndex], {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1});
        cmd.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput,
                            vk::PipelineStageFlagBits::eBottomOfPipe, {}, {}, {}, toPresent);
    }

    for (uint32_t i = 0; i < scanouts.size(); ++i) {
        Scanout& s = scanouts[i];
        recordViews(cmd, *s.color.image, *s.color.view, s.extent, views, i, *frame.overlay.buffer);

        // Copy into the screen's buffer: optimal-tiled image -> linear rows
        vk::ImageMemoryBarrier toCopy(
            vk::AccessFlagBits::eColorAttachmentWrite, vk::AccessFlagBits::eTransferRead,
            vk::ImageLayout::eColorAttachmentOptimal, vk::ImageLayout::eTransferSrcOptimal,
            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
            *s.color.image, {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1});
        cmd.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput, vk::PipelineStageFlagBits::eTransfer,
                            {}, {}, {}, toCopy);
        Buffer& destination = s.imported ? s.buffers[s.current] : s.buffers[0];
        vk::BufferImageCopy region(0, s.pitch / 4, 0, {vk::ImageAspectFlagBits::eColor, 0, 0, 1}, {0, 0, 0},
                                   vk::Extent3D(s.extent, 1));
        cmd.copyImageToBuffer(*s.color.image, vk::ImageLayout::eTransferSrcOptimal, *destination.buffer, region);
    }
    if (!scanouts.empty()) {
        // the CPU reads the copies back (when it does the copying) after the fence
        vk::MemoryBarrier toHost(vk::AccessFlagBits::eTransferWrite, vk::AccessFlagBits::eHostRead);
        cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eHost,
                            {}, toHost, {}, {});
    }
    cmd.end();
}

void Renderer::Impl::createResources(const AnimatedModel& model, std::span<const LineVertex> sceneLineVertices,
                                     std::span<const LineVertex> lineVertices) {
    // Split the model's vertices into what skinning needs and what drawing needs
    const auto& vertices = model.vertices();
    const auto& modelIndices = model.indices();
    std::vector<SourceVertex> sourceVertices;
    std::vector<glm::vec3> vertexColors;
    sourceVertices.reserve(vertices.size());
    vertexColors.reserve(vertices.size());
    for (const SkinnedVertex& v : vertices) {
        sourceVertices.push_back({glm::vec4(v.position, 1.0f), glm::vec4(v.normal, 0.0f), v.joints, v.weights});
        vertexColors.push_back(v.color);
    }
    sources = createBuffer(sourceVertices.size() * sizeof(SourceVertex),
                           vk::BufferUsageFlagBits::eStorageBuffer, sourceVertices.data());
    colors = createBuffer(vertexColors.size() * sizeof(glm::vec3),
                          vk::BufferUsageFlagBits::eVertexBuffer, vertexColors.data());
    indices = createBuffer(modelIndices.size() * sizeof(uint32_t),
                           vk::BufferUsageFlagBits::eIndexBuffer, modelIndices.data());
    if (!lineVertices.empty()) {
        lines = createBuffer(lineVertices.size_bytes(), vk::BufferUsageFlagBits::eVertexBuffer, lineVertices.data());
        lineVertexCount = uint32_t(lineVertices.size());
    }
    if (!sceneLineVertices.empty()) {
        sceneLines = createBuffer(sceneLineVertices.size_bytes(), vk::BufferUsageFlagBits::eVertexBuffer,
                                  sceneLineVertices.data());
        sceneLineVertexCount = uint32_t(sceneLineVertices.size());
    }
    vertexCount = uint32_t(vertices.size());
    indexCount = uint32_t(modelIndices.size());
    boneCount = uint32_t(model.boneCount());

    vk::DescriptorPoolSize poolSize(vk::DescriptorType::eStorageBuffer, 3 * kFramesInFlight);
    descriptorPool = vk::raii::DescriptorPool(device, vk::DescriptorPoolCreateInfo(
        vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet, kFramesInFlight, poolSize));
    commandPool = vk::raii::CommandPool(device, vk::CommandPoolCreateInfo(
        vk::CommandPoolCreateFlagBits::eResetCommandBuffer, queueFamily));

    vk::raii::CommandBuffers cmds(device, vk::CommandBufferAllocateInfo(
        *commandPool, vk::CommandBufferLevel::ePrimary, kFramesInFlight));
    std::array<vk::DescriptorSetLayout, kFramesInFlight> layouts;
    layouts.fill(*skinSetLayout);
    vk::raii::DescriptorSets sets(device, vk::DescriptorSetAllocateInfo(*descriptorPool, layouts));

    vk::DeviceSize bonesSize = std::max<vk::DeviceSize>(boneCount, 1) * sizeof(glm::mat4);
    for (uint32_t i = 0; i < kFramesInFlight; ++i) {
        Frame& f = frames[i];
        f.cmd = std::move(cmds[i]);
        f.imageAvailable = vk::raii::Semaphore(device, vk::SemaphoreCreateInfo());
        f.inFlight = vk::raii::Fence(device, vk::FenceCreateInfo(vk::FenceCreateFlagBits::eSignaled));
        f.bones = createBuffer(bonesSize, vk::BufferUsageFlagBits::eStorageBuffer);
        f.skinned = createBuffer(
            vertices.size() * sizeof(GpuSkinnedVertex),
            vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eVertexBuffer,
            nullptr, /*hostVisible=*/false);
        f.skinDescriptors = std::move(sets[i]);

        std::array<vk::DescriptorBufferInfo, 3> buffers{
            vk::DescriptorBufferInfo(*f.bones.buffer, 0, VK_WHOLE_SIZE),
            vk::DescriptorBufferInfo(*sources.buffer, 0, VK_WHOLE_SIZE),
            vk::DescriptorBufferInfo(*f.skinned.buffer, 0, VK_WHOLE_SIZE),
        };
        device.updateDescriptorSets(vk::WriteDescriptorSet(
            *f.skinDescriptors, 0, 0, vk::DescriptorType::eStorageBuffer, {}, buffers), {});
    }
}

Renderer::Renderer(GLFWwindow* window, const AnimatedModel& model, std::span<const LineVertex> sceneLines,
                   std::span<const LineVertex> lines, const std::filesystem::path& shaderDir)
    : impl_(std::make_unique<Impl>()) {
    Impl& r = *impl_;
    r.window = window;
    r.createInstance();
    r.pickPhysicalDevice();
    r.createDevice();
    r.createSwapchain();
    r.createPipelines(shaderDir);
    r.createResources(model, sceneLines, lines);
}

Renderer::Renderer(std::span<ScanoutTarget* const> targets, const AnimatedModel& model,
                   std::span<const LineVertex> sceneLines, std::span<const LineVertex> lines,
                   const std::filesystem::path& shaderDir)
    : impl_(std::make_unique<Impl>()) {
    if (targets.empty()) throw std::runtime_error("no screens to draw on");
    Impl& r = *impl_;
    for (ScanoutTarget* target : targets) r.scanouts.emplace_back().target = target;
    r.createInstance();
    r.pickPhysicalDevice();
    r.createDevice();
    r.createScanouts();
    r.createPipelines(shaderDir);
    r.createResources(model, sceneLines, lines);
}

Renderer::~Renderer() {
    if (impl_ && *impl_->device) impl_->device.waitIdle();
}

glm::uvec2 Renderer::size(uint32_t target) const {
    const Impl& r = *impl_;
    if (r.window || target >= r.scanouts.size()) return {r.extent.width, r.extent.height};
    return {r.scanouts[target].extent.width, r.scanouts[target].extent.height};
}

void Renderer::setFont(uint32_t width, uint32_t height, std::span<const uint8_t> pixels) {
    Impl& r = *impl_;
    if (width == 0 || height == 0 || pixels.size() < size_t(width) * height) {
        throw std::runtime_error("font atlas is smaller than its size");
    }
    r.device.waitIdle();   // the old atlas may still be in use
    r.fontSet = nullptr;
    r.fontPool = nullptr;
    r.font = r.createImage({width, height}, vk::Format::eR8Unorm,
                           vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst,
                           vk::ImageAspectFlagBits::eColor);

    // Through a staging buffer, waited on here: it happens once
    Buffer staging = r.createBuffer(vk::DeviceSize(width) * height, vk::BufferUsageFlagBits::eTransferSrc,
                                    pixels.data());
    vk::raii::CommandBuffers cmds(r.device, vk::CommandBufferAllocateInfo(
        *r.commandPool, vk::CommandBufferLevel::ePrimary, 1));
    vk::raii::CommandBuffer& cmd = cmds[0];
    cmd.begin(vk::CommandBufferBeginInfo(vk::CommandBufferUsageFlagBits::eOneTimeSubmit));
    vk::ImageSubresourceRange whole(vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1);
    cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTopOfPipe, vk::PipelineStageFlagBits::eTransfer, {}, {}, {},
                        vk::ImageMemoryBarrier({}, vk::AccessFlagBits::eTransferWrite, vk::ImageLayout::eUndefined,
                                               vk::ImageLayout::eTransferDstOptimal, VK_QUEUE_FAMILY_IGNORED,
                                               VK_QUEUE_FAMILY_IGNORED, *r.font.image, whole));
    cmd.copyBufferToImage(*staging.buffer, *r.font.image, vk::ImageLayout::eTransferDstOptimal,
                          vk::BufferImageCopy(0, 0, 0, {vk::ImageAspectFlagBits::eColor, 0, 0, 1}, {0, 0, 0},
                                              {width, height, 1}));
    cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eFragmentShader, {}, {},
                        {},
                        vk::ImageMemoryBarrier(vk::AccessFlagBits::eTransferWrite, vk::AccessFlagBits::eShaderRead,
                                               vk::ImageLayout::eTransferDstOptimal,
                                               vk::ImageLayout::eShaderReadOnlyOptimal, VK_QUEUE_FAMILY_IGNORED,
                                               VK_QUEUE_FAMILY_IGNORED, *r.font.image, whole));
    cmd.end();
    vk::CommandBuffer handle = *cmd;
    vk::SubmitInfo submit;
    submit.setCommandBuffers(handle);
    r.queue.submit(submit);
    r.queue.waitIdle();

    vk::DescriptorPoolSize poolSize(vk::DescriptorType::eCombinedImageSampler, 1);
    r.fontPool = vk::raii::DescriptorPool(r.device, vk::DescriptorPoolCreateInfo(
        vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet, 1, poolSize));
    vk::raii::DescriptorSets sets(r.device, vk::DescriptorSetAllocateInfo(*r.fontPool, *r.fontSetLayout));
    r.fontSet = std::move(sets[0]);
    vk::DescriptorImageInfo image(*r.fontSampler, *r.font.view, vk::ImageLayout::eShaderReadOnlyOptimal);
    r.device.updateDescriptorSets(
        vk::WriteDescriptorSet(*r.fontSet, 0, 0, vk::DescriptorType::eCombinedImageSampler, image), {});
}

void Renderer::setPicture(uint32_t width, uint32_t height, std::span<const uint8_t> rgba) {
    Impl& r = *impl_;
    size_t bytes = size_t(width) * height * 4;
    if (rgba.size() < bytes) throw std::runtime_error("picture is smaller than its size");
    r.picturePixels.assign(rgba.begin(), rgba.begin() + std::ptrdiff_t(bytes));
    r.pictureSize = {width, height};
    ++r.pictureVersion;
}

void Renderer::drawFrame(std::span<const View> views, std::span<const glm::mat4> bones,
                         std::span<const Overlay> overlays) {
    Impl& r = *impl_;
    Frame& frame = r.frames[r.frameIndex];
    (void)r.device.waitForFences(*frame.inFlight, VK_TRUE, std::numeric_limits<uint64_t>::max());

    uint32_t imageIndex = 0;
    if (r.window) {
        // Some platforms (Wayland) never report the swapchain out of date on resize
        int width = 0, height = 0;
        glfwGetFramebufferSize(r.window, &width, &height);
        if (uint32_t(width) != r.extent.width || uint32_t(height) != r.extent.height) {
            r.createSwapchain();
            return;
        }

        try {
            auto [result, index] = r.swapchain.acquireNextImage(
                std::numeric_limits<uint64_t>::max(), *frame.imageAvailable);
            imageIndex = index;
        } catch (const vk::OutOfDateKHRError&) {
            r.createSwapchain();
            return;
        }
    }
    for (Scanout& s : r.scanouts) s.current = s.target->acquire();
    r.device.resetFences(*frame.inFlight);

    std::memcpy(frame.bones.mapped, bones.data(),
                std::min<size_t>(bones.size(), r.boneCount) * sizeof(glm::mat4));

    // This frame's overlays, one after another in its overlay buffer (its
    // previous use finished with the fence above, so it can be rewritten or
    // replaced by a bigger one)
    size_t overlayVertices = 0;
    for (const Overlay& o : overlays) overlayVertices += o.triangles.size() + o.lines.size();
    if (overlayVertices > frame.overlayCapacity || !*frame.overlay.buffer) {
        frame.overlayCapacity = std::max<size_t>({overlayVertices, frame.overlayCapacity * 2, 4096});
        frame.overlay = r.createBuffer(frame.overlayCapacity * sizeof(LineVertex),
                                       vk::BufferUsageFlagBits::eVertexBuffer);
    }
    size_t textVertices = 0;
    for (const Overlay& o : overlays) textVertices += o.text.size() + o.picture.size();
    if (textVertices > frame.textCapacity || !*frame.text.buffer) {
        frame.textCapacity = std::max<size_t>({textVertices, frame.textCapacity * 2, 4096});
        frame.text = r.createBuffer(frame.textCapacity * sizeof(TextVertex), vk::BufferUsageFlagBits::eVertexBuffer);
    }
    // This frame's copy of the overlay picture, if it's changed since this frame was last drawn
    frame.pictureUpload = false;
    if (frame.pictureVersion != r.pictureVersion && r.pictureSize.x > 0 && r.pictureSize.y > 0) {
        if (frame.pictureSize != r.pictureSize) {
            frame.pictureSet = nullptr;
            frame.picturePool = nullptr;
            // sRGB like the screens it ends up on, so its colors come out as they went in
            frame.picture = r.createImage({r.pictureSize.x, r.pictureSize.y}, vk::Format::eR8G8B8A8Srgb,
                                          vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst,
                                          vk::ImageAspectFlagBits::eColor);
            frame.pictureStaging = r.createBuffer(vk::DeviceSize(r.pictureSize.x) * r.pictureSize.y * 4,
                                                  vk::BufferUsageFlagBits::eTransferSrc);
            vk::DescriptorPoolSize poolSize(vk::DescriptorType::eCombinedImageSampler, 1);
            frame.picturePool = vk::raii::DescriptorPool(r.device, vk::DescriptorPoolCreateInfo(
                vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet, 1, poolSize));
            vk::raii::DescriptorSets sets(r.device,
                                          vk::DescriptorSetAllocateInfo(*frame.picturePool, *r.fontSetLayout));
            frame.pictureSet = std::move(sets[0]);
            vk::DescriptorImageInfo image(*r.fontSampler, *frame.picture.view,
                                          vk::ImageLayout::eShaderReadOnlyOptimal);
            r.device.updateDescriptorSets(
                vk::WriteDescriptorSet(*frame.pictureSet, 0, 0, vk::DescriptorType::eCombinedImageSampler, image),
                {});
            frame.pictureSize = r.pictureSize;
        }
        std::memcpy(frame.pictureStaging.mapped, r.picturePixels.data(), r.picturePixels.size());
        frame.pictureVersion = r.pictureVersion;
        frame.pictureUpload = true;
    }

    r.overlayDraws.clear();
    auto* out = static_cast<LineVertex*>(frame.overlay.mapped);
    auto* textOut = static_cast<TextVertex*>(frame.text.mapped);
    uint32_t used = 0;
    uint32_t textUsed = 0;
    for (const Overlay& o : overlays) {
        OverlayDraw d{o.target, o.rect, o.space, o.toClip, o.clip, used, uint32_t(o.triangles.size()), 0,
                      uint32_t(o.lines.size()), textUsed, uint32_t(o.text.size()), 0, 0};
        std::copy(o.text.begin(), o.text.end(), textOut + textUsed);
        textUsed += d.textVertices;
        d.firstPicture = textUsed;
        d.pictureVertices = uint32_t(o.picture.size());
        std::copy(o.picture.begin(), o.picture.end(), textOut + textUsed);
        textUsed += d.pictureVertices;
        std::copy(o.triangles.begin(), o.triangles.end(), out + used);
        used += d.triangleVertices;
        d.firstLine = used;
        std::copy(o.lines.begin(), o.lines.end(), out + used);
        used += d.lineVertices;
        r.overlayDraws.push_back(d);
    }
    r.recordCommands(frame, imageIndex, views);

    vk::CommandBuffer cmd = *frame.cmd;
    if (r.window) {
        vk::PipelineStageFlags waitStage = vk::PipelineStageFlagBits::eColorAttachmentOutput;
        vk::Semaphore signal = *r.renderFinished[imageIndex];
        vk::Semaphore wait = *frame.imageAvailable;
        r.queue.submit(vk::SubmitInfo(wait, waitStage, cmd, signal), *frame.inFlight);

        vk::SwapchainKHR swapchain = *r.swapchain;
        try {
            vk::Result result = r.queue.presentKHR(vk::PresentInfoKHR(signal, swapchain, imageIndex));
            if (result == vk::Result::eSuboptimalKHR) r.createSwapchain();
        } catch (const vk::OutOfDateKHRError&) {
            r.createSwapchain();
        }
    } else {
        vk::SubmitInfo submit;
        submit.setCommandBuffers(cmd);
        r.queue.submit(submit, *frame.inFlight);

        // A screen shows whatever is in its buffer, so the frame has to be finished first
        (void)r.device.waitForFences(*frame.inFlight, VK_TRUE, std::numeric_limits<uint64_t>::max());
        for (Scanout& s : r.scanouts) {
            if (!s.imported) {
                std::memcpy(s.target->mapBuffer(s.current), s.buffers[0].mapped,
                            size_t(s.pitch) * s.extent.height);
            }
            s.target->present(s.current);
        }
    }

    r.frameIndex = (r.frameIndex + 1) % kFramesInFlight;
}
