// src/runtime/midi_player.cpp -- see midi_player.h.
//
// Standard MIDI File (format 0 and 1) -> note list -> simple synthesiser.
// Age of Empires II instead ships MP3 music (Sound/stream/*.MP3 and the
// scenario/campaign briefings): those files are decoded incrementally with
// minimp3 on the audio thread and mixed into the same buffer.
// No allocation on the audio path, no thread: mix() is called from the
// existing mixer (ds_emul mix_grain), so the music costs no extra thread and
// no extra audio port.
//
// Sound: sine plus one octave (a soft "organ"), and noise for channel 10
// (percussion). This is not the AdLib/SoundFont timbre of the original; it is
// the melody and the timing, which is what a missing soundtrack needs first.
// D2_MUSIC=<0..100> sets the level (default 60, 0 = silent).
#include "runtime/midi_player.h"

#include "runtime/path_cache.h"
#include "platform/vita_present.h"     // d2vita_osd_autohide_music (no-op off Vita)

// TinySoundFont (MIT, single header) renders the sequence when a SoundFont2
// bank is on disk. Compiled into this ONE unit, so the build keeps the same
// source list. Without a bank the small synth below still plays: a missing
// .sf2 changes the timbre, never the music.
#define TSF_IMPLEMENTATION
#include "runtime/tsf.h"

// minimp3 (CC0 / public domain, single header) decodes the Age of Empires II
// MP3 music and briefings. Compiled into this ONE unit, like tsf.h above.
#define MINIMP3_IMPLEMENTATION
#define MINIMP3_NO_STDIO
#include "runtime/minimp3.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

extern "C" void wx86_vita_progress_c(const char* msg);

