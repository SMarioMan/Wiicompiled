#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace SharedGpuCompositor {

constexpr uint32_t kMaxSlots = 128;
constexpr uint32_t kCtrlMagic = 0x4D4B4743u; // 'MKGC'
constexpr uint32_t kCtrlVersion = 1;
constexpr uint32_t kSlotMagic = 0x4D4B4753u; // 'MKGS'
constexpr uint32_t kSlotRingBytes = 8u * 1024u * 1024u; // 8 MiB power-of-2 per-slot SPSC ring
constexpr uint32_t kSlotRingMask = kSlotRingBytes - 1u;
constexpr uint32_t kInputRingCapacity = 128;

// Frame packet header written into each slot's SPSC ring buffer.
// Every frame consists of a FrameHeader followed by `fifoBytes` raw Aurora GX FIFO bytes
// (8-byte aligned). The compositor replays the FIFO bytes with client-to-compositor pointer
// translation and blits the resolved EFB into the slot's tile on the shared canvas.
struct FrameHeader {
    uint32_t magic;       // 0x46524D45u ('FRME')
    uint32_t fifoBytes;   // Exact byte length of GX FIFO payload
    uint32_t flags;       // Bit 0: clearEfb, Bit 1: hasCopyDisp
    uint32_t fbWidth;     // Logical EFB width (e.g. 640 or 854)
    uint32_t fbHeight;    // Logical EFB height (e.g. 480)
    float clearR;
    float clearG;
    float clearB;
    float clearA;
    uint32_t clearDepth;
    float presentAspect;  // Desired aspect ratio (e.g. 4/3 or 16/9; 0 = auto)
    uint32_t frameSeq;
};
constexpr uint32_t kFrameHeaderMagic = 0x46524D45u; // 'FRME'
constexpr uint32_t kFrameFlagClearEfb = 1u << 0;
constexpr uint32_t kFrameFlagHasCopyDisp = 1u << 1;
constexpr uint32_t kFrameFlagStateOnly = 1u << 2;

struct alignas(32) InputEvent {
    uint32_t targetSlot; // 0-based slot (0..127)
    uint32_t sdlType;    // SDL_EVENT_KEY_DOWN / SDL_EVENT_KEY_UP
    uint32_t scancode;
    uint32_t keycode;
    uint16_t mod;
    uint8_t down;
    uint8_t repeat;
    uint32_t pad[2];
};

struct SharedGpuCtrlArena {
    uint32_t magic;
    uint32_t version;
    alignas(64) std::atomic<uint32_t> compositorPid;
    std::atomic<uint32_t> compositorAliveMs;
    std::atomic<uint32_t> shutdownRequested;
    std::atomic<uint32_t> expectedClients;
    std::atomic<uint32_t> gridCols;
    std::atomic<uint32_t> gridRows;
    std::atomic<uint32_t> tileWidth;
    std::atomic<uint32_t> tileHeight;
    std::atomic<uint32_t> focusedSlot; // 0-based slot receiving debug keyboard input
    alignas(64) std::atomic<uint64_t> activeMask[2];
    alignas(64) std::atomic<uint64_t> inputWriteHead;
    InputEvent inputRing[kInputRingCapacity];
};

struct SharedGpuSlotArena {
    uint32_t magic;
    uint32_t version;
    uint32_t slotIndex;   // 0..127
    uint32_t clientPid;
    // Client host virtual address ranges for MEM1 / MEM2 / Kamek / LockedCache so the
    // compositor can translate client host pointers in O(1) into its read-only views.
    uint64_t clientMem1HostBase;
    uint64_t clientMem1Size;
    uint64_t clientMem2HostBase;
    uint64_t clientMem2Size;
    uint64_t clientKamekHostBase;
    uint64_t clientKamekSize;
    alignas(64) std::atomic<uint32_t> memReady; // 1 once named MEM1/MEM2 sections are created
    alignas(64) std::atomic<uint64_t> writeHead;
    alignas(64) std::atomic<uint64_t> readTail;
    alignas(64) std::atomic<uint64_t> framesSubmitted;
    alignas(64) std::atomic<uint64_t> framesRendered;
    alignas(64) std::atomic<uint64_t> lastHeartbeatMs;
    alignas(64) uint8_t ring[kSlotRingBytes];
};

