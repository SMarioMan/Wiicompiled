#pragma once

namespace GpuCompositor {

// Entry point for the master Shared GPU Compositor process (--gpu-compositor).
// Owns the single wgpu::Device and tiled SDL3 window, reads per-slot GX FIFO
// streams from Windows named shared memory, replays them with zero-copy
// read-only views of each client's MEM1/MEM2, and presents all tiles in one
// Present() call per vsync.
int RunMain(int argc, char** argv);

} // namespace GpuCompositor