namespace d2rt { namespace midi {
static void close_locked();   // defined below; mp3_service_pending calls it
namespace {

constexpr int    kVoices   = 24;
constexpr int    kTab      = 1024;
constexpr size_t kMaxNotes = 20000;

struct Note  { uint64_t t0, t1; uint8_t ch, key, vel, prog; };
// Sorted note-off queue for the SoundFont path. A per-(channel,key) deadline
// cannot represent back-to-back notes on the same key: the new note-on overwrote
// the old deadline in the same grain, so the old voice stayed held and the next
// note-off released the old voice instead of the new one. The newest voice then
// never got a note-off and looped forever (the "stuck single notes").
struct OffEv { uint64_t t; uint32_t note; };
struct Voice { bool on, rel; int ch, key; double phase, inc, hz;
               uint64_t t1; int32_t amp, target; uint32_t noise; };

std::mutex          g_mu;
std::vector<Note>   g_notes;
std::vector<OffEv>  g_offs;
size_t              g_offNext = 0;
size_t              g_playFromNote = 0; // notes before this were skipped by MCI_PLAY from >0
size_t              g_next = 0;
uint64_t            g_now = 0;      // microseconds into the song
uint64_t            g_frac = 0;     // sub-microsecond carry
uint64_t            g_end = 0;
bool                g_loaded = false, g_playing = false, g_saidEnd = false;
std::atomic<uint32_t> g_endCount{0};   // natural track ends (read lock-free by the MCI poll)
bool                g_allOff = false;       // every remaining key released at the end
bool                g_rendered = false;      // mix() really produced audio at least once
bool                g_busySaid = false;      // "melangeur occupe" said once
int                 g_vol = 60;
char                g_name[128] = {0};
int16_t             g_sin[kTab];
bool                g_sinOn = false;
Voice               g_v[kVoices];

// ---- SoundFont bank (TinySoundFont) ---------------------------------------
// nullptr = no bank found; the small synth above plays instead. Loaded once
// per run: a GM bank takes a moment to unpack, and an MCI open happens every
// time the game changes track.
tsf*     g_sf      = nullptr;
bool     g_sfTried = false;
int                 g_chProg[16];               // preset set on each tsf channel, -1 = none
char                g_sfName[192] = {0};

// ---- MP3 stream (Age of Empires II music) ---------------------------------
// One file at a time, loaded whole into memory at open (off the lock) and
// decoded frame by frame on the audio thread. `rd` is the read position in
// decoded stereo frames; `pcm` holds decoded 16-bit stereo frames at srcRate.
struct Mp3 {
    bool active = false;
    std::vector<uint8_t> data;
    size_t pos = 0;
    mp3dec_t dec{};
    int srcRate = 44100;
    uint32_t durUs = 0;
    bool eof = false;
    std::vector<int16_t> pcm;
    double rd = 0.0;
    bool needLoad = false;     // file only registered: mix() reads it off-lock
    std::string pending;       // host path for that deferred read
    uint32_t gen = 0;          // bumped by close(): a stale load is dropped
};
Mp3 g_mp3;


void logline(const char* fmt, ...) {
    char b[200];
    va_list ap; va_start(ap, fmt); std::vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
    wx86_vita_progress_c(b);
}

uint32_t be32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
uint32_t vlq(const uint8_t*& p, const uint8_t* e) {
    uint32_t v = 0;
    while (p < e) { const uint8_t b = *p++; v = (v << 7) | (b & 0x7Fu); if (!(b & 0x80u)) break; }
    return v;
}

struct RawEv { uint32_t tick; uint8_t st, d1, d2; };
struct Tempo { uint32_t tick, us; };

// One MTrk chunk -> note on/off events (absolute ticks) + tempo changes.
void parse_track2(const uint8_t* p, const uint8_t* e, std::vector<RawEv>& out,
                  std::vector<Tempo>& tempos) {
    uint8_t run = 0;
    uint32_t tick = 0;
    while (p < e) {
        tick += vlq(p, e);
        if (p >= e) break;
        uint8_t st = *p;
        if (st & 0x80u) { ++p; if (st < 0xF0u) run = st; }
        else st = run;
        if (!st) break;
        if (st == 0xFFu) {
            if (p >= e) break;
            const uint8_t type = *p++;
            const uint32_t len = vlq(p, e);
            if (p + len > e) break;
            if (type == 0x51u && len == 3u)
                tempos.push_back({tick, ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2]});
            if (type == 0x2Fu) break;
            p += len;
            continue;
        }
        if (st == 0xF0u || st == 0xF7u) { const uint32_t len = vlq(p, e); p += len; continue; }
        const uint8_t hi = st & 0xF0u;
        // Program change: kept as an event so the SoundFont bank plays the
        // right instrument. Channel pressure (0xD0) carries nothing we use.
        if (hi == 0xC0u) { if (p < e) { out.push_back({tick, st, p[0], 0}); ++p; } continue; }
        if (hi == 0xD0u) { if (p < e) ++p; continue; }
        if (p + 1 >= e) break;
        const uint8_t d1 = p[0], d2 = p[1];
        p += 2;
        if (hi == 0x80u || hi == 0x90u) out.push_back({tick, st, d1, d2});
    }
}

uint64_t tick_to_us(uint32_t tick, uint32_t div, const std::vector<Tempo>& tp) {
    if (!div) return 0;
    uint64_t us = 0;
    uint32_t last = 0, per = 500000u;
    for (const Tempo& t : tp) {
        if (t.tick > tick) break;
        us += (uint64_t)(t.tick - last) * per / div;
        last = t.tick;
        per = t.us ? t.us : 500000u;
    }
    us += (uint64_t)(tick - last) * per / div;
    return us;
}

// Fills `notes`/`*end` instead of the globals: open() parses a new track
// WITHOUT the mixer lock (see its comment), so the result must live somewhere
// private until the swap.
bool load_smf_into(const std::string& path, std::vector<Note>& notes, uint64_t* end) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    std::fseek(f, 0, SEEK_END);
    const long sz = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    if (sz <= 14 || sz > (long)(4 << 20)) { std::fclose(f); return false; }
    std::vector<uint8_t> buf((size_t)sz);
    const bool ok = std::fread(buf.data(), 1, buf.size(), f) == buf.size();
    std::fclose(f);
    if (!ok) return false;
    const uint8_t* p = buf.data();
    const uint8_t* e = p + buf.size();
    if (std::memcmp(p, "MThd", 4) != 0) return false;
    const uint32_t hlen = be32(p + 4);
    const uint32_t div  = ((uint32_t)p[12] << 8) | p[13];
    if (div & 0x8000u) return false;                 // SMPTE timing: not supported
    p += 8 + hlen;
    std::vector<std::vector<RawEv>> tracks;
    std::vector<Tempo> tempos;
    while (p + 8 <= e) {
        const uint32_t len = be32(p + 4);
        if (std::memcmp(p, "MTrk", 4) == 0) {
            const uint8_t* te = p + 8 + len;
            if (te > e) te = e;
            tracks.push_back({});
            parse_track2(p + 8, te, tracks.back(), tempos);
            p = te;
        } else {
            p += 8 + len;
        }
    }
    if (tracks.empty()) return false;
    std::sort(tempos.begin(), tempos.end(),
              [](const Tempo& a, const Tempo& b) { return a.tick < b.tick; });

