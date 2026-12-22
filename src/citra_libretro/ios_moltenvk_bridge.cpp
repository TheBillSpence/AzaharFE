// Copyright 2026 AzaharFE contributors
// Licensed under GPLv3 or any later version.
//
// First-stage MoltenVK frontend for Azahar's existing libretro Vulkan PICA200
// renderer. The GPU renders into an offscreen Vulkan image; this bridge reads
// it back to the existing UIImage UI. A bounded staging ring allows the CPU
// to consume completed frames without waiting after every submission.
#include "citra_libretro/ios_moltenvk_bridge.h"

#if defined(IOS) && defined(ENABLE_VULKAN)
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>
#include <vulkan/vulkan.h>
#if defined(__APPLE__)
#include <vulkan/vulkan_metal.h>
#include "citra_libretro/ios_native_metal.h"
#include "core/arm/aot/session.h"
#endif
#include "citra_libretro/ios_flight_recorder.h"
#include "citra_libretro/ios_frame_health.h"
#include "citra_libretro/ios_game_profile.h"
#include "libretro_vulkan.h"
#include "video_core/renderer_vulkan/ios_gpu_health.h"

namespace {
namespace GPU = Vulkan::IOSGPU;

// Avoid holding an emulation thread forever waiting for another host queue owner.
void LockGPUQueue(std::timed_mutex& mutex) {
    GPU::Check();
    if (!mutex.try_lock() && !mutex.try_lock_for(GPU::WaitLimit)) {
        GPU::FailAndPark(GPU::Failure::QueueLock);
    }
    if (GPU::Failed()) {
        mutex.unlock();
        GPU::Park();
    }
}

struct GPUQueueGuard {
    explicit GPUQueueGuard(std::timed_mutex& mutex_) : mutex{mutex_} {
        LockGPUQueue(mutex);
    }
    ~GPUQueueGuard() {
        mutex.unlock();
    }
    std::timed_mutex& mutex;
};

#if defined(__APPLE__)
// Observed by the gameplay watchdog. Never acquire a Vulkan lock to sample it.
std::atomic<AZFlight::Record*> flight_record{nullptr};
struct FlightStage {
    explicit FlightStage(AZFlight::Slot slot_) : slot{slot_} {}
    std::atomic<unsigned> value{0};
    AZFlight::Slot slot;
    void store(unsigned stage, std::memory_order order) {
        value.store(stage, order);
        AZFlight::Put(flight_record.load(std::memory_order_relaxed), slot, stage);
    }
    unsigned load(std::memory_order order) const {
        return value.load(order);
    }
};
FlightStage present_stage{AZFlight::MetalProducer};
FlightStage async_worker_stage{AZFlight::MetalWorker};
FlightStage async_submit_stage{AZFlight::MetalSubmit};
std::atomic<unsigned> accepted_presentations{0};
struct PresentStats {
    std::atomic<unsigned> busy{}, no_slot{}, requested{}, retries{}, exhausted{}, scheduled{};
    AZPresentStats Take() {
        return {busy.exchange(0),    no_slot.exchange(0),   requested.exchange(0),
                retries.exchange(0), exhausted.exchange(0), scheduled.exchange(0)};
    }
} present_stats;
std::atomic<bool> presentation_suspended{false};
#if defined(AZAHAR_IOS_MOLTENVK_BRIDGE)
thread_local void* present_scheduler = nullptr;
thread_local bool defer_present = false;
thread_local bool defer_render_flush = false;
#endif
struct PresentStageScope {
    ~PresentStageScope() {
        present_stage.store(0, std::memory_order_relaxed);
    }
};
#endif
struct StagingSlot {
    VkCommandBuffer command = VK_NULL_HANDLE;
    VkFence copied = VK_NULL_HANDLE;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDeviceSize capacity = 0;
    void* mapped = nullptr;
    bool coherent = false;
    bool pending = false;
    std::uint64_t serial = 0;
    unsigned width = 0;
    unsigned height = 0;
    VkFormat format = VK_FORMAT_UNDEFINED;
    std::chrono::steady_clock::time_point submitted{};
};

struct Context {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice gpu = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    std::uint32_t queue_family = 0;
    VkCommandPool command_pool = VK_NULL_HANDLE;
    std::array<StagingSlot, 3> slots{};
    std::uint64_t serial = 0;
    bool device_failed = false;
    std::uint64_t delivered_serial = 0;
    bool asynchronous = false;
    unsigned width = 0;
    unsigned height = 0;
    VkImage image = VK_NULL_HANDLE;
    VkImageLayout image_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkFormat image_format = VK_FORMAT_UNDEFINED;
    retro_hw_render_interface_vulkan interface{};
    std::timed_mutex queue_mutex;
    std::vector<std::uint8_t> pixels;
#if defined(__APPLE__)
    void* metal_layer = nullptr;
    bool async_present = true;
    bool split_present = false;
    VkQueue presentation_queue = VK_NULL_HANDLE;
    std::timed_mutex presentation_mutex;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkExtent2D extent{};
    VkFormat surface_format = VK_FORMAT_UNDEFINED;
    VkFilter present_filter = VK_FILTER_NEAREST;
    unsigned requested_width = 0, requested_height = 0;
    bool rebuild_surface = false;
    struct PresentSlot {
        VkCommandBuffer command = VK_NULL_HANDLE;
        VkSemaphore acquired = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        VkFence acquire_fence = VK_NULL_HANDLE;
        bool acquisition_pending = false;
        bool pending = false;
    };
    std::array<PresentSlot, LibRetro::IOSGame::BlitSlots> present_slots{};
    std::vector<VkImage> present_images;
    std::vector<VkSemaphore> present_ready;
    using AsyncPhase = LibRetro::AsyncPresentationPhase;
    std::mutex async_mutex;
    std::condition_variable async_cv;
    std::thread async_thread;
    AsyncPhase async_phase = AsyncPhase::Idle;
    bool async_stop = false;
    bool async_exited = false;
    bool async_rebuild = false;
    PresentSlot* async_slot = nullptr;
    PresentSlot* async_next = nullptr;
    uint32_t async_index = 0;
#endif
} state;

#if defined(__APPLE__) && defined(AZAHAR_IOS_MOLTENVK_BRIDGE)
// The scheduler issues an ordered fence after Vulkan has submitted a frame.
// A private worker waits for the fence, composites directly from the Metal
// backing texture, and returns that image to the render pool on completion.
// Only the producer adds leases. No driver calls under the handoff mutex.
struct Compositor {
    unsigned mode{}, count{2}, source{}, held{}, pending{}, history{NativeMetal::None};
    unsigned head{}, ready{}, timeouts{};
    bool stop{};
    std::atomic<unsigned> epoch{}, failed{}, width{}, height{};
    uint64_t real{}, extra{}, peak{};
    std::atomic<uint64_t> dropped{};
    PFN_vkExportMetalObjectsEXT export_metal{};
    NativeMetal::Pacer pacer{};
    std::array<NativeMetal::Frame, NativeMetal::Slots> frames{};
    std::array<unsigned, NativeMetal::Slots> queue{};
    std::mutex mutex;
    std::condition_variable cv;
    std::thread worker;

    static void Log(AZFlight::Slot key, uint64_t value) {
        AZFlight::Put(flight_record.load(std::memory_order_relaxed), key, value);
    }
    void Fail(unsigned reason) {
        unsigned empty = 0;
        if (failed.compare_exchange_strong(empty, reason))
            Log(AZFlight::CompositeFallback, reason);
    }
    void Drop() {
        Log(AZFlight::CompositeDropped, ++dropped);
    }

