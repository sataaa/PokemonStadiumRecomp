/*
 * rt64_render_context.cpp — Pokemon Stadium's RT64 wrapper.
 *
 * Adapted from Zelda64Recomp's src/main/rt64_render_context.cpp
 * (commit ab677e7). Same RT64 boilerplate; texture pack subsystem
 * removed (depends on mod loader we don't ship), overloaded.h
 * dependency dropped.
 *
 * The launcher no longer draws through RT64: it runs pre-boot in its own
 * SDL/GL window (src/main/recompui_launcher.cpp) before this render context is
 * created, so there is no RT64 render hook / RmlUi overlay here anymore.
 *
 * Modified 2026 by Matthew Stanley:
 *   - Diagnostic env-var overrides for menu-sprite-corruption
 *     investigation (PSR_RT64_RES_MULT, PSR_RT64_FILTERING,
 *     PSR_RT64_UPSCALE2D, PSR_RT64_THREEPOINT) so we can short-
 *     circuit user-config to specific values without touching
 *     persistent state.
 *
 * Copyright (c) 2026 Matthew Stanley
 */

// NOMINMAX must be defined before any include that pulls in Windows.h
// (RT64 headers do, transitively). Without it, Windows.h defines `max`
// and `min` as macros, breaking std::max/std::min calls.
#define NOMINMAX

#include <memory>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <cassert>
#include <cstdlib>

#define HLSL_CPU
#if defined(__ANDROID__)
#include <SDL.h>
#include <SDL_syswm.h>
#endif

#include "hle/rt64_application.h"

#include "ultramodern/ultramodern.hpp"
#include "ultramodern/config.hpp"
#include "librecomp/rdp.hpp"

#include "pokestadium_render.h"
#include "debug_server.h"
#include "recompui_launcher.h"
#ifdef PV_SPOKE
#include "pv_spoke.h"
#endif

static RT64::UserConfiguration::Antialiasing device_max_msaa = RT64::UserConfiguration::Antialiasing::None;
static bool sample_positions_supported = false;
static bool high_precision_fb_enabled = false;

static uint8_t DMEM[0x1000];
static uint8_t IMEM[0x1000];

unsigned int MI_INTR_REG = 0;

static void dummy_check_interrupts() {}

static RT64::UserConfiguration::Antialiasing compute_max_supported_aa(RT64::RenderSampleCounts bits) {
    if (bits & RT64::RenderSampleCount::Bits::COUNT_2) {
        if (bits & RT64::RenderSampleCount::Bits::COUNT_4) {
            if (bits & RT64::RenderSampleCount::Bits::COUNT_8) {
                return RT64::UserConfiguration::Antialiasing::MSAA8X;
            }
            return RT64::UserConfiguration::Antialiasing::MSAA4X;
        }
        return RT64::UserConfiguration::Antialiasing::MSAA2X;
    }
    return RT64::UserConfiguration::Antialiasing::None;
}

static RT64::UserConfiguration::AspectRatio to_rt64(ultramodern::renderer::AspectRatio option) {
    switch (option) {
        case ultramodern::renderer::AspectRatio::Original:    return RT64::UserConfiguration::AspectRatio::Original;
        case ultramodern::renderer::AspectRatio::Expand:      return RT64::UserConfiguration::AspectRatio::Expand;
        case ultramodern::renderer::AspectRatio::Manual:      return RT64::UserConfiguration::AspectRatio::Manual;
        case ultramodern::renderer::AspectRatio::OptionCount: return RT64::UserConfiguration::AspectRatio::OptionCount;
    }
    return RT64::UserConfiguration::AspectRatio::Original;
}

static RT64::UserConfiguration::Antialiasing to_rt64(ultramodern::renderer::Antialiasing option) {
    switch (option) {
        case ultramodern::renderer::Antialiasing::None:        return RT64::UserConfiguration::Antialiasing::None;
        case ultramodern::renderer::Antialiasing::MSAA2X:      return RT64::UserConfiguration::Antialiasing::MSAA2X;
        case ultramodern::renderer::Antialiasing::MSAA4X:      return RT64::UserConfiguration::Antialiasing::MSAA4X;
        case ultramodern::renderer::Antialiasing::MSAA8X:      return RT64::UserConfiguration::Antialiasing::MSAA8X;
        case ultramodern::renderer::Antialiasing::OptionCount: return RT64::UserConfiguration::Antialiasing::OptionCount;
    }
    return RT64::UserConfiguration::Antialiasing::None;
}