    notes.clear();
    for (const std::vector<RawEv>& tr : tracks) {
        int pend[16][128];
        uint8_t vel[16][128];
        uint8_t prog[16];
        std::memset(pend, -1, sizeof pend);
        std::memset(vel, 0, sizeof vel);
        std::memset(prog, 0, sizeof prog);
        for (const RawEv& ev : tr) {
            const int ch = ev.st & 0x0F;
            const int key = ev.d1 & 0x7F;
            if ((ev.st & 0xF0u) == 0xC0u) { prog[ch] = ev.d1; continue; }
            const bool on = (ev.st & 0xF0u) == 0x90u && ev.d2 != 0;
            if (on) { pend[ch][key] = (int)ev.tick; vel[ch][key] = ev.d2; continue; }
            if (pend[ch][key] < 0) continue;
            if (notes.size() >= kMaxNotes) break;
            Note n;
            n.t0  = tick_to_us((uint32_t)pend[ch][key], div, tempos);
            n.t1  = tick_to_us(ev.tick, div, tempos);
            n.ch  = (uint8_t)ch; n.key = (uint8_t)key; n.vel = vel[ch][key];
            n.prog = prog[ch];
            if (n.t1 <= n.t0) n.t1 = n.t0 + 50000u;
            notes.push_back(n);
            pend[ch][key] = -1;
        }
        // Notes still held at the end of a track: give them 1 s.
        for (int ch = 0; ch < 16; ++ch)
            for (int k = 0; k < 128; ++k)
                if (pend[ch][k] >= 0 && notes.size() < kMaxNotes) {
                    Note n;
                    n.t0 = tick_to_us((uint32_t)pend[ch][k], div, tempos);
                    n.t1 = n.t0 + 1000000u;
                    n.ch = (uint8_t)ch; n.key = (uint8_t)k; n.vel = vel[ch][k];
                    n.prog = prog[ch];
                    notes.push_back(n);
                }
    }
    if (notes.empty()) return false;
    std::sort(notes.begin(), notes.end(),
              [](const Note& a, const Note& b) { return a.t0 < b.t0; });
    *end = notes.back().t1 + 500000u;
    return true;
}

// Load the bank once. Order: D2_SF2 (explicit path), the two usual places
// under the game folder, then nothing. Every branch logs what happened, so a
// silent bank is never mistaken for a silent game.
// Returns the bank to install, or nullptr. It NEVER writes g_sf: the pointer
// is published by open() under the mixer lock, so the audio thread can never
// see a half-built bank. Unpacking a GM bank takes hundreds of ms, so this
// runs off the lock too.
tsf* bank_try_load() {
    if (g_sfTried) return g_sf;
    g_sfTried = true;
    const char* cand[4]; int nc = 0;
    const char* env = std::getenv("D2_SF2");
    if (env && *env) cand[nc++] = env;
    cand[nc++] = "ux0:data/AOE2/sound/soundfont.sf2";
    cand[nc++] = "ux0:data/AOE2/soundfont.sf2";
    cand[nc++] = "ux0:data/AOE2/sound/default.sf2";
    for (int i = 0; i < nc; ++i) {
        FILE* f = std::fopen(cand[i], "rb");
        if (!f) continue;
        std::fseek(f, 0, SEEK_END); const long sz = std::ftell(f);
        std::fclose(f);
        tsf* sf = tsf_load_filename(cand[i]);
        if (!sf) { logline("musique: banque SF2 illisible: %s (%ld o)", cand[i], sz); continue; }
        // 44100 here is only the initial rate; mix() retunes it to the
        // mixer's own rate on the first grain, so no resampling is added.
        tsf_set_output(sf, TSF_STEREO_INTERLEAVED, 44100, 0.0f);
        // 32, not 64: the 2026-12-19 log showed us/grain up to 13 ms of the
        // 23.2 ms grain budget in dense passages (tsf cost grows with active
        // voices), which starves the output port. Capping the bank at 32
        // (tsf steals the oldest voices when full) halves the worst-case mix.
        tsf_set_max_voices(sf, 32);
        std::snprintf(g_sfName, sizeof g_sfName, "%s", cand[i]);
        logline("musique: banque SF2 %s chargee (%ld o, %d banques)",
                cand[i], sz, tsf_get_presetcount(sf));
        return sf;
    }
    logline("musique: aucune banque SF2 -> synthese interne (D2_SF2 ou ux0:data/AOE2/sound/soundfont.sf2)");
    return nullptr;
}

void start_note(const Note& n, int rate) {
    if (g_sf) {
        if (g_chProg[n.ch] != (int)n.prog) {
            tsf_channel_set_presetnumber(g_sf, n.ch, (int)n.prog, n.ch == 9 ? 1 : 0);
            g_chProg[n.ch] = (int)n.prog;
        }
        tsf_channel_note_on(g_sf, n.ch, (int)n.key, (float)n.vel / 127.0f);
        return;
    }
    Voice* v = nullptr;
    for (Voice& x : g_v) if (!x.on) { v = &x; break; }
    if (!v) {                                   // steal the quietest voice
        v = &g_v[0];
        for (Voice& x : g_v) if (x.amp < v->amp) v = &x;
    }
    const double hz = 440.0 * std::pow(2.0, ((double)n.key - 69.0) / 12.0);
    v->on = true; v->rel = false; v->ch = n.ch; v->key = n.key;
    v->hz = hz; v->phase = 0.0; v->t1 = n.t1;
    v->inc = (double)kTab * hz / (double)(rate > 0 ? rate : 22050);
    v->target = (int32_t)((int)n.vel * 16 * g_vol / 100);
    if (v->target < 1) v->target = 1;
    v->amp = 0;
    v->noise = 0x1234567u + (uint32_t)n.key * 2654435761u;
}

// ---- MP3 helpers ----------------------------------------------------------
// Frame-header scan: sums frame durations so MCI_STATUS_LENGTH is right
// before the first sample is decoded. Layer III only (the AoE II files are
// MPEG1/2 Layer III, 44.1 kHz). Junk and ID3v2 tags are skipped by the sync
// search.
uint32_t mp3_duration_us(const uint8_t* d, size_t n) {
    static const uint16_t br1[16] = {0,32,40,48,56,64,80,96,112,128,160,192,224,256,320,0};
    static const uint16_t br2[16] = {0,8,16,24,32,40,48,56,64,80,96,112,128,144,160,0};
    static const uint32_t sr1[3] = {44100,48000,32000};
    size_t i = 0;
    if (n >= 10 && d[0]=='I' && d[1]=='D' && d[2]=='3') {
        const size_t sz = ((size_t)(d[6]&0x7f)<<21) | ((size_t)(d[7]&0x7f)<<14)
                        | ((size_t)(d[8]&0x7f)<<7)  |  (size_t)(d[9]&0x7f);
        i = 10 + sz;
    }
    uint64_t us = 0;
    while (i + 4 <= n) {
        if (!(d[i]==0xFF && (d[i+1]&0xE0)==0xE0)) { ++i; continue; }
        const int ver = (d[i+1]>>3)&3;         // 3 = MPEG1, 2 = MPEG2, 0 = MPEG2.5
        const int lay = (d[i+1]>>1)&3;         // 1 = Layer III
        const int bri = (d[i+2]>>4)&15, sri = (d[i+2]>>2)&3, pad = (d[i+2]>>1)&1;
        if (ver==1 || lay!=1 || bri==0 || bri==15 || sri==3) { ++i; continue; }
        const int br = (ver==3) ? br1[bri] : br2[bri];
        uint32_t sr = sr1[sri]; if (ver==2) sr /= 2; if (ver==0) sr /= 4;
        const int spf = (ver==3) ? 1152 : 576;
        const size_t len = (size_t)((spf / 8) * br * 1000 / (int)sr + pad);
        if (len < 4 || i + len > n) break;
        us += (uint64_t)spf * 1000000ull / sr;
        i += len;
    }
    return (uint32_t)us;
}

// Decode ahead until at least 4096 frames sit past the read position, or the
// file ends. Drops fully consumed frames so the FIFO stays small.
void mp3_refill() {
    Mp3& m = g_mp3;
    const size_t consumed = (size_t)m.rd;
    if (consumed > 8192) {
        m.pcm.erase(m.pcm.begin(), m.pcm.begin() + (ptrdiff_t)(consumed * 2));
        m.rd -= (double)consumed;
    }
    int guard = 0;
    while (!m.eof && (m.pcm.size() / 2) < (size_t)m.rd + 4096 && ++guard < 128) {
        if (m.pos >= m.data.size()) { m.eof = true; break; }
        int16_t out[MINIMP3_MAX_SAMPLES_PER_FRAME];
        mp3dec_frame_info_t info; std::memset(&info, 0, sizeof info);
        const int avail = (int)(m.data.size() - m.pos);
        const int samples = mp3dec_decode_frame(&m.dec, m.data.data() + m.pos, avail, out, &info);
        if (info.frame_bytes <= 0) { m.eof = true; break; }
        m.pos += (size_t)info.frame_bytes;
        if (info.hz > 0) m.srcRate = info.hz;
        if (samples > 0) {
            m.pcm.reserve(m.pcm.size() + (size_t)samples * 2);
            if (info.channels >= 2) {
                for (int i = 0; i < samples; ++i) { m.pcm.push_back(out[2*i]); m.pcm.push_back(out[2*i+1]); }
            } else {
                for (int i = 0; i < samples; ++i) { m.pcm.push_back(out[i]); m.pcm.push_back(out[i]); }
            }
        }
    }
}

// Reset the decoder and decode-and-drop up to from_ms of audio.
void mp3_seek_to_ms(uint32_t from_ms) {
    Mp3& m = g_mp3;
    mp3dec_init(&m.dec);
    m.pos = 0; m.eof = false; m.pcm.clear(); m.rd = 0.0;
    const double target = (double)from_ms * (double)m.srcRate / 1000.0;
    while (m.rd < target && !m.eof) {
        mp3_refill();
        const double avail = (double)(m.pcm.size() / 2);
        if (m.rd + 1.0 >= avail) { if (m.eof) break; m.eof = true; break; }
        const double room = avail - m.rd - 1.0;
        m.rd += (target - m.rd < room) ? (target - m.rd) : room;
    }
}

// Mix the MP3 into the accumulation buffer, resampling srcRate -> rate with
// linear interpolation. Advances g_now in real audio time, like the synth.
void mix_mp3(int32_t* acc, int frames, int rate) {
    Mp3& m = g_mp3;
    const double step = (double)m.srcRate / (double)rate;
    const double gain = (double)g_vol / 100.0;
    const uint64_t usPer = 1000000ull / (uint64_t)rate;
    const uint32_t rem   = 1000000u % (uint32_t)rate;
    mp3_refill();
    for (int i = 0; i < frames; ++i) {
        const double avail = (double)(m.pcm.size() / 2);
        const size_t a = (size_t)m.rd;
        if ((double)a + 1.0 >= avail) {
            mp3_refill();
            if ((double)a + 1.0 >= (double)(m.pcm.size() / 2)) {
                // End of the file: report the natural end once, like the synth.
                g_now += (uint64_t)(frames - i) * usPer;
                g_playing = false;
                if (!g_saidEnd) { g_saidEnd = true;
                    g_endCount.fetch_add(1, std::memory_order_release);
                    logline("musique: fin de piste (%s)", g_name); }
                return;
            }
        }
        const size_t a2 = (size_t)m.rd;
        const double fr = m.rd - (double)a2;
        const int16_t* p = m.pcm.data() + a2 * 2;
        const double l = (double)p[0] + ((double)p[2] - (double)p[0]) * fr;
        const double r = (double)p[1] + ((double)p[3] - (double)p[1]) * fr;
        acc[2*i]     += (int32_t)(l * gain);
        acc[2*i + 1] += (int32_t)(r * gain);
        m.rd += step;
        g_now += usPer;
        g_frac += rem;
        if (g_frac >= (uint64_t)rate) { g_frac -= (uint64_t)rate; ++g_now; }
    }
}

// Read the MP3 bytes and scan its duration on the AUDIO THREAD, without the
// mixer lock, then publish under the lock. WHY: the guest's MCI_PLAY runs
// midi::open() on the game thread. Reading music1.mp3 (8.8 MB) there froze the
// guest for 6 s at match start (2026-12-22 log: `blocage(5s)` inside
// mciSendCommandA, cadence max=6000415 us, `reprise apres 5851 ms`). Now
// open() only registers the path and the music starts a moment later while
// the game keeps running.
void mp3_service_pending() {
    std::string host;
    uint32_t myGen = 0;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (!g_mp3.active || !g_mp3.needLoad) return;
        g_mp3.needLoad = false;
        host = g_mp3.pending;
        myGen = g_mp3.gen;
    }
    std::vector<uint8_t> bytes;
    uint32_t dur = 0u;
    FILE* f = std::fopen(host.c_str(), "rb");
    if (f) {
        std::fseek(f, 0, SEEK_END); const long sz = std::ftell(f); std::fseek(f, 0, SEEK_SET);
        if (sz > 0 && sz <= (long)(32 << 20)) {
            bytes.resize((size_t)sz);
            if (std::fread(bytes.data(), 1, bytes.size(), f) == bytes.size())
                dur = mp3_duration_us(bytes.data(), bytes.size());
            if (dur == 0u) bytes.clear();
        }
        std::fclose(f);
    }
    const unsigned long nbytes = (unsigned long)bytes.size();
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_mp3.active || g_mp3.gen != myGen) return;  // closed or reopened meanwhile
    if (dur == 0u || nbytes == 0u) {
        logline("musique: %s illisible (MP3 attendu)", host.c_str());
        close_locked();
        return;
    }
    g_mp3.data.swap(bytes);
    g_mp3.pos = 0; g_mp3.rd = 0.0; g_mp3.eof = false;
    g_mp3.srcRate = 44100; g_mp3.durUs = dur;
    g_mp3.pcm.clear();
    mp3dec_init(&g_mp3.dec);
    g_end = (uint64_t)dur;
    logline("musique: %s charge (MP3 %.1f s, %lu o, volume %d%%)",
            host.c_str(), (double)dur / 1e6, nbytes, g_vol);
}

} // namespace

