// src/platform/cracktro_vita.cpp -- pre-game cracktro before the game loads.
//
// Drawn the same way as install_screen_vita.cpp: direct software rendering
// into CDRAM framebuffers via sceDisplaySetFrameBuf, no sceGxm and no vita2d.
// That keeps GXM uninitialized for the game's own real init later and adds no
// dependency on libshacccg.suprx (vita2d needs it on retail hardware).
//
// On exit (X/START kill switch, or the end of the last page) the framebuffers
// are blacked out, zeroed and freed, and scanout is disabled with
// sceDisplaySetFrameBuf(NULL) so nothing is left behind before the boot.
#include "cracktro.h"
#include "cracktro_music.h"

#ifdef __vita__
#include <psp2/ctrl.h>
#include <psp2/display.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

namespace {

constexpr int SCR_W = 960;
constexpr int SCR_H = 544;
constexpr float VITA_W = 960.0f;
constexpr float VITA_H = 544.0f;
constexpr float BORDER_THICKNESS = 8.0f;

// Direct A8B8G8R8 framebuffer (same format as install_screen_vita.cpp):
// the low byte is red, so colours must go through this constructor.
constexpr uint32_t rgba(uint8_t r, uint8_t g, uint8_t b, uint8_t a = 0xFF) {
    return ((uint32_t)a << 24) | ((uint32_t)b << 16) | ((uint32_t)g << 8) | (uint32_t)r;
}

constexpr uint32_t COL_BG_NAVY    = rgba(0x12, 0x1C, 0x70, 0xFF);
constexpr uint32_t COL_AMBER      = rgba(0xF6, 0xB9, 0x3B, 0xFF);
constexpr uint32_t COL_LIME       = rgba(0xD8, 0xE8, 0x5A, 0xFF);
constexpr uint32_t COL_ROSE       = rgba(0xF2, 0x8F, 0x8F, 0xFF);
constexpr uint32_t COL_PINK_DASH  = rgba(0xE8, 0x72, 0xC8, 0xFF);
constexpr uint32_t COL_WHITE_SOFT = rgba(0xF2, 0xF4, 0xFF, 0xFF);
constexpr uint32_t COL_CYAN_GLOW  = rgba(0x68, 0xE8, 0xFF, 0xFF);

// Christmas accents on top of the rainbow border.
constexpr uint32_t COL_XMAS_RED   = rgba(0xFF, 0x5A, 0x5A, 0xFF);
constexpr uint32_t COL_XMAS_GREEN = rgba(0x4C, 0xE0, 0x7A, 0xFF);
constexpr uint32_t COL_XMAS_GOLD  = rgba(0xFF, 0xD2, 0x4A, 0xFF);
constexpr uint32_t COL_SNOW       = rgba(0xFF, 0xFF, 0xFF, 0xFF);
constexpr uint32_t COL_SNOW_DIM   = rgba(0xD8, 0xE6, 0xFF, 0xFF);
constexpr uint32_t COL_TREE_DARK  = rgba(0x1E, 0x8F, 0x45, 0xFF);
constexpr uint32_t COL_TREE_LIGHT = rgba(0x35, 0xB8, 0x5C, 0xFF);
constexpr uint32_t COL_TRUNK      = rgba(0x7A, 0x4A, 0x22, 0xFF);

/* 5x7 bitmap glyphs for crisp retro pixel lettering */
const uint8_t *glyph_5x7(char c) {
    static const uint8_t g_A[7] = {0x0E,0x11,0x11,0x1F,0x11,0x11,0x11};
    static const uint8_t g_B[7] = {0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E};
    static const uint8_t g_C[7] = {0x0E,0x11,0x10,0x10,0x10,0x11,0x0E};
    static const uint8_t g_D[7] = {0x1E,0x11,0x11,0x11,0x11,0x11,0x1E};
    static const uint8_t g_E[7] = {0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F};
    static const uint8_t g_F[7] = {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10};
    static const uint8_t g_G[7] = {0x0E,0x11,0x10,0x17,0x11,0x11,0x0F};
    static const uint8_t g_H[7] = {0x11,0x11,0x11,0x1F,0x11,0x11,0x11};
    static const uint8_t g_I[7] = {0x1F,0x04,0x04,0x04,0x04,0x04,0x1F};
    static const uint8_t g_J[7] = {0x07,0x02,0x02,0x02,0x12,0x12,0x0C};
    static const uint8_t g_K[7] = {0x11,0x12,0x14,0x18,0x14,0x12,0x11};
    static const uint8_t g_L[7] = {0x10,0x10,0x10,0x10,0x10,0x10,0x1F};
    static const uint8_t g_M[7] = {0x11,0x1B,0x15,0x15,0x11,0x11,0x11};
    static const uint8_t g_N[7] = {0x11,0x19,0x15,0x13,0x11,0x11,0x11};
    static const uint8_t g_O[7] = {0x0E,0x11,0x11,0x11,0x11,0x11,0x0E};
    static const uint8_t g_P[7] = {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10};
    static const uint8_t g_Q[7] = {0x0E,0x11,0x11,0x11,0x15,0x12,0x0D};
    static const uint8_t g_R[7] = {0x1E,0x11,0x11,0x1E,0x14,0x12,0x11};
    static const uint8_t g_S[7] = {0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E};
    static const uint8_t g_T[7] = {0x1F,0x04,0x04,0x04,0x04,0x04,0x04};
    static const uint8_t g_U[7] = {0x11,0x11,0x11,0x11,0x11,0x11,0x0E};
    static const uint8_t g_V[7] = {0x11,0x11,0x11,0x11,0x11,0x0A,0x04};
    static const uint8_t g_W[7] = {0x11,0x11,0x11,0x15,0x15,0x1B,0x11};
    static const uint8_t g_X[7] = {0x11,0x11,0x0A,0x04,0x0A,0x11,0x11};
    static const uint8_t g_Y[7] = {0x11,0x11,0x0A,0x04,0x04,0x04,0x04};
    static const uint8_t g_Z[7] = {0x1F,0x01,0x02,0x04,0x08,0x10,0x1F};

    static const uint8_t g_0[7] = {0x0E,0x13,0x15,0x15,0x19,0x11,0x0E};
    static const uint8_t g_1[7] = {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E};
    static const uint8_t g_2[7] = {0x0E,0x11,0x01,0x06,0x08,0x10,0x1F};
    static const uint8_t g_3[7] = {0x1E,0x01,0x01,0x0E,0x01,0x01,0x1E};
    static const uint8_t g_4[7] = {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02};
    static const uint8_t g_5[7] = {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E};
    static const uint8_t g_6[7] = {0x0E,0x10,0x10,0x1E,0x11,0x11,0x0E};
    static const uint8_t g_7[7] = {0x1F,0x01,0x02,0x04,0x08,0x08,0x08};
    static const uint8_t g_8[7] = {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E};
    static const uint8_t g_9[7] = {0x0E,0x11,0x11,0x0F,0x01,0x01,0x0E};

    static const uint8_t g_DASH[7]  = {0x00,0x00,0x00,0x1F,0x00,0x00,0x00};
    static const uint8_t g_DOT[7]   = {0x00,0x00,0x00,0x00,0x00,0x0C,0x0C};
    static const uint8_t g_COLON[7] = {0x00,0x0C,0x0C,0x00,0x0C,0x0C,0x00};
    static const uint8_t g_BANG[7]  = {0x04,0x04,0x04,0x04,0x04,0x00,0x04};
    static const uint8_t g_SLASH[7] = {0x01,0x02,0x02,0x04,0x08,0x08,0x10};
    static const uint8_t g_BSLSH[7] = {0x10,0x08,0x08,0x04,0x02,0x02,0x01};
    static const uint8_t g_LQUO[7]  = {0x02,0x04,0x08,0x10,0x08,0x04,0x02};
    static const uint8_t g_RQUO[7]  = {0x08,0x04,0x02,0x01,0x02,0x04,0x08};
    static const uint8_t g_LBRK[7]  = {0x1E,0x10,0x10,0x10,0x10,0x10,0x1E};
    static const uint8_t g_RBRK[7]  = {0x0F,0x01,0x01,0x01,0x01,0x01,0x0F};
    static const uint8_t g_SPACE[7] = {0x00,0x00,0x00,0x00,0x00,0x00,0x00};

    if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    switch (c) {
        case 'A': return g_A; case 'B': return g_B; case 'C': return g_C;
        case 'D': return g_D; case 'E': return g_E; case 'F': return g_F;
        case 'G': return g_G; case 'H': return g_H; case 'I': return g_I;
        case 'J': return g_J; case 'K': return g_K; case 'L': return g_L;
        case 'M': return g_M; case 'N': return g_N; case 'O': return g_O;
        case 'P': return g_P; case 'Q': return g_Q; case 'R': return g_R;
        case 'S': return g_S; case 'T': return g_T; case 'U': return g_U;
        case 'V': return g_V; case 'W': return g_W; case 'X': return g_X;
        case 'Y': return g_Y; case 'Z': return g_Z;
        case '0': return g_0; case '1': return g_1; case '2': return g_2;
        case '3': return g_3; case '4': return g_4; case '5': return g_5;
        case '6': return g_6; case '7': return g_7; case '8': return g_8;
        case '9': return g_9;
        case '-': return g_DASH; case '.': return g_DOT; case ':': return g_COLON;
        case '!': return g_BANG; case '/': return g_SLASH; case '\\': return g_BSLSH;
        case '<': return g_LQUO; case '>': return g_RQUO;
        case '[': return g_LBRK; case ']': return g_RBRK;
        default:  return g_SPACE;
    }
}

void draw_rect(uint32_t *fb, float x, float y, float w, float h, uint32_t color) {
    int x0 = (int)floorf(x);
    int y0 = (int)floorf(y);
    int x1 = (int)ceilf(x + w);
    int y1 = (int)ceilf(y + h);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > SCR_W) x1 = SCR_W;
    if (y1 > SCR_H) y1 = SCR_H;
    for (int yy = y0; yy < y1; ++yy) {
        uint32_t *row = fb + (size_t)yy * (size_t)SCR_W;
        for (int xx = x0; xx < x1; ++xx) row[xx] = color;
    }
}

