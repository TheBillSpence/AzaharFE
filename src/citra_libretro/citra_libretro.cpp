// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <algorithm>
#include <list>
#include <new>
#include <numeric>
#include <span>
#include <vector>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#ifdef ENABLE_OPENGL
#include "glad/glad.h"
#include "video_core/renderer_opengl/gl_vars.h"
#endif
#include "libretro.h"

#include "audio_core/libretro_input.h"
#include "audio_core/libretro_sink.h"
#include "video_core/gpu.h"
#ifdef ENABLE_OPENGL
#include "video_core/renderer_opengl/renderer_opengl.h"
#endif
#ifdef ENABLE_VULKAN
#include "citra_libretro/libretro_vk.h"
#ifdef IOS
#include "video_core/renderer_vulkan/ios_gpu_health.h"
#endif
#endif
#include "video_core/renderer_software/renderer_software.h"
#include "video_core/video_core.h"

#include "citra_libretro/citra_libretro.h"
#include "citra_libretro/core_settings.h"
#include "citra_libretro/environment.h"
#include "citra_libretro/input/input_factory.h"
#ifdef IOS
#include <chrono>
#include <cstdio>
#include "citra_libretro/ios_benchmark.h"
#include "citra_libretro/ios_flight_recorder.h"
#include "citra_libretro/ios_frame_health.h"
#include "citra_libretro/ios_perf_profile.h"
#include "core/arm/aot/session.h"
#include "core/arm/ios_native_preview.h"
#include "core/core_timing.h"
#endif

#include "common/arch.h"
#if CITRA_ARCH(x86_64)
#include "common/x64/cpu_detect.h"
#endif
#include "common/file_util.h"
#include "common/logging/backend.h"
#include "common/logging/filter.h"
#include "common/settings.h"
#include "common/string_util.h"
#include "core/core.h"
#include "core/frontend/applets/default_applets.h"
#include "core/frontend/image_interface.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/memory.h"
#include "core/hle/kernel/process.h"
#include "core/loader/loader.h"
#include "core/memory.h"

#ifdef AZAHAR_IOS_MOLTENVK_BRIDGE
#include "citra_libretro/ios_moltenvk_bridge.h"
#endif

// Experimental AzaharFE safe-exit bridge, independently implemented.
#ifdef IOS
extern "C" __attribute__((visibility("default"))) void azahar_ios_core_set_flight(
    AZFlight::Record* record) {
    AZFlight::RegisterCore(record);
}
namespace Core {
void AzaharRequestRunningJITToHalt();
}
extern "C" __attribute__((visibility("default"))) void azahar_jit_request_halt() {
    Core::AzaharRequestRunningJITToHalt();
}
#endif

#ifdef HAVE_LIBRETRO_VFS
#include <streams/file_stream_transforms.h>
#endif

class CitraLibRetro {
public:
#ifdef IOS
    CitraLibRetro() : log_filter(Common::Log::Level::Info) {}
#else
    CitraLibRetro() : log_filter(Common::Log::Level::Debug) {}
#endif

    Common::Log::Filter log_filter;
    std::unique_ptr<EmuWindow_LibRetro> emu_window;
    bool game_loaded = false;
    bool first_run_loop = true;
#ifdef IOS
    LibRetro::SliceControl slice_control{};
    LibRetro::FrameStopCallback should_stop = nullptr;
#endif
    struct retro_hw_render_callback hw_render{};
};

CitraLibRetro* emu_instance;
#ifdef AZAHAR_IOS_MOLTENVK_BRIDGE
extern "C" bool azahar_ios_vk_game_loaded() {
    return emu_instance && emu_instance->game_loaded;
}
#endif
#ifdef IOS
static AzaharProfile::Clock::time_point gAzaharProfileWindow;
#endif

void retro_init() {
    emu_instance = new CitraLibRetro();
#ifdef IOS
    Common::Log::dropped_messages.store(0, std::memory_order_relaxed);
    emu_instance->slice_control = LibRetro::GetSliceSignals();
    if (!emu_instance->slice_control.Valid())
        emu_instance->should_stop = LibRetro::GetFrameStopHandler();
#endif
    Common::Log::LibRetroStart(LibRetro::GetLoggingBackend());
    Common::Log::SetGlobalFilter(emu_instance->log_filter);

    LOG_DEBUG(Frontend, "Initializing core...");

    // Set up LLE cores
    for (const auto& service_module : Service::service_module_map) {
        Settings::values.lle_modules.emplace(service_module.name, false);
    }

    // Setup default, stub handlers for HLE applets
    Frontend::RegisterDefaultApplets(Core::System::GetInstance());

    // Register generic image interface
    Core::System::GetInstance().RegisterImageInterface(
        std::make_shared<Frontend::ImageInterface>());

    LibRetro::Input::Init();
}

void retro_deinit() {
    LOG_DEBUG(Frontend, "Shutting down core...");
    if (Core::System::GetInstance().IsPoweredOn()) {
        Core::System::GetInstance().Shutdown();
    }

    LibRetro::Input::Shutdown();

    delete emu_instance;
    emu_instance = nullptr;

    Common::Log::Stop();
}

unsigned retro_api_version() {
    return RETRO_API_VERSION;
}

/**
 * Updates Citra's settings with Libretro's.
 */
