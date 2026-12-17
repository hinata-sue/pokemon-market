# 四人程式導讀與口試練習

先開 [架構圖](architecture.md) 與 [封包規格](protocol.md)，再照章節開啟相應的原始碼。練習時先說清楚呼叫者、資料擁有者和錯誤出口，再解釋程式細節。

## 第一章　Member A｜Client

### 執行流程與函式

讀 [client.c](../client/client.c)。`main` 用 `seconds` 記下時間，`options` 解析模式、IPv4、port 與工作量。互動模式進入 `menu`，選單號碼就是 opcode。讀完使用者輸入後，`peer_closed` 用 MSG_PEEK 和 MSG_DONTWAIT 檢查已有的 EOF 或錯誤。若發現連線已關閉，先重連再呼叫 `exchange`。檢查後仍可能斷線，因此送出後若沒有收到回覆，程式結束且不自動重送 BUY 或 SELL。

壓測模式進入 `stress`，先呼叫 `raise_fd_limit`，配置每條 thread 的 `Worker` 與 ID，設定 256 KiB stack。`pthread_create` 讓每條 thread 執行 `worker_main`，用 player ID 決定物種。建立失敗時停止建立，保留已成功的數量。

1. Worker 用 `connect_to_server` 連線，再用獨立的 Metrics 完成一次 LIST 暖身。成功才增加 ready_count，失敗則關閉已開啟的 fd 並增加 failed_count。兩者都在 mutex 內通知 `changed`，成功者在 `gate` 等候。
2. `open_gate` 等待回報數等於 created，或等到 20 秒期限。它會設定開始或取消旗標，再用 `pthread_cond_broadcast` 喚醒所有等待者。
3. 每個 worker 用 `exchange` 送出由 protocol 編碼的封包，`receive_packet` 收完並核對 CRC，成功回覆還要核對 opcode。mixed 按 LIST、BALANCE、BUY、SELL 循環。race 固定一筆 BUY。
4. Worker 關閉 fd，將區域統計存回自己那一格。主執行緒在 `pthread_join` 後用 `merge` 合計欄位與緊縮有效樣本。`report` 將完成的延遲排序，取第 ⌈0.95N⌉、⌈0.99N⌉ 筆作為 p95、p99，N 為完成數。若 N 為零則顯示零。

計時用 `clock_gettime(CLOCK_MONOTONIC)`。條件變數採預設的 CLOCK_REALTIME 絕對期限，這個時間只控制等待。連線和網路收送由 common 呼叫 socket、connect、send、recv。close 釋放每條 worker 所擁有的 fd。pthread 呼叫是執行緒函式庫介面。

### 抽考問答

1. **一條 thread 是一個玩家嗎？** 壓測時是，第 i 條用 i+1，陣列從 0 開始。互動模式由參數指定玩家。
2. **為何最多 10000 條？** 伺服器只有 10000 位玩家，壓測每條需要獨立 ID。作業系統的上限可能更低。
3. **為何減少 stack？** 大量 thread 的預設 stack 會佔用過多虛擬位址。256 KiB 足以存放目前的小型變數和封包。
4. **為何用兩個 condition？** changed 通知主執行緒進度，gate 負責放行。分開可避免進度通知被別的 worker 收走。
5. **為何用 while 等待？** condition 可能提早醒來。醒來取得 mutex 後仍要重新確認旗標。
6. **少建一條會卡死嗎？** 主執行緒以 created 為等待目標，連線失敗也會回報。若等待逾時會取消整輪。
7. **成功連線代表 server 已經 fork 嗎？** TCP 交握完成時可能還在等待佇列。收到成功的 LIST 回覆才能確認 child 已服務。達標依據是 server 的 peak_connections，PPid 掃描僅供參考。
8. **為何不每筆更新總表？** 每次搶 mutex 會讓量測加入統計鎖的等待。每條都有自己的 Metrics，join 後再讀。
9. **算延遲要包含 connect 嗎？** 不包含。計時從 send 前到收完並驗證回覆。正式延遲與吞吐量排除暖身，server 仍計入每條連線的一次 LIST。100 × 100 再查一次 STATS 時，total_requests 是 10101。
10. **為何搶購成功率可以只有 1%？** 分母是計畫請求，正確拒絕仍算完成。只有一隻可售時其餘 99 筆應被拒絕。
11. **若一條也連不上，Failed Requests 為何可能是 0？** Failed 是完整送出數減成功數與業務拒絕數。Unsent 是計畫數減完整送出數。連線全失敗時，計畫量全在 Unsent，程式因完成數不足回傳非零。
12. **如何讀取錯誤選單輸入？** fgets 限制長度，strtol 檢查尾端、範圍與 errno，過長的行要讀到換行後再詢問。

