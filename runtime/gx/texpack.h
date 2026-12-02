/* Texture packs in Dolphin's format: see texpack.c. */
#ifndef MGS_TEXPACK_H
#define MGS_TEXPACK_H
#include <stdint.h>

/* A pack is in use (indexes MGS_TEXTURES_DIR on the first call). */
int mgs_texpack_active(void);
/* The replacement for a texture as the game holds it (level-0 data in guest
 * byte order, the palette as loaded), or 0. Called when it is decoded. */
uint32_t mgs_texpack_find(unsigned fmt, unsigned w, unsigned h,
                          const uint8_t* data, const uint8_t* tlut,
                          unsigned tlut_entries);
/* Its texels (ARGB8888) once loaded, else NULL and the load is started. */
const uint32_t* mgs_texpack_texels(uint32_t id, unsigned* w, unsigned* h, uint64_t* key);
/* Loads finished so far: a change means bindings should be looked at again. */
unsigned mgs_texpack_completed(void);
/* Once a frame, with nothing pending that points at loaded texels: keeps to
 * the budget. Returns 1 when something was dropped. */
int mgs_texpack_end_frame(void);
#endif
