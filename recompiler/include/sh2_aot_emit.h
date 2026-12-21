/* sh2_aot_emit.h — Game-agnostic SH-2 -> C11 ahead-of-time static recompiler. */
#ifndef SH2_AOT_EMIT_H
#define SH2_AOT_EMIT_H

#include "game_config.h"
#include "disc.h"

/* Emit sharded C11 AOT translation units + dispatch table + build manifest
 * for all SH-2 modules declared in `cfg` (loaded directly from `d`/`fs`).
 * Output goes strictly into `out_dir` (e.g. games/<name>/gen).
 * Returns 0 on success, non-zero on error. */
int sh2_aot_emit_game(const game_config *cfg, disc *d, const iso_fs *fs,
                      const char *out_dir);

#endif /* SH2_AOT_EMIT_H */
