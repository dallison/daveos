// SPDX-License-Identifier: Apache-2.0
// Doom sound and music for DaveOS /dev/pcm0 (HDMI MAI on the Pi,
// virtio-sound in the QEMU HDMI session). Mixes DMX SFX and MUS/MIDI
// to 48 kHz S16LE stereo.

#include "config.h"
#include "doomfeatures.h"
#include "doomtype.h"
#include "i_sound.h"
#include "w_wad.h"
#include "z_zone.h"

#include "dev/pcm_abi.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define NUM_SFX_CHANNELS 16
#define NUM_MUSIC_VOICES 32
#define OUT_RATE 48000
#define MIX_FRAMES 512
#define MUS_HZ 140
#define MAX_MIDI_TRACKS 32
#define MUSIC_NONE 0
#define MUSIC_MUS 1
#define MUSIC_MIDI 2

typedef struct {
  uint8_t* samples;
  int len;
  int rate;
  uint32_t pos_fp;
  uint32_t step_fp;
  int vol_l;
  int vol_r;
  int lp;
  int fade;
} sfx_channel_t;

typedef struct {
  uint8_t* data;
  int len;
} song_t;

typedef struct {
  int active;
  int ch;
  int note;
  int vol;
  int env;
  int release;
  int perc;
  int perc_age;
  int noise_lp;
  uint32_t phase;
  uint32_t step;
} music_voice_t;

typedef struct {
  int pos;
  int end;
  uint32_t tick;
  uint8_t running;
  int done;
} midi_track_t;

int use_libsamplerate = 0;
float libsamplerate_scale = 0.65f;
char* timidity_cfg_path = "";
char* gus_patch_path = "";
unsigned int gus_ram_kb = 1024;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t g_thread;
static int g_thread_ok = 0;
static volatile int g_run = 0;
static int g_pcm_fd = -1;
static int g_sound_ok = 0;
static boolean g_use_sfx_prefix = true;

static sfx_channel_t g_sfx[NUM_SFX_CHANNELS];

static song_t* g_song = NULL;
static int g_mus_score = 0;
static int g_mus_end = 0;
static int g_mus_pos = 0;
static int g_mus_playing = 0;
static int g_mus_paused = 0;
static int g_mus_loop = 0;
static int g_mus_vol = 64;
static int g_mus_delay = 0;
static int g_mus_chan_vol[16];
static music_voice_t g_voice[NUM_MUSIC_VOICES];
static uint32_t g_mus_frac = 0;
static uint32_t g_noise = 1;
static int g_music_kind = MUSIC_NONE;
static midi_track_t g_midi_track[MAX_MIDI_TRACKS];
static int g_midi_ntracks = 0;
static int g_midi_division = 96;
static uint32_t g_midi_tempo = 500000;
static uint32_t g_midi_tick = 0;
static uint64_t g_midi_sample_acc = 0;
static int g_midi_chan_vol[16];

static const uint32_t kNoteStep[128] = {
    0x000b29a6, 0x000bd392, 0x000c879a, 0x000d4656, 0x000e1069, 0x000ee680,
    0x000fc953, 0x0010b9a2, 0x0011b83c, 0x0012c5f9, 0x0013e3c0, 0x00151285,
    0x0016534c, 0x0017a725, 0x00190f34, 0x001a8cac, 0x001c20d2, 0x001dcd01,
    0x001f92a6, 0x00217345, 0x00237078, 0x00258bf2, 0x0027c780, 0x002a250b,
    0x002ca698, 0x002f4e4b, 0x00321e68, 0x00351958, 0x003841a5, 0x003b9a03,
    0x003f254d, 0x0042e68a, 0x0046e0f0, 0x004b17e4, 0x004f8f01, 0x00544a17,
    0x00594d30, 0x005e9c96, 0x00643cd1, 0x006a32b0, 0x0070834b, 0x00773407,
    0x007e4a9b, 0x0085cd15, 0x008dc1e0, 0x00962fc9, 0x009f1e02, 0x00a8942e,
    0x00b29a61, 0x00bd392c, 0x00c879a3, 0x00d46561, 0x00e10697, 0x00ee680e,
    0x00fc9536, 0x010b9a2a, 0x011b83c1, 0x012c5f92, 0x013e3c05, 0x0151285c,
    0x016534c3, 0x017a7259, 0x0190f346, 0x01a8cac3, 0x01c20d2e, 0x01dcd01d,
    0x01f92a6c, 0x02173455, 0x02370783, 0x0258bf25, 0x027c780b, 0x02a250b9,
    0x02ca6986, 0x02f4e4b3, 0x0321e68d, 0x03519586, 0x03841a5d, 0x03b9a03a,
    0x03f254d9, 0x042e68ab, 0x046e0f06, 0x04b17e4b, 0x04f8f016, 0x0544a173,
    0x0594d30d, 0x05e9c967, 0x0643cd1a, 0x06a32b0c, 0x070834ba, 0x07734074,
    0x07e4a9b2, 0x085cd157, 0x08dc1e0d, 0x0962fc96, 0x09f1e02d, 0x0a8942e6,
    0x0b29a61a, 0x0bd392cf, 0x0c879a35, 0x0d465619, 0x0e106974, 0x0ee680e9,
    0x0fc95364, 0x10b9a2ae, 0x11b83c1a, 0x12c5f92c, 0x13e3c05a, 0x151285cd,
    0x16534c34, 0x17a7259f, 0x190f346a, 0x1a8cac33, 0x1c20d2e8, 0x1dcd01d2,
    0x1f92a6c8, 0x2173455d, 0x23707834, 0x258bf258, 0x27c780b4, 0x2a250b9b,
    0x2ca69869, 0x2f4e4b3f, 0x321e68d4, 0x35195867, 0x3841a5d0, 0x3b9a03a5,
    0x3f254d90, 0x42e68abb,
};