// Body of close() WITHOUT the lock.
//
// WHY: open() below already holds g_mu when it resets the player, and
// std::mutex is NOT recursive. open() used to call close(), which locked g_mu
// a second time on the SAME thread: the guest stopped dead inside
// WINMM.dll!mciSendCommandA with the GIL held and its block counter frozen
// (the 30 s-40 s stall of run 0.2.3+56796977b5d2, eip=0f201560,
// blocs=22432). One body, two entry points: this cannot happen again.
static void close_locked() {
    g_loaded = false; g_playing = false;
    g_notes.clear(); g_offs.clear(); g_offNext = 0; g_playFromNote = 0;
    g_next = 0; g_now = 0; g_frac = 0;
    for (Voice& v : g_v) v.on = false;
    if (g_sf) { tsf_reset(g_sf); for (int c = 0; c < 16; ++c) g_chProg[c] = -1; }
    // Release the MP3 buffers (a stream track can be several MB).
    g_mp3.active = false; g_mp3.pos = 0; g_mp3.rd = 0.0; g_mp3.eof = false;
    g_mp3.needLoad = false; g_mp3.pending.clear(); ++g_mp3.gen;
    g_mp3.pcm.clear(); g_mp3.pcm.shrink_to_fit();
    std::vector<uint8_t>().swap(g_mp3.data);
}