static RT64::UserConfiguration::RefreshRate to_rt64(ultramodern::renderer::RefreshRate option) {
    switch (option) {
        case ultramodern::renderer::RefreshRate::Original:    return RT64::UserConfiguration::RefreshRate::Original;
        case ultramodern::renderer::RefreshRate::Display:     return RT64::UserConfiguration::RefreshRate::Display;
        case ultramodern::renderer::RefreshRate::Manual:      return RT64::UserConfiguration::RefreshRate::Manual;
        case ultramodern::renderer::RefreshRate::OptionCount: return RT64::UserConfiguration::RefreshRate::OptionCount;
    }
    return RT64::UserConfiguration::RefreshRate::Original;
}

static RT64::UserConfiguration::InternalColorFormat to_rt64(ultramodern::renderer::HighPrecisionFramebuffer option) {
    switch (option) {
        case ultramodern::renderer::HighPrecisionFramebuffer::Off:         return RT64::UserConfiguration::InternalColorFormat::Standard;
        case ultramodern::renderer::HighPrecisionFramebuffer::On:          return RT64::UserConfiguration::InternalColorFormat::High;
        case ultramodern::renderer::HighPrecisionFramebuffer::Auto:        return RT64::UserConfiguration::InternalColorFormat::Automatic;
        case ultramodern::renderer::HighPrecisionFramebuffer::OptionCount: return RT64::UserConfiguration::InternalColorFormat::OptionCount;
    }
    return RT64::UserConfiguration::InternalColorFormat::Automatic;
}