float measure_text(const char *txt, int scale, int spacing) {
    size_t len = strlen(txt);
    if (len == 0) return 0.0f;
    return (float)(len * (5 + spacing) * scale - spacing * scale);
}

void draw_text_centered(uint32_t *fb, const char *txt, float cy, int scale, int spacing, uint32_t color) {
    float w = measure_text(txt, scale, spacing);
    float start_x = (VITA_W - w) * 0.5f;
    int advance = (5 + spacing) * scale;

    for (size_t i = 0; txt[i] != '\0'; i++) {
        const uint8_t *g = glyph_5x7(txt[i]);
        float gx = start_x + (float)((int)i * advance);
        for (int row = 0; row < 7; row++) {
            for (int col = 0; col < 5; col++) {
                if (g[row] & (1u << (4 - col))) {
                    draw_rect(fb,
                        gx + (float)(col * scale),
                        cy + (float)(row * scale),
                        (float)scale,
                        (float)scale,
                        color);
                }
            }
        }
    }
}

void draw_rule_centered(uint32_t *fb, float y, float half_w, float h, uint32_t color) {
    draw_rect(fb, VITA_W * 0.5f - half_w, y, half_w * 2.0f, h, color);
}

// Small pixel Christmas tree: four green tiers, trunk, gold star, red baubles.
void draw_tree(uint32_t *fb, float cx, float top, float scale) {
    const float tier_h = 12.0f * scale;
    for (int t = 0; t < 4; ++t) {
        float half_w = (14.0f + 9.0f * (float)t) * scale;
        float y = top + (float)t * (tier_h - 1.0f * scale);
        for (int row = 0; row < (int)tier_h; ++row) {
            float row_half = half_w * ((float)(row + 1) / tier_h);
            draw_rect(fb, cx - row_half, y + (float)row,
                      row_half * 2.0f, 1.0f,
                      (row & 1) ? COL_TREE_LIGHT : COL_TREE_DARK);
        }
        draw_rect(fb, cx - 2.0f * scale, y + 4.0f * scale, 4.0f * scale, 4.0f * scale, COL_XMAS_RED);
        draw_rect(fb, cx + half_w * 0.35f, y + 6.0f * scale, 3.0f * scale, 3.0f * scale, COL_XMAS_GOLD);
    }
    float base_y = top + 4.0f * (tier_h - 1.0f * scale);
    draw_rect(fb, cx - 3.0f * scale, base_y, 6.0f * scale, 9.0f * scale, COL_TRUNK);
    draw_rect(fb, cx - 3.0f * scale, top - 8.0f * scale, 6.0f * scale, 6.0f * scale, COL_XMAS_GOLD);
    draw_rect(fb, cx - 1.0f * scale, top - 12.0f * scale, 2.0f * scale, 4.0f * scale, COL_XMAS_GOLD);
}

