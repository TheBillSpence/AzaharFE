// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <exception>
#include <mutex>
#include <boost/container/static_vector.hpp>

#include "common/common_paths.h"
#include "common/file_util.h"
#include "common/logging/log.h"
#include "common/microprofile.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#if defined(IOS) && defined(HAVE_LIBRETRO)
#include "citra_libretro/environment.h"
#include "citra_libretro/ios_flight_recorder.h"
#include "citra_libretro/ios_game_profile.h"
#endif
#include "core/core.h"
#include "core/loader/loader.h"
#include "video_core/pica/shader_setup.h"
#include "video_core/renderer_vulkan/pica_to_vk.h"
#include "video_core/renderer_vulkan/vk_descriptor_update_queue.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/vk_render_manager.h"
#include "video_core/renderer_vulkan/vk_rewindbox_perf.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#ifdef IOS
#include "video_core/renderer_vulkan/ios_gpu_health.h"
#include "video_core/renderer_vulkan/ios_shader_safety.h"
#include "video_core/renderer_vulkan/ios_shader_trace.h"
#endif
#include "video_core/shader/generator/glsl_fs_shader_gen.h"
#include "video_core/shader/generator/glsl_shader_gen.h"
#include "video_core/shader/generator/spv_fs_shader_gen.h"

using namespace Pica::Shader::Generator;
using Pica::Shader::FSConfig;

MICROPROFILE_DEFINE(Vulkan_Bind, "Vulkan", "Pipeline Bind", MP_RGB(192, 32, 32));

