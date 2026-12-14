#!/bin/bash
# ============================================================
# 整合測試（make itest）：自動啟動 Server，逐項驗證系統行為，結果不對就失敗
#
# 需要先編好：bin/server、bin/server-nolock、bin/client、bin/tools/probe、
#             bin/tools/fake_server、bin/tools/menu_main（make itest 會自動編）
# 可用環境變數：ITEST_PORT（預設 19000）、ITEST_KEEP=1（保留暫存資料夾方便查 log）
# 全部跑完約 1 分鐘（拍賣最短 30 秒、閒置逾時 5 秒、心跳測試要等 7 秒）。
# ============================================================
set -u
cd "$(dirname "$0")/../.." || exit 1

PORT=${ITEST_PORT:-19000}
TMP=$(mktemp -d /tmp/pm_itest.XXXXXX)
DATA=$TMP/market.dat
PROBE="./bin/tools/probe -p $PORT"
CLIENT="./bin/client -p $PORT"
SPID=""
PASS=0
FAIL=0

# ---------- 小工具 ----------
pass() { echo "  [PASS] $1"; PASS=$((PASS + 1)); }
fail() { echo "  [FAIL] $1"; FAIL=$((FAIL + 1)); }
section() { echo ""; echo "=== $1 ==="; }

# expect <描述> <實際值> <期望值>
expect() {
    if [ "$2" = "$3" ]; then pass "$1（$2）"; else fail "$1：得到「$2」，應為「$3」"; fi
}
# expect_true <描述> <條件指令…>
expect_true() {
    local desc=$1; shift
    if "$@"; then pass "$desc"; else fail "$desc"; fi
}
# 從 probe 的輸出取出 KEY=VALUE 的值
val() { grep -m1 "^$1=" | cut -d= -f2-; }
log_has() { grep -q -- "$1" "$SLOG"; }
log_count() { grep -c -- "$1" "$SLOG"; }
workers() { pgrep -P "$SPID" | wc -l; }

start_server() {   # start_server <server 執行檔> <log 檔> [其他參數…]
    local bin=$1; SLOG=$2; shift 2
    "$bin" -p "$PORT" -d "$DATA" "$@" > "$SLOG" 2>&1 &
    SPID=$!
    for _ in $(seq 1 50); do
        if $PROBE trainer0999 login 2>/dev/null | grep -q '^STATUS=OK'; then
            sleep 0.3   # 讓 Master 把起始的 worker 都 fork 完
            return 0
        fi
        sleep 0.1
    done
    echo "Server 啟動失敗，log："; cat "$SLOG"
    exit 1
}

stop_server() {
    if [ -n "$SPID" ] && kill -0 "$SPID" 2>/dev/null; then
        kill -INT "$SPID"
        wait "$SPID"
        STOP_RC=$?
    fi
    SPID=""
}

cleanup() {
    if [ -n "$SPID" ] && kill -0 "$SPID" 2>/dev/null; then
        kill -INT "$SPID"; sleep 1; kill -9 "$SPID" 2>/dev/null
    fi
    [ -n "${FAKE_PID:-}" ] && kill "$FAKE_PID" 2>/dev/null
    if [ "${ITEST_KEEP:-0}" = "1" ]; then
        echo "（暫存資料夾保留在 $TMP）"
    else
        rm -rf "$TMP"
    fi
}
trap cleanup EXIT

if ss -ltn 2>/dev/null | grep -q ":$PORT "; then
    echo "port $PORT 已經被占用，請先關掉占用的程式，或用 ITEST_PORT=其他 port make itest"
    exit 1
fi

echo "整合測試開始（port $PORT，暫存資料夾 $TMP）"

# ============================================================
section "1. 啟動 Server：1 Master + 4 worker、共享記憶體"
start_server ./bin/server "$TMP/server1.log" -w 4 -r
expect "Master 底下的 worker 數" "$(workers)" "4"
expect_true "/dev/shm/pokemon_market 存在" test -e /dev/shm/pokemon_market
expect_true "log 有啟動訊息" log_has "Server 啟動"

