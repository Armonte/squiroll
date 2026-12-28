#pragma once
#ifndef FX_BUFFERS_H
#define FX_BUFFERS_H 1

// Read-only GPU buffers of battle effects (Ew orb, ripple, line, sword trail).
//
// Each of those effects builds a small immutable index or vertex buffer when it
// spawns and drops it when it ends. The effect lives in the snapshotted arenas, the
// buffer does not: a rollback over a spawn or an end left the effect holding a
// released buffer, or put a buffer that was still in use back on the pool's free
// list (crash at th155+0x3ABA9). The contents only depend on the effect definition,
// so every distinct buffer is made once and shared until the game closes. Its
// reference count can then drift across rollbacks without ever reaching zero.
namespace fx_buffers {
void install();    // after the th155 image is loaded; idempotent
void log_stats();
}

#endif
