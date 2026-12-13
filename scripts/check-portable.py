#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""
check-portable: the algorithm libraries use the C standard library only.

    check-portable.py NM ARCHIVE...    check the static libraries
    check-portable.py --self-test      check the checker

The libraries fart_fe, fart_phy, fart_dsp, fart_mac, fart_net and
fart_crypto hold the PHY, the MAC and the IP adaptation. They read no
clock and call no operating system, so that they build for any target
with a C library, and everything that needs Linux lives in the radio
backends, the monitor and fartd. This check reads the symbols of the
built archives with nm and fails on a function or object that the
objects use and that neither the libraries themselves nor the C11
standard library define (an open(), a clock_gettime(), an ioctl()).

Names reserved for the implementation (two underscores, or an underscore
and a capital) are not checked: the compiler and the C library make them
(__errno_location, __stack_chk_fail, __asan_*, __isoc23_strtol). GCC
turns sin() and cos() of the same argument into sincos(), and Clang
turns a memcmp() whose result is only compared with zero into bcmp();
both are allowed for the same reason.

The one exception is the file part of fart_crypto (crypto.c): it reads
and writes the key files and calls getrandom(). The frame cryptography
in the same file uses Monocypher only.
Python 3 standard library only. Exit status 0 = clean, 1 = violations.
"""
import os
import re
import subprocess
import sys

# Objects that may call the operating system, with the reason.
EXCEPTIONS = {
    "libfart_crypto.a(crypto.c.o)": "key files and getrandom() of fart_crypto",
}

# Functions and objects of the C11 standard library (ISO/IEC 9899:2011,
# clause 7, without Annex K), as far as a library of FART can use them.
C11 = set("""
assert
isalnum isalpha isblank iscntrl isdigit isgraph islower isprint ispunct
isspace isupper isxdigit tolower toupper
errno
feclearexcept fegetexceptflag feraiseexcept fesetexceptflag fetestexcept
fegetround fesetround fegetenv feholdexcept fesetenv feupdateenv
imaxabs imaxdiv strtoimax strtoumax wcstoimax wcstoumax
localeconv setlocale
acos acosf acosl asin asinf asinl atan atanf atanl atan2 atan2f atan2l
cos cosf cosl sin sinf sinl tan tanf tanl acosh acoshf acoshl asinh asinhf
asinhl atanh atanhf atanhl cosh coshf coshl sinh sinhf sinhl tanh tanhf
tanhl exp expf expl exp2 exp2f exp2l expm1 expm1f expm1l frexp frexpf
frexpl ilogb ilogbf ilogbl ldexp ldexpf ldexpl log logf logl log10 log10f
log10l log1p log1pf log1pl log2 log2f log2l logb logbf logbl modf modff
modfl scalbn scalbnf scalbnl scalbln scalblnf scalblnl cbrt cbrtf cbrtl
fabs fabsf fabsl hypot hypotf hypotl pow powf powl sqrt sqrtf sqrtl erf
erff erfl erfc erfcf erfcl lgamma lgammaf lgammal tgamma tgammaf tgammal
ceil ceilf ceill floor floorf floorl nearbyint nearbyintf nearbyintl rint
rintf rintl lrint lrintf lrintl llrint llrintf llrintl round roundf roundl
lround lroundf lroundl llround llroundf llroundl trunc truncf truncl fmod
fmodf fmodl remainder remainderf remainderl remquo remquof remquol
copysign copysignf copysignl nan nanf nanl nextafter nextafterf nextafterl
nexttoward nexttowardf nexttowardl fdim fdimf fdiml fmax fmaxf fmaxl fmin
fminf fminl fma fmaf fmal
cacos cacosf cacosl casin casinf casinl catan catanf catanl ccos ccosf
ccosl csin csinf csinl ctan ctanf ctanl cacosh cacoshf cacoshl casinh
casinhf casinhl catanh catanhf catanhl ccosh ccoshf ccoshl csinh csinhf
csinhl ctanh ctanhf ctanhl cexp cexpf cexpl clog clogf clogl cabs cabsf
cabsl cpow cpowf cpowl csqrt csqrtf csqrtl carg cargf cargl cimag cimagf
cimagl conj conjf conjl cproj cprojf cprojl creal crealf creall
longjmp setjmp
raise signal
remove rename tmpfile tmpnam fclose fflush fopen freopen setbuf setvbuf
fprintf fscanf printf scanf snprintf sprintf sscanf vfprintf vfscanf
vprintf vscanf vsnprintf vsprintf vsscanf fgetc fgets fputc fputs getc
getchar putc putchar puts ungetc fread fwrite fgetpos fseek fsetpos ftell
rewind clearerr feof ferror perror stdin stdout stderr
atof atoi atol atoll strtod strtof strtold strtol strtoll strtoul strtoull
rand srand aligned_alloc calloc free malloc realloc abort atexit
at_quick_exit exit _Exit getenv quick_exit system bsearch qsort abs labs
llabs div ldiv lldiv mblen mbtowc wctomb mbstowcs wcstombs
memcpy memmove strcpy strncpy strcat strncat memcmp strcmp strcoll strncmp
strxfrm memchr strchr strcspn strpbrk strrchr strspn strstr strtok memset
strerror strlen
clock difftime mktime time asctime ctime gmtime localtime strftime
""".split())

# Made by the compiler from C11 calls.
COMPILER = {"sincos", "sincosf", "sincosl", "bcmp"}

RESERVED = re.compile(r"^(__|_[A-Z])")


def allowed(sym):
    return sym in C11 or sym in COMPILER or bool(RESERVED.match(sym))


def parse_nm(text):
    """nm -P -g output of archives -> (defined names, {member: [undefined]})"""
    defined, undef = set(), {}
    member = None
    for line in text.splitlines():
        line = line.strip()
        if not line:
            continue
        m = re.match(r"^(\S+)\[(\S+)\]:$", line)
        if m:
            member = "%s(%s)" % (os.path.basename(m.group(1)), m.group(2))
            continue
        parts = line.split()
        if len(parts) < 2:
            continue
        name, kind = parts[0], parts[1]
        if kind in ("U",):
            undef.setdefault(member or "?", []).append(name)
        elif kind not in ("w", "v"):
            defined.add(name)
    return defined, undef


def check(text):
    defined, undef = parse_nm(text)
    problems = []
    for member in sorted(undef):
        if member in EXCEPTIONS:
            continue
        for sym in sorted(set(undef[member])):
            if sym not in defined and not allowed(sym):
                problems.append("%s: %s is not in the C standard library"
                                % (member, sym))
    return problems


def self_test():
    text = """