static void UpdateSettings() {
    LibRetro::ParseCoreOptions();

    struct retro_input_descriptor desc[] = {
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_LEFT, "Left"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_UP, "Up"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_DOWN, "Down"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_RIGHT, "Right"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_X, "X"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_Y, "Y"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_B, "B"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_A, "A"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L, "L"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L2, "ZL"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R, "R"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R2, "ZR"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_START, "Start"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_SELECT, "Select"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L3, "Home/Swap screens"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R3, "Touch Screen Touch"},
        {0, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_X,
         "Circle Pad X"},
        {0, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_Y,
         "Circle Pad Y"},
        {0, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_RIGHT, RETRO_DEVICE_ID_ANALOG_X,
         "C-Stick / Pointer X"},
        {0, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_RIGHT, RETRO_DEVICE_ID_ANALOG_Y,
         "C-Stick / Pointer Y"},
        {0, 0},
    };

    LibRetro::SetInputDescriptors(desc);

    Settings::values.current_input_profile.touch_device = "engine:emu_window";

    // Hardcode buttons to bind to libretro - it is entirely redundant to have
    //  two methods of rebinding controls.
    // Citra: A = RETRO_DEVICE_ID_JOYPAD_A (8)
    Settings::values.current_input_profile.buttons[Settings::NativeButton::Values::A] =
        "button:8,joystick:0,engine:libretro";
    // Citra: B = RETRO_DEVICE_ID_JOYPAD_B (0)
    Settings::values.current_input_profile.buttons[Settings::NativeButton::Values::B] =
        "button:0,joystick:0,engine:libretro";
    // Citra: X = RETRO_DEVICE_ID_JOYPAD_X (9)
    Settings::values.current_input_profile.buttons[Settings::NativeButton::Values::X] =
        "button:9,joystick:0,engine:libretro";
    // Citra: Y = RETRO_DEVICE_ID_JOYPAD_Y (1)
    Settings::values.current_input_profile.buttons[Settings::NativeButton::Values::Y] =
        "button:1,joystick:0,engine:libretro";
    // Citra: UP = RETRO_DEVICE_ID_JOYPAD_UP (4)
    Settings::values.current_input_profile.buttons[Settings::NativeButton::Values::Up] =
        "button:4,joystick:0,engine:libretro";
    // Citra: DOWN = RETRO_DEVICE_ID_JOYPAD_DOWN (5)
    Settings::values.current_input_profile.buttons[Settings::NativeButton::Values::Down] =
        "button:5,joystick:0,engine:libretro";
    // Citra: LEFT = RETRO_DEVICE_ID_JOYPAD_LEFT (6)
    Settings::values.current_input_profile.buttons[Settings::NativeButton::Values::Left] =
        "button:6,joystick:0,engine:libretro";
    // Citra: RIGHT = RETRO_DEVICE_ID_JOYPAD_RIGHT (7)
    Settings::values.current_input_profile.buttons[Settings::NativeButton::Values::Right] =
        "button:7,joystick:0,engine:libretro";
    // Citra: L = RETRO_DEVICE_ID_JOYPAD_L (10)
    Settings::values.current_input_profile.buttons[Settings::NativeButton::Values::L] =
        "button:10,joystick:0,engine:libretro";
    // Citra: R = RETRO_DEVICE_ID_JOYPAD_R (11)
    Settings::values.current_input_profile.buttons[Settings::NativeButton::Values::R] =
        "button:11,joystick:0,engine:libretro";
    // Citra: START = RETRO_DEVICE_ID_JOYPAD_START (3)
    Settings::values.current_input_profile.buttons[Settings::NativeButton::Values::Start] =
        "button:3,joystick:0,engine:libretro";
    // Citra: SELECT = RETRO_DEVICE_ID_JOYPAD_SELECT (2)
    Settings::values.current_input_profile.buttons[Settings::NativeButton::Values::Select] =
        "button:2,joystick:0,engine:libretro";
    // Citra: ZL = RETRO_DEVICE_ID_JOYPAD_L2 (12)
    Settings::values.current_input_profile.buttons[Settings::NativeButton::Values::ZL] =
        "button:12,joystick:0,engine:libretro";
    // Citra: ZR = RETRO_DEVICE_ID_JOYPAD_R2 (13)
    Settings::values.current_input_profile.buttons[Settings::NativeButton::Values::ZR] =
        "button:13,joystick:0,engine:libretro";
    // Citra: HOME = RETRO_DEVICE_ID_JOYPAD_L3 (as per above bindings) (14)
    Settings::values.current_input_profile.buttons[Settings::NativeButton::Values::Home] =
        "button:14,joystick:0,engine:libretro";

    // Circle Pad
    Settings::values.current_input_profile.analogs[0] = "axis:0,joystick:0,engine:libretro";
    // C-Stick
    if (LibRetro::settings.analog_function != LibRetro::CStickFunction::Touchscreen) {
        Settings::values.current_input_profile.analogs[1] = "axis:1,joystick:0,engine:libretro";
    } else {
        Settings::values.current_input_profile.analogs[1] = "";
    }

    if (!emu_instance->emu_window) {
        emu_instance->emu_window = std::make_unique<EmuWindow_LibRetro>();
    }

    // Update the framebuffer sizing.
    emu_instance->emu_window->UpdateLayout();

    Core::System::GetInstance().ApplySettings();
}

#ifdef IOS
static void SnapshotAOT() {
    auto& native = Core::AOT::session;
    AZFlight::Mark(AZFlight::AotEntries, native.Count());
    AZFlight::Mark(AZFlight::NativeAcceleration, native.accelerated && !native.Stale());
    AZFlight::Mark(AZFlight::NativeClock, native.clock_calls);
    AZFlight::Mark(AZFlight::NativeReads, native.direct_reads);
    AZFlight::Mark(AZFlight::NativeWrites, native.direct_writes);
    AZFlight::Mark(AZFlight::NativeRescues, native.cache_rescues);
    AZFlight::Mark(AZFlight::AotCalls, native.calls);
    AZFlight::Mark(AZFlight::AotTicks, native.ticks);
    AZFlight::Mark(AZFlight::AotFallbackTicks, native.fallback);
    AZFlight::Mark(AZFlight::AotMisses, native.misses);
    AZFlight::Mark(AZFlight::AotStale, native.Stale());
    AZFlight::Mark(AZFlight::CpuStart, native.Stale() ? AZFlight::BundleRejected
                                       : native.ticks ? AZFlight::BundleRunning
                                                      : AZFlight::BundleReady);
}