// Deterministic falling snow: flakes wrap vertically and drift sideways.
void draw_snow(uint32_t *fb, float t) {
    const int flakes = 90;
    for (int i = 0; i < flakes; ++i) {
        uint32_t h = (uint32_t)i * 2654435761u + 0x9E3779B9u;
        float x0 = (float)(h & 0xFFFFu) / 65535.0f;
        float y0 = (float)((h >> 16) & 0xFFFFu) / 65535.0f;
        float speed = 28.0f + (float)((h >> 8) & 0x3Fu);
        float phase = (float)((h >> 3) & 0xFFu) * 0.09f;
        float drift = 8.0f + (float)((h >> 20) & 0x1Fu);
        float size = ((i % 5) == 0) ? 4.0f : 2.0f;
        float span = VITA_H + 24.0f;
        float y = fmodf(y0 * span + t * speed, span) - 12.0f;
        float x = 14.0f + x0 * (VITA_W - 28.0f) + sinf(t * 1.3f + phase) * drift;
        uint32_t col = ((i & 1) == 0) ? COL_SNOW : COL_SNOW_DIM;
        draw_rect(fb, x, y, size, size, col);
        if (size > 3.0f) {
            draw_rect(fb, x - 2.0f, y + 1.0f, 8.0f, 2.0f, col);
            draw_rect(fb, x + 1.0f, y - 2.0f, 2.0f, 8.0f, col);
        }
    }
}

