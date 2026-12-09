/*
 * Copyright 2026 Fondazione Chips-IT.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Test of the DMA of the island. It needs UseDMA = 1.
 *
 * A transfer is programmed through the registers of the iDMA: the addresses and the length are
 * written, then the read of `next_id` launches the transfer and returns its id, and `done_id`
 * reaches that id when the transfer has finished. A 2D transfer copies `reps` rows of `length`
 * bytes: the start of a row is `src_stride` and `dst_stride` bytes after the start of the previous
 * one.
 */

#include "pulp.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "idma_reg32_2d_regs_unpacked.h"

/* DmaCfgAddrOffset of safety_island_pkg.sv */
#define DMA_CFG_ADDR (ARCHI_SAFETY_ISLAND_PERIPHERALS_ADDR + 0x7000)

/* idma_pkg::OBI */
#define IDMA_PROTOCOL_OBI 1
#define CONF_OBI                                                               \
    ((IDMA_PROTOCOL_OBI << IDMA_REG32_2D__CONF__SRC_PROTOCOL_bp) |             \
     (IDMA_PROTOCOL_OBI << IDMA_REG32_2D__CONF__DST_PROTOCOL_bp))
/* `enable_nd` = 1 adds the second dimension, the rows */
#define CONF_OBI_2D (CONF_OBI | (1 << IDMA_REG32_2D__CONF__ENABLE_ND_bp))

/* The frontend keeps a launch until the midend has taken the whole transfer, a second launch
 * before that is lost. Busy flag of the midend in `status`: bit 8, above the 8 of the backend. */
#define STATUS_MIDEND_BUSY (1u << 8)

/* Memories: the 128 KiB of the island are two banks of 64 KiB, the linker places the program,
 * the stack and the data at the bottom of the first one. BANK1_BUF is at the top of the second
 * one. EXT_BUF is behind the AXI output, in the memory of the testbench. */
#define BANK1_BUF 0x0001c000
#define EXT_BUF   0x20000000

#define GUARD    8
#define SENTINEL 0xa5
#define MAX_LEN  1024
#define DMA_POLLS 100000

/* The 2D tests work on windows of WIN bytes: a row is placed by its offset in the window, so that
 * a stride can be negative */
#define WIN 512

static volatile idma_reg32_2d_t *const dma = (volatile idma_reg32_2d_t *)DMA_CFG_ADDR;

static volatile uint8_t src_buf[GUARD + MAX_LEN + GUARD] __attribute__((aligned(4)));
static volatile uint8_t dst_buf[GUARD + MAX_LEN + GUARD] __attribute__((aligned(4)));
/* What a 2D copy must leave in a destination window, with its guards */
static uint8_t exp_buf[GUARD + WIN + GUARD];

extern uint32_t _bss_end;

static unsigned errors;
static uint32_t last_id;

static uint32_t cycles(void)
{
    uint32_t c;
    asm volatile("csrr %0, mcycle" : "=r"(c));
    return c;
}

/* Returns 0 if the cycle counter does not run, even after clearing mcountinhibit */
static int cycles_init(void)
{
    if (cycles() == cycles())
        asm volatile("csrw mcountinhibit, zero");
    return cycles() != cycles();
}

static void fill_pattern(volatile uint8_t *p, uint32_t n, uint32_t seed)
{
    uint32_t x = seed | 1;
    for (uint32_t i = 0; i < n; i++) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        p[i] = (uint8_t)x;
    }
}

static void fill_const(volatile uint8_t *p, uint32_t n, uint8_t v)
{
    for (uint32_t i = 0; i < n; i++)
        p[i] = v;
}

/* Programs and launches a copy. Returns the id of the transfer, 0 if the frontend refused it. */
static uint32_t dma_launch(uint32_t conf, volatile uint8_t *src, volatile uint8_t *dst,
                           uint32_t len)
{
    dma->conf.w = conf;
    dma->src_addr[0].w = (uint32_t)(uintptr_t)src;
    dma->dst_addr[0].w = (uint32_t)(uintptr_t)dst;
    dma->length[0].w = len;
    return dma->next_id[0].w;
}