namespace Vulkan {

#ifdef IOS
namespace {
void WaitCompiler(Common::ThreadWorker& worker) {
    if (!worker.WaitForRequestsFor(ShaderSafety::CompileWaitLimit)) {
        IOSGPU::FailAndPark(IOSGPU::Failure::ShaderWait);
    }
    IOSGPU::Check();
}
} // namespace
#endif

u32 AttribBytes(Pica::PipelineRegs::VertexAttributeFormat format, u32 size) {
    switch (format) {
    case Pica::PipelineRegs::VertexAttributeFormat::FLOAT:
        return sizeof(float) * size;
    case Pica::PipelineRegs::VertexAttributeFormat::SHORT:
        return sizeof(u16) * size;
    case Pica::PipelineRegs::VertexAttributeFormat::BYTE:
    case Pica::PipelineRegs::VertexAttributeFormat::UBYTE:
        return sizeof(u8) * size;
    }
    return 0;
}

AttribLoadFlags MakeAttribLoadFlag(Pica::PipelineRegs::VertexAttributeFormat format) {
    switch (format) {
    case Pica::PipelineRegs::VertexAttributeFormat::BYTE:
    case Pica::PipelineRegs::VertexAttributeFormat::SHORT:
        return AttribLoadFlags::Sint;
    case Pica::PipelineRegs::VertexAttributeFormat::UBYTE:
        return AttribLoadFlags::Uint;
    default:
        return AttribLoadFlags::Float;
    }
}

constexpr std::array<vk::DescriptorSetLayoutBinding, 6> BUFFER_BINDINGS = {{
    {0, vk::DescriptorType::eUniformBufferDynamic, 1, vk::ShaderStageFlagBits::eVertex},
    {1, vk::DescriptorType::eUniformBufferDynamic, 1,
     vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eGeometry},
    {2, vk::DescriptorType::eUniformBufferDynamic, 1, vk::ShaderStageFlagBits::eFragment},
    {3, vk::DescriptorType::eUniformTexelBuffer, 1, vk::ShaderStageFlagBits::eFragment},
    {4, vk::DescriptorType::eUniformTexelBuffer, 1, vk::ShaderStageFlagBits::eFragment},
    {5, vk::DescriptorType::eUniformTexelBuffer, 1, vk::ShaderStageFlagBits::eFragment},
}};

template <u32 NumTex0>
constexpr std::array<vk::DescriptorSetLayoutBinding, 4> TEXTURE_BINDINGS = {{
    {0, vk::DescriptorType::eCombinedImageSampler, NumTex0,
     vk::ShaderStageFlagBits::eFragment},                                                  // tex0
    {1, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eFragment}, // tex1
    {2, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eFragment}, // tex2
    {3, vk::DescriptorType::eCombinedImageSampler, 1,
     vk::ShaderStageFlagBits::eFragment}, // tex_color
}};

constexpr std::array<vk::DescriptorSetLayoutBinding, 2> UTILITY_BINDINGS = {{
    {0, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eFragment}, // shadow_buffer
    {1, vk::DescriptorType::eCombinedImageSampler, 1,
     vk::ShaderStageFlagBits::eFragment}, // tex_normal
}};

static unsigned CompilerThreads(bool pipeline) {
    const unsigned normal = std::max(std::thread::hardware_concurrency(), 2U) / 2;
#if defined(IOS) && defined(HAVE_LIBRETRO)
    const auto cap = LibRetro::FetchVariable("AzaharCompilerLimit", "0");
    const auto budget =
        LibRetro::IOSGame::Budget(normal,
                                  cap == "1"   ? 1u
                                  : cap == "2" ? 2u
                                               : 0u,
                                  LibRetro::FetchVariable("AzaharPipelineBias", "off") == "on");
    if (pipeline) {
        LOG_INFO(Render_Vulkan, "[rb-perf] compiler pipelines={} shaders={}", budget.pipelines,
                 budget.shaders);
    }
    return pipeline ? budget.pipelines : budget.shaders;
#else
    (void)pipeline;
    return normal;
#endif
}

PipelineCache::PipelineCache(const Instance& instance_, Scheduler& scheduler_,
                             RenderManager& renderpass_cache_, DescriptorUpdateQueue& update_queue_)
    : instance{instance_}, scheduler{scheduler_}, renderpass_cache{renderpass_cache_},
      update_queue{update_queue_}, num_worker_threads{CompilerThreads(true)},
      pipeline_workers{num_worker_threads, "Pipeline workers"},
      shader_workers{CompilerThreads(false), "Shader workers"},
      descriptor_heaps{
          DescriptorHeap{instance, scheduler.GetMasterSemaphore(), BUFFER_BINDINGS, 32},
          DescriptorHeap{instance, scheduler.GetMasterSemaphore(), TEXTURE_BINDINGS<1>},
          DescriptorHeap{instance, scheduler.GetMasterSemaphore(), UTILITY_BINDINGS, 32}},
      trivial_vertex_shader{
          instance, vk::ShaderStageFlagBits::eVertex,
          GLSL::GenerateTrivialVertexShader(instance.IsShaderClipDistanceSupported(), true)} {
    scheduler.RegisterOnDispatch([this] { update_queue.Flush(); });
    profile = Pica::Shader::Profile{
        .enable_accurate_mul = false,
        .has_separable_shaders = true,
        .has_clip_planes = instance.IsShaderClipDistanceSupported(),
        .has_geometry_shader = instance.UseGeometryShaders(),
        .has_custom_border_color = instance.IsCustomBorderColorSupported(),
        .has_fragment_shader_interlock = instance.IsFragmentShaderInterlockSupported(),
        .has_fragment_shader_barycentric = instance.IsFragmentShaderBarycentricSupported(),
        .has_blend_minmax_factor = false,
        .has_minus_one_to_one_range = false,
        .has_logic_op = !instance.NeedsLogicOpEmulation(),
        .vk_disable_spirv_optimizer = Settings::values.disable_spirv_optimizer.GetValue(),
        .vk_use_spirv_generator = Settings::values.spirv_shader_gen.GetValue(),
        .is_vulkan = true,
    };

#if defined(IOS) && defined(HAVE_LIBRETRO)
    // Specialization can be enabled without reducing arithmetic precision.
    // Half RGB requires an independent opt-in and negotiated Float16 support.
    profile.vk_fragment_half =
        instance.IsShaderFloat16Supported() && !profile.vk_disable_spirv_optimizer &&
        profile.vk_use_spirv_generator && LibRetro::FetchVariable("AzaharHalfRGB", "off") == "on";
    LOG_INFO(Render_Vulkan, "Experimental FP16 TEV RGB arithmetic: {}",
             static_cast<bool>(profile.vk_fragment_half));
#endif

    const auto& traits = instance.GetAllTraits();
    size_t i = 0;
    for (const auto& it : traits) {
        profile.vk_format_traits[i].transfer_support = it.transfer_support;
        profile.vk_format_traits[i].blit_support = it.blit_support;
        profile.vk_format_traits[i].attachment_support = it.attachment_support;
        profile.vk_format_traits[i].storage_support = it.storage_support;
        profile.vk_format_traits[i].needs_conversion = it.needs_conversion;
        profile.vk_format_traits[i].needs_emulation = it.needs_emulation;
        profile.vk_format_traits[i].usage_flags = static_cast<u32>(it.usage);
        profile.vk_format_traits[i].aspect_flags = static_cast<u32>(it.aspect);
        profile.vk_format_traits[i].native_format = static_cast<u32>(it.native);
        ++i;
    }

    BuildLayout();
}

void PipelineCache::BuildLayout() {
    std::array<vk::DescriptorSetLayout, NumRasterizerSets> descriptor_set_layouts;
    descriptor_set_layouts[0] = descriptor_heaps[0].Layout();
    descriptor_set_layouts[1] = descriptor_heaps[1].Layout();
    descriptor_set_layouts[2] = descriptor_heaps[2].Layout();

    const vk::PipelineLayoutCreateInfo layout_info = {
        .setLayoutCount = NumRasterizerSets,
        .pSetLayouts = descriptor_set_layouts.data(),
        .pushConstantRangeCount = 0,
        .pPushConstantRanges = nullptr,
    };
    pipeline_layout = instance.GetDevice().createPipelineLayoutUnique(layout_info);
}

PipelineCache::~PipelineCache() {
#ifdef IOS
    WaitCompiler(pipeline_workers);
    WaitCompiler(shader_workers);
#else
    pipeline_workers.WaitForRequests();
    shader_workers.WaitForRequests();
#endif
    SaveDriverPipelineDiskCache();
}

void PipelineCache::LoadCache(const std::atomic_bool& stop_loading,
                              const VideoCore::DiskResourceLoadCallback& callback) {
    const bool flag_set = !stop_loading && SetCacheLoadFlag(GetProgramID());
#ifdef IOS
    WaitCompiler(shader_workers);
    WaitCompiler(pipeline_workers);
#endif
    LoadDriverPipelineDiskCache(stop_loading, callback);
    LoadDiskCache(stop_loading, callback);
#if defined(IOS) && defined(HAVE_LIBRETRO)
    if (!stop_loading && !LibRetro::IsStopRequested() && Settings::values.use_disk_shader_cache &&
        LibRetro::FetchVariable("AzaharShaderPrecompile", "on") == "on") {
        curr_disk_cache->PrecompileCachedPipelines(callback);
        WaitCompiler(pipeline_workers);
    }
#endif
#if defined(IOS) && defined(HAVE_LIBRETRO)
    if (LibRetro::IsStopRequested() || IOSGPU::Failed()) {
        return;
    }
#endif
    if (flag_set) {
        QueueClearCacheLoadFlag(GetProgramID());
    }
}

void PipelineCache::SwitchCache(u64 title_id, const std::atomic_bool& stop_loading,
                                const VideoCore::DiskResourceLoadCallback& callback) {
    if (curr_disk_cache && GetProgramID() == title_id) {
        LOG_DEBUG(Render_Vulkan,
                  "Skipping pipeline cache switch - already using cache for title_id={:016X}",
                  title_id);
        return;
    }

    // Make sure we have a valid pipeline cache before switching
    if (!driver_pipeline_cache) {
        vk::PipelineCacheCreateInfo cache_info{};
        try {
            driver_pipeline_cache = std::make_shared<vk::UniquePipelineCache>(
                instance.GetDevice().createPipelineCacheUnique(cache_info));
        } catch (const vk::SystemError& err) {
            LOG_ERROR(Render_Vulkan, "Failed to create pipeline cache: {}", err.what());
            return;
        }
    }

    LOG_INFO(Render_Vulkan, "Switching pipeline cache to title_id={:016X}", title_id);

    const bool flag_set = SetCacheLoadFlag(title_id);

    // Save current driver cache, if one was loaded, update program ID and load the new driver cache
#ifdef IOS
    // Checkpoint tasks and pipeline builds must finish before replacing the cache handle.
    WaitCompiler(shader_workers);
    WaitCompiler(pipeline_workers);
#endif
    if (curr_disk_cache) {
        SaveDriverPipelineDiskCache();
    }
    SetProgramID(title_id);
    LoadDriverPipelineDiskCache(stop_loading, nullptr);

    // Switch the disk shader cache after driver cache is switched
    SwitchDiskCache(title_id, stop_loading, callback);
    if (flag_set) {
        QueueClearCacheLoadFlag(title_id);
    }
}

bool PipelineCache::LoadCacheCrashed(u64 title_id) const {
    return Settings::values.use_disk_shader_cache && !load_flag_titles.contains(title_id) &&
           FileUtil::Exists(GetLoadFlagPath(title_id));
}

#if defined(IOS) && defined(HAVE_LIBRETRO)
bool PipelineCache::RebuildInterruptedCache(u64 title_id) {
    // Initial title load only, before cache workers reference these files.
    if (!LoadCacheCrashed(title_id) ||
        LibRetro::FetchVariable("AzaharRebuildInterruptedCache", "off") != "on" ||
        LibRetro::IsStopRequested()) {
        return false;
    }
    const auto remove = [](const std::string& path) {
        return !FileUtil::Exists(path) || FileUtil::Delete(path);
    };
    for (const auto* stage : {"vs", "fs", "gs", "pl"}) {
        for (const auto* suffix : {"", "_temp"}) {
            const auto path = GetTransferableDir() + DIR_SEP +
                              fmt::format("{:016X}_{}{}.vkch", title_id, stage, suffix);
            if (!remove(path)) {
                return false;
            }
        }
    }
    const auto driver = fmt::format("{}{:016X}-{:X}{:X}.bin", GetPipelineCacheDir(), title_id,
                                    instance.GetVendorID(), instance.GetDeviceID());
    if (!remove(driver) || !remove(GetLoadFlagPath(title_id))) {
        return false;
    }
    LibRetro::DisplayMessage("SHADER27 interrupted title cache cleared; rebuilding on demand");
    return true;
}
#endif

bool PipelineCache::SetCacheLoadFlag(u64 title_id) {
    // Buggy drivers can crash while building the cached pipelines, and the crash would then repeat
    // on every load. The flag lets the next load detect it and warn the user.
    if (!Settings::values.use_disk_shader_cache || !EnsureDirectories()) {
        return false;
    }
    load_flag_titles.insert(title_id);
    if (!FileUtil::CreateEmptyFile(GetLoadFlagPath(title_id))) {
        LOG_ERROR(Render_Vulkan, "Failed to create the load flag of title_id={:016X}", title_id);
        return false;
    }
    return true;
}

void PipelineCache::QueueClearCacheLoadFlag(u64 title_id) {
    pipeline_workers.QueueWork([path = GetLoadFlagPath(title_id), disk_cache = curr_disk_cache] {
        disk_cache->WaitLoadCachedPipelines();
#ifdef IOS
        if (IOSGPU::Failed()) {
            return;
        }
#endif
        FileUtil::Delete(path);
    });
}

std::string PipelineCache::GetLoadFlagPath(u64 title_id) const {
    return fmt::format("{}{:016X}-loading.flag", GetPipelineCacheDir(), title_id);
}

void PipelineCache::LoadDriverPipelineDiskCache(
    const std::atomic_bool& stop_loading, const VideoCore::DiskResourceLoadCallback& callback) {
    vk::PipelineCacheCreateInfo cache_info{};

    if (callback) {
        callback(VideoCore::LoadCallbackStage::Build, 0, 1, "Driver Pipeline Cache");
    }

    auto load_cache = [this, &cache_info, &callback](bool allow_fallback) {
        const vk::Device device = instance.GetDevice();
        try {
            driver_pipeline_cache = std::make_shared<vk::UniquePipelineCache>(
                device.createPipelineCacheUnique(cache_info));
        } catch (const vk::SystemError& err) {
            LOG_ERROR(Render_Vulkan, "Failed to create pipeline cache: {}", err.what());
            if (allow_fallback) {
                // Fall back to empty cache
                cache_info.initialDataSize = 0;
                cache_info.pInitialData = nullptr;
                try {
                    driver_pipeline_cache = std::make_shared<vk::UniquePipelineCache>(
                        device.createPipelineCacheUnique(cache_info));
                } catch (const vk::SystemError& err) {
                    LOG_ERROR(Render_Vulkan, "Failed to create fallback pipeline cache: {}",
                              err.what());
                }
            }
        }
        if (callback) {
            callback(VideoCore::LoadCallbackStage::Build, 1, 1, "Driver Pipeline Cache");
        }
    };

    // A failed/interrupted cache load must be able to create an empty driver cache.
    if (stop_loading || !Settings::values.use_disk_shader_cache || !EnsureDirectories()) {
        load_cache(false);
        return;
    }

    // Try to load existing pipeline cache for this game/device combination
    const auto cache_dir = GetPipelineCacheDir();
    const u32 vendor_id = instance.GetVendorID();
    const u32 device_id = instance.GetDeviceID();
    const u64 program_id = GetProgramID();
    const auto cache_file_path =
        fmt::format("{}{:016X}-{:X}{:X}.bin", cache_dir, program_id, vendor_id, device_id);

    std::vector<u8> cache_data;
    FileUtil::IOFile cache_file{cache_file_path, "rb"};

    if (!cache_file.IsOpen()) {
        LOG_INFO(Render_Vulkan, "No pipeline cache found for title_id={:016X}", program_id);
        load_cache(false);
        return;
    }

    const u64 cache_file_size = cache_file.GetSize();
#ifdef IOS
    if (cache_file_size < sizeof(VkPipelineCacheHeaderVersionOne) ||
        cache_file_size > 128ULL * 1024 * 1024) {
        LOG_WARNING(Render_Vulkan, "Ignoring incomplete or oversized pipeline cache");
        load_cache(false);
        return;
    }
#endif
    cache_data.resize(cache_file_size);

    if (cache_file.ReadBytes(cache_data.data(), cache_file_size) != cache_file_size) {
        LOG_ERROR(Render_Vulkan, "Error reading pipeline cache");
        load_cache(false);
        return;
    }

    if (!IsCacheValid(cache_data)) {
        LOG_WARNING(Render_Vulkan, "Pipeline cache invalid, removing");
        cache_file.Close();
        FileUtil::Delete(cache_file_path);
        load_cache(false);
        return;
    }

    LOG_INFO(Render_Vulkan, "Loading pipeline cache for title_id={:016X} with size {} KB",
             program_id, cache_file_size / 1024);

    cache_info.initialDataSize = cache_file_size;
    cache_info.pInitialData = cache_data.data();
    load_cache(true);
}

namespace {
void SavePipelineCacheSnapshot(vk::Device device, vk::PipelineCache cache, const std::string& path,
                               bool opportunistic) {
    try {
        std::vector<u8> data;
#ifdef IOS
        IOSShaderTrace::Scope trace{IOSShaderTrace::Stage::CacheSnapshot};
        {
            std::unique_lock lock{driver_pipeline_cache_mutex, std::defer_lock};
            if (opportunistic) {
                if (!lock.try_lock())
                    return;
            } else {
                lock.lock();
            }
            // Query the size first: do not allocate or write a cache that the next launch
            // would reject. The exclusive lock keeps the cache stable across both calls.
            std::size_t size = 0;
            constexpr std::size_t max_cache_size = 128ULL * 1024 * 1024;
            if (device.getPipelineCacheData(cache, &size, nullptr) != vk::Result::eSuccess ||
                size < sizeof(VkPipelineCacheHeaderVersionOne) || size > max_cache_size) {
                return;
            }
            data.resize(size);
            if (device.getPipelineCacheData(cache, &size, data.data()) != vk::Result::eSuccess ||
                size < sizeof(VkPipelineCacheHeaderVersionOne) || size > data.size()) {
                return;
            }
            data.resize(size);
        }
#else
        (void)opportunistic;
        data = device.getPipelineCacheData(cache);
#endif
        if (data.empty())
            return;
        // Keep the last valid cache if a write fails or the app is interrupted.
        const auto temporary = path + ".tmp";
        FileUtil::IOFile file{temporary, "wb"};
        if (!file.IsOpen() || file.WriteBytes(data.data(), data.size()) != data.size() ||
            !file.Flush() || !file.Close()) {
            LOG_ERROR(Render_Vulkan, "Unable to write pipeline cache checkpoint");
            return;
        }
        if (!FileUtil::Rename(temporary, path)) {
            LOG_ERROR(Render_Vulkan, "Unable to replace pipeline cache");
            return;
        }
        LOG_INFO(Render_Vulkan, "Saved pipeline cache ({} KiB)", data.size() / 1024);
    } catch (const std::exception& error) {
        LOG_WARNING(Render_Vulkan, "Pipeline cache snapshot failed: {}", error.what());
    }
}
} // namespace

void PipelineCache::SaveDriverPipelineDiskCache() {
    if (!Settings::values.use_disk_shader_cache || !driver_pipeline_cache) {
        return;
    }
    const auto path = fmt::format("{}{:016X}-{:X}{:X}.bin", GetPipelineCacheDir(), GetProgramID(),
                                  instance.GetVendorID(), instance.GetDeviceID());
    SavePipelineCacheSnapshot(instance.GetDevice(), **driver_pipeline_cache, path, false);
}

#ifdef IOS
void PipelineCache::MaybeCheckpointDriverPipelineCache() {
    // Check the clock only occasionally in the hot draw path.
    if ((++cache_checkpoint_draws & 1023) != 0)
        return;
    const auto now = std::chrono::steady_clock::now();
    if (now < next_cache_checkpoint || !Settings::values.use_disk_shader_cache ||
        !driver_pipeline_cache || !shader_workers.IsIdle() || !pipeline_workers.IsIdle() ||
        cache_checkpoint_pending.exchange(true))
        return;
    next_cache_checkpoint = now + std::chrono::seconds(30);
    const auto path = fmt::format("{}{:016X}-{:X}{:X}.bin", GetPipelineCacheDir(), GetProgramID(),
                                  instance.GetVendorID(), instance.GetDeviceID());
    const auto device = instance.GetDevice();
    const auto cache = driver_pipeline_cache;
    pipeline_workers.QueueWork([this, device, cache, path] {
        SavePipelineCacheSnapshot(device, **cache, path, true);
        cache_checkpoint_pending.store(false);
    });
}
#endif

void PipelineCache::LoadDiskCache(const std::atomic_bool& stop_loading,
                                  const VideoCore::DiskResourceLoadCallback& callback) {

#if defined(IOS) && defined(HAVE_LIBRETRO)
    // Only at a cache replacement, not on the gameplay path. Retire all
    // recorded commands and submitted GPU uses before freeing their pipelines.
    if (curr_disk_cache) {
        scheduler.WaitWorker();
        scheduler.Finish();
        current_pipeline = nullptr;
        scheduler.MakeDirty(StateFlags::Pipeline | StateFlags::DescriptorSets);
    }
#endif
    disk_caches.clear();
    curr_disk_cache =
        disk_caches.emplace_back(std::make_shared<ShaderDiskCache>(*this, GetProgramID()));

    curr_disk_cache->Init(stop_loading, callback);
}

void PipelineCache::SwitchDiskCache(u64 title_id, const std::atomic_bool& stop_loading,
                                    const VideoCore::DiskResourceLoadCallback& callback) {
    // NOTE: curr_disk_cache can be null if emulation restarted without calling
    // LoadDefaultDiskResources

    // Check if the current cache is for the specified TID.
    if (curr_disk_cache && curr_disk_cache->GetProgramID() == title_id) {
        return;
    }

#if defined(IOS) && defined(HAVE_LIBRETRO)
    if (curr_disk_cache) {
        scheduler.WaitWorker();
        scheduler.Finish();
        current_pipeline = nullptr;
        scheduler.MakeDirty(StateFlags::Pipeline | StateFlags::DescriptorSets);
    }
#endif
    // Search for an existing manager
    size_t new_pos = 0;
    for (new_pos = 0; new_pos < disk_caches.size(); new_pos++) {
        if (disk_caches[new_pos]->GetProgramID() == title_id) {
            break;
        }
    }
    // Manager does not exist, create it and append to the end
    if (new_pos >= disk_caches.size()) {
        new_pos = disk_caches.size();
        auto& new_manager =
            disk_caches.emplace_back(std::make_shared<ShaderDiskCache>(*this, title_id));

        new_manager->Init(stop_loading, callback);
    }

    auto is_applet = [](u64 tid) {
        constexpr u32 APPLET_TID_HIGH = 0x00040030;
        return static_cast<u32>(tid >> 32) == APPLET_TID_HIGH;
    };

    bool prev_applet = curr_disk_cache ? is_applet(curr_disk_cache->GetProgramID()) : false;
    bool new_applet = is_applet(disk_caches[new_pos]->GetProgramID());
    curr_disk_cache = disk_caches[new_pos];

    if (prev_applet) {
        // If we came from an applet, clean up all other applets
        for (auto it = disk_caches.begin(); it != disk_caches.end();) {
            if (it == disk_caches.begin() || *it == curr_disk_cache ||
                !is_applet((*it)->GetProgramID())) {
                it++;
                continue;
            }
            it = disk_caches.erase(it);
        }
    }
    if (!new_applet) {
        // If we are going into a non-applet, clean up everything
        for (auto it = disk_caches.begin(); it != disk_caches.end();) {
            if (it == disk_caches.begin() || *it == curr_disk_cache) {
                it++;
                continue;
            }
            it = disk_caches.erase(it);
        }
    }
}

PipelineCache::BindResult PipelineCache::BindPipeline(PipelineInfo& info, bool wait_built) {
    MICROPROFILE_SCOPE(Vulkan_Bind);

    for (u32 i = 0; i < MAX_SHADER_STAGES; i++) {
        info.state.shader_ids[i] = shader_hashes[i];
    }

    GraphicsPipeline* const pipeline = curr_disk_cache->GetPipeline(info);
    if (!pipeline->IsDone() && !pipeline->TryBuild(wait_built)) {
        return wait_built ? BindResult::FailedRequired : BindResult::SkipOptional;
    }
#ifdef IOS
    if (pipeline->IsDone() && (!pipeline->IsReady() || !pipeline->Handle())) {
        return BindResult::FailedRequired;
    }
    IOSGPU::Check();
#endif
#if defined(IOS) && !defined(HAVE_LIBRETRO)
    // The iOS LibRetro driver cache is saved at orderly stop/title switch.
    // Avoid live cache serialization competing with GPU work or new shaders.
    if (pipeline->IsDone()) {
        MaybeCheckpointDriverPipelineCache();
    }
#endif

    const bool is_dirty = scheduler.IsStateDirty(StateFlags::Pipeline);
    const bool pipeline_dirty = (current_pipeline != pipeline) || is_dirty;
    scheduler.Record([this, is_dirty, pipeline_dirty, pipeline,
                      current_dynamic = current_info.dynamic_info, dynamic = info.dynamic_info,
                      descriptor_sets = bound_descriptor_sets, offsets = offsets,
                      current_rasterization = current_info.state.rasterization,
                      current_depth_stencil = current_info.state.depth_stencil,
                      rasterization = info.state.rasterization,
                      depth_stencil = info.state.depth_stencil,
                      current_vertex_layout = current_info.state.vertex_layout,
                      vertex_layout = info.state.vertex_layout,
                      current_blending = current_info.state.blending,
                      blending = info.state.blending,
                      current_write_mask = current_info.GetFinalColorWriteMask(instance),
                      write_mask =
                          info.GetFinalColorWriteMask(instance)](vk::CommandBuffer cmdbuf) {
        if (pipeline_dirty) {
            if (!pipeline->IsDone()) {
                const u64 wait_start = RewindBoxPerf::NowNs();
#ifdef IOS
                IOSShaderTrace::Scope trace{IOSShaderTrace::Stage::PipelineWait};
                const auto deadline = pipeline->BuildDeadline();
#if defined(HAVE_LIBRETRO)
                const auto pipeline_start = AZFlight::ClockNs();
                AZFlight::Mark(AZFlight::PipelineStartNs, pipeline_start);
                scheduler.SetWorkerDependency(deadline);
#endif
                const bool done = deadline == std::chrono::steady_clock::time_point{}
                                      ? pipeline->WaitDoneFor(ShaderSafety::CompileWaitLimit)
                                      : pipeline->WaitDoneUntil(deadline);
                if (!done) {
                    IOSGPU::FailAndPark(IOSGPU::Failure::ShaderWait);
                }
#if defined(HAVE_LIBRETRO)
                scheduler.SetWorkerDependency({});
                AZFlight::FinishWait(AZFlight::PipelineStartNs, AZFlight::PipelineLastUs,
                                     AZFlight::PipelineMaxUs, AZFlight::ClockNs() - pipeline_start);
#endif
#else
                pipeline->WaitDone();
#endif
                if (wait_start != 0) {
                    RewindBoxPerf::pipeline_wait_ns.fetch_add(RewindBoxPerf::NowNs() - wait_start,
                                                              std::memory_order_relaxed);
                }
            }
#ifdef IOS
            IOSGPU::Check();
            if (!pipeline->IsReady() || !pipeline->Handle()) {
                IOSGPU::FailAndPark(IOSGPU::Failure::PipelineCompile);
            }
#endif
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, pipeline->Handle());
        }

        const bool reset_dynamic = is_dirty || pipeline_dirty;
        if (dynamic.viewport != current_dynamic.viewport || reset_dynamic) {
            const vk::Viewport vk_viewport = {
                .x = static_cast<f32>(dynamic.viewport.left),
                .y = static_cast<f32>(dynamic.viewport.top),
                .width = static_cast<f32>(dynamic.viewport.GetWidth()),
                .height = static_cast<f32>(dynamic.viewport.GetHeight()),
                .minDepth = 0.f,
                .maxDepth = 1.f,
            };
            cmdbuf.setViewport(0, vk_viewport);
        }

        if (dynamic.scissor != current_dynamic.scissor || reset_dynamic) {
            const vk::Rect2D scissor = {
                .offset{
                    .x = static_cast<s32>(dynamic.scissor.left),
                    .y = static_cast<s32>(dynamic.scissor.bottom),
                },
                .extent{
                    .width = dynamic.scissor.GetWidth(),
                    .height = dynamic.scissor.GetHeight(),
                },
            };
            cmdbuf.setScissor(0, scissor);
        }

        if (dynamic.stencil_compare_mask != current_dynamic.stencil_compare_mask || reset_dynamic) {
            cmdbuf.setStencilCompareMask(vk::StencilFaceFlagBits::eFrontAndBack,
                                         dynamic.stencil_compare_mask);
        }

        if (dynamic.stencil_write_mask != current_dynamic.stencil_write_mask || reset_dynamic) {
            cmdbuf.setStencilWriteMask(vk::StencilFaceFlagBits::eFrontAndBack,
                                       dynamic.stencil_write_mask);
        }

        if (dynamic.stencil_reference != current_dynamic.stencil_reference || reset_dynamic) {
            cmdbuf.setStencilReference(vk::StencilFaceFlagBits::eFrontAndBack,
                                       dynamic.stencil_reference);
        }

        if (dynamic.blend_color != current_dynamic.blend_color || reset_dynamic) {
            const Common::Vec4f color = PicaToVK::ColorRGBA8(dynamic.blend_color);
            cmdbuf.setBlendConstants(color.AsArray());
        }

        if (instance.IsExtendedDynamicStateSupported()) {
            const bool needs_flip =
                rasterization.flip_viewport != current_rasterization.flip_viewport;
            if (rasterization.cull_mode != current_rasterization.cull_mode || needs_flip ||
                reset_dynamic) {
                cmdbuf.setCullModeEXT(
                    PicaToVK::CullMode(rasterization.cull_mode, rasterization.flip_viewport));
                cmdbuf.setFrontFaceEXT(PicaToVK::FrontFace(rasterization.cull_mode));
            }

            if (depth_stencil.depth_compare_op != current_depth_stencil.depth_compare_op ||
                reset_dynamic) {
                cmdbuf.setDepthCompareOpEXT(PicaToVK::CompareFunc(depth_stencil.depth_compare_op));
            }

            if (depth_stencil.depth_test_enable != current_depth_stencil.depth_test_enable ||
                reset_dynamic) {
                cmdbuf.setDepthTestEnableEXT(depth_stencil.depth_test_enable);
            }

            if (depth_stencil.depth_write_enable != current_depth_stencil.depth_write_enable ||
                reset_dynamic) {
                cmdbuf.setDepthWriteEnableEXT(depth_stencil.depth_write_enable);
            }

            if (rasterization.topology != current_rasterization.topology || reset_dynamic) {
                cmdbuf.setPrimitiveTopologyEXT(PicaToVK::PrimitiveTopology(rasterization.topology));
            }

            if (depth_stencil.stencil_test_enable != current_depth_stencil.stencil_test_enable ||
                reset_dynamic) {
                cmdbuf.setStencilTestEnableEXT(depth_stencil.stencil_test_enable);
            }

            if (depth_stencil.stencil_fail_op != current_depth_stencil.stencil_fail_op ||
                depth_stencil.stencil_pass_op != current_depth_stencil.stencil_pass_op ||
                depth_stencil.stencil_depth_fail_op !=
                    current_depth_stencil.stencil_depth_fail_op ||
                depth_stencil.stencil_compare_op != current_depth_stencil.stencil_compare_op ||
                reset_dynamic) {
                cmdbuf.setStencilOpEXT(vk::StencilFaceFlagBits::eFrontAndBack,
                                       PicaToVK::StencilOp(depth_stencil.stencil_fail_op),
                                       PicaToVK::StencilOp(depth_stencil.stencil_pass_op),
                                       PicaToVK::StencilOp(depth_stencil.stencil_depth_fail_op),
                                       PicaToVK::CompareFunc(depth_stencil.stencil_compare_op));
            }
        }

        if (instance.IsVertexInputDynamicStateSupported() &&
            (std::memcmp(&vertex_layout, &current_vertex_layout, sizeof(VertexLayout)) != 0 ||
             reset_dynamic)) {
            const auto vertex_input = MakeVertexInputState(instance, vertex_layout);
            cmdbuf.setVertexInputEXT(vertex_input.binding_count, vertex_input.bindings.data(),
                                     vertex_input.attribute_count, vertex_input.attributes.data());
        }
        if (instance.IsDynamicBlendEquationSupported() &&
            (blending.value != current_blending.value || reset_dynamic)) {
            cmdbuf.setColorBlendEquationEXT(0, MakeBlendEquation(blending));
        }
        if (instance.IsDynamicColorWriteMaskSupported() &&
            (write_mask != current_write_mask || reset_dynamic)) {
            cmdbuf.setColorWriteMaskEXT(0, static_cast<vk::ColorComponentFlags>(write_mask));
        }

        cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *pipeline_layout, 0,
                                  descriptor_sets, offsets);
    });

    current_info = info;
    current_pipeline = pipeline;
    scheduler.MarkStateNonDirty(StateFlags::Pipeline | StateFlags::DescriptorSets);

    return BindResult::Ready;
}