static void set_application_user_config(RT64::Application* application,
                                        const ultramodern::renderer::GraphicsConfig& config) {
    // SUPERSAMPLING — Manual mode, driven by the launcher's menu-safe preset
    // (Settings > Supersampling: off|2x|4x, default 2x). The N64 models look
    // awful without SSAA (rainbow speckle on sub-pixel-thin geometry), so we do
    // NOT let config.res_option decide it. The preset keeps the PRESENTED image
    // at resMult/downsample == 3 (960x720, the window's native 3x scale) — the
    // ratio the #12 uniform framebuffer-scale fix keeps the 2D menus correct
    // under — and only varies the supersampling depth. Default 2x == render
    // 1920x1440, box-filter down by 2 to 720p (the historical hardcoded value).
    application->userConfig.resolution = RT64::UserConfiguration::Resolution::Manual;
    {
        // ds_option carries the launcher's supersampling preset (1/2/4). Render
        // at 3*ds the N64 base and box-filter down by ds, so the PRESENTED image
        // stays at 3x (the native window scale the #12 menu fix needs). Guard an
        // unset/invalid value to the historical 2x default.
        int ds = config.ds_option;
        if (ds != 1 && ds != 2 && ds != 4) ds = 2;
        application->userConfig.resolutionMultiplier = 3.0 * static_cast<double>(ds);
        application->userConfig.downsampleMultiplier = ds;
    }

    switch (config.hr_option) {
        default:
        case ultramodern::renderer::HUDRatioMode::Original:
            application->userConfig.extAspectRatio = RT64::UserConfiguration::AspectRatio::Original;
            break;
        case ultramodern::renderer::HUDRatioMode::Clamp16x9:
            application->userConfig.extAspectRatio = RT64::UserConfiguration::AspectRatio::Manual;
            application->userConfig.extAspectTarget = 16.0/9.0;
            break;
        case ultramodern::renderer::HUDRatioMode::Full:
            application->userConfig.extAspectRatio = RT64::UserConfiguration::AspectRatio::Expand;
            break;
    }

    application->userConfig.aspectRatio = to_rt64(config.ar_option);
    // Anti-aliasing — driven by the launcher's msaa_option (Settings >
    // Antialiasing: off|2x|4x|8x, default 4x). The N64 models' hard polygon
    // silhouettes alias badly without it, so the default stays 4x. (PSR_RT64_MSAA
    // below still overrides raw for A/B testing.)
    application->userConfig.antialiasing = to_rt64(config.msaa_option);
    application->userConfig.refreshRate = to_rt64(config.rr_option);
    application->userConfig.refreshRateTarget = config.rr_manual_value;
    application->userConfig.internalColorFormat = to_rt64(config.hpfb_option);
    application->userConfig.displayBuffering = RT64::UserConfiguration::DisplayBuffering::Triple;

    // Three-point filtering produces horizontal color leaks on Stadium's
    // clamped 2D menu panel textures. Keep the override below available for
    // renderer A/B tests, but default this port to true bilinear sampling.
    application->userConfig.threePointFiltering = false;

    // PSR diagnostic overrides for menu-sprite-corruption investigation
    // (dev/sprite-corruption-menu-borders branch). RT64's defaults are
    // filtering=AntiAliasedPixelScaling, upscale2D=ScaledOnly,
    // threePointFiltering=true. Setting env vars short-circuits to specific values; an
    // unset/empty env var leaves the default.
    if (const char* r = std::getenv("PSR_RT64_RES_MULT")) {
        char* end = nullptr;
        double m = std::strtod(r, &end);
        if (end != r && m >= 1.0 && m <= 16.0) {
            application->userConfig.resolution = RT64::UserConfiguration::Resolution::Manual;
            application->userConfig.resolutionMultiplier = m;
            application->userConfig.downsampleMultiplier = 1;
            std::fprintf(stderr, "[psr-rt64] forced resolution = Manual, resolutionMultiplier = %.2f, downsampleMultiplier = 1\n", m);
        } else {
            std::fprintf(stderr, "[psr-rt64] PSR_RT64_RES_MULT='%s' rejected (need float in [1.0, 16.0])\n", r);
        }
    }
    // Supersampling control. RT64 renders at resolutionMultiplier and box-filters
    // down by downsampleMultiplier; the presented image is their ratio. To
    // supersample WITHOUT the non-native present-rescale that corrupts 2D menus,
    // pair a high PSR_RT64_RES_MULT with this so the OUTPUT matches the window's
    // native integer scale (e.g. at a 720p window: RES_MULT=6 + DOWNSAMPLE=2 =>
    // render 1440p, output 720p, 2x2 supersampled 3D, menus untouched).
    if (const char* d = std::getenv("PSR_RT64_DOWNSAMPLE")) {
        int dm = std::atoi(d);
        if (dm >= 1 && dm <= 8) {
            application->userConfig.downsampleMultiplier = dm;
            std::fprintf(stderr, "[psr-rt64] forced downsampleMultiplier = %d\n", dm);
        } else {
            std::fprintf(stderr, "[psr-rt64] PSR_RT64_DOWNSAMPLE='%s' rejected (need int in [1,8])\n", d);
        }
    }
    // Frame interpolation (experimental): launcher.cfg framerate=60 makes RT64 draw
    // 60 frames per second, generating in-between frames from the game's 30 (the
    // game logic is unchanged). Fast motion can glitch for a frame (Dratini's body
    // splits). PSR_RT64_FPS=<n> overrides it for testing.
#ifndef PV_SPOKE
    if (pkmnstadium::recompui::startup_framerate() == 60) {
        application->userConfig.refreshRate = RT64::UserConfiguration::RefreshRate::Manual;
        application->userConfig.refreshRateTarget = 60;
    }
#endif
    if (const char* f = std::getenv("PSR_RT64_FPS")) {
        const int fps = std::atoi(f);
        if (fps >= 30 && fps <= 240) {
            application->userConfig.refreshRate = RT64::UserConfiguration::RefreshRate::Manual;
            application->userConfig.refreshRateTarget = fps;
            std::fprintf(stderr, "[psr-rt64] forced refresh rate = %d fps (interpolated)\n", fps);
        }
    }
    // High-precision (16-bit float) colour buffers: RT64's Automatic picks them
    // when the GPU prefers HDR. PSR_RT64_HDR=0/1 forces Standard/High.
    if (const char* h = std::getenv("PSR_RT64_HDR")) {
        application->userConfig.internalColorFormat = (h[0] == '1')
            ? RT64::UserConfiguration::InternalColorFormat::High
            : RT64::UserConfiguration::InternalColorFormat::Standard;
        std::fprintf(stderr, "[psr-rt64] forced internal colour format = %s\n", h[0] == '1' ? "High" : "Standard");
    }
    if (const char* f = std::getenv("PSR_RT64_FILTERING")) {
        if (!std::strcmp(f, "Nearest")) {
            application->userConfig.filtering = RT64::UserConfiguration::Filtering::Nearest;
            std::fprintf(stderr, "[psr-rt64] forced filtering = Nearest\n");
        } else if (!std::strcmp(f, "Linear")) {
            application->userConfig.filtering = RT64::UserConfiguration::Filtering::Linear;
            std::fprintf(stderr, "[psr-rt64] forced filtering = Linear\n");
        } else if (!std::strcmp(f, "AAPS")) {
            application->userConfig.filtering = RT64::UserConfiguration::Filtering::AntiAliasedPixelScaling;
            std::fprintf(stderr, "[psr-rt64] forced filtering = AntiAliasedPixelScaling\n");
        }
    }
    if (const char* u = std::getenv("PSR_RT64_UPSCALE2D")) {
        if (!std::strcmp(u, "Original")) {
            application->userConfig.upscale2D = RT64::UserConfiguration::Upscale2D::Original;
            std::fprintf(stderr, "[psr-rt64] forced upscale2D = Original\n");
        } else if (!std::strcmp(u, "ScaledOnly")) {
            application->userConfig.upscale2D = RT64::UserConfiguration::Upscale2D::ScaledOnly;
            std::fprintf(stderr, "[psr-rt64] forced upscale2D = ScaledOnly\n");
        } else if (!std::strcmp(u, "All")) {
            application->userConfig.upscale2D = RT64::UserConfiguration::Upscale2D::All;
            std::fprintf(stderr, "[psr-rt64] forced upscale2D = All\n");
        }
    }
    if (const char* aa = std::getenv("PSR_RT64_MSAA")) {
        using AA = RT64::UserConfiguration::Antialiasing;
        if (!std::strcmp(aa, "None") || !std::strcmp(aa, "0")) {
            application->userConfig.antialiasing = AA::None;
        } else if (!std::strcmp(aa, "MSAA2X") || !std::strcmp(aa, "2")) {
            application->userConfig.antialiasing = AA::MSAA2X;
        } else if (!std::strcmp(aa, "MSAA4X") || !std::strcmp(aa, "4")) {
            application->userConfig.antialiasing = AA::MSAA4X;
        } else if (!std::strcmp(aa, "MSAA8X") || !std::strcmp(aa, "8")) {
            application->userConfig.antialiasing = AA::MSAA8X;
        }
        std::fprintf(stderr, "[psr-rt64] forced antialiasing via PSR_RT64_MSAA='%s'\n", aa);
    }
    if (const char* tp = std::getenv("PSR_RT64_THREEPOINT")) {
        if (!std::strcmp(tp, "0") || !std::strcmp(tp, "false")) {
            application->userConfig.threePointFiltering = false;
            std::fprintf(stderr, "[psr-rt64] forced threePointFiltering = false\n");
        } else {
            application->userConfig.threePointFiltering = true;
            std::fprintf(stderr, "[psr-rt64] forced threePointFiltering = true\n");
        }
    }
}

