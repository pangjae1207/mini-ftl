/*
 * test_ftl.c - D2~D4 검증: 매핑 + out-of-place 쓰기 + GC
 *
 * 여기가 통과하기 전엔 ftl_sim이 뽑는 WAF 숫자를 믿으면 안 된다.
 */
#include <stdio.h>
#include <string.h>

#include "ftl.h"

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

static uint8_t wbuf[PAGE_SIZE];
static uint8_t rbuf[PAGE_SIZE];
static uint32_t gen_of[NUM_LPN];

/* lpn과 세대(gen)로 페이지 내용을 결정 → 읽기 검증이 가능해진다 */
static void make_page(uint8_t *p, uint32_t lpn, uint32_t gen)
{
    memset(p, 0, PAGE_SIZE);
    ((uint32_t *)p)[0] = lpn;
    ((uint32_t *)p)[1] = gen;
    for (int i = 8; i < PAGE_SIZE; i++)
        p[i] = (uint8_t)(lpn + gen + (uint32_t)i);
}

static void test_map_basic(void)
{
    printf("[1] 매핑 기본\n");
    ftl_init();

    CHECK(ftl_read(0, rbuf) == FTL_ERR_UNMAPPED, "쓴 적 없는 lpn 읽기는 거부");
    CHECK(ftl_write(NUM_LPN, wbuf) == FTL_ERR_RANGE, "lpn 범위 초과 쓰기는 거부");
    CHECK(ftl_read(NUM_LPN, rbuf)  == FTL_ERR_RANGE, "lpn 범위 초과 읽기는 거부");

    make_page(wbuf, 42, 0);
    CHECK(ftl_write(42, wbuf) == FTL_OK, "쓰기");
    CHECK(ftl_read(42, rbuf)  == FTL_OK, "읽기");
    CHECK(memcmp(rbuf, wbuf, PAGE_SIZE) == 0, "쓴 데이터와 읽은 데이터 불일치");
    CHECK(stat_user_writes == 1 && stat_nand_writes == 1,
          "쓰기 1회 = user 1 / nand 1 (GC 안 돌았으니 WAF 1.0)");
    CHECK(ftl_selfcheck() == 0, "메타데이터 정합성");
}

static void test_out_of_place(void)
{
    printf("[2] out-of-place 갱신\n");
    ftl_init();

    /* 같은 lpn을 100번 덮어쓴다 → 물리 페이지 100개 소모, 99개는 INVALID */
    for (uint32_t gen = 0; gen < 100; gen++) {
        make_page(wbuf, 7, gen);
        CHECK(ftl_write(7, wbuf) == FTL_OK, "gen %u 쓰기", gen);
    }

    CHECK(stat_nand_writes == 100, "물리 쓰기 100회여야 함 (got %llu)",
          (unsigned long long)stat_nand_writes);
    CHECK(ftl_gc_runs() == 0, "공간이 남아도는데 GC가 돌았다");
    CHECK(ftl_mapped_lpns() == 1, "매핑된 lpn은 1개뿐");

    make_page(wbuf, 7, 99);
    CHECK(ftl_read(7, rbuf) == FTL_OK, "최신 세대 읽기");
    CHECK(memcmp(rbuf, wbuf, PAGE_SIZE) == 0, "최신 세대가 아닌 게 읽혔다");

    uint32_t invalid = 0;
    for (uint32_t b = 0; b < NUM_BLOCKS; b++)
        invalid += nand_count_state(b, PAGE_INVALID);
    CHECK(invalid == 99, "INVALID 페이지 99개여야 함 (got %u)", invalid);
    CHECK(ftl_selfcheck() == 0, "메타데이터 정합성");
}

static void test_fill(void)
{
    printf("[3] 전 논리용량 채우기\n");
    ftl_init();

    for (uint32_t lpn = 0; lpn < NUM_LPN; lpn++) {
        make_page(wbuf, lpn, 0);
        int r = ftl_write(lpn, wbuf);
        if (r != FTL_OK) {
            CHECK(0, "lpn %u 쓰기 실패: %s", lpn, ftl_strerror(r));
            return;
        }
    }
    CHECK(ftl_mapped_lpns() == NUM_LPN, "전 lpn 매핑 완료");
    CHECK(stat_nand_writes == NUM_LPN, "물리 쓰기 = 논리 쓰기 (아직 GC 없음)");
    CHECK(ftl_gc_runs() == 0, "첫 채우기에는 GC가 돌 이유가 없다");
    CHECK(ftl_free_pages() == NUM_PAGES - NUM_LPN,
          "남은 free page = OP 영역 %d (got %u)", NUM_PAGES - NUM_LPN, ftl_free_pages());

    int mismatch = 0;
    for (uint32_t lpn = 0; lpn < NUM_LPN; lpn++) {
        make_page(wbuf, lpn, 0);
        if (ftl_read(lpn, rbuf) != FTL_OK || memcmp(rbuf, wbuf, PAGE_SIZE) != 0)
            mismatch++;
    }
    CHECK(mismatch == 0, "전수 읽기 검증에서 %d개 불일치", mismatch);
    CHECK(ftl_selfcheck() == 0, "메타데이터 정합성");
}