uint32_t open(const char* guest_element) {
    // EVERYTHING THAT TAKES TIME RUNS BEFORE THE LOCK.
    //
    // mix() needs g_mu on the audio thread once per grain (11.6 ms at 44100).
    // This function used to hold it across the whole file read, the MIDI
    // parse and the SoundFont unpack, so the mixer stopped for that long and
    // the console heard it: the glitch reported when "Campaign" starts the
    // next track is exactly this call. The swap below is all that needs the
    // lock, and it is a few pointer/array moves.
    if (!guest_element || !*guest_element) {
        std::lock_guard<std::mutex> lk(g_mu);
        close_locked();
        return 275u;
    }
    std::string rel = guest_element;
    for (char& c : rel) if (c == '\\') c = '/';
    std::string host = host_path(rel);
    if (host.empty()) {                        // "C:/AOE2/sound/x.mid" -> "sound/x.mid"
        const size_t s = rel.find_last_of('/');
        const std::string base = (s == std::string::npos) ? rel : rel.substr(s + 1);
        host = host_path("sound/" + base);
    }
    if (host.empty()) {
        logline("musique: %s introuvable (aucun chemin hote)", rel.c_str());
        std::lock_guard<std::mutex> lk(g_mu);
        close_locked();
        return 275u;
    }
    // Age of Empires II: MP3 files (Sound/stream/*.MP3, Sound/scenario,
    // Sound/campaign) opened through MCI. Decoded by minimp3 on the audio
    // thread, so loading here only reads the bytes and scans the duration.
    {
        std::string low = host;
        for (char& c : low) c = (char)std::tolower((unsigned char)c);
        const bool isMp3 = low.size() >= 4 && low.compare(low.size() - 4, 4, ".mp3") == 0;
        if (isMp3) {
            const char* e = std::getenv("D2_MUSIC");
            int vol = g_vol;
            if (e && *e) { const int v = std::atoi(e); vol = v < 0 ? 0 : (v > 100 ? 100 : v); }
            FILE* f = std::fopen(host.c_str(), "rb");
            if (!f) {
                logline("musique: %s introuvable (MP3)", host.c_str());
                std::lock_guard<std::mutex> lk(g_mu); close_locked(); return 275u;
            }
            std::fseek(f, 0, SEEK_END); const long sz = std::ftell(f); std::fseek(f, 0, SEEK_SET);
            if (sz <= 0 || sz > (long)(32 << 20)) {
                std::fclose(f);
                logline("musique: %s taille MP3 invalide (%ld o)", host.c_str(), sz);
                std::lock_guard<std::mutex> lk(g_mu); close_locked(); return 275u;
            }
            std::fclose(f);
            // The bytes are read by mix() on the audio thread (see
            // mp3_service_pending): the guest gets the call back at once.
            {
                std::lock_guard<std::mutex> lk(g_mu);
                close_locked();
                g_vol = vol;
                g_mp3.active = true;
                g_mp3.needLoad = true;
                g_mp3.pending = host;
                g_mp3.pos = 0; g_mp3.rd = 0.0; g_mp3.eof = false;
                g_mp3.srcRate = 44100; g_mp3.durUs = 0u;
                g_mp3.pcm.clear();
                g_next = 0; g_now = 0; g_frac = 0; g_saidEnd = false; g_allOff = false;
                g_end = 0;
                std::snprintf(g_name, sizeof g_name, "%s", host.c_str());
                g_loaded = true; g_playing = false;
            }
            logline("musique: %s en attente (MP3 %ld o) -> lecture sur le fil audio",
                    host.c_str(), sz);
            return 0u;
        }
    }
    std::vector<Note> notes;
    uint64_t end = 0;
    if (!load_smf_into(host, notes, &end)) {
        logline("musique: %s illisible (SMF/MP3 attendu)", host.c_str());
        std::lock_guard<std::mutex> lk(g_mu);
        close_locked();
        return 275u;
    }
    const char* e = std::getenv("D2_MUSIC");
    int vol = g_vol;
    if (e && *e) { const int v = std::atoi(e); vol = v < 0 ? 0 : (v > 100 ? 100 : v); }
    tsf* bank = bank_try_load();               // hundreds of ms, off the lock
    std::vector<OffEv> offs;
    offs.reserve(notes.size());
    for (size_t i = 0; i < notes.size(); ++i) offs.push_back({notes[i].t1, (uint32_t)i});
    std::sort(offs.begin(), offs.end(), [](const OffEv& a, const OffEv& b) { return a.t < b.t; });

    std::lock_guard<std::mutex> lk(g_mu);
    close_locked();
    g_vol = vol;
    if (!g_sinOn) {
        for (int i = 0; i < kTab; ++i) g_sin[i] = (int16_t)(std::sin(6.283185307179586 * i / kTab) * 1024.0);
        g_sinOn = true;
    }
    g_notes.swap(notes);
    g_offs.swap(offs);
    g_offNext = 0; g_playFromNote = 0;
    g_end = end;
    g_next = 0; g_now = 0; g_frac = 0; g_saidEnd = false; g_allOff = false;
    std::snprintf(g_name, sizeof g_name, "%s", host.c_str());
    if (bank) {
        g_sf = bank;                           // published only here, under the lock
        for (int c = 0; c < 16; ++c) g_chProg[c] = -1;
        tsf_reset(g_sf);
        tsf_set_volume(g_sf, (float)g_vol / 100.0f);
    }
    g_loaded = true; g_playing = false;
    for (Voice& v : g_v) v.on = false;
    logline("musique: %s charge (%u notes, %.1f s, volume %d%%, synthese=%s)",
            host.c_str(), (unsigned)g_notes.size(), (double)g_end / 1e6, g_vol,
            g_sf ? g_sfName : "interne");
    return 0u;
}