static ultramodern::renderer::SetupResult map_setup_result(RT64::Application::SetupResult rt64_result) {
    switch (rt64_result) {
        case RT64::Application::SetupResult::Success:                 return ultramodern::renderer::SetupResult::Success;
        case RT64::Application::SetupResult::DynamicLibrariesNotFound: return ultramodern::renderer::SetupResult::DynamicLibrariesNotFound;
        case RT64::Application::SetupResult::InvalidGraphicsAPI:      return ultramodern::renderer::SetupResult::InvalidGraphicsAPI;
        case RT64::Application::SetupResult::GraphicsAPINotFound:     return ultramodern::renderer::SetupResult::GraphicsAPINotFound;
        case RT64::Application::SetupResult::GraphicsDeviceNotFound:  return ultramodern::renderer::SetupResult::GraphicsDeviceNotFound;
    }
    fprintf(stderr, "Unhandled `RT64::Application::SetupResult` ?\n");
    assert(false);
    std::exit(EXIT_FAILURE);
}

static ultramodern::renderer::GraphicsApi map_graphics_api(RT64::UserConfiguration::GraphicsAPI api) {
    switch (api) {
        case RT64::UserConfiguration::GraphicsAPI::D3D12:     return ultramodern::renderer::GraphicsApi::D3D12;
        case RT64::UserConfiguration::GraphicsAPI::Vulkan:    return ultramodern::renderer::GraphicsApi::Vulkan;
        case RT64::UserConfiguration::GraphicsAPI::Metal:     return ultramodern::renderer::GraphicsApi::Metal;
        case RT64::UserConfiguration::GraphicsAPI::Automatic: return ultramodern::renderer::GraphicsApi::Auto;
    }
    fprintf(stderr, "Unhandled `RT64::UserConfiguration::GraphicsAPI` ?\n");
    assert(false);
    std::exit(EXIT_FAILURE);
}

