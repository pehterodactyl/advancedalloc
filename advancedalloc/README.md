# Advanced Allocator

A memory allocator built from scratch in C, growing one stage at a time from a
trivial bump allocator into a full `malloc` replacement. Each stage earns its
place by fixing a concrete limitation of the stage before it.

## The arc

These aren't separate programs — they're one allocator growing up. The spine is
*how memory is tracked*:

| Stage | Feature | What it fixes |
|-------|---------|---------------|
| 1  | Fixed-buffer bump allocator      | Simplest possible thing; shows *why* you need more |
| 2  | Free-list allocator              | First design that can actually reclaim memory |
| 3  | Block headers                    | Records each block's size/state so free can work |
| 4  | Splitting                        | A big free block satisfies a small request without waste |
| 5  | Coalescing                       | Freed neighbors merge back instead of fragmenting forever |
| 6  | `calloc` / `realloc`             | Built on top of `malloc`/`free` |
| 7  | Heap visualizer                  | Instrument to inspect the heap |
| 8  | Randomized stress tests          | Instrument to hammer the allocator |
| 9  | `mmap`-backed heap               | Grow beyond a fixed buffer; get memory from the OS on demand |
| 10 | Segregated free lists            | Fast allocation by binning blocks by size |
| 11 | Debug canaries                   | Detect buffer overflows |
| 12 | Leak detector                    | Find unfreed blocks |
| 13 | `LD_PRELOAD` malloc replacement  | Drop it in as the *real* system malloc |

## Stage 1 — Fixed-buffer bump allocator

### Why textbooks skip it

You won't find "bump allocator" in OSTEP's index. Textbooks jump straight to
*free-space management* — the hard problem of handing out and **reclaiming**
arbitrary-sized chunks. A bump allocator is the degenerate case that gives up on
reclamation entirely, so it's too trivial to earn a section. Its academic name
is a **region / arena / linear allocator**, and the technique is "region-based
memory management." Those are the keywords to search for.

### The mechanics

Treat the whole buffer as split into exactly **two regions** by a single
dividing line — everything *before* the line is handed out, everything *after*
is free. That line is the only state you keep.

```
 heap[]:  [ used used used | free free free free free ]
          ^                ^                          ^
          start           offset (the "bump")        end
```

- **Allocate(size):** the answer is just "wherever the line currently is."
  Record the current offset as the return pointer, then slide the line forward
  by `size`. Two operations, **O(1)**, no searching.
- **Exhaustion:** if sliding forward would pass `end`
  (`offset + size > capacity`), return `NULL`.

### The two consequences (these motivate Stage 2)

1. **You cannot free one object.** There's no record of where objects start or
   how big they are — just the one line. Freeing an object in the middle would
   leave a hole the allocator has no way to describe or reuse. So individual
   `free()` is a no-op.
2. **You *can* free everything at once** by resetting the line back to `start`.
   Mass deallocation is instant — which is exactly why compilers, request
   handlers, and game frames use arenas.

### Alignment (the one subtlety)

Callers store `int`s, pointers, `double`s at the address you return, and those
types must sit at addresses that are multiples of their size (8 or 16 bytes
typically). So you don't return the raw offset — you round it *up* to the next
alignment boundary first.

## Stage 9 — mmap-backed heap (growable, multi-region)

Stages 1–8 live in a fixed static `heap[]`: its size is frozen at compile time,
and when it fills, `my_malloc` returns `NULL`. Stage 9 replaces that with memory
requested from the OS at runtime via `mmap`, and — the real upgrade — **grows the
heap on demand** instead of failing.

### Why growth isn't a small change

`mmap` hands back **page-aligned, zero-filled, anonymous** memory:

```c
mmap(NULL, len, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0)
```

Page alignment (4096) is ≥ 16, so the alignment invariant holds for free. But a
*second* `mmap` region is **not physically contiguous** with the first, and the
whole allocator so far rests on *one contiguous heap*: "list order == memory
order," coalescing by physical adjacency, and `check_heap`'s `curr == expected`
contiguity check. Multiple disjoint regions break all three. So growth means
generalizing to a **multi-segment heap**.

### How mmap gives you memory: chunking + lazy paging

The kernel separates two things that "allocating memory" normally blurs
together:

