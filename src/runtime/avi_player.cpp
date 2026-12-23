// src/runtime/avi_player.cpp -- see avi_player.h.
//
// Container: AVI 1.0 (RIFF). The frame index is built by walking the 'movi'
// list once instead of trusting 'idx1': the spec's offset base differs
// between muxers (relative to the 'movi' fourcc or to the list payload), and
// walking cannot get that wrong. 61 frames of index for a logo is free.
//
// Video: Indeo 3 (IV31/IV32) via indeo3.cpp -- the only codec these files use.
// Audio: parsed and reported, but NOT played. Every AVI in this install has
// exactly one stream ('vids'), so there is nothing to mix; and opening a
// second sceAudioOut port next to the game's mixer is the one thing this
// module must not do. If a file ever does carry PCM, the log says so instead
// of silently dropping it.
#include "runtime/avi_player.h"

#include "runtime/indeo3.h"
#include "runtime/guest_scratch.h"   // wx86_scratch_alloc: the pseudo HWND
#include "runtime/path_cache.h"      // host_path: the same resolution the guest uses
#include "platform/vita_present.h"   // d2vita_present / d2vita_progress / d2vita_now_ms

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace d2rt {
namespace {

// ---- AVI container ---------------------------------------------------------
struct AviFile {
    FILE*    f = nullptr;
    int      w = 0, h = 0;
    uint32_t frame_us = 33333;      // avih.dwMicroSecPerFrame
    uint32_t frame_ms = 33;
    std::vector<uint32_t> off, len; // video chunk payloads, in file order
    bool     audio_stream = false;
    uint32_t audio_rate = 0, audio_ch = 0, audio_bits = 0, audio_tag = 0;
    uint32_t bitcount = 0, comp = 0;   // strf: biBitCount, biCompression
    char     fourcc[5] = {0, 0, 0, 0, 0};
};

struct Player {
    AviFile  avi;
    Indeo3Decoder* dec = nullptr;
    bool     rgb = false;           // uncompressed BI_RGB frames: no decoder
    std::vector<uint8_t> pkt;       // one compressed frame
    std::vector<uint8_t> bgra;      // presented image
    uint32_t hwnd = 0;              // pseudo MCI window (guest scratch)
    uint32_t notify_proc = 0;
    std::string pending;            // guest path from MCIWndCreateA
    bool     open = false;
    bool     playing = false;
    bool     ended = false;
    // Playback reached the last frame and no PLAYFROM has happened since. Kept
    // apart from `playing` (a stop/pause also clears that one) so the MCI mode
    // poll can answer "stopped" for the rest of the window's life, including
    // after an explicit stop: 0x46a must never go back to "playing" on its own.
    bool     finished = false;
    uint32_t from_ms = 0;
    uint32_t next_frame = 0;
    uint32_t elapsed_ms = 0;
    uint64_t start_ms = 0;
    bool     have_start = false;
};
Player g;

uint32_t rl16(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8); }
uint32_t rl32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
bool rd(FILE* f, long off, void* dst, size_t n) {
    return std::fseek(f, off, SEEK_SET) == 0 && std::fread(dst, 1, n, f) == n;
}
bool id_is(const uint8_t* p, const char* s) { return std::memcmp(p, s, 4) == 0; }

void parse_strl(FILE* f, long start, long end, AviFile& a) {
    uint8_t h[8], buf[64], form[4];
    long p = start;
    char stream[5] = {0, 0, 0, 0, 0};
    uint32_t scale = 0, rate = 0;
    while (p + 8 <= end) {
        if (!rd(f, p, h, 8)) return;
        const uint32_t sz = rl32(h + 4);
        if (id_is(h, "strh") && sz >= 40 && rd(f, p + 8, buf, 40)) {
            std::memcpy(stream, buf, 4);
            scale = rl32(buf + 20);
            rate  = rl32(buf + 24);
            if (scale && rate && scale != rate) { /* keep avih's timing */ }
        } else if (id_is(h, "strf") && sz >= 16 && rd(f, p + 8, buf, sz > 64 ? 64 : sz)) {
            if (std::memcmp(stream, "vids", 4) == 0) {
                a.w = (int)rl32(buf + 4);
                a.h = (int)rl32(buf + 8);
                const uint32_t comp = rl32(buf + 16);
                a.comp = comp;
                a.bitcount = rl16(buf + 14);
                for (int i = 0; i < 4; i++) a.fourcc[i] = (char)((comp >> (8 * i)) & 0xFF);
            } else if (std::memcmp(stream, "auds", 4) == 0) {
                a.audio_stream = true;
                a.audio_tag  = rl16(buf + 0);
                a.audio_ch   = rl16(buf + 2);
                a.audio_rate = rl32(buf + 4);
                a.audio_bits = sz >= 16 ? rl16(buf + 14) : 0;
            }
        }
        p += 8 + (long)sz + (sz & 1);
    }
}

void parse_hdrl(FILE* f, long start, long end, AviFile& a) {
    uint8_t h[8], form[4];
    uint8_t avih[40];
    long p = start;
    while (p + 8 <= end) {
        if (!rd(f, p, h, 8)) return;
        const uint32_t sz = rl32(h + 4);
        if (id_is(h, "avih") && sz >= 40 && rd(f, p + 8, avih, 40)) {
            const uint32_t us = rl32(avih + 0);
            if (us) { a.frame_us = us; a.frame_ms = (us + 500) / 1000; }
        } else if (id_is(h, "LIST") && sz > 4 && rd(f, p + 8, form, 4) &&
                   std::memcmp(form, "strl", 4) == 0) {
            parse_strl(f, p + 12, p + 8 + (long)sz, a);
        }
        p += 8 + (long)sz + (sz & 1);
    }
}

// Why the container was refused. One static string, filled at the failing
// check: the caller logs it word for word, so the next run says WHICH test
// failed instead of the one generic "RIFF/AVI attendu" for four different
// causes (absent file, foreign header, empty hdrl, no video chunk).
char g_why[112];
const char* why_set(const char* s) { std::snprintf(g_why, sizeof g_why, "%s", s); return g_why; }

// Chunk ids met while indexing, for the failure message. "no video chunk"
// cannot be told apart from a stream-numbered file ('01dc'), an audio-only
// file, or a walk that stops on chunk 1 without them (E).
struct MoviScan {
    char seen[24] = {0};
    unsigned chunks = 0;
    uint32_t other_stream = 0;
    void note(const uint8_t* ch) {
        if (chunks < 3) {
            char id[5] = { (char)ch[0], (char)ch[1], (char)ch[2], (char)ch[3], 0 };
            bool ok = true;
            for (int k = 0; k < 4; ++k) { const unsigned u = (unsigned char)id[k]; if (u < 0x20 || u > 0x7e) ok = false; }
            const size_t left = sizeof seen - std::strlen(seen) - 1;
            if (seen[0] && left > 1) std::strncat(seen, " ", left);
            std::strncat(seen, ok ? id : "????", sizeof seen - std::strlen(seen) - 1);
        }
        if (ch[2] == 'd' && (ch[3] == 'b' || ch[3] == 'c') && !(ch[0] == '0' && ch[1] == '0')) ++other_stream;
        ++chunks;
    }
};

// Walk one chunk list to its end and index the video chunks. LIST groups are
// entered (depth-limited): these intros wrap each frame in `LIST rec `, so a
// flat walk over 'movi' saw only "LIST LIST LIST" and indexed 0 frames.
void scan_movi(FILE* f, long start, long end, long fsz, AviFile& a, MoviScan& st, int depth) {
    uint8_t ch[8], form[4];
    long p = start;
    while (p + 8 <= end && p + 8 <= fsz) {
        if (!rd(f, p, ch, 8)) break;
        const uint32_t sz = rl32(ch + 4);
        if (id_is(ch, "LIST") && sz >= 4 && depth < 3 && rd(f, p + 8, form, 4)) {
            scan_movi(f, p + 12, p + 8 + (long)sz, fsz, a, st, depth + 1);
            p += 8 + (long)sz + (sz & 1);
            continue;
        }
        if (p + 8 + (long)sz > fsz) break;
        st.note(ch);
        if (ch[0] == '0' && ch[1] == '0' && ch[2] == 'd' && (ch[3] == 'b' || ch[3] == 'c')) {
            a.off.push_back((uint32_t)(p + 8));
            a.len.push_back(sz);
        } else if ((ch[3] == 'b' || ch[3] == 'c') && (ch[0] != '0' || ch[1] != '0')) {
            a.audio_stream = true;
        }
        p += 8 + (long)sz + (sz & 1);
    }
}

bool avi_open(const std::string& path, AviFile& a, const char** why) {
    a.f = std::fopen(path.c_str(), "rb");
    if (!a.f) { *why = why_set("fopen refuse (absent ou verrouille)"); return false; }
    uint8_t h[12] = {0};
    if (!rd(a.f, 0, h, 12) || !id_is(h, "RIFF") || !id_is(h + 8, "AVI ")) {
        char t[80];
        std::snprintf(t, sizeof t, "en-tete %02x%02x%02x%02x %02x%02x%02x%02x (RIFF/AVI attendu)",
                      h[0],h[1],h[2],h[3], h[4],h[5],h[6],h[7]);
        *why = why_set(t);
        std::fclose(a.f); a.f = nullptr; return false;
    }
    std::fseek(a.f, 0, SEEK_END);
    const long fsz = std::ftell(a.f);

    long movi_start = 0, movi_end = 0;
    uint8_t ch[8], form[4];
    long p = 12;
    while (p + 8 <= fsz) {
        if (!rd(a.f, p, ch, 8)) break;
        const uint32_t sz = rl32(ch + 4);
        if (id_is(ch, "LIST") && sz > 4 && rd(a.f, p + 8, form, 4)) {
            if (std::memcmp(form, "hdrl", 4) == 0)
                parse_hdrl(a.f, p + 12, p + 8 + (long)sz, a);
            else if (std::memcmp(form, "movi", 4) == 0) {
                movi_start = p + 12;                 // first chunk, after 'movi'
                movi_end = p + 8 + (long)sz;
            }
        }
        p += 8 + (long)sz + (sz & 1);
    }
    if (!a.w || !a.h || !movi_start) {
        char t[80];
        std::snprintf(t, sizeof t, "hdrl %dx%d, movi=%s (%ld o)", a.w, a.h,
                      movi_start ? "oui" : "absent", fsz);
        *why = why_set(t);
        std::fclose(a.f); a.f = nullptr; return false;
    }

    // Frame index: walk 'movi', ENTERING nested LIST groups (see scan_movi).
    MoviScan st;
    scan_movi(a.f, movi_start, movi_end, fsz, a, st, 0);
    if (a.off.empty()) {
        char t[112];
        std::snprintf(t, sizeof t, "aucune image video 00db/00dc (chunks movi: %s | %u vus, %u video autre flux)",
                      st.seen[0] ? st.seen : "aucun", st.chunks, (unsigned)st.other_stream);
        *why = why_set(t);
        return false;
    }
    return true;
}

void avi_close(AviFile& a) {
    if (a.f) std::fclose(a.f);
    a.f = nullptr;
    a.off.clear(); a.len.clear();
}

// ---- presentation ----------------------------------------------------------
// YUV410 -> BGRA (the byte order d2vita_present's 32bpp path expects).
// Chroma covers 4x4 luma samples, so the loop walks whole chroma blocks.
void convert_bgra(const AviFile& a, std::vector<uint8_t>& out) {
    const int w = a.w, h = a.h;
    const uint8_t* Y = indeo3_y(g.dec);
    const uint8_t* U = indeo3_u(g.dec);
    const uint8_t* V = indeo3_v(g.dec);
    const int ys = indeo3_y_stride(g.dec);
    const int cs = indeo3_c_stride(g.dec);
    out.assign((size_t)w * h * 4, 0);
    for (int cy = 0; cy < h; cy += 4) {
        for (int cx = 0; cx < w; cx += 4) {
            const int c = (cy >> 2) * cs + (cx >> 2);
            const int u = (int)U[c] - 128;
            const int v = (int)V[c] - 128;
            const int rv = (int)(1.402f * v);
            const int gv = (int)(0.344136f * u + 0.714136f * v);
            const int bv = (int)(1.772f * u);
            const int ymax = (cy + 4 < h) ? cy + 4 : h;
            const int xmax = (cx + 4 < w) ? cx + 4 : w;
            for (int y = cy; y < ymax; y++) {
                const uint8_t* yr = Y + (size_t)y * ys;
                uint8_t* d = &out[((size_t)y * w + cx) * 4];
                for (int x = cx; x < xmax; x++, d += 4) {
                    const int yy = yr[x];
                    int r = yy + rv, gg = yy - gv, b = yy + bv;
                    d[0] = (uint8_t)(b < 0 ? 0 : b > 255 ? 255 : b);
                    d[1] = (uint8_t)(gg < 0 ? 0 : gg > 255 ? 255 : gg);
                    d[2] = (uint8_t)(r < 0 ? 0 : r > 255 ? 255 : r);
                    d[3] = 255;
                }
            }
        }
    }
}

// Uncompressed BI_RGB frames (24 or 32 bpp). This is the path a re-encoded
// intro uses: the port has no Indeo 4 decoder, but any AVI converted to raw
// video plays here. Rows are bottom-up and padded to 4 bytes, as AVI stores
// them.
bool raw_present(uint32_t idx) {
    AviFile& a = g.avi;
    const uint32_t sz = a.len[idx];
    if (g.pkt.size() < sz) g.pkt.resize(sz);
    if (!rd(a.f, (long)a.off[idx], g.pkt.data(), sz)) return false;
    const int bytes = (int)(a.bitcount / 8);
    if (bytes != 3 && bytes != 4) return false;
    const size_t stride = ((size_t)a.w * (size_t)bytes + 3u) & ~(size_t)3u;
    if ((size_t)sz < stride * (size_t)a.h) return false;
    g.bgra.assign((size_t)a.w * (size_t)a.h * 4u, 0);
    for (int y = 0; y < a.h; ++y) {
        const uint8_t* src = g.pkt.data() + (size_t)(a.h - 1 - y) * stride;
        uint8_t* d = &g.bgra[(size_t)y * (size_t)a.w * 4u];
        for (int x = 0; x < a.w; ++x, d += 4) {
            d[0] = src[x * bytes + 0]; d[1] = src[x * bytes + 1];
            d[2] = src[x * bytes + 2]; d[3] = 255;
        }
    }
    d2vita_present(g.bgra.data(), a.w, a.h, 32, nullptr);
    return true;
}

bool decode_present(uint32_t idx) {
    if (g.rgb) return raw_present(idx);
    AviFile& a = g.avi;
    if (idx >= a.off.size()) return false;
    const uint32_t sz = a.len[idx];
    if (g.pkt.size() < sz) g.pkt.resize(sz);
    if (!rd(a.f, (long)a.off[idx], g.pkt.data(), sz)) return false;
    if (!indeo3_decode(g.dec, g.pkt.data(), sz)) return false;   // sync frame: keep the last picture
    convert_bgra(a, g.bgra);
    d2vita_present(g.bgra.data(), a.w, a.h, 32, nullptr);
    return true;
}

void progress(const char* fmt, ...) {
    char line[224];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    d2vita_progress(line);
}

std::string normalized(const char* guest_path) {
    std::string s = guest_path ? guest_path : "";
    for (char& c : s) if (c == '\\') c = '/';
    return s;
}

// True while we stand in for an intro we skipped (window open, zero frames).
bool g_empty_movie = false;
// A skipped movie still owes the guest ONE MM_MCINOTIFY. That message, not the
// once-a-second mode poll, is what releases the guest's wait (see avi_tick).
bool g_stub_notify = false;

void close_all() {
    avi_close(g.avi);
    if (g.dec) { indeo3_destroy(g.dec); g.dec = nullptr; }
    g_empty_movie = false;
    g_stub_notify = false;
    g.rgb = false;
    g.open = false;
    g.playing = false;
    g.have_start = false;
    g.ended = false;
    g.finished = false;
    g.pkt.clear();
    g.bgra.clear();
}

// MCI status MODE, as MCIWndGetModeString() reports it. EMPIRES finishes the
// intro only when it reads the literal "stopped" (0x54cdb8); "" means the
// window is closed and is a finish condition too (see 0x039caca0).
const char* mode_string() {
    if (!g.open) return "";
    return g.playing ? "playing" : "stopped";
}

// An intro that cannot be decoded must not block the game. D2_AVI_BYPASS=0
// restores the old behaviour (MCIWndCreateA returns 0). Default: hand back a
// real window whose movie is empty and already finished, so the guest's mode
// poll reads "stopped" at once and the sequencer moves to the next screen.
uint32_t ensure_hwnd();            // defined below; open_empty() uses it
bool avi_bypass_on() {
    static const int on = []{ const char* e = std::getenv("D2_AVI_BYPASS");
        return !(e && *e && e[0] == '0'); }();
    return on != 0;
}
// A skipped movie notifies the guest at once (default). D2_AVI_NOTIFY=0 keeps
// the silent stub, where the guest waits out its own timeout per intro.
bool avi_notify_on() {
    static const int on = []{ const char* e = std::getenv("D2_AVI_NOTIFY");
        return !(e && *e && e[0] == '0'); }();
    return on != 0;
}

// 2026-12-10: does MCIWndCreateA open and decode the file at all? Default NO.
// The 5 s `blocage` windows of the stall dump were all inside this shim
// (shim=MSVFW32.dll!MCIWndCreateA, three times for one 30 s intro), because
// opening and indexing a 30 MB AVI on the memory card is not free and the
// guest waits for the answer inside the call. Stub mode returns an empty MCI
// window at once and never touches the file; D2_AVI_PLAY=1 restores the real
// decoder for a guest whose files this port can play (Indeo 3 / raw RGB).
bool avi_play_on() {
    static const int on = []{ const char* e = std::getenv("D2_AVI_PLAY");
        return e && *e && e[0] == '1' && e[1] == 0; }();
    return on != 0;
}
uint32_t open_empty(const std::string& host) {
    g_empty_movie = true;
    g.open = true;
    g.playing = false;
    g.ended = true;
    g.finished = true;
    g.have_start = false;
    // The movie is over before it starts, so its completion message is due now
    // (delivered by the first pump, see avi_tick). Without it the guest sits in
    // PeekMessageA for its ~3 s timeout on every skipped intro.
    g_stub_notify = avi_notify_on();
    progress("avi: %s saute (film vide: mode \"stopped\", 0 ms)", host.c_str());
    return ensure_hwnd();
}

uint32_t ensure_hwnd() {
    if (!g.hwnd) {
        // A REAL guest pointer, zeroed: a guest that stores or dereferences its
        // HWND must read zeros, not fault (the same reasoning as
        // CreateWindowExA's backing struct in win32_shims_user32_d2.cpp).
        g.hwnd = wx86_scratch_alloc(32);
        // scratch is already zeroed by the allocator contract; nothing to write.
    }
    return g.hwnd;
}

} // namespace

