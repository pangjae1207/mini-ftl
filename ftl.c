/*
 * ftl.c - 매핑 + GC + wear leveling (D2~D5)
 *
 * 쓰기는 항상 새 free page로 나간다(out-of-place). 옛 페이지는 INVALID로 죽고,
 * 그 죽은 페이지를 블록 단위로 회수하는 게 GC다.
 * GC가 valid 페이지를 옮기느라 발생시키는 추가 쓰기 = 쓰기 증폭(WAF)의 정체.
 */
#include <stdio.h>
#include <math.h>
#include <string.h>

#include "ftl.h"

/* free page가 이 밑으로 떨어지면 GC를 돌린다.
 * 3블록치를 남겨두는 이유: victim의 valid page(최대 64개)를 옮겨 담을 자리가
 * 반드시 있어야 GC가 자기 자신 때문에 막히지 않는다. write pointer가 둘로
 * 늘면서 열려 있는 블록도 둘이라 한 블록치를 더 잡아둔다. */
#define GC_THRESHOLD_PAGES  (3 * PAGES_PER_BLK)

typedef struct {
    uint16_t free_cnt;
    uint16_t valid_cnt;
    uint16_t invalid_cnt;
    uint64_t last_write;     /* 이 블록에 마지막으로 쓴 시각(논리 클럭). cost-benefit용 */
} blk_info_t;

static uint32_t   g_map [NUM_LPN];      /* lpn -> ppn */
static uint32_t   g_rmap[NUM_PAGES];    /* ppn -> lpn. GC가 옮길 때 역참조가 필요하다 */
static blk_info_t g_blk [NUM_BLOCKS];

static uint32_t g_free_pages;
static uint64_t g_clock;                /* 물리 쓰기마다 증가하는 논리 시계 */

/*
 * write pointer 2개 — 데이터 스트림 분리.
 *
 *   host  : 호스트가 지금 쓰는 데이터. 곧 다시 덮어써질 가능성이 높다 (hot)
 *   reloc : GC/WL이 옮긴 데이터. 무효화되지 않고 살아남았다 = 잘 안 바뀐다 (cold)
 *
 * 한 포인터로 둘을 같은 블록에 섞으면, 오래 사는 데이터가 자주 죽는 데이터에
 * 묻혀 GC에 반복해서 걸린다. 옮길 때마다 복사 비용을 다시 내는 셈이다.
 * 성질이 다른 데이터를 다른 블록에 모으는 게 이 분리의 목적이다.
 */
typedef struct {
    uint32_t blk;
    uint32_t page;
    int      valid;
} wp_t;

static wp_t g_wp_host;
static wp_t g_wp_reloc;

/* free block 탐색 커서. 특정 블록에 쏠리지 않게 회전시킨다.
 * (pe_count가 낮은 블록을 고르는 건 이미 wear leveling이다 → WL off에서는 하지 않는다) */
static uint32_t g_cursor;

/* GC 정책 */
static gc_victim_fn g_victim     = victim_greedy;
static const char  *g_policy_str = "greedy";
static uint64_t     g_gc_runs;
static uint64_t     g_gc_copies;

/* 쓰기 스트림 분리 스위치. 끄면 이동분이 host 블록에 섞인다 */
static int g_stream_split = 1;

/* 두 정책이 같은 victim을 고르는 빈도. 정책 차이가 안 나던 원인을 수치로 잡는다 */
static uint64_t g_victim_decisions;
static uint64_t g_victim_agreements;

/* 각 정책이 고른 블록의 살아있는 페이지 수 합.
 * 이 값이 곧 그 선택의 복사 비용이다. 두 정책이 다른 블록을 골라도
 * 이 값이 같다면, 블록들이 서로 비슷해서 선택이 비용을 못 바꾼다는 뜻이다. */
static uint64_t g_victim_valid_gr;
static uint64_t g_victim_valid_cb;

/* wear leveling */
#define WL_CHECK_INTERVAL 1024          /* 호스트 쓰기 N회마다 한 번 점검 */
static int      g_wl_enabled;
static uint32_t g_wl_threshold = 10;    /* pe_count max-min 허용 격차 */
static uint32_t g_wl_tick;
static uint64_t g_wl_migrations;
static uint64_t g_wl_copies;