uint32_t color_hsv(float h, float s, float v) {
    float r = 0.0f, g = 0.0f, b = 0.0f;
    int i = (int)floorf(h * 6.0f);
    float f = h * 6.0f - (float)i;
    float p = v * (1.0f - s);
    float q = v * (1.0f - f * s);
    float t = v * (1.0f - (1.0f - f) * s);
    switch (i % 6) {
        case 0: r = v; g = t; b = p; break;
        case 1: r = q; g = v; b = p; break;
        case 2: r = p; g = v; b = t; break;
        case 3: r = p; g = q; b = v; break;
        case 4: r = t; g = p; b = v; break;
        case 5: r = v; g = p; b = q; break;
        default: break;
    }
    return rgba((uint8_t)(r * 255.0f), (uint8_t)(g * 255.0f), (uint8_t)(b * 255.0f), 255);
}

void draw_moving_gradient_border(uint32_t *fb, float t) {
    const float thickness = BORDER_THICKNESS;
    const int segments_x = 48;
    const int segments_y = 28;
    const float speed = 0.8f;

    float step_x = VITA_W / (float)segments_x;
    for (int i = 0; i < segments_x; i++) {
        float pct = (float)i / (float)segments_x;
        float h = fmodf(pct + t * speed, 1.0f);
        uint32_t col = color_hsv(h, 0.95f, 1.0f);
        draw_rect(fb, (float)i * step_x, 0.0f, step_x + 1.0f, thickness, col);
    }

    float step_y = VITA_H / (float)segments_y;
    for (int i = 0; i < segments_y; i++) {
        float pct = (float)i / (float)segments_y;
        float h = fmodf(0.25f + pct + t * speed, 1.0f);
        uint32_t col = color_hsv(h, 0.95f, 1.0f);
        draw_rect(fb, VITA_W - thickness, (float)i * step_y, thickness, step_y + 1.0f, col);
    }

    for (int i = 0; i < segments_x; i++) {
        float pct = (float)i / (float)segments_x;
        float h = fmodf(0.50f + (1.0f - pct) + t * speed, 1.0f);
        uint32_t col = color_hsv(h, 0.95f, 1.0f);
        draw_rect(fb, (float)i * step_x, VITA_H - thickness, step_x + 1.0f, thickness, col);
    }

    for (int i = 0; i < segments_y; i++) {
        float pct = (float)i / (float)segments_y;
        float h = fmodf(0.75f + (1.0f - pct) + t * speed, 1.0f);
        uint32_t col = color_hsv(h, 0.95f, 1.0f);
        draw_rect(fb, 0.0f, (float)i * step_y, thickness, step_y + 1.0f, col);
    }
}