pokestadium::renderer::RT64Context::RT64Context(uint8_t* rdram,
                                                ultramodern::renderer::WindowHandle window_handle,
                                                bool debug) {
    static unsigned char dummy_rom_header[0x40];

    RT64::Application::Core appCore{};
#if defined(_WIN32)
    appCore.window = window_handle.window;
#elif defined(__ANDROID__)
    // RT64 creates its Vulkan surface from the ANativeWindow behind the SDL window.
    SDL_SysWMinfo wmInfo;
    SDL_VERSION(&wmInfo.version);
    SDL_GetWindowWMInfo(window_handle, &wmInfo);
    appCore.window = wmInfo.info.android.window;
#elif defined(__linux__)
    appCore.window = window_handle;
#elif defined(__APPLE__)
    appCore.window.window = window_handle.window;
    appCore.window.view = window_handle.view;
#endif

    appCore.checkInterrupts = dummy_check_interrupts;

    appCore.HEADER = dummy_rom_header;
    appCore.RDRAM = rdram;
    appCore.DMEM = DMEM;
    appCore.IMEM = IMEM;

    appCore.MI_INTR_REG = &MI_INTR_REG;

    auto& dpc_regs = recomp::rdp::dp_registers();
    appCore.DPC_START_REG = &dpc_regs.start;
    appCore.DPC_END_REG = &dpc_regs.end;
    appCore.DPC_CURRENT_REG = &dpc_regs.current;
    appCore.DPC_STATUS_REG = &dpc_regs.status;
    appCore.DPC_CLOCK_REG = &dpc_regs.clock;
    appCore.DPC_BUFBUSY_REG = &dpc_regs.bufbusy;
    appCore.DPC_PIPEBUSY_REG = &dpc_regs.pipebusy;
    appCore.DPC_TMEM_REG = &dpc_regs.tmem;

    ultramodern::renderer::ViRegs* vi_regs = ultramodern::renderer::get_vi_regs();
    appCore.VI_STATUS_REG        = &vi_regs->VI_STATUS_REG;
    appCore.VI_ORIGIN_REG        = &vi_regs->VI_ORIGIN_REG;
    appCore.VI_WIDTH_REG         = &vi_regs->VI_WIDTH_REG;
    appCore.VI_INTR_REG          = &vi_regs->VI_INTR_REG;
    appCore.VI_V_CURRENT_LINE_REG = &vi_regs->VI_V_CURRENT_LINE_REG;
    appCore.VI_TIMING_REG        = &vi_regs->VI_TIMING_REG;
    appCore.VI_V_SYNC_REG        = &vi_regs->VI_V_SYNC_REG;
    appCore.VI_H_SYNC_REG        = &vi_regs->VI_H_SYNC_REG;
    appCore.VI_LEAP_REG          = &vi_regs->VI_LEAP_REG;
    appCore.VI_H_START_REG       = &vi_regs->VI_H_START_REG;
    appCore.VI_V_START_REG       = &vi_regs->VI_V_START_REG;
    appCore.VI_V_BURST_REG       = &vi_regs->VI_V_BURST_REG;
    appCore.VI_X_SCALE_REG       = &vi_regs->VI_X_SCALE_REG;
    appCore.VI_Y_SCALE_REG       = &vi_regs->VI_Y_SCALE_REG;

    RT64::ApplicationConfiguration appConfig;
    appConfig.useConfigurationFile = false;
#ifdef PV_SPOKE
    appConfig.detectDataPath = false; // no folder of its own
#endif

    app = std::make_unique<RT64::Application>(appCore, appConfig);

    auto& cur_config = ultramodern::renderer::get_graphics_config();
    set_application_user_config(app.get(), cur_config);
    app->userConfig.developerMode = debug;
    // Force gbi depth branches to prevent LODs from kicking in.
    app->enhancementConfig.f3dex.forceBranch = true;
    // Scale LODs based on the output resolution.
    app->enhancementConfig.textureLOD.scale = true;
    // RT64's "render to RAM" copies each frame back into RDRAM because the game
    // reads its own framebuffer (menu images and battle portraits break without
    // it). PSR_RT64_RENDER_TO_RAM=0 turns it off, for performance comparisons only.
    if (const char* r = std::getenv("PSR_RT64_RENDER_TO_RAM"); r != nullptr && r[0] == '0') {
        app->emulatorConfig.framebuffer.renderToRAM = false;
        std::fprintf(stderr, "[psr-rt64] render to RAM off (PSR_RT64_RENDER_TO_RAM=0): menus and portraits will break\n");
    }

    switch (cur_config.api_option) {
        case ultramodern::renderer::GraphicsApi::D3D12:
            app->userConfig.graphicsAPI = RT64::UserConfiguration::GraphicsAPI::D3D12; break;
        case ultramodern::renderer::GraphicsApi::Vulkan:
            app->userConfig.graphicsAPI = RT64::UserConfiguration::GraphicsAPI::Vulkan; break;
        case ultramodern::renderer::GraphicsApi::Metal:
            app->userConfig.graphicsAPI = RT64::UserConfiguration::GraphicsAPI::Metal; break;
        case ultramodern::renderer::GraphicsApi::Auto:
            app->userConfig.graphicsAPI = RT64::UserConfiguration::GraphicsAPI::Automatic; break;
    }

    uint32_t thread_id = 0;
#ifdef _WIN32
    thread_id = window_handle.thread_id;
#endif
    setup_result = map_setup_result(app->setup(thread_id));
    // Diagnosis switch: PSR_RT64_UBERSHADERS_ONLY=1 draws everything with RT64's
    // ubershader (as before rt64 patch 0004), to tell whether a glitch comes from
    // the specialised shaders. Slow on handhelds.
    if (const char* u = std::getenv("PSR_RT64_UBERSHADERS_ONLY"); u != nullptr && u[0] == '1' && app->workloadQueue) {
        app->workloadQueue->ubershadersOnly = true;
        std::fprintf(stderr, "[psr-rt64] ubershaders only (PSR_RT64_UBERSHADERS_ONLY=1)\n");
    }
    chosen_api = map_graphics_api(app->chosenGraphicsAPI);
    if (setup_result != ultramodern::renderer::SetupResult::Success) {
        app = nullptr;
        return;
    }

    app->setFullScreen(cur_config.wm_option == ultramodern::renderer::WindowMode::Fullscreen);

    if (app->device->getCapabilities().sampleLocations) {
        RT64::RenderSampleCounts color_sample_counts = app->device->getSampleCountsSupported(RT64::RenderFormat::R8G8B8A8_UNORM);
        RT64::RenderSampleCounts depth_sample_counts = app->device->getSampleCountsSupported(RT64::RenderFormat::D32_FLOAT);
        RT64::RenderSampleCounts common_sample_counts = color_sample_counts & depth_sample_counts;
        device_max_msaa = compute_max_supported_aa(common_sample_counts);
        sample_positions_supported = true;
    }
    else {
        device_max_msaa = RT64::UserConfiguration::Antialiasing::None;
        sample_positions_supported = false;
    }

    high_precision_fb_enabled = app->shaderLibrary->usesHDR;
    std::fprintf(stderr,
                 "[rt64-config] res mult %.2f downsample %d, msaa %d, refresh mode %d target %d, hdr %d, "
                 "swapchain %ux%u @ %u Hz, filtering %d, upscale2D %d\n",
                 app->userConfig.resolutionMultiplier, int(app->userConfig.downsampleMultiplier),
                 int(app->userConfig.antialiasing), int(app->userConfig.refreshRate),
                 int(app->userConfig.refreshRateTarget), int(high_precision_fb_enabled),
                 app->sharedQueueResources->swapChainWidth, app->sharedQueueResources->swapChainHeight,
                 app->sharedQueueResources->swapChainRate, int(app->userConfig.filtering),
                 int(app->userConfig.upscale2D));
}

