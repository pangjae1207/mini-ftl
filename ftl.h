/*
 * ftl.h - 매핑 테이블 + (D3~)GC + (D5)wear leveling
 *
 * 매핑은 page-level. block-level 매핑은 구현하지 않는다(범위 초과).
 */
#ifndef FTL_H
#define FTL_H

#include <stdint.h>
#include "nand.h"

#define UNMAPPED  0xFFFFFFFFu

typedef enum {
    FTL_OK           =  0,
    FTL_ERR_RANGE    = -1,   /* lpn 범위 밖 */
    FTL_ERR_UNMAPPED = -2,   /* 쓴 적 없는 lpn 읽기 */
    FTL_ERR_NO_SPACE = -3,   /* free page 소진 (GC 없는 D2에서 정상 종료 경로) */
    FTL_ERR_NAND     = -4    /* 하위 nand 계층이 거부 */
} ftl_err_t;

void ftl_init(void);

int ftl_write(uint32_t lpn, const void *buf);
int ftl_read (uint32_t lpn, void *buf);

/* ---- GC 정책 (D3~D4) ---- */
/* victim 블록 하나를 고른다. 고를 게 없으면 NUM_BLOCKS 반환 */
typedef uint32_t (*gc_victim_fn)(void);

uint32_t victim_greedy(void);         /* INVALID 페이지가 가장 많은 블록 */
uint32_t victim_cost_benefit(void);   /* invalid 비율과 age를 같이 본다 */

/* ablation: cost-benefit에서 age 항만 제거한 것.
 * age가 두 정책 차이의 원인인지 분리해서 확인하기 위한 대조군 */
uint32_t victim_cost_benefit_noage(void);

int         ftl_set_policy(const char *name);   /* "greedy" | "cb" | "cb-noage" */

/* 쓰기 스트림 분리 on/off. 끄면 GC/WL 이동분이 host와 같은 블록에 섞인다 */
void ftl_set_stream_split(int enabled);
int  ftl_stream_split(void);

/* GC 시점마다 greedy와 cost-benefit이 같은 블록을 골랐는지 센다 */
uint64_t ftl_victim_decisions(void);
uint64_t ftl_victim_agreements(void);

/* 각 정책이 고른 블록의 평균 valid page 수 = 그 선택이 유발하는 평균 복사량 */
double ftl_victim_valid_avg_greedy(void);
double ftl_victim_valid_avg_cb(void);
const char *ftl_policy_name(void);

uint64_t ftl_gc_runs(void);    /* GC 발동 횟수 */
uint64_t ftl_gc_copies(void);  /* GC가 유발한 valid page 복사 수 = WAF의 정체 */

/* ---- wear leveling (D5) ----
 * hot 데이터가 몰린 블록만 반복 erase되면 그 블록이 곧 제품 수명이 된다.
 * pe_count의 max-min 격차가 임계값을 넘으면, 가장 덜 지워진 블록
 * (= cold 데이터가 눌러앉은 블록)의 데이터를 강제로 옮기고 풀어준다.
 * 대가는 WAF 상승. 그 트레이드오프를 같이 측정하는 게 이 항목의 핵심이다. */
void     ftl_set_wl(int enabled, uint32_t threshold);
int      ftl_wl_enabled(void);
uint64_t ftl_wl_migrations(void);   /* 강제 이동시킨 블록 수 */
uint64_t ftl_wl_copies(void);       /* WL 때문에 추가로 쓴 page 수 = WAF 대가 */

/* pe_count[] 요약. D5 wear leveling 판단 근거 */
void ftl_pe_stats(uint32_t *pmin, uint32_t *pmax, double *pmean, double *pstddev);

uint32_t ftl_free_pages(void);    /* 지금 당장 쓸 수 있는 FREE 페이지 수 */
uint32_t ftl_free_blocks(void);   /* 전 페이지가 FREE인 블록 수 */
uint32_t ftl_mapped_lpns(void);

void ftl_reset_stats(void);   /* WAF/GC 카운터만 0으로. 매핑과 pe_count는 유지 */
int  ftl_selfcheck(void);     /* FTL 메타데이터 vs 실제 nand 상태 대조. 불일치 개수 반환 */

const char *ftl_strerror(int err);

#endif /* FTL_H */
