/*
 * nand.h - 가짜 NAND 칩. 물리 제약을 코드로 강제한다.
 *
 * 이 헤더가 강제하는 것 3가지:
 *   1. 덮어쓰기 불가 (FREE 아닌 페이지에 write 하면 에러)
 *   2. erase는 블록 단위만 (페이지 단위 erase 함수는 존재하지 않는다)
 *   3. 블록마다 P/E 수명 한계가 있다
 *
 * 이 제약이 새면 프로젝트 전체가 무의미해지므로 여기가 1차 방어선이다.
 */
#ifndef NAND_H
#define NAND_H

#include <stdint.h>
#include <stddef.h>

/* ---- 칩 기하 구조 (광재 확정 2026-08-21) ---- */
/* 기본값이 확정값이다. -D로 덮어쓰는 건 민감도 확인용 스윕에서만 쓴다. */
#ifndef PAGE_SIZE
#define PAGE_SIZE      2048            /* 쓰기 단위 (byte) */
#endif
#ifndef PAGES_PER_BLK
#define PAGES_PER_BLK  64              /* 지우기 단위 = 64 page = 128KB */
#endif
#ifndef NUM_BLOCKS
#define NUM_BLOCKS     256             /* 총 16384 page = 32MB */
#endif
#ifndef PE_LIMIT
#define PE_LIMIT       1000            /* 블록당 지우기 한계 */
#endif
#ifndef OP_PERCENT
#define OP_PERCENT     10              /* over-provisioning. 호스트에 노출 안 하는 예비 공간 */
#endif

#define NUM_PAGES      (NUM_BLOCKS * PAGES_PER_BLK)
#define NUM_LPN        ((NUM_PAGES * (100 - OP_PERCENT)) / 100)  /* 호스트가 보는 논리 용량 */

/* ---- 페이지 상태 ----
 * INVALID는 엄밀히 말하면 실제 칩에 없는 개념이다(FTL이 들고 있는 메타데이터).
 * 1주 범위에서 별도 메타 구조를 만드는 건 과하므로 여기 얹어두되,
 * nand_* 내부 로직은 INVALID를 "읽을 수 없고 지우기 전엔 못 쓰는 칸"으로만 취급한다.
 */
typedef enum {
    PAGE_FREE = 0,     /* erase 직후. 쓸 수 있음 */
    PAGE_VALID,        /* 유효 데이터 있음 */
    PAGE_INVALID       /* 죽은 데이터. GC로 회수해야 다시 쓸 수 있음 */
} page_state_t;

/* ---- 에러 코드 ---- */
typedef enum {
    NAND_OK            =  0,
    NAND_ERR_RANGE     = -1,   /* ppn / blk 범위 밖 */
    NAND_ERR_NOT_FREE  = -2,   /* 덮어쓰기 시도 */
    NAND_ERR_NOT_VALID = -3,   /* FREE/INVALID 페이지 읽기 시도 */
    NAND_ERR_WORN_OUT  = -4    /* P/E 한계 초과 */
} nand_err_t;

/* ---- 전역 통계. 최종 수치(WAF)가 여기서 나온다 ---- */
extern uint64_t stat_user_writes;   /* 호스트 요청 쓰기 수. FTL이 증가시킨다 */
extern uint64_t stat_nand_writes;   /* 실제 칩 쓰기 수. nand_write() 안에서 증가 */
extern uint64_t stat_nand_erases;   /* 총 erase 횟수 */

/* ---- API ---- */
void nand_init(void);
void nand_reset_stats(void);   /* 프리컨디셔닝 후 정상상태만 재기 위해 */

int  nand_write(uint32_t ppn, const void *buf);   /* buf는 PAGE_SIZE 바이트 */
int  nand_read (uint32_t ppn, void *buf);
int  nand_erase(uint32_t blk);                    /* 블록 단위만. 페이지 erase는 없다 */

int  nand_mark_invalid(uint32_t ppn);             /* FTL이 덮어쓸 때 옛 페이지를 죽인다 */

page_state_t nand_page_state(uint32_t ppn);
uint32_t     nand_pe_count(uint32_t blk);
uint32_t     nand_count_state(uint32_t blk, page_state_t st);  /* 블록 내 특정 상태 페이지 수 */

const char  *nand_strerror(int err);

#define PPN_TO_BLK(ppn)  ((ppn) / PAGES_PER_BLK)
#define BLK_FIRST_PPN(b) ((b)  * PAGES_PER_BLK)

#endif /* NAND_H */
