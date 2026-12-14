#!/bin/bash
# ============================================================
# Demo 劇本自動實跑（HANDOFF 4.8 的 11 步；make demo DEMO_OUT=資料夾）
#
# 用法：bash tests/demo/run_demo.sh [輸出資料夾]
#   每一步的終端機輸出存成一個文字檔（給簡報截圖、或現場出狀況時備用）。
#   選單是用 FIFO（具名管線）自動輸入的；選單發現輸入不是鍵盤時會把輸入內容印出來，紀錄看起來和手動操作一樣。
#   會用到 port 9000（可用 DEMO_PORT 改）和 data/ 資料夾；第 7 步會 make clean 重編不加鎖版，最後再編回一般版。
#   全部約 3 分鐘（拍賣要等 30 秒、吞吐量比較要跑 27 次壓測）。
#
# 為什麼甲是 trainer0042：srand(42) 產生的資料裡 trainer0001 沒有皮卡丘、trainer0000 沒有超夢，
# trainer0042 剛好有皮卡丘（#126）和超夢 Lv.50（#128），所以第 3、5 步都用他。
# ============================================================
set -u
cd "$(dirname "$0")/../.." || exit 1
# 從 make demo 執行時，make 會設定這些環境變數，裡面的 make 指令就會多印 "Entering directory"；清掉讓紀錄和手打的一樣
unset MAKEFLAGS MAKELEVEL MFLAGS

OUT=${1:-data/demo}
PORT=${DEMO_PORT:-9000}
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)
TMP=$(mktemp -d /tmp/pm_demo.XXXXXX)
PFLAG=""
if [ "$PORT" != "9000" ]; then PFLAG="-p $PORT"; fi
CL="./bin/client${PFLAG:+ $PFLAG}"           # 紀錄裡顯示的指令（port 是預設 9000 時就不加 -p）
PROBE="./bin/tools/probe${PFLAG:+ $PFLAG}"
SPID=""
SLOG=""
F=""

# ---------- 小工具 ----------
new_file() { F="$OUT/$1"; : > "$F"; echo "  → $1"; }
note() { echo "# $*" >> "$F"; }
blank() { echo "" >> "$F"; }
cmd() { echo "\$ $*" >> "$F"; bash -c "$*" >> "$F" 2>&1; }            # 執行並記錄（指令＋輸出）
show_cmd() { echo "\$ $*" >> "$F"; }                                   # 只記錄指令

server_start() {   # server_start <log 檔> <server 參數…>
    SLOG=$1; shift
    show_cmd "./bin/server $*${PFLAG:+ $PFLAG}"
    # 實際執行的參數和紀錄上顯示的一樣（port 9000 時不加 -p），ps 看到的指令才對得起來
    ./bin/server "$@" $PFLAG > "$SLOG" 2>&1 &
    SPID=$!
    for _ in $(seq 1 50); do
        if ./bin/tools/probe -p "$PORT" trainer0999 login 2>/dev/null | grep -q '^STATUS=OK'; then
            sleep 0.3
            return 0
        fi
        sleep 0.1
    done
    echo "Server 啟動失敗："; cat "$SLOG"; exit 1
}
server_stop() { kill -INT "$SPID"; wait "$SPID"; SPID=""; }
mark() { MARK=$(wc -l < "$SLOG"); }
server_slice() { tail -n +$((MARK + 1)) "$SLOG"; }   # 從 mark 之後 Server 印出的 log

# 選單：menu_open <名稱> <輸出檔>；type_in <名稱> <一行一行的輸入…>；menu_close <名稱>
menu_open() {
    local name=$1 out=$2
    mkfifo "$TMP/$name.fifo"
    echo "\$ $CL" >> "$out"
    $CL < "$TMP/$name.fifo" >> "$out" 2>&1 &
    eval "PID_$name=\$!"
    eval "exec {FD_$name}>\"\$TMP/\$name.fifo\""
}
type_in() {
    local name=$1; shift
    local fdvar="FD_$name"
    for line in "$@"; do
        printf '%s\n' "$line" >&"${!fdvar}"
        sleep 0.3
    done
}
menu_close() {
    local name=$1
    local fdvar="FD_$name" pidvar="PID_$name"
    eval "exec ${!fdvar}>&-"
    wait "${!pidvar}"
    rm -f "$TMP/$name.fifo"
}
last_listing() { grep -oE '商品編號 #[0-9]+' "$1" | tail -1 | grep -oE '[0-9]+'; }