void draw_rasterkid_banner(uint32_t *fb, float t) {
    float bob = sinf(t * 2.4f) * 3.0f;
    draw_text_centered(fb, "===[ R A S T E R K I D ]===", 60.0f + bob, 4, 2, COL_LIME);
    draw_text_centered(fb, "\\  / R . A . S . T . E . R . K . I . D \\  /", 108.0f + bob, 2, 2, COL_CYAN_GLOW);
}

void draw_scanlines(uint32_t *fb) {
    // COL_SCANLINE is black at alpha 0x38: darken every 4th row by 199/255.
    for (int y = 0; y < SCR_H; y += 4) {
        uint32_t *row = fb + (size_t)y * (size_t)SCR_W;
        for (int x = 0; x < SCR_W; ++x) {
            const uint32_t v = row[x];
            const uint32_t r = ((v & 0x000000FFu) * 199u) / 255u;
            const uint32_t g = (((v >> 8) & 0xFFu) * 199u) / 255u;
            const uint32_t b = (((v >> 16) & 0xFFu) * 199u) / 255u;
            row[x] = 0xFF000000u | (b << 16) | (g << 8) | r;
        }
    }
}

void draw_page_main(uint32_t *fb, const CracktroConfig *cfg, float t) {
    draw_rasterkid_banner(fb, t);
    draw_tree(fb, 62.0f, 350.0f, 1.15f);
    draw_tree(fb, 898.0f, 350.0f, 1.15f);

    draw_rule_centered(fb, 164.0f, 270.0f, 3.0f, COL_XMAS_GOLD);
    draw_text_centered(fb, cfg->presents_line1 ? cfg->presents_line1 : "Proudly Presents:", 180.0f, 3, 1, COL_XMAS_GOLD);
    draw_text_centered(fb, cfg->presents_line2 ? cfg->presents_line2 : "Age of Empires 2: The Conquerors", 220.0f, 3, 1, COL_XMAS_RED);
    draw_text_centered(fb, cfg->presents_line3 ? cfg->presents_line3 : "PS Vita Port", 260.0f, 3, 1, COL_WHITE_SOFT);
    draw_rule_centered(fb, 296.0f, 270.0f, 3.0f, COL_XMAS_GREEN);

    draw_text_centered(fb, cfg->badge_text ? cfg->badge_text : "< RasterKid >", 332.0f, 3, 1, COL_XMAS_GREEN);
    draw_text_centered(fb, "*** MERRY CHRISTMAS! ***", 372.0f, 2, 1, COL_XMAS_GOLD);

    if (cfg->substack_url && cfg->substack_url[0] != '\0') {
        draw_text_centered(fb, cfg->substack_url, 412.0f, 2, 1, COL_SNOW_DIM);
    }
}

