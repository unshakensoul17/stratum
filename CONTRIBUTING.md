# Contributing to memlab / hybmem

Thank you for helping improve **hybmem**. Every performance or compression claim in this repo must be backed by reproducible, un-sugarcoated measurements.

## Ground Rules
1. **No benchmark gaming:** Always report both `effective_ratio` (payload-only) and `total_ram_ratio` (including metadata, arena fragmentation, and hot-cache RAM). Match ZSTD frame-header flags on baselines.
2. **Verify byte-for-byte:** Every new codec, eviction policy, or storage tier must pass full round-trip `memcmp` verification under `ASan + UBSan`.
3. **VM first for kernel code:** Never recommend `insmod` on a daily machine before testing inside `vm/hard_test_vm.sh`.

## Local Checks Before Submitting a PR
```bash
make clean all test
gcc -O2 -g -fsanitize=address,undefined hybmem.c test_hybmem.c -lzstd -lpthread -o test_hybmem_asan
./test_hybmem_asan && rm -f test_hybmem_asan
```

If you have `/dev/kvm` and a readable kernel image at `vm/vmlinuz`:
```bash
./vm/hard_test_vm.sh
```

## Areas Welcoming Help
- Testing `hybmem` across ARM64, AMD Zen, and newer Intel CPUs (AVX2/AVX-512 vs SSE4.2)
- Adding Silesia 202 MiB corpus results from a reproducible mirror
- Patching Linux `zram` backend registration to allow pluggable `scomp_alg` modules (`hybmem_hybrid` / `hybmem_lzav`)
- Exploring asymmetric codecs (`LZAV HI`, `misa77`, `ZXC`) strictly on cold 256 KB SSD spill segments
