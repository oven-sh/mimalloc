/* ----------------------------------------------------------------------------
Copyright (c) 2018-2026, Microsoft Research, Daan Leijen
This is free software; you can redistribute it and/or modify it under the
terms of the MIT license. A copy of the license can be found in the file
"LICENSE" at the root of this distribution.
-----------------------------------------------------------------------------*/

// The minimal purge size (`mi_option_minimal_purge_size`) is a limit for every discard, not for the scheduled arena
// purge alone. An embedder sets it where a discard of less splits something that has to stay in one piece: a
// transparent huge page, or a mapping of the host under a sandbox that emulates the kernel (under gVisor each such
// split is a mapping of the host process for good, and the host's `vm.max_map_count` is the end of the sandbox).
//
// With the size at 2 MiB, here:
//  - the free blocks inside a page that is in use stay: a hole goes by the OS page, or by 16 KiB in a 4 MiB page,
//  - the blocks of a large page that are not formed yet go by the 2 MiB group at an address that is a multiple of it,
//  - a purge pass over an arena leaves a group alone while one slice of it is in use, and takes it once it is free,
//  - and so does a free with `purge_delay=0`, which purges with no pass.
// And with the size back at an OS page, the free blocks of a small page go again.
//
// On Linux the test also defines `madvise` itself (the definition of the executable wins over the one in libc, also
// for the calls from the static library) and looks at the length of every discard. The allocator makes all of
// them: `malloc` is the allocator's in a static build, and no thread ends while the test looks.

#if defined(__linux__) && !defined(_DEFAULT_SOURCE)
#define _DEFAULT_SOURCE   // madvise, MADV_FREE
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "mimalloc.h"
#include "mimalloc-stats.h"
#include "mimalloc/internal.h"   // mi_ptr_page, mi_page_start, mi_page_committed, _mi_page_unformed_purged_bytes

#include "testhelper.h"

#define MIN_SIZE  ((size_t)2 * MI_MiB)

// ---------------------------------------------------------------------------
// every discard, as the OS sees it
// ---------------------------------------------------------------------------

#if defined(__linux__) && !MI_TRACK_ASAN && !defined(MI_TSAN) && !defined(MI_UBSAN)   // (a sanitizer runtime defines `madvise` first)
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#define HAVE_MADVISE_HOOK 1
#else
#define HAVE_MADVISE_HOOK 0
#endif

static size_t seen_min;        // 0: not looking
static size_t seen_calls;
static size_t seen_bytes;
static size_t seen_below;      // shorter than `seen_min`, or not a multiple of it
static size_t seen_shortest;   // the shortest of those

