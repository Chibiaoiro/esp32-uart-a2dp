// align.h — structural sample-alignment detector for s32 containers.
//
// shairport-sync's pipe backend can emit 16/24-bit material inside
// 32-bit containers at three alignments, and the alignment can
// switch mid-session (observed 2026-12-12: C -> B during YouTube
// AirPlay, each wrong extraction bursting static):
//   A: word == (int16)word                  -> shift 0
//   B: word == (int16)word << 8             -> shift 8
//   C: word == (int16)word << 16            -> shift 16
//
// The fits overlap on quiet material: every A word also satisfies
// the old B test (top byte = sign extension of bit 23), and quiet
// B/C words satisfy each other's tests. v9.3 makes the candidates
// mutually exclusive by also checking the byte that must be zero /
// nonzero in each layout:
//   A: sign-extended s16; low byte is real data (nonzero often)
//   B: s16 << 8; low byte is exactly zero, byte 1 is real data
//   C: s16 << 16; low two bytes zero, byte 2 is real data
// So A is never chosen when B also fits (an A/B-ambiguous block has
// a zero low byte and is B), and vice versa.
//
// State machine:
//   locked   — never switch while the current shift still fits.
//              Silence does NOT unlock (v9.2 unlocked after 1 s and
//              re-detection then picked A on an ambiguous block).
//              If the current fit collapses and exactly one other
//              candidate fits, switch immediately and mute that
//              one transition block instead of extracting wrongly.
//              If no candidate fits, mute until one does.
//   unlocked — two consecutive blocks agreeing on one candidate
//              lock it; blocks before lock are muted (~21 ms).
// Silent blocks never vote and are passed through unmuted (zeros
// extract as zeros at any shift).
#ifndef ALIGN_H
#define ALIGN_H

#include <stdint.h>
#include <string.h>

typedef struct {
  int shift;         // current extraction shift: 0, 8 or 16
  int pending_shift; // candidate seen while unlocked, -1 = none
  int pending_count;
  int locked;
} AlignState;

typedef struct {
  int shift;    // shift to extract this block with
  int mute;     // 1 = output silence for this block instead
  int switched; // 1 = shift changed on this block
  int det;      // unambiguous candidate shift, -1 = none/ambiguous
  int fit_a, fit_b, fit_c, nonzero;
} AlignResult;

static inline void align_reset(AlignState *st) {
  st->shift = 0;
  st->pending_shift = -1;
  st->pending_count = 0;
  st->locked = 0;
}

// pcm: 512 stereo frames of s32le (4096 bytes).
static inline AlignResult align_process(AlignState *st,
                                        const uint8_t *pcm) {
  AlignResult r;
  memset(&r, 0, sizeof(r));
  r.det = -1;
  int byte0_nz = 0, byte1_nz = 0, byte2_nz = 0;
  for (int j = 0; j < 1024; j++) {
    const uint8_t *p = pcm + j * 4;
    uint32_t uw = (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                  ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    int32_t w = (int32_t)uw;
    if (w != 0) r.nonzero++;
    if (p[0]) byte0_nz++;
    if (p[1]) byte1_nz++;
    if (p[2]) byte2_nz++;
    if (w == (int32_t)(int16_t)w) r.fit_a++;
    // B: low byte exactly zero AND top byte sign-extends bit 23.
    int32_t top = w >> 24;
    if (p[0] == 0 && top == ((w & 0x800000) ? -1 : 0)) r.fit_b++;
    if ((uw & 0xFFFFu) == 0) r.fit_c++;
  }
  r.shift = st->shift;
  if (r.nonzero < 32) return r;  // silent: no vote, no unlock

  const int FIT_MIN = 1014;  // of 1024, both channels
  int cand_a = r.fit_a >= FIT_MIN && byte0_nz >= 64;
  int cand_b = r.fit_b >= FIT_MIN && byte1_nz >= 16;
  int cand_c = r.fit_c >= FIT_MIN && byte2_nz >= 16;
  int ncand = cand_a + cand_b + cand_c;
  if (ncand == 1) r.det = cand_a ? 0 : cand_b ? 8 : 16;

  int fit_cur = st->shift == 0 ? r.fit_a
                : st->shift == 8 ? r.fit_b
                                 : r.fit_c;
  int cur_cand = st->shift == 0 ? cand_a
                 : st->shift == 8 ? cand_b
                                  : cand_c;
  if (st->locked) {
    st->pending_shift = -1;
    st->pending_count = 0;
    // Still fits and not unambiguously another layout: never switch.
    // (Quiet B words structurally fit A, but cand_a is false for
    // them — zero low byte — so an unambiguous B det still wins.)
    if (fit_cur >= FIT_MIN && (r.det < 0 || r.det == st->shift || cur_cand))
      return r;
    // Current alignment collapsed (mid-session format switch).
    if (r.det >= 0 && r.det != st->shift) {
      st->shift = r.det;
      r.shift = r.det;
      r.switched = 1;
    }
    r.mute = 1;  // transition / unresolved block: silence, not static
    return r;
  }

  // Unlocked: need two consecutive agreeing blocks to lock.
  if (r.det < 0) {
    st->pending_shift = -1;
    st->pending_count = 0;
    r.mute = 1;
    return r;
  }
  if (r.det == st->pending_shift)
    st->pending_count++;
  else {
    st->pending_shift = r.det;
    st->pending_count = 1;
  }
  if (st->pending_count >= 2) {
    r.switched = st->shift != r.det;
    st->shift = r.det;
    st->locked = 1;
    st->pending_shift = -1;
    st->pending_count = 0;
    r.shift = r.det;
    return r;  // this block extracts correctly
  }
  r.mute = 1;  // first confirming block: not yet trusted
  return r;
}

#endif