/* GC가 실제로 돌고, 돌아도 데이터가 안 깨지는지 */
static void test_gc(const char *policy)
{
    printf("[4] GC 동작 (%s)\n", policy);
    ftl_init();
    CHECK(ftl_set_policy(policy) == FTL_OK, "정책 설정");

    for (uint32_t lpn = 0; lpn < NUM_LPN; lpn++) {
        gen_of[lpn] = 0;
        make_page(wbuf, lpn, 0);
        ftl_write(lpn, wbuf);
    }
    ftl_reset_stats();

    /* OP 영역보다 훨씬 많이 덮어쓴다 → GC 없이는 절대 통과 못 하는 양 */
    const uint32_t N = 5 * (NUM_PAGES - NUM_LPN);
    int wr_fail = 0;
    for (uint32_t i = 0; i < N; i++) {
        uint32_t lpn = (i * 7919u) % NUM_LPN;    /* 결정적 순열 */
        gen_of[lpn]++;
        make_page(wbuf, lpn, gen_of[lpn]);
        if (ftl_write(lpn, wbuf) != FTL_OK) { wr_fail++; break; }
    }
    CHECK(wr_fail == 0, "GC가 있으면 공간 소진으로 실패하면 안 된다");
    CHECK(ftl_gc_runs() > 0, "GC가 한 번은 돌았어야 함");
    CHECK(ftl_gc_copies() > 0, "GC가 valid page를 옮겼어야 함");
    CHECK(stat_nand_writes == stat_user_writes + ftl_gc_copies(),
          "nand_writes(%llu) = user_writes(%llu) + gc_copies(%llu) 여야 함",
          (unsigned long long)stat_nand_writes,
          (unsigned long long)stat_user_writes,
          (unsigned long long)ftl_gc_copies());
    CHECK(stat_nand_erases == ftl_gc_runs(), "erase 횟수 = GC 발동 횟수");

    double waf = (double)stat_nand_writes / (double)stat_user_writes;
    CHECK(waf > 1.0, "GC가 돌았으면 WAF는 1보다 커야 한다 (got %.4f)", waf);

    CHECK(ftl_selfcheck() == 0, "GC 후 메타데이터 정합성");

    int mismatch = 0;
    for (uint32_t lpn = 0; lpn < NUM_LPN; lpn++) {
        make_page(wbuf, lpn, gen_of[lpn]);
        if (ftl_read(lpn, rbuf) != FTL_OK || memcmp(rbuf, wbuf, PAGE_SIZE) != 0)
            mismatch++;
    }
    CHECK(mismatch == 0, "GC가 데이터를 %d개 깨뜨렸다", mismatch);

    uint32_t pemin, pemax; double pemean, pesd;
    ftl_pe_stats(&pemin, &pemax, &pemean, &pesd);
    printf("      -> WAF %.4f / GC %llu회 / 복사 %llu page / P-E %u~%u (평균 %.1f, 편차 %.2f)\n",
           waf, (unsigned long long)ftl_gc_runs(),
           (unsigned long long)ftl_gc_copies(), pemin, pemax, pemean, pesd);
}

/* 같은 시드면 같은 결과가 나와야 비교가 성립한다 */
static void test_determinism(void)
{
    printf("[5] 재현성\n");
    uint64_t nw[2];

    for (int pass = 0; pass < 2; pass++) {
        ftl_init();
        ftl_set_policy("greedy");
        for (uint32_t lpn = 0; lpn < NUM_LPN; lpn++) {
            make_page(wbuf, lpn, 0);
            ftl_write(lpn, wbuf);
        }
        ftl_reset_stats();
        for (uint32_t i = 0; i < 3 * (NUM_PAGES - NUM_LPN); i++) {
            uint32_t lpn = (i * 7919u) % NUM_LPN;
            make_page(wbuf, lpn, i);
            ftl_write(lpn, wbuf);
        }
        nw[pass] = stat_nand_writes;
    }
    CHECK(nw[0] == nw[1], "같은 입력인데 물리 쓰기가 다르다 (%llu vs %llu)",
          (unsigned long long)nw[0], (unsigned long long)nw[1]);
}