static void ReportAOT(bool final = false) {
    if (final && Core::AOT::session.HasPack())
        SnapshotAOT();
    char line[256];
    auto& native = Core::AOT::session;
    if (native.HasPack()) {
        native.Report(line, sizeof(line));
        LibRetro::DisplayMessage(line);
    }
    using namespace AZFlight;
    const auto stat = [](AZFlight::Slot slot) {
        return static_cast<unsigned long long>(
            Get(core_record.load(std::memory_order_relaxed), slot));
    };
    std::snprintf(line, sizeof(line),
                  "AOT27 accelerated=%llu clockCalls=%llu directReads=%llu directWrites=%llu "
                  "cacheRescues=%llu",
                  stat(NativeAcceleration), stat(NativeClock), stat(NativeReads),
                  stat(NativeWrites), stat(NativeRescues));
    LibRetro::DisplayMessage(line);
    std::snprintf(line, sizeof(line),
                  "AOT27 compositeMode=%llu stage=%llu real=%llu extra=%llu dropped=%llu "
                  "fallback=%llu shader=%llu fenceUs=%llu drawUs=%llu peakUs=%llu leases=%llu",
                  stat(CompositeMode), stat(CompositeStage), stat(CompositeReal),
                  stat(CompositeExtra), stat(CompositeDropped), stat(CompositeFallback),
                  stat(CompositeShader), stat(CompositeWaitUs), stat(CompositeDrawUs),
                  stat(CompositePeakUs), stat(CompositeLeases));
    LibRetro::DisplayMessage(line);
    if (native.HasPack() && (final || native.frames == 300 || native.frames % 900 == 0))
        native.ReportHints(final, [](const char* hints) { LibRetro::DisplayMessage(hints); });
}

static void ReportNativeMemory() {
    using namespace Core::NativePreview;
    char report[224];
    std::snprintf(report, sizeof(report),
                  "NATIVE27 memory_jit=%u memory_fastinterp=%u profiling=%u read_only_runs=%llu "
                  "with_store_runs=%llu",
                  memory_jit.load(), memory_interp.load(), static_cast<unsigned>(measure.load()),
                  static_cast<unsigned long long>(read_runs.load()),
                  static_cast<unsigned long long>(write_runs.load()));
    LibRetro::DisplayMessage(report);
}
#endif

/**
 * libretro callback; Called every game tick.
 */