static const int16_t kSine[256] = {
    0, 804, 1608, 2410, 3212, 4011, 4808, 5602,
    6393, 7179, 7962, 8739, 9512, 10278, 11039, 11793,
    12539, 13279, 14010, 14732, 15446, 16151, 16846, 17530,
    18204, 18868, 19519, 20159, 20787, 21403, 22005, 22594,
    23170, 23731, 24279, 24811, 25329, 25832, 26319, 26790,
    27245, 27683, 28105, 28510, 28898, 29268, 29621, 29956,
    30273, 30571, 30852, 31113, 31356, 31580, 31785, 31971,
    32137, 32285, 32412, 32521, 32609, 32678, 32728, 32757,
    32767, 32757, 32728, 32678, 32609, 32521, 32412, 32285,
    32137, 31971, 31785, 31580, 31356, 31113, 30852, 30571,
    30273, 29956, 29621, 29268, 28898, 28510, 28105, 27683,
    27245, 26790, 26319, 25832, 25329, 24811, 24279, 23731,
    23170, 22594, 22005, 21403, 20787, 20159, 19519, 18868,
    18204, 17530, 16846, 16151, 15446, 14732, 14010, 13279,
    12539, 11793, 11039, 10278, 9512, 8739, 7962, 7179,
    6393, 5602, 4808, 4011, 3212, 2410, 1608, 804,
    0, -804, -1608, -2410, -3212, -4011, -4808, -5602,
    -6393, -7179, -7962, -8739, -9512, -10278, -11039, -11793,
    -12539, -13279, -14010, -14732, -15446, -16151, -16846, -17530,
    -18204, -18868, -19519, -20159, -20787, -21403, -22005, -22594,
    -23170, -23731, -24279, -24811, -25329, -25832, -26319, -26790,
    -27245, -27683, -28105, -28510, -28898, -29268, -29621, -29956,
    -30273, -30571, -30852, -31113, -31356, -31580, -31785, -31971,
    -32137, -32285, -32412, -32521, -32609, -32678, -32728, -32757,
    -32767, -32757, -32728, -32678, -32609, -32521, -32412, -32285,
    -32137, -31971, -31785, -31580, -31356, -31113, -30852, -30571,
    -30273, -29956, -29621, -29268, -28898, -28510, -28105, -27683,
    -27245, -26790, -26319, -25832, -25329, -24811, -24279, -23731,
    -23170, -22594, -22005, -21403, -20787, -20159, -19519, -18868,
    -18204, -17530, -16846, -16151, -15446, -14732, -14010, -13279,
    -12539, -11793, -11039, -10278, -9512, -8739, -7962, -7179,
    -6393, -5602, -4808, -4011, -3212, -2410, -1608, -804,
};

static uint32_t note_step(int note) {
  if (note < 0) {
    note = 0;
  }
  if (note > 127) {
    note = 127;
  }
  return kNoteStep[note];
}

static int16_t clip16(int v) {
  if (v > 32767) {
    return 32767;
  }
  if (v < -32768) {
    return -32768;
  }
  return (int16_t)v;
}

static int soft_clip(int v) {
  if (v > 28000) {
    v = 28000 + (v - 28000) / 4;
  } else if (v < -28000) {
    v = -28000 + (v + 28000) / 4;
  }
  return clip16(v);
}

static int sine_sample(uint32_t phase) {
  uint32_t idx = phase >> 24;
  uint32_t frac = (phase >> 16) & 0xff;
  int a = kSine[idx];
  int b = kSine[(idx + 1) & 255];
  return a + (((b - a) * (int)frac) >> 8);
}

static void stop_sfx_locked(int ch) {
  if (ch < 0 || ch >= NUM_SFX_CHANNELS) {
    return;
  }
  free(g_sfx[ch].samples);
  memset(&g_sfx[ch], 0, sizeof(g_sfx[ch]));
}

static void reset_voices(void) {
  int i;
  memset(g_voice, 0, sizeof(g_voice));
  for (i = 0; i < 16; i++) {
    g_mus_chan_vol[i] = 100;
    g_midi_chan_vol[i] = 100;
  }
}

