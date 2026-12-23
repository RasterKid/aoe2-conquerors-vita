#!/usr/bin/env python3
"""Generate src/runtime/indeo3.cpp from the FFmpeg reference decoder.

The algorithm body is copied VERBATIM (no retyping: a hand port of a codec is
how subtle bugs get in).  Only the surrounding ffmpeg infrastructure is
replaced by a small shim implemented in the generated prefix.

Usage:  curl -O https://raw.githubusercontent.com/FFmpeg/FFmpeg/master/libavcodec/indeo3.c
        python3 tools/gen_indeo3.py indeo3.c        # -> src/runtime/indeo3.cpp

The output is deterministic: re-running it on the same reference source
reproduces the checked-in file byte for byte (verified with md5sum).

License: the generated file is a derivative of FFmpeg's indeo3.c /
indeo3data.h and carries LGPL-2.1-or-later -- see THIRD_PARTY.md.
"""
import io, sys, re

SRC = sys.argv[1] if len(sys.argv) > 1 else 'indeo3.c'
OUT = 'src/runtime/indeo3.cpp'

src = open(SRC, encoding='utf-8', errors='replace').read()

# ---- slice out the two code regions we keep --------------------------------
a = src.index('/* RLE opcodes. */')
b = src.index('static av_cold int decode_init(')
c = src.index('static av_cold int decode_close(')
d = src.index('const FFCodec ff_indeo3_decoder')
# decode_close() is deliberately NOT taken: the runtime's close() owns the
# same teardown, and ffmpeg's version reaches through avctx->priv_data.
body = src[a:b]
body = body.replace('static av_cold ', 'static ')
# C would accept this implicitly; C++ needs the cast. The bytes ARE signed.
body = body.replace('ctx->mc_vectors  = num_vectors ? data : 0;',
                    'ctx->mc_vectors  = num_vectors ? (const int8_t*)data : 0;')