/* Same for a 2D copy: `conf` has `enable_nd`. The registers of the rows are not used by a 1D one. */
static uint32_t dma_launch_2d(uint32_t conf, volatile uint8_t *src, volatile uint8_t *dst,
                              uint32_t len, uint32_t reps, uint32_t src_stride, uint32_t dst_stride)
{
    dma->dim[0].reps[0].w = reps;
    dma->dim[0].src_stride[0].w = src_stride;
    dma->dim[0].dst_stride[0].w = dst_stride;
    return dma_launch(conf, src, dst, len);
}

/* Waits until the midend has taken the whole transfer just launched */
static void dma_wait_taken(void)
{
    for (uint32_t i = 0; i < DMA_POLLS; i++) {
        if (!(dma->status[0].w & STATUS_MIDEND_BUSY))
            return;
    }
    printf("FAIL: the midend did not take the transfer\n");
    exit(1);
}

/* Waits for the transfer `id`, and for all the ones before it. A DMA that does not answer
 * stops the test. */
static void dma_wait(uint32_t id)
{
    for (uint32_t i = 0; i < DMA_POLLS; i++) {
        if ((int32_t)(dma->done_id[0].w - id) >= 0)
            return;
    }
    printf("FAIL: the DMA did not finish the transfer %u\n", (unsigned)id);
    exit(1);
}

static void check_id(const char *name, uint32_t id)
{
    if (id == 0 || (int32_t)(id - last_id) <= 0) {
        printf("FAIL %s: id %u after %u\n", name, (unsigned)id, (unsigned)last_id);
        errors++;
    }
    last_id = id;
}

/* True if the `len` bytes at `dst` match the ones at `src` and the GUARD bytes around `dst`
 * still hold the sentinel */
static unsigned bytes_wrong(volatile uint8_t *src, volatile uint8_t *dst, uint32_t len)
{
    unsigned bad = 0;
    for (uint32_t i = 0; i < len; i++)
        bad += (dst[i] != src[i]);
    for (uint32_t g = 1; g <= GUARD; g++)
        bad += (dst[-(int)g] != SENTINEL) + (dst[len + g - 1] != SENTINEL);
    return bad;
}

static void run_copy(const char *name, uint32_t conf, volatile uint8_t *src,
                     volatile uint8_t *dst, uint32_t len, uint32_t seed)
{
    fill_pattern(src, len, seed);
    fill_const(dst - GUARD, len + 2 * GUARD, SENTINEL);
    uint32_t id = dma_launch(conf, src, dst, len);
    check_id(name, id);
    dma_wait(id);
    unsigned bad = bytes_wrong(src, dst, len);
    if (bad) {
        printf("FAIL %s: %u bytes wrong (src %p, dst %p, len %u)\n", name, bad, (void *)src,
               (void *)dst, (unsigned)len);
        errors++;
    }
}

/* Copies between the buffers of the first bank, every alignment of source and destination */
static void test_matrix(void)
{
    static const uint16_t lens[] = {1, 3, 4, 5, 16, 29, 64, 255};
    unsigned before = errors;
    for (unsigned so = 0; so < 4; so++)
        for (unsigned d_o = 0; d_o < 4; d_o++)
            for (unsigned l = 0; l < sizeof(lens) / sizeof(lens[0]); l++)
                run_copy("matrix", CONF_OBI, src_buf + GUARD + so, dst_buf + GUARD + d_o, lens[l],
                         so * 64 + d_o * 16 + l);
    printf("matrix: %s\n", errors == before ? "ok" : "FAILED");
}

/* The reset value of `conf` selects AXI for source and destination: the copy must work too */
static void test_reset_conf(void)
{
    unsigned before = errors;
    run_copy("reset conf", 0, src_buf + GUARD, dst_buf + GUARD, 64, 11);
    run_copy("reset conf", 0, src_buf + GUARD + 1, dst_buf + GUARD + 3, 13, 12);
    printf("reset conf: %s\n", errors == before ? "ok" : "FAILED");
}