# ============================================================
section "2. 拍賣（加分）：建立、出價、退款、不能取消（30 秒後在第 10 段驗證結算）"
A_PID=$($PROBE trainer0900 bag | awk '/^PK /{print $2; exit}')
OUT=$($PROBE trainer0900 auction "$A_PID" 100 30)
expect "trainer0900 建立拍賣" "$(echo "$OUT" | val STATUS)" "OK"
A_LID=$(echo "$OUT" | val LISTING)
A_END=$(( $(date +%s) + 30 ))
expect "拍賣秒數 10（低於 30）被拒絕" "$($PROBE trainer0900 auction "$A_PID" 100 10 | val STATUS)" "BAD_REQUEST"
OUT=$($PROBE trainer0901 bid "$A_LID" 150)
expect "trainer0901 出價 150" "$(echo "$OUT" | val STATUS)/$(echo "$OUT" | val PRICE)" "OK/150"
expect "trainer0901 金幣被凍結 150" "$($PROBE trainer0901 login | val COINS)" "850"
OUT=$($PROBE trainer0902 bid "$A_LID" 120)
expect "出價 120 低於目前最高價" "$(echo "$OUT" | val STATUS)/$(echo "$OUT" | val PRICE)" "BID_TOO_LOW/150"
expect "trainer0902 出價 200" "$($PROBE trainer0902 bid "$A_LID" 200 | val STATUS)" "OK"
expect "trainer0901 被超過，金幣退回" "$($PROBE trainer0901 login | val COINS)" "1000"
expect "賣家不能對自己的拍賣出價" "$($PROBE trainer0900 bid "$A_LID" 300 | val STATUS)" "BUY_OWN"
expect "有人出價後賣家不能取消" "$($PROBE trainer0900 cancel "$A_LID" | val STATUS)" "ALREADY_SOLD"
expect "拍賣品不能用 BUY 直接買" "$($PROBE trainer0903 buy "$A_LID" | val STATUS)" "NOT_FOUND"
expect "凍結中的金幣也算進總量" "$($PROBE trainer0999 stats | val TOTAL_COINS)" "1000000"
B_PID=$($PROBE trainer0903 bag | awk '/^PK /{print $2; exit}')
B_LID=$($PROBE trainer0903 auction "$B_PID" 50 30 | val LISTING)
expect_true "trainer0903 建立一個沒人出價的拍賣（會流標）" test -n "$B_LID"

# ============================================================
section "3. 一般交易：上架 → 購買 → 金幣與寶可夢轉移"
P=$($PROBE trainer0501 bag | awk '/^PK /{print $2; exit}')
OUT=$($PROBE trainer0501 sell "$P" 300)
expect "trainer0501 以 300 金幣上架寶可夢 #$P" "$(echo "$OUT" | val STATUS)" "OK"
L=$(echo "$OUT" | val LISTING)
expect_true "trainer0502 在市場上看得到商品 #$L" sh -c "$PROBE trainer0502 market | grep -q '^LS $L $P 501 300 '"
OUT=$($PROBE trainer0502 buy "$L")
expect "trainer0502 下訂成功，剩 700 金幣" "$(echo "$OUT" | val STATUS)/$(echo "$OUT" | val COINS_LEFT)" "OK/700"
expect "trainer0501 收到 300 金幣" "$($PROBE trainer0501 login | val COINS)" "1300"
expect_true "寶可夢 #$P 換到 trainer0502 的背包" sh -c "$PROBE trainer0502 bag | grep -q '^PK $P '"
expect_true "trainer0501 的背包沒有 #$P 了" sh -c "! $PROBE trainer0501 bag | grep -q '^PK $P '"
expect_true "交易紀錄有這筆" sh -c "$PROBE trainer0501 history | grep -q '^TR $L $P 501 502 300'"

# ============================================================
section "4. 錯誤處理：每個狀態碼"
Q=$($PROBE trainer0501 bag | awk '/^PK /{print $2; exit}')
L2=$($PROBE trainer0501 sell "$Q" 99999 | val LISTING)
expect "密碼錯誤 → AUTH_FAILED" "$($PROBE -P wrong trainer0501 login | val STATUS)" "AUTH_FAILED"
expect "不存在的帳號 → AUTH_FAILED" "$($PROBE nobody login | val STATUS)" "AUTH_FAILED"
expect "沒登入就查背包 → NOT_LOGGED_IN" "$($PROBE - bag | val STATUS)" "NOT_LOGGED_IN"
expect "買自己的商品 → BUY_OWN" "$($PROBE trainer0501 buy "$L2" | val STATUS)" "BUY_OWN"
expect "金幣不足（99999）→ NO_MONEY" "$($PROBE trainer0503 buy "$L2" | val STATUS)" "NO_MONEY"
expect "買已售出的商品 → ALREADY_SOLD" "$($PROBE trainer0503 buy "$L" | val STATUS)" "ALREADY_SOLD"
expect "上架別人的寶可夢 → NOT_OWNER" "$($PROBE trainer0503 sell "$P" 10 | val STATUS)" "NOT_OWNER"
expect "同一隻再上架一次 → ALREADY_LISTED" "$($PROBE trainer0501 sell "$Q" 5 | val STATUS)" "ALREADY_LISTED"
expect "不存在的商品 → NOT_FOUND" "$($PROBE trainer0503 buy 4000 | val STATUS)" "NOT_FOUND"
expect "下架別人的商品 → NOT_OWNER" "$($PROBE trainer0503 cancel "$L2" | val STATUS)" "NOT_OWNER"
expect "價格 0 → BAD_REQUEST" "$($PROBE trainer0503 sell 1509 0 | val STATUS)" "BAD_REQUEST"
expect "賣家下架自己的商品" "$($PROBE trainer0501 cancel "$L2" | val STATUS)" "OK"
expect "下架後不能再買 → ALREADY_SOLD" "$($PROBE trainer0503 buy "$L2" | val STATUS)" "ALREADY_SOLD"