static void release_note(int ch, int note) {
  int i;
  for (i = 0; i < NUM_MUSIC_VOICES; i++) {
    if (g_voice[i].active && g_voice[i].ch == ch && g_voice[i].note == note) {
      g_voice[i].release = 1;
    }
  }
}

static void release_channel(int ch) {
  int i;
  for (i = 0; i < NUM_MUSIC_VOICES; i++) {
    if (g_voice[i].active && g_voice[i].ch == ch) {
      g_voice[i].release = 1;
    }
  }
}

static void start_note(int ch, int note, int vol, int perc) {
  int i;
  int slot = -1;
  int quiet = 0;
  if (vol < 0) {
    vol = 0;
  }
  if (vol > 127) {
    vol = 127;
  }
  /* Retrigger by releasing the old voice and starting a fresh one so the
   * mix does not jump from a loud sample to silence. */
  release_note(ch, note);
  for (i = 0; i < NUM_MUSIC_VOICES; i++) {
    if (!g_voice[i].active) {
      slot = i;
      break;
    }
  }
  if (slot < 0) {
    slot = 0;
    quiet = g_voice[0].env;
    for (i = 1; i < NUM_MUSIC_VOICES; i++) {
      if (g_voice[i].release && g_voice[i].env < quiet) {
        quiet = g_voice[i].env;
        slot = i;
      }
    }
    if (!g_voice[slot].release) {
      for (i = 1; i < NUM_MUSIC_VOICES; i++) {
        if (g_voice[i].env < quiet) {
          quiet = g_voice[i].env;
          slot = i;
        }
      }
    }
  }
  g_voice[slot].active = 1;
  g_voice[slot].ch = ch;
  g_voice[slot].note = note;
  g_voice[slot].vol = vol;
  g_voice[slot].env = 0;
  g_voice[slot].release = 0;
  g_voice[slot].perc = perc;
  g_voice[slot].perc_age = 0;
  g_voice[slot].noise_lp = 0;
  g_voice[slot].phase = 0;
  g_voice[slot].step = note_step(perc ? 36 : note);
}

static int mus_read_delay(void) {
  int delay = 0;
  int b;
  if (g_song == NULL) {
    return 0;
  }
  do {
    if (g_mus_pos >= g_mus_end) {
      return 0;
    }
    b = g_song->data[g_mus_pos++];
    delay = (delay << 7) | (b & 0x7f);
  } while ((b & 0x80) != 0);
  return delay;
}

static void mus_event(void) {
  int desc;
  int ch;
  int type;
  int last;
  int note;
  int vol;
  if (g_song == NULL || g_mus_pos >= g_mus_end) {
    g_mus_playing = 0;
    return;
  }
  desc = g_song->data[g_mus_pos++];
  last = desc & 0x80;
  type = desc & 0x70;
  ch = desc & 0x0f;
  switch (type) {
    case 0x00:
      if (g_mus_pos < g_mus_end) {
        note = g_song->data[g_mus_pos++] & 0x7f;
        release_note(ch, note);
      }
      break;
    case 0x10:
      if (g_mus_pos < g_mus_end) {
        note = g_song->data[g_mus_pos++];
        vol = g_mus_chan_vol[ch];
        if ((note & 0x80) != 0 && g_mus_pos < g_mus_end) {
          vol = g_song->data[g_mus_pos++] & 0x7f;
          g_mus_chan_vol[ch] = vol;
        }
        note &= 0x7f;
        start_note(ch, note, vol, ch == 15);
      }
      break;
    case 0x20:
      if (g_mus_pos < g_mus_end) {
        g_mus_pos++;
      }
      break;
    case 0x30:
      if (g_mus_pos < g_mus_end) {
        int ctrl = g_song->data[g_mus_pos++] & 0x7f;
        if (ctrl == 10 || ctrl == 11 || ctrl == 14) {
          release_channel(ch);
        }
      }
      break;
    case 0x40:
      if (g_mus_pos + 1 < g_mus_end) {
        int ctrl = g_song->data[g_mus_pos++] & 0x7f;
        int val = g_song->data[g_mus_pos++] & 0x7f;
        if (ctrl == 3) {
          g_mus_chan_vol[ch] = val;
        } else if (ctrl == 4) {
          release_channel(ch);
        }
      }
      break;
    case 0x60:
      if (g_mus_loop) {
        g_mus_pos = g_mus_score;
        reset_voices();
      } else {
        g_mus_playing = 0;
      }
      last = 0;
      break;
    default:
      g_mus_playing = 0;
      last = 0;
      break;
  }
  if (last) {
    g_mus_delay = mus_read_delay();
  }
}

static void mus_tick(void) {
  int guard = 0;
  if (!g_mus_playing || g_mus_paused) {
    return;
  }
  if (g_mus_delay > 0) {
    g_mus_delay--;
    return;
  }
  do {
    mus_event();
    guard++;
  } while (g_mus_playing && g_mus_delay == 0 && g_mus_pos < g_mus_end &&
           guard < 64);
}