/* A zero-length transfer is rejected by the backend: whether the frontend gives it an id or not,
 * nothing is written */
static void test_zero_length(void)
{
    unsigned before = errors;
    fill_pattern(src_buf + GUARD, 16, 5);
    fill_const(dst_buf, GUARD + 16 + GUARD, SENTINEL);
    uint32_t id = dma_launch(CONF_OBI, src_buf + GUARD, dst_buf + GUARD, 0);
    if (id != 0) {
        check_id("zero length", id);
        dma_wait(id);
    }
    for (uint32_t i = 0; i < GUARD + 16 + GUARD; i++) {
        if (dst_buf[i] != SENTINEL) {
            printf("FAIL zero length: the destination was written\n");
            errors++;
            break;
        }
    }
    printf("zero length: %s (id %u)\n", errors == before ? "ok" : "FAILED", (unsigned)id);
}

/* The second transfer is launched while the first is running */
static void test_back_to_back(void)
{
    unsigned before = errors;
    volatile uint8_t *dst_b = (volatile uint8_t *)BANK1_BUF + GUARD;
    fill_pattern(src_buf + GUARD, 96, 21);
    fill_const(dst_buf, GUARD + 64 + GUARD, SENTINEL);
    fill_const(dst_b - GUARD, 61 + 2 * GUARD, SENTINEL);
    uint32_t id1 = dma_launch(CONF_OBI, src_buf + GUARD, dst_buf + GUARD, 64);
    uint32_t id2 = dma_launch(CONF_OBI, src_buf + GUARD + 3, dst_b, 61);
    check_id("back to back", id1);
    check_id("back to back", id2);
    dma_wait(id2);
    if (bytes_wrong(src_buf + GUARD, dst_buf + GUARD, 64) ||
        bytes_wrong(src_buf + GUARD + 3, dst_b, 61)) {
        printf("FAIL back to back: wrong data\n");
        errors++;
    }
    printf("back to back: %s\n", errors == before ? "ok" : "FAILED");
}

/* Copies that cross the banks and the AXI output */
static void test_memories(void)
{
    unsigned before = errors;
    volatile uint8_t *bank1 = (volatile uint8_t *)BANK1_BUF + GUARD;
    volatile uint8_t *ext = (volatile uint8_t *)EXT_BUF + 0x100 + GUARD;
    run_copy("bank 0 -> bank 1", CONF_OBI, src_buf + GUARD, bank1, 255, 31);
    run_copy("bank 1 -> bank 0", CONF_OBI, bank1 + 1, dst_buf + GUARD + 2, 200, 32);
    run_copy("island -> external", CONF_OBI, src_buf + GUARD + 1, ext + 3, 61, 33);
    run_copy("external -> island", CONF_OBI, ext, dst_buf + GUARD + 2, 61, 34);
    run_copy("external -> external", CONF_OBI, ext + 8, ext + 0x200, 100, 35);
    printf("memories: %s\n", errors == before ? "ok" : "FAILED");
}

/* True if `reps` rows of `len` bytes, the first at `off`, lie inside a window */
static int rows_fit(uint32_t off, uint32_t len, uint32_t reps, int32_t stride)
{
    int32_t last = (int32_t)off + (int32_t)(reps - 1) * stride;
    int32_t lo = stride < 0 ? last : (int32_t)off;
    int32_t hi = (stride < 0 ? (int32_t)off : last) + (int32_t)len;
    return lo >= 0 && hi <= WIN;
}

/* Fills exp_buf with what the destination window must hold after a 2D copy of the rows of
 * `src_win`: the bytes between the rows keep the sentinel */
