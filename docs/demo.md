# 課堂展示與截圖清單

請在 Linux 或 WSL2 Ubuntu 進入專案根目錄。準備三個終端機，分別叫 A、B、C。每張圖都要保留實際指令與輸出。以下是操作說明，螢幕截圖待組員在展示機實拍。請使用可信任的隔離網路，因為伺服器監聽所有 IPv4 介面且沒有登入驗證。

## 1. 建置並啟動

在 A 執行下列指令。最後一行讓 shell 換成 server，所以前一行顯示的 PID 就是 parent PID。記下 READY 顯示的 port 和 shm 名稱。

```sh
make clean && make
ls -l build/
echo "$$"
exec ./build/server --port 8080
```

若不希望 A 在 Ctrl+C 後關閉，可直接輸入 `./build/server --port 8080`，改從 READY 裡的 shm 名稱末尾讀出 PID。若 8080 已被使用，改成 `--port 0`，以下所有手動指令都要改用實際的 port。

## 2. 用同一位玩家完成一次買賣

B 執行 `./build/client --interactive --player 1 --port 8080`。在預設 30 秒內繼續操作，或重新連線。

| 輸入順序 | 要核對的結果 |
|---|---|
| 1，接著 2 | Pikachu 的 stock 為 100，玩家餘額 10000 |
| 4、25、1，每個數字按一次 Enter | BUY 後 balance 為 9400 |
| 3，接著 6 | p25 為 1，stock_25 為 99，held_25 為 1 |
| 5、25、1，接著 2、3 | SELL 後餘額回到 10000，p25 回到 0 |
| 7 | 收到 SUCCESS 並離開 |

## 3. 從作業系統觀察並行

在 C 先輸入 `read -r SERVER`，再輸入 A 的 parent PID。觀察期間保持 A 運作。為了讓截圖有足夠時間，在 C 先啟動較長的一輪，再立刻觀察。這輪是人工展示，不列入正式成績。

```sh
./build/client --stress --threads 100 --requests 10000 --port 8080 > /tmp/pokemon-demo-$$.log &
CLIENT=$!
ps -T -p "$CLIENT"
pstree -p "$SERVER"
ss -tn state established '( sport = :8080 )' | tail -n +2 | wc -l
ls -l "/dev/shm/pokemon_trading_$SERVER"
wait "$CLIENT"
cat /tmp/pokemon-demo-$$.log
```

`ps -T` 會包含 main thread。用 `pstree -p` 看 parent 與 children，若同名項目被折疊可改用 `pstree -cp`。本機回環有兩端，只數 server 端的來源 port 以免重複計算。這些是不同時刻的抽樣。若第一張圖還沒達到 100，趁壓測進行時重查。若指令缺少，請在具備 procps、psmisc 與 iproute2 的展示機執行。

## 4. 正式 100 連線驗收

在 C 執行以下兩行。程式會另外啟動全新的動態 port 伺服器，A 的手動伺服器不會參與這次測試。

```sh
make benchmark
cat docs/results/benchmark.txt
```

將 Target、Threads Created、Connections Established、client peak、PPid sample、Server peak 一起入鏡。特別核對 100 × 100 的 Completed Requests、Failed Requests、Throughput、Latency、資產守恆與 Cleanup。總請求數無法代替同時連線數。

## 5. 搶最後一隻與錯誤封包

```sh
python3 tests/test_all.py race
python3 tests/test_all.py security
```

第一行會另開庫存為 1 的 server，100 位玩家各買一次 ID 25。核對成功 1 次、INSUFFICIENT_STOCK 99 次，並查看 100 位玩家的餘額查核。第二行驗證 CRC、超長封包、錯誤 opcode、非零 status 和其他連線。

若要直接看到錯誤文字，可在 C 對 A 的手動 server 執行下列範例。它會把 CRC 的一個位元翻轉，然後在另一條連線核對資產。

```sh
python3 - <<'PY'
import sys
sys.path.insert(0, "tests")
from test_all import connect, assets, BUY_ONE, packet, response
with connect(8080) as observer:
    before = assets(observer)
    with connect(8080) as sender:
        bad = bytearray(packet(4, BUY_ONE))
        bad[8] ^= 1
        sender.sendall(bad)
        print(response(sender, 4, 8))
        print("Connection closed:", sender.recv(1) == b"")
    print("Assets unchanged:", assets(observer) == before)
PY
```

選擇性展示可在已具 root 或封包擷取權限的環境執行 `tcpdump -i lo -nn -X tcp port 8080`。只觀察本課程的測試流量，無權限就略過。

## 6. 關機與回歸

先在 B 再連一次互動 client，於 A 按 Ctrl+C。記錄 A 的 `Server shutdown complete`。回到 C 執行下列指令，核對 parent、children 和本次命名的共享記憶體已消失。最後才重建，以免影響先前的展示程式。

```sh
ps -p "$SERVER"
ps --ppid "$SERVER"
test ! -e "/dev/shm/pokemon_trading_$SERVER" && echo "IPC removed"
make test
```

## 7. 選做：存檔、心跳與加密

```sh
./build/server --port 8080 --save /tmp/market.dat        # A：啟動時有存檔就讀回
./build/client --interactive --player 1 --port 8080      # B：4、25、1 買一隻皮卡丘，7 離開
# A 按 Ctrl+C，畫面出現 Saved /tmp/market.dat，再用同一行指令重開
./build/client --interactive --player 1 --port 8080      # B：輸入 2，餘額仍是 9400
python3 tests/test_all.py protocol heartbeat persistence # C：加密、心跳、存檔的自動測試
```

心跳：互動 client 等待輸入時每 10 秒送一次 LIST，停在選單超過 30 秒也不會被斷線。加密：Body 以金鑰 `pokemon` 做 XOR，`protocol` 情境會檢查線上的 bytes 不是明文。

## 截圖對照

| 圖號 | 畫面 | 證明的需求 |
|---|---|---|
| 01 | GCC 指令、兩個 ar 指令與兩個 link 指令 | C11、Makefile、靜態函式庫實際連結 |
| 02 | READY 與 /dev/shm 同一 PID | 動態啟動資訊與 POSIX IPC |
| 03 | BUY 前後的 BALANCE、INVENTORY 與 STATS | 購買、共享庫存與快照 |
| 04 | SELL 後的餘額與庫存 | 賣回流程 |
| 05 | ps -T | 多執行緒 client |
| 06 | pstree -p | fork 多行程架構 |
| 07 | ss 篩選與計數 | TCP 連線實際重疊 |
| 08 | benchmark 統計、PPid、雙方峰值與守恆 | 100 連線驗收與效能量測 |
| 09 | race 結果與餘額查核 | 鎖與防超賣 |
| 10 | INVALID_CHECKSUM、斷線與資產未變 | 完整性檢查與錯誤處理 |
| 11 | Ctrl+C、ps、IPC removed | 正常關機、行程回收與 unlink |
| 12 | make test 最後總計 | 可重現驗收，保留當次真實結果 |
