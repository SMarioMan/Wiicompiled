#include "hle_stubs.h"

#include <atomic>
#include <cstdint>
#include <cstring>
#include "lan_runtime.h"
#include "memory.h"
#include "runtime_log.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

// Native because a crafted Yaz0 run writes past the caller's buffer
// (github.com/vabold/szsHaxx)
// https://github.com/vabold/Kinoko/blob/main/source/egg/core/Decomp.cc

namespace {

inline uint64_t Fnv1a64(const uint8_t* data, size_t len) noexcept {
    uint64_t h = 14695981039346656037ull;
    // Process 8 bytes at a time for fast hashing of multi-MB SZS archives.
    size_t i = 0;
    for (; i + 8 <= len; i += 8) {
        uint64_t w;
        std::memcpy(&w, data + i, 8);
        h ^= w;
        h *= 1099511628211ull;
    }
    for (; i < len; ++i) {
        h ^= data[i];
        h *= 1099511628211ull;
    }
    return h;
}

#ifdef _WIN32
namespace SzsShmCache {

constexpr uint32_t kMaxEntries = 512;
constexpr uint64_t kSlabBytes = 192ull * 1024ull * 1024ull; // 192 MiB shared across local instances
constexpr uint32_t kMinCacheExpand = 4096;
constexpr uint32_t kMaxCacheExpand = 48u * 1024u * 1024u;

struct Entry {
    std::atomic<uint32_t> state; // 0=empty, 2=published
    uint32_t expandSize;
    uint32_t compLen;
    uint32_t pad;
    uint64_t headHash;
    uint64_t fullHash;
    uint64_t offset;
};

struct Arena {
    std::atomic<uint32_t> entryCount;
    uint32_t pad;
    std::atomic<uint64_t> slabHead;
    Entry entries[kMaxEntries];
    uint8_t slab[kSlabBytes];
};

inline Arena* GetArena() noexcept {
    static Arena* s_arena = []() -> Arena* {
        if (!LanRuntime::Settings().localOnly) return nullptr;
        const uint64_t sz = sizeof(Arena);
        HANDLE hMap = CreateFileMappingW(
            INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
            static_cast<DWORD>(sz >> 32), static_cast<DWORD>(sz & 0xFFFFFFFFu),
            L"Local\\MKW_SZS_CACHE_V1");
        if (!hMap) return nullptr;
        void* view = MapViewOfFile(hMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Arena));
        if (!view) {
            CloseHandle(hMap);
            return nullptr;
        }
        return static_cast<Arena*>(view);
    }();
    return s_arena;
}

inline bool TryLookup(uint32_t srcGuest, const uint8_t* srcPtr, uint8_t* dstPtr,
                      uint32_t expandSize, uint64_t& outHeadHash) noexcept {
    outHeadHash = 0;
    if (expandSize < kMinCacheExpand || expandSize > kMaxCacheExpand) return false;
    Arena* arena = GetArena();
    if (!arena) return false;
    if (!Memory::Contains(srcGuest, 64)) return false;
    outHeadHash = Fnv1a64(srcPtr, 64);

    const uint32_t count = std::min<uint32_t>(
        arena->entryCount.load(std::memory_order_acquire), kMaxEntries);
    for (uint32_t i = 0; i < count; ++i) {
        const Entry& e = arena->entries[i];
        if (e.state.load(std::memory_order_acquire) != 2u) continue;
        if (e.expandSize != expandSize || e.headHash != outHeadHash) continue;
        const uint32_t compLen = e.compLen;
        if (compLen < 16 || !Memory::Contains(srcGuest, compLen)) continue;
        if (Fnv1a64(srcPtr, compLen) != e.fullHash) continue;
        if (e.offset + expandSize > kSlabBytes) continue;
        std::memcpy(dstPtr, arena->slab + e.offset, expandSize);
        return true;
    }
    return false;
}

inline void TryInsert(const uint8_t* srcPtr, const uint8_t* dstPtr,
                      uint32_t expandSize, uint32_t compLen, uint64_t headHash) noexcept {
    if (expandSize < kMinCacheExpand || expandSize > kMaxCacheExpand || compLen < 64) return;
    Arena* arena = GetArena();
    if (!arena) return;
    const uint64_t fullHash = Fnv1a64(srcPtr, compLen);

    // Quick duplicate check before allocating slab space (handles parallel races cleanly).
    const uint32_t existing = std::min<uint32_t>(
        arena->entryCount.load(std::memory_order_acquire), kMaxEntries);
    for (uint32_t i = 0; i < existing; ++i) {
        const Entry& e = arena->entries[i];
        if (e.state.load(std::memory_order_acquire) == 2u &&
            e.expandSize == expandSize && e.headHash == headHash &&
            e.compLen == compLen && e.fullHash == fullHash) {
            return;
        }
    }

    const uint64_t allocSize = (static_cast<uint64_t>(expandSize) + 63ull) & ~63ull;
    const uint64_t curSlab = arena->slabHead.load(std::memory_order_relaxed);
    if (curSlab + allocSize > kSlabBytes) return;

    const uint32_t idx = arena->entryCount.fetch_add(1u, std::memory_order_acq_rel);
    if (idx >= kMaxEntries) return;

    const uint64_t off = arena->slabHead.fetch_add(allocSize, std::memory_order_acq_rel);
    if (off + allocSize > kSlabBytes) return;

    std::memcpy(arena->slab + off, dstPtr, expandSize);
    Entry& e = arena->entries[idx];
    e.expandSize = expandSize;
    e.compLen = compLen;
    e.headHash = headHash;
    e.fullHash = fullHash;
    e.offset = off;
    e.state.store(2u, std::memory_order_release);
}

} // namespace SzsShmCache
#endif

} // namespace