void draw_page_credits(uint32_t *fb, const CracktroConfig *cfg, float t) {
    (void)cfg;
    draw_rasterkid_banner(fb, t);

    draw_rule_centered(fb, 174.0f, 270.0f, 3.0f, COL_XMAS_GOLD);
    draw_text_centered(fb, "Credits for this Conquerors Port:", 190.0f, 3, 1, COL_XMAS_GOLD);
    draw_rule_centered(fb, 226.0f, 270.0f, 3.0f, COL_XMAS_GREEN);

    draw_text_centered(fb, "Wrapper & Controls by RasterKid", 274.0f, 3, 1, COL_XMAS_RED);
    draw_text_centered(fb, "winx86 / D2Vita Runtime on PS Vita", 314.0f, 3, 1, COL_WHITE_SOFT);
    draw_text_centered(fb, "DATA DRS + LANGUAGE.DLL", 354.0f, 3, 1, COL_WHITE_SOFT);

    draw_text_centered(fb, "MERRY XMAS  -  AGE2_X1.EXE READY!", 420.0f, 3, 1, COL_XMAS_GREEN);
}

void draw_page_greetings(uint32_t *fb, float t) {
    draw_rasterkid_banner(fb, t);

    draw_text_centered(fb, "Greetings to all our Friends in:", 182.0f, 3, 1, COL_XMAS_GOLD);
    draw_rule_centered(fb, 218.0f, 275.0f, 3.0f, COL_XMAS_GREEN);

    draw_text_centered(fb, "- VITA SCENE - GHIDRA - WINX86 - RTS -", 268.0f, 3, 1, COL_XMAS_RED);
    draw_text_centered(fb, "- - RETRO DEVS - -", 312.0f, 3, 1, COL_WHITE_SOFT);

    draw_text_centered(fb, "Merry Christmas and Happy New Year!", 372.0f, 3, 1, COL_XMAS_GOLD);
}

uint32_t *alloc_fb(SceUID *uid, uint32_t *out_size) {
    uint32_t sz = (uint32_t)((SCR_W * SCR_H * 4 + 0x3FFFF) & ~0x3FFFFu);
    *uid = sceKernelAllocMemBlock("d2vita_cracktro_fb",
                                  SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, sz, nullptr);
    if (*uid < 0) {
        sz = (uint32_t)((SCR_W * SCR_H * 4 + 0xFFFFF) & ~0xFFFFFu);
        *uid = sceKernelAllocMemBlock("d2vita_cracktro_fb",
                                      SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, sz, nullptr);
    }
    if (*uid < 0) return nullptr;
    void *base = nullptr;
    if (sceKernelGetMemBlockBase(*uid, &base) < 0) {
        sceKernelFreeMemBlock(*uid);
        *uid = -1;
        return nullptr;
    }
    *out_size = sz;
    return (uint32_t *)base;
}

void present_fb(uint32_t *fb) {
    SceDisplayFrameBuf sfb;
    memset(&sfb, 0, sizeof sfb);
    sfb.size = sizeof sfb;
    sfb.base = fb;
    sfb.pitch = (unsigned)SCR_W;
    sfb.pixelformat = SCE_DISPLAY_PIXELFORMAT_A8B8G8R8;
    sfb.width = (unsigned)SCR_W;
    sfb.height = (unsigned)SCR_H;
    sceDisplaySetFrameBuf(&sfb, SCE_DISPLAY_SETBUF_NEXTFRAME);
}

} // namespace

