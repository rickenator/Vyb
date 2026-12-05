#!/usr/bin/env bash
set -euo pipefail

if [[ $(uname -s) != Linux ]]; then
    exit 0
fi

root=$(git -C "$(dirname "$0")" rev-parse --show-toplevel)
compiler=${1:-$root/build/vyb}
scratch=$(mktemp -d)
trap 'rm -rf -- "$scratch"' EXIT

cat >"$scratch/probe.c" <<'C'
#include <fcntl.h>
#include <unistd.h>

int aot_libc_probe(void) {
    int fd = open("/dev/null", O_RDONLY);
    if (fd < 0) return 1;
    return close(fd) == 0 ? 0 : 2;
}
C

cat >"$scratch/probe.vyb" <<'VYB'
extern "C" {
    aot_libc_probe()<CInt>
}

share(all)
open(path<CString>, mode<CInt>)<CInt> -> { return -33 }

share(all)
close(fd<CInt>)<CInt> -> { return -34 }

main()<Int> -> {
    freedom { return aot_libc_probe() as Int }
}
VYB

cc -shared -fPIC "$scratch/probe.c" -o "$scratch/libaot_libc_probe.so"
"$compiler" "$scratch/probe.vyb" --compile "$scratch/library.o"
readelf --symbols --wide "$scratch/library.o" | grep -E "GLOBAL +DEFAULT.* (open|close)$" >"$scratch/object-exports"
[[ $(wc -l <"$scratch/object-exports") == 2 ]]
"$compiler" "$scratch/probe.vyb" --build "$scratch/probe" --link "$scratch/libaot_libc_probe.so"
nm -D --defined-only "$scratch/probe" >"$scratch/executable-exports"
if grep -Eq " (open|close)$" "$scratch/executable-exports"; then
    printf "%s\n" "The executable exposes symbols that interpose libc." >&2
    exit 1
fi
"$scratch/probe"
