/*
 * main.c - 정책 스위치 + 통계 출력
 *
 * 실행 흐름:
 *   1) 프리컨디셔닝 — 전 논리 용량을 순차로 한 번 채운다 (빈 SSD 상태를 없앤다)
 *   2) 통계 리셋 — 여기부터가 정상 상태(steady state). WAF는 이 구간만 잰다
 *   3) 시드 고정 hot/cold 워크로드로 대량 덮어쓰기
 *   4) 전수 읽기 검증 — GC/WL이 데이터를 깨뜨리지 않았는지 확인한 뒤에만 수치를 믿는다
 *
 * 주의: 여기서 나오는 숫자는 아래 파라미터 안에서의 상대 비교다.
 *       실제 SSD 제품 수치와 비교할 수 있는 값이 아니다.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "ftl.h"
#include "workload.h"

typedef struct {
    const char *policy;
    int         wl;
    int         split;
    uint64_t    v_decisions;
    uint64_t    v_agreements;
    double      v_valid_gr;
    double      v_valid_cb;
    uint32_t    wl_threshold;
    uint64_t    user_writes;
    uint64_t    nand_writes;
    uint64_t    erases;
    uint64_t    gc_runs;
    uint64_t    gc_copies;
    uint64_t    wl_migrations;
    uint64_t    wl_copies;
    double      waf;
    uint32_t    pe_min, pe_max;
    double      pe_mean, pe_stddev;
    int         integrity_errors;
    double      seconds;
} result_t;

static uint8_t  g_buf[PAGE_SIZE];
static uint8_t  g_rbuf[PAGE_SIZE];
static uint32_t g_gen[NUM_LPN];      /* lpn별 최신 세대. 읽기 검증용 */

/* lpn + gen으로 페이지 내용을 결정 → 나중에 읽어서 대조할 수 있다 */
static void make_page(uint8_t *p, uint32_t lpn, uint32_t gen)
{
    memset(p, 0, PAGE_SIZE);
    ((uint32_t *)p)[0] = lpn;
    ((uint32_t *)p)[1] = gen;
    for (int i = 8; i < PAGE_SIZE; i++)
        p[i] = (uint8_t)(lpn + gen + (uint32_t)i);
}

static int run_one(const char *policy, int wl, uint32_t wl_threshold, int split,
                   uint32_t seed, uint32_t mult,
                   uint32_t hot_pct, uint32_t hot_write_pct, uint32_t static_pct,
                   int verbose, result_t *out)
{
    clock_t t0 = clock();

    ftl_init();
    if (ftl_set_policy(policy) != FTL_OK) {
        fprintf(stderr, "알 수 없는 정책: %s (greedy | cb | cb-noage)\n", policy);
        return -1;
    }
    ftl_set_wl(wl, wl_threshold);
    ftl_set_stream_split(split);

    /* 1) 프리컨디셔닝 */
    for (uint32_t lpn = 0; lpn < NUM_LPN; lpn++) {
        g_gen[lpn] = 0;
        make_page(g_buf, lpn, 0);
        int r = ftl_write(lpn, g_buf);
        if (r != FTL_OK) {
            fprintf(stderr, "프리컨디셔닝 실패 lpn=%u: %s\n", lpn, ftl_strerror(r));
            return -1;
        }
    }

    /* 2) 여기부터 정상 상태 */
    ftl_reset_stats();

    /* 3) 워크로드 */
    workload_t w;
    workload_init(&w, seed, NUM_LPN, hot_pct, hot_write_pct, static_pct);

    uint64_t total = (uint64_t)NUM_LPN * mult;
    for (uint64_t i = 0; i < total; i++) {
        uint32_t lpn = workload_next_lpn(&w);
        g_gen[lpn]++;
        make_page(g_buf, lpn, g_gen[lpn]);

        int r = ftl_write(lpn, g_buf);
        if (r != FTL_OK) {
            fprintf(stderr, "쓰기 실패 (%llu번째, lpn=%u): %s\n",
                    (unsigned long long)i, lpn, ftl_strerror(r));
            return -1;
        }
    }

    /* 4) 전수 읽기 검증 */
    int bad = ftl_selfcheck();
    for (uint32_t lpn = 0; lpn < NUM_LPN; lpn++) {
        make_page(g_buf, lpn, g_gen[lpn]);
        if (ftl_read(lpn, g_rbuf) != FTL_OK ||
            memcmp(g_rbuf, g_buf, PAGE_SIZE) != 0)
            bad++;
    }

    out->policy        = ftl_policy_name();
    out->wl            = wl;
    out->split         = split;
    out->v_decisions   = ftl_victim_decisions();
    out->v_agreements  = ftl_victim_agreements();
    out->v_valid_gr    = ftl_victim_valid_avg_greedy();
    out->v_valid_cb    = ftl_victim_valid_avg_cb();
    out->wl_threshold  = wl_threshold;
    out->user_writes   = stat_user_writes;
    out->nand_writes   = stat_nand_writes;
    out->erases        = stat_nand_erases;
    out->gc_runs       = ftl_gc_runs();
    out->gc_copies     = ftl_gc_copies();
    out->wl_migrations = ftl_wl_migrations();
    out->wl_copies     = ftl_wl_copies();
    out->waf           = stat_user_writes
                       ? (double)stat_nand_writes / (double)stat_user_writes : 0.0;
    ftl_pe_stats(&out->pe_min, &out->pe_max, &out->pe_mean, &out->pe_stddev);
    out->integrity_errors = bad;
    out->seconds = (double)(clock() - t0) / CLOCKS_PER_SEC;

    if (verbose)
        printf("  %-12s WL %-3s  완료 %.2fs\n", policy, wl ? "on" : "off", out->seconds);
    return 0;
}