pokestadium::renderer::RT64Context::~RT64Context() = default;

extern "C" void pkmnstadium_gdl_submit_snapshot(uint8_t* rdram, uint32_t dl_vaddr,
                                                uint64_t submit_seq);

// Frame timing for performance work: every 5 s, one "[frame-stats]" line in the
// log with the game's frame rate (screen updates per second), the longest gap
// between frames, how many gaps were over 50 ms, and how long RT64 took to
// process each graphics display list (average and worst).
namespace RT64 {
extern std::atomic<uint64_t> psrGpuWaitUs;
extern std::atomic<uint64_t> psrGpuWaitMaxUs;
extern std::atomic<uint64_t> psrGpuFrames;
}

namespace {
struct FrameStats {
    using clock = std::chrono::steady_clock;
    clock::time_point window_start = clock::now();
    clock::time_point last_frame{};
    uint32_t frames = 0;
    uint32_t hitches = 0;
    double max_gap_ms = 0;
    uint32_t dls = 0;
    double dl_total_ms = 0;
    double dl_max_ms = 0;

    void on_dl(double ms) {
        ++dls;
        dl_total_ms += ms;
        dl_max_ms = std::max(dl_max_ms, ms);
    }

    uint32_t shaders = 0; // specialised shaders built so far (the rest draw with the ubershader)