cleanup() {
    if [ -n "$SPID" ] && kill -0 "$SPID" 2>/dev/null; then kill -INT "$SPID"; wait "$SPID"; fi
    rm -rf "$TMP"
}
trap cleanup EXIT

if ss -ltn 2>/dev/null | grep -q ":$PORT "; then
    echo "port $PORT 已經被占用（是不是有 Server 在跑？），請先關掉"
    exit 1
fi

echo "Demo 輸出資料夾：$OUT"

# ============================================================
echo "第 1 步：編譯"
new_file "01_編譯.txt"
note "第 1 步：編譯（對應要求 #8 函式庫、#16 Makefile）"
cmd "make clean"
cmd "make"
cmd "ls -l lib/"
cmd "ar t lib/libcommon.a"
cmd "ls -l bin/"
make tools > /dev/null 2>&1
new_file "01b_單元測試.txt"
note "單元測試：libcommon 的 6 支測試"
cmd "make test"

# ============================================================
echo "第 2 步：啟動 Server"
new_file "02_啟動Server.txt"
note "第 2 步：啟動 Server（對應要求 #4 多行程、#5 IPC）"
note "終端機 1：-w 4＝一開始 fork 4 個 worker；-r＝不讀舊存檔，從 srand(42) 的初始資料開始"
server_start "$TMP/server1.log" -w 4 -r
cat "$SLOG" >> "$F"
blank
note "終端機 2：1 個 Master＋4 個 worker（行程樹），以及共享記憶體"
cmd "ps -ef --forest | grep -E '[b]in/server'"
cmd "ls -l /dev/shm"

# ============================================================
echo "第 3 步：一般交易"
FA="$OUT/03_一般交易_甲_trainer0042.txt"; : > "$FA"
FB="$OUT/03_一般交易_乙_trainer0002.txt"; : > "$FB"
echo "  → 03_一般交易_*.txt"
mark
menu_open A "$FA"
type_in A trainer0042 pokemon 1            # 甲看背包：介紹御三家
type_in A 3 126 300 1                      # 以 300 金幣上架皮卡丘（#126），再看背包：標示「上架中」
L1=$(last_listing "$FA")
menu_open B "$FB"
type_in B trainer0002 pokemon 1 2 0 ""     # 乙看背包、逛市場（全部）
type_in B 5 "$L1"                          # 乙下訂皮卡丘
type_in B 1 6                              # 乙再看背包、交易紀錄
type_in A 1 6                              # 甲再看背包、交易紀錄
type_in A 0
type_in B 0
menu_close A
menu_close B
server_slice > "$OUT/03_一般交易_Server終端機.txt"

# ============================================================
echo "第 4 步：錯誤處理與登入驗證"
FA="$OUT/04_錯誤處理_甲_trainer0042.txt"; : > "$FA"
FB="$OUT/04_錯誤處理_乙_trainer0002.txt"; : > "$FB"
echo "  → 04_錯誤處理_*.txt"
mark
menu_open A "$FA"
type_in A trainer0042 wrongpass            # 錯誤密碼 → AUTH_FAILED
type_in A trainer0042 pokemon
type_in A 3 127 99999                      # 綠毛蟲以 99999 上架（給乙測金幣不足）
L2=$(last_listing "$FA")
type_in A 5 "$L2"                          # 買自己的商品 → BUY_OWN
menu_open B "$FB"
type_in B trainer0002 pokemon
type_in B 5 "$L2"                          # 金幣不足 → NO_MONEY
type_in B 5 "$L1"                          # 買已售出的皮卡丘 → ALREADY_SOLD
type_in B 0
menu_close B
type_in A 4 "$L2" 0                        # 甲把綠毛蟲下架，登出
menu_close A
server_slice > "$OUT/04_錯誤處理_Server終端機.txt"