void close() {
    std::lock_guard<std::mutex> lk(g_mu);
    close_locked();
}

void play(uint32_t from_ms) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_loaded) return;
    if (g_mp3.active) {
        if (g_mp3.needLoad) {          // bytes still coming: play from the top
            g_now = 0; g_frac = 0; g_saidEnd = false; g_allOff = false;
            g_playing = true;
            return;
        }
        const uint64_t pos = (uint64_t)from_ms * 1000ull;
        const uint64_t p = (g_end && pos >= g_end) ? 0ull : pos;
        mp3_seek_to_ms((uint32_t)(p / 1000ull));
        g_now = p; g_frac = 0; g_saidEnd = false; g_allOff = false;
        g_playing = true;
        return;
    }
    // A START PAST THE END MEANS "FROM THE TOP". The guest can hand over a
    // position it did not mean (see MCI_PLAY in win32_shims_aoe.cpp: it reads
    // parms+4 without MCI_FROM). Clamping here keeps one bad argument from
    // silencing the music for the whole run.
    const uint64_t pos = (uint64_t)from_ms * 1000ull;
    g_now = (g_end && pos >= g_end) ? 0ull : pos;
    g_frac = 0;
    g_next = 0;
    while (g_next < g_notes.size() && g_notes[g_next].t0 < g_now) ++g_next;
    g_playFromNote = g_next;
    g_offNext = 0;
    for (Voice& v : g_v) v.on = false;
    if (g_sf) {
        tsf_reset(g_sf);
        tsf_set_volume(g_sf, (float)g_vol / 100.0f);
        for (int c = 0; c < 16; ++c) g_chProg[c] = -1;
    }
    g_playing = true; g_saidEnd = false; g_allOff = false;
}