extern "C" uint32_t EGG_Decomp_decodeSZS_80218c2c(uint32_t src, uint32_t dst)
{
    const uint32_t expandSize = (static_cast<uint32_t>(MemoryInline::FlatRead8(src + 4)) << 24) |
                                (static_cast<uint32_t>(MemoryInline::FlatRead8(src + 5)) << 16) |
                                (static_cast<uint32_t>(MemoryInline::FlatRead8(src + 6)) << 8) |
                                static_cast<uint32_t>(MemoryInline::FlatRead8(src + 7));

    if (expandSize == 0) {
        return 0;
    }

    // Fast path: operate directly on raw host pointers (with identical szsHaxx bounds checks)
    // and check the cross-process SHM cache in --lan-local mode.
    const uint8_t* srcPtr = Memory::Contains(src, 16)
                                ? static_cast<const uint8_t*>(Memory::GetPointer(src))
                                : nullptr;
    uint8_t* dstPtr = Memory::Contains(dst, expandSize)
                          ? static_cast<uint8_t*>(Memory::GetPointer(dst))
                          : nullptr;

    if (srcPtr && dstPtr) {
#ifdef _WIN32
        uint64_t headHash = 0;
        if (SzsShmCache::TryLookup(src, srcPtr, dstPtr, expandSize, headHash)) {
            return expandSize;
        }
#endif
        uint32_t srcIdx = 16;
        uint32_t dstIdx = 0;
        uint32_t mask = 0;
        uint32_t flags = 0;

        while (static_cast<int32_t>(dstIdx) < static_cast<int32_t>(expandSize)) {
            if (mask == 0) {
                flags = srcPtr[srcIdx++];
                mask = 0x80;
            }

            if ((flags & mask) != 0) {
                dstPtr[dstIdx++] = srcPtr[srcIdx++];
            } else {
                const uint32_t high = srcPtr[srcIdx];
                const uint32_t low = srcPtr[srcIdx + 1];
                srcIdx += 2;

                const uint32_t rep = (high << 8) | low;
                const uint32_t distance = (rep & 0xFFF) + 1;
                if (distance > dstIdx) {
                    RT_LOG(RT_TAG_HLE) << "decodeSZS: malformed stream from 0x" << std::hex << src
                                       << std::dec << ", back-reference before output" << std::endl;
                    ShowRuntimeFatalPopup("corrupt compressed file",
                                          "The game stopped decoding a malformed Yaz0 file.");
                    std::abort();
                }
                uint32_t copyIdx = dstIdx - distance;
                uint32_t count = rep >> 12;
                count = count != 0 ? count + 2 : static_cast<uint32_t>(srcPtr[srcIdx++]) + 18;

                if (dstIdx + count > expandSize) {
                    RT_LOG(RT_TAG_HLE) << "decodeSZS: malformed stream from 0x" << std::hex << src
                                       << std::dec << ", output overran " << expandSize << " bytes"
                                       << std::endl;
                    ShowRuntimeFatalPopup("corrupt compressed file",
                                          "The game stopped decoding a malformed Yaz0 file.");
                    std::abort();
                }
                if (distance >= count) {
                    std::memcpy(dstPtr + dstIdx, dstPtr + copyIdx, count);
                    dstIdx += count;
                } else {
                    for (uint32_t i = 0; i < count; ++i) {
                        dstPtr[dstIdx++] = dstPtr[copyIdx++];
                    }
                }
            }

            mask >>= 1;
        }

#ifdef _WIN32
        if (headHash != 0) {
            SzsShmCache::TryInsert(srcPtr, dstPtr, expandSize, srcIdx, headHash);
        }
#endif
        return expandSize;
    }

    uint32_t srcIdx = 16;
    uint32_t dstIdx = 0;
    uint32_t mask = 0;
    uint32_t flags = 0;

    while (static_cast<int32_t>(dstIdx) < static_cast<int32_t>(expandSize)) {
        if (mask == 0) {
            flags = MemoryInline::FlatRead8(src + srcIdx++);
            mask = 0x80;
        }

        if ((flags & mask) != 0) {
            MemoryInline::FlatWrite8(dst + dstIdx++, MemoryInline::FlatRead8(src + srcIdx++));
        } else {
            const uint32_t high = MemoryInline::FlatRead8(src + srcIdx);
            const uint32_t low = MemoryInline::FlatRead8(src + srcIdx + 1);
            srcIdx += 2;

            const uint32_t rep = (high << 8) | low;
            // Without this check dstIdx - distance underflows and the
            // copy leaks guest memory from before the destination buffer.
            const uint32_t distance = (rep & 0xFFF) + 1;
            if (distance > dstIdx) {
                RT_LOG(RT_TAG_HLE) << "decodeSZS: malformed stream from 0x" << std::hex << src
                                   << std::dec << ", back-reference before output" << std::endl;
                ShowRuntimeFatalPopup("corrupt compressed file",
                                      "The game stopped decoding a malformed Yaz0 file.");
                std::abort();
            }
            uint32_t copyIdx = dstIdx - distance;
            uint32_t count = rep >> 12;
            count = count != 0
                        ? count + 2
                        : static_cast<uint32_t>(MemoryInline::FlatRead8(src + srcIdx++)) + 18;

            for (uint32_t i = 0; i < count; ++i) {
                if (dstIdx >= expandSize) {
                    RT_LOG(RT_TAG_HLE) << "decodeSZS: malformed stream from 0x" << std::hex << src
                                       << std::dec << ", output overran " << expandSize << " bytes"
                                       << std::endl;
                    ShowRuntimeFatalPopup("corrupt compressed file",
                                          "The game stopped decoding a malformed Yaz0 file.");
                    std::abort();
                }
                MemoryInline::FlatWrite8(dst + dstIdx++, MemoryInline::FlatRead8(dst + copyIdx++));
            }
        }

        mask >>= 1;
    }

    return expandSize;
}

PPC_NATIVE_OVERRIDE(80218C2C, EGG_Decomp_decodeSZS_80218c2c, uint32_t,
                    (uint32_t src, uint32_t dst), (src, dst));