static void print_detail(const result_t *r)
{
    printf("\n[%s / WL %s]\n", r->policy, r->wl ? "on" : "off");
    printf("  user writes      : %llu\n", (unsigned long long)r->user_writes);
    printf("  nand writes      : %llu  (GC 복사 %llu + WL 복사 %llu)\n",
           (unsigned long long)r->nand_writes,
           (unsigned long long)r->gc_copies, (unsigned long long)r->wl_copies);
    printf("  erase            : %llu  (GC %llu + WL %llu)\n",
           (unsigned long long)r->erases,
           (unsigned long long)r->gc_runs, (unsigned long long)r->wl_migrations);
    printf("  WAF              : %.4f\n", r->waf);
    printf("  P/E  min/max     : %u / %u  (격차 %u)\n",
           r->pe_min, r->pe_max, r->pe_max - r->pe_min);
    printf("  P/E  mean        : %.2f\n", r->pe_mean);
    printf("  P/E  stddev      : %.3f\n", r->pe_stddev);
    printf("  데이터 무결성    : %s (오류 %d)\n",
           r->integrity_errors ? "실패" : "통과", r->integrity_errors);
    printf("  스트림 분리      : %s\n", r->split ? "on" : "off");
    if (r->v_decisions) {
        printf("  victim 일치율    : %.2f%%  (%llu / %llu회)\n",
               100.0 * (double)r->v_agreements / (double)r->v_decisions,
               (unsigned long long)r->v_agreements,
               (unsigned long long)r->v_decisions);
        printf("  고른 블록의 평균 산 페이지 : greedy %.2f / cost-benefit %.2f\n",
               r->v_valid_gr, r->v_valid_cb);
    }
}

static void print_table(const result_t *r, int n)
{
    printf("\n=== 요약 (동일 시드 / 동일 요청 순서) ===\n");
    printf("%-14s %-4s %-6s %9s %10s %9s %9s %10s\n",
           "정책", "WL", "분리", "WAF", "GC복사", "P/E평균", "P/E편차", "victim일치");
    for (int i = 0; i < n; i++) {
        double agree = r[i].v_decisions
                     ? 100.0 * (double)r[i].v_agreements / (double)r[i].v_decisions : 0.0;
        printf("%-14s %-4s %-6s %9.4f %10llu %9.1f %9.3f %9.2f%%\n",
               r[i].policy, r[i].wl ? "on" : "off", r[i].split ? "on" : "off",
               r[i].waf, (unsigned long long)r[i].gc_copies,
               r[i].pe_mean, r[i].pe_stddev, agree);
    }
}

/* 같은 WL 설정에서 정책끼리, 같은 정책에서 WL on/off끼리 짝지어 차이를 뽑는다 */
static void print_deltas(const result_t *r, int n)
{
    for (int i = 0; i < n; i++)
        for (int j = i + 1; j < n; j++) {
            if (r[i].wl == r[j].wl && strcmp(r[i].policy, r[j].policy) != 0) {
                printf("\n[정책 비교] WL %s 기준: %s -> %s\n",
                       r[i].wl ? "on" : "off", r[i].policy, r[j].policy);
                printf("  WAF        %.4f -> %.4f  (%+.2f%%)\n",
                       r[i].waf, r[j].waf, (r[j].waf - r[i].waf) / r[i].waf * 100.0);
                printf("  P/E 편차   %.3f -> %.3f  (%+.2f%%)\n",
                       r[i].pe_stddev, r[j].pe_stddev,
                       (r[j].pe_stddev - r[i].pe_stddev) / r[i].pe_stddev * 100.0);
            }
            if (strcmp(r[i].policy, r[j].policy) == 0 && r[i].wl != r[j].wl) {
                const result_t *off = r[i].wl ? &r[j] : &r[i];
                const result_t *on  = r[i].wl ? &r[i] : &r[j];
                printf("\n[wear leveling 트레이드오프] %s, 임계값 %u\n",
                       off->policy, on->wl_threshold);
                printf("  수명: P/E 편차 %.3f -> %.3f  (%+.2f%%)\n",
                       off->pe_stddev, on->pe_stddev,
                       (on->pe_stddev - off->pe_stddev) / off->pe_stddev * 100.0);
                printf("        P/E 격차 %u -> %u\n",
                       off->pe_max - off->pe_min, on->pe_max - on->pe_min);
                printf("  대가: WAF   %.4f -> %.4f  (%+.2f%%), 강제 이동 %llu블록 / 추가 쓰기 %llu page\n",
                       off->waf, on->waf, (on->waf - off->waf) / off->waf * 100.0,
                       (unsigned long long)on->wl_migrations,
                       (unsigned long long)on->wl_copies);
            }
        }
}

