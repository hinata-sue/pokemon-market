#!/bin/bash
# ============================================================
# 不同 worker 數的吞吐量比較（D 的加分項；make bench）
#
# 用法：bash tests/demo/bench_workers.sh [輸出資料夾]
#   每種設定都重新啟動 Server（-r 全新資料），跑 BENCH_ROUNDS 次壓力測試取中位數。
#   「固定 N 個」＝ -w N -m N（池子大小固定）；「動態」＝ -w 4 -m 128（看負載自動長大）。
# 輸出：11f_吞吐量比較.txt（表格）、.csv（給簡報畫圖）、.svg（長條圖）
# 可用環境變數：BENCH_PORT（預設 19200）、BENCH_THREADS（100）、BENCH_REQS（100）、BENCH_ROUNDS（3）
# 注意：worker 很少時（例如固定 1 個）100 條連線要排隊，每個 thread 的請求數太多會讓排在後面的
#       連線等超過 Client 的 5 秒逾時，所以預設每個 thread 100 個請求。
# ============================================================
set -u
cd "$(dirname "$0")/../.." || exit 1

OUT=${1:-data/demo}
PORT=${BENCH_PORT:-19200}
THREADS=${BENCH_THREADS:-100}
REQS=${BENCH_REQS:-100}
ROUNDS=${BENCH_ROUNDS:-3}
mkdir -p "$OUT"
TMP=$(mktemp -d /tmp/pm_bench.XXXXXX)
trap 'rm -rf "$TMP"' EXIT

TXT="$OUT/11f_吞吐量比較.txt"
CSV="$OUT/11f_吞吐量比較.csv"
SVG="$OUT/11f_吞吐量比較.svg"

if ss -ltn 2>/dev/null | grep -q ":$PORT "; then
    echo "port $PORT 已經被占用，請用 BENCH_PORT=其他 port"
    exit 1
fi

# 跑一種設定：run_config <名稱> <server 參數…>，結果寫一行到 CSV
run_config() {
    local label=$1; shift
    local results=()
    for r in $(seq 1 "$ROUNDS"); do
        ./bin/server -p "$PORT" -d "$TMP/bench.dat" -r "$@" > "$TMP/server.log" 2>&1 &
        local spid=$!
        sleep 0.5
        ./bin/client -p "$PORT" -t "$THREADS" -n "$REQS" > "$TMP/client.txt" 2>&1
        local rc=$?
        kill -INT "$spid"; wait "$spid"
        local tps avg p99
        tps=$(grep '^吞吐量' "$TMP/client.txt" | grep -oE '[0-9,]+' | head -1 | tr -d ,)
        avg=$(grep '^平均延遲' "$TMP/client.txt" | awk '{print $2}')
        p99=$(grep '^p99' "$TMP/client.txt" | awk '{print $2}')
        echo "  $label 第 $r 次：吞吐量 ${tps:-?} 請求/秒、平均 ${avg:-?} ms、p99 ${p99:-?} ms（client 結束碼 $rc）"
        results+=("${tps:-0} ${avg:-0} ${p99:-0}")
    done
    # 依吞吐量排序取中位數那一次
    local mid
    mid=$(printf '%s\n' "${results[@]}" | sort -n | sed -n "$(( (ROUNDS + 1) / 2 ))p")
    set -- $mid
    echo "$label,$1,$2,$3" >> "$CSV"
}

{
echo "=== 不同 worker 數的吞吐量比較 ==="
echo "每種設定：重新啟動 Server，跑 $ROUNDS 次 ./bin/client -t $THREADS -n $REQS，取吞吐量的中位數"
echo "CPU 核心數：$(nproc)"
echo ""
} > "$TXT"
echo "設定,吞吐量(請求/秒),平均延遲(ms),p99延遲(ms)" > "$CSV"

for N in 1 2 4 8 16 32 64 128; do
    run_config "固定 $N 個" -w "$N" -m "$N" | tee -a "$TXT"
done
run_config "動態 4→128" -w 4 -m 128 | tee -a "$TXT"

{
echo ""
printf '%-14s %16s %14s %14s\n' "設定" "吞吐量(請求/秒)" "平均延遲(ms)" "p99(ms)"
tail -n +2 "$CSV" | while IFS=, read -r label tps avg p99; do
    printf '%-14s %16s %14s %14s\n' "$label" "$tps" "$avg" "$p99"
done
echo ""
echo "看圖重點（數字由這次的結果自動填入）："
tail -n +2 "$CSV" | awk -F, -v cores="$(nproc)" '
    { tps[NR] = $2 + 0; name[NR] = $1; if ($2 + 0 > best) { best = $2 + 0; bi = NR } }
    END {
        printf "  1. 只有 1 個 worker 時，100 條連線只能排隊一條一條服務：%d 請求/秒（最低）。\n", tps[1]
        printf "  2. worker 增加，多條連線能同時在不同 CPU 核心上處理；最高的是「%s」：%d 請求/秒（這台電腦有 %d 個核心）。\n", name[bi], best, cores
        printf "  3. worker 比核心多很多時，行程要輪流使用 CPU（context switch），而且 Client 的 100 個 thread 也在同一台電腦搶 CPU，\n"
        printf "     吞吐量會持平或略降、p99 延遲變高。\n"
        printf "  4. 動態池（%s）：%d 請求/秒。它的目的不是最快，而是讓 100 條連線「同時」被服務（不用排隊等別人做完），\n", name[NR], tps[NR]
        printf "     沒有負載時又縮回 4 個行程，不浪費資源。\n"
    }'
} >> "$TXT"