struct Config {
    bool isCompositor = false;
    bool isClient = false;
    uint32_t slot = 0; // 0-based (0..127)
    uint32_t gridCols = 0;
    uint32_t gridRows = 0;
    uint32_t windowWidth = 0;
    uint32_t windowHeight = 0;
    int32_t originX = 0;
    int32_t originY = 0;
    bool hasOrigin = false;
    bool borderless = false;
    uint32_t expectedClients = 0;
    uint32_t slotStart = 0; // 0-based first slot owned by this compositor shard
    uint32_t slotCount = 0; // 0 = all slots (unsharded)
};

inline Config& State() noexcept {
    static Config s_cfg{};
    return s_cfg;
}

inline bool IsCompositor() noexcept { return State().isCompositor; }
inline bool IsClient() noexcept { return State().isClient; }
inline bool IsEnabled() noexcept { return State().isCompositor || State().isClient; }
inline uint32_t SlotIndex() noexcept { return State().slot; }

inline void ConfigureClient(uint32_t oneBasedSlot) noexcept {
    Config& cfg = State();
    cfg.isClient = true;
    cfg.isCompositor = false;
    cfg.slot = (oneBasedSlot >= 1 && oneBasedSlot <= kMaxSlots) ? (oneBasedSlot - 1u) : 0u;
}

inline void ConfigureCompositor(uint32_t cols, uint32_t rows, uint32_t winW, uint32_t winH,
                                bool hasOrigin, int32_t ox, int32_t oy, bool borderless,
                                uint32_t expectedClients,
                                uint32_t oneBasedSlotStart = 1u, uint32_t slotCount = 0u) noexcept {
    Config& cfg = State();
    cfg.isCompositor = true;
    cfg.isClient = false;
    cfg.gridCols = cols;
    cfg.gridRows = rows;
    cfg.windowWidth = winW;
    cfg.windowHeight = winH;
    cfg.hasOrigin = hasOrigin;
    cfg.originX = ox;
    cfg.originY = oy;
    cfg.borderless = borderless;
    cfg.expectedClients = expectedClients;
    cfg.slotStart = (oneBasedSlotStart >= 1u && oneBasedSlotStart <= kMaxSlots) ? (oneBasedSlotStart - 1u) : 0u;
    cfg.slotCount = slotCount;
}

#ifdef _WIN32

inline uint64_t NowMs() noexcept {
    return static_cast<uint64_t>(GetTickCount64());
}

inline void FormatMemSectionName(wchar_t* outBuf, size_t outCount, uint32_t slotIndex, uint32_t backingId) noexcept {
    std::swprintf(outBuf, outCount, L"Local\\MKW_GPU_COMP_V1_MEM_%u_%u", slotIndex, backingId);
}

inline void FormatSlotSectionName(wchar_t* outBuf, size_t outCount, uint32_t slotIndex) noexcept {
    std::swprintf(outBuf, outCount, L"Local\\MKW_GPU_COMP_V1_SLOT_%u", slotIndex);
}

inline SharedGpuCtrlArena* OpenCtrlArena(bool create) noexcept {
    const uint64_t sz = sizeof(SharedGpuCtrlArena);
    HANDLE h = create
        ? CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                             static_cast<DWORD>(sz >> 32), static_cast<DWORD>(sz & 0xFFFFFFFFu),
                             L"Local\\MKW_GPU_COMP_V1_CTRL")
        : OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, L"Local\\MKW_GPU_COMP_V1_CTRL");
    if (!h) {
        if (!create) {
            h = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                   static_cast<DWORD>(sz >> 32), static_cast<DWORD>(sz & 0xFFFFFFFFu),
                                   L"Local\\MKW_GPU_COMP_V1_CTRL");
        }
        if (!h) return nullptr;
    }
    void* view = MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedGpuCtrlArena));
    if (!view) {
        CloseHandle(h);
        return nullptr;
    }
    auto* arena = static_cast<SharedGpuCtrlArena*>(view);
    if (arena->magic != kCtrlMagic) {
        arena->magic = kCtrlMagic;
        arena->version = kCtrlVersion;
    }
    return arena;
}

