// src/platform/cracktro_music.cpp -- built-in Amiga cracktro track, Christmas
// edition: "Jingle Bells" (public domain, 1857) over a ProTracker-flavoured
// software synth at 125 BPM with 6 ticks per row (50 Hz tick, 20 ms).
//
// A bell-like sine voice plays the Jingle Bells melody in C major over 8 bars
// (15.36 s), two pulse/square voices arpeggiate C - Am - F - G, a saw bass
// bounces on every other row, and sleigh bells (bright noise) jingle on every
// eighth note. Kick, snare and hi-hat stay out for the first 2 bars; a snare
// fill leads into the drum entry at bar 3. The loop runs until the intro ends.
// Output is 44100 Hz stereo PCM to its own sceAudioOut BGM port.
#include "cracktro_music.h"

#ifdef __vita__

#include <psp2/audioout.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "platform/vita_host.h"

namespace {

constexpr int SR = 44100;
constexpr int GRAIN = 512;            // stereo frames per sceAudioOutOutput
constexpr int SPEED = 6;              // ticks per row
constexpr int TICK_FRAMES = 882;      // 20 ms at 125 BPM
constexpr int BAR_ROWS = 16;          // rows per bar
constexpr int TOTAL_ROWS = 128;       // 8 bars, loops
constexpr float PI2 = 6.2831853f;

// Chord progression per bar: C major, A minor, F major, G major (x2).
constexpr int CHORD_ROOT[8] = {60, 57, 53, 55, 60, 57, 53, 55};
constexpr int CHORD_MINOR[8] = {0, 1, 0, 0, 0, 1, 0, 0};

// Jingle Bells melody, one note per beat (4 beats per bar), MIDI note or -1
// for a rest: E E E - | E E E - | E G C D | E - - - | F F F F | F E E E |
// E D D E | D - G -.
constexpr int MELODY[8][4] = {
    { 76, 76, 76, -1 },
    { 76, 76, 76, -1 },
    { 76, 79, 72, 74 },
    { 76, -1, -1, -1 },
    { 77, 77, 77, 77 },
    { 77, 76, 76, 76 },
    { 76, 74, 74, 76 },
    { 74, -1, 79, -1 },
};

volatile int g_stop = 0;
int g_port = -1;
SceUID g_th = -1;

struct Voice {
    float phase;
    float inc;
    float env;
    float env_decay;
    float amp;
    int wave;   // 0 = square 50%, 1 = pulse 25%, 2 = saw, 3 = sine bell
};

static inline float note_freq(int midi) {
    return 440.0f * powf(2.0f, (float)(midi - 69) / 12.0f);
}

static inline float voice_sample(Voice &v) {
    float s;
    switch (v.wave) {
        case 0:  s = (v.phase < 0.5f) ? 1.0f : -1.0f; break;
        case 1:  s = (v.phase < 0.25f) ? 1.0f : -1.0f; break;
        case 3:  s = sinf(v.phase * PI2); break;
        default: s = 2.0f * v.phase - 1.0f; break;
    }
    float out = s * v.env * v.amp;
    v.phase += v.inc;
    if (v.phase >= 1.0f) v.phase -= 1.0f;
    v.env *= v.env_decay;
    return out;
}

struct Renderer {
    Voice arp0, arp1, bass, bell;
    float kickPh, kickEnv;
    float snarePh, snareEnv;
    float hatEnv;
    float sleighEnv;
    float prevNoise;
    uint32_t noise;
    float lpL, lpR;
    int tick_in_row;
    int row;
    int frames_to_tick;

    void reset() {
        memset(this, 0, sizeof(*this));
        arp0.wave = 0; arp0.amp = 0.12f; arp0.env = 1.0f;
        arp1.wave = 1; arp1.amp = 0.06f; arp1.env = 1.0f;
        bass.wave = 2; bass.amp = 0.19f; bass.env = 0.0f;
        bell.wave = 3; bell.amp = 0.30f; bell.env = 0.0f;
        arp0.env_decay = expf(-1.0f / (float)SR / 0.32f);
        arp1.env_decay = arp0.env_decay;
        bass.env_decay = expf(-1.0f / (float)SR / 0.20f);
        bell.env_decay = expf(-1.0f / (float)SR / 0.55f);
        noise = 0x1234567u;
    }

    void trigger_kick() { kickPh = 0.0f; kickEnv = 1.0f; }
    void trigger_snare(float level) { snarePh = 0.0f; snareEnv = level; }
    void trigger_hat(float level) { hatEnv = level; }
    void trigger_sleigh(float level) { sleighEnv = level; }

