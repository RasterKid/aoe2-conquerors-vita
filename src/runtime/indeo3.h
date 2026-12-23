// src/runtime/indeo3.h -- Intel Indeo Video v3 (IV31/IV32) decoder.
//
// The Age of Empires intro/logo AVIs are Indeo 3.2, 320x240, 30 fps, video
// only. This is the decoder behind MCIWndCreateA; it is deliberately a plain
// API (no COM, no guest memory, no DirectDraw) so it can be exercised by a
// host test on the real .avi files.
//
// Output is YUV410 as Indeo defines it: luma at full size, chroma at a
// quarter in each direction (plane width = FFALIGN(w>>2, 4)). Pixels are
// 0..127 values scaled up by one bit, exactly as the codec stores them; the
// presenter converts to RGB.
//
// Provenance and licensing: see indeo3.cpp (FFmpeg's decoder, LGPL-2.1+).
#pragma once
#include <cstdint>

namespace d2rt {

struct Indeo3Decoder;

// Returns null when the dimensions are outside what Indeo 3 supports
// (16..640 x 16..480) or when memory is refused.
Indeo3Decoder* indeo3_create(int width, int height);
void           indeo3_destroy(Indeo3Decoder* d);

// One packet = one frame of AVI '00db'/'00dc' data. Returns true when a
// picture is available; false for a sync/null frame or a decoding error
// (the previous picture is then still valid).
bool indeo3_decode(Indeo3Decoder* d, const uint8_t* data, uint32_t size);

const uint8_t* indeo3_y(Indeo3Decoder* d);   // null before the first picture
const uint8_t* indeo3_u(Indeo3Decoder* d);
const uint8_t* indeo3_v(Indeo3Decoder* d);
int indeo3_y_stride(Indeo3Decoder* d);
int  indeo3_c_stride(Indeo3Decoder* d);
int  indeo3_width(Indeo3Decoder* d);
int  indeo3_height(Indeo3Decoder* d);

} // namespace d2rt
