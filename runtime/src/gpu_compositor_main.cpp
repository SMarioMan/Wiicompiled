#include "gpu_compositor_main.h"

#include "runtime_config.h"
#include "runtime_log.h"
#include "runtime_product.h"
#include "shared_gpu_compositor.h"

#include <aurora/aurora.h>
#include <aurora/event.h>
#include <SDL3/SDL_events.h>
#include <SDL3/SDL_keycode.h>
#include <SDL3/SDL_video.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace GpuCompositor {
namespace {

#ifdef _WIN32
struct MappedBacking {
    HANDLE handle = nullptr;
    const uint8_t* localBase = nullptr;
    uint64_t clientBase = 0;
    uint64_t size = 0;

    void Reset() noexcept {
        if (localBase) {
            UnmapViewOfFile(localBase);
            localBase = nullptr;
        }
        if (handle) {
            CloseHandle(handle);
            handle = nullptr;
        }
        clientBase = 0;
        size = 0;
    }
};

struct SlotConnection {
    uint32_t slotIndex = 0;
    uint32_t mappedPid = 0;
    SharedGpuCompositor::SharedGpuSlotArena* arena = nullptr;
    MappedBacking mem1{};
    MappedBacking mem2{};
    MappedBacking kamek{};
    uint64_t lastFrameRendered = 0;
    bool everMappedMem = false;

    void ResetMemory() noexcept {
        mem1.Reset();
        mem2.Reset();
        kamek.Reset();
        everMappedMem = false;
    }

    void ResetAll() noexcept {
        ResetMemory();
        if (arena) {
            UnmapViewOfFile(arena);
            arena = nullptr;
        }
        mappedPid = 0;
    }