static uint8_t g_gcbuf[PAGE_SIZE];      /* 페이지 이동용 임시 버퍼 */

void ftl_init(void)
{
    nand_init();

    for (uint32_t i = 0; i < NUM_LPN; i++)
        g_map[i] = UNMAPPED;
    for (uint32_t i = 0; i < NUM_PAGES; i++)
        g_rmap[i] = UNMAPPED;

    for (uint32_t b = 0; b < NUM_BLOCKS; b++) {
        g_blk[b].free_cnt    = PAGES_PER_BLK;
        g_blk[b].valid_cnt   = 0;
        g_blk[b].invalid_cnt = 0;
        g_blk[b].last_write  = 0;
    }

    g_free_pages = NUM_PAGES;
    g_clock      = 0;
    g_cursor     = 0;
    g_gc_runs    = 0;
    g_gc_copies  = 0;

    g_wp_host  = (wp_t){ 0, 0, 0 };
    g_wp_reloc = (wp_t){ 0, 0, 0 };

    g_wl_tick       = 0;
    g_wl_migrations = 0;
    g_wl_copies     = 0;

    g_victim_decisions  = 0;
    g_victim_agreements = 0;
    g_victim_valid_gr   = 0;
    g_victim_valid_cb   = 0;
}

/* ------------------------------------------------------------------ */
/* 물리 페이지 할당                                                     */
/* ------------------------------------------------------------------ */

/* 지금 어느 write pointer가 잡고 있는 블록인가 (다른 용도로 쓰면 안 된다) */
static int is_open(uint32_t blk)
{
    return (g_wp_host.valid  && g_wp_host.blk  == blk) ||
           (g_wp_reloc.valid && g_wp_reloc.blk == blk);
}

static int find_free_block(uint32_t *out)
{
    for (uint32_t i = 0; i < NUM_BLOCKS; i++) {
        uint32_t blk = (g_cursor + i) % NUM_BLOCKS;
        if (g_blk[blk].free_cnt == PAGES_PER_BLK &&
            nand_pe_count(blk) < PE_LIMIT &&
            !is_open(blk)) {
            *out     = blk;
            g_cursor = (blk + 1) % NUM_BLOCKS;
            return 0;
        }
    }
    return -1;
}

static int alloc_ppn(wp_t *wp, uint32_t *out)
{
    if (wp->valid && wp->page >= PAGES_PER_BLK)
        wp->valid = 0;                      /* 이 블록은 다 썼다 */

    if (!wp->valid) {
        if (find_free_block(&wp->blk) != 0)
            return -1;
        wp->page  = 0;
        wp->valid = 1;
    }

    *out = BLK_FIRST_PPN(wp->blk) + wp->page;
    wp->page++;
    return 0;
}

/* 물리 페이지 하나에 실제로 쓰고 메타데이터를 맞춘다 */
static int write_page(uint32_t lpn, uint32_t ppn, const void *buf)
{
    int r = nand_write(ppn, buf);
    if (r != NAND_OK) {
        fprintf(stderr, "write_page: nand_write(ppn=%u) 실패: %s\n",
                ppn, nand_strerror(r));
        return -1;
    }

    uint32_t blk = PPN_TO_BLK(ppn);
    g_blk[blk].free_cnt--;
    g_blk[blk].valid_cnt++;
    g_blk[blk].last_write = ++g_clock;
    g_free_pages--;

    g_map[lpn]  = ppn;
    g_rmap[ppn] = lpn;
    return 0;
}

/* 옛 물리 페이지를 죽인다 */
static int kill_page(uint32_t ppn)
{
    int r = nand_mark_invalid(ppn);
    if (r != NAND_OK) {
        fprintf(stderr, "kill_page: mark_invalid(ppn=%u) 실패: %s\n",
                ppn, nand_strerror(r));
        return -1;
    }
    uint32_t blk = PPN_TO_BLK(ppn);
    g_blk[blk].valid_cnt--;
    g_blk[blk].invalid_cnt++;
    g_rmap[ppn] = UNMAPPED;
    return 0;
}