    void on_frame() {
        const auto now = clock::now();
        if (last_frame != clock::time_point{}) {
            const double gap = std::chrono::duration<double, std::milli>(now - last_frame).count();
            max_gap_ms = std::max(max_gap_ms, gap);
            if (gap > 50.0) ++hitches;
        }
        last_frame = now;
        ++frames;
        const double window = std::chrono::duration<double>(now - window_start).count();
        if (window >= 5.0) {
            const uint64_t gpu_us = RT64::psrGpuWaitUs.exchange(0);
            const uint64_t gpu_max_us = RT64::psrGpuWaitMaxUs.exchange(0);
            const uint64_t gpu_frames = RT64::psrGpuFrames.exchange(0);
            std::fprintf(stderr,
                         "[frame-stats] %.1f fps, max gap %.0f ms, %u over 50 ms; dl %.1f/s avg %.2f ms max %.1f ms; "
                         "gpu %.1f/s avg %.2f ms max %.1f ms; %u shaders\n",
                         frames / window, max_gap_ms, hitches, dls / window, dls ? dl_total_ms / dls : 0.0,
                         dl_max_ms, gpu_frames / window, gpu_frames ? gpu_us / 1000.0 / gpu_frames : 0.0,
                         gpu_max_us / 1000.0, shaders);
#ifdef PV_SPOKE
            pkmnstadium::pv_spoke::log_picture_stats(window);
#endif
            const uint32_t keep_shaders = shaders;
            *this = FrameStats{};
            shaders = keep_shaders;
            last_frame = now;
        }
    }
};
FrameStats s_frame_stats; // send_dl and update_screen both run on the graphics thread
} // namespace