void rasterkid_cracktro_run(const CracktroConfig *cfg) {
    CracktroConfig def = {
        "RASTERKID",
        "Proudly Presents:",
        "Age of Empires 2: The Conquerors",
        "PS Vita Port",
        "< RasterKid >",
        "RasterKid.substack.com",
        8.0f
    };
    const CracktroConfig *c = cfg ? cfg : &def;
    // 8 s per page = 24 s for 3 pages, so the full 8-bar track plays through
    // and the drum entry (bar 3) is heard on the first page.
    float page_dur = (c->page_seconds > 1.0f) ? c->page_seconds : 8.0f;

    SceUID uid[2] = {-1, -1};
    uint32_t fb_size[2] = {0, 0};
    uint32_t *fb_base[2] = {nullptr, nullptr};
    fb_base[0] = alloc_fb(&uid[0], &fb_size[0]);
    if (!fb_base[0]) {
        // No memory for a framebuffer: skip the intro, boot continues.
        return;
    }
    fb_base[1] = alloc_fb(&uid[1], &fb_size[1]);
    int nfb = fb_base[1] ? 2 : 1;

    // Built-in arpeggio track; D2_CRACKTRO_MUSIC=0 mutes it.
    const char *cm = getenv("D2_CRACKTRO_MUSIC");
    const bool music_off = cm && (!*cm || !strcmp(cm, "0") || !strcasecmp(cm, "off") ||
                                 !strcasecmp(cm, "non") || !strcasecmp(cm, "false"));
    if (!music_off) rasterkid_music_start();

    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG);

    uint64_t t0 = sceKernelGetProcessTimeWide();
    uint32_t prev_buttons = 0;
    {   // Seed with buttons already held (e.g. from launching the app) so a
        // residual press never kills the intro before it is seen.
        SceCtrlData seed;
        memset(&seed, 0, sizeof seed);
        if (sceCtrlPeekBufferPositive(0, &seed, 1) >= 1) prev_buttons = seed.buttons;
    }

    int cur = 0;
    int page = 0;
    uint64_t page_start = t0;   // each page gets its own full page_dur
    while (1) {
        uint64_t now = sceKernelGetProcessTimeWide();
        float elapsed = (float)(now - t0) / 1000000.0f;
        float page_elapsed = (float)(now - page_start) / 1000000.0f;

        SceCtrlData pad;
        memset(&pad, 0, sizeof(pad));
        sceCtrlPeekBufferPositive(0, &pad, 1);
        uint32_t pressed = pad.buttons & ~prev_buttons;
        prev_buttons = pad.buttons;

        // Kill switch: X or START ends the intro at once.
        if (pressed & (SCE_CTRL_CROSS | SCE_CTRL_START)) {
            break;
        }
        if (pressed & SCE_CTRL_CIRCLE) {
            page = (page >= 2) ? 0 : (page + 1);
            page_start = now;
            page_elapsed = 0.0f;
        } else if (page_elapsed >= page_dur) {
            page++;
            if (page >= 3) {
                break;
            }
            page_start = now;
            page_elapsed = 0.0f;
        }

        uint32_t *fb = fb_base[cur];
        for (size_t i = 0; i < (size_t)SCR_W * (size_t)SCR_H; ++i) fb[i] = COL_BG_NAVY;

        draw_moving_gradient_border(fb, elapsed);

        if (page == 0) {
            draw_page_main(fb, c, elapsed);
        } else if (page == 1) {
            draw_page_credits(fb, c, elapsed);
        } else {
            draw_page_greetings(fb, elapsed);
        }

        draw_snow(fb, elapsed);

        const char *footer = (page >= 2)
            ? "X / START: Launch Game   O: Restart Intro"
            : "X / START: Launch Game   O: Next Page";
        draw_text_centered(fb, footer, 502.0f, 2, 1, COL_XMAS_GOLD);
        draw_scanlines(fb);

        present_fb(fb);
        sceDisplayWaitVblankStart();
        cur = (cur + 1) % nfb;
    }

    // Kill switch engaged (or intro finished): stop and release the music,
    // blank scanout, then zero and free every cracktro framebuffer so the
    // game boots with no memory and no audio port left behind.
    rasterkid_music_stop();
    sceDisplaySetFrameBuf(nullptr, SCE_DISPLAY_SETBUF_NEXTFRAME);
    sceDisplayWaitVblankStart();
    for (int i = 0; i < nfb; ++i) {
        if (!fb_base[i]) continue;
        memset(fb_base[i], 0, fb_size[i]);
        sceKernelFreeMemBlock(uid[i]);
        fb_base[i] = nullptr;
        uid[i] = -1;
        fb_size[i] = 0;
    }
}

#else

void rasterkid_cracktro_run(const CracktroConfig *cfg) {
    (void)cfg;
}

#endif