### 常見錯誤與除錯

- 若 `pthread_create` 回 EAGAIN，先看 `ulimit -u`、cgroup 與可用記憶體。若 `socket` 失敗，核對 `ulimit -n` 與實際 RLIMIT_NOFILE。
- 用 `python3 tests/test_all.py cli` 檢查錯誤輸入及全部連線失敗。卡在 gate 時先對照 created 與兩種回報數，確認 signal 的 condition 名稱正確。
- 如果吞吐量異常，先核對 elapsed 的起點與單位，以及 completed 是否包含拒絕。不要直接用總執行時間替代 gate 開啟後的時間。

## 第二章　Member B｜Server

### 執行流程與函式

讀 [server.c](../server/server.c)。`main` 驗證參數，配置 PID 陣列，交給 common 的 `shm_create` 建立映射。`initialize` 填入餘額與市場初值，建立跨行程 mutex。`run_server` 安裝訊號、建立 listener，成功後才印 READY 並 fflush。

- Parent 以 accept 取得 fd。遇到 EMFILE、ENFILE、ENOBUFS、ENOMEM、EPROTO 等暫時錯誤時，`retry_accept` 記錄警告並短暫等待。`start_child` 檢查上限，持鎖 fork，成功後登記 PID、active、total、peak，再解鎖並關閉自己的 client fd。
- Child 用 `prctl(PR_SET_PDEATHSIG, SIGTERM)` 登記父行程死亡通知，再比對 fork 前記下的父 PID 和 `getppid()`，補上註冊前父行程已退出的時間差。之後關閉 listener，進入 `serve`，收 header、檢查長度、收 body、驗 CRC，再交給 `parse_request`。
- `process_request` 在同一次上鎖中更新計數器、檢查玩家、呼叫 `trade_locked` 或取得 Snapshot。交易通過檢查後，先備份玩家、該品種庫存與成功交易數，再發布有效旗標。記憶體屏障確保資產寫入排在旗標之後。所有更新完成才清除旗標，代表成交。解鎖後才呼叫 `format_body` 和 `reply`。
- Child 離開時 close、munmap、_exit。Parent 的 `handle_signal` 只改旗標。`reap` 用 waitpid 與 WNOHANG 逐一回收。關機時 `stop_children` 先送 SIGTERM，期限後才對剩餘行程送 SIGKILL 並等待。最後 parent 銷毀鎖，呼叫 `shm_destroy`。

### 抽考問答

1. **fork 後一般變數會共享嗎？** 兩個行程擁有各自的位址空間。MAP_SHARED 映射讓它們看到同一份交易資料。PID 陣列只有 parent 更新。
2. **為何在 fork 前建立 mutex？** 讓所有 child 繼承同一份已完成初始化的映射，避免重複初始化。跨行程還要設定 PTHREAD_PROCESS_SHARED。
3. **為何 parent 跨 fork 持鎖？** 讓新 child 第一次讀計數器前，parent 能先登記成功的連線。該次取得的鎖只能由 parent 釋放。
4. **為何每個行程關不同的 fd？** fork 會複製描述符。多留一份會讓核心以為還有人使用，可能延後 EOF 或繼續佔用監聽 port。
5. **超賣如何發生？** 若兩人先各自讀到 stock=1，稍後再更新，兩筆都可能通過。現在鎖覆蓋檢查與更新，第二人只能讀到 0。
6. **為何要先檢查乘法？** 有號溢位不能靠事後結果判斷。先檢查數量和 INT64_MAX 除以正價格的關係，並在乘法前轉成 int64_t。
7. **STATS 如何避免半筆交易？** 在同一把鎖內複製庫存、計數器並加總玩家資料，其他 child 在這段時間無法寫入。
8. **為何不能在鎖內 send？** 慢速用戶可能使 send 阻塞，進而讓其他所有玩家無法交易。快照可讓傳送移到解鎖後。
9. **SIGCHLD 為何只改旗標？** 訊號可能打斷一般程式。把複雜的陣列和 mutex 操作留在主迴圈可避免在 handler 內重入。
10. **一次訊號只需 wait 一次嗎？** 多個 child 可能一起結束，訊號可以合併。reap 持續呼叫 waitpid 到沒有可回收項目。
11. **為何 child 用 _exit？** 避免重新執行繼承的退出清理和刷新 parent 的緩衝輸出。
12. **持鎖的 child 被 SIGKILL 怎麼辦？** 預設的非 robust mutex 可能讓其他行程一直等下去。現在下一位取得 robust mutex 時會收到 EOWNERDEAD。若 undo 有效就還原舊值、清除旗標，再呼叫 pthread_mutex_consistent。已提交的交易會保留。父行程被 SIGKILL 仍可能留下共享記憶體名稱，重新啟動 server 後資料會重設。
13. **父行程為何計算 active？** 回收 child 時可以統一扣除，包括非正常結束。短時間可能包含已退出但尚未回收的 child。
14. **若完整交易後連線中斷，客戶端該怎麼辦？** 先查 BALANCE 和 INVENTORY。伺服器沒有請求去重，盲目重送可能造成第二筆交易。
15. **收到 SIGTERM 後為何還要送回覆？** 已處理的交易可能已生效，`reply` 用 NULL 讓 send_all 繼續送出結果。SO_SNDTIMEO 和父行程五秒後的 SIGKILL 仍限制等待時間。