static uint16_t be16(const uint8_t* p) {
  return (uint16_t)((p[0] << 8) | p[1]);
}

static uint32_t be32(const uint8_t* p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) |
         p[3];
}

static uint32_t midi_vlq(midi_track_t* t) {
  uint32_t v = 0;
  int n = 0;
  if (g_song == NULL) {
    return 0;
  }
  while (t->pos < t->end && n < 4) {
    uint8_t b = g_song->data[t->pos++];
    v = (v << 7) | (uint32_t)(b & 0x7f);
    n++;
    if ((b & 0x80) == 0) {
      break;
    }
  }
  return v;
}

static void midi_note_on(int ch, int note, int vel) {
  int vol;
  if (ch < 0 || ch > 15) {
    return;
  }
  if (vel <= 0) {
    release_note(ch, note);
    return;
  }
  vol = (vel * g_midi_chan_vol[ch]) / 127;
  start_note(ch, note, vol, ch == 9);
}

static void midi_event(midi_track_t* t) {
  uint8_t status;
  uint8_t d1 = 0;
  uint8_t d2 = 0;
  int ch;
  int type;
  if (g_song == NULL || t->pos >= t->end) {
    t->done = 1;
    return;
  }
  status = g_song->data[t->pos];
  if (status < 0x80) {
    if (t->running < 0x80) {
      t->done = 1;
      return;
    }
    status = t->running;
  } else {
    t->pos++;
    if (status < 0xf0) {
      t->running = status;
    }
  }
  if (status == 0xff) {
    uint8_t meta;
    uint32_t len;
    if (t->pos >= t->end) {
      t->done = 1;
      return;
    }
    meta = g_song->data[t->pos++];
    len = midi_vlq(t);
    if (meta == 0x2f) {
      t->done = 1;
      t->pos = t->end;
      return;
    }
    if (meta == 0x51 && len >= 3 && t->pos + 2 < t->end) {
      g_midi_tempo = ((uint32_t)g_song->data[t->pos] << 16) |
                     ((uint32_t)g_song->data[t->pos + 1] << 8) |
                     g_song->data[t->pos + 2];
      if (g_midi_tempo == 0) {
        g_midi_tempo = 500000;
      }
    }
    t->pos += (int)len;
    if (t->pos > t->end) {
      t->pos = t->end;
      t->done = 1;
    }
    return;
  }
  if (status == 0xf0 || status == 0xf7) {
    uint32_t len = midi_vlq(t);
    t->pos += (int)len;
    if (t->pos > t->end) {
      t->pos = t->end;
      t->done = 1;
    }
    return;
  }
  type = status & 0xf0;
  ch = status & 0x0f;
  if (type == 0xc0 || type == 0xd0) {
    if (t->pos < t->end) {
      d1 = g_song->data[t->pos++];
    }
  } else {
    if (t->pos < t->end) {
      d1 = g_song->data[t->pos++];
    }
    if (t->pos < t->end) {
      d2 = g_song->data[t->pos++];
    }
  }
  if (type == 0x80) {
    release_note(ch, d1 & 0x7f);
  } else if (type == 0x90) {
    midi_note_on(ch, d1 & 0x7f, d2 & 0x7f);
  } else if (type == 0xb0) {
    if ((d1 & 0x7f) == 7) {
      g_midi_chan_vol[ch] = d2 & 0x7f;
    } else if ((d1 & 0x7f) == 123 || (d1 & 0x7f) == 120) {
      release_channel(ch);
    }
  }
}

static int midi_load(song_t* song) {
  int pos;
  int hdrlen;
  int ntrks;
  int i;
  if (song == NULL || song->len < 14 || memcmp(song->data, "MThd", 4) != 0) {
    return 0;
  }
  g_song = song;
  hdrlen = (int)be32(song->data + 4);
  ntrks = be16(song->data + 10);
  g_midi_division = be16(song->data + 12);
  if (hdrlen < 6 || ntrks <= 0 || ntrks > MAX_MIDI_TRACKS ||
      (g_midi_division & 0x8000) != 0 || g_midi_division == 0) {
    return 0;
  }
  pos = 8 + hdrlen;
  g_midi_ntracks = 0;
  for (i = 0; i < ntrks; i++) {
    int trklen;
    if (pos + 8 > song->len || memcmp(song->data + pos, "MTrk", 4) != 0) {
      return 0;
    }
    trklen = (int)be32(song->data + pos + 4);
    if (trklen < 0 || pos + 8 + trklen > song->len) {
      return 0;
    }
    g_midi_track[g_midi_ntracks].pos = pos + 8;
    g_midi_track[g_midi_ntracks].end = pos + 8 + trklen;
    g_midi_track[g_midi_ntracks].tick = 0;
    g_midi_track[g_midi_ntracks].running = 0;
    g_midi_track[g_midi_ntracks].done = 0;
    g_midi_track[g_midi_ntracks].tick = midi_vlq(&g_midi_track[g_midi_ntracks]);
    g_midi_ntracks++;
    pos += 8 + trklen;
  }
  g_midi_tempo = 500000;
  g_midi_tick = 0;
  g_midi_sample_acc = 0;
  reset_voices();
  return g_midi_ntracks > 0;
}

