// Copyright 2026 Emanuele Aquilia <s337181@studenti.polito.it>
// Licensed under the Apache License, Version 2.0, see LICENSE for details.
// SPDX-License-Identifier: Apache-2.0
//
// Does cbo.flush evict a line on the new core (HPDcache), and can a single
// load be timed with rdcycle there?
//
// On the new core flush_reload_histogram measured the reload after cbo.flush
// at 3 cycles (= hit) while SACTV group 04 saw a Flush+Reload leak. Two
// explanations: (a) a repeated cbo.flush of the same line stops evicting it,
// (b) rdcycle does not wait for a single load, so one-load timings are always
// "hits". Each mode prints the median and the share of samples >= THRESHOLD.
//
// Timing references (no CBO involved):
//   cold       first touch of a never-used line (page already mapped)
//   evicted    line evicted by reading 64 KiB of other data (2x the L1)
//   hit        line loaded just before
// Each is timed twice: "plain" = rdcycle; ld; rdcycle (as in the PoCs) and
// "dep" = rdcycle; ld; consume the loaded value; rdcycle. If plain shows hits
// where dep shows misses, single-load timing is broken on this core.
//
// CBO modes (all timed with both methods):
//   flush_same    cbo.flush + fence on the same line every sample (flush_reload)
//   flush_fresh   a different, previously loaded line every sample
//   inval_same    cbo.inval + fence on the same line
//   flush_delay   cbo.flush + fence, then a 2000-iteration delay loop
//   flush_yield   cbo.flush + fence, then sched_yield() (kernel round-trip)
//   flush_nofence cbo.flush without a fence
//
// Usage: cbo_check [samples (2000)]

#define _GNU_SOURCE
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LINE 16
#define THRESHOLD 15 // hit ~4 cycles, DDR4 miss ~30
#define MAX_T 1024
#define POOL (8u << 20)    // lines for the "fresh"/"cold" modes, 8 MiB
#define EVICT (64u << 10)  // 2x the 32 KiB L1

static char pool[POOL] __attribute__((aligned(4096)));
static char evbuf[EVICT] __attribute__((aligned(4096)));
static char target[4096] __attribute__((aligned(4096)));
static uint32_t hist[2][MAX_T];
static volatile uint64_t sink;

static inline void cbo_flush(void *p) {
  asm volatile(".insn i 0x0F, 2, x0, 2(%0)" : : "r"(p) : "memory");
}
static inline void cbo_inval(void *p) {
  asm volatile(".insn i 0x0F, 2, x0, 0(%0)" : : "r"(p) : "memory");
}
static inline void fence(void) { asm volatile("fence rw, rw" ::: "memory"); }
static inline void touch(void *p) { sink = *(volatile uint64_t *)p; }

static inline uint64_t t_plain(void *p) {
  uint64_t t0, t1;
  asm volatile("rdcycle %0\n"
               "ld t0, 0(%2)\n"
               "rdcycle %1\n"
               : "=&r"(t0), "=&r"(t1)
               : "r"(p)
               : "t0", "memory");
  return t1 - t0;
}

// In-order issue: the add stalls until the load has returned its data, and
// the second rdcycle cannot issue before the add. Costs ~1 extra cycle.
static inline uint64_t t_dep(void *p) {
  uint64_t t0, t1;
  asm volatile("rdcycle %0\n"
               "ld t0, 0(%2)\n"
               "add t0, t0, t0\n"
               "rdcycle %1\n"
               : "=&r"(t0), "=&r"(t1)
               : "r"(p)
               : "t0", "memory");
  return t1 - t0;
}

static void evict_all(void) {
  for (unsigned i = 0; i < EVICT; i += LINE)
    touch(evbuf + i);
}

static void delay(void) {
  for (volatile int i = 0; i < 2000; i++)
    ;
}

enum { COLD, EVICTED, HIT, FLUSH_SAME, FLUSH_FRESH, INVAL_SAME, FLUSH_DELAY,
       FLUSH_YIELD, FLUSH_NOFENCE, MODES };
static const char *names[MODES] = {"cold",        "evicted",     "hit",
                                   "flush_same",  "flush_fresh", "inval_same",
                                   "flush_delay", "flush_yield", "flush_nofence"};

static void report(const char *mode, int m, long n) {
  long cum = 0, med = -1, miss = 0;
  for (int i = 0; i < MAX_T; i++) {
    cum += hist[m][i];
    if (med < 0 && cum * 2 >= n)
      med = i;
    if (i >= THRESHOLD)
      miss += hist[m][i];
  }
  printf("%s,%s,%ld,%.2f\n", mode, m ? "dep" : "plain", med, 100.0 * miss / n);
}

int main(int argc, char *argv[]) {
  long samples = argc > 1 ? strtol(argv[1], NULL, 0) : 2000;
  long max_fresh = POOL / LINE / 2; // two timing methods share the pool
  if (samples > max_fresh)
    samples = max_fresh;

  memset(evbuf, 1, sizeof(evbuf));
  memset(target, 1, sizeof(target));
  // Map every pool page, then push the pool out of the L1 again
  for (unsigned i = 0; i < POOL; i += 4096)
    pool[i] = 1;
  evict_all();

  printf("cbo_check: %ld samples/mode, miss if >= %d cycles\n", samples, THRESHOLD);
  printf("mode,timing,median,miss_pct\n");
  for (int mode = 0; mode < MODES; mode++) {
    memset(hist, 0, sizeof(hist));
    for (int m = 0; m < 2; m++) {
      for (long s = 0; s < samples; s++) {
        char *fresh = pool + ((s * 2 + m) * LINE * 7 % POOL); // 7: spread sets
        char *p = target + 512;
        switch (mode) {
        case COLD:
          p = fresh + LINE / 2; // same line, never loaded (pages only touched at offset 0)
          if (((uintptr_t)p & 4095) < LINE)
            p += LINE;
          break;
        case EVICTED:
          touch(p);
          evict_all();
          break;
        case HIT:
          touch(p);
          break;
        case FLUSH_SAME:
          touch(p);
          cbo_flush(p);
          fence();
          break;
        case FLUSH_FRESH:
          p = fresh;
          touch(p);
          cbo_flush(p);
          fence();
          break;
        case INVAL_SAME:
          touch(p);
          cbo_inval(p);
          fence();
          break;
        case FLUSH_DELAY:
          touch(p);
          cbo_flush(p);
          fence();
          delay();
          break;
        case FLUSH_YIELD:
          touch(p);
          cbo_flush(p);
          fence();
          sched_yield();
          break;
        case FLUSH_NOFENCE:
          touch(p);
          cbo_flush(p);
          break;
        }
        uint64_t t = m ? t_dep(p) : t_plain(p);
        hist[m][t < MAX_T ? t : MAX_T - 1]++;
      }
      report(names[mode], m, samples);
    }
  }
  return 0;
}