# ---------- 用 awk 畫一張 SVG 長條圖（單一數列：一種顏色、不需要圖例、每條標數值） ----------
tail -n +2 "$CSV" | awk -F, -v threads="$THREADS" -v reqs="$REQS" -v rounds="$ROUNDS" '
function commas(n,   s, out) {
    s = sprintf("%d", n); out = ""
    while (length(s) > 3) { out = "," substr(s, length(s) - 2) out; s = substr(s, 1, length(s) - 3) }
    return s out
}
{ label[NR] = $1; tps[NR] = $2 + 0; if ($2 + 0 > max) max = $2 + 0; n = NR }
END {
    # 刻度：大約分 4 格，每格取 1、2、2.5、5 乘上 10 的次方，座標軸最大值剛好蓋過最長的長條
    raw = max / 4; if (raw < 1) raw = 1
    mag = 10 ^ int(log(raw) / log(10))
    norm = raw / mag
    if (norm <= 1) step = mag; else if (norm <= 2) step = 2 * mag; else if (norm <= 2.5) step = 2.5 * mag; else if (norm <= 5) step = 5 * mag; else step = 10 * mag
    top = step * int(max / step); if (top < max) top += step
    left = 130; plotw = 500; barh = 24; gap = 12; y0 = 78
    width = left + plotw + 120; height = y0 + n * (barh + gap) + 40
    printf "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"%d\" height=\"%d\" viewBox=\"0 0 %d %d\" font-family=\"Noto Sans CJK TC, Microsoft JhengHei, PingFang TC, sans-serif\">\n", width, height, width, height
    printf "<rect width=\"100%%\" height=\"100%%\" fill=\"#ffffff\"/>\n"
    printf "<text x=\"20\" y=\"32\" font-size=\"20\" font-weight=\"700\" fill=\"#191919\">不同 worker 數的吞吐量（請求/秒，越長越好）</text>\n"
    printf "<text x=\"20\" y=\"56\" font-size=\"13\" fill=\"#666666\">%d 個 thread × 每個 %d 個請求；每種設定跑 %d 次取中位數</text>\n", threads, reqs, rounds
    # 格線與刻度（淡灰色，不搶資料的焦點）
    for (v = 0; v <= top; v += step) {
        x = left + v / top * plotw
        printf "<line x1=\"%.1f\" y1=\"%d\" x2=\"%.1f\" y2=\"%d\" stroke=\"#e5e5e5\" stroke-width=\"1\"/>\n", x, y0 - 6, x, y0 + n * (barh + gap) - gap + 6
        printf "<text x=\"%.1f\" y=\"%d\" font-size=\"11\" fill=\"#666666\" text-anchor=\"middle\">%s</text>\n", x, y0 + n * (barh + gap) + 14, commas(v)
    }
    for (i = 1; i <= n; i++) {
        y = y0 + (i - 1) * (barh + gap)
        w = tps[i] / top * plotw; if (w < 5) w = 5
        printf "<text x=\"%d\" y=\"%.1f\" font-size=\"13\" fill=\"#191919\" text-anchor=\"end\">%s</text>\n", left - 10, y + barh / 2 + 4.5, label[i]
        # 長條：從基準線出發，只有資料端是 4px 圓角
        printf "<path d=\"M%d,%d h%.1f a4,4 0 0 1 4,4 v%d a4,4 0 0 1 -4,4 h%.1f z\" fill=\"#257de0\"><title>%s：%s 請求/秒</title></path>\n", left, y, w - 4, barh - 8, -(w - 4), label[i], commas(tps[i])
        printf "<text x=\"%.1f\" y=\"%.1f\" font-size=\"12\" fill=\"#191919\">%s</text>\n", left + w + 6, y + barh / 2 + 4, commas(tps[i])
    }
    printf "<line x1=\"%d\" y1=\"%d\" x2=\"%d\" y2=\"%d\" stroke=\"#999999\" stroke-width=\"1\"/>\n", left, y0 - 6, left, y0 + n * (barh + gap) - gap + 6
    printf "</svg>\n"
}' > "$SVG"

cat "$TXT" | tail -n 16
echo "輸出：$TXT、$CSV、$SVG"
