
libffi-3.8.3 was released on December 4, 2026.


What is libffi?
===============

Compilers for high level languages generate code that follow certain
conventions. These conventions are necessary, in part, for separate
compilation to work. One such convention is the "calling
convention". The "calling convention" is essentially a set of
assumptions made by the compiler about where function arguments will
be found on entry to a function. A "calling convention" also specifies
where the return value for a function is found.

Some programs may not know at the time of compilation what arguments
are to be passed to a function. For instance, an interpreter may be
told at run-time about the number and types of arguments used to call
a given function. Libffi can be used in such programs to provide a
bridge from the interpreter program to compiled code.

The libffi library provides a portable, high level programming
interface to various calling conventions. This allows a programmer to
call any function specified by a call interface description at run
time.

FFI stands for Foreign Function Interface.  A foreign function
interface is the popular name for the interface that allows code
written in one language to call code written in another language. The
libffi library really only provides the lowest, machine dependent
layer of a fully featured foreign function interface. A layer must
exist above libffi that handles type conversions for values passed
between the two languages.


Supported Platforms
===================

Libffi has been ported to many different platforms.

At the time of release, the following basic configurations have been
tested:

| Architecture    | Operating System | Compiler                |
| --------------- | ---------------- | ----------------------- |
| AArch64 (ARM64) | iOS              | Clang                   |
| AArch64         | Linux            | GCC                     |
| AArch64         | Windows          | MSVC                    |
| Alpha           | Linux            | GCC                     |
| Alpha           | Tru64            | GCC                     |
| ARC             | Linux            | GCC                     |
| ARC32           | Linux            | GCC                     |
| ARC64           | Linux            | GCC                     |
| ARM             | Linux            | GCC                     |
| ARM             | iOS              | GCC                     |
| ARM             | Windows          | MSVC                    |
| AVR32           | Linux            | GCC                     |
| Blackfin        | uClinux          | GCC                     |
| CSKY            | Linux            | GCC                     |
| HPPA            | HPUX             | GCC                     |
| HPPA64          | HPUX             | GCC                     |
| KVX             | Linux            | GCC                     |
| IA-64           | Linux            | GCC                     |
| LoongArch32     | Linux            | GCC                     |
| LoongArch64     | Linux            | GCC                     |
| M68K            | FreeMiNT         | GCC                     |
| M68K            | Linux            | GCC                     |
| M68K            | RTEMS            | GCC                     |
| M88K            | OpenBSD/mvme88k  | GCC                     |
| Meta            | Linux            | GCC                     |
| MicroBlaze      | Linux            | GCC                     |
| MIPS            | IRIX             | GCC                     |
| MIPS            | Linux            | GCC                     |
| MIPS            | RTEMS            | GCC                     |
| MIPS64          | Linux            | GCC                     |
| Moxie           | Bare metal       | GCC                     |
| OpenRISC        | Linux            | GCC                     |
| PowerPC 32-bit  | AIX              | GCC                     |
| PowerPC 32-bit  | AIX              | IBM XL C                |
| PowerPC 64-bit  | AIX              | IBM XL C                |
| PowerPC         | AMIGA            | GCC                     |
| PowerPC         | Linux            | GCC                     |
| PowerPC         | Mac OSX          | GCC                     |
| PowerPC         | FreeBSD          | GCC                     |
| PowerPC 64-bit  | FreeBSD          | GCC                     |
| PowerPC 64-bit  | Linux ELFv1      | GCC                     |
| PowerPC 64-bit  | Linux ELFv2      | GCC                     |
| RISC-V 32-bit   | Linux            | GCC                     |
| RISC-V 64-bit   | Linux            | GCC                     |
| S390            | Linux            | GCC                     |
| S390X           | Linux            | GCC                     |
| SH3             | Linux            | GCC                     |
| SH4             | Linux            | GCC                     |
| SH5/SH64        | Linux            | GCC                     |
| SPARC           | Linux            | GCC                     |
| SPARC           | Solaris          | GCC                     |
| SPARC           | Solaris          | Oracle Solaris Studio C |
| SPARC64         | Linux            | GCC                     |
| SPARC64         | FreeBSD          | GCC                     |
| SPARC64         | Solaris          | Oracle Solaris Studio C |
| TILE-Gx/TILEPro | Linux            | GCC                     |
| VAX             | OpenBSD/vax      | GCC                     |
| WASM32          | Emscripten       | EMCC                    |
| WASM64          | Emscripten       | EMCC                    |
| X86             | FreeBSD          | GCC                     |
| X86             | GNU HURD         | GCC                     |
| X86             | Interix          | GCC                     |
| X86             | kFreeBSD         | GCC                     |
| X86             | Linux            | GCC                     |
| X86             | OpenBSD          | GCC                     |
| X86             | OS/2             | GCC                     |
| X86             | Solaris          | GCC                     |
| X86             | Solaris          | Oracle Solaris Studio C |
| X86             | Windows/Cygwin   | GCC                     |
| X86             | Windows/MinGW    | GCC                     |
| X86-64          | DragonFly BSD    | GCC                     |
| X86-64          | FreeBSD          | GCC                     |
| X86-64          | Linux            | GCC                     |
| X86-64          | Linux/x32        | GCC                     |
| X86-64          | OpenBSD          | GCC                     |
| X86-64          | Solaris          | Oracle Solaris Studio C |
| X86-64          | Windows/Cygwin   | GCC                     |
| X86-64          | Windows/MinGW    | GCC                     |
| X86-64          | Mac OSX          | GCC                     |
| Xtensa          | Linux            | GCC                     |