// ---- public -----------------------------------------------------------------
uint32_t avi_create(const char* guest_path) {
    if (g.open) close_all();                     // at most one MCI window here
    const std::string rel = normalized(guest_path);
    if (rel.empty()) return 0;
    const std::string host = host_path(rel);
    // Stub mode (default): no file scan, no decoder, no wait. The guest gets a
    // real zeroed HWND whose movie is empty and already at its end, so its
    // once-a-second mode poll (0x46a) reads "stopped" on the first ask and the
    // sequencer moves on. A missing file is stubbed too: returning 0 for it is
    // what made the guest take a different, longer path.
    if (!avi_play_on()) {
        progress("avi: %s saute (stub: aucune lecture, fenetre MCI vide, mode \"stopped\")%s",
                 host.empty() ? rel.c_str() : host.c_str(),
                 host.empty() ? " [chemin introuvable]" : "");
        return open_empty(host.empty() ? rel : host);
    }
    if (host.empty()) {
        progress("avi: MCIWndCreateA(%s) -> introuvable", rel.c_str());
        return 0;
    }
    const char* why = "?";
    if (!avi_open(host, g.avi, &why)) {
        progress("avi: %s illisible (%s)", host.c_str(), why);
        avi_close(g.avi);
        return avi_bypass_on() ? open_empty(host) : 0;
    }
    const bool iv3 = !std::strcmp(g.avi.fourcc, "IV32") || !std::strcmp(g.avi.fourcc, "IV31");
    const bool raw = (g.avi.comp == 0u || g.avi.comp == 0x20424944u /* 'DIB ' */) &&
                     (g.avi.bitcount == 24u || g.avi.bitcount == 32u);
    if (!iv3 && !raw) {
        // Indeo 4 (IV41) has no decoder here and no public one to port: the
        // three intro films are IV41. Name the file, name the way to make it
        // playable, then skip it exactly as before (the game continues).
        progress("avi: %s codec %s non gere (Indeo 3 seulement) -- reencoder en RGB: "
                 "ffmpeg -i in.avi -c:v rawvideo -pix_fmt bgr24 out.avi", host.c_str(), g.avi.fourcc);
        avi_close(g.avi);
        return avi_bypass_on() ? open_empty(host) : 0;
    }
    g.rgb = raw;
    g.dec = raw ? nullptr : indeo3_create(g.avi.w, g.avi.h);
    if (!raw && !g.dec) {
        progress("avi: %s %dx%d decodeur refuse", host.c_str(), g.avi.w, g.avi.h);
        avi_close(g.avi);
        return avi_bypass_on() ? open_empty(host) : 0;
    }
    g.open = true;
    g.playing = false;
    g.ended = false;
    g.finished = false;
    g.have_start = false;
    if (g.avi.audio_stream)
        progress("avi: %s %dx%d %s %u images %u ms, audio tag=0x%x %uch %uHz %ubit (NON joue)",
                 host.c_str(), g.avi.w, g.avi.h, g.avi.fourcc,
                 (unsigned)g.avi.off.size(), (unsigned)(g.avi.off.size() * g.avi.frame_ms),
                 g.avi.audio_tag, g.avi.audio_ch, g.avi.audio_rate, g.avi.audio_bits);
    else
        progress("avi: %s %dx%d %s %u images %u ms, aucune piste audio",
                 host.c_str(), g.avi.w, g.avi.h, g.avi.fourcc,
                 (unsigned)g.avi.off.size(), (unsigned)(g.avi.off.size() * g.avi.frame_ms));
    return ensure_hwnd();
}