static void midi_tick(void) {
  int i;
  int live = 0;
  int guard;
  if (!g_mus_playing || g_mus_paused || g_song == NULL) {
    return;
  }
  for (i = 0; i < g_midi_ntracks; i++) {
    midi_track_t* t = &g_midi_track[i];
    guard = 0;
    while (!t->done && t->tick <= g_midi_tick && guard < 64) {
      midi_event(t);
      if (!t->done) {
        t->tick += midi_vlq(t);
      }
      guard++;
    }
    if (!t->done) {
      live = 1;
    }
  }
  if (!live) {
    if (g_mus_loop) {
      midi_load(g_song);
      g_mus_playing = 1;
    } else {
      g_mus_playing = 0;
    }
    return;
  }
  g_midi_tick++;
}

static int sfx_sample(sfx_channel_t* c) {
  int idx = (int)(c->pos_fp >> 16);
  int frac = (int)(c->pos_fp & 0xffff);
  int s0;
  int s1;
  int sample;
  int alpha;
  if (idx >= c->len) {
    return 0;
  }
  s0 = ((int)c->samples[idx] - 128) << 8;
  if (idx + 1 < c->len) {
    s1 = ((int)c->samples[idx + 1] - 128) << 8;
  } else {
    s1 = s0;
  }
  sample = s0 + (((s1 - s0) * frac) >> 16);
  /* One-pole low-pass at half the original sample rate, matching the
   * chocolate-doom upsample filter that removes nearest-neighbour hiss. */
  if (c->rate > 0) {
    alpha = (int)((256ll * ((314 * c->rate) / 100)) /
                  (OUT_RATE + (314 * c->rate) / 100));
    if (alpha < 16) {
      alpha = 16;
    }
    if (alpha > 240) {
      alpha = 240;
    }
    c->lp += ((sample - c->lp) * alpha) >> 8;
    sample = c->lp;
  }
  if (c->fade < 32767) {
    c->fade += 1024;
    if (c->fade > 32767) {
      c->fade = 32767;
    }
    sample = (sample * c->fade) >> 15;
  }
  if ((int)(c->pos_fp >> 16) + 64 >= c->len) {
    int remain = c->len - (int)(c->pos_fp >> 16);
    if (remain < 0) {
      remain = 0;
    }
    sample = (sample * remain) / 64;
  }
  return sample;
}

static int drum_sample(music_voice_t* v) {
  int sample = 0;
  int decay;
  int noise;
  int len = 2000;
  int hp;
  g_noise = g_noise * 1664525u + 1013904223u;
  noise = (int)((g_noise >> 16) & 0xff) - 128;
  v->noise_lp += (noise - v->noise_lp) >> 2;
  hp = noise - v->noise_lp;
  switch (v->note) {
    case 35:
    case 36: /* kick */
      len = 3600;
      decay = len - v->perc_age;
      if (decay < 0) {
        decay = 0;
      }
      sample = (sine_sample(v->phase) * 10000) >> 15;
      v->phase += v->step;
      if (v->step > 0x00200000u) {
        v->step -= v->step >> 8;
      }
      sample = (sample * decay) / len;
      break;
    case 38:
    case 40: /* snare */
      len = 2200;
      decay = len - v->perc_age;
      if (decay < 0) {
        decay = 0;
      }
      sample = noise * 28 + ((sine_sample(v->phase) * 3500) >> 15);
      v->phase += note_step(50);
      sample = (sample * decay) / len;
      break;
    case 42:
    case 44: /* closed hat */
      len = 700;
      decay = len - v->perc_age;
      if (decay < 0) {
        decay = 0;
      }
      sample = hp * 18;
      sample = (sample * decay) / len;
      break;
    case 46: /* open hat */
      len = 2800;
      decay = len - v->perc_age;
      if (decay < 0) {
        decay = 0;
      }
      sample = hp * 12;
      sample = (sample * decay) / len;
      break;
    default: /* toms, cymbals, the rest */
      len = (v->note >= 49) ? 3200 : 2400;
      decay = len - v->perc_age;
      if (decay < 0) {
        decay = 0;
      }
      if (v->note >= 49) {
        sample = hp * 14;
      } else {
        sample = (sine_sample(v->phase) * 7000) >> 15;
        v->phase += v->step;
      }
      sample = (sample * decay) / len;
      break;
  }
  v->perc_age++;
  if (v->perc_age >= len) {
    v->release = 1;
  }
  return sample;
}

