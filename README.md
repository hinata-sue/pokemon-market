# 寶可夢交易所（pokemon-market）

期末專題：高併發 Client-Server 網路服務系統。

- Server：多行程架構（Preforking，1 個 Master＋N 個 worker）
- IPC：POSIX 共享記憶體＋跨行程 mutex，存放所有帳號、金幣、寶可夢、商品與交易紀錄
- 通訊：自訂應用層協定（20 bytes Header＋Body，CRC32 檢查碼），不使用 HTTP／WebSocket
- Client：文字選單交易介面＋100 個 thread 的壓力測試（延遲與吞吐量統計）
- 共用函式庫：libcommon.a（socket 包裝、協定、CRC32／XOR、log、寶可夢圖鑑表）

企畫書（功能、架構、協定、分工、Demo 劇本）：https://claude.ai/artifact/QP18jKX5aAirJjk6L8Wxaz

## 分工

| 組員 | 姓名 | 核心模組 | 主要檔案 | 分支 |
| --- | --- | --- | --- | --- |
| A | （填姓名） | 共用函式庫＋交易介面 | include/*.h、lib/*.c、Makefile、client/menu.c | feature-lib |
| B | （填姓名） | Server 主架構 | server/main.c、server/worker.c | feature-server |
| C | （填姓名） | 交易邏輯 | server/market.c、server/auction.c | feature-market |
| D | （填姓名） | 壓力測試與驗證 | client/main.c、client/stress.c、client/stats.c | feature-client |

## 編譯與執行（Ubuntu／WSL）

```bash
make                          # 編出 lib/libcommon.a、bin/server、bin/client
./bin/server -w 4             # 啟動 Server，4 個 worker
./bin/client                  # 互動模式（文字選單）
./bin/client -t 100 -n 50     # 壓力測試：100 個 thread，每個 50 個請求
make clean && make NO_LOCK=1  # 不加鎖的對照版本（示範重複成交）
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
5. 編譯產生的檔案（`*.o`、`*.a`、`bin/`）不要上傳，`.gitignore` 已經排除。

## 目錄結構

```
pokemon-market/
├── Makefile
├── README.md
├── include/      # protocol.h、net.h、crypto.h、log.h、pokedex.h
├── lib/          # 編成 libcommon.a
├── server/       # main.c、worker.c、market.c、auction.c、persist.c
└── client/       # main.c、menu.c、stress.c、stats.c
```
