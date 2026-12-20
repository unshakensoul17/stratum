CC      := gcc
CFLAGS  := -O3 -march=native -Wall -Wextra
LDFLAGS := -lzstd -lpthread

.PHONY: all test clean

all: libhybmem.a test_hybmem hybmem-nbd bench_vs_zram

hybmem.o: hybmem.c hybmem.h
	$(CC) $(CFLAGS) -c hybmem.c -o hybmem.o

libhybmem.a: hybmem.o
	ar rcs libhybmem.a hybmem.o

test_hybmem: test_hybmem.c libhybmem.a hybmem.h
	$(CC) $(CFLAGS) test_hybmem.c libhybmem.a -lzstd -o test_hybmem

hybmem-nbd: hybmem_nbd.c libhybmem.a hybmem.h
	$(CC) $(CFLAGS) hybmem_nbd.c libhybmem.a $(LDFLAGS) -o hybmem-nbd

bench_vs_zram: bench_vs_zram.c libhybmem.a hybmem.h
	$(CC) $(CFLAGS) bench_vs_zram.c libhybmem.a -lzstd -o bench_vs_zram

test: test_hybmem hybmem-nbd
	./test_hybmem
	./hybmem-nbd --selftest

clean:
	rm -f *.o libhybmem.a test_hybmem hybmem-nbd
