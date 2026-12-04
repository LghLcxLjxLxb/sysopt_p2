#!/usr/bin/env bash
set -Eeuo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
CONFIG="${XOBO_PIPELINE_CONFIG:-$ROOT/config/postgres_readonly.json}"
MODE="${1:-collect}"
STAMP="$(date +%Y%m%d_%H%M%S)"
OUT="$ROOT/results/postgres/automated_${STAMP}"
DATA_DIR="$ROOT/xobo_data/postgres/readonly"
TRACER="$ROOT/build/bin/Tracer"

die() { echo "ERROR: $*" >&2; exit 1; }
[[ -x "$TRACER" ]] || die "找不到 Tracer: $TRACER"
[[ -f "$CONFIG" ]] || die "配置不存在: $CONFIG"
python3 -m json.tool "$CONFIG" >/dev/null || die "JSON 配置格式错误"
mkdir -p "$OUT"

PG_CTL="/home/jxli/postgresql-17.10-install/bin/pg_ctl"
[[ -x "$PG_CTL" ]] || die "找不到 pg_ctl: $PG_CTL"
if "$PG_CTL" -D "$DATA_DIR/database" status >/dev/null 2>&1; then
  echo "停止遗留 PostgreSQL 进程"
  "$PG_CTL" -D "$DATA_DIR/database" -m fast -w stop || true
fi

case "$MODE" in
  collect)
    echo "阶段 1：不使用 BOLT reuse，重新采集 profile 并生成 BOLT 文件"
    env -u XOBO_REUSE_BOLT -u XOBO_ICALL_TOPK \
      XOBO_CONFIG="$CONFIG" "$TRACER" 2>&1 | tee "$OUT/tracer_collect.log"
    ;;
  0|1000)
    echo "阶段 2：复用阶段 1 结果，运行 TopK=$MODE 测试"
    env XOBO_CONFIG="$CONFIG" XOBO_REUSE_BOLT=1 XOBO_ICALL_TOPK="$MODE" \
      "$TRACER" 2>&1 | tee "$OUT/tracer_topk${MODE}.log"
    ;;
  *)
    die "用法: $0 collect | 0 | 1000"
    ;;
esac

echo "检查生成文件"
for f in perf.data lbr_icall_perf.data perf_script_sites.txt \
         lbr_indirect_call_site_targets.txt server.bolted \
         bolted_functions.bin bolted_func_map.bin \
         indirect_call_trampoline_map.bin; do
  if [[ -e "$DATA_DIR/$f" ]]; then
    stat -c '%y %s %n' "$DATA_DIR/$f" | tee -a "$OUT/artifacts.stat"
  else
    echo "MISSING $DATA_DIR/$f" | tee -a "$OUT/artifacts.stat"
  fi
done

wc -l "$DATA_DIR/perf_script_sites.txt" \
      "$DATA_DIR/lbr_indirect_call_site_targets.txt" \
      2>/dev/null | tee "$OUT/profile_counts.txt" || true

echo "完成: $OUT"