/*
 * wear leveling 검증.
 * 논리 공간의 앞 40%만 계속 덮어쓰고 나머지 60%는 프리컨디셔닝 이후 손대지 않는다.
 * → 정적 데이터가 눌러앉은 블록은 P/E가 0에 머물고 나머지만 닳는다.
 *   WL을 켜면 그 격차가 줄어야 하고, 대신 강제 이동이 발생해야 한다.
 */
static void run_static_workload(int wl_on, uint32_t threshold,
                                uint32_t *gap, double *sd, double *waf,
                                uint64_t *mig, int *bad)
{
    ftl_init();
    ftl_set_policy("greedy");
    ftl_set_wl(wl_on, threshold);

    for (uint32_t lpn = 0; lpn < NUM_LPN; lpn++) {
        gen_of[lpn] = 0;
        make_page(wbuf, lpn, 0);
        ftl_write(lpn, wbuf);
    }
    ftl_reset_stats();

    const uint32_t active = (NUM_LPN * 40) / 100;
    for (uint32_t i = 0; i < 6 * NUM_LPN; i++) {
        uint32_t lpn = (i * 7919u) % active;
        gen_of[lpn]++;
        make_page(wbuf, lpn, gen_of[lpn]);
        ftl_write(lpn, wbuf);
    }

    uint32_t mn, mx; double mean;
    ftl_pe_stats(&mn, &mx, &mean, sd);
    *gap = mx - mn;
    *waf = (double)stat_nand_writes / (double)stat_user_writes;
    *mig = ftl_wl_migrations();

    *bad = ftl_selfcheck();
    for (uint32_t lpn = 0; lpn < NUM_LPN; lpn++) {   /* 정적 영역도 그대로여야 한다 */
        make_page(wbuf, lpn, gen_of[lpn]);
        if (ftl_read(lpn, rbuf) != FTL_OK || memcmp(rbuf, wbuf, PAGE_SIZE) != 0)
            (*bad)++;
    }
}

static void test_wear_leveling(void)
{
    printf("[6] wear leveling\n");

    uint32_t gap_off, gap_on;
    double   sd_off, sd_on, waf_off, waf_on;
    uint64_t mig_off, mig_on;
    int      bad_off, bad_on;

    run_static_workload(0, 3, &gap_off, &sd_off, &waf_off, &mig_off, &bad_off);
    run_static_workload(1, 10, &gap_on,  &sd_on,  &waf_on,  &mig_on,  &bad_on);

    CHECK(mig_off == 0, "WL off인데 강제 이동이 발생했다 (%llu)",
          (unsigned long long)mig_off);
    CHECK(mig_on > 0, "WL on인데 강제 이동이 한 번도 없었다");
    /* 격차(max-min)는 블록 하나가 좌우하는 극값이라 흔들린다.
     * 악화되지 않는 것만 보고, 개선 여부는 표준편차로 판정한다. */
    CHECK(gap_on <= gap_off, "WL이 P/E 격차를 오히려 키웠다 (%u -> %u)", gap_off, gap_on);
    CHECK(sd_on < sd_off, "WL이 P/E 편차를 줄이지 못했다 (%.3f -> %.3f)", sd_off, sd_on);
    CHECK(waf_on > waf_off, "WL이 공짜로 동작했다. 강제 이동은 반드시 WAF 대가를 치른다 "
          "(%.4f -> %.4f)", waf_off, waf_on);
    CHECK(bad_off == 0 && bad_on == 0, "WL 전후 데이터가 깨졌다 (off %d / on %d)",
          bad_off, bad_on);

    printf("      -> off: WAF %.4f 편차 %.2f 격차 %u\n", waf_off, sd_off, gap_off);
    printf("      -> on : WAF %.4f 편차 %.2f 격차 %u (강제 이동 %llu블록)\n",
           waf_on, sd_on, gap_on, (unsigned long long)mig_on);
}

int main(void)
{
    printf("=== FTL 매핑 + GC + WL 검증 ===\n");
    printf("논리 %d page / 물리 %d page / OP %d page\n\n",
           NUM_LPN, NUM_PAGES, NUM_PAGES - NUM_LPN);

    test_map_basic();
    test_out_of_place();
    test_fill();
    test_gc("greedy");
    test_gc("cb");
    test_determinism();
    test_wear_leveling();

    printf("\n결과: %d pass / %d fail\n", g_pass, g_fail);
    if (g_fail) {
        printf("미통과. ftl_sim 수치를 믿지 말 것.\n");
        return 1;
    }
    printf("통과. 매핑이 정확하고 GC가 데이터를 깨뜨리지 않는다.\n");
    return 0;
}