#if HAVE_MADVISE_HOOK
// (the scavenger thread purges as well: the counters are atomic)
int madvise(void* addr, size_t len, int advice) {
  const size_t min = __atomic_load_n(&seen_min, __ATOMIC_RELAXED);
  if (min != 0 && (advice == MADV_DONTNEED || advice == MADV_FREE)) {
    __atomic_fetch_add(&seen_calls, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&seen_bytes, len, __ATOMIC_RELAXED);
    if (len < min || (len % min) != 0) {
      __atomic_fetch_add(&seen_below, 1, __ATOMIC_RELAXED);
      size_t shortest = __atomic_load_n(&seen_shortest, __ATOMIC_RELAXED);
      while ((shortest == 0 || len < shortest) && !__atomic_compare_exchange_n(&seen_shortest, &shortest, len, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) { }
    }
  }
  return (int)syscall(SYS_madvise, addr, len, advice);
}
static size_t seen_load(size_t* p) { return __atomic_load_n(p, __ATOMIC_RELAXED); }
static void seen_look(size_t min) { __atomic_store_n(&seen_min, min, __ATOMIC_RELEASE); }
#else
static size_t seen_load(size_t* p) { return *p; }
static void seen_look(size_t min) { seen_min = min; }
#endif

typedef struct seen_s {
  size_t calls;
  size_t bytes;
  size_t below;
} seen_t;

static seen_t seen(void) {
  seen_t s;
  s.calls = seen_load(&seen_calls);
  s.bytes = seen_load(&seen_bytes);
  s.below = seen_load(&seen_below);
  return s;
}

// No discard since `before` was shorter than the minimal size. (True where we cannot see them.)
static bool none_below_since(seen_t before, const char* what) {
  const seen_t now = seen();
  if (now.below == before.below) return true;
  fprintf(stderr, "\n  %s: %zu of %zu discards were not a multiple of %zu bytes (the shortest of the run: %zu bytes)\n",
          what, now.below - before.below, now.calls - before.calls, MIN_SIZE, seen_load(&seen_shortest));
  return false;
}

// ---------------------------------------------------------------------------
// helpers
// ---------------------------------------------------------------------------

static bool purging_enabled = true;   // MIMALLOC_PURGE_HOLES

// discards of free blocks inside a page (not of the blocks that are not formed yet)
static size_t hole_discards(void) {
  mi_purge_holes_stats_t s;
  mi_purge_holes_stats_get(&s);
  return s.discard_calls;
}

static size_t arena_purged(void) {
  mi_stats_t_decl(stats);
  mi_subproc_stats_get_exclusive(mi_subproc_main(), &stats);
  return (size_t)stats.purged.total;
}

static uint8_t pattern_byte(size_t id, size_t off) {
  return (uint8_t)((id * 131u) ^ (off * 7u) ^ (off >> 8) ^ 0x5Bu);
}

static void pattern_fill(void* p, size_t size, size_t id) {
  uint8_t* b = (uint8_t*)p;
  for (size_t i = 0; i < size; i++) { b[i] = pattern_byte(id, i); }
}

static bool pattern_intact(const void* p, size_t size, size_t id) {
  const uint8_t* b = (const uint8_t*)p;
  for (size_t i = 0; i < size; i++) {
    if (b[i] != pattern_byte(id, i)) return false;
  }
  return true;
}

// An idle sweep: the holes of this thread's pages (`main` sets `purge_holes_min_interval=0`, which is no waiting).
static void sweep(void) {
  mi_on_thread_idle();
}

static size_t groups_in(uintptr_t lo, uintptr_t hi) {
  const uintptr_t alo = mi_align_up(lo, MIN_SIZE);
  const uintptr_t ahi = mi_align_down(hi, MIN_SIZE);
  return (ahi > alo ? (size_t)(ahi - alo) / MIN_SIZE : 0);
}

// ---------------------------------------------------------------------------
// 1. the free blocks inside a page stay, whatever the size of the page
// ---------------------------------------------------------------------------

#define SMALL_N   (20000)
#define MEDIUM_N  (600)
#define LARGE_N   (200)

// Blocks of `size` with all but every 16th freed: runs of free blocks that cover whole OS pages, in pages that stay.
// Returns how many discards of holes the sweep made, or -1 on a failure.
static long fragment_and_sweep(size_t size, size_t n, void** ptrs) {
  for (size_t i = 0; i < n; i++) {
    ptrs[i] = mi_malloc(size);
    if (ptrs[i] == NULL) return -1;
    memset(ptrs[i], 0x5A, size);
  }
  for (size_t i = 0; i < n; i++) {
    if ((i % 16) != 0) { mi_free(ptrs[i]); ptrs[i] = NULL; }
  }
  const size_t before = hole_discards();
  sweep();
  const size_t after = hole_discards();
  for (size_t i = 0; i < n; i += 16) {
    const uint8_t* b = (const uint8_t*)ptrs[i];
    for (size_t j = 0; j < size; j++) { if (b[j] != 0x5A) return -1; }
  }
  for (size_t i = 0; i < n; i++) { mi_free(ptrs[i]); ptrs[i] = NULL; }
  return (long)(after - before);
}

static bool test_free_blocks_stay(void) {
  static void* ptrs[SMALL_N];
  const seen_t before = seen();
  const long small = fragment_and_sweep(1024, SMALL_N, ptrs);
  const long medium = fragment_and_sweep(24 * 1024, MEDIUM_N, ptrs);
  const long large = fragment_and_sweep(MI_MEDIUM_MAX_OBJ_SIZE + 1024, LARGE_N, ptrs);   // (runs of 15 free blocks of 96 KiB or so)
  if (small != 0 || medium != 0 || large != 0) {
    fprintf(stderr, "\n  holes below the minimal purge size were discarded: %ld discards in small pages, %ld in medium pages, %ld in large pages\n", small, medium, large);
    return false;
  }
  return none_below_since(before, "free blocks inside a page");
}

// ..and the same holes go when the size is the OS page again: the cases above did not pass for nothing
static bool test_control(void) {
  static void* ptrs[SMALL_N];
  mi_option_set(mi_option_minimal_purge_size, (long)(_mi_os_page_size() / MI_KiB));
  const long small = fragment_and_sweep(1024, SMALL_N, ptrs);
  mi_option_set(mi_option_minimal_purge_size, (long)(MIN_SIZE / MI_KiB));
  if (purging_enabled && small <= 0) {
    fprintf(stderr, "\n  with the minimal purge size at an OS page, %ld holes were discarded in small pages\n", small);
    return false;
  }
  return (small >= 0);
}

// ---------------------------------------------------------------------------
// 2. the blocks of a large page that are not formed yet
// ---------------------------------------------------------------------------

static bool test_unformed_tail(void) {
  bool ok_all = true;
  size_t expected_total = 0;
  size_t discarded_total = 0;
  const seen_t before = seen();
  // one block each of a few size classes of their own: a page per class with nearly all of its blocks not formed
  for (size_t c = 0; c < 4; c++) {
    const size_t size = (MI_LARGE_MAX_OBJ_SIZE / 2) + (c * 40 * MI_KiB) + 1024;
    void* const p = mi_malloc(size);
    if (p == NULL) return false;
    memset(p, 0x33, size);
    const mi_page_t* const page = mi_ptr_page(p);
    if (mi_page_size(page) < MIN_SIZE || page->reserved <= 1 || page->capacity >= page->reserved) { mi_free(p); continue; }
    const uintptr_t pstart = (uintptr_t)mi_page_start(page);
    const uintptr_t tlo = pstart + ((size_t)page->capacity * page->block_size);
    uintptr_t thi = pstart + ((size_t)page->reserved * page->block_size);
    if (thi > pstart + mi_page_committed(page)) { thi = pstart + mi_page_committed(page); }
    const size_t expected = groups_in(tlo, thi) * MIN_SIZE;

    sweep();

    const size_t discarded = _mi_page_unformed_purged_bytes(page);
    const uintptr_t dlo = pstart + page->unformed_purged_lo;
    if ((discarded % MIN_SIZE) != 0 || (discarded != 0 && (dlo % MIN_SIZE) != 0)) {
      fprintf(stderr, "\n  %zu bytes of the blocks that are not formed are discarded, from %p: not whole groups of %zu bytes\n", discarded, (void*)dlo, MIN_SIZE);
      ok_all = false;
    }
    else if (purging_enabled && mi_option_is_enabled(mi_option_allow_thp) && discarded != expected) {
      fprintf(stderr, "\n  %zu bytes of the blocks that are not formed are discarded, expected %zu\n", discarded, expected);
      ok_all = false;
    }
    expected_total += expected;
    discarded_total += discarded;

    // form the rest of the blocks, through what was discarded
    void* more[64];
    size_t nmore = 0;
    while (nmore < 64 && page->capacity < page->reserved) {
      more[nmore] = mi_malloc(size);
      if (more[nmore] == NULL) return false;
      memset(more[nmore], 0x44, size);
      nmore++;
    }
    const uint8_t* const b = (const uint8_t*)p;
    for (size_t j = 0; j < size; j++) { if (b[j] != 0x33) { fprintf(stderr, "\n  the first block of the page lost bytes\n"); ok_all = false; break; } }
    for (size_t i = 0; i < nmore; i++) { mi_free(more[i]); }
    mi_free(p);
  }
  if (!none_below_since(before, "blocks that are not formed")) { ok_all = false; }
  fprintf(stderr, "(%zu KiB discarded, %zu KiB in whole groups) ", discarded_total / MI_KiB, expected_total / MI_KiB);
  return ok_all;
}

// ---------------------------------------------------------------------------
// 3. an arena: a group with a slice in use stays, also where a pass found all of it freed
// ---------------------------------------------------------------------------

#define ARENA_N     (64)
#define ARENA_SIZE  (MI_MiB + (64 * MI_KiB))   // a page of its own, cut from the slices of an arena; two of them never fill a group

static bool arena_blocks(void** ptrs, size_t n) {
  for (size_t i = 0; i < n; i++) {
    ptrs[i] = mi_malloc(ARENA_SIZE);
    if (ptrs[i] == NULL) return false;
    memset(ptrs[i], 0x77, ARENA_SIZE);   // in memory, so that there is something to purge
  }
  return true;
}

static bool test_arena_pass(void) {
  static void* ptrs[ARENA_N];
  bool ok_all = true;
  const long delay = mi_option_get(mi_option_purge_delay);
  if (delay <= 0) { fprintf(stderr, "(no purge delay: no pass) "); return true; }
  mi_option_set(mi_option_purge_delay, 1000000);   // no pass but the forced ones below

  // Every slice of the range is freed once, so a pass finds whole groups to purge. Before it comes, the blocks are
  // back and every other one is freed again: each group has slices in use now, and free ones next to them.
  if (!arena_blocks(ptrs, ARENA_N)) return false;
  for (size_t i = 0; i < ARENA_N; i++) { mi_free(ptrs[i]); }
  if (!arena_blocks(ptrs, ARENA_N)) return false;
  for (size_t i = 0; i < ARENA_N; i += 2) { mi_free(ptrs[i]); ptrs[i] = NULL; }

  const seen_t before = seen();
  mi_collect(true);   // a forced pass
  if (!none_below_since(before, "a pass over groups with slices in use")) { ok_all = false; }
  for (size_t i = 1; i < ARENA_N; i += 2) {
    const uint8_t* const b = (const uint8_t*)ptrs[i];
    for (size_t j = 0; j < ARENA_SIZE; j += 4096) { if (b[j] != 0x77) { fprintf(stderr, "\n  a block in use lost bytes\n"); ok_all = false; i = ARENA_N; break; } }
  }

  // ..and once the rest is free, the groups go: the pass before this one did not drop them
  const size_t purged0 = arena_purged();
  const seen_t mid = seen();
  for (size_t i = 1; i < ARENA_N; i += 2) { mi_free(ptrs[i]); ptrs[i] = NULL; }
  mi_collect(true);
  const size_t purged = arena_purged() - purged0;
  if (!none_below_since(mid, "a pass over free groups")) { ok_all = false; }
  if (purged < (ARENA_N / 2) * ARENA_SIZE) {
    fprintf(stderr, "\n  %zu KiB were purged once %zu KiB were free\n", purged / MI_KiB, (ARENA_N * ARENA_SIZE) / MI_KiB);
    ok_all = false;
  }
  mi_option_set(mi_option_purge_delay, delay);
  fprintf(stderr, "(%zu KiB purged) ", purged / MI_KiB);
  return ok_all;
}

// ---------------------------------------------------------------------------
// 4. `purge_delay=0`: a free purges with no pass, and no less than a group
// ---------------------------------------------------------------------------

static bool test_arena_purge_at_free(void) {
  static void* ptrs[ARENA_N];
  bool ok_all = true;
  const long delay = mi_option_get(mi_option_purge_delay);
  if (delay < 0) { fprintf(stderr, "(purging is off) "); return true; }
  if (!arena_blocks(ptrs, ARENA_N)) return false;
  mi_option_set(mi_option_purge_delay, 0);

  const seen_t before = seen();
  const size_t purged0 = arena_purged();
  for (size_t i = 0; i < ARENA_N; i += 2) { mi_free(ptrs[i]); ptrs[i] = NULL; }   // each next to blocks in use
  if (!none_below_since(before, "frees next to blocks in use")) { ok_all = false; }
  for (size_t i = 1; i < ARENA_N; i += 2) { mi_free(ptrs[i]); ptrs[i] = NULL; }   // each completes the groups around it
  if (!none_below_since(before, "frees that complete a group")) { ok_all = false; }
  const size_t purged = arena_purged() - purged0;
  if (purged < (ARENA_N / 2) * ARENA_SIZE) {
    fprintf(stderr, "\n  %zu KiB were purged at the free of %zu KiB\n", purged / MI_KiB, (ARENA_N * ARENA_SIZE) / MI_KiB);
    ok_all = false;
  }
  mi_option_set(mi_option_purge_delay, delay);
  fprintf(stderr, "(%zu KiB purged) ", purged / MI_KiB);
  return ok_all;
}

// ---------------------------------------------------------------------------

int main(void) {
  mi_version();
  purging_enabled = (mi_option_is_enabled(mi_option_purge_holes) && mi_option_get(mi_option_purge_delay) >= 0);
  mi_option_set(mi_option_purge_holes_eager_zero, 1);    // a discard that covers a block in use shows on every OS
  mi_option_set(mi_option_purge_holes_min_interval, 0);  // no waiting for the free blocks of a large page
  mi_option_set(mi_option_purge_holes_large_floor, 0);   // and none of them is kept
  if (!mi_option_is_enabled(mi_option_allow_thp)) { mi_option_set(mi_option_allow_thp, 1); }   // (else the blocks of a fresh page that are not formed are not discarded at all)
  mi_option_set(mi_option_minimal_purge_size, (long)(MIN_SIZE / MI_KiB));
  seen_look(MIN_SIZE);
  fprintf(stderr, "purge_holes is %s, the minimal purge size is %zu KiB, discards are %s\n", (purging_enabled ? "ON" : "OFF"),
          _mi_os_minimal_purge_size() / MI_KiB, (HAVE_MADVISE_HOOK ? "seen one by one" : "not seen one by one here"));

  CHECK("free-blocks-stay", test_free_blocks_stay());
  CHECK("blocks-not-formed-yet", test_unformed_tail());
  CHECK("arena-pass", test_arena_pass());
  CHECK("arena-purge-at-free", test_arena_purge_at_free());
  seen_look(0);
  CHECK("control-at-the-os-page", test_control());

  mi_collect(true);
  return print_test_summary();
}
