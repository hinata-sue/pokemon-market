# ============================================================
# 寶可夢交易所 Makefile（A 負責）
#
#   make            編出 lib/libcommon.a；server/main.c 存在才編 bin/server，client/main.c 存在才編 bin/client
#   make test       編譯並執行 tests/ 裡所有 test_*.c，任何一個失敗 make 就失敗
#   make fake       編譯假伺服器與選單測試程式（tests/fake_server.c、tests/menu_main.c 存在時）
#   make clean      清掉所有編譯產物
#   make NO_LOCK=1  加上 -DNO_LOCK，編出不加鎖的對照版（切換前要先 make clean）
#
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

# ---------- 測試 ----------
# 測試程式編到 bin/tests/，因為 .gitignore 已經排除 bin/，執行檔不會被 commit
TEST_SRCS := $(wildcard tests/test_*.c)
TEST_BINS := $(patsubst tests/%.c,bin/tests/%,$(TEST_SRCS))

# .PHONY：這些名字不是檔案，而是「動作」，每次都要執行
.PHONY: all test fake clean

all: $(TARGETS)

# 把所有 .o 打包成靜態函式庫。$@ = 目標（lib/libcommon.a），$^ = 所有相依檔案（那些 .o）
$(LIB): $(LIB_OBJS)
	ar rcs $@ $^

# 每個 lib/*.c 編成 lib/*.o。$< = 第一個相依檔案（那個 .c）
# 也相依所有標頭檔：改了 .h 會自動重編
lib/%.o: lib/%.c $(HEADERS)
	$(CC) $(CFLAGS) -c $< -o $@

bin/server: $(SERVER_SRCS) $(SERVER_HDRS) $(LIB) | bin
	$(CC) $(CFLAGS) $(SERVER_SRCS) -o $@ $(LDLIBS)

bin/client: $(CLIENT_SRCS) $(CLIENT_HDRS) $(LIB) | bin
	$(CC) $(CFLAGS) -Iclient $(CLIENT_SRCS) -o $@ $(LDLIBS)

# 「| bin」是 order-only 相依：只要求資料夾存在，資料夾的修改時間變了不會害程式重編
bin bin/tests:
	mkdir -p $@

# 每個測試程式都連結 libcommon.a
bin/tests/%: tests/%.c $(LIB) $(HEADERS) $(CLIENT_HDRS) | bin/tests
	$(CC) $(CFLAGS) $< -o $@ $(LDLIBS)

# 依序執行每個測試，任何一個回傳非 0 就 exit 1，讓 make 失敗
test: $(TEST_BINS)
	@for t in $(TEST_BINS); do \
		echo ""; \
		echo "===== $$t ====="; \
		./$$t || exit 1; \
	done
	@echo ""
	@echo "===== 全部測試通過 ====="

# ---------- 選單測試用的輔助程式（步驟 9 才會用到） ----------
FAKE_BINS :=
ifneq ($(wildcard tests/fake_server.c),)
FAKE_BINS += bin/fake_server
endif
ifneq ($(wildcard tests/menu_main.c),)
FAKE_BINS += bin/menu_main
endif

fake: $(FAKE_BINS)

bin/fake_server: tests/fake_server.c $(LIB) $(HEADERS) | bin
	$(CC) $(CFLAGS) $< -o $@ $(LDLIBS)

bin/menu_main: tests/menu_main.c client/menu.c $(LIB) $(HEADERS) $(CLIENT_HDRS) | bin
	$(CC) $(CFLAGS) -Iclient tests/menu_main.c client/menu.c -o $@ $(LDLIBS)

clean:
	rm -f lib/*.o lib/*.a
	rm -rf bin