# ============================================================
echo "第 5 步：搶購戰"
new_file "05_搶購戰.txt"
note "第 5 步：搶購戰（對應要求 #2 同時 100 連線、#10 ACID）"
note "終端機 A：trainer0042 用選單以 1 金幣上架超夢 Lv.50（#128）"
mark
menu_open C "$F"
type_in C trainer0042 pokemon 3 128 1 0
menu_close C
L3=$(last_listing "$F")
blank
note "終端機 B：100 個 thread 同時下訂商品 #$L3"
cmd "$CL --rush 100 --listing $L3"
server_slice > "$OUT/05_搶購戰_Server終端機.txt"

# ============================================================
echo "第 6 步：混合壓力測試"
# 搶購戰讓 worker 池長到 100 多個，等它縮回 4 個再開始，才看得到「長大」的過程
for _ in $(seq 1 50); do
    [ "$(pgrep -P "$SPID" | wc -l)" -le 4 ] && break
    sleep 0.2
done
new_file "06_混合壓力測試.txt"
note "第 6 步：混合壓力測試（對應要求 #1 多執行緒、#2 100 連線、#3 延遲與吞吐量、#5 IPC、#10 守恆）"
note "開始前 Master 底下有 $(pgrep -P "$SPID" | wc -l) 個 worker"
mark
( start=$(date +%s.%N)
  while kill -0 "$SPID" 2>/dev/null; do
      printf '%.1f %d\n' "$(echo "$(date +%s.%N) - $start" | bc)" "$(pgrep -P "$SPID" | wc -l)"
      sleep 0.1
  done ) > "$TMP/pool.txt" 2>/dev/null &
MON=$!
cmd "$CL -t 100 -n 50"
sleep 2.5
kill "$MON" 2>/dev/null
blank
note "壓測期間 Master 底下的 worker 數（每 0.1 秒取樣，只列出有變化的時間點）：動態 worker 池先長大、壓測完再縮回 4 個"
awk 'prev != $2 { printf "#   %5.1f 秒：%3d 個 worker\n", $1, $2; prev = $2 }' "$TMP/pool.txt" >> "$F"
blank
note "Server 終端機中和 worker 池有關的 log："
server_slice | grep -E '擴充|縮小' >> "$F"
server_slice > "$OUT/06_混合壓力測試_Server終端機.txt"

# ============================================================
echo "第 7 步：不加鎖對照"
new_file "07_不加鎖對照.txt"
note "第 7 步：不加鎖對照版（加分，對應要求 #10）"
note "Server 終端機按 Ctrl+C 關掉一般版"
mark
server_stop
server_slice | grep -vE '接受連線|連線結束' >> "$F"
blank
cmd "make clean && make NO_LOCK=1"
make tools > /dev/null 2>&1
blank
note "用另一個存檔（data/nolock.dat）啟動不加鎖版，一般版的資料不會被蓋掉"
server_start "$TMP/server_nolock.log" -w 4 -r -d data/nolock.dat
cat "$SLOG" >> "$F"
blank
note "重跑第 5 步的搶購戰（沒給 --listing，自動找一隻傳說寶可夢以 1 金幣上架）"
cmd "$CL --rush 100"
server_stop
cp "$SLOG" "$OUT/07_不加鎖對照_Server終端機.txt"
blank
note "編回一般版，重新啟動（會讀回剛才 Ctrl+C 時的存檔 data/market.dat），繼續後面的步驟"
cmd "make clean && make"
make tools > /dev/null 2>&1
server_start "$TMP/server2.log" -w 4
cat "$SLOG" >> "$F"

# ============================================================
echo "第 8 步：CRC 檢查"
new_file "08_CRC檢查.txt"
note "第 8 步：CRC 檢查（對應要求 #11 安全性：完整性檢查）"
mark
cmd "$CL --corrupt"
sleep 0.2
blank
note "Server 終端機："
server_slice >> "$F"

