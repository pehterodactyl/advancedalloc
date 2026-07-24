#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <assert.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>
#include <sys/wait.h>
#include <signal.h>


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
#define MAX_ALLOC 16384
#define MIN_BLOCK_SIZE 16
#define MAX_LIVE 128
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

#define NUM_CLASSES 32
static struct block* free_lists[NUM_CLASSES];

struct slot {
  void *ptr;
  size_t size;
  unsigned char tag;
};

struct region {
  
  size_t size;

  struct region *next;

};

static struct slot live[MAX_LIVE];

/* Head of the chain of mmap-backed regions; replaces the old single `heap[]`. */
static struct region *regions = NULL;

size_t size_class(size_t n);

size_t report_leaks(void);

/*
 * align16(n) — round n UP to the next multiple of 16.
 *
 * Bit trick: adding 15 pushes past the current 16-boundary (unless already on
 * one), then masking off the low 4 bits (& ~15) snaps back down to the boundary
 * — net effect is a round-up. The mask is made size_t-wide so it clears the low
 * bits across the full 64-bit value, not just an int's worth.
 */
static size_t align16(size_t n) {
  return (n + 15) & (size_t)~15;
}

void fl_insert(struct block* b) {
  size_t c = size_class(b->size);
  struct block* head = free_lists[c];
  b->next_free = head;
  b->prev_free = NULL;
  if (head) {
    head->prev_free =b;
  }
  free_lists[c] = b;
}

void fl_remove(struct block* b) {
  if (b->prev_free) {
    b->prev_free->next_free = b->next_free;
  }
  else {
    free_lists[size_class(b->size)] = b->next_free;
  }
  if (b->next_free) {
    b->next_free->prev_free = b->prev_free;
  }
  b->next_free = NULL;
  b->prev_free = NULL;
}

void* my_malloc(size_t size);
void my_free(void* ptr);
void set_footer(struct block* b);

int canary_check(struct block* block);


/*
 * new_region(min_bytes) — obtain a fresh mmap-backed segment from the OS and
 * format it as a self-contained mini-heap (one big free block).
 *
 * This is the SINGLE chokepoint for mmap: mm_init (to create the first region)
 * and my_malloc (to grow when nothing fits) both go through here, so every
 * OS-level detail — page rounding, the MAP_FAILED check, header layout, and
 * linking into the `regions` chain — lives in exactly one place.
 *
 * Sizing folds three concerns together:
 *   needed = REGION_HEADER_SIZE + HEADER_SIZE + align16(min_bytes)
 *            \_ region header _/  \_ block hdr _/  \_ payload we must fit _/
 * then floored at DEFAULT_REGION_SIZE (one mmap serves many future mallocs,
 * amortizing the syscall) and rounded UP to a whole page (mmap deals in pages;
 * matching region->size to the real mapping lets munmap reclaim it exactly).
 *
 * Returns NULL on failure — translating mmap's MAP_FAILED sentinel into the
 * allocator's own NULL convention so nothing downstream has to know about mmap.
 */
struct region *new_region(size_t min_bytes) {

  size_t needed = REGION_HEADER_SIZE + HEADER_SIZE + FOOTER_SIZE + ((min_bytes + 15) & ~(15));
  size_t size = needed > DEFAULT_REGION_SIZE ? needed: DEFAULT_REGION_SIZE;
  size_t page = (size_t) sysconf(_SC_PAGESIZE);
  size = (size + page -1) & ~(page -1);              /* round up to a whole page */

  void *p = mmap(NULL, size, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED) {
    return NULL;
  }

  /* The region header sits at the base of the mapping; `size` records the FULL
   * mapping length (header included) so munmap can hand it all back later. */
  struct region *region = (struct region *)p;
  memset(region, 0, sizeof(struct region));
  region->size = size;

  /* Everything after the region header is one big free block — a fresh region
   * starts life exactly like the original single heap did at mm_init. next is
   * NULL, which is what stops forward-coalescing from crossing into another
   * region (the boundary-safety property). */
  struct block* block = (struct block*)((char*)p + REGION_HEADER_SIZE);
  memset(block, 0, sizeof(struct block));