# ============================================================
section "5. XOR 加密（加分）：線路上不是明文，回應能解密"
OUT=$($PROBE trainer0501 xor)
expect "請求的 Body 看不到帳號密碼明文" "$(echo "$OUT" | val REQ_PLAINTEXT_VISIBLE)" "0"
expect "回應 flags 有加密旗標" "$(echo "$OUT" | val RESP_FLAGS)" "1"
expect "回應 CRC32 正確" "$(echo "$OUT" | val RESP_CRC_OK)" "1"
expect "解密後是正確的 login_resp（user_id）" "$(echo "$OUT" | val DECRYPTED_USER_ID)" "501"
expect "解密後是正確的 login_resp（金幣）" "$(echo "$OUT" | val DECRYPTED_COINS)" "1300"
expect "不加密的封包 Server 也接受" "$($PROBE --plain trainer0501 login | val STATUS)" "OK"

# ============================================================
section "6. CRC 檢查：--corrupt 故意改壞一個 byte"
$CLIENT --corrupt > "$TMP/corrupt.txt" 2>&1
expect "client --corrupt 回傳 0（被拒絕）" "$?" "0"
expect_true "Client 收到 BAD_REQUEST" grep -q "status 1（請求格式錯誤）" "$TMP/corrupt.txt"
expect_true "Server log：checksum 不符" log_has "checksum 不符"
expect_true "Server log：回 BAD_REQUEST 並關閉連線" log_has "回 BAD_REQUEST 並關閉連線"

# ============================================================
section "7. 逾時處理：連上後不送資料，5 秒後被關閉"
OUT=$($PROBE - idle)
SEC=$(echo "$OUT" | val CLOSED_AFTER)
expect "Server 主動關閉連線" "$(echo "$OUT" | val STATUS)" "CLOSED"
expect_true "大約 5 秒（實際 $SEC 秒）" awk -v s="$SEC" 'BEGIN { exit !(s >= 4.5 && s <= 6.5) }'
expect_true "Server log：閒置逾時" log_has "逾時關閉連線"

# ============================================================
section "8. 搶購戰：100 人同時搶 1 隻傳說寶可夢"
$CLIENT --rush 100 > "$TMP/rush.txt" 2>&1
expect "client --rush 100 回傳 0" "$?" "0"
expect_true "只有 1 人成功" grep -qE '^成功購買 +1 人' "$TMP/rush.txt"
expect_true "99 人 ALREADY_SOLD" grep -qE '^ALREADY_SOLD +99 人' "$TMP/rush.txt"
expect "重複成交 0" "$($PROBE trainer0999 stats | val DOUBLE_SOLD)" "0"

