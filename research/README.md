# Stratum research artifact

The question is whether two cheap page-level decisions, sampling distinct bytes and encoding sparse word deltas, improve the throughput–memory trade-off over ordinary page codecs. The effect is expected to depend on page structure and baseline codec. Dense file blocks and stressed anonymous memory are separate workloads.

## Reproduce the userspace experiment

On Debian or Ubuntu, install GCC, Make, libzstd-dev, liblz4-dev, zlib1g-dev, curl and unzip. Record package versions if running outside a managed release image.

```sh
make clean
make -j2 all research
make test
research/fetch_corpora.sh corpus
STRATUM_CPU=0 STRATUM_TRIALS=5 research/run.sh research-results \
    canterbury=corpus/canterbury.pages large=corpus/large.pages \
    calgary=corpus/calgary.pages silesia=corpus/silesia.pages
```

Use a CPU in the process's allowed affinity and an idle machine with a stable frequency policy. For a quick smoke run, set `STRATUM_TRIALS=1` and omit the files. The runner always includes three documented deterministic synthetic inputs. The corpus setup checks archive SHA256 and records per-file hashes and sorted concatenation order. Each concatenation is padded once to 4 KiB. This differs from the historical file-by-file benchmark. The CSV and provenance are published only after all trials succeed. Keep stdout/stderr, the generated archive and member manifests, and the full results directory with every reported result.

### Metrics and controls

- Standalone LZ4, LZAV 7.2 and Zstandard 1/−2 apply the same 4 KiB input, shared fixed read indices and raw fallback; Stratum workflows use the same logical pages. The write timer includes per-page allocation and copy. Every stored page is read and checked byte for byte before measurement. Repeated configurations run in fresh processes with one codec warm-up and a read-trace warm-up.
- The two principal outcomes are sustained serial write throughput and logical capacity divided by observed process RSS delta. Report random-read p50, p95, p99 and maximum alongside throughput, sampled CPU time, modeled bytes and raw payload. RSS delta measures the observing process and includes warm workspace and allocator behavior. Buffered spill page cache is outside process RSS. The stored/payload ratio of a spill run is a RAM-placement metric.
- The experiment changes one fast path at a time and includes two paired ablations. The dedup-disabled path skips hash operations while keeping the allocation so timing and allocated-memory effects can be separated. An 80%-to-10%-of-addresses trace compares the raw hot cache, fixed-class arena and spill separately with the unmodified path.
- The gate uses the same four-stripe sample as the engine. `gate.csv` records confusion counts per corpus, threshold and codec. Truth is whether that codec saves at least 1 or 512 bytes. Report the denominators: sensitivity among low-gain pages and false bypass among pages meeting the gain threshold. These measurements establish classifier behavior, not end-to-end swap gains.
- Report medians and per-trial distributions. For a formal comparison use independent machine-run blocks, rotate order, and report paired effect sizes with uncertainty. Five same-session repetitions indicate run-to-run variability rather than generalization across machines. Do not tune threshold or policy on an input used as a holdout.

### Publication-grade kernel study still required

1. Fix the experimental protocol before collection. Choose a primary kernel outcome, such as wall time at a fixed whole-system resident-memory budget, and predeclare a meaningful effect size and an allowed integrity/failure rate. Set equal logical capacity, physical RAM and backing-drive policy.
2. Publish a guest image or exact kernel/configuration/build hashes. Compare stock zram LZ4, stock zram Zstandard, zswap and the standalone driver in separate isolated guests with matching swap priorities, inputs and pressure. Include app execution time, device and VM swap traffic, actual slab backing, and physical storage telemetry where available. Report TCG and hardware-accelerated trials separately.
3. Use public held-out page traces representative of applications and at least two hardware classes. Release raw trial files, dropped-trial reasons and diagnostic logs. Test reclaim, repeated pressure and allocation or I/O failures before treating any configuration as deployable.
4. Attribute BaseZero to the base-delta family, the raw hot cache to its Clock/SIEVE lineage, and tiering to prior compressed caching and Linux zram/zswap. The research contribution to test is the page-level decision policy and its measured transfer to real workloads. [BΔI](https://doi.org/10.1145/2370816.2370870), [SIEVE](https://www.usenix.org/system/files/nsdi24-zhang-yazhuo.pdf), [zram](https://docs.kernel.org/admin-guide/blockdev/zram.html), [zswap](https://docs.kernel.org/admin-guide/mm/zswap.html)

The repository includes historical measurements. This protocol does not relabel them as results from the current runner or use them as evidence of a native advantage over Linux.
