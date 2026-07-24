/*
 * tests.c — unit tests + randomized stress harness for the allocator.
 *
 * Split out of allocator.c at Stage 13 so the allocator can be built as a
 * shared library (a .so must not carry main()). Everything here is TEST-ONLY:
 * the shadow table (struct slot / live[]), verify(), stress_test(), and main().
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <stdint.h>
#include <unistd.h>
#include <sys/wait.h>
#include <signal.h>

#include "allocator.h"

#define MAX_ALLOC 16384        /* cap on a single random allocation */
#define MAX_LIVE  128          /* shadow-table slots = max concurrent allocations */

struct slot {
  void *ptr;
  size_t size;
  unsigned char tag;
};

static struct slot live[MAX_LIVE];

int  verify(void);
void stress_test(unsigned seed, int iterations);

/*
 * verify() — the stress test's "external" oracle: confirm no live allocation
 * has been corrupted or overlapped.
 *
 * For each occupied slot, re-scan its payload against the known fill pattern
 * (its tag). An overlap between two live blocks would have stomped one block's
 * tag bytes, so this scan catches it even when nothing crashed and no invariant
 * in check_heap was violated.
 *
 * Two deliberate choices:
 *   - only live[i].size bytes are scanned — what we actually requested and
 *     filled — never the block's larger internal capacity (those slack bytes
 *     were never written and would read as junk).
 *   - unsigned char, so raw bytes >127 compare correctly (plain char's
 *     signedness is implementation-defined).
 *
 * Returns 0 if every live block is intact, -1 on the first mismatch.
 */
int verify(void) {
  for (int i = 0; i < MAX_LIVE; i++) {
    if (live[i].ptr) {                              /* occupied slot */
      unsigned char* p = live[i].ptr;
      for (size_t j = 0; j < live[i].size; j++) {
        if (p[j] != live[i].tag) {                  /* someone stomped our pattern */
          return -1;
        }
      }
    }
  }
  return 0;
}

/*
 * stress_test(seed, iterations) — hammer the allocator with a reproducible
 * random walk of malloc/free/realloc, checking BOTH oracles after every op.
 *
 * Reproducibility: srand(seed) once, up front (never time-based), so a failure
 * at operation #N can be replayed exactly by re-running with the same seed.
 *
 * Op selection is STATE-DRIVEN — pick a random slot, then branch on whether
 * it's occupied — so every chosen op is always valid (never free an empty slot)
 * and the malloc/free mix self-balances as the heap fills. The shadow table
 * live[] mirrors ground truth; the tag is the slot index, which guarantees
 * distinct fingerprints among concurrently-live blocks so any overlap is
 * visible to verify().
 */
void stress_test(unsigned seed, int iterations) {
  srand(seed);
  for (int op = 0; op < iterations; op++) {
    int i = rand() % MAX_LIVE;
    
    /* Empty slot -> allocate a random payload size into it. */
    if (live[i].ptr == NULL) {
      size_t sz = 1 + (rand() % MAX_ALLOC);
      void *p =my_malloc(sz);
      /* On success record the slot and stamp the pattern; a NULL (OOM) is
       * EXPECTED as the heap fills, so we just leave the slot empty. */
      if (p) {
        live[i].ptr = p;
        live[i].size = sz;
        live[i].tag = (unsigned char) i;
        memset(p, live[i].tag, sz); 
      }
      else {

      }
    }
    /* Occupied slot -> coin-flip between freeing and resizing it. */
    else {
      if (rand() % 2) {
        my_free(live[i].ptr);
        live[i].ptr = NULL;             /* clear the slot so verify() won't scan freed memory */
      }
      else {
        size_t new_sz = 1 + (rand() % MAX_ALLOC);
        void* p = my_realloc(live[i].ptr, new_sz);
        /* Commit only on success: a failed grow leaves the OLD block intact,
         * so the old slot must stay untouched. On success re-stamp the whole
         * new size (a grow leaves the new tail uninitialized). */
        if (p) {
          live[i].size = new_sz;
          live[i].ptr = p;
          memset(p, live[i].tag, new_sz);
        }
      }
    }
    assert(verify() == 0);
    assert(check_heap() == 0);
  }
}

/*
 * Test suite. Each group calls mm_init() first to reset the heap to one big
 * free block, giving the tests isolation from each other. Assertions fail loudly
 * (abort) on any regression. Build with sanitizers to also catch memory errors
 * assertions can't see:
 *
 *     cc -Wall -Wextra -g -fsanitize=address,undefined mmphase6.c && ./a.out
 */