Please send additional platform test results to
libffi-discuss@sourceware.org.

Installing libffi
=================

First you must configure the distribution for your particular
system. Go to the directory you wish to build libffi in and run the
"configure" program found in the root directory of the libffi source
distribution.  Note that building libffi requires a C99 compatible
compiler.  If you're building libffi directly from git hosted sources,
configure won't exist yet; run ./autogen.sh first.  This will require
that you install autoconf, automake, libtool and texinfo.

You may want to tell configure where to install the libffi library and
header files. To do that, use the ``--prefix`` configure switch.  Libffi
will install under /usr/local by default.

If you want to enable extra run-time debugging checks use the the
``--enable-debug`` configure switch. This is useful when your program dies
mysteriously while using libffi.

Another useful configure switch is ``--enable-purify-safety``. Using this
will add some extra code which will suppress certain warnings when you
are using Purify with libffi. Only use this switch when using
Purify, as it will slow down the library.

If you don't want to build documentation, use the ``--disable-docs``
configure switch.

It's also possible to build libffi on Windows platforms with
Microsoft's Visual C++ compiler.  In this case, use the msvcc.sh
wrapper script during configuration like so:

    path/to/configure CC=path/to/msvcc.sh CXX=path/to/msvcc.sh LD=link CPP="cl -nologo -EP" CXXCPP="cl -nologo -EP" CPPFLAGS="-DFFI_BUILDING_DLL"

For 64-bit Windows builds, use ``CC="path/to/msvcc.sh -m64"`` and
``CXX="path/to/msvcc.sh -m64"``.  You may also need to specify
``--build`` appropriately.

It is also possible to build libffi on Windows platforms with the LLVM
project's clang-cl compiler, like below:

    path/to/configure CC="path/to/msvcc.sh -clang-cl" CXX="path/to/msvcc.sh -clang-cl" LD=link CPP="clang-cl -EP"

When building with MSVC under a MingW environment, you may need to
remove the line in configure that sets 'fix_srcfile_path' to a 'cygpath'
command.  ('cygpath' is not present in MingW, and is not required when
using MingW-style paths.)

To build static library for ARM64 with MSVC using visual studio solution, msvc_build folder have
   aarch64/Ffi_staticLib.sln
   required header files in aarch64/aarch64_include/


SPARC Solaris builds require the use of the GNU assembler and linker.
Point ``AS`` and ``LD`` environment variables at those tool prior to
configuration.

For iOS builds, the ``libffi.xcodeproj`` Xcode project is available.

Configure has many other options. Use ``configure --help`` to see them all.

Once configure has finished, type "make". Note that you must be using
GNU make.  You can ftp GNU make from ftp.gnu.org:/pub/gnu/make .

To ensure that libffi is working as advertised, type "make check".
This will require that you have DejaGNU installed.

To install the library and header files, type ``make install``.


History
=======