/* ------------------------------------------------------------------ */
/* GC 정책 2종                                                          */
/* ------------------------------------------------------------------ */

/* victim 후보 자격: 다 쓴 블록이고, 회수할 죽은 페이지가 있고, 아직 살아있는 블록 */
static int is_candidate(uint32_t blk)
{
    if (is_open(blk))                       return 0;   /* 지금 쓰고 있는 블록은 건드리지 않는다 */
    if (g_blk[blk].free_cnt != 0)           return 0;
    if (g_blk[blk].invalid_cnt == 0)        return 0;   /* 옮기기만 하고 얻는 게 없다 */
    if (nand_pe_count(blk) >= PE_LIMIT)     return 0;   /* 지울 수 없는 블록 */
    return 1;
}

/* 정책 A: 죽은 페이지가 가장 많은 블록. 지금 당장 가장 많이 회수된다 */
uint32_t victim_greedy(void)
{
    uint32_t best = NUM_BLOCKS;
    uint32_t best_invalid = 0;

    for (uint32_t b = 0; b < NUM_BLOCKS; b++) {
        if (!is_candidate(b)) continue;
        if (best == NUM_BLOCKS || g_blk[b].invalid_cnt > best_invalid) {
            best = b;
            best_invalid = g_blk[b].invalid_cnt;
        }
    }
    return best;
}

/*
 * 정책 B: cost-benefit.  score = (1-u) * age / (2u),  u = valid 비율
 *
 *   - (1-u)   : 회수되는 공간 (이득)
 *   - 2u      : valid 페이지를 읽고 다시 쓰는 비용
 *   - age     : 마지막으로 쓰인 뒤 지난 시간
 *
 * 방금 쓰인 블록(age 작음)은 곧 더 무효화될 가능성이 높다. 지금 치우면
 * 아직 살아있는 페이지를 옮기는 헛수고를 하게 되므로 유예하는 게 이득이다.
 */
uint32_t victim_cost_benefit(void)
{
    uint32_t best = NUM_BLOCKS;
    double   best_score = -1.0;

    for (uint32_t b = 0; b < NUM_BLOCKS; b++) {
        if (!is_candidate(b)) continue;

        double u   = (double)g_blk[b].valid_cnt / (double)PAGES_PER_BLK;
        double age = (double)(g_clock - g_blk[b].last_write);
        double score;

        if (g_blk[b].valid_cnt == 0)
            score = 1e300;                       /* 옮길 게 없다 = 공짜. 무조건 1순위 */
        else
            score = (1.0 - u) * age / (2.0 * u);

        if (score > best_score) {
            best_score = score;
            best = b;
        }
    }
    return best;
}

/*
 * ablation: 위 수식에서 age만 뺀 것.  score = (1-u) / (2u)
 *
 * 후보 블록은 전부 다 쓴 블록이라 u가 작을수록 죽은 페이지가 많다.
 * 즉 age가 빠지면 이 점수는 u에 대해 단조 감소이고, 점수 최대 = u 최소 =
 * 죽은 페이지 최다 = greedy와 같은 선택이 된다.
 * 이 예측이 실제로 맞는지 확인해 age가 차이의 원인인지 분리한다.
 */
uint32_t victim_cost_benefit_noage(void)
{
    uint32_t best = NUM_BLOCKS;
    double   best_score = -1.0;

    for (uint32_t b = 0; b < NUM_BLOCKS; b++) {
        if (!is_candidate(b)) continue;

        double u = (double)g_blk[b].valid_cnt / (double)PAGES_PER_BLK;
        double score = (g_blk[b].valid_cnt == 0) ? 1e300 : (1.0 - u) / (2.0 * u);

        if (score > best_score) {
            best_score = score;
            best = b;
        }
    }
    return best;
}

int ftl_set_policy(const char *name)
{
    if (strcmp(name, "greedy") == 0) {
        g_victim = victim_greedy;  g_policy_str = "greedy";  return FTL_OK;
    }
    if (strcmp(name, "cb") == 0 || strcmp(name, "cost-benefit") == 0) {
        g_victim = victim_cost_benefit;  g_policy_str = "cost-benefit";  return FTL_OK;
    }
    if (strcmp(name, "cb-noage") == 0) {
        g_victim = victim_cost_benefit_noage;  g_policy_str = "cb-noage";  return FTL_OK;
    }
    return FTL_ERR_RANGE;
}