bool avi_is_mci_window(uint32_t hwnd) { return hwnd && hwnd == g.hwnd; }
uint32_t avi_mci_hwnd() { return g.hwnd; }

void avi_set_notify_proc(uint32_t proc) { g.notify_proc = proc; }
uint32_t avi_notify_proc() { return g.notify_proc; }

void avi_stop() {
    if (g.playing) progress("avi: arret demande par l'invite");
    g.playing = false;
    g.ended = false;
    g.have_start = false;
}

uint32_t avi_length_ms() {
    if (!g.open) return 0;
    return (uint32_t)(g.avi.off.size() * g.avi.frame_ms);
}

uint32_t avi_position_ms() {
    if (!g.open) return 0;
    if (!g.playing) return g.finished ? avi_length_ms() : 0;   // parked at the end
    const uint32_t t = g.from_ms + g.elapsed_ms;
    const uint32_t len = avi_length_ms();
    return t > len ? len : t;
}

bool avi_playing() { return g.playing; }

uint32_t avi_message(Cpu& c, uint32_t msg, uint32_t wp, uint32_t lp) {
    switch (msg) {
    case 0x46c: {  // MCIWNDM_PLAYFROM: lParam = start position in ms
        if (!g.open) return 0;
        g.from_ms = lp;
        if (g.from_ms >= avi_length_ms()) g.from_ms = 0;
        g.next_frame = (uint32_t)((uint64_t)g.from_ms * (g.avi.frame_us ? 1000 / (double)g.avi.frame_us : 30.0));
        if (g.next_frame >= g.avi.off.size()) g.next_frame = 0;
        g.elapsed_ms = 0;
        g.start_ms = d2vita_now_ms();
        g.have_start = g.start_ms != 0;
        g.playing = true;
        g.ended = false;
        g.finished = false;
        progress("avi: lecture depuis %u ms (image %u/%u)",
                 (unsigned)g.from_ms, (unsigned)g.next_frame, (unsigned)g.avi.off.size());
        return 0;
    }
    case 0x10:     // WM_CLOSE -- the guest tears the MCI window down here
                   // (0x4c6dc0 sends it once the intro is over). Then the mode
                   // must be "" (closed): answering "stopped" for a window
                   // that no longer exists is what a later poll would misread.
        progress("avi: WM_CLOSE (fermeture de la fenetre MCI)");
        avi_stop();
        close_all();
        return 0;
    case 0x468:    // MCIWNDM_GETLENGTH
        return avi_length_ms();
    case 0x46a: {  // MCIWndGetModeString(hwnd, lpstr, len) -- the MCI status
        // MODE string, NOT a position. The guest polls this at 0x039cac74
        // once per second while an intro plays and only advances the
        // sequencer when it reads the literal "stopped" (0x54cdb8);
        // "paused" (0x54cdb0) has its own branch. Returning a number in eax
        // and never writing lParam left that buffer holding stack junk, so
        // neither branch matched and the intro was polled forever after
        // logo1.avi's last frame.
        const char* m = mode_string();
        const uint32_t n = (uint32_t)std::strlen(m);
        if (lp && wp) {
            uint32_t nc = n;
            if (nc + 1 > wp) nc = wp - 1;              // always keep room for the NUL
            if (nc) c.write(lp, (const uint8_t*)m, nc);
            const uint8_t z = 0;
            c.write(lp + nc, &z, 1);
        }
        // The guest asks every ~1000 ms and this answer is the only thing that
        // moves the intro, so trace it -- but at most once a second, or the
        // PROLOG-style repeats would bury the rest of the log again.
        static uint64_t lastLog = 0;
        const uint64_t now = d2vita_now_ms();
        if (!lastLog || (now && now - lastLog >= 1000)) {
            lastLog = now ? now : 1;
            progress("avi: MCI 0x46a mode=\"%s\" (cap=%u) -> %u",
                     m, (unsigned)wp, (unsigned)n);
        }
        return n;
    }
    case 0x47e:    // MCIWNDM_NOTIFYERROR
    case 0x464:    // MCIWNDM_GETDEVICEID
    case 0x806:    // MCIWnd's own "start" handshake
    default:
        return 0;
    }
}

