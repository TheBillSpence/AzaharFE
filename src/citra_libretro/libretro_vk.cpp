// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#include <algorithm>
#include <cstring>
#include <iterator>
#include <limits>
#include <memory>
#include <stdexcept>
#include <vector>
#include <boost/container/static_vector.hpp>
#include <fmt/format.h>

#include "citra_libretro/environment.h"
#include "citra_libretro/libretro_vk.h"
#include "common/assert.h"
#if defined(IOS) && defined(AZAHAR_IOS_MOLTENVK_BRIDGE)
#include "citra_libretro/ios_moltenvk_bridge.h"
#endif
#include "common/logging/log.h"
#include "common/settings.h"
#include "core/frontend/emu_window.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#ifdef IOS
#include "citra_libretro/ios_flight_recorder.h"
#include "citra_libretro/ios_perf_profile.h"
#include "video_core/renderer_vulkan/ios_gpu_health.h"
#include "video_core/renderer_vulkan/ios_shader_trace.h"
#endif

#include <vk_mem_alloc.h>
#if defined(IOS) && defined(__APPLE__) && defined(AZAHAR_IOS_MOLTENVK_BRIDGE)
#include <vulkan/vulkan_metal.h>
#endif

#if defined(IOS) && defined(__APPLE__) && defined(AZAHAR_IOS_MOLTENVK_BRIDGE)
extern "C" bool azahar_ios_vk_gpu_status(std::uint64_t* values, std::size_t count) {
    return Vulkan::IOSGPU::Snapshot(values, count);
}

extern "C" bool azahar_ios_vk_shader_status(unsigned* values, std::size_t count) {
    return Vulkan::IOSShaderTrace::Snapshot(values, count);
}

extern "C" bool azahar_ios_vk_wait_dispatched(void* scheduler, unsigned timeout_ms) {
    return static_cast<Vulkan::Scheduler*>(scheduler)->WaitDispatchedWorkFor(
        std::chrono::milliseconds(timeout_ms));
}

extern "C" bool azahar_ios_vk_can_combine(void* scheduler) {
    auto* worker = static_cast<Vulkan::Scheduler*>(scheduler);
    return static_cast<Vulkan::MasterSemaphoreLibRetro*>(worker->GetMasterSemaphore())
        ->HasTimeline();
}

extern "C" void azahar_ios_vk_flush_render(void* scheduler) {
    static_cast<Vulkan::Scheduler*>(scheduler)->Flush();
}

extern "C" void azahar_ios_vk_schedule_combined(void* scheduler, void* blit, void* acquired,
                                                void* ready, void* fence,
                                                void (*complete)(void*, void*, bool), void* slot,
                                                void* next) {
    auto* worker = static_cast<Vulkan::Scheduler*>(scheduler);
    auto* master = static_cast<Vulkan::MasterSemaphoreLibRetro*>(worker->GetMasterSemaphore());
    worker->FlushWithSubmit([=](vk::CommandBuffer render, u64 tick) {
        const bool success = master->SubmitCombined(
            render, static_cast<VkCommandBuffer>(blit), static_cast<VkSemaphore>(acquired),
            static_cast<VkSemaphore>(ready), static_cast<VkFence>(fence), tick);
        complete(slot, next, success);
        if (!success) {
            Vulkan::IOSGPU::FailAndPark(Vulkan::IOSGPU::Failure::QueueSubmit, tick);
        }
    });
}

extern "C" void azahar_ios_vk_schedule_present(void* scheduler,
                                               void (*callback)(void*, void*, unsigned), void* slot,
                                               void* next, unsigned index) {
    auto* worker = static_cast<Vulkan::Scheduler*>(scheduler);
    worker->Record(
        [callback, slot, next, index](vk::CommandBuffer) { callback(slot, next, index); });
    worker->DispatchWork();
}
#endif

static const struct retro_hw_render_interface_vulkan* vulkan_intf;
static VkDevice negotiated_device = VK_NULL_HANDLE;
static std::vector<std::string> negotiated_extensions;
static bool negotiated_float16 = false;
#if defined(IOS) && defined(__APPLE__) && defined(AZAHAR_IOS_MOLTENVK_BRIDGE)
extern "C" bool azahar_ios_vk_can_export() {
    return std::find(negotiated_extensions.begin(), negotiated_extensions.end(),
                     VK_EXT_METAL_OBJECTS_EXTENSION_NAME) != negotiated_extensions.end();
}
#endif