  block->size = size - REGION_HEADER_SIZE;
  set_footer(block);

  block->is_free = 1;
  block->next = NULL;
  
  fl_insert(block);
  /* Prepend into the regions chain (O(1); order doesn't matter for correctness). */
  region->next = regions;
  regions = region;

  return region;
}

/*
 * mm_init() — reset the allocator to a clean, freshly-initialized state.
 *
 * Two jobs:
 *   1. TEARDOWN: munmap every region in the chain, handing all memory back to
 *      the OS. This is what keeps the test suite isolated — each test calls
 *      mm_init(), so without reclamation regions would leak and pile up across
 *      tests. The loop saves ->next BEFORE the munmap, because that pointer
 *      lives inside the very mapping being unmapped (read-after-free otherwise).
 *   2. FRESH START (eager model): create the first region immediately via
 *      new_region(0), so after mm_init the heap is always "one region holding
 *      one big free block" — the direct analog of the old single-heap starting
 *      state, and never an empty chain the rest of the allocator must special-case.
 *
 * The `regions = NULL` between the two is load-bearing, not cleanup: new_region
 * reads `regions` to prepend the fresh region, so if we didn't null it first it
 * would link onto the just-freed chain.
 */
void mm_init(void) {

  struct region* curr = regions;
  while (curr) {
    struct region* next_region = curr->next;
    munmap(curr, curr->size);
    curr = next_region;
  }
  
  regions = NULL;
  for (int i = 0; i < NUM_CLASSES; i++) {
    free_lists[i] = NULL;
  }
  regions = new_region(0);
  
}


/*
 * my_malloc(size) — hand the caller `size` usable PAYLOAD bytes.
 *
 * Watch the two different "size"s in play, they do NOT mean the same thing:
 *   - the `size` PARAMETER is payload-only. The caller is asking for `size`
 *     usable bytes and knows nothing about the header (it's private metadata),
 *     so this number never includes the header.
 *   - the `size` FIELD (block->size) is TOTAL: header + payload.
 *
 * The allocator's job is to translate a payload request into a total block
 * size by adding the header. That's why every time the PARAMETER `size`
 * appears below, it's paired with `+ sizeof(struct block)`:
 *
 *     total = sizeof(struct block) + size
 *               \__ header __/        \__ payload (the parameter) __/
 */
/*
void* my_malloc(size_t size) {
  size = align16(size);
  struct block* curr = NULL;
  struct region* region = regions;
  while (region) {
    struct block* curr_block = (struct block*)((char*)region + REGION_HEADER_SIZE);
    while (curr_block) {
      if (curr_block->size >= size + HEADER_SIZE && curr_block->is_free) {
        curr = curr_block;
        break;
      }
    curr_block = curr_block->next;
    }
  if (curr) {
    break;
  }
  region = region->next;
  } 
    struct region* new_reg = new_region(size);
    if (!new_reg) {
      return NULL;
    }
    curr = (struct block*)((char*)new_reg + REGION_HEADER_SIZE);
  }
  
  size_t old_size = curr->size;
  struct block* old_next = curr->next;
  struct block* block= curr;

  block->is_free = 0;


  if (curr->size <= size + 2 * HEADER_SIZE + MIN_BLOCK_SIZE) {
    block->size = curr->size;
    curr = old_next;
  }
  else {
    block->size = size + HEADER_SIZE;
    curr = (struct block*)((char*) block + block->size);
    curr->is_free = 1;
    curr->size = old_size - (block->size);
    curr->next = old_next;
  }


  block->next = curr;

  return (char*) block + HEADER_SIZE;
}*/