    void Work() {
        std::unique_lock lock{mutex};
        while (true) {
            cv.wait(lock, [&] { return ready || stop; });
            if (!ready && stop)
                return;
            const unsigned slot = queue[head];
            head = (head + 1) % NativeMetal::Slots;
            --ready;
            auto& frame = frames[slot];
            lock.unlock();
            Log(AZFlight::CompositeStage, 2);
            const auto before = AZFlight::ClockNs();
            if (vkWaitForFences(state.device, 1, &state.present_slots[slot].fence, VK_TRUE,
                                GPU::WaitNanoseconds) != VK_SUCCESS) {
                GPU::FailAndPark(GPU::Failure::FenceWait);
            }
            const auto start = AZFlight::ClockNs();
            Log(AZFlight::CompositeWaitUs, (start - before) / 1000);
            lock.lock();
            const bool backlog = pending > 1;
            lock.unlock();
            bool keep = false;
            if (!failed.load() && !presentation_suspended.load() && frame.epoch == epoch.load()) {
                Log(AZFlight::CompositeStage, 3);
                const auto* prev = history == NativeMetal::None ? nullptr : &frames[history];
                const bool blend = mode == 2 && pacer.Midpoint(frame, prev, backlog);
                bool added = false;
                unsigned w{}, h{};
                const auto result = NativeMetal::Render(frame, blend ? prev : nullptr, added, w, h);
                const auto cost = (AZFlight::ClockNs() - start) / 1000;
                Log(AZFlight::CompositeDrawUs, cost);
                peak = std::max<uint64_t>(peak, cost);
                Log(AZFlight::CompositePeakUs, peak);
                if (added)
                    Log(AZFlight::CompositeExtra, ++extra);
                if (result == NativeMetal::Ok) {
                    width.store(w);
                    height.store(h);
                    timeouts = 0;
                    keep = mode == 2 && frame.epoch == epoch.load();
                    Log(AZFlight::CompositeReal, ++real);
                    accepted_presentations.fetch_add(1, std::memory_order_release);
                } else {
                    Drop();
                    if (result != NativeMetal::Drawable || ++timeouts >= 3)
                        Fail(result);
                }
            } else {
                Drop();
            }
            lock.lock();
            if (history != NativeMetal::None)
                held &= ~(1u << history);
            history = keep ? slot : NativeMetal::None;
            if (!keep)
                held &= ~(1u << slot);
            --pending;
            Log(AZFlight::CompositeLeases, held);
            Log(AZFlight::CompositeStage, pending ? 1 : 0);
            cv.notify_all();
        }
    }

    void Start() {
        if (!mode || !state.surface || !state.split_present || !state.async_present)
            return;
        Log(AZFlight::CompositeMode, mode);
        export_metal = reinterpret_cast<PFN_vkExportMetalObjectsEXT>(
            vkGetDeviceProcAddr(state.device, "vkExportMetalObjectsEXT"));
        if (!azahar_ios_vk_can_export() || !export_metal) {
            Fail(NativeMetal::NoExport);
            return;
        }
        const auto shader = NativeMetal::Open(state.metal_layer);
        Log(AZFlight::CompositeShader, shader);
        if (!shader) {
            Fail(NativeMetal::NoPipeline);
            return;
        }
        try {
            worker = std::thread([this] { Work(); });
        } catch (...) {
            NativeMetal::Close();
            Fail(NativeMetal::NoQueue);
            return;
        }
        count = mode == 2 ? 4 : 3;
        static_assert(NativeMetal::Slots <= LibRetro::IOSGame::BlitSlots);
    }

    bool Drain(bool close) {
        if (!worker.joinable())
            return true;
        std::unique_lock lock{mutex};
        if (!cv.wait_for(lock, GPU::WaitLimit, [&] { return !pending; }))
            return false;
        history = NativeMetal::None;
        held = 0;
        pacer = {};
        frames = {};
        Log(AZFlight::CompositeLeases, 0);
        if (close) {
            stop = true;
            cv.notify_all();
            lock.unlock();
            worker.join();
            NativeMetal::Close();
        }
        return true;
    }
    void Shutdown() {
        if (!Drain(true))
            GPU::FailAndPark(GPU::Failure::WorkerDrain);
        stop = false;
        mode = head = ready = source = timeouts = 0;
        count = 2;
        real = extra = peak = 0;
        dropped.store(0);
        failed.store(0);
        width.store(0);
        height.store(0);
        export_metal = nullptr;
    }
    unsigned Choose(unsigned start) {
        if (!worker.joinable())
            return start;
        std::lock_guard lock{mutex};
        return NativeMetal::Next(start, held, count);
    }

    void Submitted(unsigned slot) {
        const VkFence fence = state.present_slots[slot].fence;
        {
            GPUQueueGuard lock{state.queue_mutex};
            if (vkResetFences(state.device, 1, &fence) != VK_SUCCESS ||
                vkQueueSubmit(state.queue, 0, nullptr, fence) != VK_SUCCESS)
                GPU::FailAndPark(GPU::Failure::QueueSubmit);
        }
        std::lock_guard lock{mutex};
        queue[(head + ready) % NativeMetal::Slots] = slot;
        ++ready;
        cv.notify_one();
    }

