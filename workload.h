/*
 * workload.h - 시드 고정 워크로드 생성기
 *
 * 두 정책이 완전히 동일한 요청 순서를 받아야 비교가 성립한다.
 * 그래서 libc rand()를 쓰지 않는다 (구현마다 수열이 다르다).
 * xorshift32를 직접 들고 있으면 플랫폼이 바뀌어도 같은 수열이 나온다.
 *
 * LPN 공간 구성:
 *   [0 .. hot)            hot     — 전체 쓰기의 hot_write_pct%
 *   [hot .. active)       cold    — 나머지 쓰기
 *   [active .. num_lpn)   static  — 프리컨디셔닝 이후 한 번도 안 쓴다
 *
 * static 영역이 wear leveling의 존재 이유다. 여기 눌러앉은 데이터는 무효화되지
 * 않으니 GC가 그 블록을 고를 일이 없고, 그 블록만 P/E가 0에 머문다.
 * 나머지 블록이 대신 닳는다 = 제품 수명이 짧아진다.
 */
#ifndef WORKLOAD_H
#define WORKLOAD_H

#include <stdint.h>

typedef struct {
    uint32_t state;
    uint32_t num_lpn;
    uint32_t active_lpns;     /* 계속 덮어써지는 영역 크기 */
    uint32_t hot_lpns;        /* 그중 앞쪽 hot_lpns 개가 hot */
    uint32_t hot_write_pct;   /* 전체 쓰기 중 hot 영역이 받는 비율 (%) */
} workload_t;

void     workload_init(workload_t *w, uint32_t seed, uint32_t num_lpn,
                       uint32_t hot_pct, uint32_t hot_write_pct,
                       uint32_t static_pct);
uint32_t workload_next_lpn(workload_t *w);

#endif /* WORKLOAD_H */
