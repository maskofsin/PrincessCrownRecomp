/* savestate.h — Atomic, CRC32-validated full-machine Saturn save/load states. */
#ifndef SATURN_SAVESTATE_H
#define SATURN_SAVESTATE_H

#include <stddef.h>
#include <stdint.h>

typedef struct saturn saturn;

/* Compute a stable 32-bit FNV-1a fingerprint from a game identifier string. */
uint32_t savestate_game_hash(const char *game_id);

/* Save complete machine state (CPU, RAM, VRAM, VDP1 async context, CD buffers,
 * SCSP/68k, SMPC, SCU) atomically to `path`. Call only at a quiescent field
 * boundary after GPU framebuffers have been synced into s->vdp1_fb/meshfb. */
int savestate_save(const saturn *s, const char *path, uint32_t game_hash,
                   char *error, size_t error_size);

/* Validate header, size, game_hash, and CRC32, then restore machine state
 * cleanly while preserving host handles/paths and clearing AOT/audio caches. */
int savestate_load(saturn *s, const char *path, uint32_t game_hash,
                   char *error, size_t error_size);

/* Architecture-independent portable snapshot (x86-64 <-> ARM32 compatible).
 * Serializes all live Saturn memory, registers, CPU/SCSP/SCU/SMPC/VDP1/CD state
 * using fixed-width little-endian fields with CRC32 validation. */
int savestate_save_portable(const saturn *s, const char *path, uint32_t game_hash,
                            char *error, size_t error_size);
int savestate_load_portable(saturn *s, const char *path, uint32_t game_hash,
                            char *error, size_t error_size);

#endif