### 常見錯誤與除錯

- 用 `pstree -p` 和 `ps -o pid,ppid,stat --ppid PID` 分辨正在執行和等待回收的 child。長時間出現 Z 要檢查 waitpid 迴圈。
- 比對 STATS 各組 stock 與 held 的總和，再算現金加持有價值。用 `python3 tests/test_all.py race business` 定位庫存和拒絕更新問題。
- 若重啟時 shm 名稱衝突，先核對 READY 的 PID 和對應行程。切勿刪除其他仍在使用的共享物件。

## 第三章　Member C｜Protocol

### 執行流程與函式

對照 [protocol.h](../protocol/protocol.h) 與 [protocol.c](../protocol/protocol.c)。此模組只處理位元組、欄位與名稱。沒有 network system call。實際收送在 common，價格和玩家上限由應用程式決定。兩個執行檔都需用相同的 opcode、status 及 CRC 規則。

1. `encode_packet` 算 ASCII body 的長度。用 htonl、htons 將數字轉為 network byte order，再用 memcpy 依 offset 放入 buffer。
2. 先把位元組 8 到 11 清零，緊接 12-byte header 複製 body。`crc32_bytes` 逐位元運算，將答案轉為大端序寫回。
3. 接收端讀滿 12 bytes 後呼叫 `decode_header`，用 ntohl、ntohs 轉回主機順序。先擋超過 4096 的長度再讀 body。
4. `checksum_ok` 使用已解碼的 CRC，原地清零 buffer 的 CRC 欄位，重算比對。server 再用 `parse_field` 從固定位置依序讀整數。`status_name` 用來組錯誤名稱。

### 抽考問答

1. **header 長度怎麼算？** length 與 CRC 各 4 bytes，opcode 與 status 各 2 bytes，合計 12。
2. **為何不直接送 Header？** 編譯器可能插入對齊空間，主機位元組順序也不同。逐欄寫入可固定線上格式。
3. **htons 與 htonl 差別是什麼？** 前者用於 16 位元，後者用於 32 位元。接收時反向使用 ntohs 與 ntohl。
4. **memcpy 有什麼好處？** 不假設 buffer 指標符合整數的對齊要求，也不必把位元組指標強制轉型後解參照。
5. **空 body 需要 CRC 嗎？** 需要。LIST 仍要計算前 12 bytes，CRC 欄位在計算時填零。
6. **為何清掉 CRC 欄位？** 讓兩端計算的輸入相同，避免把已填入的答案當成輸入的一部分。
7. **CRC 迴圈做什麼？** 從全 1 開始，依序 XOR 每個 byte，再檢查最低位並右移八次。原最低位為 1 時額外 XOR 反射多項式，最後再與全 1 XOR。
8. **如何確認多項式正確？** 對 123456789 算出 0xCBF43926，再讓 Python 的 zlib.crc32 與 C 版互相驗證完整封包。
9. **為何 CRC 無法阻止蓄意竄改？** 沒有秘密金鑰，任何能改內容的人也能重算 CRC。它只協助發現意外損壞。
10. **parse_field 的 cursor 是什麼？** 它指向呼叫者目前的讀取位置。當欄位完整才向後移動，下一欄必須從該位置開始。
11. **strtol 可接受空白，如何維持格式？** 先檢查負號後必須緊接數字，再核對 end 指向單一分隔空白或字串結尾。多餘空白會讓下一個 key 不符。
12. **若中途出現 NUL 呢？** server 依實際 body 長度用 memchr 找 NUL，以免 C 字串解析提早停止，漏掉後面的非法內容。
13. **哪些錯誤應斷線？** 過長與 CRC 錯誤可能破壞訊息邊界，回覆後關閉。完整讀取且通過 CRC 的未知指令可以拒絕後繼續。

### 常見錯誤與除錯

- 先用 `python3 tests/test_all.py protocol security robustness`，分辨 CRC、欄位與傳輸問題。
- 若 LIST 正常但 BUY 校驗失敗，核對長度是否多算 C 字串結尾的 NUL，並比較 header 與 body 串接後的 hex。協定文件提供 LIST、BALANCE 兩個範例。
- `parse_field` 的 -1 代表結構問題，-2 代表無法表示為整數。數量為 abc 時，server 將 -2 轉成 INVALID_QUANTITY。數字後面混入字元則是 INVALID_REQUEST。