static int mix_music_voice(music_voice_t* v) {
  int sample;
  int amp;
  if (!v->active) {
    return 0;
  }
  if (v->release) {
    v->env -= v->perc ? 2400 : 220;
    if (v->env <= 0) {
      v->active = 0;
      v->env = 0;
      return 0;
    }
  } else if (v->env < 32767) {
    v->env += 1400;
    if (v->env > 32767) {
      v->env = 32767;
    }
  }
  if (v->perc) {
    sample = drum_sample(v);
  } else {
    sample = (sine_sample(v->phase) * 9000) >> 15;
    v->phase += v->step;
  }
  sample = (sample * v->env) >> 15;
  amp = (v->vol * g_mus_vol) / 127;
  return (sample * amp) / 127;
}

static void mix_frame(int* left, int* right) {
  int ch;
  int l = 0;
  int r = 0;
  for (ch = 0; ch < NUM_SFX_CHANNELS; ch++) {
    sfx_channel_t* c = &g_sfx[ch];
    int sample;
    if (c->samples == NULL || c->len <= 0) {
      continue;
    }
    if ((int)(c->pos_fp >> 16) >= c->len) {
      continue;
    }
    sample = sfx_sample(c);
    l += (sample * c->vol_l) / 127;
    r += (sample * c->vol_r) / 127;
    c->pos_fp += c->step_fp;
  }
  if (g_mus_playing && !g_mus_paused) {
    if (g_music_kind == MUSIC_MIDI) {
      g_midi_sample_acc += (uint64_t)g_midi_division * 1000000ull;
      while (g_midi_sample_acc >= (uint64_t)OUT_RATE * g_midi_tempo) {
        g_midi_sample_acc -= (uint64_t)OUT_RATE * g_midi_tempo;
        midi_tick();
      }
    } else {
      g_mus_frac += MUS_HZ;
      while (g_mus_frac >= OUT_RATE) {
        g_mus_frac -= OUT_RATE;
        mus_tick();
      }
    }
    for (ch = 0; ch < NUM_MUSIC_VOICES; ch++) {
      int sample = mix_music_voice(&g_voice[ch]);
      l += sample;
      r += sample;
    }
  }
  *left = l;
  *right = r;
}

static void* audio_thread(void* arg) {
  int16_t buf[MIX_FRAMES * 2];
  (void)arg;
  while (g_run) {
    int i;
    pthread_mutex_lock(&g_lock);
    for (i = 0; i < MIX_FRAMES; i++) {
      int left;
      int right;
      mix_frame(&left, &right);
      buf[i * 2] = (int16_t)soft_clip(left);
      buf[i * 2 + 1] = (int16_t)soft_clip(right);
    }
    for (i = 0; i < NUM_SFX_CHANNELS; i++) {
      sfx_channel_t* c = &g_sfx[i];
      if (c->samples != NULL && (int)(c->pos_fp >> 16) >= c->len) {
        stop_sfx_locked(i);
      }
    }
    pthread_mutex_unlock(&g_lock);
    if (g_pcm_fd >= 0) {
      const uint8_t* p = (const uint8_t*)buf;
      size_t left = sizeof(buf);
      while (left > 0 && g_run) {
        ssize_t n = write(g_pcm_fd, p, left);
        if (n < 0) {
          if (errno == EINTR) {
            continue;
          }
          break;
        }
        if (n == 0) {
          break;
        }
        p += n;
        left -= (size_t)n;
      }
    }
  }
  return NULL;
}

static int open_pcm(void) {
  int tries;
  struct DaveOsPcmParams params;
  for (tries = 0; tries < 40; tries++) {
    g_pcm_fd = open("/dev/pcm0", O_WRONLY);
    if (g_pcm_fd >= 0) {
      break;
    }
    usleep(50000);
  }
  if (g_pcm_fd < 0) {
    fprintf(stderr, "doom: cannot open /dev/pcm0\n");
    return 0;
  }
  memset(&params, 0, sizeof(params));
  if (ioctl(g_pcm_fd, DAVEOS_PCM_GET_PARAMS, &params) == 0) {
    if (params.rate != OUT_RATE || params.channels != 2 ||
        params.format != DAVEOS_PCM_FORMAT_S16LE) {
      fprintf(stderr, "doom: pcm0 is %u Hz / %u ch, need 48000 stereo S16LE\n",
              params.rate, params.channels);
    }
  }
  return 1;
}

static boolean I_Dave_InitSound(boolean use_sfx_prefix) {
  g_use_sfx_prefix = use_sfx_prefix;
  memset(g_sfx, 0, sizeof(g_sfx));
  if (!open_pcm()) {
    return false;
  }
  g_run = 1;
  if (pthread_create(&g_thread, NULL, audio_thread, NULL) != 0) {
    close(g_pcm_fd);
    g_pcm_fd = -1;
    g_run = 0;
    return false;
  }
  g_thread_ok = 1;
  g_sound_ok = 1;
  printf("I_Dave_InitSound: /dev/pcm0 48000 Hz stereo\n");
  return true;
}

