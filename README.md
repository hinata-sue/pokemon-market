# 寶可夢交易所（pokemon-market）

期末專題：高併發 Client-Server 網路服務系統（*Pokémon Trading Exchange: A High-Concurrency Multi-Process Client-Server Trading System*）。

使用者用虛擬金幣互相買賣寶可夢：上架、逛市場、下訂購買（先搶先贏）、交易紀錄，加分項有拍賣。

- Server：多行程架構（Preforking：1 個 Master＋動態 worker 池）
- IPC：POSIX 共享記憶體＋跨行程 mutex，存放所有帳號、金幣、寶可夢、商品與交易紀錄；worker 記分板用 atomic 變數
- 通訊：自訂應用層協定（20 bytes Header＋Body，CRC32 檢查碼、XOR 加密），不使用 HTTP／WebSocket
- Client：文字選單交易介面＋100 個 thread 的壓力測試（延遲與吞吐量統計）
- 共用函式庫：libcommon.a（socket 包裝、協定、CRC32／XOR、log、寶可夢圖鑑表）

企畫書（功能、架構、協定、分工、Demo 劇本）：https://claude.ai/artifact/QP18jKX5aAirJjk6L8Wxaz

## 分工

| 組員 | 姓名 | 核心模組 | 主要檔案 | 負責的加分項 | 分支 |
| --- | --- | --- | --- | --- | --- |
| A | （填姓名） | 共用函式庫＋交易介面 | include/*.h、lib/*.c、Makefile、client/menu.c、client/menu.h、tests/unit/、tests/tools/fake_server.c、menu_main.c | XOR 加密、拍賣場選單、選單心跳與自動重連 | feature-lib |
| B | （填姓名） | Server 主架構 | server/main.c、server/worker.c、server/persist.c、server/server.h | worker 自動重生（動態 worker 池）、存檔與讀檔 | feature-server |
| C | （填姓名） | 交易邏輯 | server/market.h、server/market.c、server/auction.c | 拍賣出價與結算、不加鎖對照版 | feature-market |
| D | （填姓名） | 壓力測試與驗證 | client/main.c、client/stress.c、client/stats.c、client/client.h | 延遲與吞吐量統計、不同 worker 數的吞吐量比較 | feature-client |

整合測試（tests/integration/）、Demo 腳本（tests/demo/）、probe 測試工具（tests/tools/probe.c）由全組共用。

## 編譯與執行（Ubuntu／WSL）

```bash
make                          # 編出 lib/libcommon.a、bin/server、bin/client（gcc -Wall -Wextra 零警告）
make test                     # 單元測試（tests/unit/，libcommon 的 6 支測試）
make itest                    # 整合測試：自動啟動 Server，驗證 100 多項行為（約 1 分鐘）
make demo                     # 照 Demo 劇本實跑 11 步，每一步的終端機輸出存成文字檔（約 3 分鐘，預設存到 data/demo/）
make bench                    # 不同 worker 數的吞吐量比較（表格、CSV、SVG 長條圖，預設存到 data/demo/）
make clean && make NO_LOCK=1  # 不加鎖的對照版本（示範重複成交）；做完要 make clean && make 編回來
```

Server：

```bash
./bin/server [-p port] [-w 起始 worker 數] [-m 最大 worker 數] [-d 存檔路徑] [-r] [-l log 檔]
./bin/server -w 4             # 預設：port 9000、起始 4 個 worker、上限 128 個、存檔 data/market.dat
./bin/server -w 4 -r          # -r：不讀存檔，從初始資料（srand(42)）開始
./bin/server -w 8 -m 8        # -w 和 -m 一樣＝固定大小的 worker 池
# Ctrl+C：優雅關閉（worker 依序結束 → 存檔 → 刪除 /dev/shm/pokemon_market）
```

Client：

```bash
./bin/client                                 # 互動模式（文字選單），帳號 trainer0000～trainer0999，密碼 pokemon
./bin/client -t 100 -n 50                    # 混合壓力測試：100 個 thread，每個 50 個請求，結束後自動檢查 STATS
./bin/client --rush 100                      # 搶購戰：自動找一隻傳說寶可夢以 1 金幣上架，100 人同時下訂
./bin/client --rush 100 --listing <商品編號>  # 搶購戰：搶指定的商品
./bin/client --corrupt                       # 故意送 CRC 錯誤的封包，確認 Server 拒絕
./bin/client --stats                         # 印出 Server 統計與三個守恆數字
# 都可以加 -h host -p port
```

## 系統架構

```text
Client 行程（多執行緒）
  ├─ 互動模式：文字選單（menu.c）：等輸入時每 2 秒送 HEARTBEAT，斷線自動重連並重新登入
  └─ 壓力測試：100 個 pthread（stress.c），各自登入不同帳號，到齊後同時送請求；stats.c 算延遲與吞吐量
        │  TCP ＋ 自訂協定（20 bytes Header ＋ Body，CRC32＋XOR），預設 port 9000
        ▼
Server（多行程）
  ├─ Master（main.c）：建 socket 與共享記憶體 → fork worker → 每 0.1 秒看記分板調整池子 → Ctrl+C 收尾
  ├─ worker × N（worker.c）：accept 一條連線 → proto_recv → 依 opcode 呼叫交易邏輯 → proto_send
  │     N 會在 -w ～ -m 之間自動調整；worker 異常死亡 Master 立刻補一個
        │  加鎖後讀寫
        ▼
共享記憶體 /dev/shm/pokemon_market（market.c、auction.c）
  market_t：帳號與金幣、寶可夢、商品、交易紀錄（受一把 process-shared mutex 保護）
            ＋ worker 記分板（每個 worker 一格：狀態、pid、處理的請求數；atomic，不加鎖）

Client 與 Server 都連結 lib/libcommon.a：net、protocol、crypto、log、pokedex
```

### 通訊協定（全組共用的合約，定義在 include/protocol.h）

| 位移 | 欄位 | 型別 | 說明 |
| --- | --- | --- | --- |
| 0 | magic | uint16_t | 固定 0x504B（"PK"），不符就斷線 |
| 2 | version | uint8_t | 固定 1 |
| 3 | flags | uint8_t | bit 0 = 1 表示 Body 已 XOR 加密 |
| 4 | length | uint32_t | Body 長度，上限 4096 |
| 8 | opcode | uint16_t | 操作代碼；回應 = 請求 opcode \| 0x8000 |
| 10 | status | uint16_t | 回應的狀態碼 |
| 12 | req_id | uint32_t | 請求編號，回應帶回同一個值 |
| 16 | checksum | uint32_t | Body「加密後內容」的 CRC32 |

所有多 byte 整數都用網路位元組順序。OpCode：LOGIN、MY_BAG、MARKET、SELL、CANCEL、BUY、HISTORY、STATS、HEARTBEAT、LOGOUT、AUCTION、BID。狀態碼 0～12（OK、BAD_REQUEST、AUTH_FAILED、NOT_LOGGED_IN、NOT_FOUND、NOT_OWNER、ALREADY_LISTED、ALREADY_SOLD、NO_MONEY、BUY_OWN、BID_TOO_LOW、AUCTION_ENDED、SERVER_BUSY）。

## 設計理由

### 併發設計

- **多行程（Preforking）而不是多執行緒 Server**：題目要求 Multi-Process；行程之間記憶體互相隔離，一個 worker 當掉（例如被 kill -9）不會拖垮其他 worker，Master 還能補一個新的。
- **一個 worker 一次只服務一條連線**：程式最直白、最不容易寫錯（不需要 poll／epoll 的狀態機）。代價是「同時服務幾條連線」＝「有幾個 worker」。
- **動態 worker 池**：為了讓壓力測試的 100 條連線「真的同時被服務」，又不想平常就開 100 個行程，Master 每 0.1 秒看共享記憶體裡的記分板：
  - 閒置的 worker 少於 2 個 → fork 補，連續不夠就 1、2、4、8、16、32 個指數成長（類似 Apache prefork），100 條連線湧入時不到 1 秒池子就長到 100 個以上；
  - 閒置太多且持續 1 秒 → 送 SIGUSR1 請多的 worker 下班，最少留 -w 個；worker 服務連線期間會擋住 SIGUSR1，所以一定是「服務完手上的客人」才離開；
  - 上限 -m（最多 128，所以 MAX_WORKERS 改成 128）。
- **Client 壓力測試**：100 個 pthread 先用 barrier 一起連線，再到「集合點」等所有人登入完才一起送請求，所以 100 條連線是同時存在、同時送出請求的；集合點最多等 2 秒，Server worker 不夠時不會卡死。
- **吞吐量比較（make bench）**：worker 數接近 CPU 核心數時吞吐量最高；worker 比核心多很多時，行程要輪流使用 CPU（context switch），吞吐量持平或略降、p99 延遲上升。動態池的目的不是最快，而是讓所有連線同時被服務、沒負載時又縮回來。

### IPC 與資料一致性（ACID）

- **POSIX 共享記憶體**（shm_open＋ftruncate＋mmap）：Master 建立後再 fork，所有 worker 繼承同一塊映射。market_t 全部用固定大小的陣列和「索引當編號」，不存指標（不同行程的位址可能不同），也因此能整塊存檔。
- **一把跨行程 mutex**（PTHREAD_PROCESS_SHARED）：一筆購買要改買家金幣、賣家金幣、寶可夢主人、商品狀態、交易紀錄五個地方，全部在同一次加鎖內完成 → 原子性與隔離性。只用一把大鎖，不會有多把鎖順序不同造成的死結；臨界區只有幾行記憶體操作，對吞吐量影響有限。
- **用三個數字證明一致性**（OP_STATS）：金幣總量（含拍賣凍結）永遠 1,000,000、寶可夢永遠 3000、重複成交永遠 0。`make NO_LOCK=1` 拿掉鎖並在檢查與成交之間 usleep(100)，搶購戰就會出現十幾人買到同一隻超夢、重複成交 > 0。
- **worker 記分板**：狀態、pid、請求數不屬於交易資料，用 C11 atomic 變數讀寫，不需要加鎖；每個 worker 只寫自己那一格，總請求數＝加總。
- **訊號也是 IPC**：Master 用 SIGTERM 通知 worker 關機、SIGUSR1 請 worker 下班、waitpid 得知 worker 死亡。

### 安全性

- **完整性檢查（CRC32）**：每個封包的 Body 都有 CRC32，Server 收到不符的封包會回 BAD_REQUEST 並關閉連線（`./bin/client --corrupt` 示範）。先加密再算 CRC，收方不用解密就能先判斷封包有沒有壞。CRC 只能偵測意外錯誤，不能防惡意竄改。
- **加密（XOR）**：Client 送出的封包一律 XOR 加密，Server 依請求的 flags 決定回應也加密。誠實說明弱點：固定金鑰、而且 Body 裡補 0 的欄位 XOR 之後就是金鑰本身，抓封包很容易看出金鑰；XOR 只能「避免明文傳輸」，真正要安全應該用 AES 或 TLS。
- **身分驗證（登入握手）**：每條連線要先 LOGIN，否則其他指令都回 NOT_LOGGED_IN；帳號不存在和密碼錯誤回同一個狀態碼，不透露帳號是否存在。
- **輸入檢查**：magic、版本、length 上限（4096）都先檢查，避免被一個超大的 length 騙去收一堆資料；每個指令檢查 Body 長度；字串欄位自己補結尾 '\0'。

### 可靠性

- **優雅關閉**：Ctrl+C（SIGINT）→ Master 關掉監聽 socket → 送 SIGTERM 給所有 worker 並等它們一個一個結束（最多 5 秒，超過才 SIGKILL）→ 存檔 → 銷毀 mutex → shm_unlink 刪除共享記憶體。worker 忽略 SIGINT，由 Master 統一指揮收尾順序。
- **逾時處理**：Server 端每條連線設 5 秒閒置逾時（SO_RCVTIMEO），不送資料的連線不會霸佔 worker；Client 端每個請求最多等 5 秒。
- **心跳與自動重連**：選單等使用者輸入時用 poll() 最多等 2 秒，沒輸入就送 HEARTBEAT，所以不會被 5 秒逾時踢掉，也能及早發現斷線；斷線就自動重新連線並重新登入（最多 5 次，每次間隔 1 秒），失敗才結束。斷線當下的那個操作不會自動重送（例如 BUY 可能已經成交，重送會買兩次），請使用者自己再操作一次。
- **worker 自動重生**：worker 被訊號殺掉或異常結束，Master 在下一次檢查（0.1 秒內）就補一個新的。
- **存檔與讀檔**：關機時把整塊 market_t 寫到暫存檔、fsync、再 rename 成 data/market.dat（rename 是原子操作，寫到一半當機不會弄壞舊檔）；檔頭有 magic、版本、大小、CRC32，壞掉的存檔會被忽略。
- **其他**：worker 設 PR_SET_PDEATHSIG，Master 意外死掉時 worker 也會結束，不會變孤兒；啟動時發現殘留的 /dev/shm/pokemon_market，會檢查建立它的 Master 還在不在，不在才清掉重建。

### 已知限制（未來可以改進）

- worker 拿著鎖時被 kill -9，鎖永遠不會釋放，其他 worker 會卡住；解法是 robust mutex（PTHREAD_MUTEX_ROBUST），但交易做一半的資料仍需要回復機制。Demo 的 kill -9 是對閒置的 worker。
- 只有正常關機（Ctrl+C）才存檔；Master 被 kill -9 時，從上次存檔之後的交易會遺失（完整的持久性需要 write-ahead log）。
- 商品最多 4096 筆、交易紀錄最多 8192 筆（固定大小陣列），滿了上架會回 SERVER_BUSY；多次壓力測試後可以用 `-r` 重新開始。
- 一把大鎖讓交易臨界區只能一個一個做；一個 worker 一條連線的模型，同時連線數受 -m（最多 128）限制。

## 和 HANDOFF（企畫書）不同之處

| # | 差異 | 理由 |
| --- | --- | --- |
| 1 | worker 池改成動態：`-w` 是起始數量（也是最小數量），新增 `-m` 上限（預設 128）；Master 看記分板自動增減，異常死亡會補 | 一個 worker 一次只服務一條連線，固定 4 個時 100 條連線只能排隊；動態池讓 100 條連線真的同時被服務，平常又只占 4 個行程 |
| 2 | `MAX_WORKERS` 32 → 128，`stats_resp_t` 變 536 bytes | 配合動態池的上限 |
| 3 | 選單等輸入時每 2 秒送 HEARTBEAT，斷線自動重連＋重新登入，重連失敗才結束（HANDOFF 5.7 原本是斷線就結束） | 心跳與自動重連加分項；Server 仍維持 5 秒閒置逾時 |
| 4 | 測試分層：tests/unit（原本的 6 支單元測試）、tests/integration、tests/tools、tests/demo | 測試和系統程式明確分開 |
| 5 | 請求統計放在 worker 記分板（每格一個 atomic 計數器），總請求數＝加總；market_t 多了 `workers[]`、`master_pid`、`open_auctions` | 記分板本來就每個 worker 一格；不需要加鎖 |
| 6 | STATS 的 `worker_count`＝worker 池用過的槽位數；`double_sold`＝「多賣出」的次數（同一商品賣 3 次算 2） | 動態池的 worker 會換人；多賣出次數比較直觀 |
| 7 | 拍賣有人出價後賣家取消，回 `ST_ALREADY_SOLD` | 沒有專用狀態碼，不想改協定；選單會補一句說明 |
| 8 | 拍賣出價：還沒人出價時 ≥ 起標價即可；自己加價時，之前凍結的金額可以抵用；BID_TOO_LOW 時回應也帶目前最高價 | 讓規則完整、選單能告訴使用者目前最高價 |
| 9 | Server 新增 `-d`（存檔路徑）、`-r`（不讀存檔）、`-l`（log 另存檔案）；Client 新增 `--stats` | 測試與 Demo 需要可重現的初始資料 |
| 10 | `--rush` 沒給 `--listing` 時自動準備商品：從 trainer0000 開始找超夢（沒有就找第一隻傳說寶可夢）以 1 金幣上架；買家從 trainer0000 起依序分配並跳過賣家 | srand(42) 的資料裡 trainer0000 沒有超夢 |
| 11 | Client 的封包一律 XOR 加密（壓力測試也是）；Server 依請求的 flags 決定回應是否加密，不加密的請求也接受 | 加密是全面的，不只選單 |
| 12 | 存檔加檔頭（magic、版本、大小、CRC32），暫存檔名是 `存檔路徑.tmp` | 防止讀到壞檔或舊版本的檔案 |
| 13 | 逛市場從最新上架的商品開始列 | HANDOFF 沒規定順序；新商品出現在第一頁比較好用 |
| 14 | 新增 `server/server.h`（B）、`client/client.h`（D）兩個標頭檔；Makefile 新增 `make tools／itest／demo／bench` 與 `bin/server-nolock` | 檔案之間共用宣告；整合測試不用 make clean 切換不加鎖版 |
| 15 | Demo 用 trainer0042 當上架皮卡丘的「甲」和搶購戰賣家（HANDOFF 寫 trainer0001、trainer0000） | srand(42) 的資料裡 trainer0001 沒有皮卡丘、trainer0000 沒有超夢；trainer0042 剛好有皮卡丘和超夢 Lv.50 |
| 16 | libcommon 的 9 處差異（proto_send 一次送出 Header＋Body、MSG_NOSIGNAL、EINTR 不重試、測試執行檔放 bin/tests…） | 見 A 的交接說明，函式宣告沒有改 |

## 測試

| 類型 | 位置 | 怎麼跑 | 內容 |
| --- | --- | --- | --- |
| 單元測試 | tests/unit/ | `make test` | libcommon：結構大小、CRC32、log 多行程不交錯、net 收送與逾時、圖鑑、protocol 收送與壞封包 |
| 整合測試 | tests/integration/run_itest.sh | `make itest` | 一般交易、所有錯誤碼、XOR、CRC、逾時、搶購戰、混合壓測與 worker 池長大、拍賣結算、worker 重生、優雅關閉、存檔讀檔、心跳與自動重連、不加鎖版重複成交、假伺服器＋選單 |
| 測試工具 | tests/tools/ | `make tools` | probe（一次一個指令的測試用 Client）、fake_server＋menu_main（不用真正的 Server 測選單） |
| Demo | tests/demo/ | `make demo`、`make bench` | Demo 劇本 11 步自動實跑、不同 worker 數的吞吐量比較 |

正式程式只放在 lib/、server/、client/；tests/ 底下全部是測試與輔助工具。

## 目錄結構

```text
pokemon-market/
├── Makefile
├── README.md
├── include/          # protocol.h、net.h、crypto.h、log.h、pokedex.h（A）
├── lib/              # protocol.c、net.c、crypto.c、log.c、pokedex.c → libcommon.a（A）
├── server/
│   ├── main.c        # Master、動態 worker 池、訊號、收尾（B）
│   ├── worker.c      # accept、收封包、分派、逾時（B）
│   ├── persist.c     # 存檔與讀檔（B）
│   ├── server.h      # B 的共用宣告
│   ├── market.h、market.c   # 共享記憶體與交易邏輯（C）
│   └── auction.c     # 拍賣（C）
├── client/
│   ├── main.c        # 參數解析、選擇模式（D）
│   ├── stress.c      # 多執行緒壓力測試（D）
│   ├── stats.c       # 延遲與吞吐量統計、STATS 守恆檢查（D）
│   ├── client.h      # D 的共用宣告
│   └── menu.h、menu.c # 文字選單（A）
└── tests/
    ├── unit/         # 單元測試（make test）
    ├── integration/  # 整合測試（make itest）
    ├── tools/        # probe.c、fake_server.c、menu_main.c（make tools）
    └── demo/         # run_demo.sh、bench_workers.sh（make demo、make bench）
```

## Git 協作規則

1. **main 永遠要能編譯**。編不過的程式留在自己的分支。
2. 每人在自己的分支開發（見上表），完成一個能編譯的小功能就到 GitHub 開 Pull Request 合併進 main。
3. 每天開始寫之前先同步別人的進度：

   ```bash
   git checkout main && git pull
   git checkout <你的分支> && git merge main
   ```

4. 共用檔案有指定負責人，其他人要改先在群組說：
   - `include/protocol.h`、`Makefile`：A
   - `market_t` 結構（server/market.h）：C
5. 編譯產生的檔案（`*.o`、`*.a`、`bin/`）和執行時的資料（`data/`、`*.log`）不要上傳，`.gitignore` 已經排除。