    ~SlotConnection() { ResetAll(); }
};

thread_local const SlotConnection* tl_activeSlot = nullptr;

uint64_t TranslateClientPtr(uint64_t clientPtr) {
    const SlotConnection* slot = tl_activeSlot;
    if (!slot || clientPtr == 0) {
        return clientPtr;
    }
    if (slot->mem1.localBase && clientPtr >= slot->mem1.clientBase &&
        clientPtr < slot->mem1.clientBase + slot->mem1.size) {
        return reinterpret_cast<uint64_t>(slot->mem1.localBase) + (clientPtr - slot->mem1.clientBase);
    }
    if (slot->mem2.localBase && clientPtr >= slot->mem2.clientBase &&
        clientPtr < slot->mem2.clientBase + slot->mem2.size) {
        return reinterpret_cast<uint64_t>(slot->mem2.localBase) + (clientPtr - slot->mem2.clientBase);
    }
    if (slot->kamek.localBase && clientPtr >= slot->kamek.clientBase &&
        clientPtr < slot->kamek.clientBase + slot->kamek.size) {
        return reinterpret_cast<uint64_t>(slot->kamek.localBase) + (clientPtr - slot->kamek.clientBase);
    }
    return clientPtr;
}

bool MapBackingReadOnly(uint32_t slotIndex, uint32_t backingId, uint64_t clientBase, uint64_t sizeBytes,
                        MappedBacking& out) noexcept {
    if (clientBase == 0 || sizeBytes == 0) {
        return false;
    }
    wchar_t name[96]{};
    SharedGpuCompositor::FormatMemSectionName(name, 96, slotIndex, backingId);
    HANDLE h = OpenFileMappingW(FILE_MAP_READ, FALSE, name);
    if (!h) {
        return false;
    }
    void* view = MapViewOfFile(h, FILE_MAP_READ, 0, 0, static_cast<SIZE_T>(sizeBytes));
    if (!view) {
        CloseHandle(h);
        return false;
    }
    out.handle = h;
    out.localBase = static_cast<const uint8_t*>(view);
    out.clientBase = clientBase;
    out.size = sizeBytes;
    return true;
}

bool EnsureSlotReady(SlotConnection& conn) noexcept {
    if (!conn.arena) {
        conn.arena = SharedGpuCompositor::OpenSlotArena(conn.slotIndex, false);
        if (!conn.arena) {
            return false;
        }
    }
    if (conn.arena->magic != SharedGpuCompositor::kSlotMagic) {
        return false;
    }
    if (conn.arena->memReady.load(std::memory_order_acquire) == 0u) {
        return false;
    }
    const uint32_t pid = conn.arena->clientPid;
    if (conn.everMappedMem && pid != conn.mappedPid) {
        conn.ResetMemory();
    }
    if (!conn.everMappedMem) {
        const bool ok1 = MapBackingReadOnly(conn.slotIndex, 0u, conn.arena->clientMem1HostBase,
                                            conn.arena->clientMem1Size, conn.mem1);
        const bool ok2 = MapBackingReadOnly(conn.slotIndex, 1u, conn.arena->clientMem2HostBase,
                                            conn.arena->clientMem2Size, conn.mem2);
        if (!ok1 || !ok2) {
            conn.ResetMemory();
            return false;
        }
        // Kamek overlay is optional (not present in base builds)
        (void)MapBackingReadOnly(conn.slotIndex, 2u, conn.arena->clientKamekHostBase,
                                 conn.arena->clientKamekSize, conn.kamek);
        conn.mappedPid = pid;
        conn.everMappedMem = true;
    }
    return true;
}
#endif

// Compute optimal (cols, rows) for `count` tiles in a window of (winW, winH).
// Allows tile aspect ratios from 4:3 (narrowest) to 32:9 (widest) with the primary
// goal of minimizing empty grid cells (gaps), and among equal/similar gap counts
// preferring tiles closest to the ideal 16:9 aspect ratio.
void ComputeDynamicGrid(uint32_t count, uint32_t winW, uint32_t winH,
                        uint32_t fixedCols, uint32_t fixedRows,
                        uint32_t& outCols, uint32_t& outRows) noexcept {
    if (fixedCols > 0 && fixedRows > 0) {
        outCols = fixedCols;
        outRows = fixedRows;
        return;
    }
    count = std::max<uint32_t>(1u, count);
    if (winW == 0) winW = 1920u;
    if (winH == 0) winH = 1080u;

    constexpr double kMinAspect = 4.0 / 3.0;    // 1.3333...
    constexpr double kMaxAspect = 32.0 / 9.0;   // 3.5555...
    constexpr double kIdealAspect = 16.0 / 9.0; // 1.7777...
    constexpr double kEps = 1e-3;

    uint32_t bestValidCols = 0;
    uint32_t bestValidRows = 0;
    double bestValidScore = -1e18;

    uint32_t bestFallbackCols = 1;
    uint32_t bestFallbackRows = count;
    double bestFallbackScore = -1e18;

    for (uint32_t cols = 1; cols <= count; ++cols) {
        const uint32_t rows = (count + cols - 1u) / cols;
        const double tileW = static_cast<double>(winW) / static_cast<double>(cols);
        const double tileH = static_cast<double>(winH) / static_cast<double>(rows);
        const double tileAspect = tileW / tileH;
        const double fillRatio = static_cast<double>(count) / static_cast<double>(cols * rows);
        const double distIdeal = std::abs(std::log(tileAspect / kIdealAspect));

        if (tileAspect >= kMinAspect - kEps && tileAspect <= kMaxAspect + kEps) {
            // Strongly prioritize eliminating empty gaps (fillRatio -> 1.0),
            // using proximity to 16:9 as tie-breaker / secondary preference.
            // A 0-gap 32:9 tile (distIdeal = ln(2) ~= 0.693) beats a 3%-gap 16:9 tile.
            const double score = fillRatio * 100.0 - distIdeal * 2.0;
            if (score > bestValidScore) {
                bestValidScore = score;
                bestValidCols = cols;
                bestValidRows = rows;
            }
        } else {
            // Outside [4:3, 32:9]: minimize how far outside the band we are, then maximize fill.
            const double outsideDist = (tileAspect < kMinAspect)
                                           ? std::log(kMinAspect / tileAspect)
                                           : std::log(tileAspect / kMaxAspect);
            const double score = -outsideDist * 100.0 + fillRatio * 10.0 - distIdeal;
            if (score > bestFallbackScore) {
                bestFallbackScore = score;
                bestFallbackCols = cols;
                bestFallbackRows = rows;
            }
        }
    }

    if (bestValidCols > 0) {
        outCols = bestValidCols;
        outRows = bestValidRows;
    } else {
        outCols = bestFallbackCols;
        outRows = bestFallbackRows;
    }
}

void CompositorLogCallback(AuroraLogLevel level, const char* module, const char* message, unsigned int len) {
    if (level >= LOG_WARNING) {
        std::fprintf(stderr, "[compositor][aurora][%d][%s] %.*s\n",
                     static_cast<int>(level), module ? module : "", static_cast<int>(len), message ? message : "");
    }
}

} // namespace

