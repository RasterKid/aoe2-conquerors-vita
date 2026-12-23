// Host harness for the Indeo 3 decoder: decodes a real AOE AVI off-console and
// dumps PNGs. This is the evidence that the port produces a picture, not noise.
#include "runtime/indeo3.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <vector>
#include <string>

using namespace d2rt;

static uint32_t rl32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

// ---- minimal PNG writer (stored deflate: no zlib dependency) ---------------
static uint32_t crc_tab[256];
static void crc_init() {
    for (uint32_t n = 0; n < 256; n++) {
        uint32_t c = n;
        for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        crc_tab[n] = c;
    }
}
static uint32_t crc32_buf(const uint8_t* b, size_t n) {
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) c = crc_tab[(c ^ b[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}
static void be32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back((uint8_t)(x >> 24)); v.push_back((uint8_t)(x >> 16));
    v.push_back((uint8_t)(x >> 8));  v.push_back((uint8_t)x);
}
static void png_chunk(FILE* f, const char* type, const std::vector<uint8_t>& data) {
    std::vector<uint8_t> b;
    be32(b, (uint32_t)data.size());
    const uint8_t* t = (const uint8_t*)type;
    b.insert(b.end(), t, t + 4);
    b.insert(b.end(), data.begin(), data.end());
    uint32_t crc = crc32_buf(b.data() + 4, b.size() - 4);
    b.push_back((uint8_t)(crc >> 24)); b.push_back((uint8_t)(crc >> 16));
    b.push_back((uint8_t)(crc >> 8));  b.push_back((uint8_t)crc);
    fwrite(b.data(), 1, b.size(), f);
}
static bool write_png(const char* path, int w, int h, const std::vector<uint8_t>& rgb) {
    FILE* f = fopen(path, "wb");
    if (!f) return false;
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    fwrite(sig, 1, 8, f);

    std::vector<uint8_t> ihdr;
    be32(ihdr, (uint32_t)w); be32(ihdr, (uint32_t)h);
    ihdr.push_back(8);   // bit depth
    ihdr.push_back(2);   // colour type RGB
    ihdr.push_back(0); ihdr.push_back(0); ihdr.push_back(0);
    png_chunk(f, "IHDR", ihdr);

    // raw scanlines with filter byte 0
    std::vector<uint8_t> raw;
    raw.reserve((size_t)(w * 3 + 1) * h);
    for (int y = 0; y < h; y++) {
        raw.push_back(0);
        raw.insert(raw.end(), rgb.begin() + (size_t)y * w * 3, rgb.begin() + (size_t)(y + 1) * w * 3);
    }

    std::vector<uint8_t> z;
    z.push_back(0x78); z.push_back(0x01);
    size_t pos = 0;
    while (pos < raw.size()) {
        const size_t n = std::min<size_t>(65535, raw.size() - pos);
        const bool last = (pos + n >= raw.size());
        z.push_back(last ? 0x01 : 0x00);
        z.push_back((uint8_t)(n & 0xFF)); z.push_back((uint8_t)(n >> 8));
        z.push_back((uint8_t)(~n & 0xFF)); z.push_back((uint8_t)((~n >> 8) & 0xFF));
        z.insert(z.end(), raw.begin() + pos, raw.begin() + pos + n);
        pos += n;
    }
    uint32_t a = 1, b2 = 0;
    for (size_t i = 0; i < raw.size(); i++) { a = (a + raw[i]) % 65521; b2 = (b2 + a) % 65521; }
    be32(z, (b2 << 16) | a);
    png_chunk(f, "IDAT", z);
    png_chunk(f, "IEND", std::vector<uint8_t>());
    fclose(f);
    return true;
}

// Indeo stores 0..127; output_plane already scaled to 0..254. Chroma centre 128.
static void yuv410_to_rgb(const Indeo3Decoder* d, std::vector<uint8_t>& out) {
    const int w = indeo3_width(const_cast<Indeo3Decoder*>(d));
    const int h = indeo3_height(const_cast<Indeo3Decoder*>(d));
    const uint8_t* Y = indeo3_y(const_cast<Indeo3Decoder*>(d));
    const uint8_t* U = indeo3_u(const_cast<Indeo3Decoder*>(d));
    const uint8_t* V = indeo3_v(const_cast<Indeo3Decoder*>(d));
    const int ys = indeo3_y_stride(const_cast<Indeo3Decoder*>(d));
    const int cs = indeo3_c_stride(const_cast<Indeo3Decoder*>(d));
    out.assign((size_t)w * h * 3, 0);
    for (int y = 0; y < h; y++) {
        const uint8_t* yr = Y + (size_t)y * ys;
        const uint8_t* ur = U + (size_t)(y >> 2) * cs;
        const uint8_t* vr = V + (size_t)(y >> 2) * cs;
        for (int x = 0; x < w; x++) {
            const int c = x >> 2;
            const int yy = yr[x];
            const int u = (int)ur[c] - 128;
            const int v = (int)vr[c] - 128;
            int r = yy + (int)(1.402f * v);
            int g = yy - (int)(0.344136f * u + 0.714136f * v);
            int b = yy + (int)(1.772f * u);
            r = r < 0 ? 0 : (r > 255 ? 255 : r);
            g = g < 0 ? 0 : (g > 255 ? 255 : g);
            b = b < 0 ? 0 : (b > 255 ? 255 : b);
            const size_t o = ((size_t)y * w + x) * 3;
            out[o + 0] = (uint8_t)r; out[o + 1] = (uint8_t)g; out[o + 2] = (uint8_t)b;
        }
    }
}

int main(int argc, char** argv) {
    if (argc < 2) { std::printf("usage: %s file.avi [pngdir]\n", argv[0]); return 2; }
    crc_init();

    FILE* f = fopen(argv[1], "rb");
    if (!f) { std::printf("cannot open %s\n", argv[1]); return 2; }
    fseek(f, 0, SEEK_END);
    const long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    std::vector<uint8_t> buf((size_t)sz);
    if (fread(buf.data(), 1, buf.size(), f) != buf.size()) { std::printf("read error\n"); return 2; }
    fclose(f);

    if (memcmp(buf.data(), "RIFF", 4) || memcmp(buf.data() + 8, "AVI ", 4)) {
        std::printf("not a RIFF/AVI file\n"); return 2;
    }

    // video stream dimensions/compression from the BITMAPINFOHEADER
    int vw = 0, vh = 0; uint32_t fourcc = 0;
    for (size_t i = 0; i + 16 < buf.size(); i++) {
        if (!memcmp(&buf[i], "strf", 4)) {
            const uint32_t cs = rl32(&buf[i + 4]);
            if (cs >= 40) {
                vw = (int)rl32(&buf[i + 8 + 4]);
                vh = (int)rl32(&buf[i + 8 + 8]);
                fourcc = rl32(&buf[i + 8 + 16]);
                break;
            }
        }
    }
    std::printf("video: %dx%d fourcc=%c%c%c%c\n", vw, vh,
                (char)(fourcc & 0xFF), (char)((fourcc >> 8) & 0xFF),
                (char)((fourcc >> 16) & 0xFF), (char)((fourcc >> 24) & 0xFF));

    // movi
    size_t mstart = 0, mend = 0;
    for (size_t i = 12; i + 12 < buf.size(); i++) {
        if (!memcmp(&buf[i], "LIST", 4) && !memcmp(&buf[i + 8], "movi", 4)) {
            const uint32_t ls = rl32(&buf[i + 4]);
            mstart = i + 12; mend = i + 8 + ls; break;
        }
    }
    if (!mstart) { std::printf("no movi\n"); return 2; }

    Indeo3Decoder* dec = indeo3_create(vw, vh);
    if (!dec) { std::printf("decoder init failed\n"); return 2; }

    int frames = 0, errors = 0, pictures = 0;
    uint32_t prev_sum = 0; int distinct = 0;
    size_t p = mstart;
    const char* pngdir = argc > 2 ? argv[2] : nullptr;
    while (p + 8 <= mend) {
        const uint32_t csz = rl32(&buf[p + 4]);
        const bool video = !memcmp(&buf[p], "00db", 4) || !memcmp(&buf[p], "00dc", 4);
        if (video) {
            const uint8_t* d = &buf[p + 8];
            const bool got = indeo3_decode(dec, d, csz);
            uint64_t sum = 0; int mn = 255, mx = 0;
            if (got) {
                const uint8_t* Y = indeo3_y(dec);
                const int ys = indeo3_y_stride(dec);
                for (int y = 0; y < vh; y++)
                    for (int x = 0; x < vw; x++) {
                        const int v = Y[(size_t)y * ys + x];
                        sum += (uint64_t)v; if (v < mn) mn = v; if (v > mx) mx = v;
                    }
                pictures++;
                if ((uint32_t)sum != prev_sum) distinct++;
                prev_sum = (uint32_t)sum;
                if (pngdir && (frames == 0 || frames == 30 || frames == 60)) {
                    std::vector<uint8_t> rgb; yuv410_to_rgb(dec, rgb);
                    char path[512];
                    std::snprintf(path, sizeof path, "%s/frame%02d.png", pngdir, frames);
                    if (write_png(path, vw, vh, rgb)) std::printf("  wrote %s\n", path);
                }
            } else {
                errors++;
            }
            std::printf("frame %2d size=%5u -> %s  Y[%3d..%3d] sum=%llu\n",
                        frames, csz, got ? "picture" : "NO PICTURE", mn, mx,
                        (unsigned long long)sum);
            frames++;
        }
        p += 8 + csz + (csz & 1);
    }

    std::printf("---- %d video frames, %d pictures, %d without, %d distinct Y sums\n",
                frames, pictures, errors, distinct);
    indeo3_destroy(dec);
    return errors == 0 ? 0 : 1;
}