libfart_x.a[a.c.o]:
fart_a T 0 0
memcpy U
sinf U
sincosf U
bcmp U
__stack_chk_fail U
__asan_report_load4 U
fart_b U
libfart_x.a[b.c.o]:
fart_b T 0 0
clock_gettime U
ioctl U
libfart_crypto.a[crypto.c.o]:
getrandom U
libfart_x.a[crypto.c.o]:
getrandom U
open U
"""
    got = check(text)
    want = ["libfart_x.a(b.c.o): clock_gettime is not in the C standard "
            "library",
            "libfart_x.a(b.c.o): ioctl is not in the C standard library",
            "libfart_x.a(crypto.c.o): getrandom is not in the C standard "
            "library",
            "libfart_x.a(crypto.c.o): open is not in the C standard library"]
    ok = got == want
    for p in got:
        print("  " + p)
    print("self-test: %s" % ("ok" if ok else "FAIL"))
    return 0 if ok else 1


def main(argv):
    if len(argv) > 1 and argv[1] == "--self-test":
        return self_test()
    if len(argv) < 3:
        print(__doc__.strip().split("\n\n")[1])
        return 2
    nm, archives = argv[1], argv[2:]
    for a in archives:
        if not os.path.exists(a):
            print("%s: not found" % a)
            return 1
    try:
        text = subprocess.run([nm, "-P", "-g"] + archives, check=True,
                              capture_output=True, text=True).stdout
    except (OSError, subprocess.CalledProcessError) as e:
        print("%s: %s" % (nm, e))
        return 1
    problems = check(text)
    for p in problems:
        print(p)
    if problems:
        print("%d call(s) outside the C standard library in the portable "
              "libraries; operating system code belongs in fartd, a radio "
              "backend or a tool" % len(problems))
        return 1
    print("portable libraries use the C standard library only")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
