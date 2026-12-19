// C wrapper around the etcpak ETC2 encoder (wolfpld/etcpak, BSD-3-Clause,
// vendored in this directory alongside LICENSE.txt). The encoder is C++;
// this file exposes the two entry points the sh2 runtime needs with C
// linkage so the C runtime can call them. No libstdc++ is required on
// aarch64: the encoder uses only header-only STL (<array>, <limits>) and
// plain C library calls.
//
// Input pixels are uint32_t in BGRA byte order (byte0=B, byte1=G,
// byte2=R, byte3=A), matching etcpak's channel convention (see
// ProcessRGB.cpp GetChannels: byte0 -> B, byte1 -> G, byte2 -> R).
// Output is one uint64_t per 4x4 block for RGB, two per block for RGBA
// (alpha block first, then the colour block), in the standard ETC2
// on-disk order for glCompressedTexImage2D.
#include <stddef.h>
#include <stdint.h>

#include "ProcessRGB.hpp"
#include "sh2_etc_wrap.h"

extern "C" void sh2_etc2_rgb(const uint32_t *src, uint64_t *dst,
                             uint32_t blocks, uint32_t width,
                             int use_heuristics) {
    CompressEtc2Rgb(src, dst, blocks, (size_t)width, use_heuristics != 0);
}

extern "C" void sh2_etc2_rgba(const uint32_t *src, uint64_t *dst,
                              uint32_t blocks, uint32_t width,
                              int use_heuristics) {
    CompressEtc2Rgba(src, dst, blocks, (size_t)width, use_heuristics != 0);
}
