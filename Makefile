# ============================================================
# 寶可夢交易所 Makefile（A 負責）
#
#   make            編出 lib/libcommon.a；server/main.c 存在才編 bin/server，client/main.c 存在才編 bin/client
#   make test       單元測試：編譯並執行 tests/unit/ 裡所有 test_*.c，任何一個失敗 make 就失敗
#   make tools      編譯測試用的輔助程式（tests/tools/ → bin/tools/）：假伺服器、選單測試、probe
#   make itest      整合測試：自動啟動 Server、跑完所有情境並驗證結果（tests/integration/）
#   make demo       照 Demo 劇本實跑 11 步，輸出存到 DEMO_OUT 資料夾（tests/demo/）
#   make bench      比較不同 worker 數的吞吐量（tests/demo/bench_workers.sh）
#   make clean      清掉所有編譯產物
#   make NO_LOCK=1  加上 -DNO_LOCK，編出不加鎖的對照版（切換前要先 make clean）
#
# 正式程式只放在 lib/、server/、client/；tests/ 底下全部是測試與輔助工具，和系統程式分開。
# 注意：每條指令那一行的開頭必須是 Tab，不能是空白，否則會出現 "missing separator"。
# ============================================================

CC      := gcc
CFLAGS  := -Wall -Wextra -std=c11 -D_DEFAULT_SOURCE -g -Iinclude -pthread
# -l 要放在 .c／.o 後面，連結器才找得到要用的函式
LDLIBS  := -Llib -lcommon -pthread -lrt

ifeq ($(NO_LOCK),1)
CFLAGS  += -DNO_LOCK
endif

# ---------- 共用函式庫 ----------
# 自動找出 lib/ 底下所有 .c，以後新增檔案不用改 Makefile；再把 lib/net.c 換成 lib/net.o
LIB_SRCS := $(wildcard lib/*.c)
LIB_OBJS := $(LIB_SRCS:.c=.o)
LIB      := lib/libcommon.a
HEADERS  := $(wildcard include/*.h)

# ---------- Server 與 Client ----------
SERVER_SRCS := $(wildcard server/*.c)
SERVER_HDRS := $(wildcard server/*.h)
CLIENT_SRCS := $(wildcard client/*.c)
CLIENT_HDRS := $(wildcard client/*.h)

# 組員還沒寫好 main.c 時，就先不編那個程式，make 才不會失敗
TARGETS := $(LIB)
ifneq ($(wildcard server/main.c),)
TARGETS += bin/server
endif
ifneq ($(wildcard client/main.c),)
TARGETS += bin/client
endif

# ---------- 單元測試 ----------
# 測試程式編到 bin/tests/，因為 .gitignore 已經排除 bin/，執行檔不會被 commit
UNIT_SRCS := $(wildcard tests/unit/test_*.c)
UNIT_BINS := $(patsubst tests/unit/%.c,bin/tests/%,$(UNIT_SRCS))

# ---------- 測試用輔助程式 ----------
TOOL_BINS :=
ifneq ($(wildcard tests/tools/fake_server.c),)
TOOL_BINS += bin/tools/fake_server
endif
ifneq ($(wildcard tests/tools/menu_main.c),)
TOOL_BINS += bin/tools/menu_main
endif
ifneq ($(wildcard tests/tools/probe.c),)
TOOL_BINS += bin/tools/probe
endif

# Demo 紀錄預設放在 data/demo（data/ 已被 .gitignore 排除，不會被誤 commit）
DEMO_OUT  ?= data/demo
BENCH_OUT ?= data/demo

# .PHONY：這些名字不是檔案，而是「動作」，每次都要執行
.PHONY: all test tools fake itest demo bench clean

all: $(TARGETS)

# 把所有 .o 打包成靜態函式庫。$@ = 目標（lib/libcommon.a），$^ = 所有相依檔案（那些 .o）
$(LIB): $(LIB_OBJS)
	ar rcs $@ $^

# 每個 lib/*.c 編成 lib/*.o。$< = 第一個相依檔案（那個 .c）
# 也相依所有標頭檔：改了 .h 會自動重編
lib/%.o: lib/%.c $(HEADERS)
	$(CC) $(CFLAGS) -c $< -o $@

bin/server: $(SERVER_SRCS) $(SERVER_HDRS) $(LIB) $(HEADERS) | bin
	$(CC) $(CFLAGS) $(SERVER_SRCS) -o $@ $(LDLIBS)

bin/client: $(CLIENT_SRCS) $(CLIENT_HDRS) $(LIB) $(HEADERS) | bin
	$(CC) $(CFLAGS) -Iclient $(CLIENT_SRCS) -o $@ $(LDLIBS)

# 整合測試用：同一份 server 原始碼另外編一個「不加鎖」版本，
# 這樣整合測試不用 make clean 來回切換，正常版的 bin/server 也不會被蓋掉
bin/server-nolock: $(SERVER_SRCS) $(SERVER_HDRS) $(LIB) $(HEADERS) | bin
	$(CC) $(CFLAGS) -DNO_LOCK $(SERVER_SRCS) -o $@ $(LDLIBS)

# 「| bin」是 order-only 相依：只要求資料夾存在，資料夾的修改時間變了不會害程式重編
bin bin/tests bin/tools:
	mkdir -p $@

# 每個單元測試都連結 libcommon.a
bin/tests/%: tests/unit/%.c $(LIB) $(HEADERS) $(CLIENT_HDRS) | bin/tests
	$(CC) $(CFLAGS) -Iclient $< -o $@ $(LDLIBS)

# 依序執行每個測試，任何一個回傳非 0 就 exit 1，讓 make 失敗
test: $(UNIT_BINS)
	@for t in $(UNIT_BINS); do \
		echo ""; \
		echo "===== $$t ====="; \
		./$$t || exit 1; \
	done
	@echo ""
	@echo "===== 全部測試通過 ====="

# ---------- 測試用輔助程式 ----------
tools: $(TOOL_BINS)

# 舊的目標名稱（HANDOFF-A-lib 寫的 make fake），保留下來當別名
fake: tools

bin/tools/fake_server: tests/tools/fake_server.c $(LIB) $(HEADERS) | bin/tools
	$(CC) $(CFLAGS) $< -o $@ $(LDLIBS)

bin/tools/probe: tests/tools/probe.c $(LIB) $(HEADERS) | bin/tools
	$(CC) $(CFLAGS) $< -o $@ $(LDLIBS)

bin/tools/menu_main: tests/tools/menu_main.c client/menu.c $(LIB) $(HEADERS) $(CLIENT_HDRS) | bin/tools
	$(CC) $(CFLAGS) -Iclient tests/tools/menu_main.c client/menu.c -o $@ $(LDLIBS)

# ---------- 整合測試、Demo、吞吐量比較 ----------
itest: all tools bin/server-nolock
	bash tests/integration/run_itest.sh

demo: all tools
	bash tests/demo/run_demo.sh "$(DEMO_OUT)"

bench: all
	bash tests/demo/bench_workers.sh "$(BENCH_OUT)"

clean:
	rm -f lib/*.o lib/*.a
	rm -rf bin
