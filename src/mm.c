#include "mm.h"

#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

/*
 * Explicit free-list allocator using one reserved anonymous mmap region.
 *
 * Layout of each block:
 *   [ header: size | alloc ][ payload ... ][ footer: size | alloc ]
 * Free blocks reuse the payload area to store prev/next free-list pointers.
 * All block sizes are multiples of 8, and payload pointers are 8-byte aligned.
 *
 * The free list is kept in address order. Free and coalescing are immediate.
 */

typedef struct block block_t;

struct block {
    size_t header;
};

#define WSIZE       sizeof(size_t)
#define DSIZE       (2 * WSIZE)
#define MIN_BLOCK    (4 * WSIZE)
#define CHUNK_SIZE   (1u << 18)
#define RESERVE_SIZE (64u << 20)

#define ALIGN(size)      (((size) + (WSIZE - 1)) & ~(WSIZE - 1))
#define PACK(size, alloc) ((size) | (alloc))
#define GET(p)            (*(size_t *)(p))
#define PUT(p, val)       (*(size_t *)(p) = (val))
#define GET_SIZE(p)       (GET(p) & ~(size_t)0x7)
#define GET_ALLOC(p)      (GET(p) & 0x1)
#define HDRP(bp)          ((unsigned char *)(bp))
#define FTRP(bp)          ((unsigned char *)(bp) + GET_SIZE(HDRP(bp)) - DSIZE)
#define NEXT_BLKP(bp)     ((unsigned char *)(bp) + GET_SIZE(HDRP(bp)))
#define PREV_FTRP(bp)     ((unsigned char *)(bp) - DSIZE)
#define PREV_BLKP(bp)     ((unsigned char *)(bp) - GET_SIZE(PREV_FTRP(bp)))
#define PREV_FREEP(bp)    (*(block_t **)((unsigned char *)(bp) + 0))
#define NEXT_FREEP(bp)    (*(block_t **)((unsigned char *)(bp) + WSIZE))

static unsigned char *heap_lo;
static unsigned char *heap_brk;
static unsigned char *heap_hi;
static block_t *free_head;

static size_t max_size(size_t a, size_t b) {
    return a > b ? a : b;
}

static void write_block(unsigned char *bp, size_t size, int alloc) {
    PUT(HDRP(bp), PACK(size, alloc));
    PUT(FTRP(bp), PACK(size, alloc));
}

static void remove_free(block_t *blk) {
    unsigned char *bp = (unsigned char *)blk;
    block_t *prev = PREV_FREEP(bp);
    block_t *next = NEXT_FREEP(bp);
    if (prev) {
        NEXT_FREEP((unsigned char *)prev) = next;
    } else {
        free_head = next;
    }
    if (next) {
        PREV_FREEP((unsigned char *)next) = prev;
    }
}

static void insert_free(block_t *blk) {
    unsigned char *bp = (unsigned char *)blk;
    block_t *cur = free_head;
    block_t *prev = NULL;

    while (cur && (unsigned char *)cur < bp) {
        prev = cur;
        cur = NEXT_FREEP((unsigned char *)cur);
    }

    PREV_FREEP(bp) = prev;
    NEXT_FREEP(bp) = cur;
    if (prev) {
        NEXT_FREEP((unsigned char *)prev) = blk;
    } else {
        free_head = blk;
    }
    if (cur) {
        PREV_FREEP((unsigned char *)cur) = blk;
    }
}

static block_t *coalesce(block_t *blk) {
    unsigned char *bp = (unsigned char *)blk;
    size_t size = GET_SIZE(HDRP(bp));
    int prev_alloc = 1;
    int next_alloc = 1;
    unsigned char *prev_bp = NULL;
    unsigned char *next_bp = NEXT_BLKP(bp);

    if (bp > heap_lo + 2 * WSIZE) {
        prev_bp = PREV_BLKP(bp);
        prev_alloc = GET_ALLOC(HDRP(prev_bp));
    }
    if (next_bp < heap_brk) {
        next_alloc = GET_ALLOC(HDRP(next_bp));
    }

    if (!prev_alloc) {
        remove_free((block_t *)prev_bp);
        size += GET_SIZE(HDRP(prev_bp));
        bp = prev_bp;
    }
    if (!next_alloc) {
        remove_free((block_t *)next_bp);
        size += GET_SIZE(HDRP(next_bp));
    }

    write_block(bp, size, 0);
    return (block_t *)bp;
}

static block_t *extend_heap(size_t bytes) {
    size_t size = ALIGN(bytes);
    if (size < MIN_BLOCK) {
        size = MIN_BLOCK;
    }
    if (heap_brk + size + WSIZE > heap_hi) {
        return NULL;
    }

    unsigned char *bp = heap_brk;
    write_block(bp, size, 0);
    heap_brk += size;
    PUT(heap_brk, PACK(0, 1));
    block_t *blk = coalesce((block_t *)bp);
    insert_free(blk);
    return blk;
}

static block_t *find_fit(size_t asize) {
    for (block_t *cur = free_head; cur; cur = NEXT_FREEP((unsigned char *)cur)) {
        if (GET_SIZE(HDRP((unsigned char *)cur)) >= asize) {
            return cur;
        }
    }
    return NULL;
}

