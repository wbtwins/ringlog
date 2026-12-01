CC      ?= cc
CFLAGS  ?= -std=c99 -O2 -Wall -Wextra -pedantic
SHARDS  ?= 1

BINS = test bench example example_embedded example_rotation

all: $(BINS)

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

check: test
	./test

clean:
	rm -f $(BINS) *.o example.log example_rotation.log example_rotation.log.*

.PHONY: all check clean