# ============================================================
echo "第 9 步：逾時處理"
new_file "09_逾時處理.txt"
note "第 9 步：逾時處理（對應要求 #12 可靠性：Timeout）"
note "nc 連上 Server 後什麼都不送"
mark
show_cmd "nc localhost $PORT"
( sleep 7 | nc 127.0.0.1 "$PORT" > /dev/null 2>&1 ) &
NCP=$!
sleep 6.5
note "（約 5 秒後）Server 終端機："
server_slice >> "$F"
wait "$NCP" 2>/dev/null
blank
note "用測試工具精確量 Server 幾秒後關閉連線："
cmd "$PROBE - idle"

# ============================================================
echo "第 10 步：優雅關閉"
new_file "10_優雅關閉.txt"
note "第 10 步：優雅關閉（對應要求 #12 可靠性：Graceful Shutdown）"
note "關閉前："
cmd "ps -ef --forest | grep -E '[b]in/server'"
cmd "ls -l /dev/shm"
./bin/tools/probe -p "$PORT" trainer0042 bag > "$TMP/before_bag.txt"
./bin/tools/probe -p "$PORT" trainer0999 stats | grep -E '^(TRADES|TOTAL_COINS|POKEMON)=' > "$TMP/before_stats.txt"
blank
note "Server 終端機按 Ctrl+C（送出 SIGINT）："
mark
server_stop
server_slice | grep -vE '接受連線|連線結束' >> "$F"
blank
note "關閉後："
cmd "ps -ef | grep -E '[b]in/server' || echo '（已經沒有任何 server 行程）'"
cmd "ls -l /dev/shm"
cmd "ls -l data/"

# ============================================================
echo "第 11 步：加分項"
# ---- 11d 存檔與讀檔（先做：剛好接在第 10 步關機之後） ----
new_file "11d_存檔與讀檔.txt"
note "加分：存檔與讀檔——第 10 步關機時已存檔，重新啟動後資料還在"
server_start "$TMP/server3.log" -w 4
cat "$SLOG" >> "$F"
blank
note "關機前（第 10 步 Ctrl+C 之前）和重開後，各取一次 trainer0042 的背包與全系統統計，逐字比對："
./bin/tools/probe -p "$PORT" trainer0042 bag > "$TMP/after_bag.txt"
./bin/tools/probe -p "$PORT" trainer0999 stats | grep -E '^(TRADES|TOTAL_COINS|POKEMON)=' > "$TMP/after_stats.txt"
echo "--- 關機前 trainer0042 的背包 ---" >> "$F"; cat "$TMP/before_bag.txt" >> "$F"
echo "--- 關機前的統計 ---" >> "$F"; cat "$TMP/before_stats.txt" >> "$F"
echo "--- 重開後的統計 ---" >> "$F"; cat "$TMP/after_stats.txt" >> "$F"
if diff "$TMP/before_bag.txt" "$TMP/after_bag.txt" > /dev/null && diff "$TMP/before_stats.txt" "$TMP/after_stats.txt" > /dev/null; then
    echo "比對結果：關機前後完全相同 ✔" >> "$F"
else
    echo "比對結果：不一樣 ✘" >> "$F"
    diff "$TMP/before_bag.txt" "$TMP/after_bag.txt" >> "$F"
fi
blank
note "用選單登入 trainer0042 看背包和交易紀錄（皮卡丘賣出、超夢搶購的紀錄都還在）："
menu_open D "$F"
type_in D trainer0042 pokemon 1 6 0
menu_close D