void retro_run() {
#ifdef IOS
    auto& native = Core::AOT::session;
    if (native.HasPack())
        SnapshotAOT();
    if (Core::NativePreview::active.load(std::memory_order_relaxed)) {
        AZFlight::Mark(AZFlight::ScanJitBindings, Core::NativePreview::jit_hits.load());
        AZFlight::Mark(AZFlight::ScanInterpBindings, Core::NativePreview::interp_hits.load());
    }
    if (++native.frames == 2 || native.frames % 300 == 0) {
        if (native.HasPack() ||
            AZFlight::Get(AZFlight::core_record.load(), AZFlight::CompositeMode))
            ReportAOT();
    }
    if (Core::NativePreview::measure.load(std::memory_order_relaxed) &&
        Core::NativePreview::frames.fetch_add(1, std::memory_order_relaxed) % 300 == 299)
        ReportNativeMemory();
    AZFlight::RoleScope role{AZFlight::Role::Producer};
    AZFlight::Scope flight{AZFlight::CorePhase, 1};
    AZFlight::Mark(AZFlight::CoreSlices, 0);
    AZFlight::Mark(AZFlight::LogDrops,
                   Common::Log::dropped_messages.load(std::memory_order_relaxed));
#endif
#if defined(IOS) && defined(ENABLE_VULKAN)
    Vulkan::IOSGPU::Check();
#endif
    if (!emu_instance->game_loaded) {
        // Game failed to load (e.g. encrypted ROM, bad path).
        // Present an empty frame so RetroArch doesn't hang.
        LibRetro::PollInput();
        LibRetro::UploadVideoFrame(nullptr, 0, 0, 0);
        return;
    }

#ifdef IOS
    flight.Set(2);
#endif
    // Check to see if we actually have any config updates to process.
    if (LibRetro::HasUpdatedConfig()) {
        LibRetro::ParseCoreOptions();
        Core::System::GetInstance().ApplySettings();
        emu_instance->emu_window->UpdateLayout();
    }

#ifdef IOS
    flight.Set(3);
#endif
    // Poll microphone input from the frontend and buffer it for the emulator
    // This must be done from the main thread as LibRetro's mic interface is not thread-safe
    if (auto* mic_input = AudioCore::GetLibRetroInput()) {
        mic_input->PollMicrophone();
    }

    // Check if the screen swap button is pressed
    static bool screen_swap_button_state = false;
    static bool screens_swapped = false;
    bool screen_swap_btn =
        !!LibRetro::CheckInput(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L3);
    if (screen_swap_btn != screen_swap_button_state) {
        if (LibRetro::settings.swap_screen_mode == "Toggle") {
            if (!screen_swap_button_state)
                screens_swapped = !screens_swapped;

            if (screens_swapped)
                Settings::values.swap_screen =
                    LibRetro::FetchVariable("citra_swap_screen", "Top") != "Bottom";
            else
                Settings::values.swap_screen =
                    LibRetro::FetchVariable("citra_swap_screen", "Top") == "Bottom";
        } else {
            if (screen_swap_btn)
                Settings::values.swap_screen =
                    LibRetro::FetchVariable("citra_swap_screen", "Top") != "Bottom";
            else
                Settings::values.swap_screen =
                    LibRetro::FetchVariable("citra_swap_screen", "Top") == "Bottom";
        }

        Core::System::GetInstance().ApplySettings();

        // Update the framebuffer sizing.
        emu_instance->emu_window->UpdateLayout();

        screen_swap_button_state = screen_swap_btn;
    }

#ifdef ENABLE_OPENGL
    if (Settings::values.graphics_api.GetValue() == Settings::GraphicsAPI::OpenGL) {
        // We can't assume that the frontend has been nice and preserved all OpenGL settings. Reset.
        auto last_state = OpenGL::OpenGLState::GetCurState();
        ResetGLState();
        last_state.Apply();
    }
#endif

    // Instrument only the first JIT frame. A black screen can mean either
    // a JIT execution stall or many RunLoop slices without a video frame.
#ifdef IOS
    const bool trace_jit_first_frame = emu_instance->first_run_loop && LibRetro::CanUseJIT();
    if (trace_jit_first_frame) {
        LibRetro::DisplayMessage("JIT27TRACE entered retro_run");
    }
#endif

    // Run only-once operations
    if (emu_instance->first_run_loop) {
        emu_instance->first_run_loop = false;
        Core::System::GetInstance().RegisterCoreLoopThreadId();
    }

#ifdef IOS
    uint64_t completed_slices = 0;
    const auto control = emu_instance->slice_control;
    const auto stop_callback = emu_instance->should_stop;
    flight.Set(4);
#endif
    while (!emu_instance->emu_window->HasSubmittedFrame()) {
#if defined(IOS) && defined(ENABLE_VULKAN)
        Vulkan::IOSGPU::Check();
#endif
#ifdef IOS
        if (control.stopping ? control.Poll(completed_slices)
                             : stop_callback && stop_callback(completed_slices)) {
            return;
        }
        if (trace_jit_first_frame && completed_slices == 0) {
            LibRetro::DisplayMessage("JIT27TRACE entering first System::RunLoop");
        }
#endif
#ifdef IOS
        flight.Set(5);
#endif
#ifdef IOS
        Core::System::ResultStatus result;
        try {
            result = Core::System::GetInstance().RunLoop();
        } catch (const std::bad_alloc&) {
            LibRetro::EndSession("Insufficient memory for this session. Try FastInterp.");
            return;
        }
#else
        auto result = Core::System::GetInstance().RunLoop();
#endif
#ifdef IOS
        ++completed_slices;
        AZFlight::Mark(AZFlight::CoreSlices, completed_slices);
        flight.Set(4);
        if (trace_jit_first_frame) {
            if (completed_slices == 1) {
                LibRetro::DisplayMessage("JIT27TRACE first System::RunLoop returned");
            } else if (completed_slices == 100) {
                LibRetro::DisplayMessage("JIT27TRACE 100 RunLoop slices; no video frame");
            } else if (completed_slices == 10000) {
                LibRetro::DisplayMessage("JIT27TRACE 10000 RunLoop slices; no video frame");
            }
        }
#endif

        if (result != Core::System::ResultStatus::Success) {
            std::string errorContent = Core::System::GetInstance().GetStatusDetails();
            std::string msg;

            switch (result) {
            case Core::System::ResultStatus::ErrorSystemFiles:
                msg = "Azahar was unable to locate a 3DS system archive: " + errorContent;
                break;
            case Core::System::ResultStatus::ErrorShaderCacheCrash:
                // There is no way to ask the user, so the emulation continues.
                msg = "Azahar closed unexpectedly the last time it built the Vulkan shader cache "
                      "of the current title. "
                      "If it crashes again, reset the shader cache by deleting the files "
                      "starting with " +
                      errorContent + " in the transferable and pipeline folders in " +
                      FileUtil::GetUserPath(FileUtil::UserPath::ShaderDir) + "vulkan";
                break;
            default:
                msg = "Fatal Error encountered (" + std::to_string(static_cast<int>(result)) +
                      "): " + errorContent;
                break;
            }

#ifdef IOS
            // End the frame before teardown. Keep recoverable warnings and other
            // libretro frontends on their existing paths.
            if (LibRetro::ShouldEndSession(result)) {
                const bool shutdown = result == Core::System::ResultStatus::ShutdownRequested;
                if (LibRetro::EndSession(shutdown ? nullptr : msg.c_str())) {
                    return;
                }
            }
#endif
            LibRetro::DisplayMessage(msg.c_str());
        }
    }
#ifdef IOS
    flight.Set(6);
    if (trace_jit_first_frame) {
        LibRetro::DisplayMessage("JIT27TRACE video frame submitted");
    }
    // Keep live profiling separate from synthetic JIT benchmarks.
    if (AzaharProfile::Enabled()) {
        const auto now = AzaharProfile::Clock::now();
        const double seconds = std::chrono::duration<double>(now - gAzaharProfileWindow).count();
        if (seconds >= 5.0) {
            const auto stats = AzaharProfile::TakeSnapshot();
            using S = AzaharProfile::Section;
            char report[256];
            std::snprintf(
                report, sizeof(report),
                "PERF27 %.1fs CPU %.1fms JIT %.1fms init %.1fms SVC %.1fms "
                "sched %.1fms PICA %.1fms triangles %.1fms decode %.1fms",
                seconds, stats.Milliseconds(S::CoreExecution), stats.Milliseconds(S::DynarmicJIT),
                stats.Milliseconds(S::JITInitialization), stats.Milliseconds(S::KernelSVC),
                stats.Milliseconds(S::KernelScheduler), stats.Milliseconds(S::PicaCommands),
                stats.Milliseconds(S::SoftwareTriangles), stats.Milliseconds(S::ScreenDecode));
            LibRetro::DisplayMessage(report);
            std::snprintf(
                report, sizeof(report),
                "PERF27 PICA detail wall=%.1fms thread_cpu=%.1fms cpu_samples=%llu "
                "semaphore_call=%.1fms worker_drain=%.1fms submission_wait=%.1fms",
                stats.Milliseconds(S::PicaOuterWall), stats.Milliseconds(S::PicaThreadCPU),
                static_cast<unsigned long long>(
                    stats.calls[static_cast<std::size_t>(S::PicaThreadCPU)]),
                stats.Milliseconds(S::PicaSemaphoreWait), stats.Milliseconds(S::PicaWorkerDrain),
                stats.Milliseconds(S::PicaSubmissionWait));
            LibRetro::DisplayMessage(report);
            std::snprintf(report, sizeof(report), "PERF27 PICA ordinary_register_noops=%llu",
                          static_cast<unsigned long long>(stats.register_noops));
            LibRetro::DisplayMessage(report);
            std::snprintf(report, sizeof(report),
                          "PERF27 audio DSP %.1fms sink %.1fms; guest RAM callbacks "
                          "read=%llu write=%llu (emulation thread)",
                          stats.Milliseconds(S::DSPMix), stats.Milliseconds(S::AudioOutput),
                          static_cast<unsigned long long>(stats.reads),
                          static_cast<unsigned long long>(stats.writes));
            LibRetro::DisplayMessage(report);
            std::snprintf(report, sizeof(report),
                          "PERF27 JIT compile/code fetch=%llu; timer queries=%llu commits=%llu",
                          static_cast<unsigned long long>(stats.code_fetches),
                          static_cast<unsigned long long>(stats.timer_queries),
                          static_cast<unsigned long long>(stats.timer_commits));
            LibRetro::DisplayMessage(report);
            std::snprintf(report, sizeof(report),
                          "PERF27 SW triangles=%llu rows=%llu jobs=%llu inline=%llu",
                          static_cast<unsigned long long>(stats.triangles),
                          static_cast<unsigned long long>(stats.rows),
                          static_cast<unsigned long long>(stats.jobs),
                          static_cast<unsigned long long>(stats.inline_triangles));
            LibRetro::DisplayMessage(report);
            gAzaharProfileWindow = now;
        }
    }
#endif
}