inline SharedGpuCtrlArena* GetCtrlArena() noexcept {
    static SharedGpuCtrlArena* s_ctrl = OpenCtrlArena(IsCompositor());
    return s_ctrl;
}

inline SharedGpuSlotArena* OpenSlotArena(uint32_t slotIndex, bool create) noexcept {
    if (slotIndex >= kMaxSlots) return nullptr;
    wchar_t name[96]{};
    FormatSlotSectionName(name, 96, slotIndex);
    const uint64_t sz = sizeof(SharedGpuSlotArena);
    HANDLE h = create
        ? CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                             static_cast<DWORD>(sz >> 32), static_cast<DWORD>(sz & 0xFFFFFFFFu),
                             name)
        : OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, name);
    if (!h) return nullptr;
    void* view = MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedGpuSlotArena));
    if (!view) {
        CloseHandle(h);
        return nullptr;
    }
    auto* arena = static_cast<SharedGpuSlotArena*>(view);
    if (create && arena->magic != kSlotMagic) {
        arena->magic = kSlotMagic;
        arena->version = kCtrlVersion;
        arena->slotIndex = slotIndex;
    }
    return arena;
}

inline SharedGpuSlotArena* GetClientSlotArena() noexcept {
    static SharedGpuSlotArena* s_slot = IsClient() ? OpenSlotArena(SlotIndex(), true) : nullptr;
    return s_slot;
}

inline void MarkSlotActive(uint32_t slotIndex, bool active) noexcept {
    SharedGpuCtrlArena* ctrl = GetCtrlArena();
    if (!ctrl || slotIndex >= kMaxSlots) return;
    const uint32_t word = slotIndex / 64u;
    const uint64_t bit = uint64_t{1} << (slotIndex % 64u);
    if (active) {
        ctrl->activeMask[word].fetch_or(bit, std::memory_order_release);
    } else {
        ctrl->activeMask[word].fetch_and(~bit, std::memory_order_release);
    }
}

inline void RegisterClientBacking(uint32_t backingId, const void* hostBase, uint64_t sizeBytes) noexcept {
    if (!IsClient()) return;
    SharedGpuSlotArena* slot = GetClientSlotArena();
    if (!slot) return;
    slot->clientPid = GetCurrentProcessId();
    const uint64_t base = reinterpret_cast<uint64_t>(hostBase);
    if (backingId == 0u) { // Mem1
        slot->clientMem1HostBase = base;
        slot->clientMem1Size = sizeBytes;
    } else if (backingId == 1u) { // Mem2
        slot->clientMem2HostBase = base;
        slot->clientMem2Size = sizeBytes;
    } else if (backingId == 2u) { // KamekOverlay
        slot->clientKamekHostBase = base;
        slot->clientKamekSize = sizeBytes;
    }
    if (slot->clientMem1HostBase != 0 && slot->clientMem2HostBase != 0) {
        slot->memReady.store(1u, std::memory_order_release);
    }
    MarkSlotActive(SlotIndex(), true);
}

inline void WriteRingBytes(SharedGpuSlotArena* slot, uint64_t& writePos, const void* src, size_t len) noexcept {
    const auto* bytes = static_cast<const uint8_t*>(src);
    size_t remaining = len;
    while (remaining > 0) {
        const size_t offset = static_cast<size_t>(writePos & kSlotRingMask);
        const size_t chunk = std::min(remaining, static_cast<size_t>(kSlotRingBytes - offset));
        std::memcpy(slot->ring + offset, bytes, chunk);
        writePos += chunk;
        bytes += chunk;
        remaining -= chunk;
    }
}