void* my_malloc(size_t size) {
  
  struct block* final = NULL;

  
#ifdef DEBUG_CANARY
  size_t req_size = size; 
  size += CANARY_SIZE;
#endif

  size += FOOTER_SIZE;

  size = align16(size);
  for (int i = size_class(size + HEADER_SIZE); i < NUM_CLASSES; i++) {
    struct block* curr = free_lists[i];
    while (curr) {
      if (curr->size >= size + HEADER_SIZE) {
        final = curr;
        break;
      }
      curr = curr->next_free;
    }
    
    if (curr) {
      break;
    }
  }
  
  if (!final) {
    struct region* reg = new_region(size);
    if (!reg) {
      return NULL;
    }
    final = (struct block*)((char*)reg + REGION_HEADER_SIZE);
  }
  final->is_free = 0;
  fl_remove(final);
  //found a free block that can accomodate our space proceed as we did in the previous iteration of my_malloc

  if (final->size > 2 * HEADER_SIZE + size + MIN_BLOCK_SIZE + FOOTER_SIZE) {
    struct block* new_next = (struct block*)((char*)final + size + HEADER_SIZE);
    size_t old_size = final->size;
    struct block* old_next = final->next;
    final->size = size + HEADER_SIZE;
    final->next = new_next;
    
    new_next->size = old_size - size - HEADER_SIZE;
    set_footer(new_next);
    
    new_next->next = old_next;
    new_next->is_free =1;
    fl_insert(new_next);
  }
  set_footer(final);

#ifdef DEBUG_CANARY
  /* Record the raw request and stamp the canary just past the caller's bytes.
   * The block was sized with an extra CANARY_SIZE reserved up front, so the
   * canary always fits inside the payload capacity (with maybe a little slack). */
  final->req_size = req_size;
  uint64_t canary = CANARY;
  memcpy((char*)final + (HEADER_SIZE + final->req_size), &canary, CANARY_SIZE);
#endif

#ifdef DEBUG_LEAK
  final->alloc_site = __builtin_return_address(0);
#endif
  
  return (char*)final + HEADER_SIZE;
  
}

/*
 * my_calloc(n, size) — allocate space for n elements of `size` bytes, ZEROED.
 *
 * The zeroing (the memset) is the whole point vs. my_malloc: it delivers a clean
 * slate and, crucially, avoids leaking a previous allocation's stale bytes to the
 * caller.
 *
 * The other job is the OVERFLOW GUARD: `n * size` can wrap around size_t and
 * produce a small total, which would under-allocate while the caller thinks the
 * buffer is huge — a classic heap-overflow vulnerability. We detect the wrap with
 * `total / n != size` (if dividing back doesn't recover `size`, the multiply
 * overflowed), guarding `n != 0` first to avoid a divide-by-zero.
 */
void* my_calloc(size_t n, size_t size) {
  size_t total = n * size;
  if (n != 0 && (total / n != size)) {
    return NULL;
  }
  /* my_malloc already rounds/aligns; no align16 needed here. */
  void* ptr = my_malloc(total);
  if (!ptr) {
    return NULL;   /* propagate OOM without touching memory */
  }
  memset(ptr, 0, total);

  return ptr;
}

/*
 * my_realloc(ptr, size) — resize an allocation while PRESERVING its contents.
 *
 * Preserving the data is the whole reason realloc exists (otherwise the caller
 * would just malloc+free). It folds four cases into one function:
 *   1. ptr == NULL          -> behaves like my_malloc(size).
 *   2. size == 0            -> behaves like my_free(ptr), returns NULL.
 *   3. fits in current block-> return ptr unchanged (no move, no copy).
 *   4. must grow            -> allocate new, copy old payload, free old, return new.
 *
 * Case 4's ORDER is load-bearing: allocate BEFORE freeing so the old data stays
 * intact to copy, and so a failed allocation can return NULL while leaving the
 * original block valid (the realloc contract). Freeing first would let my_malloc
 * stamp a new header over the old payload before we could copy it.
 */
