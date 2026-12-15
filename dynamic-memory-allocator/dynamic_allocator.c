/*
 * 动态内存分配器（隐式空闲链表 + 边界标记 + 首次适应 + 立即合并）。
 * 独立压力测试入口位于 stress_test.c，按 8 字节对齐，模拟堆容量为 1 MiB。
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define ALIGNMENT 8u /* 按 8 字节对齐 */
#define WSIZE sizeof(size_t) /* 一个头部或脚部的字节数 */
#define DSIZE (2 * WSIZE) /* 头部与脚部的总字节数 */
#define MIN_BLOCK_SIZE DSIZE /* 最小块大小，包含头部和脚部 */
#define CHUNK_SIZE 4096u /* 默认每次扩堆的字节数 */
#define HEAP_CAPACITY (1024u * 1024u) /* 模拟堆容量为 1 MiB */
#define ALIGN(n) (((n) + ALIGNMENT - 1) & ~(size_t)(ALIGNMENT - 1)) /* 向上取整到对齐倍数 */
#define PACK(size, allocated) ((size) | (allocated)) /* 合并块大小和分配位 */
#define GET(p) read_word(p) /* 从地址 p 读取一个 size_t */
#define PUT(p, value) write_word(p, value) /* 向地址 p 写入一个 size_t */
#define GET_SIZE(p) (GET(p) & ~(size_t)(ALIGNMENT - 1)) /* 清除低位，提取块大小 */
#define GET_ALLOC(p) (GET(p) & (size_t)1) /* 提取分配位，1 已分配、0 空闲 */

/* bp 指向有效载荷，块大小包含头部和脚部。 */
#define HDRP(bp) ((unsigned char *)(bp) - WSIZE) /* 当前块头部地址 */
#define FTRP(bp) ((unsigned char *)(bp) + GET_SIZE(HDRP(bp)) - DSIZE) /* 当前块脚部地址 */
#define NEXT_BLKP(bp) ((unsigned char *)(bp) + GET_SIZE(HDRP(bp))) /* 后块有效载荷地址 */
#define PREV_BLKP(bp) ((unsigned char *)(bp) - GET_SIZE((unsigned char *)(bp) - DSIZE)) /* 通过前块脚部定位前块有效载荷 */

/* 静态模拟堆，保证起始地址对齐。 */
static union {
    max_align_t alignment;
    unsigned char bytes[HEAP_CAPACITY];
} heap;
static size_t heap_used;
static unsigned char *heap_listp;

/* 用 memcpy 访问字节数组中的标记，遵守 C 的类型别名规则。 */
static size_t read_word(const void *p)
{
    size_t value;
    memcpy(&value, p, sizeof(value));
    return value;
}

static void write_word(void *p, size_t value)
{
    memcpy(p, &value, sizeof(value));
}

/* 扩展模拟堆，成功返回旧堆顶，失败返回 (void *)-1。 */
static void *mem_sbrk(size_t increment)
{
    if (increment > HEAP_CAPACITY - heap_used)
        return (void *)-1;
    void *old_break = heap.bytes + heap_used;
    heap_used += increment;
    return old_break;
}

static void *coalesce(void *bp)
{
    unsigned char *p = bp;
    size_t size = GET_SIZE(HDRP(p));
    unsigned char *next = NEXT_BLKP(p);

    /* 在写入标记之前，读取原来相邻块的状态。 */
    int previous_allocated = GET_ALLOC(p - DSIZE);
    int next_allocated = GET_ALLOC(HDRP(next));

    if (!previous_allocated) {
        size_t previous_size = GET_SIZE(p - DSIZE);
        p -= previous_size;
        size += previous_size;
    }
    if (!next_allocated) {
        size += GET_SIZE(HDRP(next));
    }

    /* p 为合并后的有效载荷起点，size 为合并后的总大小。 */
    PUT(HDRP(p), PACK(size, 0));
    PUT(p + size - DSIZE, PACK(size, 0));
    return p;
}