# ---- 11a 拍賣 ----
echo "  （拍賣：要等 30 秒結標）"
# 用 trainer0903～0905：前面的搶購戰和壓力測試動過 trainer0000～0100 的資料，這三個帳號還是初始狀態
FS="$OUT/11a_拍賣_賣家_trainer0903.txt"; : > "$FS"
F4="$OUT/11a_拍賣_出價者_trainer0904.txt"; : > "$F4"
F5="$OUT/11a_拍賣_出價者_trainer0905.txt"; : > "$F5"
echo "  → 11a_拍賣_*.txt"
APID=$(./bin/tools/probe -p "$PORT" trainer0903 bag | awk '/^PK /{print $2; exit}')
mark
menu_open S "$FS"
type_in S trainer0903 pokemon 1 7 2 "$APID" 100 30   # 第一隻寶可夢起標 100、30 秒
LA=$(last_listing "$FS")
T_START=$(date +%s)
type_in S 0
menu_open P "$F4"
type_in P trainer0904 pokemon 7 1 3 "$LA" 150 0
menu_open Q "$F5"
type_in Q trainer0905 pokemon 7 3 "$LA" 120 3 "$LA" 200 1 0
type_in S 4 "$LA"                               # 有人出價後賣家不能取消
type_in P 1                                     # trainer0904 被超過，金幣退回
WAIT=$(( T_START + 31 - $(date +%s) ))
[ "$WAIT" -gt 0 ] && sleep "$WAIT"
type_in Q 1 6 0                                 # 結標後 trainer0905 拿到寶可夢
type_in S 1 6 0                                 # 賣家收到 200 金幣
type_in P 0
menu_close S; menu_close P; menu_close Q
server_slice > "$OUT/11a_拍賣_Server終端機.txt"

# ---- 11b XOR ----
new_file "11b_XOR加密.txt"
note "加分：XOR 加密——線路上的 Body 不是明文"
note "（tcpdump 需要 sudo 密碼；上台時可以在另一個終端機執行：sudo tcpdump -i lo -X port $PORT，再用選單登入）"
note "這裡用測試工具 probe 送一個加密的 LOGIN，直接印出線路上的原始 bytes。"
note "先看明文「trainer0001」的 bytes 長什麼樣子："
cmd "printf 'trainer0001' | xxd"
note "線路上的 Body（REQ_HEX，前 32 bytes）找不到 74 72 61 69 6e 65 72（trainer）；回應也是加密的，解密後才是 user_id 與金幣："
cmd "$PROBE trainer0001 xor"
blank
note "誠實說明 XOR 的弱點：帳號後面補 0 的那些 bytes，XOR 之後就變成金鑰本身"
note "（REQ_HEX 後半段 ...5065 6F6B 656D 6F6E... 就是 \"PokemonMarket2026\" 的一部分），抓封包的人很容易猜出金鑰。"
note "所以 XOR 只能「避免明文傳輸」，不算真正的加密；真的要安全應該用 AES 或 TLS。"

# ---- 11c worker 自動重生 ----
new_file "11c_worker自動重生.txt"
note "加分：worker 自動重生——kill -9 一個 worker，Master 馬上補一個"
cmd "ps -ef --forest | grep -E '[b]in/server'"
VICTIM=$(pgrep -P "$SPID" | head -1)
mark
show_cmd "kill -9 $VICTIM"
kill -9 "$VICTIM"
sleep 0.5
cmd "ps -ef --forest | grep -E '[b]in/server'"
note "Server 終端機："
server_slice >> "$F"

# ---- 11e 心跳與自動重連 ----
FM="$OUT/11e_心跳與自動重連_選單.txt"; : > "$FM"
new_file "11e_心跳與自動重連_說明與Server.txt"
echo "  → 11e_心跳與自動重連_選單.txt"
note "加分：心跳與自動重連"
note "1. 選單登入後閒置 8 秒（超過 Server 的 5 秒閒置逾時）：選單每 2 秒送一次 HEARTBEAT，所以不會被踢"
mark
menu_open E "$FM"
type_in E trainer0042 pokemon
sleep 8
type_in E 1
note "閒置期間 Server 的 log（沒有出現「逾時關閉連線」）："
server_slice >> "$F"
blank
note "2. 把 Server 關掉（Ctrl+C）再重新啟動：選單的心跳發現斷線，自動重新連線並重新登入"
mark
server_stop
server_slice | grep -vE '接受連線|連線結束' >> "$F"
server_start "$TMP/server4.log" -w 4
sleep 4
type_in E 1 0
menu_close E
server_slice >> "$F"
note "選單那邊的畫面請看 11e_心跳與自動重連_選單.txt"
server_stop