void* my_realloc(void *ptr, size_t size) {
  /* Case 1: nothing to preserve -> just allocate. */
  if (!ptr) {
    return my_malloc(size);
  }
  /* Recover the header to learn the block's size (mirror of my_malloc's return). */
  struct block* block = (struct block*)((char*) ptr - HEADER_SIZE);
  /* Overflow check BEFORE we resize or copy: a clobbered rear canary means the
   * caller wrote past their buffer. `found` is read only for the diagnostic; the
   * pass/fail decision is canary_check's. */
#ifdef DEBUG_CANARY
  uint64_t found;
  memcpy(&found, (char*)block + HEADER_SIZE + block->req_size, CANARY_SIZE);
  if (canary_check(block)) {
    fprintf(stderr, "CANARY CORRUPTED: buffer overflow past %p (req_size %zu): "
            "expected %016llx, found %016llx\n", ptr, block->req_size, 
            (unsigned long long) CANARY, (unsigned long long) found);
    abort();
  }
#endif


  /* Case 2: nothing to keep -> free and report "no allocation". */
  if (size == 0) {
    my_free(ptr);
    return NULL;
  }
  /* Case 3: request already fits the block's payload capacity -> resize in place.
   * With canaries the usable room is capacity MINUS CANARY_SIZE (the canary must
   * still sit after the new data), and we must RELOCATE the canary to the new end
   * and update req_size — otherwise the caller's larger write would clobber the
   * canary still parked at the old offset (exactly the bug the canary once caught). */
#ifdef DEBUG_CANARY
  if (size <= block->size - HEADER_SIZE - CANARY_SIZE - FOOTER_SIZE) {
    block->req_size = size;
    uint64_t c = CANARY;
    memcpy((char*)block + block->req_size + HEADER_SIZE, &c, CANARY_SIZE);
    return ptr;
  }
#else
  if (size <= block->size- HEADER_SIZE - FOOTER_SIZE) {
    return ptr;
  }
#endif
  /* Case 4: grow. Allocate first (keeps old data alive), then copy, then free. */
  void *new_block = my_malloc(size);
  if (!new_block) {
    return NULL;   /* on failure the original block is left untouched */
  }
  /* Copy the OLD payload (block->size - HEADER_SIZE bytes). Safe here because a
   * grow means the new block is larger than the old payload. */
#ifdef DEBUG_CANARY
  size_t n = block->req_size;
#else
  size_t n = block->size - HEADER_SIZE - FOOTER_SIZE;
#endif
  memcpy(new_block, ptr, n);
  my_free(ptr);
  return new_block;
}

/*
 * my_free(ptr) — return a block to the free pool and COALESCE with neighbors,
 * within the block's own region.
 *
 * After marking the block free, we merge it with any adjacent free block so the
 * heap doesn't fragment into unusable scraps. Two directions, unequal difficulty:
 *   - FORWARD (easy): we already hold `block->next`.
 *   - BACKWARD (needs a walk): a singly-linked list has no `prev` pointer, so we
 *     scan the block's region, from its first block, to find whoever points at us.
 *
 * Key invariant we lean on: each region's list fully partitions THAT region into
 * physically-contiguous blocks with no gaps, so "adjacent in the list" is the
 * same as "adjacent in memory". That's why we only test `is_free` and never do
 * address arithmetic to check adjacency. And because every region's list is
 * NULL-terminated, neither merge can cross a region boundary — a block at a
 * region's edge simply has no `next` (forward) or no predecessor (backward) there.
 */
