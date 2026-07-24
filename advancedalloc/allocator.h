#ifndef ALLOCATOR_H
#define ALLOCATOR_H

/*
 * allocator.h — the allocator's interface.
 *
 * Split out at Stage 13: the LD_PRELOAD shared library cannot carry the test
 * harness's main(), so the single translation unit finally had to become
 *   allocator.c  implementation
 *   allocator.h  this file
 *   tests.c      main() + tests + stress harness
 *   preload.c    real malloc/free/calloc/realloc -> my_*
 *
 * Note this header deliberately exposes INTERNALS (struct block, struct region,
 * `regions`) as well as the public API. The test suite inspects heap structure
 * directly — test 4 walks the region's block list to prove coalescing — so it
 * needs the layout. A production allocator would keep these private.
 */

#include <stddef.h>
#include <stdint.h>

/*
 * KNUTH BOUNDARY TAGS — size of the footer every block carries at its end.
 *
 * Each block stores a copy of its own size in these last 8 bytes (see
 * set_footer). Since a region's blocks physically partition it with no gaps, the
 * 8 bytes immediately before ANY block's header are that block's predecessor's
 * footer — which turns "find the block before me" from an O(n) list walk into
 * two reads:  prev = (char*)block - *(size_t*)((char*)block - FOOTER_SIZE).
 * That is what makes backward coalescing in my_free O(1).
 *
 * Unlike CANARY/DEBUG_LEAK this is NOT behind a debug flag — it's a real
 * allocator feature, always compiled in. It costs 8 bytes per block, which every
 * size computation must reserve (my_malloc's padding, new_region's `needed`, the
 * split threshold, and my_realloc's in-place check and copy length).
 *
 * Note HEADER_SIZE is unaffected: the footer lives at the block's END, inside
 * b->size, not in the header.
 */
#define FOOTER_SIZE ((size_t)8)
#define MIN_BLOCK_SIZE 16
#define REGION_HEADER_SIZE 16              /* sizeof(struct region), kept 16 so blocks stay aligned */
#define DEFAULT_REGION_SIZE (1024 * 1024)  /* floor size per region, to amortize the mmap syscall */

#ifdef DEBUG_LEAK
#define HEADER_SIZE 64
#else 
#define HEADER_SIZE 48
#endif
/*
 * Stage 11 — DEBUG CANARIES (compile-time opt-in via -DDEBUG_CANARY).
 *
 * A canary is a known sentinel written just past each allocation's requested
 * bytes. If the caller writes past their buffer, they clobber the canary;
 * my_free/my_realloc check it before touching the block and abort() with a
 * diagnostic if it changed — turning a silent heap overflow into a loud,
 * located failure. Same idea as an AddressSanitizer redzone, done by hand.
 *
 * The whole feature lives behind #ifdef DEBUG_CANARY, so a normal build carries
 * zero space/time overhead and is byte-identical to Stage 10.
 */
#ifdef DEBUG_CANARY
#define CANARY 0xDEADBEEFCAFEBABEULL      /* the sentinel value (hexspeak) */
#define CANARY_SIZE ((size_t)8)           /* one uint64_t, written after the payload */
#endif

#define NUM_CLASSES 32

struct block {
  /* 
  Size includes the header as well not just the data payload
  */
  size_t size;
  
  int is_free; // 1 indicates whether the block in question is available or handed out
  
#ifdef DEBUG_CANARY
  /* The caller's ORIGINAL (un-rounded) request. `size` is the rounded total;
   * `req_size` pins exactly where the caller's data ends and the canary begins
   * (payload + req_size). Only meaningful while the block is allocated. */
  size_t req_size;
#endif

  struct block *next;

  struct block *next_free;

  struct block *prev_free;

#ifdef DEBUG_LEAK
  /* WHERE this block was allocated FROM — the return address of whoever called
   * my_malloc, captured with __builtin_return_address(0). Note this is an
   * address in the TEXT (code) segment, NOT in the heap: it names the calling
   * instruction, not the memory. That's the distinction that makes a leak report
   * actionable — the payload address (block + HEADER_SIZE) says *which object*
   * leaked and changes every run, while alloc_site says *which line of code* did
   * it, and survives as `addr2line -e allocator-leak <addr>` -> file:line.
   *
   * Like req_size, this is an ALLOCATED-block property: my_malloc sets it when
   * it hands the block out. Free blocks (a fresh region's initial block, a split
   * remainder) never have one, and report_leaks never reads theirs since it only
   * looks at is_free == 0 blocks. */
  void* alloc_site;
#endif
};

struct region {
  
  size_t size;

  struct region *next;

};

/* Head of the chain of mmap-backed regions. Non-static so the tests can inspect
 * heap structure directly (test 4's coalescing check walks it). */
extern struct region *regions;

/* ---- public allocator API ---- */
void  mm_init(void);
void *my_malloc(size_t size);
void  my_free(void *ptr);
void *my_calloc(size_t n, size_t size);
void *my_realloc(void *ptr, size_t size);

/* ---- introspection / debug facilities ---- */
int    check_heap(void);       /* structural invariants; 0 = healthy */
void   dump_list(void);        /* print every block in every region */
size_t report_leaks(void);     /* Stage 12; returns count of still-allocated blocks */

/* ---- internals exposed for the tests / preload shim ---- */
struct region *new_region(size_t min_bytes);
void   set_footer(struct block *b);
size_t size_class(size_t n);
void   fl_insert(struct block *b);
void   fl_remove(struct block *b);
int    canary_check(struct block *block);

#endif /* ALLOCATOR_H */
