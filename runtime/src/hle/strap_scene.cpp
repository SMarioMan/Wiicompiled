#include "hle_stubs.h"
#include "memory.h"
#include "mkw_guest_layout.h"
#include "settings_overlay.h"
#include "generated/RuntimeConfig.h"

#include <cstdint>
#include <cstdio>

// Skip the Wii wrist-strap warning screen (StrapScene, calc=0x800079D0) by
// fast-forwarding its multi-second hold timer (r3+3264) and marking input
// accepted (r3+3276) as soon as StrapScene is active. StrapScene::calc still
// waits safely for the background async loader to finish StaticR.rel/archives,
// then transitions immediately on the first eligible frame.
void SkipWristStrapScene()
{
    static bool s_done = false;
    static bool s_logged = false;
    if (s_done) {
        return;
    }
    try {
        const uint32_t rkSystem = Memory::Read32(RuntimeConfig::SDA1_BASE - 27704u);
        if (rkSystem < 0x80000000u) return;
        const uint32_t sceneMgr = Memory::Read32(rkSystem + 84u);
        if (sceneMgr < 0x80000000u) return;
        auto trySkip = [&](uint32_t scene) -> bool {
            if (scene < 0x80000000u || scene >= 0x98000000u) return false;
            const uint32_t vtable = Memory::Read32(scene);
            if (vtable < 0x80000000u || vtable >= 0x81800000u) return false;
            for (uint32_t voff = 0u; voff <= 36u; voff += 4u) {
                if (Memory::Read32(vtable + voff) == 0x800079D0u) {
                    if (Memory::Read32(scene + 3264u) < 100000u) {
                        Memory::Write32(scene + 3264u, 100000u);
                    }
                    Memory::Write8(scene + 3276u, 1u);
                    settings_overlay::NotifyStrapInputAccepted();
                    if (!s_logged) {
                        s_logged = true;
                        std::fprintf(stderr, "[strap] fast-skipped StrapScene (0x%08X)\n", scene);
                    }
                    return true;
                }
            }
            return false;
        };
        for (uint32_t off : {4u, 8u, 12u, 16u, 24u, 28u, 32u}) {
            const uint32_t scene = Memory::Read32(sceneMgr + off);
            if (trySkip(scene)) {
                return;
            }
        }
        if (Memory::Read32(MKW_GADDR(809C1E38)) != 0u) {
            s_done = true;
        }
    } catch (const Memory::AccessViolation&) {
    }
}

// StrapScene::calc calls CheckInput only after the scene's loading and timing
// gates have completed. Accepting that check advances on the first eligible
// frame without depending on a Code.pul function address or guest controller
// hardware. The PAL base DOL hash pins this entry point, and Retro Rewind
// overlays the same base-game function.
extern "C" uint32_t StrapScene__CheckInput_Skip(uint32_t scenePtr)
{
    (void)scenePtr;
    settings_overlay::NotifyStrapInputAccepted();
    return 1;
}
PPC_NATIVE_OVERRIDE(800077C8, StrapScene__CheckInput_Skip, uint32_t, (uint32_t scenePtr), (scenePtr));