static void setup_memory_maps() {
    auto process = Core::System::GetInstance().Kernel().GetCurrentProcess();
    if (!process)
        return;

    std::vector<retro_memory_descriptor> descs;

    for (const auto& [addr, vma] : process->vm_manager.vma_map) {
        if (vma.type != Kernel::VMAType::BackingMemory)
            continue;
        if (vma.size == 0 || !vma.backing_memory)
            continue;

        // Only expose the well-known user-accessible memory regions
        uint64_t flags = 0;
        if (vma.base >= Memory::HEAP_VADDR && vma.base < Memory::HEAP_VADDR_END) {
            flags = RETRO_MEMDESC_SYSTEM_RAM;
        } else if (vma.base >= Memory::LINEAR_HEAP_VADDR &&
                   vma.base < Memory::LINEAR_HEAP_VADDR_END) {
            flags = RETRO_MEMDESC_SYSTEM_RAM;
        } else if (vma.base >= Memory::NEW_LINEAR_HEAP_VADDR &&
                   vma.base < Memory::NEW_LINEAR_HEAP_VADDR_END) {
            flags = RETRO_MEMDESC_SYSTEM_RAM;
        } else if (vma.base >= Memory::VRAM_VADDR && vma.base < Memory::VRAM_VADDR_END) {
            flags = RETRO_MEMDESC_VIDEO_RAM;
        } else {
            continue;
        }

        retro_memory_descriptor desc = {};
        desc.flags = flags;
        desc.ptr = const_cast<u8*>(vma.backing_memory.GetPtr());
        desc.start = vma.base;
        desc.len = vma.size;

        // select=0 requires power-of-2 len AND start aligned to len.
        // When that doesn't hold, compute a select mask instead.
        bool need_select = (vma.size & (vma.size - 1)) != 0;
        if (!need_select && (vma.base & (vma.size - 1)) != 0)
            need_select = true;

        if (need_select) {
            uint64_t np2 = 1;
            while (np2 < vma.size)
                np2 <<= 1;
            if (vma.base & (np2 - 1)) {
                LOG_WARNING(Frontend, "VMA at 0x{:08X} size 0x{:X} not aligned, skipping", vma.base,
                            vma.size);
                continue;
            }
            desc.select = ~(np2 - 1);
        }

        descs.push_back(desc);
    }

    if (!descs.empty()) {
        retro_memory_map map = {descs.data(), static_cast<unsigned>(descs.size())};
        LibRetro::SetMemoryMaps(&map);
    }
}