void my_free(void* ptr) {
  /* Recover the header: it sits one header-width before the payload pointer
   * (the exact mirror of my_malloc's return). */
  if (!ptr) {
    return;
  }

  struct block* block =(struct block*)( (char*) ptr - HEADER_SIZE);

  /* Overflow check BEFORE coalescing: a clobbered rear canary means the caller
   * overflowed this buffer. `found` is read only for the message; canary_check
   * makes the decision. Catch it now, while the block still looks as handed out. */
#ifdef DEBUG_CANARY
  uint64_t found;
  memcpy(&found, (char*)block + HEADER_SIZE + block->req_size, CANARY_SIZE);
  if (canary_check(block)) {
    fprintf(stderr, "CANARY CORRUPTED: buffer overflow past %p (req_size %zu): "
            "expected %016llx, found %016llx\n", ptr, block->req_size, 
            (unsigned long long) CANARY, (unsigned long long) found);
    abort();
  }
#endif

  block->is_free = 1;
  struct block* final = block;
  /* FORWARD merge: if the physically-next block is also free, absorb it — grow
   * by its total size and unlink it by skipping over it in the list. */
  if (block->next) {
    if (block->next->is_free) {
      fl_remove(block->next);
      block->size += block->next->size;
      block->next = block->next->next;
      set_footer(block);
    }
  }

  /* Find the region that physically contains this block, by range-checking the
   * pointer against each region's [base, base + size). The backward walk below
   * must start from THIS region's first block, not a single global head. */
  struct region* curr_region = regions;
  struct region* prev_region = NULL;
  while (curr_region) {
    if ((char*)curr_region <= (char*)ptr &&
            (char*)ptr < (char*)curr_region + curr_region->size) {
      break;
    }
    prev_region = curr_region;
    curr_region = curr_region->next;
  }
  /* No region owns this pointer — a foreign or already-freed pointer. Nothing
   * safe to do here, so bail out. */
  if (!curr_region) {
    return;
  }

  /* ---- BACKWARD merge, via KNUTH BOUNDARY TAGS ----
   *
   * A singly-linked list has no `prev` pointer, so finding the block physically
   * before us used to mean walking the region from its first block until we hit
   * whoever pointed at us — O(blocks in region), paid on EVERY free. (That
   * superseded version is kept commented out just below, for the record.)
   *
   * Boundary tags replace the walk with two reads. Every block stores a copy of
   * its own size in a FOOTER at its very end (see set_footer), so the 8 bytes
   * immediately before OUR header are, by construction, our predecessor's footer:
   *
   *     ... [ prev block ............ | prev's FOOTER ][ block ...
   *                                    ^                ^
   *                          block - FOOTER_SIZE        block
   *
   * Read that footer to learn prev's total size, subtract it from our own
   * address, and you land exactly on prev's header — O(1), no traversal:
   *
   *     prev = (char*)block - *(size_t*)((char*)block - FOOTER_SIZE);
   *
   * This is only sound because a region's blocks physically partition it with no
   * gaps, so "the bytes just before me" always belong to my predecessor. It's
   * also why every size assignment must call set_footer immediately: a stale
   * footer here yields a wrong size, a wild `prev` pointer, and silent heap
   * corruption. (check_heap's footer==size invariant is the tripwire for that.)
   *
   * THE GUARD below is essential: if `block` is the region's FIRST block there is
   * no predecessor — the bytes before it are the `struct region` header, not a
   * footer — so reading there would produce garbage. Hence the explicit test.
   *
   * The `curr->next == block` condition is a cheap cross-check between the two
   * structures: with correct footers the physical predecessor's `next` must point
   * at us, so a mismatch means something is inconsistent and we skip the merge
   * (failing closed) rather than trusting a suspect pointer. */
  
  /*struct block* curr = (struct block*)((char*)curr_region + REGION_HEADER_SIZE);

  while (curr->next && curr->next != block) {
    curr = curr->next;
  }*/

  if (block != (struct block*)((char*)curr_region + REGION_HEADER_SIZE)) {

    size_t prev_size = *(size_t*)((char*)block - FOOTER_SIZE);
    struct block* curr = (struct block*)((char*)block - prev_size); 

    if (curr->is_free && curr->next == block) {
      /* Predecessor is free: it absorbs `block` (plus whatever `block` already
      * swallowed forward, so free->current->free collapses in one pass). Remove
      * it from its free list BEFORE resizing — fl_remove finds the bucket by
      * size — then re-list happens once, on `final`, at the end. */
      fl_remove(curr);
      curr->size += block->size;
      set_footer(curr);
      curr->next = block->next;
      final = curr;
    }
  }
  /* ---- REGION RECLAMATION vs FREE-LIST INSERT ----
   * `final` is the one free block this operation leaves behind. If it spans the
   * whole region (fully_free) and this isn't the last region, hand the region
   * back to the OS with munmap -- and do NOT list `final`, it's about to be
   * unmapped. Otherwise `final` stays live and must go into its size-class list.
   *
   * Keep-one policy: never reclaim the sole remaining region -- avoids
   * mmap/munmap thrash and keeps `regions` non-empty (the tests rely on it). */
  int sole_region = (prev_region == NULL && curr_region->next == NULL);
  int fully_free  = (final->size + REGION_HEADER_SIZE == curr_region->size
                     && final->next == NULL);

  if (fully_free && !sole_region) {
    /* splice curr_region out of the chain (head vs interior), then unmap it */
    if (prev_region) {
      prev_region->next = curr_region->next;
    } else {
      regions = curr_region->next;
    }
    assert(munmap(curr_region, curr_region->size) == 0);
  } else {
    fl_insert(final);
  }

}

