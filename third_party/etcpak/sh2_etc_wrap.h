// C wrapper around the etcpak ETC2 encoder (wolfpld/etcpak, BSD-3-Clause,
// vendored in this directory alongside LICENSE.txt). The encoder is C++;
// this header exposes the two entry points the sh2 runtime needs with C
// linkage so the C runtime can call them. No libstdc++ is required on
// aarch64: the encoder uses only header-only STL (<array>, <limits>) and
// plain C library calls (verified with nm -u on the aarch64 objects: the
// only undefined symbols are etcpak's own NEON tables, defined in
// Tables.o).
//
// Input pixels are uint32_t in BGRA byte order (byte0=B, byte1=G,
// byte2=R, byte3=A), matching etcpak's channel convention (see
// ProcessRGB.cpp GetChannels: byte0 -> B, byte1 -> G, byte2 -> R).
// The sh2 runtime decodes DXT to RGBA (byte0=R), so the caller must
// swap R and B before encoding (see upload_level, patch 0011).
// Output is one uint64_t per 4x4 block for RGB, two per block for RGBA
// (alpha block first, then the colour block), in the standard ETC2
// on-disk order for glCompressedTexImage2D.
#ifndef SH2_ETC_WRAP_H
#define SH2_ETC_WRAP_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
void sh2_etc2_rgb(const uint32_t *src, uint64_t *dst, uint32_t blocks,
                  uint32_t width, int use_heuristics);
void sh2_etc2_rgba(const uint32_t *src, uint64_t *dst, uint32_t blocks,
                   uint32_t width, int use_heuristics);
#ifdef __cplusplus
}
#endif
#endif