static bool do_load_game() {
#ifdef IOS
    LibRetro::ResetSubmittedSoftwareFrame();
    AzaharProfile::Configure(LibRetro::FetchVariable("AzaharDeepProfile", "off") == "on");
    gAzaharProfileWindow = AzaharProfile::Clock::now();
#endif
    auto& system = Core::System::GetInstance();
#ifdef IOS
    // Initialization can throw before is_powered_on is set. retro_deinit
    // would then miss the partial machine and its active JIT pool leases.
    Core::System::ResultStatus load_result;
    try {
        load_result = system.Load(*emu_instance->emu_window, LibRetro::settings.file_path);
    } catch (const std::bad_alloc&) {
        system.Shutdown();
        Core::AOT::session.Reset();
        LibRetro::DisplayMessage("Low memory during startup. Try FastInterp.");
        return false;
    }
#else
    const auto load_result = system.Load(*emu_instance->emu_window, LibRetro::settings.file_path);
#endif

    switch (load_result) {
    case Core::System::ResultStatus::Success:
        break; // Expected case
    case Core::System::ResultStatus::ErrorGetLoader:
        LibRetro::DisplayMessage("Failed to obtain loader for specified ROM!");
        return false;
    case Core::System::ResultStatus::ErrorLoader:
        LibRetro::DisplayMessage("Failed to load ROM!");
        return false;
    case Core::System::ResultStatus::ErrorLoader_ErrorEncrypted:
        LibRetro::DisplayMessage("The game that you are trying to load must be decrypted before "
                                 "being used with Azahar.");
        return false;
    case Core::System::ResultStatus::ErrorLoader_ErrorInvalidFormat:
        LibRetro::DisplayMessage("Error while loading ROM: The ROM format is not supported.");
        return false;
    case Core::System::ResultStatus::ErrorLoader_ErrorGbaTitle:
        LibRetro::DisplayMessage(
            "Error loading the specified application as it is GBA Virtual Console");
        return false;
    case Core::System::ResultStatus::ErrorNotInitialized:
        LibRetro::DisplayMessage("CPUCore not initialized");
        return false;
    case Core::System::ResultStatus::ErrorSystemMode:
        LibRetro::DisplayMessage("Failed to determine system mode!");
        return false;
    default:
        LibRetro::DisplayMessage(
            ("Unknown error: " + std::to_string(static_cast<int>(load_result))).c_str());
        return false;
    }

    u64 program_id{};
    Core::System::GetInstance().GetAppLoader().ReadProgramId(program_id);
    Core::System::GetInstance().GPU().ApplyPerProgramSettings(program_id);

    if (Settings::values.use_disk_shader_cache
#ifdef IOS
        || Settings::values.graphics_api.GetValue() == Settings::GraphicsAPI::Vulkan
#endif
    ) {
#ifdef IOS
        if (Settings::values.graphics_api.GetValue() == Settings::GraphicsAPI::Vulkan) {
            const bool precompile = Settings::values.use_disk_shader_cache &&
                                    LibRetro::FetchVariable("AzaharShaderPrecompile", "on") == "on";
            if (precompile) {
                LibRetro::DisplayMessage("SHADER27_PROGRESS 0 0");
            }
            LibRetro::DisplayMessage("SHADER27 preparing cached Vulkan shaders");
            Core::System::GetInstance().GPU().Renderer().Rasterizer()->LoadDefaultDiskResources(
                false, [](auto, std::size_t current, std::size_t total, const std::string& stage) {
                    if (stage == "Pipeline precompile") {
                        const auto progress = "SHADER27_PROGRESS " + std::to_string(current) + " " +
                                              std::to_string(total);
                        LibRetro::DisplayMessage(progress.c_str());
                        return;
                    }
                    if (current != 0 && current != total &&
                        current % std::max<std::size_t>(1, total / 10) != 0) {
                        return;
                    }
                    const auto message = "SHADER27 " + stage + " " + std::to_string(current) + "/" +
                                         std::to_string(total);
                    LibRetro::DisplayMessage(message.c_str());
                });
            LibRetro::DisplayMessage("SHADER27 cached shader preparation finished");
        } else
#endif
        {
            Core::System::GetInstance().GPU().Renderer().Rasterizer()->LoadDefaultDiskResources(
                false, nullptr);
        }
    }

    setup_memory_maps();

    return true;
}

#ifdef ENABLE_OPENGL
static void* load_opengl_func(const char* name) {
    return (void*)emu_instance->hw_render.get_proc_address(name);
}
#endif

static void context_reset() {
    LOG_DEBUG(Frontend, "context_reset");

    switch (Settings::values.graphics_api.GetValue()) {
#ifdef ENABLE_OPENGL
    case Settings::GraphicsAPI::OpenGL:
#if defined(USING_GLES)
        Settings::values.use_gles = true;
        // Set the global GLES flag immediately to ensure any shader compilation
        // that happens before the Driver is created uses the correct version
        OpenGL::GLES = true;
#else
        Settings::values.use_gles = false;
        OpenGL::GLES = false;
#endif
        // Check to see if the frontend provides us with OpenGL symbols
        if (emu_instance->hw_render.get_proc_address != nullptr) {
            bool loaded = Settings::values.use_gles
                              ? gladLoadGLES2Loader((GLADloadproc)load_opengl_func)
                              : gladLoadGLLoader((GLADloadproc)load_opengl_func);

            if (!loaded) {
                LOG_CRITICAL(Frontend, "Glad failed to load (frontend-provided symbols)!");
                return;
            }
        } else {
            // Else, try to load them on our own
            if (!gladLoadGL()) {
                LOG_CRITICAL(Frontend, "Glad failed to load (internal symbols)!");
                return;
            }
        }
        break;
#endif
#ifdef ENABLE_VULKAN
    case Settings::GraphicsAPI::Vulkan:
        LibRetro::VulkanResetContext();
        break;
#endif
    default:
        // software renderer never gets here
        break;
    }

    emu_instance->emu_window->CreateContext();

    if (!emu_instance->game_loaded) {
        emu_instance->game_loaded = do_load_game();
    } else {
        // Game is already loaded, just recreate the renderer for the new GL context
        if (Settings::values.graphics_api.GetValue() == Settings::GraphicsAPI::OpenGL) {
            Core::System::GetInstance().GPU().RecreateRenderer(*emu_instance->emu_window, nullptr);
        }
    }
}

static void context_destroy() {
    LOG_DEBUG(Frontend, "context_destroy");
    if (emu_instance->game_loaded &&
        Settings::values.graphics_api.GetValue() == Settings::GraphicsAPI::OpenGL) {
        // Release the renderer's OpenGL resources
        Core::System::GetInstance().GPU().ReleaseRenderer();
    }
    emu_instance->emu_window->DestroyContext();
}

void retro_reset() {
    LOG_DEBUG(Frontend, "retro_reset");
    Core::System::GetInstance().Shutdown();
    emu_instance->game_loaded = do_load_game();
    emu_instance->first_run_loop = true;
}

/**
 * libretro callback; Called when a game is to be loaded.
 */