# ---- 11f 吞吐量比較 ----
echo "  （吞吐量比較：約 1～2 分鐘）"
bash tests/demo/bench_workers.sh "$OUT" > /dev/null

# ---- 完整的 Server log ----
cp "$TMP/server1.log" "$OUT/Server完整log_1_第2到7步.txt"
cp "$TMP/server2.log" "$OUT/Server完整log_2_第7到10步.txt"
cp "$TMP/server3.log" "$OUT/Server完整log_3_第11步.txt"
cp "$TMP/server4.log" "$OUT/Server完整log_4_第11步重連後.txt"

cat > "$OUT/00_說明.txt" <<EOF
寶可夢交易所 Demo 紀錄（$(date '+%Y-%m-%d %H:%M') 由 tests/demo/run_demo.sh 自動實跑產生）

每個檔案是一個終端機畫面的完整輸出，可以直接截圖放進簡報。「對應要求」是 HANDOFF 4.4 的編號。
選單是用腳本自動輸入的：「請選擇：1」這種提示後面的文字就是輸入的內容。
Server 剛啟動時那一條「處理 1 個請求」的連線，是腳本用來確認 Server 已經可以連線的檢查。

檔案                                   示範內容                                     對應要求
01_編譯.txt                            make、libcommon.a 的內容                     #8、#16
01b_單元測試.txt                       make test（libcommon 的 6 支單元測試）        #8
02_啟動Server.txt                      1 Master＋4 worker、/dev/shm/pokemon_market   #4、#5
03_一般交易_甲／乙／Server終端機        trainer0042 上架皮卡丘 300、trainer0002 購買    #9
04_錯誤處理_甲／乙／Server終端機        密碼錯誤、買自己的、金幣不足、已售出            #9、#11
05_搶購戰.txt（＋Server終端機）         100 人搶 1 隻超夢，只有 1 人成功                #2、#10
06_混合壓力測試.txt（＋Server終端機）   -t 100 -n 50、延遲與吞吐量、守恆、worker 池長大  #1、#2、#3、#5、#10
07_不加鎖對照.txt（＋Server終端機）     make NO_LOCK=1，超夢被賣好幾次                  #10（加分）
08_CRC檢查.txt                         --corrupt：checksum 不符、回 BAD_REQUEST        #11
09_逾時處理.txt                        nc 連上不送資料，5 秒後被關閉                   #12
10_優雅關閉.txt                        Ctrl+C：worker 依序結束、存檔、共享記憶體刪除    #12
11a_拍賣_*                             建立拍賣、出價、被超過退款、到期結標            加分
11b_XOR加密.txt                        線路上的 Body 不是明文、回應解密                #11（加分）
11c_worker自動重生.txt                 kill -9 worker，Master 立刻補上                 #12（加分）
11d_存檔與讀檔.txt                     重開 Server 資料還在（關機前後逐字比對）         加分
11e_心跳與自動重連_*                   閒置 8 秒不被踢、Server 重開後選單自動重連       #12（加分）
11f_吞吐量比較.txt／.csv／.svg         固定 1～128 個 worker 與動態池的吞吐量          #3（加分）
Server完整log_*.txt                    每次啟動 Server 的完整 log

甲用 trainer0042 的原因：srand(42) 的資料裡 trainer0001 沒有皮卡丘、trainer0000 沒有超夢，
trainer0042 剛好有皮卡丘 Lv.8（#126）和超夢 Lv.50（#128）。
XOR 的 tcpdump 需要 sudo 密碼，這份紀錄改用測試工具 probe 印出線路上的原始 bytes；
上台時可以另外執行 sudo tcpdump -i lo -X port 9000。
EOF

echo "完成，輸出在 $OUT"