void pokestadium::renderer::RT64Context::send_dl(const OSTask* task) {
    pkmnstadium::dbg::g_send_dl_count.fetch_add(1);
    switch (task->t.type) {
        case M_GFXTASK:    pkmnstadium::dbg::g_send_dl_gfx_count.fetch_add(1); break;
        case M_AUDTASK:    pkmnstadium::dbg::g_send_dl_audio_count.fetch_add(1); break;
        default:           pkmnstadium::dbg::g_send_dl_other_count.fetch_add(1); break;
    }
    /* Snapshot every G_DL push=1 (CALL) target's first 16 bytes BEFORE handing
     * the DL to RT64. submit_seq = current send_dl_gfx counter so we can
     * correlate with the walk-time snapshot the interpreter takes. */
    if (task->t.type == M_GFXTASK) {
        uint64_t submit_seq = pkmnstadium::dbg::g_send_dl_gfx_count.load();
        pkmnstadium_gdl_submit_snapshot(app->core.RDRAM,
                                        task->t.data_ptr & 0x3FFFFFF,
                                        submit_seq);
    }
    const auto dl_start = std::chrono::steady_clock::now();
    app->state->rsp->reset();
    app->interpreter->loadUCodeGBI(task->t.ucode & 0x3FFFFFF, task->t.ucode_data & 0x3FFFFFF, true);
    app->processDisplayLists(app->core.RDRAM, task->t.data_ptr & 0x3FFFFFF, 0, true);
    if (task->t.type == M_GFXTASK) {
        s_frame_stats.on_dl(
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - dl_start).count());
    }
}

void pokestadium::renderer::RT64Context::update_screen() {
    pkmnstadium::dbg::g_update_screen_count.fetch_add(1);
    s_frame_stats.shaders = app->rasterShaderCache->shaderCount();
    s_frame_stats.on_frame();
    app->updateScreen();
}

void pokestadium::renderer::RT64Context::shutdown() {
    if (app != nullptr) {
        app->end();
    }
}

bool pokestadium::renderer::RT64Context::update_config(
        const ultramodern::renderer::GraphicsConfig& old_config,
        const ultramodern::renderer::GraphicsConfig& new_config) {
    if (old_config == new_config) {
        return false;
    }
    if (new_config.wm_option != old_config.wm_option) {
        app->setFullScreen(new_config.wm_option == ultramodern::renderer::WindowMode::Fullscreen);
    }
    set_application_user_config(app.get(), new_config);
    app->updateUserConfig(true);
    if (new_config.msaa_option != old_config.msaa_option) {
        app->updateMultisampling();
    }
    return true;
}

void pokestadium::renderer::RT64Context::enable_instant_present() {
    app->enhancementConfig.presentation.mode = RT64::EnhancementConfiguration::Presentation::Mode::PresentEarly;
    app->updateEnhancementConfig();
}

uint32_t pokestadium::renderer::RT64Context::get_display_framerate() const {
    return app->presentQueue->ext.sharedResources->swapChainRate;
}

float pokestadium::renderer::RT64Context::get_resolution_scale() const {
    constexpr int ReferenceHeight = 240;
    switch (app->userConfig.resolution) {
        case RT64::UserConfiguration::Resolution::WindowIntegerScale:
            if (app->sharedQueueResources->swapChainHeight > 0) {
                return std::max(float((app->sharedQueueResources->swapChainHeight + ReferenceHeight - 1) / ReferenceHeight), 1.0f);
            }
            return 1.0f;
        case RT64::UserConfiguration::Resolution::Manual:
            return float(app->userConfig.resolutionMultiplier);
        case RT64::UserConfiguration::Resolution::Original:
        default:
            return 1.0f;
    }
}

std::unique_ptr<ultramodern::renderer::RendererContext>
pokestadium::renderer::create_render_context(uint8_t* rdram,
                                             ultramodern::renderer::WindowHandle window_handle,
                                             bool developer_mode) {
    return std::make_unique<pokestadium::renderer::RT64Context>(rdram, window_handle, developer_mode);
}
