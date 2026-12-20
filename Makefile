CC      := gcc
CFLAGS  := -O3 -march=native -Wall -Wextra
LDFLAGS := -lzstd -lpthread
LZ4_CFLAGS ?=
LZ4_LIBS ?= -llz4

.PHONY: all test clean research

all: libhybmem.a test_hybmem test_faults test_sharded hybmem-nbd hybmem-ublk bench_vs_zram bench_silesia bench_superpage

hybmem.o: hybmem.c hybmem.h hybmem_entropy.h lzav.h
	$(CC) $(CFLAGS) -c hybmem.c -o hybmem.o

hybmem_sharded.o: hybmem_sharded.c hybmem_sharded.h hybmem.h
	$(CC) $(CFLAGS) -c hybmem_sharded.c -o hybmem_sharded.o

libhybmem.a: hybmem.o hybmem_sharded.o
	ar rcs libhybmem.a hybmem.o hybmem_sharded.o

test_hybmem: test_hybmem.c libhybmem.a hybmem.h
	$(CC) $(CFLAGS) test_hybmem.c libhybmem.a -lzstd -lpthread -o test_hybmem

test_faults: test_faults.c libhybmem.a hybmem.h
	$(CC) $(CFLAGS) test_faults.c libhybmem.a $(LDFLAGS) -Wl,--wrap=malloc -o test_faults

test_sharded: test_sharded.c libhybmem.a hybmem_sharded.h hybmem.h
	$(CC) $(CFLAGS) test_sharded.c libhybmem.a -lzstd -lpthread -o test_sharded

hybmem-nbd: hybmem_nbd.c libhybmem.a hybmem.h
	$(CC) $(CFLAGS) hybmem_nbd.c libhybmem.a $(LDFLAGS) -o hybmem-nbd

hybmem-ublk: hybmem_ublk.c libhybmem.a hybmem.h
	$(CC) $(CFLAGS) hybmem_ublk.c libhybmem.a $(LDFLAGS) -o hybmem-ublk

bench_vs_zram: bench_vs_zram.c libhybmem.a hybmem.h
	$(CC) $(CFLAGS) bench_vs_zram.c libhybmem.a -lzstd -lpthread -o bench_vs_zram

bench_silesia: bench_silesia.c libhybmem.a hybmem.h
	$(CC) $(CFLAGS) bench_silesia.c libhybmem.a -lzstd -lz -lpthread -o bench_silesia

bench_superpage: bench_superpage.c
	$(CC) $(CFLAGS) bench_superpage.c -lzstd -o bench_superpage

test: test_hybmem test_faults test_sharded hybmem-nbd hybmem-ublk
	./test_hybmem
	./test_faults
	./test_sharded
	./hybmem-nbd --selftest
	@./hybmem-ublk --selftest; rc=$$?; \
	if [ $$rc -eq 77 ]; then echo 'SKIP: host io_uring unavailable'; else exit $$rc; fi

research: research/page_bench research/gate_roc

research/page_bench: research/page_bench.c libhybmem.a lzav.h
	$(CC) $(CFLAGS) -I. $(LZ4_CFLAGS) $< libhybmem.a $(LDFLAGS) $(LZ4_LIBS) -o $@

research/gate_roc: research/gate_roc.c hybmem_entropy.h lzav.h
	$(CC) $(CFLAGS) -I. $(LZ4_CFLAGS) $< $(LDFLAGS) $(LZ4_LIBS) -o $@

clean:
	rm -f research/page_bench research/gate_roc *.o libhybmem.a test_hybmem test_faults test_sharded hybmem-nbd hybmem-ublk bench_vs_zram bench_silesia bench_superpage