static void expect_2d(volatile uint8_t *src_win, uint32_t s_off, uint32_t d_off, uint32_t len,
                      uint32_t reps, int32_t src_stride, int32_t dst_stride)
{
    fill_const(exp_buf, GUARD + WIN + GUARD, SENTINEL);
    for (uint32_t r = 0; r < reps; r++)
        for (uint32_t i = 0; i < len; i++)
            exp_buf[GUARD + d_off + r * dst_stride + i] = src_win[s_off + r * src_stride + i];
}

static unsigned window_wrong(volatile uint8_t *dst_win)
{
    unsigned bad = 0;
    for (int32_t i = 0; i < GUARD + WIN + GUARD; i++)
        bad += (dst_win[i - GUARD] != exp_buf[i]);
    return bad;
}

/* 2D copy of `reps` rows of `len` bytes: row r goes from src_win[s_off + r * src_stride] to
 * dst_win[d_off + r * dst_stride] */
static void run_2d(const char *name, volatile uint8_t *src_win, volatile uint8_t *dst_win,
                   uint32_t s_off, uint32_t d_off, uint32_t len, uint32_t reps, int32_t src_stride,
                   int32_t dst_stride, uint32_t seed)
{
    if (!rows_fit(s_off, len, reps, src_stride) || !rows_fit(d_off, len, reps, dst_stride)) {
        printf("FAIL %s: the rows do not fit the window (error of the test)\n", name);
        errors++;
        return;
    }
    fill_pattern(src_win, WIN, seed);
    fill_const(dst_win - GUARD, GUARD + WIN + GUARD, SENTINEL);
    expect_2d(src_win, s_off, d_off, len, reps, src_stride, dst_stride);
    uint32_t id = dma_launch_2d(CONF_OBI_2D, src_win + s_off, dst_win + d_off, len, reps,
                                (uint32_t)src_stride, (uint32_t)dst_stride);
    check_id(name, id);
    dma_wait(id);
    unsigned bad = window_wrong(dst_win);
    if (bad) {
        printf("FAIL %s: %u bytes wrong (len %u, reps %u, strides %d and %d)\n", name, bad,
               (unsigned)len, (unsigned)reps, (int)src_stride, (int)dst_stride);
        errors++;
    }
}

/* 2D copies in the first bank: any row length and alignment, any stride (zero and negative too) */
static void test_2d(void)
{
    unsigned before = errors;
    volatile uint8_t *s = src_buf + GUARD;
    volatile uint8_t *d = dst_buf + GUARD;
    /* name, windows, offsets of the first row (source, destination), row length, rows, strides
     * (source, destination), seed */
    run_2d("2d contiguous", s, d, 0, 0, 16, 8, 16, 16, 61);
    run_2d("2d gather", s, d, 0, 0, 24, 8, 64, 24, 62);
    run_2d("2d scatter", s, d, 0, 0, 24, 8, 24, 64, 63);
    run_2d("2d odd", s, d, 3, 1, 13, 7, 37, 50, 64);
    run_2d("2d one row", s, d, 2, 5, 61, 1, 0, 0, 65);
    run_2d("2d flip the rows", s, d, 140, 0, 20, 5, -30, 20, 66);
    run_2d("2d flip the destination", s, d, 0, 100, 10, 5, 10, -25, 67);
    run_2d("2d same row", s, d, 5, 2, 12, 6, 0, 16, 68);
    run_2d("2d one byte rows", s, d, 1, 2, 1, 9, 7, 3, 69);
    run_2d("2d short rows", s, d, 1, 2, 3, 9, 5, 7, 70);
    run_2d("2d many rows", s, d, 0, 0, 8, 64, 8, 8, 71);
    printf("2d: %s\n", errors == before ? "ok" : "FAILED");
}