void ftl_set_stream_split(int enabled) { g_stream_split = enabled; }
int  ftl_stream_split(void)            { return g_stream_split; }

uint64_t ftl_victim_decisions(void)  { return g_victim_decisions; }
uint64_t ftl_victim_agreements(void) { return g_victim_agreements; }

/* 각 정책이 고른 블록의 평균 valid page 수 = 그 선택의 평균 복사 비용 */
double ftl_victim_valid_avg_greedy(void)
{
    return g_victim_decisions
         ? (double)g_victim_valid_gr / (double)g_victim_decisions : 0.0;
}

double ftl_victim_valid_avg_cb(void)
{
    return g_victim_decisions
         ? (double)g_victim_valid_cb / (double)g_victim_decisions : 0.0;
}

const char *ftl_policy_name(void) { return g_policy_str; }
uint64_t    ftl_gc_runs(void)     { return g_gc_runs; }
uint64_t    ftl_gc_copies(void)   { return g_gc_copies; }

/* ------------------------------------------------------------------ */
/* 블록 비우기 — GC와 wear leveling이 공유하는 동작                      */
/* ------------------------------------------------------------------ */

/*
 * 블록 하나를 비우고 지운다. 살아있는 페이지는 다른 블록으로 옮긴다.
 * 이 옮김에서 발생하는 nand_write가 곧 쓰기 증폭의 정체다.
 * 복사 수를 호출자별로 따로 세어 GC 탓인지 WL 탓인지 분리한다.
 */
static int evacuate_and_erase(uint32_t blk, uint64_t *copy_counter, const char *who)
{
    uint32_t first = BLK_FIRST_PPN(blk);

    for (uint32_t i = 0; i < PAGES_PER_BLK; i++) {
        uint32_t ppn = first + i;
        if (nand_page_state(ppn) != PAGE_VALID)
            continue;

        uint32_t lpn = g_rmap[ppn];
        if (lpn == UNMAPPED) {
            fprintf(stderr, "%s: ppn %u 가 VALID인데 역매핑이 없다\n", who, ppn);
            return -1;
        }

        if (nand_read(ppn, g_gcbuf) != NAND_OK)
            return -1;

        /* 살아남은 데이터 = 잘 안 바뀌는 데이터. host 스트림과 섞지 않는다 */
        uint32_t newppn;
        if (alloc_ppn(g_stream_split ? &g_wp_reloc : &g_wp_host, &newppn) != 0) {
            fprintf(stderr, "%s: 복사할 자리가 없다 (free=%u)\n", who, g_free_pages);
            return -1;
        }
        if (write_page(lpn, newppn, g_gcbuf) != 0)
            return -1;

        (*copy_counter)++;   /* stat_user_writes는 올리지 않는다. 호스트가 시킨 쓰기가 아니다 */
    }

    int r = nand_erase(blk);
    if (r != NAND_OK) {
        fprintf(stderr, "%s: nand_erase(blk=%u) 실패: %s\n", who, blk, nand_strerror(r));
        return -1;
    }

    g_free_pages += PAGES_PER_BLK - g_blk[blk].free_cnt;
    g_blk[blk].free_cnt    = PAGES_PER_BLK;
    g_blk[blk].valid_cnt   = 0;
    g_blk[blk].invalid_cnt = 0;
    return 0;
}

/* victim 하나를 치운다. 성공 0 / 더 회수할 게 없으면 -1 */
static int gc_run(void)
{
    /* 같은 블록 상태에서 두 정책이 무엇을 고를지 나란히 물어본다.
     * 실제 회수는 활성 정책의 선택으로만 진행하고, 여기서는 세기만 한다. */
    uint32_t vg = victim_greedy();
    uint32_t vc = victim_cost_benefit();
    if (vg < NUM_BLOCKS && vc < NUM_BLOCKS) {
        g_victim_decisions++;
        if (vg == vc) g_victim_agreements++;
        g_victim_valid_gr += g_blk[vg].valid_cnt;
        g_victim_valid_cb += g_blk[vc].valid_cnt;
    }

    uint32_t blk = g_victim();
    if (blk >= NUM_BLOCKS)
        return -1;

    if (evacuate_and_erase(blk, &g_gc_copies, "gc_run") != 0)
        return -1;

    g_gc_runs++;
    return 0;
}