- **Reserving virtual address space** — recording that a range of addresses is
  *valid*. `mmap` does this eagerly for the whole region. Cheap: it just adds a
  **VMA** (virtual memory area) and marks the page-table entries "not present."
- **Committing physical RAM** — assigning a real page frame. **Deferred until
  first touch.**

**Demand paging.** When `mmap` returns, nothing physical backs the region. The
first read/write to a page triggers a hardware **page fault**; the kernel's
handler grabs a frame, zero-fills it, patches the page table, and resumes your
instruction — invisibly. So resident memory (RSS) grows page-by-page as you
touch it, while virtual size (VSZ) is the whole mapping from the start.

**The zero-page trick.** Every not-yet-written anonymous page is mapped
copy-on-write to a single shared read-only "zero page." Reading untouched memory
costs nothing (no frame allocated); only the first *write* allocates a private
frame. That's why anonymous memory reads as zero and why an untouched slab is
essentially free — which is what makes the `DEFAULT_REGION_SIZE` floor safe.

**Overcommit.** Because commitment is lazy, the kernel lets you `mmap` far more
than you have RAM+swap; the reckoning (OOM killer) comes later, at touch time.
So a big `mmap` succeeds cheaply and instantly.

**Chunking.** Allocators exploit this: request memory in big **chunks**
(page-rounded), then retail small pieces out. One syscall amortizes over
thousands of `malloc`s, and lazy paging means the unused tail costs nothing until
carved and written. glibc does exactly this — `brk` for small allocations,
`mmap` for large ones (above `M_MMAP_THRESHOLD`, ~128 KB). `new_region` is the
same pattern: one `mmap` per region, `my_malloc` retails it out.

**Giving it back.** `munmap` drops the VMA and frees the frames — genuinely
returning memory to the OS (unlike `free`, which keeps it in-process).
`madvise(MADV_DONTNEED / MADV_FREE)` releases frames while keeping the mapping.

**Further reading:** OSTEP Ch. 18–22 (paging/swapping,
<https://pages.cs.wisc.edu/~remzi/OSTEP/>); CS:APP Ch. 9 (virtual memory →
demand paging → malloc, in one chapter); Gustavo Duarte, "How the Kernel Manages
Your Memory" (<https://manybutfinite.com/post/how-the-kernel-manages-your-memory/>);
`man 2 mmap` / `man 2 madvise` / `man 3 malloc`; Drepper, "What Every Programmer
Should Know About Memory"; the "Understanding glibc malloc" write-ups.

### The core reframe — each region is a self-contained mini-heap

Everything built for the single `heap[]` (block list, split, coalesce,
`check_heap`) becomes the logic for *one* region. Then a handful of regions are
chained together, with an outer "which region?" layer on top.

```
regions:  [ region 1 ] --> [ region 2 ] --> ... --> NULL   (chain of mmap'd segments)
              |
   each region is laid out as:
   [ struct region header | block | block | block | ... ]  (its own block list)
   ^base                   ^first block = base + REGION_HEADER_SIZE
```

### Design decisions

1. **Region metadata lives at the base of each mmap'd region** — a small
   `struct region { size_t size; struct region *next; }` at offset 0, block area
   after it. Self-contained: one `mmap` creates it, one `munmap` reclaims it.
2. **Per-region, independently NULL-terminated block lists** (not one global
   list). The key safety property: a region's last block has `next == NULL`, so
   **forward-coalescing physically cannot cross into another region** — it stops
   at `NULL`. Boundary safety falls out for free.
3. **A region's first block is *computed*, not stored** — always at
   `(char*)region + REGION_HEADER_SIZE`. So `struct region` needs no `head` field.