/*
 * set_footer(b) — write b's own size into its boundary tag (footer), the last
 * FOOTER_SIZE bytes of the block.
 *
 *   [ header | payload / canary / slack | FOOTER ]
 *   ^b                                   ^b + b->size - FOOTER_SIZE
 *   |<─────────────── b->size ──────────────────>|
 *
 * The footer is a COPY of b->size, not an addition to it — b->size already spans
 * the whole block, footer included. It exists so the NEXT block can find *us* in
 * O(1): the bytes immediately before any block's header are its predecessor's
 * footer, so `prev = (char*)block - <that footer>` lands on our header. That's
 * what replaced my_free's O(n) predecessor walk.
 *
 * Takes a `struct block *` (not a payload pointer) because both things it needs
 * — the block's start address and its total size — live in the header, and every
 * caller is internal code already holding one.
 *
 * THE RULE: call this immediately after EVERY assignment to a block's size —
 * new_region's initial block, both blocks in my_malloc's split, and both merges
 * in my_free. A stale footer means the next backward-coalesce reads a wrong size,
 * computes a wild `prev` pointer, and corrupts the heap. check_heap's
 * footer == size invariant is the tripwire that catches a missed call.
 *
 * memcpy (rather than a cast-store) keeps this uniform with the canary write and
 * immune to alignment complaints, though in practice the address is 8-aligned
 * since block sizes are multiples of 16.
 */
void set_footer(struct block *b) {
  size_t block_size = b->size;
  memcpy((char*)b + b->size - FOOTER_SIZE, &block_size, FOOTER_SIZE);
}


/*
 * canary_check(block) — read the block's rear canary and compare it to CANARY.
 * Returns 0 if intact, -1 if it was overwritten (an overflow past the caller's
 * req_size bytes). Uses memcpy because payload+req_size is almost never
 * 8-aligned, so a direct uint64_t load there would be undefined behavior.
 */

#ifdef DEBUG_CANARY
int canary_check(struct block* block) {
  uint64_t seen;
  memcpy(&seen, (char*)block + HEADER_SIZE + block->req_size, CANARY_SIZE);
  return seen == CANARY ? 0 : -1;
}
#endif


/*
 * dump_list() — print every block across every region, for eyeballing the heap.
 * Outer loop walks the regions chain; inner loop walks each region's own
 * NULL-terminated block list from its first block.
 */
void dump_list(void) {
  printf("\n start of new list \n");
  for (struct region* r = regions; r != NULL; r = r->next) {
    printf("== region %p, size %zu ==\n", (void*)r, r->size);
    struct block* curr = (struct block*)((char*)r + REGION_HEADER_SIZE);
    while (curr) {
      printf("total block size %zu", curr->size);
      printf(" %s\n", curr->is_free ? "free" : "used");
      printf("memory pointer address: %p\n", (void*)curr);
      curr = curr->next;
    }
  }
  printf("\n end of new list\n");
}

/*
 * report_leaks() — Stage 12: report every allocation still outstanding, and
 * return how many there are.
 *
 * The key insight is that this needs NO separate tracking table and costs
 * nothing until called: the allocator already knows what's live. Every block
 * carries is_free, and every block sits in some region's physical chain — so a
 * leak check is just the same nested walk as check_heap/dump_list (outer over
 * `regions`, inner from region + REGION_HEADER_SIZE following ->next), reporting
 * each block with is_free == 0 instead of asserting invariants. The is_free bit
 * IS the liveness record.
 *
 * "Still allocated" only *means* "leaked" when you call this at exit (or at the
 * end of a test) — nobody is going to free them at that point. Mid-program it
 * simply lists what's currently live.
 *
 * Each report prints three fields: the size, the payload address (which object,
 * in the heap), and — under DEBUG_LEAK — the alloc_site (which line of code, in
 * the text segment). Everything goes to stderr, deliberately: stdout is
 * block-buffered when redirected, so mixing streams can print the summary BEFORE
 * the lines it summarizes.
 *
 * Returns the COUNT of leaked blocks, which is what makes it testable:
 *   assert(report_leaks() == 0);   clean run
 *   assert(report_leaks() == 2);   deliberate-leak test
 * The printed report is for a human; the return value is for your asserts.
 */