/* ------------------------------------------------------------------ */
/* wear leveling (D5)                                                   */
/* ------------------------------------------------------------------ */

void ftl_set_wl(int enabled, uint32_t threshold)
{
    g_wl_enabled = enabled;
    if (threshold) g_wl_threshold = threshold;
}

int      ftl_wl_enabled(void)    { return g_wl_enabled; }
uint64_t ftl_wl_migrations(void) { return g_wl_migrations; }
uint64_t ftl_wl_copies(void)     { return g_wl_copies; }

/*
 * 가장 덜 지워진 블록 = cold 데이터가 눌러앉아 GC 눈에 안 띄는 블록.
 * 그 블록이 노는 동안 hot 블록만 계속 닳는다. 그래서 강제로 깨운다.
 */
static uint32_t wl_pick_cold_block(void)
{
    uint32_t best = NUM_BLOCKS;
    uint32_t best_pe = 0xFFFFFFFFu;

    for (uint32_t b = 0; b < NUM_BLOCKS; b++) {
        if (is_open(b))                     continue;
        if (g_blk[b].free_cnt != 0)         continue;   /* 다 쓴 블록만 */
        if (g_blk[b].valid_cnt == 0)        continue;   /* 그건 GC가 할 일 */
        if (nand_pe_count(b) >= PE_LIMIT)   continue;

        uint32_t pe = nand_pe_count(b);
        if (pe < best_pe) { best_pe = pe; best = b; }
    }
    return best;
}

/* 격차가 임계값을 넘으면 블록 하나를 강제로 재배치한다. 발동했으면 1 */
static int wl_run(void)
{
    uint32_t mn, mx;
    ftl_pe_stats(&mn, &mx, NULL, NULL);
    if (mx - mn <= g_wl_threshold)
        return 0;

    /* 옮겨 담을 자리부터 확보한다 */
    while (g_free_pages < GC_THRESHOLD_PAGES) {
        if (gc_run() != 0) break;
    }
    if (g_free_pages < GC_THRESHOLD_PAGES)
        return 0;                          /* 자리가 모자라면 이번엔 거른다 */

    uint32_t blk = wl_pick_cold_block();
    if (blk >= NUM_BLOCKS)
        return 0;

    if (evacuate_and_erase(blk, &g_wl_copies, "wl_run") != 0)
        return 0;

    g_wl_migrations++;
    return 1;
}

/* ------------------------------------------------------------------ */
/* 호스트 인터페이스                                                    */
/* ------------------------------------------------------------------ */

int ftl_write(uint32_t lpn, const void *buf)
{
    if (lpn >= NUM_LPN)
        return FTL_ERR_RANGE;

    if (g_wl_enabled && ++g_wl_tick >= WL_CHECK_INTERVAL) {
        g_wl_tick = 0;
        wl_run();
    }

    while (g_free_pages < GC_THRESHOLD_PAGES) {
        if (gc_run() != 0)
            break;                     /* 더 회수할 게 없다 */
    }

    uint32_t ppn;
    if (alloc_ppn(&g_wp_host, &ppn) != 0)
        return FTL_ERR_NO_SPACE;

    uint32_t old = g_map[lpn];
    if (write_page(lpn, ppn, buf) != 0)
        return FTL_ERR_NAND;

    if (old != UNMAPPED && kill_page(old) != 0)
        return FTL_ERR_NAND;

    stat_user_writes++;
    return FTL_OK;
}