void stop() {
    std::lock_guard<std::mutex> lk(g_mu);
    g_playing = false; g_now = 0; g_frac = 0; g_next = 0;
    g_offNext = 0; g_playFromNote = 0;
    for (Voice& v : g_v) v.on = false;
    if (g_sf) tsf_reset(g_sf);
    if (g_mp3.active && !g_mp3.needLoad) mp3_seek_to_ms(0u);
}

void pause(bool on) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_loaded) g_playing = !on;
}

bool rendered_once() { return g_rendered; }   // no lock: a one-way flag, read by the mixer itself
bool loaded()  { std::lock_guard<std::mutex> lk(g_mu); return g_loaded; }
bool playing() { std::lock_guard<std::mutex> lk(g_mu); return g_playing; }
// What the guest polls with MCI_STATUS: the position it plays, and the length
// of the sequence. Both in milliseconds, like MCI's TMS format.
uint32_t position_ms() { std::lock_guard<std::mutex> lk(g_mu); return (uint32_t)(g_now / 1000ull); }
uint32_t length_ms()   { std::lock_guard<std::mutex> lk(g_mu); return (uint32_t)(g_end / 1000ull); }
uint32_t end_count()   { return g_endCount.load(std::memory_order_acquire); }

// SoundFont path: notes are scheduled at grain boundaries (a 512-frame grain
// is 11.6 ms at 44100), the bank renders the whole grain in ONE call, and the
// result is added to the mixer's buffer. No thread, no extra port, no
// resampling: tsf is told the mixer's own rate.
static void mix_sf(int32_t* acc, int frames, int rate) {
    static int    sfRate = 0;
    static short  buf[2 * 512];
    if (rate != sfRate) {
        tsf_set_output(g_sf, TSF_STEREO_INTERLEAVED, rate, 0.0f);
        tsf_set_volume(g_sf, (float)g_vol / 100.0f);
        sfRate = rate;
    }
    int done = 0;
    while (done < frames) {
        const int n = (frames - done) < 512 ? (frames - done) : 512;
        // Merge note-offs and note-ons in time order, an off winning a tie:
        // a note ending at tick T and the next note on that key starting at T
        // must release the old voice before the new note-on creates the next
        // one. Starting ons first made the off land on the old voice at the
        // NEXT off and left the last voice held forever on looping SoundFont
        // samples (the "stuck single notes"). It also keeps a note shorter
        // than one grain from consuming its off before its on is scheduled.
        for (;;) {
            const bool offDue = g_offNext < g_offs.size() && g_offs[g_offNext].t <= g_now;
            const bool onDue  = g_next < g_notes.size() && g_notes[g_next].t0 <= g_now;
            if (!offDue && !onDue) break;
            if (offDue && (!onDue || g_offs[g_offNext].t <= g_notes[g_next].t0)) {
                const OffEv o = g_offs[g_offNext++];
                if (o.note >= g_playFromNote) {
                    const Note& no = g_notes[o.note];
                    tsf_channel_note_off(g_sf, no.ch, no.key);
                }
            } else {
                start_note(g_notes[g_next], rate);
                ++g_next;
            }
        }
        tsf_render_short(g_sf, buf, n, 0);
        for (int i = 0; i < n; ++i) {
            acc[2 * (done + i)]     += buf[2 * i];
            acc[2 * (done + i) + 1] += buf[2 * i + 1];
        }
        const uint64_t us = (uint64_t)n * 1000000ull;
        g_now  += us / (uint64_t)rate;
        g_frac += us % (uint64_t)rate;
        if (g_frac >= (uint64_t)rate) { g_frac -= (uint64_t)rate; ++g_now; }
        done += n;
    }
    // THE END OF A TRACK MUST BE REACHED, OR THE GAME NEVER MOVES ON.
    // 2026-12-14 20:53 log, music5.mid: `t=189.6/187.8 s notes=2696/2696
    // voies=20..10 joue=1` repeated for 30 s and then to the end of the run.
    // Every note was scheduled and the sequence was past its end, but ten
    // SoundFont voices never stopped, so `tsf_active_voice_count()==0` never
    // became true. With it, `g_playing` stayed 1, MCI_STATUS (now answered)
    // kept saying PLAY, and the game never started the next track: the last
    // chord simply faded out and nothing came.
    //
    // Two rules fix it: release every key still held as soon as the sequence is
    // past its end, and stop anyway after a 3 s tail. The release is not
    // cosmetic -- a SoundFont voice whose sample LOOPS never ends on its own.
    if (g_sf && g_next >= g_notes.size() && g_now > g_end) {
        if (!g_allOff) {
            g_allOff = true;
            tsf_note_off_all(g_sf);
            logline("musique: fin de sequence, touches relachees (%s)", g_name);
        }
        if (tsf_active_voice_count(g_sf) == 0 || g_now > g_end + 3000000ull) {
            g_playing = false;
            if (!g_saidEnd) { g_saidEnd = true;
                g_endCount.fetch_add(1, std::memory_order_release);
                logline("musique: fin de piste (%s)", g_name); }
        }
    }
}