ExtraVSConfig PipelineCache::CalcExtraConfig(const PicaVSConfig& config) {
    auto res = ExtraVSConfig();

    // Enable the geometry-shader only if we are actually doing per-fragment lighting
    // and care about proper quaternions. Otherwise just use standard vertex+fragment shaders.
    // We also don't need the geometry shader if we have the barycentric extension.
    const bool use_geometry_shader = instance.UseGeometryShaders() &&
                                     !config.state.lighting_disable &&
                                     !instance.IsFragmentShaderBarycentricSupported();

    res.use_clip_planes = instance.IsShaderClipDistanceSupported();
    res.use_geometry_shader = use_geometry_shader;
    res.sanitize_mul = profile.enable_accurate_mul;
    res.separable_shader = true;
    res.load_flags.fill(AttribLoadFlags::Float);

    for (u32 i = 0; i < config.state.used_input_vertex_attributes; i++) {
        const auto& attr = config.state.input_vertex_attributes[i];
        const u32 location = attr.location;
        const Pica::PipelineRegs::VertexAttributeFormat type =
            static_cast<Pica::PipelineRegs::VertexAttributeFormat>(attr.type);
        const FormatTraits& traits = instance.GetTraits(type, attr.size);
        AttribLoadFlags& flags = res.load_flags[location];

        if (traits.needs_conversion) {
            flags = MakeAttribLoadFlag(type);
        }
        if (traits.needs_emulation) {
            flags |= AttribLoadFlags::ZeroW;
        }
    }

    return res;
}