See the git log for details at http://github.com/libffi/libffi.

    3.8.3 December-4-2026
        Closures: harden the static trampoline and dual-mapped
          allocators against file substitution, descriptor reuse, fork,
          exec and unbounded growth.  ffi_closure_alloc now fails under
          descriptor or memory shortage rather than fall back to writable
          and executable memory (GHSA-26w4-x7cp-hqrf, GHSA-c53h-r358-jq5p,
          GHSA-crmr-jj5p-g9m9, GHSA-jcw7-j6f7-7f6c, GHSA-jrcv-gw2r-69p2,
          GHSA-p4qf-9qp5-wr7m, GHSA-vxrh-9x7w-f873, GHSA-x484-2v5q-wpf4).
        ffi_prep_cif, ffi_get_struct_offsets and the raw API: return
          FFI_BAD_TYPEDEF for structs nested more than 256 deep and for
          degenerate nested aggregates; fix union layout and raw argument
          sizes (GHSA-rg7h-586f-j3jq, GHSA-r9g2-p4xg-w9rm,
          GHSA-jv63-53jg-w9c4, GHSA-93cv-5wh7-x97j, GHSA-8m94-mxq7-rgvq).
        ffi_call: stop leaking stale stack bytes into struct results
          through unused argument registers (GHSA-vw6q-85pv-vhgp).
        x86: fix __int128 closure arguments on x86-64, raw calls and raw
          closures on i386, fastcall under MSVC, and small struct returns
          on Darwin and the BSDs (GHSA-x75f-6hch-vwvj,
          GHSA-658h-m3hx-82cw, GHSA-6j85-qw7c-jx5m, GHSA-vvfm-pfc8-2v7c,
          GHSA-q9m4-8x8q-7j2h, GHSA-3wq2-9wh7-q55f).
        AArch64 and ARM: fix variadic calls on arm64_32 and Windows, Go
          closures with pointer authentication, VFP arguments that
          overflow to the stack, and struct returns on 32-bit iOS and
          watchOS (GHSA-h52h-3759-xqm4, GHSA-jcm7-p6wr-hfvc,
          GHSA-r95v-2vw6-fhgg, GHSA-vp66-qmjw-4c67, GHSA-4wcj-4jp8-2hcj,
          GHSA-j5wr-9gx4-wfvp, GHSA-jjr5-g9h2-6rg9, GHSA-h8mr-643h-pxv2).
        PowerPC: fix struct alignment, homogeneous aggregates and long
          double handling on Linux; map ELFv1 closures non-executable
          (GHSA-2px9-vcxp-8vvf, GHSA-722c-22fv-c8c2, GHSA-77cv-g7wq-956w,
          GHSA-m77m-mfq6-4q44, GHSA-qmw4-fc8v-qhp2).
        PowerPC Darwin and AIX: fix struct layout and sizing, long
          double and nested float struct arguments (GHSA-3c69-f74q-6j4w,
          GHSA-mc4m-mrcj-873f, GHSA-65pg-wjv4-hcg8, GHSA-fmx6-3569-fxwp,
          GHSA-phv8-5583-cpm7, GHSA-3768-f4h6-mc9f, GHSA-5q3x-q3j3-crqq,
          GHSA-j448-7jm3-3646, GHSA-h6m9-v87c-hv9x).
        MIPS and SPARC64: fix long double, integer complex and aligned
          struct arguments, and closure struct padding
          (GHSA-4rw4-cjgp-f67q, GHSA-7h77-7p98-xvjp, GHSA-fc52-fqjv-qgxf,
          GHSA-p3p7-wm2f-8x9h, GHSA-xxmg-fqfm-rc76, GHSA-rp9f-q7gw-h768).
        RISC-V and LoongArch: fix emulated unions, discarded results,
          float+int struct results and struct argument copies
          (GHSA-32vc-xp8w-c7g4, GHSA-7j9f-98wq-3q69, GHSA-2x2m-r343-wq32,
          GHSA-mj95-3cxf-vh6w, GHSA-rxq3-66x8-h25f).
        WebAssembly: fix variadic argument layout and padded unions
          (GHSA-496g-xr45-r65g, GHSA-529m-c54w-f2mx).
        m68k: fix small struct and floating-point returns from calls and
          closures (GHSA-3364-pfq9-hr35, GHSA-73rr-g5cx-9vv5,
          GHSA-7pm3-9p5h-6jx2, GHSA-mfj5-g22f-8hr6, GHSA-rp3f-3774-6cw8).
        Other ports (ARC, AVR32, CRIS, C-SKY, FR-V, IA-64, KVX, Meta,
          MicroBlaze, OpenRISC, PA-RISC, SH, SH-5, Xtensa): fix
          out-of-bounds reads and writes in argument and result
          marshalling (GHSA-4h3f-ccxx-93fj, GHSA-rh9g-99qh-jqh7,
          GHSA-p5g4-rcpp-fmxr, GHSA-6mqv-f389-qqfp, GHSA-vhp7-44f9-gp2g,
          GHSA-p5vv-6gc6-g2qm, GHSA-4974-p6mw-j6c4, GHSA-836r-pf7m-9h2g,
          GHSA-8vw3-2vmw-q49v, GHSA-c9q4-86gv-65mm, GHSA-vrg6-8crj-fj5h,
          GHSA-qmvf-hpvp-9c7m, GHSA-35xq-j76p-6xxr, GHSA-fqmg-5fgh-qxh8,
          GHSA-gr8m-rp95-5qgx, GHSA-gh7f-rmhg-8xfp, GHSA-jff3-c46r-53v3).
        Static trampolines: find libffi's file through the dynamic
          loader when the /proc/self/maps path is unusable (#1084).
        hppa: fix closures in static executables that export symbols.
        i386: give closures aligned copies of under-aligned arguments
          (#1088).
        LoongArch: fix over-aligned aggregate arguments (#1089).
        x86-64: return a struct of one binary128 long double in %xmm0
          (#1076).
        x86: fix raw closures built with MSVC (#1074).
        aarch64: fix ffi_call in MSVC /RTC1 debug builds (#1059).
        MIPS N32/N64: fix struct and complex returns and arguments
          (#1071).
        powerpc64 ELFv1: pass a struct of one IBM long double like the
          scalar.

    3.8.2 November-25-2026
        x86-64: reject vector types under the Win64 ABIs on non-Windows
          builds, as documented (GHSA-v9rw-6cxm-q6rf).
        CRIS: reject vector types (GHSA-j9pv-w354-7fg2).
        aarch64: reserve enough stack for large by-value structs mixed
          with 16-byte-aligned arguments (GHSA-wc36-xxj4-cxh5).
        Pass by-value aggregates aligned beyond the stack alignment
          correctly on x86-64, i386, ARM, MIPS, m88k and AArch64
          (GHSA-rwpw-56v4-44r3).
        powerpc64 ELFv2: fix closures overwriting the caller's frame
          with float structs and _Complex arguments
          (GHSA-p8c7-j6j7-h7vg), and stop padding IBM long double
          aggregates (GHSA-34hv-975q-7p7w).
        RISC-V, LoongArch: fix one-float structs passed after the FP
          argument registers run out (GHSA-2xrh-7r9c-rwmf).
        Static trampolines: make the temporary code-table file
          immutable, so a forked child cannot rewrite its parent's
          closures (GHSA-7qx4-vhpx-x6qm).
        i386: fix ffi_raw_call argument placement and refuse raw
          closures with in-memory results (GHSA-qgq7-fxgw-wrp4,
          GHSA-64xf-g9qc-vf93).
        MIPS: fix O32 closures returning _Complex long long
          (GHSA-xh8m-x7vg-ww5m) and N32/N64 complex arguments at the
          end of the argument registers (GHSA-p8w7-v539-c775).
        Refuse oversized signatures instead of truncating them
          (GHSA-qpm4-52vm-3xff, GHSA-j4q2-5r23-67rj,
          GHSA-76jh-g582-v8x4).
        SPARC: fix ffi_call with a NULL rvalue for large struct results
          (GHSA-v569-599f-q4hr).
        AIX: make struct layout independent of prior ffi_prep_cif calls
          (GHSA-f45x-cg8q-3q9w).
        LoongArch: do not write to the result buffer of a void call
          (#1083).

    3.8.1 November-14-2026
        Improve ABI conformance and test coverage for complex-number
          calls, closures, and small aggregates across ARM, x86, PowerPC,
          MIPS, RISC-V, LoongArch, and SPARC.
        aarch64/arm: fix big-endian closures receiving garbage sub-word
          integer and float arguments, and big-endian sub-word and float
          return values (#1012, closes #1011, #675).  Correct the stack
          offset of a by-value composite larger than 16 bytes and the
          AAPCS64 HFA/HVA detection (GHSA-h52h-3759-xqm4,
          GHSA-vg77-j273-647r).
        x86-64: return a single-long-double struct in %st0 like a bare
          long double (#1058); copy the upper half of 16-byte vector
          arguments in reusable call plans; and reject vector types whose
          ABI is undefined, where GCC and Clang disagree, instead of
          marshalling them the wrong way (GHSA-5pc3-hr6f-q3mm).
        powerpc64: fix _Complex long double when the ABI's long double is
          64 bits (e.g. -mlong-double-64 or musl).
        s390x: pass 128-bit integer closure arguments by reference, like
          complex types, instead of leaving the value pointer
          uninitialized (GHSA-wf8m-qr3x-cch4).
        RISC-V: ignore the caller's return buffer for void calls.
        MIPS: emit CFI in the N32/N64 assembly so unwinding works through
          libffi frames (#1063).
        wasm: correct heap accesses at or above 2 GiB (#1062), make
          closures work with stack switching, and declare the stack-helper
          dependencies in EM_JS_DEPS for newer Emscripten (#1019).
        Closures and trampolines: fail allocation gracefully when the
          page-size lookup fails (#1015) and bound the executable-mmap
          retry loop (#1055).  Fix a Darwin trampoline-table use-after-free
          (GHSA-23hx-9rxv-9qfp), a Linux static-trampoline path mix-up that
          could map the wrong file as code (GHSA-fq46-69xf-x5gf), and a
          raw-API closure that passed the wrong handler data under static
          trampolines (GHSA-w6j9-w53f-2857).
        Keep the bundled dlmalloc symbols static so they cannot clash with
          an application's allocator, and emit subsections_via_symbols on
          Apple platforms for linker dead-stripping (#1017).
        Build and packaging: honor an explicit --enable-docs, respect every
          --libdir spelling, and keep CCASFLAGS in sync with CFLAGS (#1060).

    3.8.0 August-8-2026
        Add FFI_TYPE_VECTOR (SIMD) type support with libffi-computed
          layout, for aarch64 and x86-64 (#1000, closes #773).
        Add ffi_call_plan_size to report the total memory a reusable call
          plan owns, for embedders that account for the memory held by
          long-lived plans.
        Add powerpc64 ELFv2 _Complex long double support for both
          IBM-128 (double-double) and IEEE-128 formats (#1003, closes #1001).
        Fix powerpc64 big-endian ELFv2 closures returning 5-, 6-, or
          7-byte structs: missing return jump-table entries produced a
          wrong result and leaked a libffi code pointer.
        Fix ia64 return-value jump-table desync after the FFI_TYPE_LAST
          bump, which corrupted small-struct and HFA returns.
        Fix powerpc Darwin closure returns broken by #951 (#1002).
        Return small (1, 2, 4 or 8 byte) structs in registers on the i386
          FreeBSD and OpenBSD targets, matching the platform ABI and
          fixing a segfault on struct returns through ffi_call and closures.
        Cache the static trampoline "unsupported" result on hosts whose
          page size exceeds the trampoline table mapping, avoiding
          redundant re-initialization on every closure allocation
          (e.g. 64K-page aarch64).

    3.7.1 July-10-2026
        Fix aarch64 ffi_call memory corruption when passing many large
          structs by value.
        Fix i386 thiscall/fastcall closure stack cleanup for 64-bit
          integer and struct arguments.
        Fix aarch64 int128 argument split between x7 and the stack on
          Darwin (#993).
        Fix aarch64 clang-cl link failure for HFA helper functions (#996).
        Build a generic ffi_call_plan fallback on Windows x86-64.
        Add Windows ARM64 (MSVC) build and continuous integration support.

    3.7.0 July-7-2026
        Add reusable call plans (ffi_call_plan_alloc/ffi_call_plan_invoke/ffi_call_plan_free).
        Fix PA-RISC build broken by the conditional __int128 support added in 3.6.0.
        Fix PA-RISC stack overflow passing many small structs by value.
        Fix powerpc aix/darwin closure build errors (#987).
        Include .note.GNU-stack on FreeBSD/x86 (#991).
        Fix MSVC Win32 spin-lock atomics in bundled dlmalloc (#989).
        Harden static trampoline and x86_64 closure internals.
        Fix ffi_call clobbering the caller's argument pointer array
          when passing large structs by value.
        Allow a NULL rvalue in ffi_call to discard the return value.
        Fix wasm widening of integral returns narrower than ffi_arg.

    3.6.0 Jun-20-2026
        Add LoongArch32 support.
        Add RISC-V static trampoline support.
        Add aarch64 GCS (Guarded Control Stack) support.
        Add aarch64 feature build attribute support.
        Add ppc64le ELFv2 complex type support.
        Add conditional target support for __int128.
        Add x86_64 IEEE binary128 long double support (e.g. x86_64 Android).
        Update bundled dlmalloc to upstream 2.8.6.
        Fix closures using FFI_REGISTER ABI.
        Fix SH linker errors with __USER_LABEL_PREFIX__.
        Fix compilation for ARM Windows targets.
        Fix compilation for Cortex-A53.
        Fix test compilation for some Android platforms.
        Fix x86 ASAN compatibility for win64.
        Fix clang -Werror-semi builds on riscv, or1k, loongarch.
        Fix NULL deref in dlmalloc sys_trim on heap corruption.
        Fix ThreadSanitizer data race in dlmalloc mparams init (#873).
        Define WIN32_LEAN_AND_MEAN before including windows.h.
        Fix comments that trip up some toolchains.

    3.5.2 Aug-2-2025
        Add wasm64 support.
        Add DragonFly BSD support.
        Ensure trampoline file descriptors are closed on exec.

    3.5.1 Jun-10-2025
        Fix symbol versioning error.

    3.5.0 Jun-8-2025
        Add FFI_VERSION_STRING and FFI_VERSION_NUMBER macros, as well
          as ffi_get_version() and ffi_get_version_number() functions.
        Add ffi_get_default_abi() and ffi_get_closure_size() functions.
        Fix closures on powerpc64-linux when statically linking.
        Mark the PA stack as non-executable.

    3.4.8 Apr-9-2025
        Add static trampoline support for powerpc-linux (32-bit SYSV BE),
          powerpc64-linux (64-bit ELFv1 BE) and
          powerpc64le-linux (64-bit ELFv2 LE)
        Various x86-64 bug fixes (x32 ABI and improper memory access for
          small argument calls).
        Fix to enable pointer authentication for aarch64.

    3.4.7 Feb-8-2025
        Add static trampoline support for Linux on s390x.
        Fix BTI support for ARM64.
        Support pointer authentication for ARM64.
        Fix ASAN compatibility.
        Fix x86-64 calls with 6 GP registers and some SSE registers.
        Miscellaneous fixes for ARC and Darwin ARM64.
        Fix OpenRISC or1k and Solaris 10 builds.
        Remove nios2 port.

    3.4.6 Feb-18-2024
        Fix long double regression on mips64 and alpha.

    3.4.5 Feb-15-2024
        Add support for wasm32.
        Add support for aarch64 branch target identification (bti).
        Add support for ARCv3: ARC32 & ARC64.
        Add support for HPPA64, and many HPPA fixes.
        Add support for Haikuos on PowerPC.
        Fixes for AIX, loongson, MIPS, power, sparc64, and x86 Darwin.

    3.4.4 Oct-23-2022
        Important aarch64 fixes, including support for linux builds
          with Link Time Optimization (-flto).
        Fix x86 stdcall stack alignment.
        Fix x86 Windows msvc assembler compatibility.
        Fix moxie and or1k small structure args.

    3.4.3 Sep-19-2022
        All struct args are passed by value, regardless of size, as per ABIs.
        Enable static trampolines for Cygwin.
        Add support for Loongson's LoongArch64 architecture.
        Fix x32 static trampolines.
        Fix 32-bit x86 stdcall stack corruption.
        Fix ILP32 aarch64 support.

    3.4.2 Jun-28-2021
        Add static trampoline support for Linux on x86_64 and ARM64.
        Add support for Alibaba's CSKY architecture.
        Add support for Kalray's KVX architecture.
        Add support for Intel Control-flow Enforcement Technology (CET).
        Add support for ARM Pointer Authentication (PA).
        Fix 32-bit PPC regression.
        Fix MIPS soft-float problem.
        Enable tmpdir override with the $LIBFFI_TMPDIR environment variable.
        Enable compatibility with MSVC runtime stack checking.
        Reject float and small integer argument in ffi_prep_cif_var().
          Callers must promote these types themselves.

    3.3 Nov-23-2019
        Add RISC-V support.
        New API in support of GO closures.
        Add IEEE754 binary128 long double support for 64-bit Power
        Default to Microsoft's 64 bit long double ABI with Visual C++.
        GNU compiler uses 80 bits (128 in memory) FFI_GNUW64 ABI.
        Add Windows on ARM64 (WOA) support.
        Add Windows 32-bit ARM support.
        Raw java (gcj) API deprecated.
        Add pre-built PDF documentation to source distribution.
        Many new test cases and bug fixes.

    3.2.1 Nov-12-2014
        Build fix for non-iOS AArch64 targets.

    3.2 Nov-11-2014
        Add C99 Complex Type support (currently only supported on
          s390).
        Add support for PASCAL and REGISTER calling conventions on x86
          Windows/Linux.
        Add OpenRISC and Cygwin-64 support.
        Bug fixes.

    3.1 May-19-2014
        Add AArch64 (ARM64) iOS support.
        Add Nios II support.
        Add m88k and DEC VAX support.
        Add support for stdcall, thiscall, and fastcall on non-Windows
          32-bit x86 targets such as Linux.
        Various Android, MIPS N32, x86, FreeBSD and UltraSPARC IIi
          fixes.
        Make the testsuite more robust: eliminate several spurious
          failures, and respect the $CC and $CXX environment variables.
        Archive off the manually maintained ChangeLog in favor of git
          log.

    3.0.13 Mar-17-2013
        Add Meta support.
        Add missing Moxie bits.
        Fix stack alignment bug on 32-bit x86.
        Build fix for m68000 targets.
        Build fix for soft-float Power targets.
        Fix the install dir location for some platforms when building
          with GCC (OS X, Solaris).
        Fix Cygwin regression.

    3.0.12 Feb-11-2013
        Add Moxie support.
        Add AArch64 support.
        Add Blackfin support.
        Add TILE-Gx/TILEPro support.
        Add MicroBlaze support.
        Add Xtensa support.
        Add support for PaX enabled kernels with MPROTECT.
        Add support for native vendor compilers on
          Solaris and AIX.
        Work around LLVM/GCC interoperability issue on x86_64.

    3.0.11 Apr-11-2012
        Lots of build fixes.
        Add support for variadic functions (ffi_prep_cif_var).
        Add Linux/x32 support.
        Add thiscall, fastcall and MSVC cdecl support on Windows.
        Add Amiga and newer MacOS support.
        Add m68k FreeMiNT support.
        Integration with iOS' xcode build tools.
        Fix Octeon and MC68881 support.
        Fix code pessimizations.

    3.0.10 Aug-23-2011
        Add support for Apple's iOS.
        Add support for ARM VFP ABI.
        Add RTEMS support for MIPS and M68K.
        Fix instruction cache clearing problems on
          ARM and SPARC.
        Fix the N64 build on mips-sgi-irix6.5.
        Enable builds with Microsoft's compiler.
        Enable x86 builds with Oracle's Solaris compiler.
        Fix support for calling code compiled with Oracle's Sparc
          Solaris compiler.
        Testsuite fixes for Tru64 Unix.
        Additional platform support.

    3.0.9 Dec-31-2009
        Add AVR32 and win64 ports.  Add ARM softfp support.
        Many fixes for AIX, Solaris, HP-UX, *BSD.
        Several PowerPC and x86-64 bug fixes.
        Build DLL for windows.

    3.0.8 Dec-19-2008
        Add *BSD, BeOS, and PA-Linux support.

    3.0.7 Nov-11-2008
        Fix for ppc FreeBSD.
        (thanks to Andreas Tobler)

    3.0.6 Jul-17-2008
        Fix for closures on sh.
        Mark the sh/sh64 stack as non-executable.
        (both thanks to Kaz Kojima)

    3.0.5 Apr-3-2008
        Fix libffi.pc file.
        Fix #define ARM for IcedTea users.
        Fix x86 closure bug.

    3.0.4 Feb-24-2008
        Fix x86 OpenBSD configury.

    3.0.3 Feb-22-2008
        Enable x86 OpenBSD thanks to Thomas Heller, and
          x86-64 FreeBSD thanks to Björn König and Andreas Tobler.
        Clean up test instruction in README.

    3.0.2 Feb-21-2008
        Improved x86 FreeBSD support.
        Thanks to Björn König.

    3.0.1 Feb-15-2008
        Fix instruction cache flushing bug on MIPS.
        Thanks to David Daney.

    3.0.0 Feb-15-2008
        Many changes, mostly thanks to the GCC project.
        Cygnus Solutions is now Red Hat.

      [10 years go by...]

    1.20 Oct-5-1998
        Raffaele Sena produces ARM port.

    1.19 Oct-5-1998
        Fixed x86 long double and long long return support.
        m68k bug fixes from Andreas Schwab.
        Patch for DU assembler compatibility for the Alpha from Richard
          Henderson.

    1.18 Apr-17-1998
        Bug fixes and MIPS configuration changes.

    1.17 Feb-24-1998
        Bug fixes and m68k port from Andreas Schwab. PowerPC port from
        Geoffrey Keating. Various bug x86, Sparc and MIPS bug fixes.

    1.16 Feb-11-1998
        Richard Henderson produces Alpha port.

    1.15 Dec-4-1997
        Fixed an n32 ABI bug. New libtool, auto* support.

    1.14 May-13-97
        libtool is now used to generate shared and static libraries.
        Fixed a minor portability problem reported by Russ McManus
        <mcmanr@eq.gs.com>.

    1.13 Dec-2-1996
        Added --enable-purify-safety to keep Purify from complaining
          about certain low level code.
        Sparc fix for calling functions with < 6 args.
        Linux x86 a.out fix.

    1.12 Nov-22-1996
        Added missing ffi_type_void, needed for supporting void return
          types. Fixed test case for non MIPS machines. Cygnus Support
          is now Cygnus Solutions.

    1.11 Oct-30-1996
        Added notes about GNU make.

    1.10 Oct-29-1996
        Added configuration fix for non GNU compilers.

    1.09 Oct-29-1996
        Added --enable-debug configure switch. Clean-ups based on LCLint
        feedback. ffi_mips.h is always installed. Many configuration
        fixes. Fixed ffitest.c for sparc builds.

    1.08 Oct-15-1996
        Fixed n32 problem. Many clean-ups.

    1.07 Oct-14-1996
        Gordon Irlam rewrites v8.S again. Bug fixes.

    1.06 Oct-14-1996
        Gordon Irlam improved the sparc port.

    1.05 Oct-14-1996
        Interface changes based on feedback.

    1.04 Oct-11-1996
        Sparc port complete (modulo struct passing bug).

    1.03 Oct-10-1996
        Passing struct args, and returning struct values works for
        all architectures/calling conventions. Expanded tests.

    1.02 Oct-9-1996
        Added SGI n32 support. Fixed bugs in both o32 and Linux support.
        Added "make test".

    1.01 Oct-8-1996
        Fixed float passing bug in mips version. Restructured some
        of the code. Builds cleanly with SGI tools.

    1.00 Oct-7-1996
        First release. No public announcement.

Authors & Credits
=================

libffi was originally written by Anthony Green <green@moxielogic.com>.

The developers of the GNU Compiler Collection project have made
innumerable valuable contributions.  See the ChangeLog file for
details.

Some of the ideas behind libffi were inspired by Gianni Mariani's free
gencall library for Silicon Graphics machines.

The closure mechanism was designed and implemented by Kresten Krab
Thorup.

Major processor architecture ports were contributed by the following
developers:

    aarch64             Marcus Shawcroft, James Greenhalgh
    alpha               Richard Henderson
    arc                 Hackers at Synopsis
    arm                 Raffaele Sena
    avr32               Bradley Smith
    blackfin            Alexandre Keunecke I. de Mendonca
    cris                Simon Posnjak, Hans-Peter Nilsson
    csky                Ma Jun, Zhang Wenmeng
    frv                 Anthony Green
    ia64                Hans Boehm
    kvx                 Yann Sionneau
    loongarch           Cheng Lulu, Xi Ruoyao, Xu Hao,
                        Zhang Wenlong, Pan Xuefeng,
                        Meng Qinggang
    m32r                Kazuhiro Inaoka
    m68k                Andreas Schwab
    m88k                Miod Vallat
    metag               Hackers at Imagination Technologies
    microblaze          Nathan Rossi
    mips                Anthony Green, Casey Marshall
    mips64              David Daney
    moxie               Anthony Green
    openrisc            Sebastian Macke
    pa                  Randolph Chung, Dave Anglin, Andreas Tobler
    pa64                Dave Anglin
    powerpc             Geoffrey Keating, Andreas Tobler,
                        David Edelsohn, John Hornkvist
    powerpc64           Jakub Jelinek
    riscv               Michael Knyszek, Andrew Waterman, Stef O'Rear
    s390                Gerhard Tonn, Ulrich Weigand
    sh                  Kaz Kojima
    sh64                Kaz Kojima
    sparc               Anthony Green, Gordon Irlam
    tile-gx/tilepro     Walter Lee
    vax                 Miod Vallat
    wasm32              Hood Chatham, Brion Vibber, Kleis Auke Wolthuizen
    x86                 Anthony Green, Jon Beniston
    x86-64              Bo Thorsen
    xtensa              Chris Zankel

Jesper Skov and Andrew Haley both did more than their fair share of
stepping through the code and tracking down bugs.

Thanks also to Tom Tromey for bug fixes, documentation and
configuration help.

Thanks to Jim Blandy, who provided some useful feedback on the libffi
interface.

Andreas Tobler has done a tremendous amount of work on the testsuite.

Alex Oliva solved the executable page problem for SElinux.

The list above is almost certainly incomplete and inaccurate.  I'm
happy to make corrections or additions upon request.

If you have a problem, or have found a bug, please file an issue on
our issue tracker at https://github.com/libffi/libffi/issues.

The author can be reached at green@moxielogic.com.

To subscribe/unsubscribe to our mailing lists, visit:
https://sourceware.org/mailman/listinfo/libffi-announce
https://sourceware.org/mailman/listinfo/libffi-discuss