void mix(int32_t* acc, int frames, int rate) {
    if (!acc || frames <= 0 || rate < 8000) return;
    // A track registered by open() is read here, on the audio thread, off the
    // mixer lock (see mp3_service_pending).
    mp3_service_pending();
    // TRY-LOCK, NEVER WAIT. This runs on the audio thread, and a grain that
    // waits is a grain the console already played as silence: one audible
    // click per wait. open() no longer holds the lock while it loads, so this
    // should never fire — it is the guard that keeps a future caller from
    // bringing the old glitch back.
    std::unique_lock<std::mutex> lk(g_mu, std::try_to_lock);
    if (!lk.owns_lock()) {
        if (!g_busySaid) { g_busySaid = true;
            logline("musique: melangeur occupe — grain saute (jamais attendu par l'audio)"); }
        return;
    }
    // MUSIC WATCH: one line every ~5 s of mixer time, playing or not. The
    // 2026-12-14 20:25 report is "the music plays too long, then gets stuck in
    // a loop and never continues". The mixer's own position is the only place
    // that can tell the three cases apart: the sequence advances / it reached
    // its end and stopped / a later MCI_PLAY restarted it from 0. Without this
    // the log cannot distinguish a game that repeats a track from a synth that
    // replays one fragment.
    { static uint64_t acc5 = 0;
      acc5 += (uint64_t)frames;
      const uint64_t step5 = (uint64_t)(rate > 0 ? rate : 44100) * 5u;
      if (acc5 >= step5) {
          acc5 = 0;
          if (g_mp3.active)
              logline("musique: etat %s t=%.1f/%.1f s mp3=1 joue=%d charge=%d",
                      g_name[0] ? g_name : "(aucune)",
                      (double)g_now / 1e6, (double)g_end / 1e6,
                      (int)g_playing, (int)g_loaded);
          else
              logline("musique: etat %s t=%.1f/%.1f s notes=%u/%u voies=%d joue=%d charge=%d",
                      g_name[0] ? g_name : "(aucune)",
                      (double)g_now / 1e6, (double)g_end / 1e6,
                      (unsigned)g_next, (unsigned)g_notes.size(),
                      g_sf ? tsf_active_voice_count(g_sf) : -1,
                      (int)g_playing, (int)g_loaded);
      } }
    if (!g_loaded || !g_playing || g_vol <= 0) return;
    g_rendered = true;
    if (g_mp3.active) { mix_mp3(acc, frames, rate); return; }
    if (g_sf) { mix_sf(acc, frames, rate); return; }
    const uint32_t step = 1000000u / (uint32_t)rate;
    const uint32_t rem  = 1000000u % (uint32_t)rate;
    for (int i = 0; i < frames; ++i) {
        while (g_next < g_notes.size() && g_notes[g_next].t0 <= g_now) {
            start_note(g_notes[g_next], rate);
            ++g_next;
        }
        int32_t s = 0;
        for (Voice& v : g_v) {
            if (!v.on) continue;
            if (!v.rel && g_now >= v.t1) v.rel = true;
            if (!v.rel) { if (v.amp < v.target) { v.amp += v.target / 256 + 1; if (v.amp > v.target) v.amp = v.target; } }
            else { v.amp -= v.amp / 128 + 1; if (v.amp <= 1) { v.on = false; continue; } }
            int16_t w;
            if (v.ch == 9) {
                v.noise ^= v.noise << 13; v.noise ^= v.noise >> 17; v.noise ^= v.noise << 5;
                w = (int16_t)((int)(v.noise & 0x7FFu) - 1024);
            } else {
                const int idx = (int)v.phase & (kTab - 1);
                w = (int16_t)(g_sin[idx] + g_sin[(idx * 2) & (kTab - 1)] / 3);
            }
            v.phase += v.inc;
            if (v.phase >= (double)kTab) v.phase -= (double)kTab;
            s += (int32_t)w * v.amp >> 12;
        }
        acc[2 * i]     += s;
        acc[2 * i + 1] += s;
        g_now += step;
        g_frac += rem;
        if (g_frac >= (uint64_t)rate) { g_frac -= (uint64_t)rate; ++g_now; }
    }
    // Stop at the end of the song: no voice left and every note consumed.
    bool any = false;
    for (Voice& v : g_v) if (v.on) { any = true; break; }
    if (!any && g_next >= g_notes.size() && g_now > g_end) {
        g_playing = false;
        if (!g_saidEnd) { g_saidEnd = true;
            g_endCount.fetch_add(1, std::memory_order_release);
            logline("musique: fin de piste (%s)", g_name); }
    }
}

}} // namespace d2rt::midi

// The mixer (ds_emul.cpp) calls this weak symbol when it is linked in.
extern "C" void wx86_midi_mix_acc(int32_t* acc, int frames, int rate) {
    d2rt::midi::mix(acc, frames, rate);
    // The music is audible now: put the boot panel away by itself (see
    // d2vita_osd_autohide_music). Once per run, on the audio thread, and it
    // only writes a flag — the input tick writes the log line.
    static bool said = false;
    if (!said && d2rt::midi::rendered_once()) { said = true; d2vita_osd_autohide_music(); }
}