inline void ReadRingBytes(const SharedGpuSlotArena* slot, uint64_t& readPos, void* dst, size_t len) noexcept {
    auto* bytes = static_cast<uint8_t*>(dst);
    size_t remaining = len;
    while (remaining > 0) {
        const size_t offset = static_cast<size_t>(readPos & kSlotRingMask);
        const size_t chunk = std::min(remaining, static_cast<size_t>(kSlotRingBytes - offset));
        std::memcpy(bytes, slot->ring + offset, chunk);
        readPos += chunk;
        bytes += chunk;
        remaining -= chunk;
    }
}

inline void PushInputEvent(const InputEvent& ev) noexcept {
    SharedGpuCtrlArena* ctrl = GetCtrlArena();
    if (!ctrl) return;
    const uint64_t idx = ctrl->inputWriteHead.fetch_add(1, std::memory_order_acq_rel);
    ctrl->inputRing[idx % kInputRingCapacity] = ev;
}

inline bool ClientShutdownRequested() noexcept {
    SharedGpuCtrlArena* ctrl = GetCtrlArena();
    return ctrl != nullptr && ctrl->shutdownRequested.load(std::memory_order_acquire) != 0u;
}

struct ClientKeyboardState {
    uint8_t held[512]{};
    uint64_t readHead = 0;
    bool initialized = false;
};

inline ClientKeyboardState& GetClientKeyboardState() noexcept {
    static ClientKeyboardState s_kb{};
    return s_kb;
}

inline void DrainClientInputEvents() noexcept {
    if (!IsClient()) return;
    SharedGpuCtrlArena* ctrl = GetCtrlArena();
    if (!ctrl) return;
    auto& kb = GetClientKeyboardState();
    const uint64_t writeHead = ctrl->inputWriteHead.load(std::memory_order_acquire);
    if (!kb.initialized) {
        kb.readHead = writeHead;
        kb.initialized = true;
        return;
    }
    if (writeHead - kb.readHead > kInputRingCapacity) {
        kb.readHead = writeHead - kInputRingCapacity;
    }
    const uint32_t mySlot = SlotIndex();
    while (kb.readHead < writeHead) {
        const InputEvent ev = ctrl->inputRing[kb.readHead % kInputRingCapacity];
        ++kb.readHead;
        if (ev.targetSlot == mySlot && ev.scancode < 512u) {
            kb.held[ev.scancode] = ev.down ? 1u : 0u;
        }
    }
}

// SDL3 scancode constants (USB HID usage IDs) so this header needs no SDL include.
inline bool ApplyClientDebugKeyboard(uint16_t& buttons, int8_t& stickX, int8_t& stickY,
                                     uint8_t& triggerL, uint8_t& triggerR) noexcept {
    if (!IsClient()) return false;
    DrainClientInputEvents();
    const auto& kb = GetClientKeyboardState().held;
    bool any = false;
    // W=26, A=4, S=22, D=7, Right=79, Left=80, Down=81, Up=82
    int sx = 0, sy = 0;
    if (kb[80] || kb[4]) { sx -= 100; any = true; }
    if (kb[79] || kb[7]) { sx += 100; any = true; }
    if (kb[82] || kb[26]) { sy += 100; any = true; }
    if (kb[81] || kb[22]) { sy -= 100; any = true; }
    if (sx != 0) stickX = static_cast<int8_t>(sx);
    if (sy != 0) stickY = static_cast<int8_t>(sy);
    // Return=40, Space=44, Z=29 -> A (0x0100)
    if (kb[40] || kb[44] || kb[29]) { buttons |= 0x0100u; any = true; }
    // Backspace=42, Escape=41, X=27 -> B (0x0200)
    if (kb[42] || kb[41] || kb[27]) { buttons |= 0x0200u; any = true; }
    // LShift=225, RShift=229, C=6 -> R (0x0020)
    if (kb[225] || kb[229] || kb[6]) { buttons |= 0x0020u; triggerR = 255; any = true; }
    // Q=20, E=8, Tab=43 -> L (0x0040)
    if (kb[20] || kb[8] || kb[43]) { buttons |= 0x0040u; triggerL = 255; any = true; }
    // P=19 -> Start (0x1000)
    if (kb[19]) { buttons |= 0x1000u; any = true; }
    return any;
}