bool retro_load_game(const struct retro_game_info* info) {
#ifdef IOS
    Core::NativePreview::Reset();
    Core::AOT::state_title = Core::AOT::state_code = 0;
    Core::AOT::session.Reset();
#endif
    LOG_INFO(Frontend, "Starting Azahar RetroArch game...");

#if CITRA_ARCH(x86_64) && CITRA_HAS_SSE42
    if (!Common::GetCPUCaps().sse4_2) {
        LOG_CRITICAL(Frontend, "This CPU does not support SSE4.2, which is required by this build");
        LibRetro::DisplayMessage(
            "This CPU does not support SSE4.2, which is required by this build");
        return false;
    }
#endif

    UpdateSettings();

    // If using HW rendering, don't actually load the game here. azahar wants
    // the graphics context ready and available before calling System::Load.
    LibRetro::settings.file_path = info->path;

    // Early validation: check that the ROM can be loaded before committing to
    // the HW renderer setup. Without this, failures (encrypted ROMs, bad files)
    // are only detected in context_reset after retro_load_game already returned
    // true, leaving the frontend stuck on a black screen.
    // GetLoader + LoadKernelMemoryMode only read ROM headers — no renderer needed.
    {
        auto loader = Loader::GetLoader(LibRetro::settings.file_path);
        if (!loader) {
            LibRetro::DisplayMessage("Failed to obtain loader for the specified ROM.");
            return false;
        }
        auto [memory_mode, result] = loader->LoadKernelMemoryMode();
        if (result != Loader::ResultStatus::Success) {
            switch (result) {
            case Loader::ResultStatus::ErrorEncrypted:
                LibRetro::DisplayMessage(
                    "This ROM is encrypted and must be decrypted before use with Azahar.");
                break;
            case Loader::ResultStatus::ErrorInvalidFormat:
                LibRetro::DisplayMessage("The ROM format is not supported.");
                break;
            case Loader::ResultStatus::ErrorGbaTitle:
                LibRetro::DisplayMessage("GBA Virtual Console titles are not supported.");
                break;
            default:
                LibRetro::DisplayMessage("Failed to load ROM metadata.");
                break;
            }
            return false;
        }
#if defined(IOS) && defined(ENABLE_VULKAN)
        // Use the validated loader for all supported containers, including
        // compressed games. No extra ROM reads on the main thread.
        if (Settings::values.graphics_api.GetValue() == Settings::GraphicsAPI::Vulkan) {
            u64 id{};
            if (loader->ReadProgramId(id) != Loader::ResultStatus::Success)
                id = 0;
            LibRetro::ReportGameTitle(id);
        }
#endif
        // Stash the loader so System::Load can reuse it instead of re-opening
        Core::System::GetInstance().RegisterAppLoaderEarly(loader);
    }

    if (!LibRetro::SetPixelFormat(RETRO_PIXEL_FORMAT_XRGB8888)) {
        LibRetro::DisplayMessage("XRGB8888 is not supported.");
        return false;
    }

    emu_instance->emu_window->UpdateLayout();
    emu_instance->first_run_loop = true;

    switch (Settings::values.graphics_api.GetValue()) {
    case Settings::GraphicsAPI::OpenGL: {
#ifdef ENABLE_OPENGL
        LOG_INFO(Frontend, "Using OpenGL hw renderer");
        LibRetro::SetHWSharedContext();
#if defined(USING_GLES)
        emu_instance->hw_render.context_type = RETRO_HW_CONTEXT_OPENGLES3;
        emu_instance->hw_render.version_major = 3;
        emu_instance->hw_render.version_minor = 2;
#else
        emu_instance->hw_render.context_type = RETRO_HW_CONTEXT_OPENGL_CORE;
        emu_instance->hw_render.version_major = 4;
        emu_instance->hw_render.version_minor = 3;
#endif
        emu_instance->hw_render.context_reset = context_reset;
        emu_instance->hw_render.context_destroy = context_destroy;
        emu_instance->hw_render.cache_context = false;
        emu_instance->hw_render.bottom_left_origin = true;
        if (!LibRetro::SetHWRenderer(&emu_instance->hw_render)) {
            LibRetro::DisplayMessage("Failed to set HW renderer");
            return false;
        }
        LibRetro::SetFramebufferCallback(emu_instance->hw_render.get_current_framebuffer);
#endif
        break;
    }
    case Settings::GraphicsAPI::Vulkan: {
        // These braces are required (not only for consistency): vk_negotiation
        // below is declared with an initializer, so without an explicit scope
        // the following case label would jump past that initialization. MSVC
        // rejects that as error C2360 under /permissive- /WX.
#ifdef ENABLE_VULKAN
        LOG_INFO(Frontend, "Using Vulkan hw renderer");
        emu_instance->hw_render.context_type = RETRO_HW_CONTEXT_VULKAN;
        emu_instance->hw_render.version_major = VK_MAKE_VERSION(1, 1, 0);
        emu_instance->hw_render.version_minor = 0;
        emu_instance->hw_render.context_reset = context_reset;
        emu_instance->hw_render.context_destroy = context_destroy;
        emu_instance->hw_render.cache_context = true;
        if (!LibRetro::SetHWRenderer(&emu_instance->hw_render)) {
            LibRetro::DisplayMessage("Failed to set HW renderer");
            return false;
        }

        // Set up Vulkan context negotiation interface
        static const struct retro_hw_render_context_negotiation_interface_vulkan vk_negotiation = {
            RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_VULKAN,
            RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_VULKAN_VERSION,
            LibRetro::GetVulkanApplicationInfo,
            LibRetro::CreateVulkanDevice,
            nullptr, // destroy_device - not needed (frontend owns the device)
        };
        LibRetro::SetHWRenderContextNegotiationInterface(&vk_negotiation);
#endif
        break;
    }
    case Settings::GraphicsAPI::Software: {
        emu_instance->emu_window->CreateContext();
        emu_instance->game_loaded = do_load_game();
        if (!emu_instance->game_loaded)
            return false;
        break;
    }
    }

    uint64_t quirks =
        RETRO_SERIALIZATION_QUIRK_CORE_VARIABLE_SIZE | RETRO_SERIALIZATION_QUIRK_MUST_INITIALIZE;
    LibRetro::SetSerializationQuirks(quirks);

    return true;
}

static std::optional<std::vector<u8>> savestate = {};