static void *extend_heap(size_t size)
{
    /* 防止对齐时溢出，并保证新块能容纳头部和脚部。 */
    if (size > SIZE_MAX - (ALIGNMENT - 1))
        return NULL;
    size = ALIGN(size);
    if (size < MIN_BLOCK_SIZE)
        size = MIN_BLOCK_SIZE;

    unsigned char *p = mem_sbrk(size);
    if (p == (void *)-1)
        return NULL;

    /* 复用旧结尾头部，建立空闲块以及新的结尾头部。 */
    PUT(HDRP(p), PACK(size, 0));
    PUT(FTRP(p), PACK(size, 0));
    PUT(HDRP(NEXT_BLKP(p)), PACK(0, 1));
    return coalesce(p);
}

static int mm_init(void)
{
    unsigned char *start = mem_sbrk(4 * WSIZE);
    if (start == (void *)-1)
        return -1;
    PUT(start, 0);                              /* 对齐填充 */
    PUT(start + WSIZE, PACK(DSIZE, 1));          /* 序言头部 */
    PUT(start + 2 * WSIZE, PACK(DSIZE, 1));      /* 序言脚部 */
    PUT(start + 3 * WSIZE, PACK(0, 1));          /* 结尾头部 */
    heap_listp = start + 2 * WSIZE;
    return 0;
}

static void *find_fit(size_t adjusted_size)
{
    /* p 指向块头部，从第一个实际块开始进行首次适应查找。 */
    unsigned char *p = HDRP(NEXT_BLKP(heap_listp));
    size_t size = GET_SIZE(p);
    while (size != 0) {
        if (!GET_ALLOC(p) && size >= adjusted_size) {
            return p + WSIZE; /* 返回有效载荷地址，供 place 和调用者使用。 */
        }
        p += size;
        size = GET_SIZE(p);
    }
    return NULL;
}

static void place(void *bp, size_t adjusted_size)
{
    unsigned char *p = HDRP(bp); /* p 指向待分配块的头部。 */
    size_t size = GET_SIZE(p);
    size_t remaining = size - adjusted_size;

    if (remaining >= MIN_BLOCK_SIZE) {
        /* 前半部分分配出去，后半部分保留为空闲块。 */
        PUT(p, PACK(adjusted_size, 1));
        PUT(p + adjusted_size - WSIZE, PACK(adjusted_size, 1));
        unsigned char *rest = p + adjusted_size;
        PUT(rest, PACK(remaining, 0));
        PUT(rest + remaining - WSIZE, PACK(remaining, 0));
    } else {
        /* 剩余空间不足以形成独立块，分配整个块。 */
        PUT(p, PACK(size, 1));
        PUT(p + size - WSIZE, PACK(size, 1));
    }
}

void *mm_malloc(size_t size)
{
    if (size == 0 || size > SIZE_MAX - DSIZE - (ALIGNMENT - 1))
        return NULL;
    if (heap_listp == NULL && mm_init() != 0)
        return NULL;

    size_t adjusted_size = ALIGN(size + DSIZE);
    void *bp = find_fit(adjusted_size);
    if (bp == NULL) {
        /* 扩展后会与堆尾空闲块合并，只需补足缺少的空间。 */
        size_t needed = adjusted_size;
        unsigned char *end = heap.bytes + heap_used;
        if (!GET_ALLOC(end - DSIZE))
            needed -= GET_SIZE(end - DSIZE);
        size_t extension = needed > CHUNK_SIZE ? needed : CHUNK_SIZE;
        bp = extend_heap(extension);
        /* 堆尾不足一个默认扩展块时，尝试仅扩展本次所需大小。 */
        if (bp == NULL && extension != needed)
            bp = extend_heap(needed);
        if (bp == NULL)
            return NULL;
    }
    place(bp, adjusted_size);
    return bp;
}

void mm_free(void *ptr)
{
    if (ptr == NULL)
        return;
    size_t size = GET_SIZE(HDRP(ptr));
    PUT(HDRP(ptr), PACK(size, 0));
    PUT(FTRP(ptr), PACK(size, 0));
    coalesce(ptr);

}