bool PipelineCache::UseProgrammableVertexShader(const Pica::RegsInternal& regs,
                                                Pica::ShaderSetup& setup,
                                                const VertexLayout& layout) {

    auto res = curr_disk_cache->UseProgrammableVertexShader(regs, setup, layout);

    if (res.has_value()) {
        current_shaders[ProgramType::VS] = (*res).second.shader;
        shader_hashes[ProgramType::VS] = (*res).first;
        vertex_program_id = (*res).second.program_id;
        return true;
    }

    return false;
}

void PipelineCache::UseTrivialVertexShader() {
    current_shaders[ProgramType::VS] = &trivial_vertex_shader;
    shader_hashes[ProgramType::VS] = 0;
    vertex_program_id = 0;
}

bool PipelineCache::UseFixedGeometryShader(const Pica::RegsInternal& regs) {

    auto res = curr_disk_cache->UseFixedGeometryShader(regs);

    if (res.has_value()) {
        current_shaders[ProgramType::GS] = (*res).second;
        shader_hashes[ProgramType::GS] = (*res).first;
        return true;
    }

    return false;
}

void PipelineCache::UseTrivialGeometryShader() {
    current_shaders[ProgramType::GS] = nullptr;
    shader_hashes[ProgramType::GS] = 0;
}