#ifdef IOS
extern "C" __attribute__((visibility("default"))) bool azahar_ios_benchmark(
    LibRetro::IOSBench::Counters* out) {
    auto& system = Core::System::GetInstance();
    if (!out || !system.IsPoweredOn() || !system.perf_stats)
        return false;
    const auto& native = Core::AOT::session;
    *out = {static_cast<uint64_t>(system.CoreTiming().GetGlobalTimeUs().count()),
            system.perf_stats->GetGameFrameCount(),
            native.ticks,
            native.fallback,
            0,
            Settings::values.use_cpu_jit.GetValue(),
            native.HasPack(),
            native.Stale()};
    return true;
}

extern "C" __attribute__((visibility("default"))) bool azahar_ios_state_identity(uint64_t* title,
                                                                                 uint64_t* code) {
    auto& system = Core::System::GetInstance();
    if (!title || !code || !system.IsPoweredOn() ||
        system.GetSaveStateStatus() != Core::System::SaveStateStatus::NONE ||
        !system.GetAppLoader().SupportsSaveStates())
        return false;
    *title = Core::AOT::state_title;
    *code = Core::AOT::state_code;
    return *title && *code;
}
#endif

void retro_unload_game() {
    savestate.reset();
#ifdef IOS
    if (Core::NativePreview::active.load()) {
        ReportNativeMemory();
        char report[128];
        std::snprintf(report, sizeof(report), "NATIVE27 jit_translations=%u fastinterp_bindings=%u",
                      Core::NativePreview::jit_hits.load(),
                      Core::NativePreview::interp_hits.load());
        LibRetro::DisplayMessage(report);
    }
    Core::NativePreview::Reset();
#endif
    LOG_DEBUG(Frontend, "Unloading game...");
    Core::System::GetInstance().Shutdown();
#ifdef IOS
    if (Core::AOT::session.HasPack() ||
        AZFlight::Get(AZFlight::core_record.load(), AZFlight::CompositeMode))
        ReportAOT(true);
    Core::AOT::session.Reset();
#endif
}

unsigned retro_get_region() {
    return RETRO_REGION_NTSC;
}

bool retro_load_game_special(unsigned game_type, const struct retro_game_info* info,
                             size_t num_info) {
    return retro_load_game(info);
}

/// Drain any pending async kernel operations by running the emulation loop.
///
/// Savestates are unsafe to create while RunAsync operations (file I/O, network, etc.)
/// are in flight. The Qt frontend handles this by deferring serialization inside
/// System::RunLoop(): it sets a request flag via SendSignal(Signal::Save), and RunLoop
/// only performs the save when !kernel->AreAsyncOperationsPending() (see core.cpp).
///
/// The Qt frontend needs that indirection because its UI and emulation run on separate
/// threads. In libretro, the frontend calls API entry points (retro_run, retro_serialize,
/// etc.) sequentially, so we can call RunLoop() directly from here to drain pending ops,
/// then call SaveStateBuffer()/LoadStateBuffer() ourselves.
///
/// Note: RunLoop() can itself start new async operations (CPU executes HLE service calls),
/// so the pending count may not decrease monotonically. In practice games reach quiescent
/// points between frames; the 5-second timeout (matching RunLoop's existing handler)
/// covers the pathological case.
static bool DrainAsyncOperations(Core::System& system) {
    if (!system.KernelRunning() || !system.Kernel().AreAsyncOperationsPending()) {
        return true;
    }

    emu_instance->emu_window->suppressPresentation = true;
    auto start = std::chrono::steady_clock::now();

    while (system.Kernel().AreAsyncOperationsPending()) {
        if (std::chrono::steady_clock::now() - start > std::chrono::seconds(5)) {
            LOG_ERROR(Frontend, "Timed out waiting for async operations to complete");
            emu_instance->emu_window->suppressPresentation = false;
            return false;
        }
#ifdef IOS
        Core::System::ResultStatus result;
        try {
            result = system.RunLoop();
        } catch (const std::bad_alloc&) {
            emu_instance->emu_window->suppressPresentation = false;
            LibRetro::EndSession("Insufficient memory while preparing a state.");
            return false;
        }
#else
        auto result = system.RunLoop();
#endif
        if (result != Core::System::ResultStatus::Success) {
            emu_instance->emu_window->suppressPresentation = false;
            return false;
        }
    }

    emu_instance->emu_window->suppressPresentation = false;
    return true;
}

size_t retro_serialize_size() {
    auto& system = Core::System::GetInstance();
    if (!system.IsPoweredOn())
        return 0;

    if (!DrainAsyncOperations(system)) {
        savestate.reset();
        return 0;
    }

    try {
        savestate = system.SaveStateBuffer();
        return savestate->size();
    } catch (const std::exception& e) {
        LOG_ERROR(Frontend, "Error saving state: {}", e.what());
        savestate.reset();
        return 0;
    }
}

bool retro_serialize(void* data, size_t size) {
#ifdef IOS
    // Let the host release the staging buffer if the device is short of RAM.
    if (!data) {
        savestate.reset();
        return false;
    }
#endif
    if (!savestate.has_value())
        return false;
    if (size < savestate->size())
        return false;
    memcpy(data, savestate->data(), savestate->size());
    savestate.reset();
    return true;
}

bool retro_unserialize(const void* data, size_t size) {
    auto& system = Core::System::GetInstance();
    if (!system.IsPoweredOn())
        return false;

    if (!DrainAsyncOperations(system)) {
        return false;
    }

    try {
        if (!data || size < 256)
            return false;
        // The frontend owns this buffer until retro_unserialize returns.
        return system.LoadStateBuffer({static_cast<const u8*>(data), size});
    } catch (const std::exception& e) {
        LOG_ERROR(Frontend, "Error loading state: {}", e.what());
        return false;
    }
}

void* retro_get_memory_data(unsigned id) {
    // Memory is exposed via RETRO_ENVIRONMENT_SET_MEMORY_MAPS instead,
    // using virtual addresses for stable cheat/achievement support.
    return NULL;
}

size_t retro_get_memory_size(unsigned id) {
    return 0;
}

void retro_cheat_reset() {}

void retro_cheat_set(unsigned index, bool enabled, const char* code) {}