    void start_row(int r, int bar) {
        int root = CHORD_ROOT[bar];
        int third = CHORD_MINOR[bar] ? 3 : 4;

        // Pluck envelope on both arp voices at each 16th-note row.
        arp0.env = 1.0f;
        arp1.env = 1.0f;

        // Jingle Bells melody: trigger the bell voice on each beat.
        if ((r & 3) == 0) {
            int note = MELODY[bar][r >> 2];
            if (note >= 0) {
                bell.inc = note_freq(note) / (float)SR;
                bell.env = 1.0f;
            }
        }

        // Sleigh bells on every eighth note, accent on the off-beat.
        if ((r & 1) == 0) trigger_sleigh(((r & 2) == 0) ? 0.55f : 0.95f);

        // Octave-bouncing saw bass on every other row.
        if ((r & 1) == 0) {
            int octave = ((r >> 1) & 1) ? 12 : 0;
            bass.inc = note_freq(root - 12 + octave) / (float)SR;
            bass.env = 1.0f;
        }

        // Drums stay out for the first 2 bars (arp + bass only) so their
        // entry at bar 3 is clear. Bar 2 ends with a rising snare fill.
        if (bar == 1 && r >= 13) {
            trigger_snare(0.45f + 0.15f * (float)(r - 13));
        } else if (bar >= 2) {
            // Kick on 0/8/10, snare on 4/12, hats on 8th notes.
            if (r == 0 || r == 8 || r == 10) trigger_kick();
            if (r == 4 || r == 12) trigger_snare(1.0f);
            if ((r & 1) == 0) trigger_hat((r & 3) == 2 ? 0.95f : 0.55f);
        }

        // Arpeggio chord tones for this tick (set again below per tick).
        (void)third;
        (void)root;
    }

    void do_tick() {
        int bar = (row / BAR_ROWS) & 7;
        int r = row % BAR_ROWS;
        if (tick_in_row == 0) start_row(r, bar);

        int root = CHORD_ROOT[bar];
        int third = CHORD_MINOR[bar] ? 3 : 4;
        int step0 = (tick_in_row + row) & 3;
        int step1 = (tick_in_row + row + 2) & 3;
        int semi0 = (step0 == 0) ? 0 : (step0 == 1) ? third : (step0 == 2) ? 7 : 12;
        int semi1 = (step1 == 0) ? 12 : (step1 == 1) ? 7 : (step1 == 2) ? third : 0;
        arp0.inc = note_freq(root + 12 + semi0) / (float)SR;
        arp1.inc = note_freq(root + 12 + semi1) / (float)SR;

        tick_in_row++;
        if (tick_in_row >= SPEED) {
            tick_in_row = 0;
            row++;
            if (row >= TOTAL_ROWS) row = 0;
        }
    }

    void render(int16_t *out, int frames) {
        for (int i = 0; i < frames; i++) {
            if (frames_to_tick == 0) { do_tick(); frames_to_tick = TICK_FRAMES; }
            frames_to_tick--;

            float l = 0.0f, r = 0.0f;

            float a0 = voice_sample(arp0);
            float a1 = voice_sample(arp1);
            float bs = voice_sample(bass);
            float bl = voice_sample(bell);
            l += a0 + a1 * 0.70f + bs + bl;
            r += a0 + a1 * 0.40f + bs + bl * 0.85f;

            // Kick: sine with a falling pitch, short decay.
            if (kickEnv > 0.001f) {
                float f = 45.0f + 115.0f * kickEnv * kickEnv;
                kickPh += f / (float)SR;
                if (kickPh >= 1.0f) kickPh -= 1.0f;
                float k = sinf(kickPh * PI2) * kickEnv * 0.55f;
                l += k; r += k;
                kickEnv *= 0.9991f;
            }

            // Shared white noise for snare and hats.
            noise ^= noise << 13;
            noise ^= noise >> 17;
            noise ^= noise << 5;
            float n = (float)(int32_t)noise / 2147483648.0f;

            if (snareEnv > 0.001f) {
                snarePh += 185.0f / (float)SR;
                if (snarePh >= 1.0f) snarePh -= 1.0f;
                float sn = (n * 0.30f + sinf(snarePh * PI2) * 0.14f) * snareEnv;
                l += sn; r += sn;
                snareEnv *= 0.9988f;
            }

            if (hatEnv > 0.001f) {
                float hp = (n - prevNoise) * 0.5f;
                float ht = hp * hatEnv * 0.16f;
                l += ht * 0.7f; r += ht;
                hatEnv *= 0.9975f;
            }

            // Sleigh bells: louder, brighter high-passed noise, fast decay.
            if (sleighEnv > 0.001f) {
                float shp = (n - prevNoise);
                float sl = shp * sleighEnv * 0.13f;
                l += sl * 0.75f; r += sl;
                sleighEnv *= 0.9935f;
            }
            prevNoise = n;

            // Gentle one-pole low-pass to soften the square/pulse edges.
            lpL += (l - lpL) * 0.60f;
            lpR += (r - lpR) * 0.60f;
            float ol = lpL, orr = lpR;
            if (ol > 1.0f) ol = 1.0f; else if (ol < -1.0f) ol = -1.0f;
            if (orr > 1.0f) orr = 1.0f; else if (orr < -1.0f) orr = -1.0f;
            out[2 * i] = (int16_t)(ol * 30000.0f);
            out[2 * i + 1] = (int16_t)(orr * 30000.0f);
        }
    }
};

void music_log(const char *msg) {
    wx86_vita_progress(msg);
}

int music_thread(SceSize, void *) {
    Renderer rd;
    rd.reset();
    alignas(64) int16_t buf[GRAIN * 2];
    int errs = 0;
    while (!g_stop) {
        rd.render(buf, GRAIN);
        int rc = sceAudioOutOutput(g_port, buf);
        if (rc < 0) {
            if (errs == 0) {
                char m[128];
                snprintf(m, sizeof m, "cracktro_music: sceAudioOutOutput ECHEC rc=0x%08x", (unsigned)rc);
                music_log(m);
            }
            errs++;
            if (errs >= 4) sceKernelDelayThread(10000);
        }
    }
    return 0;
}

} // namespace