static void I_Dave_ShutdownSound(void) {
  int i;
  if (!g_sound_ok) {
    return;
  }
  g_run = 0;
  if (g_thread_ok) {
    pthread_join(g_thread, NULL);
    g_thread_ok = 0;
  }
  pthread_mutex_lock(&g_lock);
  for (i = 0; i < NUM_SFX_CHANNELS; i++) {
    stop_sfx_locked(i);
  }
  pthread_mutex_unlock(&g_lock);
  if (g_pcm_fd >= 0) {
    close(g_pcm_fd);
    g_pcm_fd = -1;
  }
  g_sound_ok = 0;
}

static int I_Dave_GetSfxLumpNum(sfxinfo_t* sfx) {
  char name[16];
  if (sfx->link != NULL) {
    sfx = sfx->link;
  }
  if (g_use_sfx_prefix) {
    snprintf(name, sizeof(name), "ds%s", sfx->name);
  } else {
    snprintf(name, sizeof(name), "%s", sfx->name);
  }
  return W_GetNumForName(name);
}

static void I_Dave_UpdateSound(void) {}

static void I_Dave_UpdateSoundParams(int handle, int vol, int sep) {
  int left;
  int right;
  if (!g_sound_ok || handle < 0 || handle >= NUM_SFX_CHANNELS) {
    return;
  }
  left = ((254 - sep) * vol) / 127;
  right = (sep * vol) / 127;
  if (left < 0) {
    left = 0;
  }
  if (left > 255) {
    left = 255;
  }
  if (right < 0) {
    right = 0;
  }
  if (right > 255) {
    right = 255;
  }
  pthread_mutex_lock(&g_lock);
  g_sfx[handle].vol_l = left / 2;
  g_sfx[handle].vol_r = right / 2;
  pthread_mutex_unlock(&g_lock);
}

static int I_Dave_StartSound(sfxinfo_t* sfx, int channel, int vol, int sep) {
  int lumpnum;
  int lumplen;
  int samplerate;
  int length;
  uint8_t* lump;
  uint8_t* copy;
  const uint8_t* src;

  if (!g_sound_ok || channel < 0 || channel >= NUM_SFX_CHANNELS ||
      sfx == NULL) {
    return -1;
  }
  if (sfx->link != NULL) {
    sfx = sfx->link;
  }
  if (sfx->lumpnum < 0) {
    return -1;
  }
  lumpnum = sfx->lumpnum;
  lump = W_CacheLumpNum(lumpnum, PU_STATIC);
  lumplen = W_LumpLength(lumpnum);
  if (lump == NULL || lumplen < 8 || lump[0] != 0x03 || lump[1] != 0x00) {
    W_ReleaseLumpNum(lumpnum);
    return -1;
  }
  samplerate = (lump[3] << 8) | lump[2];
  length = (lump[7] << 24) | (lump[6] << 16) | (lump[5] << 8) | lump[4];
  if (samplerate <= 0 || length <= 48 || length > lumplen - 8) {
    W_ReleaseLumpNum(lumpnum);
    return -1;
  }
  src = lump + 8;
  if (length > 32) {
    src += 16;
    length -= 32;
  }
  copy = malloc((size_t)length);
  if (copy == NULL) {
    W_ReleaseLumpNum(lumpnum);
    return -1;
  }
  memcpy(copy, src, (size_t)length);
  W_ReleaseLumpNum(lumpnum);

  pthread_mutex_lock(&g_lock);
  stop_sfx_locked(channel);
  g_sfx[channel].samples = copy;
  g_sfx[channel].len = length;
  g_sfx[channel].rate = samplerate;
  g_sfx[channel].pos_fp = 0;
  g_sfx[channel].step_fp = (uint32_t)(((uint64_t)samplerate << 16) / OUT_RATE);
  g_sfx[channel].lp = 0;
  g_sfx[channel].fade = 0;
  pthread_mutex_unlock(&g_lock);
  I_Dave_UpdateSoundParams(channel, vol, sep);
  return channel;
}

static void I_Dave_StopSound(int handle) {
  if (!g_sound_ok) {
    return;
  }
  pthread_mutex_lock(&g_lock);
  stop_sfx_locked(handle);
  pthread_mutex_unlock(&g_lock);
}

static boolean I_Dave_SoundIsPlaying(int handle) {
  int playing = 0;
  if (!g_sound_ok || handle < 0 || handle >= NUM_SFX_CHANNELS) {
    return false;
  }
  pthread_mutex_lock(&g_lock);
  playing = g_sfx[handle].samples != NULL &&
            (int)(g_sfx[handle].pos_fp >> 16) < g_sfx[handle].len;
  pthread_mutex_unlock(&g_lock);
  return playing;
}

static void I_Dave_CacheSounds(sfxinfo_t* sounds, int num_sounds) {
  (void)sounds;
  (void)num_sounds;
}

static snddevice_t sound_devices[] = {
    SNDDEVICE_SB,
    SNDDEVICE_PAS,
    SNDDEVICE_GUS,
    SNDDEVICE_WAVEBLASTER,
    SNDDEVICE_SOUNDCANVAS,
    SNDDEVICE_AWE32,
};

