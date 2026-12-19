/*
 * test_nand.c - D1 검증.
 *
 * 여기가 통과하기 전에는 ftl.c를 손대지 않는다.
 * 물리 제약이 새면 뒤에 나오는 WAF / P/E 수치가 전부 거짓말이 된다.
 */
#include <stdio.h>
#include <string.h>

#include "nand.h"

static int g_pass, g_fail;

#define CHECK(cond, fmt, ...)                                        \
    do {                                                             \
        if (cond) { g_pass++; }                                      \
        else {                                                       \
            g_fail++;                                                \
            printf("  [FAIL] %s:%d  " fmt "\n",                      \
                   __FILE__, __LINE__, ##__VA_ARGS__);               \
        }                                                            \
    } while (0)

static uint8_t buf_a[PAGE_SIZE];
static uint8_t buf_b[PAGE_SIZE];
static uint8_t rbuf [PAGE_SIZE];

static void fill(uint8_t *p, uint8_t seed)
{
    for (int i = 0; i < PAGE_SIZE; i++)
        p[i] = (uint8_t)(seed + i);
}

/* 규칙 1: 덮어쓰기 불가 */
static void test_no_overwrite(void)
{
    printf("[1] 덮어쓰기 금지\n");
    nand_init();

    CHECK(nand_write(0, buf_a) == NAND_OK, "첫 쓰기는 성공해야 함");
    CHECK(nand_page_state(0) == PAGE_VALID, "쓰기 후 상태는 VALID");

    int r = nand_write(0, buf_b);
    CHECK(r == NAND_ERR_NOT_FREE, "같은 페이지 2회 쓰기는 거부돼야 함 (got %d)", r);

    /* 거부된 쓰기가 데이터를 건드리지 않았는지 */
    CHECK(nand_read(0, rbuf) == NAND_OK, "읽기 성공");
    CHECK(memcmp(rbuf, buf_a, PAGE_SIZE) == 0, "거부된 쓰기가 원본을 훼손했다");

    /* INVALID 페이지도 다시 못 쓴다 */
    nand_mark_invalid(0);
    r = nand_write(0, buf_b);
    CHECK(r == NAND_ERR_NOT_FREE, "INVALID 페이지 쓰기도 거부돼야 함 (got %d)", r);
}

/* 규칙 2: erase는 블록 단위. erase 후에는 다시 쓸 수 있다 */
static void test_erase_unit(void)
{
    printf("[2] 블록 단위 erase\n");
    nand_init();

    /* 블록 3을 페이지 5개만 채운다 */
    uint32_t base = BLK_FIRST_PPN(3);
    for (uint32_t i = 0; i < 5; i++)
        CHECK(nand_write(base + i, buf_a) == NAND_OK, "블록3 페이지%u 쓰기", i);

    CHECK(nand_count_state(3, PAGE_VALID) == 5, "VALID 5개여야 함");

    CHECK(nand_erase(3) == NAND_OK, "erase 성공해야 함");
    CHECK(nand_count_state(3, PAGE_FREE) == PAGES_PER_BLK,
          "erase는 블록 전체(%d page)를 FREE로 만들어야 함", PAGES_PER_BLK);

    /* erase 후 재사용 가능 */
    CHECK(nand_write(base, buf_b) == NAND_OK, "erase 후 재쓰기는 성공해야 함");
    CHECK(nand_read(base, rbuf) == NAND_OK, "재쓰기 후 읽기");
    CHECK(memcmp(rbuf, buf_b, PAGE_SIZE) == 0, "재쓰기 데이터 불일치");

    /* 이웃 블록은 건드리지 않았는지 */
    nand_write(BLK_FIRST_PPN(4), buf_a);
    nand_erase(3);
    CHECK(nand_page_state(BLK_FIRST_PPN(4)) == PAGE_VALID,
          "블록3 erase가 블록4를 건드렸다");
}

/* 규칙 3: P/E 수명 */
static void test_pe_limit(void)
{
    printf("[3] P/E 수명 한계\n");
    nand_init();

    const uint32_t blk = 7;
    int r = NAND_OK;
    for (uint32_t i = 0; i < PE_LIMIT; i++) {
        r = nand_erase(blk);
        if (r != NAND_OK) break;
    }
    CHECK(r == NAND_OK, "%d회까지는 erase 성공해야 함", PE_LIMIT);
    CHECK(nand_pe_count(blk) == PE_LIMIT, "pe_count = %u (기대 %d)",
          nand_pe_count(blk), PE_LIMIT);

    r = nand_erase(blk);
    CHECK(r == NAND_ERR_WORN_OUT, "%d+1회째는 수명 에러여야 함 (got %d)",
          PE_LIMIT, r);
    CHECK(nand_pe_count(blk) == PE_LIMIT, "실패한 erase가 pe_count를 올렸다");

    /* 다른 블록은 멀쩡해야 함 */
    CHECK(nand_erase(8) == NAND_OK, "블록8은 아직 살아있어야 함");
}

/* 읽기 규칙 */
static void test_read_rules(void)
{
    printf("[4] 읽기 규칙\n");
    nand_init();

    CHECK(nand_read(100, rbuf) == NAND_ERR_NOT_VALID, "FREE 페이지 읽기는 거부");

    nand_write(100, buf_a);
    nand_mark_invalid(100);
    CHECK(nand_read(100, rbuf) == NAND_ERR_NOT_VALID, "INVALID 페이지 읽기는 거부");
}

/* 주소 범위 */
static void test_range(void)
{
    printf("[5] 주소 범위\n");
    nand_init();

    CHECK(nand_write(NUM_PAGES, buf_a) == NAND_ERR_RANGE, "ppn 범위 초과 쓰기");
    CHECK(nand_read (NUM_PAGES, rbuf)  == NAND_ERR_RANGE, "ppn 범위 초과 읽기");
    CHECK(nand_erase(NUM_BLOCKS)       == NAND_ERR_RANGE, "blk 범위 초과 erase");
}

/* 통계 카운터 — WAF가 여기서 나오므로 정확해야 한다 */
static void test_stats(void)
{
    printf("[6] 통계 카운터\n");
    nand_init();

    CHECK(stat_nand_writes == 0 && stat_nand_erases == 0, "init이 통계를 리셋해야 함");

    for (uint32_t i = 0; i < 10; i++)
        nand_write(i, buf_a);
    CHECK(stat_nand_writes == 10, "쓰기 10회 후 stat_nand_writes=%llu",
          (unsigned long long)stat_nand_writes);

    nand_write(0, buf_b);                    /* 실패하는 쓰기 */
    CHECK(stat_nand_writes == 10, "실패한 쓰기가 카운터를 올렸다");

    nand_erase(0);
    CHECK(stat_nand_erases == 1, "erase 카운터");

    nand_erase(NUM_BLOCKS + 1);              /* 실패하는 erase */
    CHECK(stat_nand_erases == 1, "실패한 erase가 카운터를 올렸다");
}

int main(void)
{
    fill(buf_a, 0x11);
    fill(buf_b, 0xA5);

    printf("=== nand 물리 제약 검증 ===\n");
    printf("기하: %d blk x %d page x %dB = %dMB, 논리용량 %d page (OP %d%%)\n\n",
           NUM_BLOCKS, PAGES_PER_BLK, PAGE_SIZE,
           (NUM_PAGES * PAGE_SIZE) / (1024 * 1024), NUM_LPN, OP_PERCENT);

    test_no_overwrite();
    test_erase_unit();
    test_pe_limit();
    test_read_rules();
    test_range();
    test_stats();

    printf("\n결과: %d pass / %d fail\n", g_pass, g_fail);
    if (g_fail) {
        printf("D1 미통과. ftl.c 착수 금지.\n");
        return 1;
    }
    printf("D1 통과. 물리 제약이 새지 않는다.\n");
    return 0;
}