extern "C" {
void aurora_ipc_client_take_fifo(const uint8_t** outData, uint32_t* outSize);
void aurora_ipc_client_clear_fifo(void);
void aurora_ipc_client_set_skip_draws(bool skip);
}

inline void FlushClientFrame() noexcept {
    if (!IsClient()) return;
    static bool s_currentFrameStateOnly = false;
    const uint8_t* fifoData = nullptr;
    uint32_t fifoSize = 0;
    aurora_ipc_client_take_fifo(&fifoData, &fifoSize);
    if (fifoData != nullptr && fifoSize > 0) {
        SharedGpuSlotArena* slot = GetClientSlotArena();
        if (slot != nullptr) {
            static uint32_t s_frameSeq = 0;
            const uint32_t alignedFifo = (fifoSize + 7u) & ~7u;
            const uint32_t totalPacket = static_cast<uint32_t>(sizeof(FrameHeader)) + alignedFifo;
            if (totalPacket <= kSlotRingBytes) {
                const uint64_t writePos = slot->writeHead.load(std::memory_order_relaxed);
                const uint64_t readPos = slot->readTail.load(std::memory_order_acquire);
                const uint64_t used = writePos - readPos;
                const uint64_t freeBytes = (used < kSlotRingBytes) ? (kSlotRingBytes - used) : 0;
                if (freeBytes >= totalPacket) {
                    FrameHeader hdr{};
                    hdr.magic = kFrameHeaderMagic;
                    hdr.fifoBytes = fifoSize;
                    hdr.flags = s_currentFrameStateOnly ? kFrameFlagStateOnly : kFrameFlagHasCopyDisp;
                    hdr.frameSeq = ++s_frameSeq;
                    uint64_t pos = writePos;
                    WriteRingBytes(slot, pos, &hdr, sizeof(hdr));
                    WriteRingBytes(slot, pos, fifoData, fifoSize);
                    if (alignedFifo > fifoSize) {
                        const uint8_t pad[8]{};
                        WriteRingBytes(slot, pos, pad, alignedFifo - fifoSize);
                    }
                    slot->writeHead.store(pos, std::memory_order_release);
                    slot->framesSubmitted.fetch_add(1, std::memory_order_release);
                }
            }
            const uint64_t sub = slot->framesSubmitted.load(std::memory_order_relaxed);
            const uint64_t ren = slot->framesRendered.load(std::memory_order_acquire);
            s_currentFrameStateOnly = (sub > ren) && ((sub - ren) >= 4u);
            aurora_ipc_client_set_skip_draws(s_currentFrameStateOnly);
            slot->lastHeartbeatMs.store(NowMs(), std::memory_order_release);
        }
    }
    aurora_ipc_client_clear_fifo();
}

#else

inline uint64_t NowMs() noexcept { return 0; }
inline SharedGpuCtrlArena* GetCtrlArena() noexcept { return nullptr; }
inline SharedGpuSlotArena* GetClientSlotArena() noexcept { return nullptr; }
inline void MarkSlotActive(uint32_t, bool) noexcept {}
inline void RegisterClientBacking(uint32_t, const void*, uint64_t) noexcept {}
inline bool ClientShutdownRequested() noexcept { return false; }
inline void DrainClientInputEvents() noexcept {}
inline bool ApplyClientDebugKeyboard(uint16_t&, int8_t&, int8_t&, uint8_t&, uint8_t&) noexcept { return false; }
inline void FlushClientFrame() noexcept {}

#endif

} // namespace SharedGpuCompositor