/* 2D copies that cross the banks and the AXI output: tiles of an image in and out of the island */
static void test_2d_memories(void)
{
    unsigned before = errors;
    volatile uint8_t *bank1 = (volatile uint8_t *)BANK1_BUF + GUARD;
    volatile uint8_t *ext_a = (volatile uint8_t *)EXT_BUF + 0x800 + GUARD;
    volatile uint8_t *ext_b = (volatile uint8_t *)EXT_BUF + 0xc00 + GUARD;
    run_2d("2d bank 0 -> bank 1", src_buf + GUARD, bank1, 1, 3, 29, 9, 41, 33, 81);
    run_2d("2d island -> external", src_buf + GUARD, ext_a, 0, 0, 24, 8, 24, 64, 82);
    run_2d("2d external -> island", ext_a, dst_buf + GUARD, 0, 0, 24, 8, 64, 24, 83);
    run_2d("2d external -> external", ext_a, ext_b, 5, 7, 20, 10, 30, 22, 84);
    printf("2d memories: %s\n", errors == before ? "ok" : "FAILED");
}

/* A transfer of no rows or of no bytes is refused: nothing is written, it finishes at once and
 * takes one id, the one after the last */
static void test_2d_zero(void)
{
    static const struct {
        const char *name;
        uint32_t len, reps;
    } cases[] = {{"no rows", 64, 0}, {"no bytes, 3 rows", 0, 3}, {"no bytes, no rows", 0, 0}};
    unsigned before = errors;
    for (unsigned k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
        uint32_t expected_id = last_id + 1;
        fill_pattern(src_buf + GUARD, 64, 90 + k);
        fill_const(dst_buf, GUARD + 64 + GUARD, SENTINEL);
        uint32_t id = dma_launch_2d(CONF_OBI_2D, src_buf + GUARD, dst_buf + GUARD, cases[k].len,
                                    cases[k].reps, 64, 64);
        check_id(cases[k].name, id);
        dma_wait(id);
        /* the id of the transfer must not be retired again later, once for every row */
        for (uint32_t i = 0; i < 200; i++)
            (void)dma->done_id[0].w;
        uint32_t done = dma->done_id[0].w;
        if (id != expected_id || done != id) {
            printf("FAIL %s: id %u (expected %u), done id %u\n", cases[k].name, (unsigned)id,
                   (unsigned)expected_id, (unsigned)done);
            errors++;
        }
        for (uint32_t i = 0; i < GUARD + 64 + GUARD; i++) {
            if (dst_buf[i] != SENTINEL) {
                printf("FAIL %s: the destination was written\n", cases[k].name);
                errors++;
                break;
            }
        }
    }
    printf("2d zero: %s\n", errors == before ? "ok" : "FAILED");
}

/* A 1D transfer is launched as soon as the midend has taken a 2D one, while its last rows are
 * still running: both must be complete when the second id is reached */
static void test_2d_mixed(void)
{
    unsigned before = errors;
    volatile uint8_t *bank1 = (volatile uint8_t *)BANK1_BUF + GUARD;
    volatile uint8_t *ext = (volatile uint8_t *)EXT_BUF + 0x1000 + GUARD;
    fill_pattern(src_buf + GUARD, WIN, 101);
    fill_const(bank1 - GUARD, GUARD + WIN + GUARD, SENTINEL);
    fill_const(ext - GUARD, GUARD + 61 + GUARD, SENTINEL);
    expect_2d(src_buf + GUARD, 0, 0, 32, 14, 32, 36);
    uint32_t id1 = dma_launch_2d(CONF_OBI_2D, src_buf + GUARD, bank1, 32, 14, 32, 36);
    dma_wait_taken();
    uint32_t id2 = dma_launch(CONF_OBI, src_buf + GUARD + 7, ext, 61);
    check_id("mixed", id1);
    check_id("mixed", id2);
    dma_wait(id2);
    if (window_wrong(bank1) || bytes_wrong(src_buf + GUARD + 7, ext, 61)) {
        printf("FAIL mixed: wrong data\n");
        errors++;
    }
    printf("2d mixed: %s\n", errors == before ? "ok" : "FAILED");
}

/* The core works on the first bank, where it also fetches its instructions, while the DMA
 * copies 1 KiB between the two banks */
