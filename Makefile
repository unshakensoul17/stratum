CC      := gcc
CFLAGS  := -O3 -march=native -Wall -Wextra
LDFLAGS := -lzstd -lpthread

.PHONY: all test clean

all: libhybmem.a test_hybmem test_sharded hybmem-nbd hybmem-ublk bench_vs_zram bench_silesia bench_superpage

hybmem.o: hybmem.c hybmem.h
	$(CC) $(CFLAGS) -c hybmem.c -o hybmem.o

hybmem_sharded.o: hybmem_sharded.c hybmem_sharded.h hybmem.h
	$(CC) $(CFLAGS) -c hybmem_sharded.c -o hybmem_sharded.o

libhybmem.a: hybmem.o hybmem_sharded.o
	ar rcs libhybmem.a hybmem.o hybmem_sharded.o

test_hybmem: test_hybmem.c libhybmem.a hybmem.h
	$(CC) $(CFLAGS) test_hybmem.c libhybmem.a -lzstd -lpthread -o test_hybmem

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

test: test_hybmem test_sharded hybmem-nbd hybmem-ublk
	./test_hybmem
	./test_sharded
	./hybmem-nbd --selftest
	./hybmem-ublk --selftest

clean:
	rm -f *.o libhybmem.a test_hybmem test_sharded hybmem-nbd hybmem-ublk bench_vs_zram bench_silesia bench_superpage
