/* Compile: gcc -std=c11 -O2 stress_test.c -o stress_test.exe
 * Run: ./stress_test.exe
 * Includes the allocator so its private heap metadata can also be checked.
 */
#include <stdio.h>
#include <stdlib.h>
#include "dynamic_allocator.c"

#define SLOT_COUNT 128
#define TEST_ROUNDS 20000

static struct {
    unsigned char *ptr;
    size_t size;
    unsigned char mark;
} slots[SLOT_COUNT];

static void require(int condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", message);
        exit(EXIT_FAILURE);
    }
}

static void check_data(void)
{
    for (size_t i = 0; i < SLOT_COUNT; ++i)
        for (size_t j = 0; j < slots[i].size; ++j)
            require(slots[i].ptr[j] == slots[i].mark, "payload corrupted");
}

static void check_heap(void)
{
    size_t live = 0;
    size_t allocated = 0;
    size_t offset = 3 * WSIZE;
    int previous_free = 0;
    for (size_t i = 0; i < SLOT_COUNT; ++i)
        live += slots[i].ptr != NULL;
    while (1) {
        require(offset <= heap_used && heap_used - offset >= WSIZE,
                "missing epilogue");
        size_t header = GET(heap.bytes + offset);
        size_t size = header & ~(size_t)(ALIGNMENT - 1);
        int allocated_bit = (int)(header & 1);
        if (size == 0) {
            require(allocated_bit && offset + WSIZE == heap_used,
                    "invalid epilogue");
            break;
        }
        require(size >= MIN_BLOCK_SIZE && size <= heap_used - offset - WSIZE,
                "invalid block size");
        require(GET(heap.bytes + offset + size - WSIZE) == header,
                "header/footer mismatch");
        require(allocated_bit || !previous_free, "adjacent free blocks");
        if (allocated_bit) {
            size_t matches = 0;
            for (size_t i = 0; i < SLOT_COUNT; ++i)
                if (slots[i].ptr == heap.bytes + offset + WSIZE) {
                    require(slots[i].size <= size - DSIZE, "payload too small");
                    ++matches;
                }
            require(matches == 1, "untracked allocation or duplicate pointer");
            ++allocated;
        }
        previous_free = !allocated_bit;
        offset += size;
    }
    require(allocated == live, "live allocation missing from heap");
}

int main(void)
{
    srand(2026);
    mm_free(NULL);
    require(mm_malloc(0) == NULL, "zero-size allocation");
    require(mm_malloc(SIZE_MAX) == NULL, "size overflow");
    require(mm_malloc(SIZE_MAX - 32) == NULL, "huge request must fail");
    require(heap_listp != NULL, "automatic heap initialization failed");

    for (size_t round = 0; round < TEST_ROUNDS; ++round) {
        size_t i = (size_t)rand() % SLOT_COUNT;
        check_data();
        if (slots[i].ptr != NULL) {
            mm_free(slots[i].ptr);
            slots[i].ptr = NULL;
            slots[i].size = 0;
        } else {
            size_t size = 1 + (size_t)rand() % 2048;
            unsigned char *ptr = mm_malloc(size);
            require(ptr != NULL, "allocation failed under bounded load");
            uintptr_t start = (uintptr_t)ptr;
            require(start % ALIGNMENT == 0, "unaligned pointer");
            require(start >= (uintptr_t)heap.bytes &&
                    start <= (uintptr_t)heap.bytes + heap_used &&
                    size <= (uintptr_t)heap.bytes + heap_used - start,
                    "allocation outside heap");
            for (size_t j = 0; j < SLOT_COUNT; ++j) {
                if (slots[j].ptr == NULL)
                    continue;
                uintptr_t other = (uintptr_t)slots[j].ptr;
                require(start + size <= other || other + slots[j].size <= start,
                        "overlapping allocations");
            }
            slots[i].ptr = ptr;
            slots[i].size = size;
            slots[i].mark = (unsigned char)(1 + round % 255);
            memset(ptr, slots[i].mark, size);
        }
        check_heap();
    }
    check_data();
    for (size_t i = 0; i < SLOT_COUNT; ++i) {
        mm_free(slots[i].ptr);
        slots[i].ptr = NULL;
        slots[i].size = 0;
    }
    check_heap();
    size_t used_before = heap_used;
    void *large = mm_malloc(used_before - 4 * WSIZE - DSIZE);
    require(large != NULL && heap_used == used_before,
            "freed space was not fully coalesced/reused");
    mm_free(large);
    check_heap();
    /* 耗尽模拟堆后检查失败不破坏状态，并确认释放后可以复用全部空间。 */
    size_t maximum = HEAP_CAPACITY - 4 * WSIZE - DSIZE;
    large = mm_malloc(maximum);
    require(large != NULL, "full-capacity allocation failed");
    memset(large, 0x5a, maximum);
    require(mm_malloc(1) == NULL, "allocation should fail when heap is full");
    for (size_t i = 0; i < maximum; ++i)
        require(((unsigned char *)large)[i] == 0x5a, "failed allocation corrupted data");
    mm_free(large);
    check_heap();
    large = mm_malloc(maximum);
    require(large != NULL, "full-capacity reuse failed");
    mm_free(large);
    check_heap();
    printf("PASS: %d random operations, no overlap, corruption or leaked blocks\n",
           TEST_ROUNDS);
    return EXIT_SUCCESS;
}