int main(void) {

  /* ---- Test 1: every returned payload pointer is 16-byte aligned ---- */
  mm_init();


  {
    size_t sizes[] = {1, 8, 13, 16, 100, 1000};
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
      void *p = my_malloc(sizes[i]);
      assert(p != NULL);
      assert(((uintptr_t) p % 16) == 0);
    }
  }
  printf("test 1 (alignment):         passed\n");

  /* ---- Test 2: allocate, write the WHOLE payload, free ----
   * Touching every byte lets AddressSanitizer catch an under-sized block. */
  mm_init();
  {
    size_t n = 128;
    unsigned char *p = my_malloc(n);
    assert(p != NULL);
    memset(p, 0xAB, n);
    for (size_t i = 0; i < n; i++) assert(p[i] == 0xAB);
    my_free(p);
  }
  printf("test 2 (malloc/write/free): passed\n");

  /* ---- Test 3: a freed block is handed back on the next matching request ---- */
  mm_init();
  {
    void *p1 = my_malloc(64);
    my_free(p1);
    void *p2 = my_malloc(64);
    assert(p1 == p2);   /* first-fit reuses the just-freed (and re-coalesced) slot */
  }
  printf("test 3 (reuse after free):  passed\n");

  /* ---- Test 4: coalescing rebuilds the region ----
   * main shares the translation unit, so we can inspect the region directly:
   * after freeing everything, the single region must have merged back into ONE
   * free block spanning its whole usable area. */
  mm_init();
  {
    void *a = my_malloc(100);
    void *b = my_malloc(100);
    void *c = my_malloc(100);
    my_free(a);
    my_free(b);
    my_free(c);
    /* No growth happened (432 bytes fits the default region), so there is
     * exactly one region... */
    assert(regions->next == NULL);
    /* ...holding exactly one free block spanning the region minus its header. */
    struct block* only = (struct block*)((char*)regions + REGION_HEADER_SIZE);
    assert(only->next == NULL);
    assert(only->is_free == 1);
    assert(only->size == regions->size - REGION_HEADER_SIZE);
  }
  printf("test 4 (coalescing):        passed\n");

  /* ---- Test 5: calloc zeroes memory AND guards the n*size overflow ---- */
  mm_init();
  {
    size_t n = 10, sz = 8;
    unsigned char *p = my_calloc(n, sz);
    assert(p != NULL);
    for (size_t i = 0; i < n * sz; i++) assert(p[i] == 0);

    /* SIZE_MAX * 2 wraps around; calloc must refuse rather than under-allocate. */
    assert(my_calloc(SIZE_MAX, 2) == NULL);
  }
  printf("test 5 (calloc/overflow):   passed\n");

  /* ---- Test 6: realloc preserves data and covers the edge cases ---- */
  mm_init();
  {
    /* grow: the pattern must survive the move to a bigger block */
    unsigned char *p = my_malloc(64);
    for (size_t i = 0; i < 64; i++) p[i] = (unsigned char) i;
    unsigned char *q = my_realloc(p, 256);
    assert(q != NULL);
    for (size_t i = 0; i < 64; i++) assert(q[i] == (unsigned char) i);

    /* realloc(NULL, n) behaves like malloc (aligned, non-NULL) */
    void *r = my_realloc(NULL, 32);
    assert(r != NULL && ((uintptr_t) r % 16) == 0);

    /* realloc(ptr, 0) frees and returns NULL */
    assert(my_realloc(r, 0) == NULL);

    /* a shrink that still fits returns the SAME pointer (no move) */
    void *s = my_malloc(200);
    assert(my_realloc(s, 50) == s);
  }
  printf("test 6 (realloc):           passed\n");
  
  mm_init();

  stress_test(12345, 100000);
  printf("test 7 (stress test):       passed\n");

#ifdef DEBUG_CANARY
  mm_init();
  pid_t pid = fork();
  if (pid == 0) {
    unsigned char *p = my_malloc(16);
    p[16] = 0xFF;
    my_free(p);
    _exit(0);
  }
  int status;
  waitpid(pid, &status, 0);
  assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
  printf("test 8 (canary trip):       passed\n");
#endif

#ifdef DEBUG_LEAK
  /* ---- Test 9: leak detector ----
   * Tested in BOTH directions, which is what makes it trustworthy:
   *   9a a clean heap must report ZERO (no false positives), and
   *   9b deliberately leaked blocks must actually be found (detection works).
   * The size_t return is what makes this assertable at all — the printed report
   * goes to a human, the count goes to the test.
   *
   * NOTE: 9b prints real leak lines to stderr. That output is EXPECTED — it's
   * the detector doing its job on allocations we leaked on purpose.
   */
  printf("test 9 (leak detector)\n");

  /* 9a: allocate and free everything -> nothing outstanding. */
  mm_init();
  {
    void *a = my_malloc(64);
    void *b = my_malloc(128);
    my_free(a);
    my_free(b);
    assert(report_leaks() == 0);
  }

  /* 9b: leak two, free one. The detector must find exactly the two leaked
   * blocks and must NOT report the freed one. */
  mm_init();
  {
    void *leak1 = my_malloc(64);    /* deliberately never freed */
    void *leak2 = my_malloc(128);   /* deliberately never freed */
    (void)leak1; (void)leak2;
    void *kept = my_malloc(32);
    my_free(kept);                  /* freed -> must not be counted */
    assert(report_leaks() == 2);
  }

  mm_init();                        /* reclaim the deliberate leaks */
  printf("test 9 (leak detector):     passed\n");
#endif

  printf("\nall tests passed\n");
  return 0;
}