namespace LibRetro {

const VkApplicationInfo* GetVulkanApplicationInfo() {
    static VkApplicationInfo app_info{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app_info.pApplicationName = "Azahar";
    app_info.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
    app_info.pEngineName = "Azahar";
    app_info.engineVersion = VK_MAKE_VERSION(1, 0, 0);
    // Request Vulkan 1.1 for better compatibility (especially on Android)
    // Extensions can be used for features beyond 1.1
    app_info.apiVersion = VK_API_VERSION_1_1;
    return &app_info;
}

bool AddExtensionIfAvailable(std::vector<const char*>& enabled_exts,
                             const std::vector<VkExtensionProperties>& available_exts,
                             const char* ext_name) {
    // Check if already in the list
    for (const char* ext : enabled_exts) {
        if (ext && !strcmp(ext, ext_name)) {
            return true;
        }
    }

    // Check if available
    for (const auto& ext : available_exts) {
        if (!strcmp(ext.extensionName, ext_name)) {
            enabled_exts.push_back(ext_name);
            LOG_INFO(Render_Vulkan, "Enabling Vulkan extension: {}", ext_name);
            return true;
        }
    }

    LOG_DEBUG(Render_Vulkan, "Vulkan extension {} not available", ext_name);
    return false;
}

bool CreateVulkanDevice(struct retro_vulkan_context* context, VkInstance instance,
                        VkPhysicalDevice gpu, VkSurfaceKHR surface,
                        PFN_vkGetInstanceProcAddr get_instance_proc_addr,
                        const char** required_device_extensions,
                        unsigned num_required_device_extensions,
                        const char** required_device_layers, unsigned num_required_device_layers,
                        const VkPhysicalDeviceFeatures* required_features) {

    LOG_INFO(Render_Vulkan, "CreateDevice callback invoked - negotiating Vulkan device creation");

    // Get available extensions for this physical device
    uint32_t ext_count = 0;
    PFN_vkEnumerateDeviceExtensionProperties vkEnumerateDeviceExtensionProperties =
        (PFN_vkEnumerateDeviceExtensionProperties)get_instance_proc_addr(
            instance, "vkEnumerateDeviceExtensionProperties");

    vkEnumerateDeviceExtensionProperties(gpu, nullptr, &ext_count, nullptr);
    std::vector<VkExtensionProperties> available_exts(ext_count);
    if (ext_count > 0) {
        vkEnumerateDeviceExtensionProperties(gpu, nullptr, &ext_count, available_exts.data());
    }

    // Start with frontend's required extensions
    std::vector<const char*> enabled_exts;
    enabled_exts.reserve(num_required_device_extensions + 10);
    for (unsigned i = 0; i < num_required_device_extensions; i++) {
        if (required_device_extensions[i]) {
            enabled_exts.push_back(required_device_extensions[i]);
        }
    }

    // Add extensions we want (if available)
    if (surface &&
        !AddExtensionIfAvailable(enabled_exts, available_exts, VK_KHR_SWAPCHAIN_EXTENSION_NAME))
        return false;
#if defined(IOS) && defined(__APPLE__) && defined(AZAHAR_IOS_MOLTENVK_BRIDGE)
    AddExtensionIfAvailable(enabled_exts, available_exts, VK_EXT_METAL_OBJECTS_EXTENSION_NAME);
#endif
    AddExtensionIfAvailable(enabled_exts, available_exts, VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME);
    AddExtensionIfAvailable(enabled_exts, available_exts,
                            VK_EXT_SHADER_STENCIL_EXPORT_EXTENSION_NAME);
    AddExtensionIfAvailable(enabled_exts, available_exts,
                            VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);
    AddExtensionIfAvailable(enabled_exts, available_exts, VK_EXT_TOOLING_INFO_EXTENSION_NAME);
    const bool portable = AddExtensionIfAvailable(enabled_exts, available_exts,
                                                  VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME);
    const bool has_custom_border_color = AddExtensionIfAvailable(
        enabled_exts, available_exts, VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
#if defined(IOS) && defined(__APPLE__) && defined(AZAHAR_IOS_MOLTENVK_BRIDGE)
    const bool has_timeline = AddExtensionIfAvailable(enabled_exts, available_exts,
                                                      VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME);
#else
    const bool has_timeline = false;
#endif

    const bool has_dynamic_state = AddExtensionIfAvailable(
        enabled_exts, available_exts, VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME);
    const bool has_dynamic_state3 = AddExtensionIfAvailable(
        enabled_exts, available_exts, VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME);
    const bool has_dynamic_vertex = AddExtensionIfAvailable(
        enabled_exts, available_exts, VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME);
#if defined(IOS) && defined(AZAHAR_IOS_MOLTENVK_BRIDGE)
    const bool has_float16 = AddExtensionIfAvailable(enabled_exts, available_exts,
                                                     VK_KHR_SHADER_FLOAT16_INT8_EXTENSION_NAME);
#else
    const bool has_float16 = false;
#endif

    auto get_features = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(
        get_instance_proc_addr(instance, "vkGetPhysicalDeviceFeatures2"));
    if (!get_features)
        return false;
    VkPhysicalDeviceFeatures2 enabled_features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    VkPhysicalDevicePortabilitySubsetFeaturesKHR portability{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PORTABILITY_SUBSET_FEATURES_KHR};
    VkPhysicalDeviceCustomBorderColorFeaturesEXT border{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT};
    if (portable)
        enabled_features.pNext = &portability;
    if (has_custom_border_color) {
        border.pNext = enabled_features.pNext;
        enabled_features.pNext = &border;
    }
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT dynamic_state{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT};
    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT dynamic_state3{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT};
    VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT dynamic_vertex{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT};
    VkPhysicalDeviceShaderFloat16Int8FeaturesKHR float16_features{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES_KHR};
    auto chain_optional = [&](auto& feature, bool supported) {
        if (supported) {
            feature.pNext = enabled_features.pNext;
            enabled_features.pNext = &feature;
        }
    };
    void* const base_features = enabled_features.pNext;
    chain_optional(dynamic_state, has_dynamic_state);
    chain_optional(dynamic_state3, has_dynamic_state3);
    chain_optional(dynamic_vertex, has_dynamic_vertex);
    chain_optional(float16_features, has_float16);
    VkPhysicalDeviceTimelineSemaphoreFeaturesKHR timeline_features{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES_KHR};
    if (has_timeline) {
        timeline_features.pNext = enabled_features.pNext;
        enabled_features.pNext = &timeline_features;
    }
    get_features(gpu, &enabled_features);
    const VkPhysicalDeviceExtendedDynamicState3FeaturesEXT requested_dynamic_state3{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT,
        .pNext = dynamic_state3.pNext,
        .extendedDynamicState3ColorBlendEquation =
            dynamic_state3.extendedDynamicState3ColorBlendEquation,
        .extendedDynamicState3ColorWriteMask = dynamic_state3.extendedDynamicState3ColorWriteMask,
    };
    dynamic_state3 = requested_dynamic_state3;
    float16_features.shaderInt8 = VK_FALSE;
    if (required_features) {
        VkBool32 required[sizeof(VkPhysicalDeviceFeatures) / sizeof(VkBool32)];
        VkBool32 supported[sizeof(required) / sizeof(VkBool32)];
        std::memcpy(required, required_features, sizeof(required));
        std::memcpy(supported, &enabled_features.features, sizeof(supported));
        for (std::size_t i = 0; i < std::size(required); ++i) {
            if (required[i] && !supported[i])
                return false;
        }
    }

    // Find queue family with graphics support
    PFN_vkGetPhysicalDeviceQueueFamilyProperties vkGetPhysicalDeviceQueueFamilyProperties =
        (PFN_vkGetPhysicalDeviceQueueFamilyProperties)get_instance_proc_addr(
            instance, "vkGetPhysicalDeviceQueueFamilyProperties");

    uint32_t queue_family_count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(gpu, &queue_family_count, nullptr);
    std::vector<VkQueueFamilyProperties> queue_families(queue_family_count);
    vkGetPhysicalDeviceQueueFamilyProperties(gpu, &queue_family_count, queue_families.data());

    auto surface_support = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfaceSupportKHR>(
        get_instance_proc_addr(instance, "vkGetPhysicalDeviceSurfaceSupportKHR"));
    uint32_t graphics_queue_family = VK_QUEUE_FAMILY_IGNORED;
    for (uint32_t i = 0; i < queue_family_count; i++) {
        if (surface) {
            VkBool32 supported = VK_FALSE;
            if (!surface_support || surface_support(gpu, i, surface, &supported) != VK_SUCCESS ||
                !supported)
                continue;
        }
        if (queue_families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
            graphics_queue_family = i;
            break;
        }
    }

    if (graphics_queue_family == VK_QUEUE_FAMILY_IGNORED) {
        LOG_CRITICAL(Render_Vulkan, "No graphics queue family found!");
        return false;
    }

    // Create device
    const float queue_priorities[] = {1.0f, 1.0f};
    VkDeviceQueueCreateInfo queue_info{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    queue_info.queueFamilyIndex = graphics_queue_family;
    queue_info.queueCount = 1;
#if defined(IOS) && defined(AZAHAR_IOS_MOLTENVK_BRIDGE)
    if (surface && queue_families[graphics_queue_family].queueCount >= 2)
        queue_info.queueCount = 2;
#endif
    queue_info.pQueuePriorities = queue_priorities;

    VkDeviceCreateInfo device_info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    device_info.queueCreateInfoCount = 1;
    device_info.pQueueCreateInfos = &queue_info;
    device_info.enabledExtensionCount = static_cast<uint32_t>(enabled_exts.size());
    device_info.ppEnabledExtensionNames = enabled_exts.data();
    device_info.enabledLayerCount = num_required_device_layers;
    device_info.ppEnabledLayerNames = required_device_layers;
    device_info.pNext = &enabled_features;

    PFN_vkCreateDevice vkCreateDevice =
        (PFN_vkCreateDevice)get_instance_proc_addr(instance, "vkCreateDevice");

    VkDevice device = VK_NULL_HANDLE;
    VkResult result = vkCreateDevice(gpu, &device_info, nullptr, &device);
    if (result != VK_SUCCESS && queue_info.queueCount == 2) {
        queue_info.queueCount = 1;
        device = VK_NULL_HANDLE;
        result = vkCreateDevice(gpu, &device_info, nullptr, &device);
    }
    if (result != VK_SUCCESS && has_timeline) {
        // Some MoltenVK versions advertise timeline support but reject creation.
        // Retry with the original feature chain and fence-based tracking.
        enabled_features.pNext = timeline_features.pNext;
        timeline_features.timelineSemaphore = VK_FALSE;
        std::erase_if(enabled_exts, [](const char* extension) {
            return !strcmp(extension, VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME);
        });
        device_info.enabledExtensionCount = static_cast<uint32_t>(enabled_exts.size());
        device_info.ppEnabledExtensionNames = enabled_exts.data();
        device = VK_NULL_HANDLE;
        result = vkCreateDevice(gpu, &device_info, nullptr, &device);
    }
    if (result != VK_SUCCESS &&
        (has_dynamic_state || has_dynamic_state3 || has_dynamic_vertex || has_float16)) {
        enabled_features.pNext = base_features;
        timeline_features.timelineSemaphore = VK_FALSE;
        dynamic_state.extendedDynamicState = VK_FALSE;
        dynamic_state3.extendedDynamicState3ColorBlendEquation = VK_FALSE;
        dynamic_state3.extendedDynamicState3ColorWriteMask = VK_FALSE;
        dynamic_vertex.vertexInputDynamicState = VK_FALSE;
        float16_features.shaderFloat16 = VK_FALSE;
        std::erase_if(enabled_exts, [&](const char* extension) {
            for (unsigned i = 0; i < num_required_device_extensions; ++i) {
                if (required_device_extensions[i] &&
                    !strcmp(extension, required_device_extensions[i]))
                    return false;
            }
            return !strcmp(extension, VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME) ||
                   !strcmp(extension, VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME) ||
                   !strcmp(extension, VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME) ||
                   !strcmp(extension, VK_KHR_SHADER_FLOAT16_INT8_EXTENSION_NAME) ||
                   !strcmp(extension, VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME);
        });
        device_info.enabledExtensionCount = static_cast<uint32_t>(enabled_exts.size());
        device_info.ppEnabledExtensionNames = enabled_exts.data();
        device = VK_NULL_HANDLE;
        result = vkCreateDevice(gpu, &device_info, nullptr, &device);
    }
    if (result != VK_SUCCESS) {
        LOG_CRITICAL(Render_Vulkan, "vkCreateDevice failed: {}", static_cast<int>(result));
        return false;
    }

    // Only advertise optional features whose structures were supplied at device creation.
    negotiated_extensions.clear();
    for (const char* name : enabled_exts) {
        if (!strcmp(name, VK_KHR_SWAPCHAIN_EXTENSION_NAME) ||
            !strcmp(name, "VK_EXT_metal_objects") ||
            !strcmp(name, VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME) ||
            !strcmp(name, VK_EXT_SHADER_STENCIL_EXPORT_EXTENSION_NAME) ||
            !strcmp(name, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME) ||
            !strcmp(name, VK_EXT_TOOLING_INFO_EXTENSION_NAME) ||
            !strcmp(name, VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME) ||
            (!strcmp(name, VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME) &&
             timeline_features.timelineSemaphore) ||
            (!strcmp(name, VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME) &&
             border.customBorderColors && border.customBorderColorWithoutFormat) ||
            (!strcmp(name, VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME) &&
             dynamic_state.extendedDynamicState) ||
            (!strcmp(name, VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME) &&
             (dynamic_state3.extendedDynamicState3ColorBlendEquation ||
              dynamic_state3.extendedDynamicState3ColorWriteMask)) ||
            (!strcmp(name, VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME) &&
             dynamic_vertex.vertexInputDynamicState)) {
            negotiated_extensions.emplace_back(name);
        }
    }
    negotiated_device = device;
    negotiated_float16 = has_float16 && float16_features.shaderFloat16;

    // Get the queue
    PFN_vkGetDeviceQueue vkGetDeviceQueue =
        (PFN_vkGetDeviceQueue)get_instance_proc_addr(instance, "vkGetDeviceQueue");

    VkQueue queue = VK_NULL_HANDLE;
    vkGetDeviceQueue(device, graphics_queue_family, 0, &queue);

    // Fill in the context for the frontend
    context->gpu = gpu;
    context->device = device;
    context->queue = queue;
    context->queue_family_index = graphics_queue_family;
    context->presentation_queue = queue;
    if (queue_info.queueCount == 2)
        vkGetDeviceQueue(device, graphics_queue_family, 1, &context->presentation_queue);
    context->presentation_queue_family_index = graphics_queue_family;

    LOG_INFO(Render_Vulkan,
             "Vulkan device created successfully via negotiation interface (GPU: {}, Queue "
             "Family: {})",
             static_cast<void*>(gpu), graphics_queue_family);

    return true;
}

void VulkanResetContext() {
    LibRetro::GetHWRenderInterface((void**)&vulkan_intf);

    // Initialize dispatcher with LibRetro's function pointers
    VULKAN_HPP_DEFAULT_DISPATCHER.init(vulkan_intf->get_instance_proc_addr);

    vk::Instance vk_instance{vulkan_intf->instance};
    VULKAN_HPP_DEFAULT_DISPATCHER.init(vk_instance);
}

} // namespace LibRetro

namespace Vulkan {

std::shared_ptr<Common::DynamicLibrary> OpenLibrary(
    [[maybe_unused]] Frontend::GraphicsContext* context) {
    // the frontend takes care of this, we'll get the instance later
    return std::make_shared<Common::DynamicLibrary>();
}

vk::SurfaceKHR CreateSurface(vk::Instance instance, const Frontend::EmuWindow& emu_window) {
    // LibRetro cores don't use surfaces - we render to our own output texture
    // This function should not be called in LibRetro mode
    LOG_WARNING(Render_Vulkan, "CreateSurface called in LibRetro mode - this should not happen");
    return VK_NULL_HANDLE;
}

vk::UniqueInstance CreateInstance([[maybe_unused]] const Common::DynamicLibrary& library,
                                  [[maybe_unused]] Frontend::WindowSystemType window_type,
                                  [[maybe_unused]] bool enable_validation,
                                  [[maybe_unused]] bool dump_command_buffers) {
    // LibRetro cores don't create instances - frontend handles this
    LOG_WARNING(Render_Vulkan, "CreateInstance called in LibRetro mode - this should not happen");
    return vk::UniqueInstance{};
}

DebugCallback CreateDebugCallback(vk::Instance instance, bool& debug_utils_supported) {
    // LibRetro handles debugging, return empty callback
    debug_utils_supported = false;
    return {};
}

LibRetroVKInstance::LibRetroVKInstance(Frontend::EmuWindow& window,
                                       [[maybe_unused]] u32 physical_device_index)
    : Instance(Instance::NoInit{}) {
    // Ensure LibRetro interface is available
    if (!vulkan_intf) {
        LOG_CRITICAL(Render_Vulkan, "LibRetro Vulkan interface not initialized!");
        throw std::runtime_error("LibRetro Vulkan interface not available");
    }

    // Initialize basic Vulkan objects from LibRetro
    physical_device = vulkan_intf->gpu;
    if (!physical_device) {
        LOG_CRITICAL(Render_Vulkan, "LibRetro provided invalid physical device!");
        throw std::runtime_error("Invalid physical device from LibRetro");
    }

    // Get device properties and features
    properties = physical_device.getProperties();

    if (negotiated_device == vulkan_intf->device) {
        available_extensions = negotiated_extensions;
    } else {
        for (const auto& extension : physical_device.enumerateDeviceExtensionProperties()) {
            available_extensions.emplace_back(extension.extensionName.data());
        }
    }

    // Get queues from LibRetro
    graphics_queue = vulkan_intf->queue;
    queue_family_index = vulkan_intf->queue_index;
    present_queue = graphics_queue; // Same queue for LibRetro

    if (!graphics_queue) {
        LOG_CRITICAL(Render_Vulkan, "LibRetro provided invalid graphics queue!");
        throw std::runtime_error("Invalid graphics queue from LibRetro");
    }

    // Initialize Vulkan HPP dispatcher with LibRetro's device
    VULKAN_HPP_DEFAULT_DISPATCHER.init(vk::Device{vulkan_intf->device});

    // Now run device capability detection with dispatcher initialized
    CreateDevice();
    if (negotiated_device == vulkan_intf->device) {
        // The negotiated Vulkan 1.1 device does not enable shaderOutputLayer.
        layered_rendering_supported = false;
        shader_float16 = negotiated_float16;
    } else {
        // External frontends may not enable every advertised extension.
        extended_dynamic_state = false;
        dynamic_blend_equation = false;
        dynamic_color_write_mask = false;
        vertex_input_dynamic_state = false;
    }

    // LibRetro-specific: Validate function pointers are actually available
    // LibRetro's device may not have loaded all extension functions even if extensions are
    // available
    if (extended_dynamic_state) {
        if (!VULKAN_HPP_DEFAULT_DISPATCHER.vkCmdSetCullModeEXT ||
            !VULKAN_HPP_DEFAULT_DISPATCHER.vkCmdSetDepthTestEnableEXT ||
            !VULKAN_HPP_DEFAULT_DISPATCHER.vkCmdSetDepthWriteEnableEXT ||
            !VULKAN_HPP_DEFAULT_DISPATCHER.vkCmdSetFrontFaceEXT ||
            !VULKAN_HPP_DEFAULT_DISPATCHER.vkCmdSetDepthCompareOpEXT ||
            !VULKAN_HPP_DEFAULT_DISPATCHER.vkCmdSetPrimitiveTopologyEXT ||
            !VULKAN_HPP_DEFAULT_DISPATCHER.vkCmdSetStencilTestEnableEXT ||
            !VULKAN_HPP_DEFAULT_DISPATCHER.vkCmdSetStencilOpEXT) {
            LOG_WARNING(Render_Vulkan, "Extended dynamic state function pointers not available in "
                                       "LibRetro context, disabling");
            extended_dynamic_state = false;
        }
    }

    dynamic_blend_equation &=
        VULKAN_HPP_DEFAULT_DISPATCHER.vkCmdSetColorBlendEquationEXT != nullptr;
    dynamic_color_write_mask &= VULKAN_HPP_DEFAULT_DISPATCHER.vkCmdSetColorWriteMaskEXT != nullptr;
    vertex_input_dynamic_state &= VULKAN_HPP_DEFAULT_DISPATCHER.vkCmdSetVertexInputEXT != nullptr;
    LOG_INFO(Render_Vulkan, "Negotiated dynamic states: EDS1={} blend={} mask={} vertex={}",
             extended_dynamic_state, dynamic_blend_equation, dynamic_color_write_mask,
             vertex_input_dynamic_state);

    if (timeline_semaphores) {
        if (!VULKAN_HPP_DEFAULT_DISPATCHER.vkGetSemaphoreCounterValueKHR ||
            !VULKAN_HPP_DEFAULT_DISPATCHER.vkWaitSemaphoresKHR) {
            LOG_WARNING(Render_Vulkan, "Timeline semaphore function pointers not available in "
                                       "LibRetro context, disabling");
            timeline_semaphores = false;
        }
    }

    // Initialize subsystems
    CreateAllocator();
    CreateFormatTable();
    CollectToolingInfo();
    CreateCustomFormatTable();
    CreateAttribTable();

    LOG_INFO(Render_Vulkan, "LibRetro Vulkan Instance initialized successfully");
    LOG_INFO(Render_Vulkan, "Device: {} ({})", properties.deviceName.data(), GetVendorName());
    LOG_INFO(Render_Vulkan, "Driver: {}", GetDriverVersionName());
}

vk::Instance LibRetroVKInstance::GetInstance() const {
    return vk::Instance{vulkan_intf->instance};
}

vk::Device LibRetroVKInstance::GetDevice() const {
    return vk::Device{vulkan_intf->device};
}

// ============================================================================
// PresentWindow Implementation (LibRetro version)
// ============================================================================

PresentWindow::PresentWindow(Frontend::EmuWindow& emu_window_, const Instance& instance_,
                             Scheduler& scheduler_, [[maybe_unused]] bool low_refresh_rate)
    : emu_window{emu_window_}, instance{instance_}, scheduler{scheduler_},
      graphics_queue{instance.GetGraphicsQueue()} {
    const vk::Device device = instance.GetDevice();

    LOG_INFO(Render_Vulkan, "Initializing LibRetro PresentWindow");

    // Create command pool for frame operations
    const vk::CommandPoolCreateInfo pool_info = {
        .flags = vk::CommandPoolCreateFlagBits::eResetCommandBuffer |
                 vk::CommandPoolCreateFlagBits::eTransient,
        .queueFamilyIndex = instance.GetGraphicsQueueFamilyIndex(),
    };
    command_pool = device.createCommandPool(pool_info);

    // Create render pass for LibRetro output
    present_renderpass = CreateRenderpass();

    // Start with initial dimensions from layout
    const auto& layout = emu_window.GetFramebufferLayout();
    CreateOutputTexture(layout.width, layout.height);
    CreateFrameResources();

    LOG_INFO(Render_Vulkan, "LibRetro PresentWindow initialized with {}x{}", layout.width,
             layout.height);
}

PresentWindow::~PresentWindow() {
    const vk::Device device = instance.GetDevice();

    LOG_DEBUG(Render_Vulkan, "Destroying LibRetro PresentWindow");

    // Wait for any pending operations
    WaitPresent();
    device.waitIdle();

    // Destroy frame resources
    DestroyFrameResources();

    // Destroy output texture
    DestroyOutputTexture();

    // Destroy Vulkan objects
    if (command_pool) {
        device.destroyCommandPool(command_pool);
    }
    if (present_renderpass) {
        device.destroyRenderPass(present_renderpass);
    }
}

void PresentWindow::CreateOutputTexture(u32 width, u32 height) {
    if (width == 0 || height == 0) {
        LOG_ERROR(Render_Vulkan, "Invalid output texture dimensions: {}x{}", width, height);
        return;
    }

    // Destroy existing texture if dimensions changed
    if (output_image && (output_width != width || output_height != height)) {
        DestroyOutputTexture();
    }

    // Skip if already created with correct dimensions
    if (output_image && output_width == width && output_height == height) {
        return;
    }

    output_width = width;
    output_height = height;
    AllocateOutputTexture(width, height, output_image, output_image_view, output_allocation,
                          output_view_create_info);
}

void PresentWindow::AllocateOutputTexture(u32 width, u32 height, vk::Image& image,
                                          vk::ImageView& view, VmaAllocation& allocation,
                                          vk::ImageViewCreateInfo& view_info) {
    const vk::Device device = instance.GetDevice();
    // Create output image with LibRetro requirements
    vk::ImageCreateInfo image_info = {
        .imageType = vk::ImageType::e2D,
        .format = output_format,
        .extent = {width, height, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eColorAttachment | // For rendering
                 vk::ImageUsageFlagBits::eTransferSrc |     // Required by LibRetro
                 vk::ImageUsageFlagBits::eSampled |         // Required by LibRetro
                 vk::ImageUsageFlagBits::eTransferDst,      // For clearing
        .sharingMode = vk::SharingMode::eExclusive,
        .initialLayout = vk::ImageLayout::eUndefined,
    };

#if defined(IOS) && defined(__APPLE__) && defined(AZAHAR_IOS_MOLTENVK_BRIDGE)
    VkExportMetalObjectCreateInfoEXT export_info{
        VK_STRUCTURE_TYPE_EXPORT_METAL_OBJECT_CREATE_INFO_EXT};
    if (azahar_ios_vk_output_count() > 2) {
        export_info.exportObjectType = VK_EXPORT_METAL_OBJECT_TYPE_METAL_TEXTURE_BIT_EXT;
        image_info.pNext = &export_info;
    }
#endif
    // Create image with VMA - using budget-aware allocation like standalone version
    VmaAllocationCreateInfo alloc_info = {};
    alloc_info.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    alloc_info.flags = VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT;

    VkImage vk_image;
    const VkResult result = vmaCreateImage(instance.GetAllocator(),
                                           reinterpret_cast<const VkImageCreateInfo*>(&image_info),
                                           &alloc_info, &vk_image, &allocation, nullptr);

    if (result != VK_SUCCESS) {
        LOG_CRITICAL(Render_Vulkan, "Failed to create output image: {}", static_cast<int>(result));
        throw std::runtime_error("Failed to create LibRetro output texture");
    }

    image = vk::Image{vk_image};

    // Create image view
    view_info = {
        .image = image,
        .viewType = vk::ImageViewType::e2D,
        .format = output_format,
        .components =
            {
                .r = vk::ComponentSwizzle::eIdentity,
                .g = vk::ComponentSwizzle::eIdentity,
                .b = vk::ComponentSwizzle::eIdentity,
                .a = vk::ComponentSwizzle::eIdentity,
            },
        .subresourceRange =
            {
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
    };
    try {
        view = device.createImageView(view_info);
    } catch (...) {
        vmaDestroyImage(instance.GetAllocator(), static_cast<VkImage>(image), allocation);
        image = nullptr;
        allocation = {};
        throw;
    }

    LOG_DEBUG(Render_Vulkan, "Created LibRetro output texture: {}x{}", width, height);
}

void PresentWindow::DestroyOutputTexture() {
    if (!output_image) {
        return;
    }

    const vk::Device device = instance.GetDevice();

    if (output_image_view) {
        device.destroyImageView(output_image_view);
        output_image_view = nullptr;
    }

    if (output_allocation) {
        vmaDestroyImage(instance.GetAllocator(), static_cast<VkImage>(output_image),
                        output_allocation);
        output_allocation = {};
    }

    output_image = nullptr;
    output_width = 0;
    output_height = 0;
}

vk::RenderPass PresentWindow::CreateRenderpass() {
    const vk::AttachmentDescription color_attachment = {
        .format = output_format,
        .samples = vk::SampleCountFlagBits::e1,
        .loadOp = vk::AttachmentLoadOp::eClear,
        .storeOp = vk::AttachmentStoreOp::eStore,
        .stencilLoadOp = vk::AttachmentLoadOp::eDontCare,
        .stencilStoreOp = vk::AttachmentStoreOp::eDontCare,
        .initialLayout = vk::ImageLayout::eUndefined,
        .finalLayout = vk::ImageLayout::eShaderReadOnlyOptimal, // Ready for LibRetro
    };

    const vk::AttachmentReference color_ref = {
        .attachment = 0,
        .layout = vk::ImageLayout::eColorAttachmentOptimal,
    };

    const vk::SubpassDescription subpass = {
        .pipelineBindPoint = vk::PipelineBindPoint::eGraphics,
        .colorAttachmentCount = 1,
        .pColorAttachments = &color_ref,
    };

    const vk::SubpassDependency dependency = {
        .srcSubpass = VK_SUBPASS_EXTERNAL,
        .dstSubpass = 0,
        .srcStageMask = vk::PipelineStageFlagBits::eColorAttachmentOutput,
        .dstStageMask = vk::PipelineStageFlagBits::eColorAttachmentOutput,
        .srcAccessMask = {},
        .dstAccessMask = vk::AccessFlagBits::eColorAttachmentWrite,
    };

    const vk::RenderPassCreateInfo renderpass_info = {
        .attachmentCount = 1,
        .pAttachments = &color_attachment,
        .subpassCount = 1,
        .pSubpasses = &subpass,
        .dependencyCount = 1,
        .pDependencies = &dependency,
    };

    return instance.GetDevice().createRenderPass(renderpass_info);
}

void PresentWindow::CreateFrameResources() {
    const vk::Device device = instance.GetDevice();
#if defined(IOS) && defined(__APPLE__) && defined(AZAHAR_IOS_MOLTENVK_BRIDGE)
    const u32 frame_count = azahar_ios_vk_output_count();
#else
    const u32 frame_count = 2;
#endif

    // Destroy existing frames
    DestroyFrameResources();

    // Create frame pool
    frame_pool.resize(frame_count);

    // Allocate command buffers
    const vk::CommandBufferAllocateInfo alloc_info = {
        .commandPool = command_pool,
        .level = vk::CommandBufferLevel::ePrimary,
        .commandBufferCount = frame_count,
    };
    const std::vector command_buffers = device.allocateCommandBuffers(alloc_info);

    // Initialize frames
    for (u32 i = 0; i < frame_count; i++) {
        Frame& frame = frame_pool[i];
        frame.width = output_width;
        frame.height = output_height;
        frame.image = output_image;
        frame.image_view = output_image_view;
        frame.allocation = {}; // Slot zero is owned by the shared output fields.
#if defined(IOS) && defined(AZAHAR_IOS_MOLTENVK_BRIDGE)
        // The owned bridge rotates slots with independent render targets.
        if (i != 0) {
            vk::ImageViewCreateInfo view_info{};
            AllocateOutputTexture(output_width, output_height, frame.image, frame.image_view,
                                  frame.allocation, view_info);
        }
#endif
        frame.cmdbuf = command_buffers[i];
        frame.render_ready = device.createSemaphore({});
        frame.present_done = device.createFence({.flags = vk::FenceCreateFlagBits::eSignaled});

        // Create framebuffer for this frame
        const vk::FramebufferCreateInfo fb_info = {
            .renderPass = present_renderpass,
            .attachmentCount = 1,
            .pAttachments = &frame.image_view,
            .width = output_width,
            .height = output_height,
            .layers = 1,
        };
        frame.framebuffer = device.createFramebuffer(fb_info);
    }

    LOG_DEBUG(Render_Vulkan, "Created {} frame resources for LibRetro", frame_count);
}

void PresentWindow::DestroyFrameResources() {
#if defined(IOS) && defined(__APPLE__) && defined(AZAHAR_IOS_MOLTENVK_BRIDGE)
    azahar_ios_vk_drain_compositor();
#endif
    if (frame_pool.empty()) {
        return;
    }

    const vk::Device device = instance.GetDevice();

    for (auto& frame : frame_pool) {
        if (frame.cmdbuf) {
            device.freeCommandBuffers(command_pool, frame.cmdbuf);
        }
        if (frame.framebuffer) {
            device.destroyFramebuffer(frame.framebuffer);
        }
        if (frame.render_ready) {
            device.destroySemaphore(frame.render_ready);
        }
        if (frame.present_done) {
            device.destroyFence(frame.present_done);
        }
        if (frame.allocation) {
            device.destroyImageView(frame.image_view);
            vmaDestroyImage(instance.GetAllocator(), static_cast<VkImage>(frame.image),
                            frame.allocation);
        }
    }

    frame_pool.clear();
    current_frame_index = 0;
}

Frame* PresentWindow::GetRenderFrame() {
    if (frame_pool.empty()) {
        LOG_ERROR(Render_Vulkan, "No frames available in LibRetro PresentWindow");
        return nullptr;
    }

    // RetroArch may not call context_reset during fullscreen toggle, leaving us
    // with a stale interface pointer that can crash
    const struct retro_hw_render_interface_vulkan* current_intf = nullptr;
    if (!LibRetro::GetHWRenderInterface((void**)&current_intf) || !current_intf) {
        LOG_ERROR(Render_Vulkan, "Failed to get current Vulkan interface");
        return &frame_pool[current_frame_index];
    }

    // Update global interface if it changed
    if (current_intf != vulkan_intf) {
        LOG_INFO(Render_Vulkan, "Vulkan interface changed during runtime from {} to {}",
                 static_cast<const void*>(vulkan_intf), static_cast<const void*>(current_intf));
        vulkan_intf = current_intf;
    }

    // LibRetro synchronization: Use LibRetro's wait mechanism instead of fences
    if (vulkan_intf && vulkan_intf->wait_sync_index && vulkan_intf->handle) {
        vulkan_intf->wait_sync_index(vulkan_intf->handle);
    }

    // Use LibRetro's sync index for frame selection if available
    u32 frame_index = current_frame_index;
    if (vulkan_intf && vulkan_intf->get_sync_index && vulkan_intf->handle) {
        LOG_TRACE(Render_Vulkan, "Calling get_sync_index with handle: {}",
                  static_cast<void*>(vulkan_intf->handle));

        const u32 sync_index = vulkan_intf->get_sync_index(vulkan_intf->handle);
        frame_index = sync_index % frame_pool.size();
        LOG_TRACE(Render_Vulkan, "LibRetro sync index: {}, using frame: {}", sync_index,
                  frame_index);
    }

    return &frame_pool[frame_index];
}

void PresentWindow::RecreateFrame(Frame* frame, u32 width, u32 height) {
    if (!frame) {
        LOG_ERROR(Render_Vulkan, "Invalid frame for recreation");
        return;
    }

    if (frame->width == width && frame->height == height) {
        return; // No change needed
    }

    LOG_DEBUG(Render_Vulkan, "Recreating LibRetro frame: {}x{} -> {}x{}", frame->width,
              frame->height, width, height);

    // Wait for frame to be idle
    const vk::Device device = instance.GetDevice();
    [[maybe_unused]] const vk::Result wait_result =
        device.waitForFences(frame->present_done, VK_TRUE, UINT64_MAX);

#if defined(IOS) && defined(AZAHAR_IOS_MOLTENVK_BRIDGE)
    // Frontend GPU copies may still reference the old shared output image.
    // Only the graphics queue references the shared output image; the
    // asynchronous presentation worker uses swapchain images exclusively.
    // Serialize with any shared-queue presentation.
    azahar_ios_vk_wait_graphics_idle();
#endif
    DestroyFrameResources();
    // Recreate output texture with new dimensions
    CreateOutputTexture(width, height);

    // Recreate frame resources
    CreateFrameResources();

    LOG_INFO(Render_Vulkan, "LibRetro frame recreated for {}x{}", width, height);
}

void PresentWindow::Present(Frame* frame) {
#ifdef IOS
    AZFlight::Scope flight{AZFlight::PresentPhase, 1};
#endif
    if (!frame) {
        LOG_ERROR(Render_Vulkan, "Cannot present null frame");
        return;
    }

    if (!vulkan_intf) {
#if defined(IOS)
        scheduler.Flush(frame->render_ready);
#endif
        LOG_ERROR(Render_Vulkan, "LibRetro Vulkan interface not available for presentation");
        return;
    }

#if defined(IOS) && defined(__APPLE__) && defined(AZAHAR_IOS_MOLTENVK_BRIDGE)
    azahar_ios_vk_begin_present(&scheduler);
    struct EndPresent {
        ~EndPresent() {
            AZFlight::Mark(AZFlight::PresentPhase, 5);
            azahar_ios_vk_end_present();
            AZFlight::Mark(AZFlight::PresentPhase, 6);
        }
    } end_present;
#elif defined(IOS)
    scheduler.Flush(frame->render_ready);
    scheduler.WaitWorker();
#endif

    // CRITICAL: Use persistent struct to avoid stack lifetime issues!
    // RetroArch may cache this pointer for frame duping during pause
    persistent_libretro_image.image_view = static_cast<VkImageView>(frame->image_view);
    persistent_libretro_image.image_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    persistent_libretro_image.create_info =
        static_cast<VkImageViewCreateInfo>(output_view_create_info);
    persistent_libretro_image.create_info.image = static_cast<VkImage>(frame->image);

#ifdef IOS
    flight.Set(2);
#endif
    vulkan_intf->set_image(vulkan_intf->handle, &persistent_libretro_image, 0, nullptr,
                           instance.GetGraphicsQueueFamilyIndex());

    // Call EmuWindow SwapBuffers to trigger LibRetro video frame submission
#ifdef IOS
    flight.Set(3);
#endif
    emu_window.SwapBuffers();
#ifdef IOS
    flight.Set(4);
#endif

    // LibRetro manages frame indices via sync_index, so we don't manually increment
    // current_frame_index = (current_frame_index + 1) % frame_pool.size();

    LOG_TRACE(Render_Vulkan, "Frame presented to LibRetro: {}x{}", frame->width, frame->height);
}

void PresentWindow::WaitPresent() {
    if (frame_pool.empty()) {
        return;
    }

    const vk::Device device = instance.GetDevice();

    // Wait for all frames to complete
    std::vector<vk::Fence> fences;
    fences.reserve(frame_pool.size());

    for (const auto& frame : frame_pool) {
        fences.push_back(frame.present_done);
    }

    if (!fences.empty()) {
        [[maybe_unused]] const vk::Result wait_result =
            device.waitForFences(fences, VK_TRUE, UINT64_MAX);
    }
}

void PresentWindow::NotifySurfaceChanged() {
    // LibRetro doesn't use surfaces, so this is a no-op
    LOG_DEBUG(Render_Vulkan, "Surface change notification ignored in LibRetro mode");
}

// ============================================================================
// MasterSemaphoreLibRetro Implementation
// ============================================================================

constexpr u64 FENCE_RESERVE = 8;

MasterSemaphoreLibRetro::MasterSemaphoreLibRetro(const Instance& instance_) : instance{instance_} {
    const vk::Device device{instance.GetDevice()};
    // Only enable the timeline on the device we negotiated ourselves, not an
    // arbitrary external RetroArch frontend's device with unknown enabled features.
#if defined(IOS) && defined(__APPLE__) && defined(AZAHAR_IOS_MOLTENVK_BRIDGE)
    if (negotiated_device == static_cast<VkDevice>(device) &&
        instance.IsTimelineSemaphoreSupported()) {
        try {
            const vk::StructureChain chain = {
                vk::SemaphoreCreateInfo{},
                vk::SemaphoreTypeCreateInfoKHR{
                    .semaphoreType = vk::SemaphoreType::eTimeline,
                    .initialValue = 0,
                },
            };
            timeline = device.createSemaphoreUnique(chain.get());
            LOG_INFO(Render_Vulkan, "iOS GPU timeline enabled; combined submission available");
            return;
        } catch (const vk::SystemError& err) {
            LOG_WARNING(Render_Vulkan, "Timeline creation failed; using fences: {}", err.what());
        }
    }
#endif
    // Pre-allocate fence pool
    for (u64 i = 0; i < FENCE_RESERVE; i++) {
        free_queue.push_back(device.createFence({}));
    }
    // Start background wait thread
    wait_thread = std::jthread([this](std::stop_token token) { WaitThread(token); });
}

MasterSemaphoreLibRetro::~MasterSemaphoreLibRetro() {
    if (timeline) {
        return;
    }
    wait_thread.request_stop();
    wait_cv.notify_all();
    wait_thread.join();
    const vk::Device device{instance.GetDevice()};
    for (const auto& fence : free_queue) {
        device.destroyFence(fence);
    }
}

void MasterSemaphoreLibRetro::Refresh() {
#ifdef IOS
    IOSGPU::Check();
#endif
    if (!timeline) {
        return;
    }
#ifdef IOS
    AZFlight::Scope flight{AZFlight::DriverSlot(), 1};
    u64 counter = 0;
    const auto result = instance.GetDevice().getSemaphoreCounterValueKHR(*timeline, &counter);
    if (result != vk::Result::eSuccess) {
        IOSGPU::FailAndPark(IOSGPU::Failure::DriverQuery);
    }
#else
    const u64 counter = instance.GetDevice().getSemaphoreCounterValueKHR(*timeline);
#endif
    u64 known = gpu_tick.load(std::memory_order_relaxed);
    while (counter > known &&
           !gpu_tick.compare_exchange_weak(known, counter, std::memory_order_release,
                                           std::memory_order_relaxed)) {
    }
#ifdef IOS
    IOSGPU::completed_tick.store(KnownGpuTick(), std::memory_order_relaxed);
#endif
}

#ifdef IOS
void MasterSemaphoreLibRetro::WaitForSubmission(u64 tick,
                                                const std::atomic<std::int64_t>& dependency_ns) {
    IOSGPU::Check();
    if (IsFree(tick) || submission_gate.IsSubmitted(tick)) {
        return;
    }
    // Never let the worker block waiting for its own future submission.
    if (AZFlight::driver_role == AZFlight::Role::Worker) {
        IOSGPU::Latch(IOSGPU::Failure::SubmissionWait, tick, IOSGPU::DrainPhase::Submission);
        IOSGPU::Check();
    }
    AzaharProfile::PicaWaitScope pica_wait{AzaharProfile::Section::PicaSubmissionWait};
    AZFlight::Scope flight{AZFlight::SchedulerProducer, 9};
    IOSGPU::waiting_tick.store(tick, std::memory_order_relaxed);
    using Gate = ShaderSafety::SubmissionGate;
    using Budget = ShaderSafety::DrainBudget;
    const auto result = submission_gate.Wait(
        tick, IOSGPU::WaitLimit, [] { return IOSGPU::Failed(); },
        [&] {
            return Budget::Time{std::chrono::duration_cast<Budget::Clock::duration>(
                std::chrono::nanoseconds(dependency_ns.load(std::memory_order_acquire)))};
        });
    if (result == Gate::Result::DependencyExpired) {
        IOSGPU::Latch(IOSGPU::Failure::ShaderWait, tick, IOSGPU::DrainPhase::Submission);
    } else if (result == Gate::Result::SubmitExpired) {
        IOSGPU::Latch(IOSGPU::Failure::SubmissionWait, tick, IOSGPU::DrainPhase::Submission);
    }
    IOSGPU::Check();
    IOSGPU::waiting_tick.store(0, std::memory_order_relaxed);
}
#endif

void MasterSemaphoreLibRetro::Wait(u64 tick) {
#ifdef IOS
    AzaharProfile::PicaWaitScope pica_wait{AzaharProfile::Section::PicaSemaphoreWait};
    IOSGPU::Check();
#endif
    if (timeline) {
        if (IsFree(tick)) {
            return;
        }
        Refresh();
        if (IsFree(tick)) {
            return;
        }
        const vk::SemaphoreWaitInfoKHR wait_info = {
            .semaphoreCount = 1,
            .pSemaphores = &timeline.get(),
            .pValues = &tick,
        };
#ifdef IOS
        AZFlight::Scope flight{AZFlight::DriverSlot(), 2};
        IOSShaderTrace::Scope trace{IOSShaderTrace::Stage::TimelineWait};
        IOSGPU::waiting_tick.store(tick, std::memory_order_relaxed);
        const auto result =
            instance.GetDevice().waitSemaphoresKHR(&wait_info, IOSGPU::WaitNanoseconds);
        if (result != vk::Result::eSuccess) {
            IOSGPU::FailAndPark(IOSGPU::Failure::TimelineWait, tick);
        }
        IOSGPU::waiting_tick.store(0, std::memory_order_relaxed);
#else
        const auto result =
            instance.GetDevice().waitSemaphoresKHR(&wait_info, std::numeric_limits<u64>::max());
        if (result != vk::Result::eSuccess) {
            UNREACHABLE_MSG("Timeline wait failed: {}", vk::to_string(result));
        }
#endif
        Refresh();
        return;
    }
#ifdef IOS
    AZFlight::Scope flight{AZFlight::DriverSlot(), 3};
#endif
    std::unique_lock lock{free_mutex};
#ifdef IOS
    IOSGPU::waiting_tick.store(tick, std::memory_order_relaxed);
    if (!free_cv.wait_for(lock, IOSGPU::WaitLimit, [this, tick] { return IsFree(tick); })) {
        lock.unlock();
        IOSGPU::FailAndPark(IOSGPU::Failure::FenceWait, tick);
    }
    IOSGPU::waiting_tick.store(0, std::memory_order_relaxed);
    IOSGPU::Check();
#else
    free_cv.wait(lock, [this, tick] { return gpu_tick.load(std::memory_order_relaxed) >= tick; });
#endif
}

bool MasterSemaphoreLibRetro::SubmitTimeline(vk::CommandBuffer render, vk::CommandBuffer blit,
                                             vk::Semaphore acquired, vk::Semaphore ready,
                                             vk::Fence fence, u64 tick) {
#ifdef IOS
    IOSGPU::Check();
    AZFlight::Scope flight{AZFlight::DriverSlot(), 4};
    IOSGPU::submit_stage.store(1, std::memory_order_relaxed);
#endif
    render.end();
    const std::array<vk::Semaphore, 2> signals{*timeline, ready};
    const std::array<u64, 2> values{tick, 0};
    const u64 binary_value = 0;
    const vk::PipelineStageFlags transfer = vk::PipelineStageFlagBits::eTransfer;
    const u32 count = blit ? 2U : 1U;
    const vk::TimelineSemaphoreSubmitInfoKHR timeline_info = {
        .waitSemaphoreValueCount = blit ? 1U : 0U,
        .pWaitSemaphoreValues = blit ? &binary_value : nullptr,
        .signalSemaphoreValueCount = count,
        .pSignalSemaphoreValues = values.data(),
    };
    std::array<vk::SubmitInfo, 2> submits{};
    submits[0].commandBufferCount = 1;
    submits[0].pCommandBuffers = &render;
    auto& last = submits[count - 1];
    last.pNext = &timeline_info;
    last.signalSemaphoreCount = count;
    last.pSignalSemaphores = signals.data();
    if (blit) {
        // Keep the drawable wait on the blit batch, not the preceding render.
        // Both batches execute in the same queue; the blit's recorded image
        // barriers preserve output-image ownership and ordering.
        last.waitSemaphoreCount = 1;
        last.pWaitSemaphores = &acquired;
        last.pWaitDstStageMask = &transfer;
        last.commandBufferCount = 1;
        last.pCommandBuffers = &blit;
    }
#ifdef IOS
    flight.Set(5);
    if (blit)
        AZFlight::Mark(AZFlight::MetalCombined, 2);
#endif
    struct QueueLock {
        QueueLock() {
            if (vulkan_intf->lock_queue) {
                vulkan_intf->lock_queue(vulkan_intf->handle);
            }
        }
        ~QueueLock() {
            if (vulkan_intf->unlock_queue) {
                vulkan_intf->unlock_queue(vulkan_intf->handle);
            }
        }
    } lock;
#ifdef IOS
    flight.Set(6);
    if (blit)
        AZFlight::Mark(AZFlight::MetalCombined, 3);
    IOSGPU::submit_stage.store(2, std::memory_order_relaxed);
#endif
    const vk::Result result = vk::Queue{vulkan_intf->queue}.submit(count, submits.data(), fence);
#ifdef IOS
    if (blit)
        AZFlight::Mark(AZFlight::MetalCombined, 4);
    if (result == vk::Result::eSuccess) {
        IOSGPU::submitted_tick.store(tick, std::memory_order_relaxed);
        submission_gate.Publish(tick);
    }
    IOSGPU::submit_stage.store(0, std::memory_order_relaxed);
    flight.Set(7);
#endif
    if (result != vk::Result::eSuccess) {
        LOG_ERROR(Render_Vulkan, "iOS GPU timeline submit failed: {}", vk::to_string(result));
        return false;
    }
    return true;
}

bool MasterSemaphoreLibRetro::SubmitCombined(vk::CommandBuffer render, vk::CommandBuffer blit,
                                             vk::Semaphore acquired, vk::Semaphore ready,
                                             vk::Fence fence, u64 tick) {
    return timeline && vulkan_intf && SubmitTimeline(render, blit, acquired, ready, fence, tick);
}

void MasterSemaphoreLibRetro::SubmitWork(vk::CommandBuffer cmdbuf, vk::Semaphore wait,
                                         vk::Semaphore signal, u64 signal_value) {
#ifdef IOS
    IOSGPU::Check();
#endif
    if (!vulkan_intf) {
        LOG_ERROR(Render_Vulkan, "LibRetro Vulkan interface not available for command submission");
        return;
    }

    if (timeline) {
        if (!SubmitTimeline(cmdbuf, {}, {}, {}, {}, signal_value)) {
#ifdef IOS
            IOSGPU::FailAndPark(IOSGPU::Failure::QueueSubmit, signal_value);
#else
            UNREACHABLE_MSG("Vulkan timeline submission failed");
#endif
        }
        return;
    }

    cmdbuf.end();

    // Get a fence from the pool
    const vk::Fence fence = GetFreeFence();

    // Strip semaphores - RetroArch handles frame sync, we track resources internally
    const vk::SubmitInfo submit_info = {
        .waitSemaphoreCount = 0,
        .pWaitSemaphores = nullptr,
        .pWaitDstStageMask = nullptr,
        .commandBufferCount = 1u,
        .pCommandBuffers = &cmdbuf,
        .signalSemaphoreCount = 0,
        .pSignalSemaphores = nullptr,
    };

    // Use LibRetro's queue coordination
#ifdef IOS
    IOSGPU::submit_stage.store(1, std::memory_order_relaxed);
#endif
    if (vulkan_intf->lock_queue) {
        vulkan_intf->lock_queue(vulkan_intf->handle);
    }

    try {
        // Submit with fence for internal resource tracking
        vk::Queue queue{vulkan_intf->queue};
#ifdef IOS
        IOSGPU::submit_stage.store(2, std::memory_order_relaxed);
        const auto result = queue.submit(1, &submit_info, fence);
        if (result != vk::Result::eSuccess) {
            if (vulkan_intf->unlock_queue) {
                vulkan_intf->unlock_queue(vulkan_intf->handle);
            }
            IOSGPU::FailAndPark(IOSGPU::Failure::QueueSubmit, signal_value);
        }
        IOSGPU::submit_stage.store(0, std::memory_order_relaxed);
#else
        queue.submit(submit_info, fence);
#endif

        if (vulkan_intf->unlock_queue) {
            vulkan_intf->unlock_queue(vulkan_intf->handle);
        }
    } catch (vk::DeviceLostError& err) {
        if (vulkan_intf->unlock_queue) {
            vulkan_intf->unlock_queue(vulkan_intf->handle);
        }
        UNREACHABLE_MSG("Device lost during submit: {}", err.what());
    } catch (...) {
        if (vulkan_intf->unlock_queue) {
            vulkan_intf->unlock_queue(vulkan_intf->handle);
        }
        throw;
    }

    // Enqueue fence for wait thread to process
    {
        std::scoped_lock lock{wait_mutex};
        wait_queue.emplace(fence, signal_value);
        wait_cv.notify_one();
    }
#ifdef IOS
    // The fallback fence is now both submitted and visible to the waiter.
    IOSGPU::submitted_tick.store(signal_value, std::memory_order_relaxed);
    submission_gate.Publish(signal_value);
#endif
}

void MasterSemaphoreLibRetro::WaitThread(std::stop_token token) {
    const vk::Device device{instance.GetDevice()};

    for (;;) {
        vk::Fence fence;
        u64 signal_value;

        // Wait for work
        {
            std::unique_lock lock{wait_mutex};
            Common::CondvarWait(wait_cv, lock, token, [this] { return !wait_queue.empty(); });
            if (wait_queue.empty()) {
                return;
            }
            std::tie(fence, signal_value) = wait_queue.front();
            wait_queue.pop();
        }

        // Never mark a failed or timed-out fence as completed.
#ifdef IOS
        const vk::Result result = device.waitForFences(1, &fence, VK_TRUE, IOSGPU::WaitNanoseconds);
        if (result != vk::Result::eSuccess) {
            IOSGPU::FailAndPark(IOSGPU::Failure::FenceWait, signal_value);
        }
        IOSGPU::Check();
#else
        const vk::Result result = device.waitForFences(fence, true, UINT64_MAX);
        if (result != vk::Result::eSuccess) {
            UNREACHABLE_MSG("Fence wait failed: {}", vk::to_string(result));
        }
#endif

        // Reset fence and return to pool
        device.resetFences(fence);

        // Update GPU tick - signals main thread's Wait()
        gpu_tick.store(signal_value, std::memory_order_release);
#ifdef IOS
        IOSGPU::completed_tick.store(signal_value, std::memory_order_relaxed);
#endif

        // Return fence to pool
        {
            std::scoped_lock lock{free_mutex};
            free_queue.push_back(fence);
            free_cv.notify_all();
        }
    }
}

vk::Fence MasterSemaphoreLibRetro::GetFreeFence() {
    std::scoped_lock lock{free_mutex};
    if (free_queue.empty()) {
        // Pool exhausted - create new fence
        return instance.GetDevice().createFence({});
    }

    const vk::Fence fence = free_queue.front();
    free_queue.pop_front();
    return fence;
}

// Factory function for scheduler to create LibRetro MasterSemaphore
std::unique_ptr<MasterSemaphore> CreateLibRetroMasterSemaphore(const Instance& instance) {
    return std::make_unique<MasterSemaphoreLibRetro>(instance);
}

} // namespace Vulkan
