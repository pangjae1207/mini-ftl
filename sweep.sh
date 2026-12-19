#!/bin/bash
# 민감도 확인용 스윕. 두 가지를 본다.
#   1) GC 정책 차이가 OP/편중도에 따라 어떻게 움직이는가
#   2) wear leveling 임계값을 조일수록 수명과 성능이 어떻게 맞바꿔지는가
set -e

field() { echo "$1" | awk -v pat="$2" '$0 ~ pat {print $'"$3"'; exit}'; }

sweep_policy() {
  echo "=== 1) GC 정책 x OP x 편중도 (WL off) ==="
  printf "%5s %9s %10s %10s %9s %10s %10s\n" \
    "OP" "hotwrite" "WAF(gr)" "WAF(cb)" "WAF차이" "PEsd(gr)" "PEsd(cb)"
  for op in 10 20 30; do
    for hw in 50 80 95; do
      make clean >/dev/null
      make ftl_sim CFLAGS="-std=c11 -Wall -Wextra -O2 -DOP_PERCENT=$op" >/dev/null 2>&1
      out=$(./ftl_sim --quiet --hot-write-pct "$hw")
      gw=$(echo "$out" | awk '/^greedy /{print $3; exit}')
      gs=$(echo "$out" | awk '/^greedy /{print $7; exit}')
      cw=$(echo "$out" | awk '/^cost-benefit /{print $3; exit}')
      cs=$(echo "$out" | awk '/^cost-benefit /{print $7; exit}')
      printf "%4s%% %8s%% %10s %10s %9s %10s %10s\n" "$op" "$hw" "$gw" "$cw" \
        "$(awk -v a="$gw" -v b="$cw" 'BEGIN{printf "%+.2f%%",(b-a)/a*100}')" "$gs" "$cs"
    done
  done
}

sweep_wl() {
  echo
  echo "=== 2) wear leveling 임계값 (greedy, 정적 데이터 40%) ==="
  echo "    임계값을 조일수록 P/E는 고르게, WAF는 나쁘게 간다. 이게 트레이드오프다."
  make clean >/dev/null
  make ftl_sim >/dev/null 2>&1
  printf "%10s %10s %10s %10s %10s\n" "임계값" "WAF" "P/E편차" "P/E격차" "WL복사"
  base=$(./ftl_sim --quiet --policy greedy --wl off --static-pct 40)
  printf "%10s %10s %10s %10s %10s\n" "off" \
    "$(echo "$base" | awk '/^greedy /{print $3}')" \
    "$(echo "$base" | awk '/^greedy /{print $7}')" \
    "$(echo "$base" | awk '/^greedy /{print $8}')" "0"
  for th in 40 20 10 5 2; do
    out=$(./ftl_sim --quiet --policy greedy --wl on --wl-threshold "$th" --static-pct 40)
    printf "%10s %10s %10s %10s %10s\n" "$th" \
      "$(echo "$out" | awk '/^greedy /{print $3}')" \
      "$(echo "$out" | awk '/^greedy /{print $7}')" \
      "$(echo "$out" | awk '/^greedy /{print $8}')" \
      "$(echo "$out" | awk '/^greedy /{print $5}')"
  done
}

sweep_policy
sweep_wl
