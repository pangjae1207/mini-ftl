/*
 * nand.c - 가짜 NAND 칩 구현.
 *
 * 여기 있는 함수 밖에서는 셀 어레이에 손댈 수 없다.
 * g_data / g_state / g_pe 는 전부 static이고, 상태 변경 경로는
 * nand_write / nand_erase / nand_mark_invalid 세 개뿐이다.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nand.h"

static uint8_t     *g_data;                 /* 셀 어레이. NUM_PAGES * PAGE_SIZE */
static page_state_t g_state[NUM_PAGES];
static uint32_t     g_pe[NUM_BLOCKS];

uint64_t stat_user_writes  = 0;
uint64_t stat_nand_writes  = 0;
uint64_t stat_nand_erases  = 0;

/* erase 직후의 NAND 셀은 전부 1로 채워져 있다. 0xFF로 모사한다. */
#define ERASED_BYTE 0xFF

void nand_init(void)
{
    if (g_data == NULL) {
        g_data = (uint8_t *)malloc((size_t)NUM_PAGES * PAGE_SIZE);
        if (g_data == NULL) {
            fprintf(stderr, "nand_init: %d page 할당 실패\n", NUM_PAGES);
            exit(EXIT_FAILURE);
        }
    }

    memset(g_data, ERASED_BYTE, (size_t)NUM_PAGES * PAGE_SIZE);
    for (uint32_t i = 0; i < NUM_PAGES; i++)
        g_state[i] = PAGE_FREE;
    memset(g_pe, 0, sizeof(g_pe));

    stat_user_writes = 0;
    stat_nand_writes = 0;
    stat_nand_erases = 0;
}

void nand_reset_stats(void)
{
    stat_user_writes = 0;
    stat_nand_writes = 0;
    stat_nand_erases = 0;
}

/* 규칙 1: 대상 페이지가 FREE가 아니면 에러. 덮어쓰기 불가. */
int nand_write(uint32_t ppn, const void *buf)
{
    if (ppn >= NUM_PAGES)
        return NAND_ERR_RANGE;
    if (g_state[ppn] != PAGE_FREE)
        return NAND_ERR_NOT_FREE;

    memcpy(g_data + (size_t)ppn * PAGE_SIZE, buf, PAGE_SIZE);
    g_state[ppn] = PAGE_VALID;
    stat_nand_writes++;
    return NAND_OK;
}

int nand_read(uint32_t ppn, void *buf)
{
    if (ppn >= NUM_PAGES)
        return NAND_ERR_RANGE;
    if (g_state[ppn] != PAGE_VALID)
        return NAND_ERR_NOT_VALID;

    memcpy(buf, g_data + (size_t)ppn * PAGE_SIZE, PAGE_SIZE);
    return NAND_OK;
}

/*
 * 규칙 2: 블록 단위만. 페이지 단위 erase 함수는 만들지 않는다.
 * 규칙 3: 호출마다 pe_count 증가. PE_LIMIT 도달한 블록은 더 못 지운다.
 */
int nand_erase(uint32_t blk)
{
    if (blk >= NUM_BLOCKS)
        return NAND_ERR_RANGE;
    if (g_pe[blk] >= PE_LIMIT)
        return NAND_ERR_WORN_OUT;

    uint32_t first = BLK_FIRST_PPN(blk);
    memset(g_data + (size_t)first * PAGE_SIZE, ERASED_BYTE,
           (size_t)PAGES_PER_BLK * PAGE_SIZE);
    for (uint32_t i = 0; i < PAGES_PER_BLK; i++)
        g_state[first + i] = PAGE_FREE;

    g_pe[blk]++;
    stat_nand_erases++;
    return NAND_OK;
}

/* FTL이 lpn을 다른 곳에 새로 썼을 때, 옛 물리 페이지를 죽인다. */
int nand_mark_invalid(uint32_t ppn)
{
    if (ppn >= NUM_PAGES)
        return NAND_ERR_RANGE;
    if (g_state[ppn] != PAGE_VALID)
        return NAND_ERR_NOT_VALID;

    g_state[ppn] = PAGE_INVALID;
    return NAND_OK;
}

page_state_t nand_page_state(uint32_t ppn)
{
    return (ppn < NUM_PAGES) ? g_state[ppn] : PAGE_INVALID;
}

uint32_t nand_pe_count(uint32_t blk)
{
    return (blk < NUM_BLOCKS) ? g_pe[blk] : 0;
}

uint32_t nand_count_state(uint32_t blk, page_state_t st)
{
    if (blk >= NUM_BLOCKS)
        return 0;

    uint32_t first = BLK_FIRST_PPN(blk);
    uint32_t n = 0;
    for (uint32_t i = 0; i < PAGES_PER_BLK; i++)
        if (g_state[first + i] == st)
            n++;
    return n;
}

const char *nand_strerror(int err)
{
    switch (err) {
    case NAND_OK:            return "OK";
    case NAND_ERR_RANGE:     return "주소 범위 초과";
    case NAND_ERR_NOT_FREE:  return "덮어쓰기 시도 (FREE 아님)";
    case NAND_ERR_NOT_VALID: return "유효하지 않은 페이지 접근";
    case NAND_ERR_WORN_OUT:  return "P/E 한계 초과 (수명 종료)";
    default:                 return "알 수 없는 에러";
    }
}