sound_module_t DG_sound_module = {
    sound_devices,
    6,
    I_Dave_InitSound,
    I_Dave_ShutdownSound,
    I_Dave_GetSfxLumpNum,
    I_Dave_UpdateSound,
    I_Dave_UpdateSoundParams,
    I_Dave_StartSound,
    I_Dave_StopSound,
    I_Dave_SoundIsPlaying,
    I_Dave_CacheSounds,
};

static boolean I_Dave_InitMusic(void) {
  reset_voices();
  printf("I_Dave_InitMusic: MUS/MIDI mixer\n");
  return true;
}

static void I_Dave_ShutdownMusic(void) {
  pthread_mutex_lock(&g_lock);
  g_mus_playing = 0;
  g_song = NULL;
  pthread_mutex_unlock(&g_lock);
}

static void I_Dave_SetMusicVolume(int volume) {
  if (volume < 0) {
    volume = 0;
  }
  if (volume > 127) {
    volume = 127;
  }
  g_mus_vol = volume;
}

static void I_Dave_PauseMusic(void) { g_mus_paused = 1; }

static void I_Dave_ResumeMusic(void) { g_mus_paused = 0; }

static void* I_Dave_RegisterSong(void* data, int len) {
  song_t* song;
  if (data == NULL || len < 16) {
    return NULL;
  }
  song = malloc(sizeof(*song));
  if (song == NULL) {
    return NULL;
  }
  song->data = malloc((size_t)len);
  if (song->data == NULL) {
    free(song);
    return NULL;
  }
  memcpy(song->data, data, (size_t)len);
  song->len = len;
  return song;
}

static void I_Dave_UnRegisterSong(void* handle) {
  song_t* song = handle;
  if (song == NULL) {
    return;
  }
  pthread_mutex_lock(&g_lock);
  if (g_song == song) {
    g_mus_playing = 0;
    g_song = NULL;
  }
  pthread_mutex_unlock(&g_lock);
  free(song->data);
  free(song);
}

static void I_Dave_PlaySong(void* handle, boolean looping) {
  song_t* song = handle;
  int score;
  int score_len;
  if (song == NULL || song->data == NULL || song->len < 16) {
    return;
  }
  pthread_mutex_lock(&g_lock);
  g_mus_playing = 0;
  g_song = NULL;
  g_music_kind = MUSIC_NONE;
  if (memcmp(song->data, "MThd", 4) == 0) {
    g_song = song;
    if (!midi_load(song)) {
      g_song = NULL;
      pthread_mutex_unlock(&g_lock);
      fprintf(stderr, "doom: cannot parse MIDI music\n");
      return;
    }
    g_music_kind = MUSIC_MIDI;
    g_mus_loop = looping ? 1 : 0;
    g_mus_paused = 0;
    g_mus_playing = 1;
    pthread_mutex_unlock(&g_lock);
    return;
  }
  if (memcmp(song->data, "MUS\x1a", 4) != 0) {
    pthread_mutex_unlock(&g_lock);
    fprintf(stderr, "doom: music lump is neither MUS nor MIDI\n");
    return;
  }
  score_len = song->data[4] | (song->data[5] << 8);
  score = song->data[6] | (song->data[7] << 8);
  if (score < 16 || score >= song->len) {
    pthread_mutex_unlock(&g_lock);
    return;
  }
  g_song = song;
  g_music_kind = MUSIC_MUS;
  g_mus_score = score;
  g_mus_pos = score;
  g_mus_end = score + score_len;
  if (g_mus_end > song->len) {
    g_mus_end = song->len;
  }
  g_mus_loop = looping ? 1 : 0;
  g_mus_paused = 0;
  g_mus_playing = 1;
  g_mus_delay = 0;
  g_mus_frac = 0;
  reset_voices();
  pthread_mutex_unlock(&g_lock);
}

static void I_Dave_StopSong(void) {
  pthread_mutex_lock(&g_lock);
  g_mus_playing = 0;
  reset_voices();
  pthread_mutex_unlock(&g_lock);
}

static boolean I_Dave_MusicIsPlaying(void) { return g_mus_playing; }

static void I_Dave_PollMusic(void) {}

static snddevice_t music_devices[] = {
    SNDDEVICE_SB,
    SNDDEVICE_PAS,
    SNDDEVICE_GUS,
    SNDDEVICE_WAVEBLASTER,
    SNDDEVICE_SOUNDCANVAS,
    SNDDEVICE_GENMIDI,
    SNDDEVICE_AWE32,
};

music_module_t DG_music_module = {
    music_devices,
    7,
    I_Dave_InitMusic,
    I_Dave_ShutdownMusic,
    I_Dave_SetMusicVolume,
    I_Dave_PauseMusic,
    I_Dave_ResumeMusic,
    I_Dave_RegisterSong,
    I_Dave_UnRegisterSong,
    I_Dave_PlaySong,
    I_Dave_StopSong,
    I_Dave_MusicIsPlaying,
    I_Dave_PollMusic,
};
