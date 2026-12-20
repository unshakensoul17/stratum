#!/usr/bin/env bash
set -euo pipefail
export LC_ALL=C
output=${1:-corpus}
mkdir -p "$output"
output="$(realpath "$output")"
scratch="$(mktemp -d "$output/.fetch-XXXXXX")"
trap 'rm -r -- "$scratch"' EXIT

fetch() {
    local name=$1 url=$2 sha=$3
    curl --fail --silent --show-error --location "$url" -o "$scratch/$name"
    printf '%s  %s\n' "$sha" "$name" >> "$scratch/archives.sha256"
}
fetch canterbury.tar.gz https://corpus.canterbury.ac.nz/resources/cantrbry.tar.gz f140e8a5b73d3f53198555a63bfb827889394a42f20825df33c810c3d5e3f8fb
fetch large.tar.gz https://corpus.canterbury.ac.nz/resources/large.tar.gz 7df00ff4cb8c9ce4187d9fa4100aa88208a72d9a227e3cd8bab23b71971eaf41
fetch calgary.tar.gz https://corpus.canterbury.ac.nz/resources/calgary.tar.gz e109eebdc19c5cee533c58bd6a49a4be3a77cc52f84ba234a089148a4f2093b7
fetch silesia.zip https://sun.aei.polsl.pl/~sdeor/corpus/silesia.zip 0626e25f45c0ffb5dc801f13b7c82a3b75743ba07e3a71835a41e3d9f63c77af
(cd "$scratch" && sha256sum -c archives.sha256)
for corpus in canterbury large calgary silesia; do
    mkdir "$scratch/$corpus"
    if [[ "$corpus" == silesia ]]; then
        unzip -q "$scratch/$corpus.zip" -d "$scratch/$corpus"
    else
        tar -xzf "$scratch/$corpus.tar.gz" -C "$scratch/$corpus"
    fi
    (
        cd "$scratch/$corpus"
        find . -type f -print0 | sort -z | xargs -0 sha256sum > "$scratch/$corpus.members.sha256"
        find . -type f -print0 | sort -z | xargs -0 cat > "$scratch/$corpus.pages"
    )
    mv -- "$scratch/$corpus.pages" "$scratch/$corpus.members.sha256" "$output/"
done
(cd "$output" && sha256sum ./*.pages) > "$scratch/pages.sha256"
mv -- "$scratch/archives.sha256" "$scratch/pages.sha256" "$output/"