## 第四章　Member D｜Library

### 執行流程與函式

讀 [common.h](../library/common.h) 和 [common.c](../library/common.c)。這個模組不解析 opcode。Client 和 server 都會用收送及記錄函式。共用的部分透過 `build/libcommon.a` 連結。

- `create_listen_socket` 呼叫 socket、setsockopt、bind、listen、getsockname。port 參數以指標傳入，讓 OS 分配的實際 port 可以傳回。
- `connect_to_server` 用 inet_pton 轉換 IPv4 字串，呼叫 socket、`set_socket_timeout` 與 connect。失敗時 `close_on_error` 保存 errno 並關閉已配置的 fd。
- `send_all` 與 `recv_all` 每次只處理剩餘範圍。EINTR 後回到迴圈頂端。server 接收時檢查停止旗標，已執行請求的回覆則繼續送出。
- 每個封包共用一份 `ReceiveDeadline`。等待首個 byte 使用閒置逾時，收到後以 CLOCK_MONOTONIC 設定固定期限。後續 header 和 body 的每次 recv 都只等剩餘時間，逐 byte 傳送無法延長期限。下一個封包重新計時。
- `shm_create` 用 shm_open、ftruncate 和 mmap 建立共享物件。`shm_open_existing` 用 fstat 檢查已有物件的大小再映射。此專案的 child 直接繼承映射，因此執行時不需再 open。只有 parent 呼叫 `shm_destroy` 移除映射與名稱。
- `raise_fd_limit` 只調整 client 自己的 soft limit。`log_message` 記錄時間、PID、等級與訊息，`log_error` 透過它顯示操作名稱、錯誤代碼和英文說明。

### 抽考問答

1. **SO_REUSEADDR 有何用途？** 在系統允許的情況下便於重啟後重新繫結相同位址。它不保證能搶走其他 listener 的 port。
2. **listen 與 accept 的差別？** listen 將 fd 變成監聽端點。server 的 accept 另外傳回一個與特定 client 通訊的 fd。
3. **bind 到 port 0 後怎麼找 port？** getsockname 讀回實際位址，再用 ntohs 轉換 port。測試從 READY 讀這個值。
4. **一次 recv 能取到整個 header 嗎？** 沒有保證。TCP 是連續位元組，可能只讀到一部分，必須累計。
5. **為何不能每次都從 buffer 開頭傳？** 已送出的部分會重複，下一次必須從 bytes 加 sent 開始，只送剩餘長度。
6. **recv 回 0 表示什麼？** 在要求正長度時表示對方已關閉傳送方向。即使前面收到部分資料，上層也要放棄不完整的 frame。
7. **EINTR 和 EAGAIN 有什麼差別？** 前者通常是訊號中斷，可檢查停止旗標後重試。此處使用 blocking socket，後者或 EWOULDBLOCK 代表本次等待逾時，交由上層結束。
8. **對已斷線的 socket 寫入會如何？** send 可能失敗並觸發 SIGPIPE。MSG_NOSIGNAL 讓呼叫者能處理錯誤，server 另設 SIG_IGN。
9. **為何要 ftruncate？** 新共享物件初始長度為零，必須先給足空間，再依需要的大小 mmap，避免存取超出物件範圍。
10. **MAP_SHARED 有何作用？** 對同一份映射的修改可以被其他行程看見。跨欄位的一致性仍由 mutex 保護。
11. **close、munmap、shm_unlink 各少了什麼？** close 放開描述符，munmap 移除目前行程的映射，shm_unlink 移除名稱。只要仍有引用，物件仍可存活。
12. **為何 shm_open 要 O_EXCL？** 配合 O_CREAT 確保建立的是新物件。遇到同名物件直接失敗，避免誤改其他資料。
13. **調高 soft limit 就能建立一萬條連線嗎？** 仍受 hard limit、可用記憶體、port、行程與 thread 等限制。資源檢查會先讀取這些數值。

### 常見錯誤與除錯

- EADDRINUSE 時先用 `ss -ltn` 看誰監聽，或改用 `--port 0`。連線失敗時核對 IPv4、實際 port 與 READY。
- 閒置連線沒有關閉時，檢查設定 timeout 的對象是 accepted fd。用 `python3 tests/test_all.py reliability slow_frame idle_cli capacity` 驗證閒置、封包期限、重連與連線上限。
- 若 child 退出後仍有物件名稱，先確認 parent 是否還活著。parent 執行中保留名稱是正常狀態。完整關機後再檢查 /dev/shm 和 Cleanup 紀錄。