static void place(block_t *blk, size_t asize) {
    unsigned char *bp = (unsigned char *)blk;
    size_t csize = GET_SIZE(HDRP(bp));
    remove_free(blk);

    if (csize - asize >= MIN_BLOCK) {
        write_block(bp, asize, 1);
        unsigned char *rest = bp + asize;
        write_block(rest, csize - asize, 0);
        insert_free((block_t *)rest);
    } else {
        write_block(bp, csize, 1);
    }
}

static void *mm_malloc_impl(size_t size) {
    if (size == 0) {
        return NULL;
    }
    if (!heap_lo && mm_init() < 0) {
        return NULL;
    }

    size_t asize = ALIGN(size + DSIZE);
    if (asize < MIN_BLOCK) {
        asize = MIN_BLOCK;
    }

    block_t *fit = find_fit(asize);
    if (!fit) {
        fit = extend_heap(max_size(asize, CHUNK_SIZE));
        if (!fit) {
            return NULL;
        }
    }
    place(fit, asize);
    return (unsigned char *)fit + WSIZE;
}

static void mm_free_impl(void *ptr) {
    if (!ptr) {
        return;
    }
    unsigned char *bp = (unsigned char *)ptr - WSIZE;
    size_t size = GET_SIZE(HDRP(bp));
    write_block(bp, size, 0);
    insert_free(coalesce((block_t *)bp));
}

static void *mm_realloc_impl(void *ptr, size_t size) {
    if (!ptr) {
        return mm_malloc_impl(size);
    }
    if (size == 0) {
        mm_free_impl(ptr);
        return NULL;
    }

    unsigned char *bp = (unsigned char *)ptr - WSIZE;
    size_t oldsize = GET_SIZE(HDRP(bp));
    size_t asize = ALIGN(size + DSIZE);
    if (asize < MIN_BLOCK) {
        asize = MIN_BLOCK;
    }

    if (asize <= oldsize) {
        size_t rem = oldsize - asize;
        if (rem >= MIN_BLOCK) {
            write_block(bp, asize, 1);
            unsigned char *rest = bp + asize;
            write_block(rest, rem, 0);
            insert_free(coalesce((block_t *)rest));
        }
        return ptr;
    }

    unsigned char *next_bp = NEXT_BLKP(bp);
    if (next_bp < heap_brk && !GET_ALLOC(HDRP(next_bp))) {
        size_t total = oldsize + GET_SIZE(HDRP(next_bp));
        if (total >= asize) {
            remove_free((block_t *)next_bp);
            size_t rem = total - asize;
            if (rem >= MIN_BLOCK) {
                write_block(bp, asize, 1);
                unsigned char *rest = bp + asize;
                write_block(rest, rem, 0);
                insert_free((block_t *)rest);
            } else {
                write_block(bp, total, 1);
            }
            return ptr;
        }
    }

    void *newptr = mm_malloc_impl(size);
    if (!newptr) {
        return NULL;
    }
    size_t copy_size = oldsize > DSIZE ? oldsize - DSIZE : 0;
    if (copy_size > size) {
        copy_size = size;
    }
    memcpy(newptr, ptr, copy_size);
    mm_free_impl(ptr);
    return newptr;
}

static void *mm_calloc_impl(size_t nmemb, size_t size) {
    if (nmemb != 0 && size > (size_t)-1 / nmemb) {
        return NULL;
    }
    size_t total = nmemb * size;
    void *ptr = mm_malloc_impl(total);
    if (ptr) {
        memset(ptr, 0, total);
    }
    return ptr;
}

int mm_init(void) {
    if (heap_lo) {
        return 0;
    }

    long pagesize = sysconf(_SC_PAGESIZE);
    size_t reserve = RESERVE_SIZE;
    if (pagesize > 0) {
        size_t ps = (size_t)pagesize;
        reserve = (reserve + ps - 1) / ps * ps;
    }

    void *region = mmap(NULL, reserve, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (region == MAP_FAILED) {
        return -1;
    }

    heap_lo = (unsigned char *)region;
    heap_brk = heap_lo;
    heap_hi = heap_lo + reserve;
    free_head = NULL;

    PUT(heap_brk, PACK(DSIZE, 1));
    PUT(heap_brk + WSIZE, PACK(DSIZE, 1));
    PUT(heap_brk + DSIZE, PACK(0, 1));
    heap_brk += DSIZE;

    if (!extend_heap(CHUNK_SIZE)) {
        munmap(region, reserve);
        heap_lo = heap_brk = heap_hi = NULL;
        return -1;
    }
    return 0;
}

void *malloc(size_t size) {
    return mm_malloc_impl(size);
}

void free(void *ptr) {
    mm_free_impl(ptr);
}

void *realloc(void *ptr, size_t size) {
    return mm_realloc_impl(ptr, size);
}

void *calloc(size_t nmemb, size_t size) {
    return mm_calloc_impl(nmemb, size);
}

void mm_checkheap(void) {
    if (!heap_lo) {
        return;
    }
}