# ============================================================
section "9. 混合壓力測試 -t 100 -n 50，worker 池會長大"
( while kill -0 "$SPID" 2>/dev/null; do pgrep -P "$SPID" | wc -l; sleep 0.05; done ) > "$TMP/pool.txt" &
MON=$!
$CLIENT -t 100 -n 50 > "$TMP/stress.txt" 2>&1
expect "client -t 100 -n 50 回傳 0" "$?" "0"
sleep 0.5
kill "$MON" 2>/dev/null
MAXPOOL=$(sort -n "$TMP/pool.txt" | tail -1)
expect_true "100 條連線全部登入成功" grep -q "登入成功 100/100" "$TMP/stress.txt"
expect_true "沒有任何錯誤" grep -qE "錯誤 0（其中網路錯誤 0）" "$TMP/stress.txt"
expect_true "金幣總量 1,000,000" grep -qE "^金幣總量 +1,000,000 +✔" "$TMP/stress.txt"
expect_true "寶可夢總數 3,000" grep -qE "^寶可夢總數 +3,000 +✔" "$TMP/stress.txt"
expect_true "重複成交 0" grep -qE "^重複成交 +0 +✔" "$TMP/stress.txt"
expect_true "有延遲與吞吐量統計" grep -q "^吞吐量" "$TMP/stress.txt"
expect_true "worker 池長到 100 個以上（最多 $MAXPOOL 個）" test "$MAXPOOL" -ge 100
expect_true "有 100 個以上的 worker 槽位處理過請求" sh -c "test \$($PROBE trainer0999 stats | grep '^SLOTS_WITH_REQUESTS=' | cut -d= -f2) -ge 100"
expect_true "Server log：worker 池擴充" log_has "worker 池擴充"
sleep 2
expect_true "壓測結束後池子縮回 4 個（現在 $(workers) 個）" test "$(workers)" -eq 4
expect_true "Server log：worker 池縮小" log_has "worker 池縮小"

# ============================================================
section "10. 拍賣到期結算（得標與流標）"
NOW=$(date +%s)
if [ "$NOW" -le "$A_END" ]; then
    echo "  （等拍賣結束，還要 $((A_END - NOW + 1)) 秒）"
    sleep $((A_END - NOW + 1))
fi
expect_true "得標者 trainer0902 拿到寶可夢 #$A_PID" sh -c "$PROBE trainer0902 bag | grep -q '^PK $A_PID '"
expect "賣家 trainer0900 收到 200 金幣" "$($PROBE trainer0900 login | val COINS)" "1200"
expect "trainer0902 付出 200 金幣" "$($PROBE trainer0902 login | val COINS)" "800"
expect "trainer0901 沒得標，金幣全數退回" "$($PROBE trainer0901 login | val COINS)" "1000"
expect_true "流標：寶可夢 #$B_PID 留在 trainer0903、不再上架" sh -c "$PROBE trainer0903 bag | grep -q '^PK $B_PID [0-9]* [0-9]* [0-9]* 0 '"
expect_true "Server log：拍賣結標" log_has "拍賣 #$A_LID 結標"
expect_true "Server log：拍賣流標" log_has "拍賣 #$B_LID 流標"
expect "結算後金幣總量仍是 1,000,000" "$($PROBE trainer0999 stats | val TOTAL_COINS)" "1000000"

# ============================================================
section "11. worker 自動重生（加分）：kill -9 一個 worker"
VICTIM=$(pgrep -P "$SPID" | head -1)
kill -9 "$VICTIM"
sleep 0.5
expect "補上之後仍是 4 個 worker" "$(workers)" "4"
expect_true "被殺的 pid $VICTIM 已不在" sh -c "! pgrep -P $SPID | grep -qx $VICTIM"
expect_true "Server log：被訊號 9 終止" log_has "被訊號 9"
expect_true "Server log：自動重生" log_has "worker 自動重生"
expect "服務照常" "$($PROBE trainer0501 login | val STATUS)" "OK"

# ============================================================
section "12. 優雅關閉：SIGINT → worker 依序結束、存檔、刪除共享記憶體"
SNAP_BAG=$($PROBE trainer0502 bag)
SNAP_TRADES=$($PROBE trainer0999 stats | val TRADES)
OLD_WORKERS=$(pgrep -P "$SPID" | tr '\n' ' ')
stop_server
expect "Server 結束碼" "$STOP_RC" "0"
expect_true "所有 worker 都結束了" sh -c "for p in $OLD_WORKERS; do kill -0 \$p 2>/dev/null && exit 1; done; exit 0"
expect_true "/dev/shm/pokemon_market 已刪除" test ! -e /dev/shm/pokemon_market
expect_true "存檔存在" test -s "$DATA"
expect_true "Server log：worker 已結束" log_has "已結束，還剩 0 個"
expect_true "Server log：刪除共享記憶體" log_has "已刪除共享記憶體"

# ============================================================
section "13. 存檔與讀檔（加分）：重開 Server 資料還在"
start_server ./bin/server "$TMP/server2.log" -w 4
expect_true "Server log：讀取存檔" log_has "讀取存檔"
expect "trainer0502 的背包和關機前一樣" "$($PROBE trainer0502 bag | md5sum)" "$(echo "$SNAP_BAG" | md5sum)"
expect "trainer0501 金幣還是 1300" "$($PROBE trainer0501 login | val COINS)" "1300"
expect "成交筆數和關機前一樣" "$($PROBE trainer0999 stats | val TRADES)" "$SNAP_TRADES"
expect "金幣總量 1,000,000" "$($PROBE trainer0999 stats | val TOTAL_COINS)" "1000000"