size_t report_leaks(void) {
  struct region* curr_region = regions;
  size_t num_leaks = 0;
  size_t total_bytes = 0;
  
  while (curr_region) {
    struct block* curr_block = (struct block*)((char*)curr_region + REGION_HEADER_SIZE);
    while (curr_block) {
      if (!curr_block->is_free) {
        num_leaks++;
#ifdef DEBUG_CANARY
        size_t sz = curr_block->req_size;
        total_bytes += sz;
#else
        size_t sz = curr_block->size - HEADER_SIZE;
        total_bytes += curr_block->size - HEADER_SIZE;
#endif

        void* payload_address = (void*)((char*)curr_block + HEADER_SIZE);
#ifdef DEBUG_LEAK
        void* alloc_site = curr_block->alloc_site;
#endif
        fprintf(stderr, "Leaked block size %zu\n", sz);
        fprintf(stderr, "Leaked block payload address %p\n", payload_address);
#ifdef DEBUG_LEAK
        fprintf(stderr, "Leaked allocation site %p\n", alloc_site);
#endif
      
      }
      curr_block = curr_block->next;
    }
    curr_region = curr_region->next;
  }
  fprintf(stderr, "%zu blocks leaked, %zu bytes_total\n", num_leaks, total_bytes);
  return num_leaks;
}



/*
 * check_heap() — assert the free list's structural invariants. This is the
 * stress test's "internal" oracle, called after every operation.
 *
 * Outer loop over regions; each region is checked as its own contiguous
 * mini-heap. Within a region the check is ONE linear walk carrying three pieces
 * of state:
 *   expected   — the list node (follows ->next)
 *   curr       — where the next block SHOULD physically start (advances by size)
 *   total/prev_free — running size sum, and the previous block's free flag
 *
 * The workhorse is the single equality `expected == curr`: because a region's
 * blocks fully partition it, that proves THREE invariants at once — no gaps, no
 * overlaps, and list-order == memory-order. prev_free RESETS per region (a block
 * ending one region isn't physically adjacent to one starting the next), and the
 * total is checked per region against `region->size - REGION_HEADER_SIZE`.
 *
 * Returns 0 if healthy, -1 on the first broken invariant (so call sites read
 * naturally as `assert(check_heap() == 0)`).
 */
int check_heap(void) {
  struct region* curr_region = regions;
  while (curr_region) {
    struct block* expected =(struct block*)((char*)curr_region+REGION_HEADER_SIZE);
    char* curr = (char*)expected;
    size_t total = 0;
    int prev_free = 0;
    while (expected) {   
    /* The workhorse: node must sit exactly where the running address predicts.
     * Catches gaps, overlaps, and list/memory-order mismatches in one test. */
      if (expected != (struct block*) curr) {
        return -1;
      }
    /* Coalescing invariant: two physically-adjacent free blocks should never
     * survive a free() — they must have merged. */
      if (prev_free && expected->is_free) {
        return -1;
      }
    /* Every block size is a clean multiple of 16 (alignment sanity). */
      if (expected->size % 16 != 0) {
        return -1;
      }

      size_t foot;
      memcpy(&foot, (char*)expected + expected->size - FOOTER_SIZE, FOOTER_SIZE);
      if (foot != expected->size) {
        return -1;
      }

      expected = ((struct block*)curr)->next;
      total += ((struct block*) curr)->size;
      prev_free = ((struct block*)curr)->is_free;    
      curr = curr + ((struct block*) curr)->size;

  }
  if (total+REGION_HEADER_SIZE != curr_region->size) {
    return -1;
  }
  curr_region = curr_region->next;
}

  return 0;
  
}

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

size_t size_class(size_t n) {
  size_t power = 0;
  while (n) {
    power++;
    n>>=1;
  }

  if (power >= NUM_CLASSES) {
    return NUM_CLASSES - 1;
  }

  return power;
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