int RunMain(int argc, char** argv) {
    (void)argc;
    (void)argv;
#ifndef _WIN32
    RT_LOG(RT_TAG_RUNTIME) << "Shared GPU Compositor is currently only supported on Windows." << std::endl;
    return 1;
#else
    const auto& cfg = SharedGpuCompositor::State();
    auto* ctrl = SharedGpuCompositor::GetCtrlArena();
    if (!ctrl) {
        RT_LOG(RT_TAG_RUNTIME) << "Failed to create Shared GPU Compositor control arena." << std::endl;
        return 1;
    }
    const uint32_t shardStart = std::min<uint32_t>(cfg.slotStart, SharedGpuCompositor::kMaxSlots - 1u);
    const bool isSharded = (cfg.slotCount > 0u);
    const uint32_t shardCount = isSharded
        ? std::min<uint32_t>(cfg.slotCount, SharedGpuCompositor::kMaxSlots - shardStart)
        : SharedGpuCompositor::kMaxSlots;
    const bool isPrimaryShard = (shardStart == 0u);

    // Keep each Shared GPU Compositor shard above Normal so 128 CPU-bound game
    // clients cannot preempt rendering, without starving system/host startup.
    SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS);
    if (isPrimaryShard) {
        ctrl->compositorPid.store(GetCurrentProcessId(), std::memory_order_release);
        ctrl->shutdownRequested.store(0u, std::memory_order_release);
        ctrl->expectedClients.store(cfg.expectedClients, std::memory_order_release);
        ctrl->focusedSlot.store(0u, std::memory_order_release);
        ctrl->activeMask[0].store(0u, std::memory_order_release);
        ctrl->activeMask[1].store(0u, std::memory_order_release);
        ctrl->compositorAliveMs.store(static_cast<uint32_t>(SharedGpuCompositor::NowMs()), std::memory_order_release);
    }

    const auto appDataDir = RuntimeConfigFile::ApplicationDataDirectory();
    std::filesystem::path cacheDir = appDataDir / "Cache";
    if (const char* sharedCache = std::getenv("MKW_SHARED_CACHE_DIR"); sharedCache && sharedCache[0] != '\0') {
        cacheDir = std::filesystem::path(sharedCache);
    }
    std::error_code ec;
    std::filesystem::create_directories(cacheDir, ec);
    const std::string userPath = RuntimeConfigFile::PathToUtf8(appDataDir);
    const std::string cachePath = RuntimeConfigFile::PathToUtf8(cacheDir);

    AuroraConfig auroraConfig{};
    auroraConfig.appName = "WiiCompiled Shared GPU Compositor";
    auroraConfig.userPath = userPath.c_str();
    auroraConfig.cachePath = cachePath.c_str();
    auroraConfig.resourcesPath = cachePath.c_str();
    auroraConfig.desiredBackend = BACKEND_AUTO;
    const std::string api = RuntimeConfigFile::GraphicsApi("auto");
    if (api == "d3d12") {
        auroraConfig.desiredBackend = BACKEND_D3D12;
    } else if (api == "vulkan") {
        auroraConfig.desiredBackend = BACKEND_VULKAN;
    }
    auroraConfig.msaa = 1;
    // Compositor manages its own frame pacing; VSync stalls Present() by up to
    // 16ms whenever multi-tile rendering exceeds one refresh interval.
    auroraConfig.vsync = false;
    const bool spanBorderless = cfg.borderless && (cfg.hasOrigin || cfg.windowWidth > 0 || cfg.windowHeight > 0);
    auroraConfig.startFullscreen = cfg.borderless && !spanBorderless;
    auroraConfig.allowJoystickBackgroundEvents = false;
    auroraConfig.pauseOnFocusLost = false;
    auroraConfig.disableCopyFilter = true;
    auroraConfig.windowWidth = cfg.windowWidth > 0 ? cfg.windowWidth : 1920u;
    auroraConfig.windowHeight = cfg.windowHeight > 0 ? cfg.windowHeight : 1080u;
    auroraConfig.hasWindowPosition = cfg.hasOrigin;
    auroraConfig.windowPosX = cfg.originX;
    auroraConfig.windowPosY = cfg.originY;
    auroraConfig.logCallback = &CompositorLogCallback;
    auroraConfig.logLevel = LOG_WARNING;

    const AuroraInfo info = aurora_initialize(0, nullptr, &auroraConfig);
    if (info.initializationStatus != AURORA_INITIALIZATION_SUCCESS) {
        RT_LOG(RT_TAG_RUNTIME) << "Compositor failed to initialize Aurora: "
                               << (info.initializationError ? info.initializationError : "unknown error") << std::endl;
        return 1;
    }

    SDL_Window* win = aurora_get_window();
    if (win) {
        SDL_SetWindowResizable(win, true);
        if (spanBorderless) {
            SDL_SetWindowBordered(win, false);
            if (cfg.hasOrigin) {
                SDL_SetWindowPosition(win, cfg.originX, cfg.originY);
            }
            if (cfg.windowWidth > 0 && cfg.windowHeight > 0) {
                SDL_SetWindowSize(win, static_cast<int>(cfg.windowWidth), static_cast<int>(cfg.windowHeight));
            }
        }
    }

    uint32_t winW = info.windowSize.native_fb_width > 0 ? info.windowSize.native_fb_width : auroraConfig.windowWidth;
    uint32_t winH = info.windowSize.native_fb_height > 0 ? info.windowSize.native_fb_height : auroraConfig.windowHeight;
    uint32_t gridCols = 1, gridRows = 1;
    const uint32_t initialLayoutCount = isSharded ? shardCount : std::max<uint32_t>(1u, cfg.expectedClients);
    ComputeDynamicGrid(initialLayoutCount, winW, winH,
                       cfg.gridCols, cfg.gridRows, gridCols, gridRows);
    if (isPrimaryShard) {
        ctrl->gridCols.store(gridCols, std::memory_order_release);
        ctrl->gridRows.store(gridRows, std::memory_order_release);
        ctrl->tileWidth.store(std::max<uint32_t>(1u, winW / gridCols), std::memory_order_release);
        ctrl->tileHeight.store(std::max<uint32_t>(1u, winH / gridRows), std::memory_order_release);
    }
    aurora_compositor_clear_canvas();

    std::fprintf(stderr, "[gpu-compositor] started backend=%d window=%ux%u grid=%ux%u slots=[%u..%u] expected=%u borderless=%d\n",
                 static_cast<int>(info.backend), winW, winH, gridCols, gridRows,
                 shardStart + 1u, shardStart + shardCount, cfg.expectedClients,
                 cfg.borderless ? 1 : 0);
    std::fflush(stderr);

    std::vector<SlotConnection> slots(SharedGpuCompositor::kMaxSlots);
    for (uint32_t i = 0; i < SharedGpuCompositor::kMaxSlots; ++i) {
        slots[i].slotIndex = i;
    }
    std::vector<uint8_t> fifoBuf;
    fifoBuf.reserve(256u * 1024u);
    std::vector<uint8_t> scratchBuf;
    scratchBuf.reserve(256u * 1024u);

    bool running = true;
    uint64_t presentedFrames = 0;
    uint64_t totalSlotsRendered = 0;
    uint64_t totalStateReplayed = 0;
    double sumDrainMs = 0.0;
    double sumReplayMs = 0.0;
    double sumSlotMs = 0.0;
    double sumRenderMs = 0.0;
    double sumPresentMs = 0.0;
    uint32_t nextSlotCursor = 0;
    auto lastTitleUpdate = std::chrono::steady_clock::now();
    uint64_t framesSinceTitle = 0;

    while (running) {
        if (!isPrimaryShard && ctrl->shutdownRequested.load(std::memory_order_acquire) != 0u) {
            running = false;
            break;
        }
        const auto loopStart = std::chrono::steady_clock::now();
        if (isPrimaryShard) {
            ctrl->compositorAliveMs.store(static_cast<uint32_t>(SharedGpuCompositor::NowMs()), std::memory_order_release);
        }

        // 1. Poll SDL / Aurora events
        const AuroraEvent* events = aurora_update();
        if (events) {
            for (const AuroraEvent* ev = events; ev->type != AURORA_NONE; ++ev) {
                if (ev->type == AURORA_EXIT) {
                    running = false;
                } else if (ev->type == AURORA_WINDOW_RESIZED || ev->type == AURORA_DISPLAY_SCALE_CHANGED) {
                    const AuroraWindowSize sz = aurora_get_window_size();
                    if (sz.native_fb_width > 0 && sz.native_fb_height > 0) {
                        winW = sz.native_fb_width;
                        winH = sz.native_fb_height;
                        ctrl->tileWidth.store(std::max<uint32_t>(1u, winW / gridCols), std::memory_order_release);
                        ctrl->tileHeight.store(std::max<uint32_t>(1u, winH / gridRows), std::memory_order_release);
                        aurora_compositor_clear_canvas();
                    }
                } else if (ev->type == AURORA_SDL_EVENT) {
                    const SDL_Event& sdl = ev->sdl;
                    if (sdl.type == SDL_EVENT_KEY_DOWN && sdl.key.key == SDLK_F11 && !sdl.key.repeat) {
                        const auto curMode = aurora_get_display_mode();
                        aurora_set_display_mode(curMode == AURORA_DISPLAY_MODE_WINDOWED
                                                    ? AURORA_DISPLAY_MODE_BORDERLESS
                                                    : AURORA_DISPLAY_MODE_WINDOWED);
                        aurora_compositor_clear_canvas();
                    } else if (sdl.type == SDL_EVENT_MOUSE_BUTTON_DOWN && sdl.button.button == SDL_BUTTON_LEFT) {
                        int logicalW = 0, logicalH = 0;
                        if (win) {
                            SDL_GetWindowSize(win, &logicalW, &logicalH);
                        }
                        if (logicalW > 0 && logicalH > 0 && gridCols > 0 && gridRows > 0) {
                            const uint32_t col = std::min<uint32_t>(
                                gridCols - 1u,
                                static_cast<uint32_t>(std::max(0.0f, sdl.button.x) * gridCols / logicalW));
                            const uint32_t row = std::min<uint32_t>(
                                gridRows - 1u,
                                static_cast<uint32_t>(std::max(0.0f, sdl.button.y) * gridRows / logicalH));
                            const uint32_t clickedLocal = row * gridCols + col;
                            const uint32_t clickedSlot = shardStart + clickedLocal;
                            if (clickedLocal < shardCount && clickedSlot < SharedGpuCompositor::kMaxSlots) {
                                ctrl->focusedSlot.store(clickedSlot, std::memory_order_release);
                            }
                        }
                    } else if (sdl.type == SDL_EVENT_KEY_DOWN || sdl.type == SDL_EVENT_KEY_UP) {
                        SharedGpuCompositor::InputEvent ie{};
                        ie.targetSlot = ctrl->focusedSlot.load(std::memory_order_acquire);
                        ie.sdlType = sdl.type;
                        ie.scancode = static_cast<uint32_t>(sdl.key.scancode);
                        ie.keycode = static_cast<uint32_t>(sdl.key.key);
                        ie.mod = static_cast<uint16_t>(sdl.key.mod);
                        ie.down = (sdl.type == SDL_EVENT_KEY_DOWN) ? 1u : 0u;
                        ie.repeat = sdl.key.repeat ? 1u : 0u;
                        SharedGpuCompositor::PushInputEvent(ie);
                    }
                }
            }
        }
        if (!running) {
            break;
        }

        // 2. Discover active slots (within this shard's range) and update dynamic grid layout
        const uint64_t mask0 = ctrl->activeMask[0].load(std::memory_order_acquire);
        const uint64_t mask1 = ctrl->activeMask[1].load(std::memory_order_acquire);
        uint32_t highestActiveLocal = 0;
        uint32_t activeCount = 0;
        for (uint32_t localIdx = 0; localIdx < shardCount; ++localIdx) {
            const uint32_t s = shardStart + localIdx;
            const uint64_t word = (s < 64u) ? mask0 : mask1;
            if ((word & (uint64_t{1} << (s % 64u))) != 0u) {
                ++activeCount;
                highestActiveLocal = localIdx + 1u;
            }
        }
        const uint32_t layoutCount = isSharded
            ? shardCount
            : std::max<uint32_t>({1u, cfg.expectedClients, highestActiveLocal});
        uint32_t newCols = gridCols, newRows = gridRows;
        ComputeDynamicGrid(layoutCount, winW, winH, cfg.gridCols, cfg.gridRows, newCols, newRows);
        if (newCols != gridCols || newRows != gridRows) {
            gridCols = newCols;
            gridRows = newRows;
            if (isPrimaryShard) {
                ctrl->gridCols.store(gridCols, std::memory_order_release);
                ctrl->gridRows.store(gridRows, std::memory_order_release);
                ctrl->tileWidth.store(std::max<uint32_t>(1u, winW / gridCols), std::memory_order_release);
                ctrl->tileHeight.store(std::max<uint32_t>(1u, winH / gridRows), std::memory_order_release);
            }
            aurora_compositor_clear_canvas();
        }

        // 3. Drain per-slot FIFO rings and render the latest complete frame for each slot.
        // Intermediate skipped frames are replayed in CPU-only state mode so GXState
        // (projections, viewports, vertex formats, textures, TEV) never desyncs.
        const auto tRenderStart = std::chrono::steady_clock::now();
        const uint32_t slotLimit = std::min<uint32_t>(layoutCount, shardCount);
        uint32_t slotsRenderedThisTick = 0;
        const auto renderBudgetEnd = tRenderStart + std::chrono::milliseconds(15);
        for (uint32_t iter = 0; iter < slotLimit; ++iter) {
            if (slotsRenderedThisTick > 0 && std::chrono::steady_clock::now() >= renderBudgetEnd) {
                break;
            }
            const uint32_t localIdx = nextSlotCursor % slotLimit;
            nextSlotCursor = (localIdx + 1u) % slotLimit;
            const uint32_t s = shardStart + localIdx;
            const uint64_t word = (s < 64u) ? mask0 : mask1;
            if ((word & (uint64_t{1} << (s % 64u))) == 0u && !slots[s].arena) {
                continue;
            }
            SlotConnection& conn = slots[s];
            if (!EnsureSlotReady(conn)) {
                continue;
            }

            auto* arena = conn.arena;
            const uint64_t writeHead = arena->writeHead.load(std::memory_order_acquire);
            uint64_t readTail = arena->readTail.load(std::memory_order_relaxed);
            if (writeHead <= readTail) {
                continue;
            }
            if (writeHead - readTail > SharedGpuCompositor::kSlotRingBytes) {
                // Overflowed — resync to writeHead
                arena->readTail.store(writeHead, std::memory_order_release);
                continue;
            }

            tl_activeSlot = &conn;
            bool haveValidFrame = false;
            SharedGpuCompositor::FrameHeader latestHdr{};
            uint64_t packetsConsumed = 0;
            static std::vector<uint8_t> trailingStateBuf;
            trailingStateBuf.clear();
            while (writeHead - readTail >= sizeof(SharedGpuCompositor::FrameHeader)) {
                uint64_t cursor = readTail;
                SharedGpuCompositor::FrameHeader hdr{};
                SharedGpuCompositor::ReadRingBytes(arena, cursor, &hdr, sizeof(hdr));
                if (hdr.magic != SharedGpuCompositor::kFrameHeaderMagic ||
                    hdr.fifoBytes > SharedGpuCompositor::kSlotRingBytes - sizeof(hdr)) {
                    readTail = writeHead;
                    break;
                }
                const uint32_t alignedFifo = (hdr.fifoBytes + 7u) & ~7u;
                const uint64_t packetSize = sizeof(hdr) + alignedFifo;
                if (writeHead - readTail < packetSize) {
                    break;
                }
                scratchBuf.resize(hdr.fifoBytes);
                SharedGpuCompositor::ReadRingBytes(arena, cursor, scratchBuf.data(), hdr.fifoBytes);
                readTail += packetSize;
                if ((hdr.flags & SharedGpuCompositor::kFrameFlagStateOnly) != 0u) {
                    if (hdr.fifoBytes > 0) {
                        if (haveValidFrame) {
                            // Keep latest full frame for rendering; replay trailing state right after it.
                            trailingStateBuf.insert(trailingStateBuf.end(), scratchBuf.begin(), scratchBuf.end());
                        } else {
                            const auto tRep0 = std::chrono::steady_clock::now();
                            aurora_compositor_replay_state_only(s, scratchBuf.data(), hdr.fifoBytes, &TranslateClientPtr);
                            sumReplayMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tRep0).count();
                            ++totalStateReplayed;
                        }
                    }
                    ++packetsConsumed;
                    continue;
                }
                if (haveValidFrame && latestHdr.fifoBytes > 0) {
                    // Replay superseded frame's GX state updates before replacing it with the newer frame.
                    const auto tRep0 = std::chrono::steady_clock::now();
                    aurora_compositor_replay_state_only(s, fifoBuf.data(), latestHdr.fifoBytes, &TranslateClientPtr);
                    if (!trailingStateBuf.empty()) {
                        aurora_compositor_replay_state_only(s, trailingStateBuf.data(), static_cast<uint32_t>(trailingStateBuf.size()), &TranslateClientPtr);
                        trailingStateBuf.clear();
                    }
                    sumReplayMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tRep0).count();
                    ++totalStateReplayed;
                }
                latestHdr = hdr;
                fifoBuf.swap(scratchBuf);
                haveValidFrame = true;
                ++packetsConsumed;
            }
            arena->readTail.store(readTail, std::memory_order_release);
            if (packetsConsumed > 0) {
                arena->framesRendered.fetch_add(packetsConsumed, std::memory_order_release);
            }

            if (haveValidFrame && latestHdr.fifoBytes > 0) {
                const uint32_t col = localIdx % gridCols;
                const uint32_t row = localIdx / gridCols;
                const uint32_t tileX = (col * winW) / gridCols;
                const uint32_t tileY = (row * winH) / gridRows;
                const uint32_t tileX2 = ((col + 1u) * winW) / gridCols;
                const uint32_t tileY2 = ((row + 1u) * winH) / gridRows;
                const uint32_t tileW = std::max<uint32_t>(1u, tileX2 - tileX);
                const uint32_t tileH = std::max<uint32_t>(1u, tileY2 - tileY);

                const auto tSlot0 = std::chrono::steady_clock::now();
                if (aurora_compositor_render_slot(s, fifoBuf.data(), latestHdr.fifoBytes,
                                                  tileX, tileY, tileW, tileH, &TranslateClientPtr)) {
                    ++slotsRenderedThisTick;
                    ++totalSlotsRendered;
                }
                sumSlotMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tSlot0).count();
                if (!trailingStateBuf.empty()) {
                    const auto tRep0 = std::chrono::steady_clock::now();
                    aurora_compositor_replay_state_only(s, trailingStateBuf.data(), static_cast<uint32_t>(trailingStateBuf.size()), &TranslateClientPtr);
                    sumReplayMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tRep0).count();
                    ++totalStateReplayed;
                    trailingStateBuf.clear();
                }
            }
            tl_activeSlot = nullptr;
        }

        const auto tPresentStart = std::chrono::steady_clock::now();
        sumRenderMs += std::chrono::duration<double, std::milli>(tPresentStart - tRenderStart).count();

        // 4. Present the shared tiled canvas in ONE Present() call
        aurora_compositor_present_canvas();
        const auto tPresentEnd = std::chrono::steady_clock::now();
        sumPresentMs += std::chrono::duration<double, std::milli>(tPresentEnd - tPresentStart).count();
        ++presentedFrames;
        ++framesSinceTitle;

        const auto now = std::chrono::steady_clock::now();
        const auto titleElapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastTitleUpdate).count();
        if (titleElapsedMs >= 1000 && win) {
            static uint64_t prevSlotsRendered = 0;
            const uint64_t deltaSlots = totalSlotsRendered - prevSlotsRendered;
            prevSlotsRendered = totalSlotsRendered;
            const double fps = static_cast<double>(framesSinceTitle) * 1000.0 / static_cast<double>(titleElapsedMs);
            const double slotsPerSec = static_cast<double>(deltaSlots) * 1000.0 / static_cast<double>(titleElapsedMs);
            const double tileFps = activeCount > 0 ? (slotsPerSec / static_cast<double>(activeCount)) : 0.0;
            char title[180]{};
            std::snprintf(title, sizeof(title),
                          "WiiCompiled Shared GPU Compositor | %u/%u Active | Grid %ux%u | Focus: P%u | %.1f FPS (%.1f tile FPS) (F11: Fullscreen)",
                          activeCount, layoutCount, gridCols, gridRows,
                          ctrl->focusedSlot.load(std::memory_order_relaxed) + 1u, fps, tileFps);
            SDL_SetWindowTitle(win, title);
            const double denom = std::max<double>(1.0, static_cast<double>(framesSinceTitle));
            std::fprintf(stderr, "[gpu-compositor] active=%u/%u grid=%ux%u slot_frames=%llu (+%.0f/s, %.1f tile_fps) state_replayed=%llu fps=%.1f (replay=%.1fms slot=%.1fms render=%.1fms present=%.1fms)\n",
                         activeCount, layoutCount, gridCols, gridRows,
                         static_cast<unsigned long long>(totalSlotsRendered), slotsPerSec, tileFps,
                         static_cast<unsigned long long>(totalStateReplayed), fps,
                         sumReplayMs / denom, sumSlotMs / denom, sumRenderMs / denom, sumPresentMs / denom);
            std::fflush(stderr);
            lastTitleUpdate = now;
            framesSinceTitle = 0;
            sumDrainMs = 0.0;
            sumReplayMs = 0.0;
            sumSlotMs = 0.0;
            sumRenderMs = 0.0;
            sumPresentMs = 0.0;
        }

        // When idle, yield briefly (1ms) instead of sleeping a full 16ms frame so
        // fast compositor shards never miss newly submitted client frames.
        if (slotsRenderedThisTick == 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    ctrl->shutdownRequested.store(1u, std::memory_order_release);
    aurora_shutdown();
    return 0;
#endif
}

} // namespace GpuCompositor
