#!/usr/bin/env bash
set -euo pipefail
export LC_ALL=C

root="$(cd "$(dirname "$0")/.." && pwd)"
output=${1:-research-results}
if (($#)); then shift; fi
mkdir -p "$output"
output="$(realpath "$output")"
trials=${STRATUM_TRIALS:-5}
[[ "$trials" =~ ^[1-9][0-9]*$ ]] || { echo 'STRATUM_TRIALS must be positive' >&2; exit 2; }
scratch="$(mktemp -d "$output/.stratum-XXXXXX")"
trap 'rm -r -- "$scratch"' EXIT
variants=(hybmem lz4 lzav zstd1 zstd-2 hyb-zstd no-entropy no-basezero no-zero no-dedup no-entropy+no-basezero no-zero+no-dedup)
datasets=(mixed structured random "$@")
pin=()
if [[ -n "${STRATUM_CPU:-}" ]]; then pin=(taskset -c "$STRATUM_CPU"); fi

{
    git -C "$root" log -1 --format='commit=%H'
    git -C "$root" status --short
    date -u
    uname -a
    lscpu
    gcc --version
    pkg-config --modversion libzstd liblz4 || true
    sha256sum "$root/research/page_bench" "$root/research/gate_roc"
    printf 'trials=%s\nrequested_cpu=%s\n' "$trials" "${STRATUM_CPU:-scheduler}"
    for f in /sys/fs/cgroup/cpu.max /sys/fs/cgroup/memory.max; do
        if [[ -r "$f" ]]; then printf '%s=%s\n' "$f" "$(cat "$f")"; fi
    done
} > "$scratch/environment.txt"

printf 'dataset,variant,locality,trial,pages,reads,payload_ram_bytes,model_bytes,rss_kib,rss_delta_kib,put_MB_s,get_MB_s,put_cpu_pct,get_cpu_pct,put_p50_ns,put_p95_ns,put_p99_ns,put_max_ns,get_p50_ns,get_p95_ns,get_p99_ns,get_max_ns,hot_hits,hot_misses,spill_pwrite_bytes,spill_pread_bytes,zero_pages,dedup_pages,basezero_pages,raw_pages,read_checksum\n' > "$scratch/pages.csv"
printf 'dataset,codec,min_distinct,min_saved_bytes,pages,true_bypass,false_bypass,true_keep,false_keep\n' > "$scratch/gate.csv"
: > "$scratch/inputs.sha256"
declare -A input_paths=()
for dataset in "${datasets[@]}"; do
    name=${dataset%%=*}
    [[ "$name" =~ ^[a-zA-Z0-9_.-]+$ && ! "${input_paths[$name]+set}" ]] ||
        { echo "Invalid or repeated dataset label: $name" >&2; exit 2; }
    path=$name
    if [[ "$dataset" == *=* ]]; then
        path=$(realpath "${dataset#*=}")
        [[ -f "$path" && -s "$path" ]] || { echo "Input absent or empty: $path" >&2; exit 2; }
        sha256sum "$path" >> "$scratch/inputs.sha256"
        "${pin[@]}" "$root/research/gate_roc" "$path" |
            sed "s/^/$name,/" >> "$scratch/gate.csv"
    elif [[ "$name" != mixed && "$name" != structured && "$name" != random ]]; then
        echo 'Use label=/path/to/input for corpus inputs' >&2
        exit 2
    fi
    input_paths[$name]=$path
done

for ((trial=1; trial<=trials; trial++)); do
    for dataset in "${datasets[@]}"; do
        name=${dataset%%=*}
        path=${input_paths[$name]}
        for ((i=0; i<${#variants[@]}; i++)); do
            variant=${variants[(i+trial-1)%${#variants[@]}]}
            feature=off
            case "$variant" in
                hyb-zstd) feature=zstd ;;
                no-*) feature=$variant ;;
            esac
            "${pin[@]}" "$root/research/page_bench" "$path" "$name" "$variant" uniform "$trial" "$scratch/spill" "$feature" >> "$scratch/pages.csv"
        done
        for feature in off hot arena spill; do
            "${pin[@]}" "$root/research/page_bench" "$path" "$name" "option-$feature" 80-20 "$trial" "$scratch/spill" "$feature" >> "$scratch/pages.csv"
        done
    done
done
for file in environment.txt pages.csv inputs.sha256 gate.csv; do
    mv -- "$scratch/$file" "$output/$file"
done
printf 'Verified trial results in %s\n' "$output"