4. **`my_free` finds a block's region by a range check** — walk the `regions`
   chain for the one where `base <= ptr < base + size`. O(#regions), and it means
   **no change to `struct block`**.
5. **Growth policy:** when no region fits, `mmap` a new one sized
   `max(DEFAULT_REGION_SIZE, page_round(request + headers))` — standard-size
   regions for ordinary requests, but a single huge request still gets a region
   big enough to hold it.
6. **munmap of fully-free regions: deferred.** Returning an all-free region to
   the OS adds a shrink path and interacts with Stage 12 (leak detection); get
   grow-and-allocate solid first, add reclamation as a follow-up.

### What changes

- `mm_init` + a new `new_region` helper (mmap, write header, init one big free
  block, link into `regions`).
- `my_malloc`: an outer region loop + the grow path when nothing fits.
- `my_free`: a range check to pick the region, then the existing coalesce runs
  *within* it (unchanged, thanks to per-region NULL termination).
- `check_heap`: loop over regions, checking contiguity per-segment.

## Stage 12 — Leak detector (compile-time opt-in via `-DDEBUG_LEAK`)

A leak detector reports allocations that are **still live when you check**. Run
it at program exit and anything unfreed is, by definition, a leak.

### The heap-walk approach

The allocator already knows what's live — every block carries an `is_free` flag,
and every block sits in a region's physical chain. So the detector needs no
separate tracking table and costs nothing until you call it:

```
for each region:
    for each block in it:
        if (!block->is_free):
            report it   /* allocated at exit == leaked */
```

That's structurally the same nested walk as `check_heap`/`dump_list` — outer over
`regions`, inner from `(char*)region + REGION_HEADER_SIZE` following `->next`.
The `is_free` bit *is* the liveness record.

### Call-site capture — and the two addresses

The heap walk alone tells you *what* leaked but not *where it came from*, which is
what makes a report actionable. So each block also records, under `DEBUG_LEAK`:

```c
#ifdef DEBUG_LEAK
  void *alloc_site;   /* set in my_malloc: __builtin_return_address(0) */
#endif
```

**The key distinction — these are addresses in two different parts of the address
space, answering two different questions:**

| | What it is | Which segment | Answers |
|---|---|---|---|
| **payload address** (`block + HEADER_SIZE`) | the pointer `my_malloc` returned | **heap** (the mmap'd region) | *which object* leaked, and where its bytes live |
| **`alloc_site`** (`__builtin_return_address(0)`) | the instruction right after the `my_malloc(...)` call in the caller | **text (code)** | *which line of code* allocated it |

```
alloc_site  ──> 0x4011a3    TEXT segment   "main.c:42 called malloc here"
payload     ──> 0x7f3c...   HEAP           "the 64 leaked bytes live here"
```

Why `alloc_site` is the actionable half: the payload address is a *different value
every run* (allocation order, ASLR), so "something leaked at `0x7f3c2a80`" doesn't
tell you what to fix. The call site does — resolve it with:

```
addr2line -e allocator-leak 0x4011a3      ->  main.c:42
```

So a leak line reads *"64 bytes at `0x7f3c2a80`, allocated from `0x4011a3`"* — the
first half says what and how much, the second says whose fault.

### Caveats

- **Internal callers muddy the site.** `my_calloc` and `my_realloc` call
  `my_malloc` internally, so their allocations record a site *inside the
  allocator* rather than in user code. Real tools walk further up the stack.
- **`alloc_site` is an allocated-block property** — like `req_size`, it's only set
  when `my_malloc` hands a block out. Free blocks (a fresh region's initial block,
  a split remainder) don't have one, and `report_leaks` never reads theirs since
  it only looks at `is_free == 0` blocks.
- `__builtin_return_address` is a GCC/Clang extension (fine on both), and needs no
  API change — which matters for Stage 13's `LD_PRELOAD`, where `malloc` can't be
  a macro.

## Stage 13 — `LD_PRELOAD` malloc replacement

The finale: build the allocator as a shared library that defines the *real*
`malloc`/`free`/`calloc`/`realloc`, so any dynamically-linked program's
allocations land on our code.

```bash
make preload                       # builds liballoc.so
LD_PRELOAD=./liballoc.so ls
```

### How it works — symbol interposition

A program that calls `malloc` doesn't embed malloc's code; it emits a call to an
*undefined symbol* and a dependency on libc. At runtime the dynamic linker
resolves each symbol by searching loaded objects **in order**, taking the **first**
definition found:

```
1. the executable itself
2. libraries from LD_PRELOAD   <- our .so is spliced in HERE
3. the program's DT_NEEDED libs (libc.so, ...)
```

`LD_PRELOAD` does exactly one thing: put our library ahead of libc. The
redirection itself happens through the **PLT/GOT** — a call compiles to
`call malloc@plt`, which jumps to an address the linker writes into the GOT.
Nothing rewrites the caller's instructions; the linker just fills a
function-pointer table with our address instead of glibc's.

Crucially, glibc's malloc is **deliberately interposable**, so even libc's own
internal allocations (`printf`'s buffer, `strdup`) route through the PLT and land
on us. Verify with:

```bash
LD_DEBUG=bindings LD_PRELOAD=./liballoc.so ./prog 2>&1 | grep "\`malloc'"
```

Note we *replace* rather than *interpose*: the shim forwards to `my_malloc`, so
`dlsym(RTLD_NEXT, "malloc")` is unnecessary — that's only needed when you want to
call through to the original.

### The file split

A `.so` can't carry the test harness's `main()`, so this stage forced the split
deferred since Stage 10: `allocator.c` (implementation), `allocator.h`
(interface + layouts), `tests.c` (main/tests/stress), `preload.c` (the shim).

One hazard the split introduces: `HEADER_SIZE` and `struct block`'s layout are
**flag-dependent** (`DEBUG_CANARY`/`DEBUG_LEAK`). Compiling the two translation
units with *different* flags gives them disagreeing struct layouts — a silent ABI
mismatch. The Makefile passes identical flags to both.

### Known limitations / future work

**1. No thread safety — the big one.** The allocator has *zero* locking, so any
multithreaded program will corrupt the free lists. This is the single thing
between "impressive demo" and "actually usable." The fix is a global mutex in the
shim:

```c
static pthread_mutex_t alloc_lock = PTHREAD_MUTEX_INITIALIZER;

void *malloc(size_t size) {
    pthread_mutex_lock(&alloc_lock);
    if (!regions) mm_init();
    void *p = my_malloc(size);
    pthread_mutex_unlock(&alloc_lock);
    return p;
}
```

Lock in the **shim only**, never inside the allocator: `my_realloc` calls
`my_malloc`/`my_free` *directly* (not through the interposed symbols), so a plain
non-recursive mutex can't deadlock on itself. A single global lock serializes all
allocation — real allocators use per-thread caches or arenas precisely to avoid
that contention, which is why glibc has arenas and tcmalloc has thread caches.

**2. Missing alignment symbols: `posix_memalign` / `aligned_alloc` / `memalign`.**
Currently unhandled, so glibc services them from *its* heap; if the program later
frees such a pointer through our `free`, `my_free`'s range check finds no owning
region and returns harmlessly — a leak, not a crash (that defensive branch earns
its keep here).

Implementing them is **not** a trivial forward, because of an assumption baked
into the whole design: `my_free` recovers the header with `ptr - HEADER_SIZE`,
which only works because the payload is *always* at exactly `block + HEADER_SIZE`.
An aligned allocation must return a pointer shifted to hit, say, a 4096-byte
boundary — breaking that invariant. The standard fixes are:

- over-allocate by `alignment + HEADER_SIZE`, return the first aligned address,
  and store the *offset back to the real block header* in the bytes immediately
  preceding the returned pointer, or
- write a marker/back-pointer just before the payload and have `my_free` detect it.

Either way `my_free` must learn to distinguish a normal payload pointer from a
shifted one — which is why this is a design change, not a shim addition.

**3. Other gaps:** no `malloc_usable_size`, and don't `export LD_PRELOAD`
globally — a bug would take down every process, including your shell.

## Reading sources

Ranked for this project:

1. **CS:APP (Bryant & O'Hallaron), Ch. 9.9 "Dynamic Memory Allocation"** — best
   single source for Stages 2–6. Implicit/explicit free lists, headers,
   splitting, coalescing, with diagrams.
2. **OSTEP Ch. 17 "Free-Space Management"** —
   <https://pages.cs.wisc.edu/~remzi/OSTEP/vm-freespace.pdf> — free; covers
   splitting/coalescing/free-list strategies (best-fit, first-fit) for
   Stages 2–5.
3. **"A Malloc Tutorial" by Marwan Burelle** — a from-scratch `malloc` using
   `sbrk`/`mmap`, headers, and coalescing. Close to Stages 3–9.
4. **phil-opp, "Writing an OS in Rust" — Allocator Designs** —
   <https://os.phil-opp.com/allocator-designs/> — best *prose* explanation of a
   bump allocator specifically, then builds a linked-list allocator. Rust, but
   maps 1:1 to C.
5. **The `bumpalo` crate docs** (Rust) — a production-quality bump allocator's
   API and design notes.
