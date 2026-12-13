#!/bin/sh
# Cross build of the front end library (src/phy/fe, fart/fe.h, fart/rf.h)
# for the Cortex-M33 of the LinHT, as its firmware builds it: single
# precision FPU, hard float ABI, no vector kernels.
#
#   scripts/fe-m33/build.sh [OUTDIR]        (default build/fe-m33)
#
# It fails when a file does not compile with -Wdouble-promotion and
# -Wfloat-conversion as errors, or when the objects call malloc() or
# another allocator, stdio, a double function of libm or a soft double
# routine of the compiler (__aeabi_d*). It writes libfartfe.a, links
# probe.c (every function of the library, --gc-sections) and prints the
# size of the code, the constants and the zeroed data of the front end,
# against the 128 KiB of code TCM and the 108 KiB of data TCM.
set -eu
cd "$(dirname "$0")/../.."
OUT=${1:-build/fe-m33}
CC=${CROSS_COMPILE:-arm-none-eabi-}gcc
NM=${CROSS_COMPILE:-arm-none-eabi-}nm
AR=${CROSS_COMPILE:-arm-none-eabi-}ar
CPU="-mcpu=cortex-m33 -mthumb -mfpu=fpv5-sp-d16 -mfloat-abi=hard"
CFLAGS="$CPU -std=gnu11 -O2 -ffunction-sections -fdata-sections \
  -Wall -Wextra -Wshadow -Wno-unused-parameter \
  -Wdouble-promotion -Wfloat-conversion -Werror \
  -DFART_PHY_NO_VECTOR -ffp-contract=off -Iinclude"
mkdir -p "$OUT/obj"
rm -f "$OUT"/obj/*.o "$OUT/libfartfe.a"
$CC --version | head -1
for f in src/phy/fe/*.c; do
    $CC $CFLAGS -c "$f" -o "$OUT/obj/$(basename "$f" .c).o"
done
$AR rcs "$OUT/libfartfe.a" "$OUT"/obj/*.o

# What the library calls from outside: the memory functions of libc, the
# float functions of libm and the integer and complex helpers of libgcc
# are allowed.
$NM --defined-only -g "$OUT"/obj/*.o | awk 'NF == 3 { print $3 }' | sort -u \
    > "$OUT/defined.txt"
$NM -u "$OUT"/obj/*.o | awk 'NF == 2 { print $2 }' | sort -u |
    comm -23 - "$OUT/defined.txt" > "$OUT/undefined.txt"
bad=$(grep -E '^(malloc|calloc|realloc|free|_malloc_r|_free_r|printf|fprintf|sprintf|snprintf|puts|putchar|fwrite|abort|exit|__aeabi_d.*|__aeabi_[a-z0-9]*2d|__aeabi_d2.*|__extendsfdf2|__truncdfsf2|sin|cos|tan|exp|log|log10|pow|sqrt|atan2|floor|ceil|round|lround|fabs|erfc|hypot)$' \
      "$OUT/undefined.txt" || true)
if [ -n "$bad" ]; then
    echo "front end calls what it must not:" >&2
    echo "$bad" >&2
    exit 1
fi
echo "external symbols: $(tr '\n' ' ' < "$OUT/undefined.txt")"

# Link the probe without start files and sum the sections of the
# library, of libm and of libgcc in the map.
$CC $CFLAGS -c scripts/fe-m33/probe.c -o "$OUT/probe.o"
cat > "$OUT/mem.c" <<'MEM'
#include <stddef.h>
#include <stdint.h>
uint8_t fe_mem[1], cond_mem[1], en_mem[1], txc_mem[1], mod_mem[1];
volatile size_t fe_size;
volatile uint32_t profile;
volatile int32_t raw[256], txraw[256];
MEM
$CC $CFLAGS -c "$OUT/mem.c" -o "$OUT/mem.o"
$CC $CPU -specs=nano.specs -nostartfiles -Wl,--entry=main -Wl,--gc-sections \
    -Wl,-Map="$OUT/probe.map" -o "$OUT/probe.elf" \
    "$OUT/probe.o" "$OUT/mem.o" "$OUT/libfartfe.a" -lm -lc -lgcc
python3 - "$OUT/probe.map" <<'PY'
import re, sys
parts = ("fe", "libm", "libc", "libgcc")
size = {k: {p: 0 for p in parts} for k in ("text", "rodata", "data", "bss")}
def add(sec, n, obj):
    who = ("fe" if "libfartfe.a" in obj else "libm" if "/libm" in obj
           else "libc" if "/libc" in obj else "libgcc" if "libgcc" in obj
           else None)
    kind = next((k for k in size if sec.startswith("." + k)), None)
    if who and kind:
        size[kind][who] += n
name = None
for line in open(sys.argv[1]):
    s = line.rstrip()
    m = re.match(r"^ (\.\S+)\s+0x[0-9a-f]+\s+0x([0-9a-f]+)\s+(\S+)$", s)
    if m:
        add(m.group(1), int(m.group(2), 16), m.group(3))
        name = None
        continue
    m = re.match(r"^ (\.\S+)$", s)
    if m:
        name = m.group(1)
        continue
    m = re.match(r"^\s+0x[0-9a-f]+\s+0x([0-9a-f]+)\s+(\S+)$", s)
    if m and name:
        add(name, int(m.group(1), 16), m.group(2))
    name = None
print("part,text,rodata,data,bss")
for p in parts:
    print(f"{p},{size['text'][p]},{size['rodata'][p]},{size['data'][p]},{size['bss'][p]}")
code = sum(sum(size[k].values()) for k in ("text", "rodata", "data"))
ram = sum(sum(size[k].values()) for k in ("data", "bss"))
print(f"code TCM: {code} of 131072 bytes ({100 * code / 131072:.1f} %)")
print(f"data TCM, static data: {ram} of 110592 bytes; each front end "
      "takes the block that fart_fe_mem_size() names")
PY

# The block of each front end, from the same sources built for the host.
HOSTCC=${HOSTCC:-cc}
$HOSTCC -std=gnu11 -O1 -DFART_PHY_NO_VECTOR -Iinclude -o "$OUT/memsize" \
    scripts/fe-m33/memsize.c src/phy/fe/*.c -lm
echo "front end blocks (host, bytes):"
"$OUT/memsize"