void PipelineCache::UseFragmentShader(const Pica::Shader::FSConfig& config,
                                      const Pica::Shader::UserConfig& user) {

    auto res = curr_disk_cache->UseFragmentShader(config, user);

    if (res.has_value()) {
        current_shaders[ProgramType::FS] = (*res).second;
        shader_hashes[ProgramType::FS] = (*res).first;
    }
}

void PipelineCache::QueryBlendEmulation(const Pica::RegsInternal& regs, bool& rgb_emulation,
                                        bool& alpha_emulation, bool& destination_required) const {
    Pica::Shader::FramebufferConfig framebuffer_config{regs};
    framebuffer_config.ApplyProfile(profile);
    rgb_emulation = framebuffer_config.requested_rgb_blend.RequiresMinMaxEmulation();
    alpha_emulation = framebuffer_config.requested_alpha_blend.RequiresMinMaxEmulation();
    destination_required = (rgb_emulation || alpha_emulation) &&
                           (profile.vk_disable_spirv_optimizer ||
                            framebuffer_config.requested_rgb_blend.NeedsDestinationColor() ||
                            framebuffer_config.requested_alpha_blend.NeedsDestinationColor());
}

bool PipelineCache::IsCacheValid(std::span<const u8> data) const {
    if (data.size() < sizeof(vk::PipelineCacheHeaderVersionOne)) {
        LOG_ERROR(Render_Vulkan, "Pipeline cache failed validation: Invalid header");
        return false;
    }

    vk::PipelineCacheHeaderVersionOne header;
    std::memcpy(&header, data.data(), sizeof(header));
    if (header.headerSize < sizeof(header) || header.headerSize > data.size()) {
        LOG_ERROR(Render_Vulkan, "Pipeline cache failed validation: Invalid header length");
        return false;
    }

    if (header.headerVersion != vk::PipelineCacheHeaderVersion::eOne) {
        LOG_ERROR(Render_Vulkan, "Pipeline cache failed validation: Invalid header version");
        return false;
    }

    if (u32 vendor_id = instance.GetVendorID(); header.vendorID != vendor_id) {
        LOG_ERROR(
            Render_Vulkan,
            "Pipeline cache failed validation: Incorrect vendor ID (file: {:#X}, device: {:#X})",
            header.vendorID, vendor_id);
        return false;
    }

    if (u32 device_id = instance.GetDeviceID(); header.deviceID != device_id) {
        LOG_ERROR(
            Render_Vulkan,
            "Pipeline cache failed validation: Incorrect device ID (file: {:#X}, device: {:#X})",
            header.deviceID, device_id);
        return false;
    }

    if (header.pipelineCacheUUID != instance.GetPipelineCacheUUID()) {
        LOG_ERROR(Render_Vulkan, "Pipeline cache failed validation: Incorrect UUID");
        return false;
    }

    return true;
}

bool PipelineCache::EnsureDirectories() const {
    const auto create_dir = [](const std::string& dir) {
        if (!FileUtil::CreateDir(dir)) {
            LOG_ERROR(Render_Vulkan, "Failed to create directory={}", dir);
            return false;
        }

        return true;
    };

    return create_dir(FileUtil::GetUserPath(FileUtil::UserPath::ShaderDir)) &&
           create_dir(GetVulkanDir()) && create_dir(GetPipelineCacheDir()) &&
           create_dir(GetTransferableDir());
}

std::string PipelineCache::GetVulkanDir() const {
    return FileUtil::GetUserPath(FileUtil::UserPath::ShaderDir) + "vulkan" + DIR_SEP;
}

std::string PipelineCache::GetPipelineCacheDir() const {
    return GetVulkanDir() + "pipeline" + DIR_SEP;
}

std::string PipelineCache::GetTransferableDir() const {
    return GetVulkanDir() + DIR_SEP + "transferable";
}

} // namespace Vulkan