int ftl_read(uint32_t lpn, void *buf)
{
    if (lpn >= NUM_LPN)
        return FTL_ERR_RANGE;
    if (g_map[lpn] == UNMAPPED)
        return FTL_ERR_UNMAPPED;

    int r = nand_read(g_map[lpn], buf);
    if (r != NAND_OK) {
        fprintf(stderr, "ftl_read: nand_read(lpn=%u ppn=%u) 실패: %s\n",
                lpn, g_map[lpn], nand_strerror(r));
        return FTL_ERR_NAND;
    }
    return FTL_OK;
}

/* ------------------------------------------------------------------ */
/* 통계                                                                 */
/* ------------------------------------------------------------------ */

uint32_t ftl_free_pages(void) { return g_free_pages; }

void ftl_reset_stats(void)
{
    nand_reset_stats();
    g_gc_runs       = 0;
    g_gc_copies     = 0;
    g_wl_migrations = 0;
    g_wl_copies     = 0;

    g_victim_decisions  = 0;
    g_victim_agreements = 0;
    g_victim_valid_gr   = 0;
    g_victim_valid_cb   = 0;
}

/*
 * FTL이 들고 있는 블록 메타데이터가 실제 칩 상태와 어긋나면
 * WAF/P-E 수치가 통째로 거짓말이 된다. 그래서 대조한다.
 */
int ftl_selfcheck(void)
{
    int bad = 0;

    for (uint32_t b = 0; b < NUM_BLOCKS; b++) {
        if (g_blk[b].free_cnt    != nand_count_state(b, PAGE_FREE))    bad++;
        if (g_blk[b].valid_cnt   != nand_count_state(b, PAGE_VALID))   bad++;
        if (g_blk[b].invalid_cnt != nand_count_state(b, PAGE_INVALID)) bad++;
    }

    uint32_t free_pages = 0;
    for (uint32_t b = 0; b < NUM_BLOCKS; b++)
        free_pages += nand_count_state(b, PAGE_FREE);
    if (g_free_pages != free_pages) bad++;

    /* 매핑 왕복 일치: map[lpn]=ppn 이면 rmap[ppn]=lpn 이어야 하고 그 페이지는 VALID */
    for (uint32_t lpn = 0; lpn < NUM_LPN; lpn++) {
        uint32_t ppn = g_map[lpn];
        if (ppn == UNMAPPED) continue;
        if (g_rmap[ppn] != lpn)                  bad++;
        if (nand_page_state(ppn) != PAGE_VALID)  bad++;
    }
    return bad;
}

uint32_t ftl_free_blocks(void)
{
    uint32_t n = 0;
    for (uint32_t b = 0; b < NUM_BLOCKS; b++)
        if (g_blk[b].free_cnt == PAGES_PER_BLK)
            n++;
    return n;
}

uint32_t ftl_mapped_lpns(void)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < NUM_LPN; i++)
        if (g_map[i] != UNMAPPED)
            n++;
    return n;
}

void ftl_pe_stats(uint32_t *pmin, uint32_t *pmax, double *pmean, double *pstddev)
{
    uint32_t mn = 0xFFFFFFFFu, mx = 0;
    double sum = 0.0;

    for (uint32_t b = 0; b < NUM_BLOCKS; b++) {
        uint32_t pe = nand_pe_count(b);
        if (pe < mn) mn = pe;
        if (pe > mx) mx = pe;
        sum += pe;
    }
    double mean = sum / NUM_BLOCKS;

    double var = 0.0;
    for (uint32_t b = 0; b < NUM_BLOCKS; b++) {
        double d = (double)nand_pe_count(b) - mean;
        var += d * d;
    }
    var /= NUM_BLOCKS;

    if (pmin)    *pmin    = mn;
    if (pmax)    *pmax    = mx;
    if (pmean)   *pmean   = mean;
    if (pstddev) *pstddev = sqrt(var);
}

const char *ftl_strerror(int err)
{
    switch (err) {
    case FTL_OK:           return "OK";
    case FTL_ERR_RANGE:    return "lpn 범위 초과";
    case FTL_ERR_UNMAPPED: return "매핑 없음 (쓴 적 없는 lpn)";
    case FTL_ERR_NO_SPACE: return "free page 소진";
    case FTL_ERR_NAND:     return "nand 계층 에러";
    default:               return "알 수 없는 에러";
    }
}