static uint32_t core_work(volatile uint32_t *w)
{
    uint32_t sum = 1;
    for (uint32_t k = 0; k < 64; k++)
        w[k] = k;
    for (uint32_t i = 0; i < 2000; i++) {
        uint32_t k = (i * 7) & 63;
        w[k] = w[k] * 3 + i;
        sum += w[k];
    }
    return sum;
}

static void test_core_traffic(void)
{
    unsigned before = errors;
    static volatile uint32_t work[64];
    volatile uint8_t *dst_b = (volatile uint8_t *)BANK1_BUF + GUARD;

    uint32_t t0 = cycles();
    uint32_t expected = core_work(work);
    uint32_t alone = cycles() - t0;

    fill_pattern(src_buf + GUARD, MAX_LEN, 41);
    fill_const(dst_b - GUARD, MAX_LEN + 2 * GUARD, SENTINEL);
    uint32_t id = dma_launch(CONF_OBI, src_buf + GUARD, dst_b, MAX_LEN);
    check_id("core traffic", id);
    t0 = cycles();
    uint32_t sum = core_work(work);
    uint32_t with_dma = cycles() - t0;
    dma_wait(id);

    if (sum != expected) {
        printf("FAIL core traffic: the core computed %u, expected %u\n", (unsigned)sum,
               (unsigned)expected);
        errors++;
    }
    if (bytes_wrong(src_buf + GUARD, dst_b, MAX_LEN)) {
        printf("FAIL core traffic: wrong data in the destination\n");
        errors++;
    }
    printf("core traffic: %s (core loop %u cycles alone, %u with the DMA)\n",
           errors == before ? "ok" : "FAILED", (unsigned)alone, (unsigned)with_dma);
}

/* Cycles from the first register write to the end of a copy */
static uint32_t timed_copy(volatile uint8_t *src, volatile uint8_t *dst, uint32_t len)
{
    uint32_t t0 = cycles();
    dma_wait(dma_launch(CONF_OBI, src, dst, len));
    return cycles() - t0;
}

static void report_cycles(void)
{
    volatile uint8_t *bank1 = (volatile uint8_t *)BANK1_BUF + GUARD;
    volatile uint8_t *ext = (volatile uint8_t *)EXT_BUF + 0x1400 + GUARD;
    fill_pattern(src_buf + GUARD, MAX_LEN, 51);
    fill_pattern(ext, MAX_LEN, 52);
    uint32_t aligned = timed_copy(src_buf + GUARD, bank1, MAX_LEN);
    uint32_t misaligned = timed_copy(src_buf + GUARD + 1, bank1 + 2, MAX_LEN - 4);
    uint32_t to_ext = timed_copy(src_buf + GUARD, ext, MAX_LEN);
    uint32_t from_ext = timed_copy(ext, bank1, MAX_LEN);
    uint32_t t0 = cycles();
    dma_wait(dma_launch_2d(CONF_OBI_2D, src_buf + GUARD, bank1, 64, 16, 64, 64));
    uint32_t rows = cycles() - t0;
    printf("cycles: 1 KiB bank 0 -> bank 1 %u aligned, %u misaligned, %u as 16 rows of 64 B\n",
           (unsigned)aligned, (unsigned)misaligned, (unsigned)rows);
    printf("cycles: 1 KiB island -> external %u, external -> island %u\n", (unsigned)to_ext,
           (unsigned)from_ext);
}

int main(void)
{
    if ((uintptr_t)&_bss_end > BANK1_BUF) {
        printf("FAIL: the program reaches the buffer of the second bank\n");
        return 1;
    }
    printf("DMA at %p, buffers at %p and %p\n", (void *)dma, (void *)src_buf, (void *)dst_buf);
    if (!cycles_init())
        printf("the cycle counter does not run: the cycle counts below are 0\n");

    test_matrix();
    test_reset_conf();
    test_zero_length();
    test_back_to_back();
    test_memories();
    test_2d();
    test_2d_memories();
    test_2d_zero();
    test_2d_mixed();
    test_core_traffic();
    report_cycles();

    printf("%u errors\n", errors);
    return errors != 0;
}