# ============================================================
section "14. 心跳與自動重連（加分）：選單閒置 7 秒不會被踢；Server 重開後自動重連"
mkfifo "$TMP/menu_in"
$CLIENT < "$TMP/menu_in" > "$TMP/menu_out.txt" 2>&1 &
MPID=$!
exec 7> "$TMP/menu_in"
printf 'trainer0501\npokemon\n' >&7
sleep 1
T_BEFORE=$(log_count "逾時關閉連線")
sleep 7                       # 超過 Server 的 5 秒閒置逾時
printf '1\n' >&7              # 查背包
sleep 0.5
expect "閒置 7 秒期間 Server 沒有逾時踢人" "$(log_count "逾時關閉連線")" "$T_BEFORE"
expect_true "閒置後查背包正常" grep -q "=== 我的背包 ===" "$TMP/menu_out.txt"
expect_true "還沒有發生斷線" sh -c "! grep -q '連線中斷' '$TMP/menu_out.txt'"
stop_server
start_server ./bin/server "$TMP/server3.log" -w 4
sleep 4                       # 心跳 2 秒一次，重連每秒試一次
printf '1\n0\n' >&7           # 再查一次背包，然後登出
exec 7>&-
wait "$MPID"
expect "選單正常結束" "$?" "0"
expect_true "選單偵測到斷線" grep -q "與伺服器的連線中斷" "$TMP/menu_out.txt"
expect_true "選單自動重新連線並重新登入" grep -q "已重新連線並重新登入 trainer0501" "$TMP/menu_out.txt"
expect "重連後又查到背包（共 2 次）" "$(grep -c '=== 我的背包 ===' "$TMP/menu_out.txt")" "2"
expect_true "最後正常登出" grep -q "已登出" "$TMP/menu_out.txt"

printf 'trainer0001\nx\ntrainer0001\ny\ntrainer0001\nz\n' | $CLIENT > "$TMP/menu_fail.txt" 2>&1
expect "密碼錯 3 次，選單結束碼 1" "$?" "1"
expect_true "顯示「登入失敗太多次」" grep -q "登入失敗太多次" "$TMP/menu_fail.txt"
stop_server

# ============================================================
section "15. 不加鎖對照版（加分）：同一隻寶可夢被賣好幾次"
DATA=$TMP/nolock.dat
start_server ./bin/server-nolock "$TMP/server_nolock.log" -w 4 -r
expect_true "Server log：不加鎖警告" log_has "不加鎖"
$CLIENT --rush 100 > "$TMP/rush_nolock.txt" 2>&1
expect "client --rush 回傳失敗（偵測到資料不一致）" "$?" "1"
WIN=$(grep -E '^成功購買' "$TMP/rush_nolock.txt" | grep -oE '[0-9]+' | head -1)
DBL=$($PROBE trainer0999 stats | val DOUBLE_SOLD)
expect_true "不只 1 人買到（$WIN 人）" test "${WIN:-0}" -gt 1
expect_true "STATS 重複成交 > 0（$DBL）" test "${DBL:-0}" -gt 0
stop_server

# ============================================================
section "16. 假伺服器＋選單測試程式（A 的測試工具）"
./bin/tools/fake_server $((PORT + 1)) > "$TMP/fake.log" 2>&1 &
FAKE_PID=$!
sleep 0.3
printf 'trainer0042\npokemon\n1\n2\n0\n\n5\n15\n5\n12\n0\n' | ./bin/tools/menu_main 127.0.0.1 $((PORT + 1)) > "$TMP/fake_menu.txt" 2>&1
expect "選單正常結束" "$?" "0"
expect_true "背包表格出現皮卡丘" grep -q "皮卡丘" "$TMP/fake_menu.txt"
expect_true "金幣不足的錯誤訊息" grep -q "失敗：金幣不足" "$TMP/fake_menu.txt"
expect_true "購買成功訊息" grep -q "購買成功" "$TMP/fake_menu.txt"
kill "$FAKE_PID" 2>/dev/null; FAKE_PID=""

# ============================================================
echo ""
echo "============================================"
echo "整合測試結果：通過 $PASS 項、失敗 $FAIL 項"
echo "============================================"
if [ "$FAIL" -ne 0 ]; then
    ITEST_KEEP=1
    exit 1
fi
exit 0