bool avi_tick() {
    // A skipped intro is already at its end, so its MM_MCINOTIFY is due on the
    // first pump. The guest creates the MCI window with a notify proc and then
    // waits HERE for that message; it never waits for the 1 s mode poll, so the
    // silent stub cost one timeout per movie (log 53 s run: 38 -> 41, 41 -> 42,
    // 46 -> 48 s, three intros, ~10 s of the menu delay). Deliver it now.
    if (g_stub_notify && g.open && g_empty_movie && avi_notify_proc()) {
        g_stub_notify = false;
        progress("avi: notification immediate (film vide: aucune attente)");
        return true;                      // caller delivers MM_MCINOTIFY
    }
    if (!g.playing || !g.open) return false;

    // Clock: process time on the console. Off-console d2vita_now_ms() is 0, so
    // step one frame per pump instead of never advancing (a host test's only
    // sane fallback; on Vita the branch is dead).
    const uint64_t now = d2vita_now_ms();
    if (g.have_start && now) {
        const uint64_t d = now - g.start_ms;
        g.elapsed_ms = d > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)d;
    } else {
        g.elapsed_ms += g.avi.frame_ms ? g.avi.frame_ms : 33;
    }

    const uint32_t target = g.from_ms + g.elapsed_ms;
    const uint32_t fms = g.avi.frame_ms ? g.avi.frame_ms : 33;
    int budget = 4;                       // never stall the pump on a slow decode
    while (budget-- > 0 && g.next_frame < g.avi.off.size()) {
        const uint32_t due = (uint32_t)((uint64_t)g.next_frame * fms);
        if (due > target) break;
        decode_present(g.next_frame);
        g.next_frame++;
    }

    if (g.next_frame >= g.avi.off.size()) {
        g.playing = false;
        g.finished = true;
        g.ended = true;
        progress("avi: fin apres %u images", (unsigned)g.avi.off.size());
        // Post-logo state, in one line: what the guest will read back from MCI
        // (mode), who gets the notify, and whether the window is still open.
        // logo1 advanced on this (43 s: mode="stopped" then WM_CLOSE); logo2
        // finished at 49 s and the guest never polled again, so this line is
        // what tells the two cases apart on the next run.
        progress("avi: post-logo mode=\"%s\" open=%d proc=0x%08x hwnd=0x%08x",
                 mode_string(), g.open ? 1 : 0, g.notify_proc, g.hwnd);
        return true;                      // caller delivers MM_MCINOTIFY
    }
    return false;
}

} // namespace d2rt
