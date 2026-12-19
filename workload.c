/*
 * workload.c - hot/cold 편중 + 정적 데이터 워크로드
 *
 * 균등 랜덤만 쓰면 모든 블록의 invalid 비율이 비슷해져서 GC 정책 차이가
 * 거의 안 난다. 실제 워크로드가 편중돼 있다는 사실이 곧 정책이 존재하는 이유다.
 */
#include "workload.h"

void workload_init(workload_t *w, uint32_t seed, uint32_t num_lpn,
                   uint32_t hot_pct, uint32_t hot_write_pct,
                   uint32_t static_pct)
{
    w->state         = seed ? seed : 1u;   /* xorshift는 0에서 못 빠져나온다 */
    w->num_lpn       = num_lpn;
    w->hot_write_pct = hot_write_pct;

    if (static_pct > 99) static_pct = 99;
    w->active_lpns = (uint32_t)(((uint64_t)num_lpn * (100 - static_pct)) / 100);
    if (w->active_lpns == 0) w->active_lpns = 1;

    w->hot_lpns = (w->active_lpns * hot_pct) / 100;
    if (w->hot_lpns == 0)                w->hot_lpns = 1;
    if (w->hot_lpns > w->active_lpns)    w->hot_lpns = w->active_lpns;
}

static uint32_t xorshift32(uint32_t *s)
{
    uint32_t x = *s;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *s = x;
    return x;
}

uint32_t workload_next_lpn(workload_t *w)
{
    uint32_t roll = xorshift32(&w->state) % 100;
    uint32_t r    = xorshift32(&w->state);

    if (roll < w->hot_write_pct)
        return r % w->hot_lpns;                          /* hot 영역 */

    uint32_t cold = w->active_lpns - w->hot_lpns;
    if (cold == 0)
        return r % w->active_lpns;
    return w->hot_lpns + (r % cold);                     /* cold 영역 */
}