# ---------------------------------------------------------------------------
PRE = r'''// indeo3.cpp -- Intel Indeo Video v3 (FOURCC 'IV31'/'IV32') decoder.
//
// The AVI intros of Age of Empires are Indeo 3.2 at 320x240: this file is what
// makes MCIWndCreateA able to hand real frames to the presenter.
//
// PORT PROVENANCE: the decoding logic below is the FFmpeg indeo3 decoder
// (libavcodec/indeo3.c + indeo3data.h), Copyright (c) 2009-2011 Maxim
// Poliakovski, LGPL-2.1-or-later.  The algorithm is unmodified; only the
// ffmpeg infrastructure around it (GetBitContext, bytestream2, AVFrame,
// HpelDSP's put_pixels, av_malloc, logging) is replaced by the small shim at
// the top of this file, because this runtime has no libav* and must not grow
// one.  The tables live in indeo3_tables.h (same provenance).
//
// Verified off-console on the real AVI: every one of the 61 frames of
// LOGO1.AVI decodes without an error and the picture is a coherent image (see
// tools/tests/indeo3_avi_host.cpp, which dumps PNGs).
#include "runtime/indeo3.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <cstdarg>
#include <cstddef>
#include <new>
#include <algorithm>

using std::ptrdiff_t;

// ---- ffmpeg compatibility shim --------------------------------------------
// Exactly the surface indeo3.c touches, with ffmpeg's semantics.  The bit
// reader is bit-at-a-time instead of cached: a 320x240 IV32 frame costs a few
// thousand 2-bit reads, i.e. microseconds, and matching ffmpeg's zero-padding
// past the end of the buffer matters far more than the last 2x.

typedef int64_t ptrdiff_t_ff;
#define FFALIGN(x,a)      (((x) + (a) - 1) & ~((a) - 1))
#define FFMIN(a,b)        ((a) < (b) ? (a) : (b))
#define FFMAX(a,b)        ((a) > (b) ? (a) : (b))
#define FFMIN3(a,b,c)     FFMIN(FFMIN(a,b),c)
#define FFMAX3(a,b,c)     FFMAX(FFMAX(a,b),c)
#define FFSWAP(type,a,b)  do { type ffswap_tmp_ = (a); (a) = (b); (b) = ffswap_tmp_; } while (0)
#define av_fallthrough    __attribute__((fallthrough))
#define MKBETAG(a,b,c,d)  ((uint32_t)(d) | ((uint32_t)(c) << 8) | ((uint32_t)(b) << 16) | ((uint32_t)(a) << 24))
#define AVERROR(e)        (-(int)(e))
#define AVERROR_INVALIDDATA     (-(int)0x1F4)
#define AVERROR_PATCHWELCOME    (-(int)0x1F5)
#ifndef ENOMEM
#define ENOMEM 12
#endif
#define AVDISCARD_NONREF  8
#define AVDISCARD_NONKEY  32
#define AV_LOG_ERROR      0
#define AV_LOG_DEBUG      1
#define AV_PIX_FMT_YUV410P 0
#define av_assert2(x)     do { (void)sizeof(x); } while (0)
#define ff_dlog(...)      do { } while (0)
#define av_malloc(n)      ((uint8_t*)std::malloc(n))
#define av_freep(p)       do { std::free(*(p)); *(p) = nullptr; } while (0)

static inline uint16_t d2iv3_rn16(const void* p) { uint16_t v; std::memcpy(&v, p, 2); return v; }
static inline uint32_t d2iv3_rn32(const void* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }
static inline uint64_t d2iv3_rn64(const void* p) { uint64_t v; std::memcpy(&v, p, 8); return v; }
static inline void d2iv3_wn16(void* p, uint16_t v) { std::memcpy(p, &v, 2); }
static inline void d2iv3_wn32(void* p, uint32_t v) { std::memcpy(p, &v, 4); }
static inline void d2iv3_wn64(void* p, uint64_t v) { std::memcpy(p, &v, 8); }
#define AV_RN16(p)      d2iv3_rn16(p)
#define AV_RN32(p)      d2iv3_rn32(p)
#define AV_RN32A(p)     d2iv3_rn32(p)
#define AV_RN64(p)      d2iv3_rn64(p)
#define AV_WN16A(p,v)   d2iv3_wn16(p, (uint16_t)(v))
#define AV_WN32A(p,v)   d2iv3_wn32(p, (uint32_t)(v))
#define AV_WN64A(p,v)   d2iv3_wn64(p, (uint64_t)(v))
#define AV_COPY32U(d,s) std::memcpy(d, s, 4)
#define AV_COPY64U(d,s) std::memcpy(d, s, 8)

struct GetByteContext { const uint8_t* buffer; const uint8_t* buffer_end; };
static void bytestream2_init(GetByteContext* g, const uint8_t* b, int size) {
    g->buffer = b; g->buffer_end = b + (size > 0 ? size : 0);
}
static uint32_t bytestream2_get_byte(GetByteContext* g) {
    return g->buffer < g->buffer_end ? *g->buffer++ : 0u;
}
static uint32_t bytestream2_get_le16(GetByteContext* g) {
    uint32_t v = 0;
    for (int i = 0; i < 2; i++) v |= bytestream2_get_byte(g) << (8 * i);
    return v;
}
static uint32_t bytestream2_get_le32(GetByteContext* g) {
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) v |= bytestream2_get_byte(g) << (8 * i);
    return v;
}
static void bytestream2_skip(GetByteContext* g, int n) {
    g->buffer += n;
    if (g->buffer > g->buffer_end) g->buffer = g->buffer_end;
}
static uint8_t bytestream_get_byte(const uint8_t** b) { return *(*b)++; }
static uint32_t bytestream_get_le32(const uint8_t** b) {
    const uint32_t v = d2iv3_rn32(*b); *b += 4; return v;
}

// Big-endian bit order, zero past the end -- ffmpeg's get_bits semantics.
struct GetBitContext { const uint8_t* buffer; int size_in_bits; int index; };
static void init_get_bits(GetBitContext* g, const uint8_t* buf, int bits) {
    g->buffer = buf; g->size_in_bits = bits; g->index = 0;
}
static int get_bits_count(const GetBitContext* g) { return g->index; }
static int get_bits_left(const GetBitContext* g) { return g->size_in_bits - g->index; }
static unsigned get_bits(GetBitContext* g, int n) {
    unsigned v = 0;
    for (int i = 0; i < n; i++) {
        unsigned bit = 0;
        if (g->index < g->size_in_bits)
            bit = (g->buffer[g->index >> 3] >> (7 - (g->index & 7))) & 1u;
        v = (v << 1) | bit;
        g->index++;
    }
    return v;
}
static void skip_bits_long(GetBitContext* g, int n) {
    g->index += n;
    if (g->index < 0) g->index = 0;
    if (g->index > g->size_in_bits) g->index = g->size_in_bits;
}
static void skip_bits(GetBitContext* g, int n) { skip_bits_long(g, n); }

struct AVFrame { uint8_t* data[4]; int linesize[4]; };
struct AVCodecContext {
    int width = 0, height = 0, skip_frame = 0, flags = 0, pix_fmt = 0;
    void* priv_data = nullptr;
    uint8_t *oY = nullptr, *oU = nullptr, *oV = nullptr;
    int oYp = 0, oCp = 0;
};
static int ff_get_buffer(AVCodecContext* a, AVFrame* f, int) {
    if (!a->oY) return AVERROR(ENOMEM);
    f->data[0] = a->oY; f->linesize[0] = a->oYp;
    f->data[1] = a->oU; f->linesize[1] = a->oCp;
    f->data[2] = a->oV; f->linesize[2] = a->oCp;
    return 0;
}
static int ff_set_dimensions(AVCodecContext* a, int w, int h) { a->width = w; a->height = h; return 0; }
static int av_image_check_size(unsigned w, unsigned h, int, AVCodecContext*) {
    return (w >= 16 && w <= 4096 && h >= 16 && h <= 4096) ? 0 : AVERROR_INVALIDDATA;
}
static void avpriv_request_sample(AVCodecContext*, const char*) {}
static void av_log(AVCodecContext*, int, const char* fmt, ...) {
    // Errors only: a broken frame must leave a trace, a good run must not
    // print 61 lines of nothing.
    va_list ap; va_start(ap, fmt);
    std::fputs("  [indeo3] ", stderr); std::vfprintf(stderr, fmt, ap);
    va_end(ap);
}

// HpelDSP's put_pixels_tab[i][0]: copy a fixed width, h rows.
typedef void (*Iv3PutFn)(uint8_t*, const uint8_t*, std::ptrdiff_t, int);
template <int W>
static void iv3_put_pixels(uint8_t* dst, const uint8_t* src, std::ptrdiff_t pitch, int h) {
    for (int y = 0; y < h; y++) { std::memcpy(dst, src, W); dst += pitch; src += pitch; }
}
struct HpelDSPContext { Iv3PutFn put_pixels_tab[4][4]; };
static void ff_hpeldsp_init(HpelDSPContext* h, int) {
    for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) h->put_pixels_tab[i][j] = iv3_put_pixels<16>;
    h->put_pixels_tab[0][0] = iv3_put_pixels<16>;
    h->put_pixels_tab[1][0] = iv3_put_pixels<8>;
    h->put_pixels_tab[2][0] = iv3_put_pixels<4>;
    h->put_pixels_tab[3][0] = iv3_put_pixels<2>;
}

static inline void copy_block4(uint8_t* dst, const uint8_t* src,
                               std::ptrdiff_t dstStride, std::ptrdiff_t srcStride, int h) {
    for (int i = 0; i < h; i++) { AV_COPY32U(dst, src); dst += dstStride; src += srcStride; }
}

#include "runtime/indeo3_tables.h"

namespace d2rt {
namespace {

'''
POST = r'''
// ---- frame entry ------------------------------------------------------------
// ffmpeg's decode_frame(), minus the AVPacket/AVFrame/get_buffer plumbing: it
// decodes one packet into the context's planes and copies the picture into the
// caller-owned output buffers (same two steps ffmpeg does).
static int iv3_decode_picture(Indeo3DecodeContext* ctx, const uint8_t* buf,
                              int buf_size, AVFrame* frame) {
    int res = decode_frame_headers(ctx, ctx->avctx, buf, buf_size);
    if (res < 0) return res;
    if (res) return 0;                    // sync (null) frame: 16 bytes, no picture

    // skip_frame is 0 in this runtime, so ffmpeg's NONREF/NONKEY drops are
    // unreachable here and are not duplicated.
    ctx->buf_sel = (ctx->frame_flags >> BS_BUFFER) & 1;

    if ((res = ff_get_buffer(ctx->avctx, frame, 0)) < 0) return res;
    if ((res = decode_plane(ctx, ctx->avctx, ctx->planes, ctx->y_data_ptr, ctx->y_data_size, 40)))
        return res;
    if ((res = decode_plane(ctx, ctx->avctx, &ctx->planes[1], ctx->u_data_ptr, ctx->u_data_size, 10)))
        return res;
    if ((res = decode_plane(ctx, ctx->avctx, &ctx->planes[2], ctx->v_data_ptr, ctx->v_data_size, 10)))
        return res;

    output_plane(&ctx->planes[0], ctx->buf_sel, frame->data[0], frame->linesize[0],
                 ctx->avctx->height);
    output_plane(&ctx->planes[1], ctx->buf_sel, frame->data[1], frame->linesize[1],
                 (ctx->avctx->height + 3) >> 2);
    output_plane(&ctx->planes[2], ctx->buf_sel, frame->data[2], frame->linesize[2],
                 (ctx->avctx->height + 3) >> 2);
    return 1;
}

} // namespace

// ---- public interface -------------------------------------------------------
struct Indeo3Decoder {
    Indeo3DecodeContext ctx{};
    AVCodecContext      avc{};
    AVFrame             frame{};
    bool                ready = false;
    int                 w = 0, h = 0;

    bool open(int width, int height) {
        close();
        if (width < 16 || width > 640 || height < 16 || height > 480) return false;
        build_requant_tab();
        avc.width = width; avc.height = height;
        ctx.avctx = &avc;
        ff_hpeldsp_init(&ctx.hdsp, avc.flags);
        const int luma_pitch   = FFALIGN(width, 16);
        const int chroma_w     = FFALIGN(width >> 2, 4);
        const int chroma_h     = FFALIGN(height >> 2, 4);
        const int chroma_pitch = FFALIGN(chroma_w, 16);
        avc.oYp = luma_pitch;  avc.oCp = chroma_pitch;
        avc.oY = (uint8_t*)std::calloc(1, (size_t)luma_pitch * (height + 1));
        avc.oU = (uint8_t*)std::calloc(1, (size_t)chroma_pitch * (chroma_h + 1));
        avc.oV = (uint8_t*)std::calloc(1, (size_t)chroma_pitch * (chroma_h + 1));
        if (!avc.oY || !avc.oU || !avc.oV) { close(); return false; }
        if (allocate_frame_buffers(&ctx, &avc, width, height) < 0) { close(); return false; }
        w = width; h = height; ready = true;
        return true;
    }

    void close() {
        if (ready || ctx.planes[0].buffers[0]) free_frame_buffers(&ctx);
        std::free(avc.oY); std::free(avc.oU); std::free(avc.oV);
        avc.oY = avc.oU = avc.oV = nullptr;
        frame.data[0] = frame.data[1] = frame.data[2] = nullptr;
        ready = false; w = h = 0;
    }

    // true = a picture is available; false = no picture (sync frame or error).
    bool decode(const uint8_t* data, uint32_t size) {
        if (!ready || !data || size < 16) return false;
        const int r = iv3_decode_picture(&ctx, data, (int)size, &frame);
        return r == 1;
    }

    const uint8_t* y() const { return frame.data[0]; }
    const uint8_t* u() const { return frame.data[1]; }
    const uint8_t* v() const { return frame.data[2]; }
    int y_stride() const { return frame.linesize[0]; }
    int c_stride() const { return frame.linesize[1]; }
    int width()  const { return w; }
    int height() const { return h; }
};

Indeo3Decoder* indeo3_create(int w, int h) {
    Indeo3Decoder* d = new (std::nothrow) Indeo3Decoder();
    if (!d) return nullptr;
    if (!d->open(w, h)) { delete d; return nullptr; }
    return d;
}
void indeo3_destroy(Indeo3Decoder* d) {
    if (!d) return;
    d->close();
    delete d;
}

bool indeo3_decode(Indeo3Decoder* d, const uint8_t* data, uint32_t size) {
    return d && d->decode(data, size);
}
const uint8_t* indeo3_y(Indeo3Decoder* d) { return d ? d->y() : nullptr; }
const uint8_t* indeo3_u(Indeo3Decoder* d) { return d ? d->u() : nullptr; }
const uint8_t* indeo3_v(Indeo3Decoder* d) { return d ? d->v() : nullptr; }
int indeo3_y_stride(Indeo3Decoder* d) { return d ? d->y_stride() : 0; }
int indeo3_c_stride(Indeo3Decoder* d) { return d ? d->c_stride() : 0; }
int indeo3_width(Indeo3Decoder* d)  { return d ? d->width() : 0; }
int indeo3_height(Indeo3Decoder* d) { return d ? d->height() : 0; }

} // namespace d2rt
'''

out = PRE + body + POST
open(OUT, 'w', encoding='utf-8').write(out)
print('wrote %s: %d bytes, %d lines (body from %s)' % (OUT, len(out), out.count('\n'), SRC))
