CC      ?= cc
CFLAGS  ?= -std=c99 -O2 -Wall -Wextra -pedantic
AR      ?= ar
PREFIX  ?= /usr/local
DESTDIR ?=
SHARDS  ?= 1

LIB     = libringlog.a
LIBOBJ  = ringlog.o ringlog_config.o
BINS    = test bench example example_embedded example_rotation test_config_json

all: $(LIB) $(BINS)

# ---------- 静态库 ----------
$(LIB): $(LIBOBJ)
	$(AR) rcs $@ $^

ringlog.o: ringlog.c ringlog.h
	$(CC) $(CFLAGS) -c ringlog.c -o $@

ringlog_config.o: ringlog_config.c ringlog_config.h ringlog.h
	$(CC) $(CFLAGS) -c ringlog_config.c -o $@

# ---------- 示例与测试 ----------
test: test.c ringlog.c ringlog.h
	$(CC) $(CFLAGS) -pthread -DRINGLOG_SHARDS=$(SHARDS) -o $@ test.c ringlog.c

bench: bench.c ringlog.c ringlog.h
	$(CC) $(CFLAGS) -pthread -DRINGLOG_SHARDS=$(SHARDS) -o $@ bench.c ringlog.c

example: example.c ringlog.c ringlog.h
	$(CC) $(CFLAGS) -pthread -o $@ example.c ringlog.c

example_embedded: example_embedded.c ringlog.c ringlog.h
	$(CC) $(CFLAGS) -o $@ example_embedded.c ringlog.c

example_rotation: example_rotation.c ringlog.c ringlog.h
	$(CC) $(CFLAGS) -pthread -o $@ example_rotation.c ringlog.c

test_config_json: test_config_json.c $(LIB)
	$(CC) $(CFLAGS) -o $@ test_config_json.c -L. -lringlog

# ---------- 安装 ----------
install: $(LIB)
	install -d $(DESTDIR)$(PREFIX)/include
	install -d $(DESTDIR)$(PREFIX)/lib
	install -d $(DESTDIR)$(PREFIX)/etc
	install -m 644 ringlog.h        $(DESTDIR)$(PREFIX)/include/
	install -m 644 ringlog_config.h $(DESTDIR)$(PREFIX)/include/
	install -m 644 $(LIB)           $(DESTDIR)$(PREFIX)/lib/
	install -m 644 ringlog.json     $(DESTDIR)$(PREFIX)/etc/ringlog.json
	@echo "installed: $(DESTDIR)$(PREFIX)/{include/ringlog.h,include/ringlog_config.h,lib/$(LIB),etc/ringlog.json}"

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/include/ringlog.h
	rm -f $(DESTDIR)$(PREFIX)/include/ringlog_config.h
	rm -f $(DESTDIR)$(PREFIX)/lib/$(LIB)
	rm -f $(DESTDIR)$(PREFIX)/etc/ringlog.json

check: test test_config_json
	./test
	./test_config_json

clean:
	rm -f $(BINS) $(LIB) $(LIBOBJ) *.o
	rm -f example.log example_rotation.log example_rotation.log.*

.PHONY: all check clean install uninstall
