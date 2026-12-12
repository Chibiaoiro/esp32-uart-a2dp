// Synthetic tests for align.h. Build: cc -O2 -Wall -o test_align test_align.c
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "align.h"

static uint8_t blk[4096];
static unsigned rng = 12345;
static int rnd(int range) {  // [-range, range]
  rng = rng * 1103515245 + 12345;
  return (int)((rng >> 9) % (2 * range + 1)) - range;
}
// Fill block with material at the given alignment; amp = peak s16 value.
static void fill(int shift, int amp) {
  for (int j = 0; j < 1024; j++) {
    int32_t s = rnd(amp);
    int32_t w = s << shift;  // A: s16, B: s16<<8, C: s16<<16
    uint32_t uw = (uint32_t)w;
    blk[j * 4 + 0] = uw & 0xFF;
    blk[j * 4 + 1] = (uw >> 8) & 0xFF;
    blk[j * 4 + 2] = (uw >> 16) & 0xFF;
    blk[j * 4 + 3] = (uw >> 24) & 0xFF;
  }
}
static int fails = 0;
#define CHECK(cond, msg) do { \
  if (!(cond)) { printf("FAIL: %s\n", msg); fails++; } \
  else printf("ok: %s\n", msg); } while (0)

int main(void) {
  AlignState st;
  AlignResult r;

  // Lock onto each format from unlocked (2 blocks, first muted).
  for (int i = 0; i < 3; i++) {
    int shift = i == 0 ? 0 : i == 1 ? 8 : 16;
    align_reset(&st);
    fill(shift, 20000); r = align_process(&st, blk);
    CHECK(r.mute && !st.locked, "first block muted, unlocked");
    fill(shift, 20000); r = align_process(&st, blk);
    char m[64]; snprintf(m, sizeof m, "locks shift %d", shift);
    CHECK(st.locked && r.shift == shift && !r.mute, m);
  }

  // Ambiguous quiet B (fits A structurally) must lock B, never A.
  align_reset(&st);
  fill(8, 60); r = align_process(&st, blk);
  fill(8, 60); r = align_process(&st, blk);
  CHECK(st.locked && r.shift == 8, "quiet B locks 8 not 0");

  // Locked C, quiet C blocks that also fit B: no switch.
  align_reset(&st);
  fill(16, 20000); align_process(&st, blk);
  fill(16, 20000); align_process(&st, blk);
  for (int i = 0; i < 20; i++) { fill(16, 40); r = align_process(&st, blk); }
  CHECK(r.shift == 16 && !r.mute, "quiet C keeps 16");

  // Silence does not unlock; format after silence still handled.
  memset(blk, 0, sizeof blk);
  for (int i = 0; i < 200; i++) r = align_process(&st, blk);
  CHECK(st.locked && r.shift == 16 && !r.mute, "silence keeps lock");

  // Mid-session C -> B switch: immediate, one muted block, then clean.
  fill(8, 20000); r = align_process(&st, blk);
  CHECK(r.switched && r.shift == 8 && r.mute, "C->B immediate switch + mute");
  fill(8, 20000); r = align_process(&st, blk);
  CHECK(r.shift == 8 && !r.mute, "B clean after switch");

  // Mid-session B -> A and A -> quiet B.
  fill(0, 20000); r = align_process(&st, blk);
  CHECK(r.switched && r.shift == 0 && r.mute, "B->A immediate switch + mute");
  fill(0, 20000); r = align_process(&st, blk);
  CHECK(r.shift == 0 && !r.mute, "A clean after switch");
  fill(8, 60); r = align_process(&st, blk);
  CHECK(r.shift == 8 && r.mute, "A->quiet B switches (not stuck on A)");
  fill(8, 60); r = align_process(&st, blk);
  CHECK(r.shift == 8 && !r.mute, "quiet B clean");

  // Garbage / no candidate while locked: mute, never wrong-extract.
  for (int j = 0; j < 1024; j++) {
    uint32_t uw = (uint32_t)rnd(1 << 30);
    memcpy(blk + j * 4, &uw, 4);
  }
  r = align_process(&st, blk);
  CHECK(r.mute && r.shift == 8, "garbage muted, shift kept");
  fill(8, 20000); r = align_process(&st, blk);
  CHECK(!r.mute && r.shift == 8, "recovers after garbage");

  printf(fails ? "%d FAILURES\n" : "ALL PASS\n", fails);
  return fails ? 1 : 0;
}