extern "C" int rasterkid_music_start(void) {
    if (g_th >= 0) return 1;
    g_stop = 0;
    g_port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_BGM, GRAIN, SR,
                                 SCE_AUDIO_OUT_MODE_STEREO);
    if (g_port < 0) {
        char m[128];
        snprintf(m, sizeof m, "cracktro_music: sceAudioOutOpenPort ECHEC rc=0x%08x", (unsigned)g_port);
        music_log(m);
        g_port = -1;
        return 0;
    }
    int vol[2] = {SCE_AUDIO_VOLUME_0DB, SCE_AUDIO_VOLUME_0DB};
    sceAudioOutSetVolume(g_port,
        (SceAudioOutChannelFlag)(SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH), vol);
    SceUID th = sceKernelCreateThread("cracktro_music", music_thread, 0x10000100, 0x8000, 0, 0, nullptr);
    if (th < 0) {
        char m[128];
        snprintf(m, sizeof m, "cracktro_music: CreateThread ECHEC rc=0x%08x", (unsigned)th);
        music_log(m);
        sceAudioOutReleasePort(g_port);
        g_port = -1;
        return 0;
    }
    g_th = th;
    int rc = sceKernelStartThread(th, 0, nullptr);
    if (rc < 0) {
        char m[128];
        snprintf(m, sizeof m, "cracktro_music: StartThread ECHEC rc=0x%08x", (unsigned)rc);
        music_log(m);
        sceKernelDeleteThread(th);
        g_th = -1;
        sceAudioOutReleasePort(g_port);
        g_port = -1;
        return 0;
    }
    char m[160];
    snprintf(m, sizeof m,
             "cracktro_music: start (BGM port=%d, %d Hz stereo, 125 BPM, Jingle Bells Xmas loop, sleigh bells, drums enter bar 3)",
             g_port, SR);
    music_log(m);
    return 1;
}

extern "C" void rasterkid_music_stop(void) {
    g_stop = 1;
    if (g_th >= 0) {
        SceUInt tmo = 1000000;
        int rc = sceKernelWaitThreadEnd(g_th, nullptr, &tmo);
        if (rc >= 0) {
            sceKernelDeleteThread(g_th);
            music_log("cracktro_music: thread stopped");
        } else {
            char m[128];
            snprintf(m, sizeof m, "cracktro_music: WaitThreadEnd timeout rc=0x%08x", (unsigned)rc);
            music_log(m);
            g_th = -1;
            return;   // port stays open: thread may still write to it
        }
        g_th = -1;
    }
    if (g_port >= 0) {
        sceAudioOutOutput(g_port, nullptr);
        sceAudioOutReleasePort(g_port);
        char m[128];
        snprintf(m, sizeof m, "cracktro_music: port %d drained and released", g_port);
        music_log(m);
        g_port = -1;
    }
}

#else

extern "C" int rasterkid_music_start(void) { return 0; }
extern "C" void rasterkid_music_stop(void) {}

#endif
