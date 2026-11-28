#pragma once

// Per-frame budget for chunk mesh bytes sent to the GPU (Chunk::uploadMesh).
// WebGL (Chrome/ANGLE) moves a new buffer's data at the first draw that uses
// it, so a burst of large re-meshes (a jungle chunk is ~250 KB) stalls that
// frame's draws; spreading uploads over frames keeps frame times even.
//
// - World::render refills it each frame and draws front to back, so the
//   nearest chunks upload first; ChunkManager's flush of meshes for chunks
//   out of view only gets what the previous frame's render left over.
// - An upload is allowed while the budget is positive, so one larger than
//   the whole budget still goes through.
// - The budget is not fixed: it grows with the backlog of built meshes
//   waiting for upload (backlog / DRAIN_FRAMES), so the upload rate follows
//   the rate the workers produce meshes. While flying the backlog is a few
//   chunks and the base applies; during initial loading it drains as fast as
//   meshes arrive. A fixed budget below the production rate let the backlog
//   (CPU copies of whole meshes) grow without bound until wasm memory ran
//   out and the mesh workers died.
// - Past HARD_BACKLOG_BYTES there is no limit at all (memory comes first).
//
// Pure accounting (unit-tested); the GL side is in chunk.cpp.

#include <algorithm>

struct MeshUploadBudget {
    static constexpr int DRAIN_FRAMES = 20;
    static constexpr long long HARD_BACKLOG_BYTES = 64LL * 1024 * 1024;
    static constexpr long long UNLIMITED = 1LL << 50;

    long long base;          // bytes per frame with no backlog
    long long bytes;         // left this frame
    long long flushUsed = 0; // spent by the out-of-view flush since the last refill
    long long backlog = 0;   // bytes of built meshes waiting for upload

    explicit MeshUploadBudget(long long baseBytes) : base(baseBytes), bytes(baseBytes) {}

    long long frameBudget() const {
        if (backlog > HARD_BACKLOG_BYTES) return UNLIMITED;
        return std::max(base, backlog / DRAIN_FRAMES);
    }
    // Start of a frame's render: this frame's budget minus what the flush
    // already spent of it.
    void refill() {
        bytes = frameBudget() - flushUsed;
        flushUsed = 0;
    }
    bool allows() const { return bytes > 0; }
    void spend(long long b) { bytes -= b; }
    void spendFlush(long long b) {
        bytes -= b;
        flushUsed += b;
    }
};
