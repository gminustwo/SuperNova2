#pragma once
#include "../settings.h"
#include "character.inc"
#include "neutral.inc"
#include "selective.inc"
#include "tap32_core.h"

// The star tail must use the same table as the in-game jingle.
static inline const float (*music_table(int profile))[512][32] {
  if (profile == AUDIO_QUALITY_ADAPTIVE)
    return neutral_lut;
  if (profile == AUDIO_QUALITY_CLARITY)
    return selective_lut;
  return lut32;
}

enum Route { Pending, Character, Title, Jingle, Instrument, Stream, Count };
static const struct {
  uint64_t hash;
  unsigned char route;
} known[] = {
#include "music_ids.inc"
};
typedef struct {
  uint32_t next;
  unsigned char route;
} Choice;

// The hash describes the decoded attack, never a path, slot number or guest
// pointer. Only resolve leading digital zeroes while the entire voice has been
// silent.
static unsigned identify(const int16_t *p, unsigned n) {
  while (n && !*p) {
    ++p;
    --n;
  }
  if (!n)
    return Pending;
  if (n < 24)
    return Character;
  uint64_t hash = 14695981039346656037ULL;
  for (unsigned i = 0; i < 24; i++)
    hash = (hash ^ (uint16_t)p[i]) * 1099511628211ULL;
  unsigned lo = 0, hi = sizeof known / sizeof known[0];
  while (lo < hi) {
    unsigned i = (lo + hi) / 2;
    if (known[i].hash == hash)
      return known[i].route;
    if (known[i].hash < hash)
      lo = i + 1;
    else
      hi = i;
  }
  return Character;
}
static int adaptive_voice(V32History *h, Choice *c, uint32_t tick,
                          unsigned pitch, unsigned phase, unsigned len,
                          int restart, int pcm, const int16_t *src,
                          int16_t *dst) {
  if (!pitch || pitch >= 16384 || phase >= 4096 || len > 320 ||
      len != ((phase + 80 * pitch) >> 12) || !src || !dst)
    return 0;

  const int fresh = restart || c->next != tick;
  // The slot indexes storage only. A restart or missing tick invalidates the
  // old decision.
  unsigned route = fresh ? Pending : c->route;
  if (!route) {
    if (pcm)
      route = Stream;
    else if ((fresh && !restart) || src[0] || src[1] || src[2] || src[3])
      route = Character;
    else
      route = identify(src + 4, len);
  }
  c->next = tick + 1;
  c->route = route;
  return v32_render_using(h, tick, pitch, phase, len, restart, src, dst,
                          route >= Title ? neutral_lut : character_lut);
}