    // -1 selects the existing split presenter for this and later frames.
    int Try(unsigned w, unsigned h, const float* rects, unsigned n) {
        if (!worker.joinable())
            return -1;
        const auto& cpu = Core::AOT::session;
        // Exported screen images are independent of the CPU backend. A
        // rejected live AOT image still disables its experimental presentation.
        if ((cpu.HasPack() && (!cpu.accelerated || !cpu.table || cpu.Stale())) ||
            !present_scheduler || !defer_present)
            Fail(NativeMetal::InvalidPack);
        if (!failed.load()) {
            std::unique_lock lock{mutex};
            if (!NativeMetal::CanPin(source, held, count)) {
                Drop();
                return 0;
            }
            lock.unlock();
            VkExportMetalTextureInfoEXT texture{VK_STRUCTURE_TYPE_EXPORT_METAL_TEXTURE_INFO_EXT};
            texture.image = state.image;
            texture.plane = VK_IMAGE_ASPECT_COLOR_BIT;
            VkExportMetalObjectsInfoEXT info{VK_STRUCTURE_TYPE_EXPORT_METAL_OBJECTS_INFO_EXT};
            info.pNext = &texture;
            export_metal(state.device, &info);
            if (!texture.mtlTexture) {
                Fail(NativeMetal::NoTexture);
            } else {
                auto& frame = frames[source];
                frame = {texture.mtlTexture, AZFlight::ClockNs(), epoch.load(), w, h, n};
                std::copy_n(rects, n * 8, frame.rect.begin());
                lock.lock();
                held |= 1u << source;
                if (!pending++)
                    Log(AZFlight::CompositeStage, 1);
                Log(AZFlight::CompositeLeases, held);
                lock.unlock();
                ++present_stats.scheduled;
                azahar_ios_vk_schedule_present(
                    present_scheduler,
                    [](void* p, void*, unsigned i) { static_cast<Compositor*>(p)->Submitted(i); },
                    this, nullptr, source);
                return 1;
            }
        }
        if (!Drain(true))
            GPU::FailAndPark(GPU::Failure::WorkerDrain);
        return -1;
    }
} compositor;
#endif

bool HasInstanceExtension(const char* name) {
    std::uint32_t count = 0;
    if (vkEnumerateInstanceExtensionProperties(nullptr, &count, nullptr) != VK_SUCCESS)
        return false;
    std::vector<VkExtensionProperties> available(count);
    if (vkEnumerateInstanceExtensionProperties(nullptr, &count, available.data()) != VK_SUCCESS)
        return false;
    return std::any_of(available.begin(), available.end(), [name](const auto& extension) {
        return std::strcmp(extension.extensionName, name) == 0;
    });
}

// Only the emulation owner thread selects and publishes source slots.
std::uint32_t source_sync_index = 0;

void SetImage(void*, const retro_vulkan_image* image, unsigned num_semaphores, const VkSemaphore*,
              std::uint32_t) {
    // The current Azahar presenter passes no external semaphores. Reject
    // unsupported ownership transitions rather than reading unfinished data.
    if (!image || num_semaphores != 0) {
        state.image = VK_NULL_HANDLE;
        return;
    }
    state.image = image->create_info.image;
    state.image_layout = image->image_layout;
    state.image_format = image->create_info.format;
#if defined(__APPLE__) && defined(AZAHAR_IOS_MOLTENVK_BRIDGE)
    compositor.source = source_sync_index;
    source_sync_index = (source_sync_index + 1) % compositor.count;
#endif
}

void LockQueue(void*) {
    LockGPUQueue(state.queue_mutex);
}

void UnlockQueue(void*) {
    state.queue_mutex.unlock();
}

std::uint32_t GetSyncIndex(void*) {
#if defined(__APPLE__) && defined(AZAHAR_IOS_MOLTENVK_BRIDGE)
    source_sync_index = compositor.Choose(source_sync_index);
#endif
    return source_sync_index;
}

std::uint32_t GetSyncMask(void*) {
#if defined(__APPLE__) && defined(AZAHAR_IOS_MOLTENVK_BRIDGE)
    return (1u << compositor.count) - 1u;
#else
    return 1;
#endif
}

void WaitSyncIndex(void*) {
    // Producer and staging copies are ordered on the same queue; the copy
    // restores the image layout before subsequent rendering. No host wait here.
}

bool CreateStagingBuffer(VkDeviceSize size, VkBuffer& buffer, VkDeviceMemory& memory,
                         bool& coherent) {
    VkBufferCreateInfo create{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    create.size = size;
    create.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    create.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(state.device, &create, nullptr, &buffer) != VK_SUCCESS)
        return false;

    VkMemoryRequirements requirements{};
    vkGetBufferMemoryRequirements(state.device, buffer, &requirements);
    VkPhysicalDeviceMemoryProperties properties{};
    vkGetPhysicalDeviceMemoryProperties(state.gpu, &properties);

    std::uint32_t choice = UINT32_MAX;
    for (std::uint32_t index = 0; index < properties.memoryTypeCount; ++index) {
        if ((requirements.memoryTypeBits & (1u << index)) == 0)
            continue;
        const auto flags = properties.memoryTypes[index].propertyFlags;
        if ((flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) == 0)
            continue;
        if (choice == UINT32_MAX || (flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
            choice = index;
            coherent = (flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
            if (coherent)
                break;
        }
    }
    if (choice == UINT32_MAX)
        return false;
    VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocate.allocationSize = requirements.size;
    allocate.memoryTypeIndex = choice;
    if (vkAllocateMemory(state.device, &allocate, nullptr, &memory) != VK_SUCCESS)
        return false;
    return vkBindBufferMemory(state.device, buffer, memory, 0) == VK_SUCCESS;
}

void ReleaseStagingBuffer(StagingSlot& slot) {
    if (slot.mapped)
        vkUnmapMemory(state.device, slot.memory);
    vkDestroyBuffer(state.device, slot.buffer, nullptr);
    vkFreeMemory(state.device, slot.memory, nullptr);
    slot.buffer = VK_NULL_HANDLE;
    slot.memory = VK_NULL_HANDLE;
    slot.mapped = nullptr;
    slot.capacity = 0;
}

bool EnsureStagingBuffer(StagingSlot& slot, VkDeviceSize size) {
    if (slot.capacity >= size)
        return true;
    ReleaseStagingBuffer(slot);
    if (!CreateStagingBuffer(size, slot.buffer, slot.memory, slot.coherent) ||
        vkMapMemory(state.device, slot.memory, 0, VK_WHOLE_SIZE, 0, &slot.mapped) != VK_SUCCESS) {
        ReleaseStagingBuffer(slot);
        return false;
    }
    slot.capacity = size;
    return true;
}

bool CopyOutput(StagingSlot& slot, unsigned width, unsigned height) {
    const auto command = slot.command;
    if (vkResetCommandBuffer(command, 0) != VK_SUCCESS ||
        vkResetFences(state.device, 1, &slot.copied) != VK_SUCCESS)
        return false;
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(command, &begin) == VK_SUCCESS) {
        VkImageMemoryBarrier before{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        before.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        before.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        before.oldLayout = state.image_layout;
        before.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        before.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        before.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        before.image = state.image;
        before.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        before.subresourceRange.levelCount = 1;
        before.subresourceRange.layerCount = 1;
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &before);

        VkBufferImageCopy copy{};
        copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        copy.imageSubresource.layerCount = 1;
        copy.imageExtent = {width, height, 1};
        vkCmdCopyImageToBuffer(command, state.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               slot.buffer, 1, &copy);

        VkBufferMemoryBarrier host{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
        host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        host.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        host.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        host.buffer = slot.buffer;
        host.size = VK_WHOLE_SIZE;
        VkImageMemoryBarrier after = before;
        after.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        after.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        after.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        after.newLayout = state.image_layout;
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0, 0,
                             nullptr, 1, &host, 1, &after);

        if (vkEndCommandBuffer(command) == VK_SUCCESS) {
            VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            submit.commandBufferCount = 1;
            submit.pCommandBuffers = &command;
            {
                GPUQueueGuard lock{state.queue_mutex};
                if (vkQueueSubmit(state.queue, 1, &submit, slot.copied) != VK_SUCCESS) {
                    GPU::FailAndPark(GPU::Failure::QueueSubmit);
                }
            }
            slot.pending = true;
            slot.serial = ++state.serial;
            slot.width = width;
            slot.height = height;
            slot.format = state.image_format;
            slot.submitted = std::chrono::steady_clock::now();
            return true;
        }
    }
    return false;
}

bool DrainStagingCopies() {
    for (auto& slot : state.slots) {
        if (!slot.pending)
            continue;
        const auto result =
            vkWaitForFences(state.device, 1, &slot.copied, VK_TRUE, 1'000'000'000ULL);
        if (result != VK_SUCCESS && result != VK_ERROR_DEVICE_LOST)
            return false;
        slot.pending = false;
    }
    return true;
}

bool WaitCopy(StagingSlot& slot, std::uint64_t timeout) {
    const auto result = vkWaitForFences(state.device, 1, &slot.copied, VK_TRUE, timeout);
    if (result != VK_SUCCESS) {
        GPU::FailAndPark(GPU::Failure::FenceWait);
    }
    slot.pending = false;
    return true;
}

bool ReadPixels(StagingSlot& slot, const void** pixels, std::size_t* pitch, bool* rgba) {
    if (!slot.coherent) {
        VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
        range.memory = slot.memory;
        range.offset = 0;
        range.size = VK_WHOLE_SIZE;
        if (vkInvalidateMappedMemoryRanges(state.device, 1, &range) != VK_SUCCESS)
            return false;
    }
    *pixels = slot.mapped;
    *pitch = static_cast<std::size_t>(slot.width) * 4;
    *rgba = slot.format == VK_FORMAT_R8G8B8A8_UNORM;
    state.delivered_serial = slot.serial;
    return true;
}
#if defined(__APPLE__)
using AsyncPhase = Context::AsyncPhase;

// The worker never reads the renderer's reusable source image or records its
// command buffers. The producer enqueues the blit on the graphics queue first;
// the worker only acquires drawables and presents images already submitted.
void AsyncPresentLoop() {
    std::unique_lock lock{state.async_mutex};
    for (;;) {
        state.async_cv.wait(lock, [] {
            return (state.async_stop && state.async_phase != AsyncPhase::SubmitQueued) ||
                   state.async_phase == AsyncPhase::AcquireRequested ||
                   state.async_phase == AsyncPhase::PresentRequested;
        });
        // Finish an already submitted presentation, but do not acquire more
        // drawables once shutdown has been requested.
        if (state.async_stop && state.async_phase != AsyncPhase::PresentRequested)
            break;
        if (state.async_phase == AsyncPhase::AcquireRequested) {
            // System gestures and backgrounding can temporarily make the layer
            // unavailable. Cancel unstarted acquires, never an in-flight present.
            if (presentation_suspended.load(std::memory_order_acquire)) {
                state.async_phase = AsyncPhase::Idle;
                continue;
            }
            auto* slot = state.async_slot;
            state.async_phase = AsyncPhase::Acquiring;
            lock.unlock();
            async_worker_stage.store(4, std::memory_order_relaxed);
            uint32_t index = 0;
            VkResult result = vkResetFences(state.device, 1, &slot->acquire_fence);
            if (result == VK_SUCCESS) {
                // A zero-timeout miss leaves the fence and semaphore unsignalled.
                // Keep the slot in Acquiring while asleep. No queue lock, no
                // spin and no more retries on shutdown, backgrounding.
                for (unsigned attempt = 0;; ++attempt) {
                    result = vkAcquireNextImageKHR(state.device, state.swapchain, 0, slot->acquired,
                                                   slot->acquire_fence, &index);
                    if (result != VK_NOT_READY && result != VK_TIMEOUT)
                        break;
                    const unsigned delay = LibRetro::IOSGame::AcquireRetryMs(attempt);
                    if (!state.split_present || !delay) {
                        ++present_stats.exhausted;
                        break;
                    }
                    lock.lock();
                    const bool cancel =
                        state.async_cv.wait_for(lock, std::chrono::milliseconds(delay), [] {
                            return state.async_stop ||
                                   presentation_suspended.load(std::memory_order_acquire);
                        });
                    lock.unlock();
                    if (cancel)
                        break;
                    ++present_stats.retries;
                }
            }
            async_worker_stage.store(0, std::memory_order_relaxed);
            lock.lock();
            if (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR) {
                slot->acquisition_pending = true;
                state.async_index = index;
                state.async_phase =
                    index < state.present_images.size() ? AsyncPhase::Ready : AsyncPhase::Failed;
            } else if (result == VK_NOT_READY || result == VK_TIMEOUT ||
                       result == VK_ERROR_OUT_OF_DATE_KHR) {
                state.async_rebuild = result == VK_ERROR_OUT_OF_DATE_KHR;
                state.async_phase = AsyncPhase::Idle;
            } else {
                state.async_phase = AsyncPhase::Failed;
            }
        } else {
            const uint32_t index = state.async_index;
            const VkSemaphore ready = state.present_ready[index];
            const VkSwapchainKHR swapchain = state.swapchain;
            auto* next = state.async_next;
            state.async_next = nullptr;
            state.async_phase = AsyncPhase::Presenting;
            lock.unlock();
            VkPresentInfoKHR present{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
            present.waitSemaphoreCount = 1;
            present.pWaitSemaphores = &ready;
            present.swapchainCount = 1;
            present.pSwapchains = &swapchain;
            present.pImageIndices = &index;
            async_worker_stage.store(6, std::memory_order_relaxed);
            VkResult result;
            {
                // Queue host access must be externally synchronized. A second
                // queue in the same family, when supported, avoids contention
                // with the emulation scheduler. The binary semaphore orders blit
                // completion before presentation across either queue.
                GPUQueueGuard queue_lock{state.presentation_queue == state.queue
                                             ? state.queue_mutex
                                             : state.presentation_mutex};
                async_worker_stage.store(8, std::memory_order_relaxed);
                result = vkQueuePresentKHR(state.presentation_queue, &present);
            }
            async_worker_stage.store(0, std::memory_order_relaxed);
            lock.lock();
            if (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR) {
                accepted_presentations.fetch_add(1, std::memory_order_release);
                if (next && !state.async_stop &&
                    !presentation_suspended.load(std::memory_order_acquire)) {
                    state.async_slot = next;
                    state.async_phase = AsyncPhase::AcquireRequested;
                } else {
                    state.async_phase = AsyncPhase::Idle;
                }
            } else if (result == VK_ERROR_OUT_OF_DATE_KHR) {
                state.async_rebuild = true;
                state.async_phase = AsyncPhase::Idle;
            } else {
                state.async_phase = AsyncPhase::Failed;
                if (result == VK_ERROR_DEVICE_LOST) {
                    GPU::Latch(GPU::Failure::Present);
                }
            }
        }
    }
    state.async_exited = true;
    state.async_cv.notify_all();
    async_worker_stage.store(0, std::memory_order_relaxed);
}

bool EnsureAsyncWorker() {
    if (state.async_thread.joinable())
        return true;
    try {
        state.async_thread = std::thread(AsyncPresentLoop);
        return true;
    } catch (...) {
        return false;
    }
}

void RequestAsyncStop() {
    if (!state.async_thread.joinable())
        return;
    std::lock_guard lock{state.async_mutex};
    state.async_stop = true;
    state.async_next = nullptr;
    state.async_cv.notify_all();
}

// Called only by the emulation producer. Stop admitting new acquisitions
// and inspect pending submission/presentation as one synchronized operation.
// A worker may finish an acquired or submitted image, but cannot start a new
// present once no submitted image remains. Never wait for a driver under this
// mutex. An in-flight acquisition alone does not own the graphics queue.
bool BeginReadbackFallback() {
    if (!state.async_thread.joinable())
        return true;
    std::lock_guard lock{state.async_mutex};
    state.async_stop = true;
    state.async_next = nullptr;
    state.async_cv.notify_all();
    return !LibRetro::DeferReadback(state.presentation_queue == state.queue, state.async_phase);
}

bool StopAsyncWorker() {
    if (!state.async_thread.joinable())
        return true;
    RequestAsyncStop();
    {
        // Wait for the exit signal without holding the queue. Keep the driver
        // callback free to finish an already scheduled submit and presentation.
        std::unique_lock lock{state.async_mutex};
        if (!state.async_cv.wait_for(lock, std::chrono::milliseconds(75),
                                     [] { return state.async_exited; }))
            return false;
    }
    state.async_thread.join();
    return true;
}

Context::PresentSlot* FindPresentSlot(bool& failed) {
    Context::PresentSlot* slot = nullptr;
    for (auto& candidate : state.present_slots) {
        if (candidate.pending) {
            const auto result = vkGetFenceStatus(state.device, candidate.fence);
            if (result == VK_SUCCESS)
                candidate.pending = false;
            else if (result != VK_NOT_READY) {
                failed = true;
                return nullptr;
            }
        }
        if (!candidate.pending && !candidate.acquisition_pending && !slot)
            slot = &candidate;
    }
    return slot;
}

// Publish only after the queue has accepted the whole submission. SubmitQueued
// pins the slot and the swapchain until this callback runs.
void CompleteAsyncBlit(Context::PresentSlot* slot, Context::PresentSlot* next, bool success) {
    async_submit_stage.store(0, std::memory_order_relaxed);
    std::lock_guard lock{state.async_mutex};
    if (success) {
        slot->pending = true;
        slot->acquisition_pending = false;
        state.async_next = state.async_stop ? nullptr : next;
        state.async_phase = AsyncPhase::PresentRequested;
    } else {
        state.async_phase = AsyncPhase::Failed;
    }
    state.async_cv.notify_all();
}

// Fallback: submit on the graphics worker after the renderer submission.
void SubmitAsyncBlit(Context::PresentSlot* slot, Context::PresentSlot* next, VkSemaphore ready) {
    const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.waitSemaphoreCount = 1;
    submit.pWaitSemaphores = &slot->acquired;
    submit.pWaitDstStageMask = &stage;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &slot->command;
    submit.signalSemaphoreCount = 1;
    submit.pSignalSemaphores = &ready;
    async_submit_stage.store(6, std::memory_order_relaxed);
    VkResult result;
    {
        AZFlight::Put(flight_record.load(std::memory_order_relaxed), AZFlight::MetalDirect, 2);
        GPUQueueGuard lock{state.queue_mutex};
        AZFlight::Put(flight_record.load(std::memory_order_relaxed), AZFlight::MetalDirect, 3);
        async_submit_stage.store(7, std::memory_order_relaxed);
        result = vkQueueSubmit(state.queue, 1, &submit, slot->fence);
        AZFlight::Put(flight_record.load(std::memory_order_relaxed), AZFlight::MetalDirect, 4);
    }
    CompleteAsyncBlit(slot, next, result == VK_SUCCESS);
    if (result != VK_SUCCESS) {
        GPU::FailAndPark(GPU::Failure::QueueSubmit);
    }
}

void DestroySwapchain() {
    // All use of the drawable images and semaphores has finished.
    for (auto semaphore : state.present_ready)
        vkDestroySemaphore(state.device, semaphore, nullptr);
    state.present_ready.clear();
    state.present_images.clear();
    if (state.swapchain)
        vkDestroySwapchainKHR(state.device, state.swapchain, nullptr);
    state.swapchain = VK_NULL_HANDLE;
    state.extent = {};
}

bool CreateSwapchain(unsigned width, unsigned height) {
    if (!state.surface || !state.device || !width || !height)
        return false;
    if (state.swapchain) {
        // Resizing is rare. Never release drawable resources still owned by the GPU.
        GPUQueueGuard lock{state.queue_mutex};
        if (vkQueueWaitIdle(state.queue) != VK_SUCCESS)
            return false;
        if (state.presentation_queue != state.queue &&
            vkQueueWaitIdle(state.presentation_queue) != VK_SUCCESS)
            return false;
        DestroySwapchain();
        for (auto& slot : state.present_slots)
            slot.pending = false;
    }
    VkSurfaceCapabilitiesKHR caps{};
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(state.gpu, state.surface, &caps) != VK_SUCCESS ||
        !(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT))
        return false;
    uint32_t count = 0;
    if (vkGetPhysicalDeviceSurfaceFormatsKHR(state.gpu, state.surface, &count, nullptr) !=
            VK_SUCCESS ||
        !count)
        return false;
    std::vector<VkSurfaceFormatKHR> formats(count);
    if (vkGetPhysicalDeviceSurfaceFormatsKHR(state.gpu, state.surface, &count, formats.data()) !=
        VK_SUCCESS)
        return false;
    VkSurfaceFormatKHR chosen{};
    for (const auto& format : formats) {
        if ((format.format == VK_FORMAT_B8G8R8A8_UNORM ||
             format.format == VK_FORMAT_R8G8B8A8_UNORM || format.format == VK_FORMAT_UNDEFINED) &&
            format.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
            chosen = format;
            if (chosen.format == VK_FORMAT_UNDEFINED)
                chosen.format = VK_FORMAT_B8G8R8A8_UNORM;
            break;
        }
    }
    if (chosen.format == VK_FORMAT_UNDEFINED)
        return false;
    VkFormatProperties src{}, dst{};
    vkGetPhysicalDeviceFormatProperties(state.gpu, state.image_format, &src);
    vkGetPhysicalDeviceFormatProperties(state.gpu, chosen.format, &dst);
    if (!(src.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) ||
        !(dst.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT))
        return false;
    state.extent =
        caps.currentExtent.width != UINT32_MAX
            ? caps.currentExtent
            : VkExtent2D{
                  std::clamp(width, caps.minImageExtent.width, caps.maxImageExtent.width),
                  std::clamp(height, caps.minImageExtent.height, caps.maxImageExtent.height)};
    if (!state.extent.width || !state.extent.height)
        return false;
    // Do not silently display a point-sized surface on a Retina screen.
    // Allow small rounding/platform differences, but use the old path when
    // the surface is substantially smaller than the physical view request.
    if (static_cast<double>(state.extent.width) < width * 0.9 ||
        static_cast<double>(state.extent.height) < height * 0.9)
        return false;
    state.present_filter =
        (src.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT)
            ? VK_FILTER_LINEAR
            : VK_FILTER_NEAREST;
    const uint32_t image_count = std::max(3u, caps.minImageCount);
    VkSwapchainCreateInfoKHR info{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    info.surface = state.surface;
    info.minImageCount =
        caps.maxImageCount ? std::min(image_count, caps.maxImageCount) : image_count;
    info.imageFormat = chosen.format;
    info.imageColorSpace = chosen.colorSpace;
    info.imageExtent = state.extent;
    info.imageArrayLayers = 1;
    info.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    info.preTransform = caps.currentTransform;
    info.compositeAlpha =
        (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)
            ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR
            : static_cast<VkCompositeAlphaFlagBitsKHR>(caps.supportedCompositeAlpha &
                                                       (~caps.supportedCompositeAlpha + 1));
    info.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    info.clipped = VK_TRUE;
    if (vkCreateSwapchainKHR(state.device, &info, nullptr, &state.swapchain) != VK_SUCCESS)
        return false;
    count = 0;
    if (vkGetSwapchainImagesKHR(state.device, state.swapchain, &count, nullptr) != VK_SUCCESS ||
        !count)
        return false;
    state.present_images.resize(count);
    if (vkGetSwapchainImagesKHR(state.device, state.swapchain, &count,
                                state.present_images.data()) != VK_SUCCESS)
        return false;
    state.present_images.resize(count);
    state.present_ready.resize(count);
    VkSemaphoreCreateInfo semaphore{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (auto& ready : state.present_ready)
        if (vkCreateSemaphore(state.device, &semaphore, nullptr, &ready) != VK_SUCCESS)
            return false;
    state.surface_format = chosen.format;
    state.requested_width = width;
    state.requested_height = height;
    state.rebuild_surface = false;
    return true;
}
#endif
} // namespace

extern "C" void azahar_ios_vk_set_metal_layer(void* layer) {
#if defined(__APPLE__)
    if (!state.instance)
        state.metal_layer = layer;
#else
    (void)layer;
#endif
}

extern "C" void azahar_ios_vk_set_async_present(bool enabled) {
#if defined(__APPLE__)
    if (!state.instance)
        state.async_present = enabled;
#else
    (void)enabled;
#endif
}

#if defined(__APPLE__) && defined(AZAHAR_IOS_MOLTENVK_BRIDGE)
extern "C" void azahar_ios_vk_native_mode(unsigned mode) {
    if (!state.device)
        compositor.mode = mode <= 2 ? mode : 0;
}

extern "C" unsigned azahar_ios_vk_output_count() {
    return compositor.count;
}

extern "C" void azahar_ios_vk_drain_compositor() {
    if (!compositor.Drain(false))
        GPU::FailAndPark(GPU::Failure::WorkerDrain);
}
#endif

extern "C" void azahar_ios_vk_set_split_present(bool enabled) {
#if defined(__APPLE__)
    if (!state.instance)
        state.split_present = enabled;
#else
    (void)enabled;
#endif
}

extern "C" void azahar_ios_vk_set_presentation_suspended(bool suspended) {
#if defined(__APPLE__)
    // Safe even while a driver call is blocked. Do not lock or touch Vulkan here.
    presentation_suspended.store(suspended, std::memory_order_release);
    if (suspended)
        state.async_cv.notify_all();
#ifdef AZAHAR_IOS_MOLTENVK_BRIDGE
    if (suspended)
        compositor.epoch.fetch_add(1);
#endif
#else
    (void)suspended;
#endif
}

extern "C" bool azahar_ios_vk_start(const void* opaque_negotiation) {
    if (!opaque_negotiation || state.instance)
        return false;
    const auto* negotiation =
        static_cast<const retro_hw_render_context_negotiation_interface_vulkan*>(
            opaque_negotiation);
    if (negotiation->interface_type != RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_VULKAN ||
        !negotiation->create_device)
        return false;

    const bool portable = HasInstanceExtension(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
    std::vector<const char*> extensions;
    if (portable)
        extensions.push_back(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
#if defined(__APPLE__)
    const bool metal = state.metal_layer && HasInstanceExtension(VK_KHR_SURFACE_EXTENSION_NAME) &&
                       HasInstanceExtension(VK_EXT_METAL_SURFACE_EXTENSION_NAME);
    if (metal) {
        extensions.push_back(VK_KHR_SURFACE_EXTENSION_NAME);
        extensions.push_back(VK_EXT_METAL_SURFACE_EXTENSION_NAME);
    }
#endif
    VkApplicationInfo application{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    application.pApplicationName = "AzaharFE iOS Vulkan";
    application.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo create{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    create.pApplicationInfo = &application;
    create.flags = portable ? VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR : 0;
    create.enabledExtensionCount = static_cast<uint32_t>(extensions.size());
    create.ppEnabledExtensionNames = extensions.data();
    if (vkCreateInstance(&create, nullptr, &state.instance) != VK_SUCCESS)
        return false;

    std::uint32_t gpu_count = 0;
    if (vkEnumeratePhysicalDevices(state.instance, &gpu_count, nullptr) != VK_SUCCESS ||
        gpu_count == 0) {
        azahar_ios_vk_shutdown();
        return false;
    }
    std::vector<VkPhysicalDevice> gpus(gpu_count);
    if (vkEnumeratePhysicalDevices(state.instance, &gpu_count, gpus.data()) != VK_SUCCESS) {
        azahar_ios_vk_shutdown();
        return false;
    }
    state.gpu = gpus[0];

    VkSurfaceKHR surface = VK_NULL_HANDLE;
#if defined(__APPLE__)
    if (metal) {
        auto create_surface = reinterpret_cast<PFN_vkCreateMetalSurfaceEXT>(
            vkGetInstanceProcAddr(state.instance, "vkCreateMetalSurfaceEXT"));
        VkMetalSurfaceCreateInfoEXT info{VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT};
        info.pLayer = static_cast<const CAMetalLayer*>(state.metal_layer);
        if (create_surface &&
            create_surface(state.instance, &info, nullptr, &state.surface) == VK_SUCCESS)
            surface = state.surface;
    }
#endif
    retro_vulkan_context context{};
    bool created =
        negotiation->create_device(&context, state.instance, state.gpu, surface,
                                   vkGetInstanceProcAddr, nullptr, 0, nullptr, 0, nullptr);
#if defined(__APPLE__)
    if (!created && surface) {
        vkDestroySurfaceKHR(state.instance, state.surface, nullptr);
        state.surface = VK_NULL_HANDLE;
        context = {};
        created =
            negotiation->create_device(&context, state.instance, state.gpu, VK_NULL_HANDLE,
                                       vkGetInstanceProcAddr, nullptr, 0, nullptr, 0, nullptr);
    }
#endif
    if (!created || !context.device || !context.queue) {
        azahar_ios_vk_shutdown();
        return false;
    }

    state.device = context.device;
    state.queue = context.queue;
    state.queue_family = context.queue_family_index;
#if defined(__APPLE__)
    state.presentation_queue =
        context.presentation_queue && context.presentation_queue_family_index == state.queue_family
            ? context.presentation_queue
            : state.queue;
#endif

    VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pool.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pool.queueFamilyIndex = state.queue_family;
    if (vkCreateCommandPool(state.device, &pool, nullptr, &state.command_pool) != VK_SUCCESS) {
        azahar_ios_vk_shutdown();
        return false;
    }

    VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    alloc.commandPool = state.command_pool;
    alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    alloc.commandBufferCount = 1;
    VkFenceCreateInfo fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    for (auto& slot : state.slots) {
        if (vkAllocateCommandBuffers(state.device, &alloc, &slot.command) != VK_SUCCESS ||
            vkCreateFence(state.device, &fence, nullptr, &slot.copied) != VK_SUCCESS) {
            azahar_ios_vk_shutdown();
            return false;
        }
    }

#if defined(__APPLE__)
    if (state.surface) {
        VkSemaphoreCreateInfo semaphore{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        bool complete = true;
        for (auto& slot : state.present_slots) {
            if (vkAllocateCommandBuffers(state.device, &alloc, &slot.command) != VK_SUCCESS ||
                vkCreateFence(state.device, &fence, nullptr, &slot.fence) != VK_SUCCESS ||
                vkCreateFence(state.device, &fence, nullptr, &slot.acquire_fence) != VK_SUCCESS ||
                vkCreateSemaphore(state.device, &semaphore, nullptr, &slot.acquired) !=
                    VK_SUCCESS) {
                complete = false;
                break;
            }
        }
        if (!complete) {
            vkDestroySurfaceKHR(state.instance, state.surface, nullptr);
            state.surface = VK_NULL_HANDLE;
        }
    }
#endif
#if defined(__APPLE__) && defined(AZAHAR_IOS_MOLTENVK_BRIDGE)
    compositor.Start();
#endif
    auto& intf = state.interface;
    intf.interface_type = RETRO_HW_RENDER_INTERFACE_VULKAN;
    intf.interface_version = RETRO_HW_RENDER_INTERFACE_VULKAN_VERSION;
    intf.handle = &state;
    intf.instance = state.instance;
    intf.gpu = state.gpu;
    intf.device = state.device;
    intf.get_device_proc_addr = vkGetDeviceProcAddr;
    intf.get_instance_proc_addr = vkGetInstanceProcAddr;
    intf.queue = state.queue;
    intf.queue_index = state.queue_family;
    intf.set_image = SetImage;
    intf.get_sync_index = GetSyncIndex;
    intf.get_sync_index_mask = GetSyncMask;
    intf.wait_sync_index = WaitSyncIndex;
    intf.lock_queue = LockQueue;
    intf.unlock_queue = UnlockQueue;
    return true;
}

extern "C" const void* azahar_ios_vk_get_interface() {
    return state.device ? &state.interface : nullptr;
}

#if defined(__APPLE__) && defined(AZAHAR_IOS_MOLTENVK_BRIDGE)
extern "C" void azahar_ios_vk_begin_present(void* opaque_scheduler) {
    {
        std::lock_guard lock{state.async_mutex};
        // Keep producer dispatch deferred while a stopped shared-queue
        // presentation is still outstanding.
        defer_present =
            state.async_present && state.surface &&
            (!state.async_stop ||
             LibRetro::DeferReadback(state.presentation_queue == state.queue, state.async_phase));
    }
    present_scheduler = opaque_scheduler;
    defer_render_flush =
        defer_present && !state.split_present && azahar_ios_vk_can_combine(present_scheduler);
    if (!defer_render_flush) {
        azahar_ios_vk_flush_render(present_scheduler);
    }
    if (!defer_present && !state.device_failed &&
        !azahar_ios_vk_wait_dispatched(present_scheduler, 5000)) {
        GPU::FailAndPark(GPU::Failure::WorkerDrain);
    }
}

extern "C" void azahar_ios_vk_end_present() {
    // Busy, paused, skipped, and error callbacks still submit the guest render.
    if (present_scheduler && defer_render_flush) {
        azahar_ios_vk_flush_render(present_scheduler);
    }
    present_scheduler = nullptr;
    defer_render_flush = false;
    defer_present = false;
}
#endif

extern "C" int azahar_ios_vk_readback_frame(unsigned width, unsigned height, const void** pixels,
                                            std::size_t* pitch, bool* rgba, bool asynchronous) {
    GPU::Check();
    if (!pixels || !pitch || !rgba || !state.device || !state.image || state.device_failed ||
        width == 0 || height == 0 || width > 4096 || height > 4096 ||
        (state.image_format != VK_FORMAT_R8G8B8A8_UNORM &&
         state.image_format != VK_FORMAT_B8G8R8A8_UNORM))
        return -1;
    *pixels = nullptr;
#if defined(__APPLE__)
    // Do not wait for producer dispatch or submit a CPU copy while an already
    // queued presentation may still enter the shared graphics queue. The next
    // video callback retries; the normal end-present path still flushes render.
    if (!BeginReadbackFallback())
        return 0;
#endif
#if defined(__APPLE__) && defined(AZAHAR_IOS_MOLTENVK_BRIDGE)
    // A fallback must retain the old producer-before-copy ordering.
    if (present_scheduler && defer_render_flush) {
        defer_render_flush = false;
        azahar_ios_vk_flush_render(present_scheduler);
    }
    if (present_scheduler && defer_present &&
        !azahar_ios_vk_wait_dispatched(present_scheduler, 5000)) {
        GPU::FailAndPark(GPU::Failure::WorkerDrain);
    }
#endif
    // The swapchain and its resources remain owned until safe session teardown.
    // Drain only staging copies before changing readback geometry or mode.
    // Presentation blits already restore the source on the graphics queue.
    if (state.width != width || state.height != height || state.asynchronous != asynchronous) {
        if (!DrainStagingCopies())
            return -1;
        state.width = width;
        state.height = height;
        state.asynchronous = asynchronous;
        state.delivered_serial = 0;
    }
    const auto bytes = static_cast<VkDeviceSize>(width) * height * 4;
    StagingSlot* ready = nullptr;
    StagingSlot* free = nullptr;
    for (auto& slot : state.slots) {
        if (slot.pending) {
            const auto status = vkGetFenceStatus(state.device, slot.copied);
            if (status == VK_SUCCESS) {
                slot.pending = false;
                if (slot.serial > (ready ? ready->serial : state.delivered_serial))
                    ready = &slot;
            } else if (status != VK_NOT_READY || std::chrono::steady_clock::now() - slot.submitted >
                                                     std::chrono::seconds(2)) {
                state.device_failed = true;
                return -1;
            }
        }
    }
    // Do not overwrite the slot returned to the caller. Its pointer is valid
    // until the next readback call (the frontend immediately copies it).
    for (auto& slot : state.slots) {
        if (!slot.pending && &slot != ready) {
            free = &slot;
            break;
        }
    }
    if (!free) {
        // All slots busy: retain the previous displayed image, not a failure.
        return ready ? (ReadPixels(*ready, pixels, pitch, rgba) ? 1 : -1) : 0;
    }
    if (!EnsureStagingBuffer(*free, bytes) || !CopyOutput(*free, width, height)) {
        state.device_failed = true;
        return -1;
    }
    // First frame and compatibility mode keep the bounded blocking path.
    if (!asynchronous || state.delivered_serial == 0) {
        if (!WaitCopy(*free, GPU::WaitNanoseconds))
            return -1;
        ready = free;
    }
    return ready ? (ReadPixels(*ready, pixels, pitch, rgba) ? 1 : -1) : 0;
}

extern "C" bool azahar_ios_vk_readback(unsigned width, unsigned height, const void** pixels,
                                       std::size_t* pitch) {
    bool rgba = false;
    const void* raw = nullptr;
    if (!pixels || azahar_ios_vk_readback_frame(width, height, &raw, pitch, &rgba, false) != 1)
        return false;
    // Preserve the legacy BGRA ABI for older frontends and regression tests.
    if (rgba) {
        state.pixels.resize(*pitch * height);
        std::memcpy(state.pixels.data(), raw, state.pixels.size());
        for (std::size_t i = 0; i < state.pixels.size(); i += 4)
            std::swap(state.pixels[i], state.pixels[i + 2]);
        *pixels = state.pixels.data();
    } else {
        *pixels = raw;
    }
    return true;
}

extern "C" int azahar_ios_vk_present_frame(unsigned width, unsigned height, unsigned drawable_width,
                                           unsigned drawable_height, const float* rectangles,
                                           unsigned count) {
#if defined(__APPLE__)
    GPU::Check();
    const PresentStageScope stage_scope;
    present_stage.store(1, std::memory_order_relaxed);
    if (presentation_suspended.load(std::memory_order_acquire))
        return 0;
    if (!state.surface || !state.device || !state.image || state.device_failed || !rectangles ||
        !width || !height || !count || count > 2 || !drawable_width || !drawable_height)
        return -1;
#ifdef AZAHAR_IOS_MOLTENVK_BRIDGE
    const auto native = compositor.Try(drawable_width, drawable_height, rectangles, count);
    if (native >= 0)
        return native;
#endif
    Context::PresentSlot* slot = nullptr;
    uint32_t index = 0;
    bool resize = !state.swapchain || state.rebuild_surface ||
                  state.requested_width != drawable_width ||
                  state.requested_height != drawable_height;
    if (state.async_present) {
        if (!EnsureAsyncWorker())
            return -1;
        // No driver calls while holding the handoff mutex. When a drawable
        // is already acquired, consume it before recreating its swapchain.
        {
            std::lock_guard lock{state.async_mutex};
            if (state.async_phase == AsyncPhase::Failed || state.async_stop)
                return -1;
            resize |= state.async_rebuild;
            if (resize)
                state.async_next = nullptr;
            if (state.async_phase == AsyncPhase::Ready) {
                slot = state.async_slot;
                index = state.async_index;
                if (resize)
                    state.rebuild_surface = true;
            } else if (state.async_phase != AsyncPhase::Idle) {
                ++present_stats.busy;
                return 0;
            }
        }
        if (!slot) {
            if (resize) {
                present_stage.store(2, std::memory_order_relaxed);
                if (!CreateSwapchain(drawable_width, drawable_height))
                    return -1;
                std::lock_guard lock{state.async_mutex};
                state.async_rebuild = false;
            }
            present_stage.store(3, std::memory_order_relaxed);
            bool failed = false;
            auto* next = FindPresentSlot(failed);
            if (failed)
                return -1;
            if (next) {
                ++present_stats.requested;
                std::lock_guard lock{state.async_mutex};
                state.async_slot = next;
                state.async_phase = AsyncPhase::AcquireRequested;
                state.async_cv.notify_all();
            } else {
                ++present_stats.no_slot;
            }
            return 0;
        }
    } else {
        if (resize) {
            present_stage.store(2, std::memory_order_relaxed);
            if (!CreateSwapchain(drawable_width, drawable_height))
                return -1;
        }
        present_stage.store(3, std::memory_order_relaxed);
        bool failed = false;
        slot = FindPresentSlot(failed);
        if (failed)
            return -1;
        if (!slot)
            return 0;
        present_stage.store(4, std::memory_order_relaxed);
        if (vkResetFences(state.device, 1, &slot->acquire_fence) != VK_SUCCESS)
            return -1;
        const auto acquire = vkAcquireNextImageKHR(state.device, state.swapchain, 0, slot->acquired,
                                                   slot->acquire_fence, &index);
        if (acquire == VK_NOT_READY || acquire == VK_TIMEOUT)
            return 0;
        if (acquire == VK_ERROR_OUT_OF_DATE_KHR) {
            state.rebuild_surface = true;
            return 0;
        }
        if (acquire != VK_SUCCESS && acquire != VK_SUBOPTIMAL_KHR)
            return -1;
        slot->acquisition_pending = true;
    }
    if (index >= state.present_images.size())
        return -1;
    // vkAcquireNextImageKHR can return before the acquire fence signals. Never
    // put an unsignalled drawable wait in front of later renderer submissions.
    // Keep ownership of this slot and retry the async Ready phase next frame.
    {
        const auto acquire_status = state.async_present
                                        ? vkGetFenceStatus(state.device, slot->acquire_fence)
                                        : vkWaitForFences(state.device, 1, &slot->acquire_fence,
                                                          VK_TRUE, GPU::WaitNanoseconds);
        if (state.async_present && acquire_status == VK_NOT_READY) {
            GPU::acquire_deferred.fetch_add(1, std::memory_order_relaxed);
            return 0;
        }
        if (acquire_status != VK_SUCCESS) {
            GPU::FailAndPark(GPU::Failure::DrawableAcquire);
        }
    }
    present_stage.store(5, std::memory_order_relaxed);
    auto command = slot->command;
    if (vkResetCommandBuffer(command, 0) != VK_SUCCESS ||
        vkResetFences(state.device, 1, &slot->fence) != VK_SUCCESS)
        return -1;
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(command, &begin) != VK_SUCCESS)
        return -1;
    VkImageMemoryBarrier barriers[2]{};
    for (auto& barrier : barriers) {
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    }
    auto& source = barriers[0];
    source.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    source.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    source.oldLayout = state.image_layout;
    source.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    source.image = state.image;
    auto& dest = barriers[1];
    dest.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    dest.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    dest.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    dest.image = state.present_images[index];
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 2, barriers);
    VkClearColorValue black{};
    black.float32[3] = 1.0f;
    vkCmdClearColorImage(command, dest.image, dest.newLayout, &black, 1, &dest.subresourceRange);
    VkImageMemoryBarrier cleared = dest;
    cleared.oldLayout = cleared.newLayout;
    cleared.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                         0, nullptr, 0, nullptr, 1, &cleared);
    auto pixel = [](float v, unsigned size) {
        return static_cast<int32_t>(std::clamp(v, 0.0f, 1.0f) * size + 0.5f);
    };
    for (unsigned n = 0; n < count; ++n) {
        const float* r = rectangles + n * 8;
        VkImageBlit blit{};
        blit.srcSubresource = blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.srcOffsets[0] = {pixel(r[0], width), pixel(r[1], height), 0};
        blit.srcOffsets[1] = {pixel(r[2], width), pixel(r[3], height), 1};
        blit.dstOffsets[0] = {pixel(r[4], state.extent.width), pixel(r[5], state.extent.height), 0};
        blit.dstOffsets[1] = {pixel(r[6], state.extent.width), pixel(r[7], state.extent.height), 1};
        if (blit.srcOffsets[1].x > blit.srcOffsets[0].x &&
            blit.srcOffsets[1].y > blit.srcOffsets[0].y &&
            blit.dstOffsets[1].x > blit.dstOffsets[0].x &&
            blit.dstOffsets[1].y > blit.dstOffsets[0].y)
            vkCmdBlitImage(command, source.image, source.newLayout, dest.image, dest.newLayout, 1,
                           &blit, state.present_filter);
    }
    source.oldLayout = source.newLayout;
    source.newLayout = state.image_layout;
    source.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    source.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    dest.oldLayout = dest.newLayout;
    dest.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    dest.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    dest.dstAccessMask = 0;
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 2,
                         barriers);
    if (vkEndCommandBuffer(command) != VK_SUCCESS)
        return -1;
    const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    const VkSemaphore ready = state.present_ready[index];
    if (state.async_present) {
        bool failed = false;
        auto* next = resize ? nullptr : FindPresentSlot(failed);
        if (failed)
            next = nullptr;
        {
            std::lock_guard lock{state.async_mutex};
            // Admission is serialized by the existing phase ownership. The
            // prior callback has finished before another slot can be ready.
            AZFlight::Put(flight_record.load(std::memory_order_relaxed), AZFlight::MetalCombined,
                          0);
            AZFlight::Put(flight_record.load(std::memory_order_relaxed), AZFlight::MetalDirect, 0);
            state.async_phase = AsyncPhase::SubmitQueued;
            ++present_stats.scheduled;
        }
#if defined(AZAHAR_IOS_MOLTENVK_BRIDGE)
        if (present_scheduler && defer_render_flush) {
            // One driver call, two ordered submit batches: render followed by
            // the acquired drawable blit. The slot fence covers both batches.
            defer_render_flush = false;
            async_submit_stage.store(7, std::memory_order_relaxed);
            AZFlight::Put(flight_record.load(std::memory_order_relaxed), AZFlight::MetalCombined,
                          1);
            azahar_ios_vk_schedule_combined(
                present_scheduler, slot->command, slot->acquired, ready, slot->fence,
                [](void* current, void* following, bool success) {
                    CompleteAsyncBlit(static_cast<Context::PresentSlot*>(current),
                                      static_cast<Context::PresentSlot*>(following), success);
                },
                slot, next);
            return 1;
        }
        if (present_scheduler && defer_present) {
            AZFlight::Put(flight_record.load(std::memory_order_relaxed), AZFlight::MetalDirect, 1);
            // Record only a host callback. Earlier Flush work is ahead of this
            // chunk and future rendering is behind it, even when CPU runs ahead.
            azahar_ios_vk_schedule_present(
                present_scheduler,
                [](void* current, void* following, unsigned image_index) {
                    // SubmitQueued pins the swapchain until this callback publishes its result.
                    SubmitAsyncBlit(static_cast<Context::PresentSlot*>(current),
                                    static_cast<Context::PresentSlot*>(following),
                                    state.present_ready[image_index]);
                },
                slot, next, index);
            return 1;
        }
#endif
        SubmitAsyncBlit(slot, next, ready);
        return 1;
    }
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.waitSemaphoreCount = 1;
    submit.pWaitSemaphores = &slot->acquired;
    submit.pWaitDstStageMask = &stage;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &command;
    submit.signalSemaphoreCount = 1;
    submit.pSignalSemaphores = &ready;
    VkPresentInfoKHR present{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    present.waitSemaphoreCount = 1;
    present.pWaitSemaphores = &ready;
    present.swapchainCount = 1;
    present.pSwapchains = &state.swapchain;
    present.pImageIndices = &index;
    present_stage.store(6, std::memory_order_relaxed);
    {
        GPUQueueGuard lock{state.queue_mutex};
        present_stage.store(7, std::memory_order_relaxed);
        if (vkQueueSubmit(state.queue, 1, &submit, slot->fence) != VK_SUCCESS) {
            GPU::FailAndPark(GPU::Failure::QueueSubmit);
        }
    }
    slot->pending = true;
    // The submitted fence now covers consumption of the acquired semaphore.
    slot->acquisition_pending = false;
    present_stage.store(8, std::memory_order_relaxed);
    GPUQueueGuard queue_lock{state.presentation_queue == state.queue ? state.queue_mutex
                                                                     : state.presentation_mutex};
    const auto result = vkQueuePresentKHR(state.presentation_queue, &present);
    if (result == VK_ERROR_DEVICE_LOST) {
        GPU::FailAndPark(GPU::Failure::Present);
    }
    if (result == VK_ERROR_OUT_OF_DATE_KHR) {
        state.rebuild_surface = true;
        return 0;
    }
    if (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR) {
        accepted_presentations.fetch_add(1, std::memory_order_release);
        return 1;
    }
    return -1;
#else
    (void)width;
    (void)height;
    (void)drawable_width;
    (void)drawable_height;
    (void)rectangles;
    (void)count;
    return -1;
#endif
}

extern "C" void azahar_ios_vk_take_present_stats(AZPresentStats* out) {
    if (!out)
        return;
#if defined(__APPLE__)
    *out = present_stats.Take();
#else
    *out = {};
#endif
}

extern "C" unsigned azahar_ios_vk_presented_count() {
#if defined(__APPLE__)
    return accepted_presentations.load(std::memory_order_acquire);
#else
    return 0;
#endif
}

extern "C" __attribute__((visibility("default"))) void azahar_ios_vk_set_flight(
    AZFlight::Record* record) {
#if defined(__APPLE__)
    flight_record.store(record, std::memory_order_relaxed);
#else
    (void)record;
#endif
}
extern "C" unsigned azahar_ios_vk_present_stage() {
#if defined(__APPLE__)
    const unsigned submit = async_submit_stage.load(std::memory_order_relaxed);
    const unsigned worker = async_worker_stage.load(std::memory_order_relaxed);
    return submit ? submit : worker ? worker : present_stage.load(std::memory_order_relaxed);
#else
    return 0;
#endif
}

extern "C" void azahar_ios_vk_present_extent(unsigned* width, unsigned* height) {
    if (width)
        *width = 0;
    if (height)
        *height = 0;
#if defined(__APPLE__)
#ifdef AZAHAR_IOS_MOLTENVK_BRIDGE
    if (compositor.worker.joinable()) {
        if (width)
            *width = compositor.width.load();
        if (height)
            *height = compositor.height.load();
        return;
    }
#endif
    if (width)
        *width = state.extent.width;
    if (height)
        *height = state.extent.height;
#endif
}

extern "C" void azahar_ios_vk_wait_graphics_idle() {
    if (state.device && state.queue) {
        GPUQueueGuard lock{state.queue_mutex};
        if (vkQueueWaitIdle(state.queue) != VK_SUCCESS) {
            GPU::FailAndPark(GPU::Failure::DriverQuery);
        }
    }
}

extern "C" bool azahar_ios_vk_separate_present_queue() {
#if defined(__APPLE__)
    return state.presentation_queue && state.presentation_queue != state.queue;
#else
    return false;
#endif
}

extern "C" bool azahar_ios_vk_readback_failed() {
    return state.device_failed;
}

extern "C" bool azahar_ios_vk_drain_readback() {
    if (GPU::Failed())
        return false;
#if defined(__APPLE__)
    // Shutdown stops speculative acquisition before waiting for any existing
    // submissions. Keep the layer alive until every acquired image is safe.
    presentation_suspended.store(true, std::memory_order_release);
    present_stage.store(20, std::memory_order_relaxed);
#ifdef AZAHAR_IOS_MOLTENVK_BRIDGE
    if (!compositor.Drain(false))
        return false;
#endif
    if (!StopAsyncWorker())
        return false;
    for (auto& slot : state.present_slots) {
        if (slot.acquisition_pending) {
            present_stage.store(21, std::memory_order_relaxed);
            const auto acquire =
                vkWaitForFences(state.device, 1, &slot.acquire_fence, VK_TRUE, 1'000'000'000ULL);
            if (acquire != VK_SUCCESS && acquire != VK_ERROR_DEVICE_LOST)
                return false;
            slot.acquisition_pending = false;
        }
        if (!slot.pending)
            continue;
        present_stage.store(22, std::memory_order_relaxed);
        const auto result =
            vkWaitForFences(state.device, 1, &slot.fence, VK_TRUE, 1'000'000'000ULL);
        if (result != VK_SUCCESS && result != VK_ERROR_DEVICE_LOST)
            return false;
        slot.pending = false;
    }
#endif
#if defined(__APPLE__)
    present_stage.store(23, std::memory_order_relaxed);
#endif
    const bool drained = DrainStagingCopies();
#if defined(__APPLE__)
    if (drained)
        present_stage.store(0, std::memory_order_relaxed);
#endif
    return drained;
}

extern "C" void azahar_ios_vk_shutdown() {
    GPU::Check();
#if defined(__APPLE__)
    presentation_suspended.store(true, std::memory_order_release);
    present_stage.store(20, std::memory_order_relaxed);
#ifdef AZAHAR_IOS_MOLTENVK_BRIDGE
    compositor.Shutdown();
#endif
    // A blocked driver call must never outlive its core, swapchain or layer.
    while (!StopAsyncWorker())
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    if (state.device) {
        for (auto& slot : state.present_slots) {
            if (!slot.acquisition_pending)
                continue;
            present_stage.store(21, std::memory_order_relaxed);
            VkResult result;
            do {
                result = vkWaitForFences(state.device, 1, &slot.acquire_fence, VK_TRUE,
                                         1'000'000'000ULL);
            } while (result == VK_TIMEOUT);
            slot.acquisition_pending = false;
        }
    }
#endif
    if (state.device) {
        GPUQueueGuard lock{state.queue_mutex};
#if defined(__APPLE__)
        present_stage.store(24, std::memory_order_relaxed);
#endif
        const auto idle = vkDeviceWaitIdle(state.device);
        if (idle != VK_SUCCESS && idle != VK_ERROR_DEVICE_LOST) {
            GPU::FailAndPark(GPU::Failure::DriverQuery);
        }
#if defined(__APPLE__)
        present_stage.store(25, std::memory_order_relaxed);
        DestroySwapchain();
        for (auto& slot : state.present_slots) {
            vkDestroySemaphore(state.device, slot.acquired, nullptr);
            vkDestroyFence(state.device, slot.fence, nullptr);
            vkDestroyFence(state.device, slot.acquire_fence, nullptr);
        }
        state.present_slots = {};
#endif
        for (auto& slot : state.slots) {
            ReleaseStagingBuffer(slot);
            vkDestroyFence(state.device, slot.copied, nullptr);
        }
        if (state.command_pool)
            vkDestroyCommandPool(state.device, state.command_pool, nullptr);
        vkDestroyDevice(state.device, nullptr);
    }
#if defined(__APPLE__)
    if (state.surface)
        vkDestroySurfaceKHR(state.instance, state.surface, nullptr);
    state.surface = VK_NULL_HANDLE;
    state.metal_layer = nullptr;
    state.requested_width = state.requested_height = 0;
    state.rebuild_surface = false;
    state.async_present = true;
    state.presentation_queue = VK_NULL_HANDLE;
    state.async_phase = AsyncPhase::Idle;
    state.async_stop = state.async_exited = state.async_rebuild = false;
    state.async_slot = state.async_next = nullptr;
    state.async_index = 0;
    accepted_presentations.store(0, std::memory_order_relaxed);
    present_stats.Take();
    present_stage.store(0, std::memory_order_relaxed);
#endif
    if (state.instance)
        vkDestroyInstance(state.instance, nullptr);
    state.slots = {};
    state.serial = 0;
    state.device_failed = false;
    state.delivered_serial = 0;
    state.asynchronous = false;
    state.width = state.height = 0;
    state.command_pool = VK_NULL_HANDLE;
    state.device = VK_NULL_HANDLE;
    state.instance = VK_NULL_HANDLE;
    state.gpu = VK_NULL_HANDLE;
    state.queue = VK_NULL_HANDLE;
    state.image = VK_NULL_HANDLE;
    source_sync_index = 0;
    state.image_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    state.image_format = VK_FORMAT_UNDEFINED;
    state.pixels.clear();
    state.interface = {};
    GPU::ResetCompletedSessionCounters();
}
#endif