static void usage(const char *prog)
{
    printf("사용법: %s [옵션]\n", prog);
    printf("  --policy greedy|cb|cb-noage|both   GC victim 정책 (기본 both)\n");
    printf("  --single-wp               쓰기 스트림 분리를 끈다 (기본 분리 on)\n");
    printf("  --wl off|on|both          wear leveling (기본 off)\n");
    printf("  --wl-threshold N          P/E max-min 허용 격차 (기본 10)\n");
    printf("  --seed N                  워크로드 시드 (기본 20260821)\n");
    printf("  --mult N                  총 쓰기 = 논리용량 x N (기본 20)\n");
    printf("  --hot-pct N               hot 영역이 차지하는 LPN 비율 %% (기본 20)\n");
    printf("  --hot-write-pct N         hot 영역이 받는 쓰기 비율 %% (기본 80)\n");
    printf("  --detail                  실행별 상세 출력\n");
    printf("  --quiet                   진행 로그 끄기\n");
}

int main(int argc, char **argv)
{
    const char *policy = "both";
    const char *wlopt  = "off";
    uint32_t wl_threshold = 10;
    uint32_t seed = 20260821;
    uint32_t mult = 20;
    uint32_t hot_pct = 20, hot_write_pct = 80, static_pct = 0;
    int verbose = 1, detail = 0, split = 1;

    for (int i = 1; i < argc; i++) {
        if      (!strcmp(argv[i], "--policy")        && i + 1 < argc) policy = argv[++i];
        else if (!strcmp(argv[i], "--wl")            && i + 1 < argc) wlopt = argv[++i];
        else if (!strcmp(argv[i], "--wl-threshold")  && i + 1 < argc) wl_threshold = (uint32_t)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--seed")          && i + 1 < argc) seed = (uint32_t)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--mult")          && i + 1 < argc) mult = (uint32_t)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--hot-pct")       && i + 1 < argc) hot_pct = (uint32_t)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--hot-write-pct") && i + 1 < argc) hot_write_pct = (uint32_t)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--static-pct")    && i + 1 < argc) static_pct = (uint32_t)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--single-wp"))                     split = 0;
        else if (!strcmp(argv[i], "--detail"))                        detail = 1;
        else if (!strcmp(argv[i], "--quiet"))                         verbose = 0;
        else { usage(argv[0]); return 1; }
    }

    const char *policies[2]; int np = 0;
    if (!strcmp(policy, "both")) { policies[np++] = "greedy"; policies[np++] = "cb"; }
    else                          policies[np++] = policy;

    int wls[2]; int nw = 0;
    if      (!strcmp(wlopt, "both")) { wls[nw++] = 0; wls[nw++] = 1; }
    else if (!strcmp(wlopt, "on"))     wls[nw++] = 1;
    else                               wls[nw++] = 0;

    printf("=== mini-ftl ===\n");
    printf("칩   : %d blk x %d page x %dB = %dMB\n",
           NUM_BLOCKS, PAGES_PER_BLK, PAGE_SIZE, (NUM_PAGES * PAGE_SIZE) / (1024 * 1024));
    printf("논리 : %d page (OP %d%%, 예비 %d page)\n",
           NUM_LPN, OP_PERCENT, NUM_PAGES - NUM_LPN);
    printf("부하 : 논리용량 x%u = %llu writes, hot %u%% 영역이 쓰기의 %u%%, seed %u\n",
           mult, (unsigned long long)NUM_LPN * mult, hot_pct, hot_write_pct, seed);
    if (verbose) printf("\n");

    result_t res[4];
    int n = 0;
    for (int p = 0; p < np; p++)
        for (int w = 0; w < nw; w++) {
            if (run_one(policies[p], wls[w], wl_threshold, split, seed, mult,
                        hot_pct, hot_write_pct, static_pct, verbose, &res[n]) != 0)
                return 1;
            n++;
        }

    if (detail)
        for (int i = 0; i < n; i++)
            print_detail(&res[i]);

    print_table(res, n);
    print_deltas(res, n);

    int bad = 0;
    for (int i = 0; i < n; i++) bad += res[i].integrity_errors;
    if (bad) {
        printf("\n무결성 검증 실패 (오류 %d). 위 수치는 믿을 수 없다.\n", bad);
        return 1;
    }
    printf("\n전 실행 데이터 무결성 통과.\n");
    return 0;
}
