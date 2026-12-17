CC = gcc
CFLAGS = -std=c11 -Wall -Wextra -pthread -D_POSIX_C_SOURCE=200809L -MMD -MP
CPPFLAGS = -Iprotocol -Ilibrary
LDLIBS = -pthread -lrt
LIBS = build/libprotocol.a build/libcommon.a

.PHONY: all test benchmark benchmark-heavy benchmark-extreme benchmark-million clean
all: build/server build/client

build/obj:
	mkdir -p $@

build/obj/%.o: protocol/%.c | build/obj
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

build/obj/%.o: library/%.c | build/obj
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

build/obj/%.o: server/%.c | build/obj
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

build/obj/%.o: client/%.c | build/obj
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

build/libprotocol.a: build/obj/protocol.o
	ar rcs $@ $<

build/libcommon.a: build/obj/common.o
	ar rcs $@ $<

build/server: build/obj/server.o $(LIBS)
	$(CC) $^ $(LDLIBS) -o $@

build/client: build/obj/client.o $(LIBS)
	$(CC) $^ $(LDLIBS) -o $@

test:
	python3 tests/test_all.py

benchmark benchmark-heavy benchmark-extreme benchmark-million: all
	python3 tests/test_all.py $@

clean:
	rm -rf build

-include build/obj/*.d
