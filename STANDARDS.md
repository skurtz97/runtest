# z/OS C and HLASM Programming Standards

This document defines the engineering standards, language dialect, type conventions, memory safety rules, z/OS system interface patterns, and assembler integration guidelines across all C and HLASM projects on z/OS. It is written to serve as an authoritative, machine-actionable specification for automated agents and human developers.

## 1. Toolchain and Language Standard

### 1.1 Language Level
* Standard: Pure C23 (`-std=c23`).
* Compilers:
  * Linux (cross-development and sanitizers): Clang with `-std=c23`. CI pins clang 21, the clang that IBM Open XL C/C++ 2.2 is built on, so Linux CI compiles with the z/OS front end.
  * z/OS (native compilation): IBM Open XL C/C++ 2.2+ (`ibm-clang`) with `-std=c23`.
  * Forbidden: Classic IBM XL C/C++ (`xlc`). The legacy compiler does not support modern C standards and must not be targeted.
* Standard C23 Features (use consistently across all `src/` and `tools/`):
  * Keywords and constants: `nullptr` (never `NULL`), `bool`, `true`, `false`, `static_assert` (1-argument or 2-argument), `alignas`, `alignof`. Note: z/OS Language Environment's `/usr/include/stddef.h` precedes Clang's `<stddef.h>` and omits `nullptr_t`; write `typeof(nullptr)` if the null-pointer type is ever needed.
  * Empty brace initialization (`= {}`): Use `= {}` as the default zero-initializer for locals, structs, arrays, and compound literals (`my_struct s = {};`, `char buf[256] = {};`, `(my_struct){}`) in preference to `{0}` (avoids `-Wmissing-field-initializers` on nested aggregates) and `memset(&s, 0, sizeof s)` (avoids size mismatches and honors pointer/floating-point representations).
  * Typed constants (`constexpr`): Prefer `static constexpr` for scalar compile-time constants, buffer limits, and capacities (for example, `static constexpr size_t BLK_MAX = 128;`) instead of `#define` numeric macros or anonymous-enum constant hacks. `static constexpr` struct definitions are permitted for read-only tables, **but** member access (`CFG.x`) and array indexing (`ARR[i]`) on `constexpr` aggregates are rejected inside `static_assert` and array bounds under `-Wpedantic` (`-Wgnu-folding-constant`) on IBM Open XL C/C++ 2.2. String literals cannot be initialized as `static constexpr char[]` due to an open Open XL 2.2 compiler bug regarding negative character representation; string constants must remain `static const char[]`. Constants evaluated by preprocessor `#if` directives cannot use `constexpr` and must remain `#define` macros.
  * Typed enumerations: Every `enum` -- named or anonymous -- must declare an explicit fixed underlying type (`typedef enum name : uint8_t { ... } name;`, `enum : unsigned { ... };`, or 64-bit flag sets `enum : uint64_t { ... };`) so struct sizes and signedness are explicit and ABI-stable.
  * Binary literals and digit separators: Use `0b...` binary literals and `'` digit separators (`0b1000'0000`, `0x7FFF'FFFF`, `1'048'576`) where they clarify MVS control-block bitmasks, flag bytes, and large capacities.
  * Preprocessor directives and variadic macros: Prefer `#elifdef` and `#elifndef` over `#elif defined(...)` / `#elif !defined(...)`; use `__has_include(<hdr.h>)` for optional header detection; and use C23 `__VA_OPT__` for variadic macro comma elision (never the non-standard GNU `, ##__VA_ARGS__` extension).
  * Type inspection (`typeof` / `typeof_unqual`): Use standard `typeof(...)` and `typeof_unqual(...)` (never GNU `__typeof__`) in type-generic macros (`MIN`/`MAX`, `SWAP`, `GROW_ARRAY`). Prefer `typeof_unqual` for temporary locals in macros so `const` arguments do not produce read-only temporaries.
  * `auto` type inference (strictly restricted): **Forbid `auto` for ordinary local variables, arithmetic, sizes, offsets, and pointers.** Under `-Wconversion` and the Zero Undefined Behavior Policy (4.1), seeing explicit types (`size_t` vs `ssize_t` vs `uint32_t` vs `int`) at declaration sites is critical for bounds and signedness review. **Permit `auto` only inside type-generic macros** for once-evaluated macro temporaries (for example, `#define MAX(a, b) ({ auto _a = (a); auto _b = (b); _a > _b ? _a : _b; })`, or paired with `typeof_unqual`), where the macro has no single concrete type to spell.
  * Function prototypes (`(void)`): K&R definitions are removed in C23 and `int f()` means `int f(void)`, **but** explicit `(void)` remains mandatory in parameterless declarations and definitions to satisfy `-Wstrict-prototypes` and C17 tooling.
  * Qualifier-preserving string searches: Assign `strchr`, `strrchr`, `memchr`, `strstr`, and `strpbrk` on `const` inputs to `const`-qualified pointers; never strip `const` through search calls.
  * Checked integer arithmetic (`<stdckdint.h>`): Use standard C23 `ckd_add(&res, a, b)`, `ckd_sub(&res, a, b)`, and `ckd_mul(&res, a, b)` (returning `true` on overflow) for capacity and length calculations. Include `<stdckdint.h>` on Linux (`#if !defined(__MVS__) && __has_include(<stdckdint.h>)`) and fall back to `__builtin_add_overflow` / `__builtin_sub_overflow` / `__builtin_mul_overflow` on z/OS (`__MVS__`).
  * Constrained features:
    * `#embed`: Permitted for static lookup tables or assets. Because `#embed` copies raw host bytes without CCSID conversion, embedded text files must be stored as ISO8859-1 (ASCII) in git and pinned by a `static_assert` on length or initial bytes.
    * `_BitInt(N)` (`wb`/`uwb`): Permitted only for internal exact-width arithmetic (for example, 128-bit intermediate math without GNU `__int128`). **Forbidden in MVS control-block or ABI structs.**
    * Struct tag compatibility (`N3037`): Keep symmetrical `typedef struct name { ... } name;` (2.1) for normal types; redeclaring compatible struct tags across scopes is permitted only inside zero-overhead generic container macros.
  * Source character set and trigraphs: `@`, `$`, and `` ` `` are standard C23 basic source characters (safe in Doxygen/Markdown comments and MVS national-character docs under `-Wpedantic`), and trigraphs are removed.
  * Attributes (use lightly, only where load-bearing): `[[noreturn]]` on non-returning error/exit functions, `[[nodiscard]]` on fallible public APIs and allocators whose return value must not be ignored, `[[fallthrough]]` on intentional switch fallthroughs, and `[[maybe_unused]]` only for conditional-compilation parameters. Do not clutter trivial helpers with unnecessary attributes.
  * Macro-wrapped attributes: Compiler-specific attributes without standardized C23 syntax must be wrapped in macros (for example, `PRINTFLIKE(fmt, args)` and `UNREACHABLE()`).
  * C23 features unsupported on z/OS Open XL C/C++ 2.2 + z/OS LE (do not use directly):
    * `<stdbit.h>` and `__builtin_stdc_*` (wrap `__builtin_clz`/`__builtin_ctz`/`__builtin_popcount` in `static inline` helpers; check endianness with `__BYTE_ORDER__ == __ORDER_BIG_ENDIAN__`).
    * `unreachable()` in `<stddef.h>` (use `UNREACHABLE()` -> `__builtin_unreachable()`).
    * `memset_explicit()` in `<string.h>` (use a helper pairing `memset` with a compiler memory barrier).
    * Storage-class specifiers on compound literals `(static const T){...}` (`N3038`, unimplemented in Clang; use named `static const` / `static constexpr` objects).
    * `%wN`/`%wfN` printf length modifiers (`-Wformat-invalid-specifier` on Open XL 2.2; use `<inttypes.h>` or fixed casts), and avoid `%b`/`%B` in `printf`/`snprintf` unless verified against the target z/OS LE runtime.
    * Nameless variadic `void f(...)` and 1-argument `va_start(ap)` (z/OS LE `<stdarg.h>` requires 2-argument `va_start(ap, last_named)`).
    * Unparenthesized compound literals containing commas inside `assert(...)` (z/OS LE `<assert.h>` uses 1-parameter `assert(x)`; write `assert(((pair){1, 2}.a == 1))`).
    * `char8_t` in `<uchar.h>`, `<threads.h>` (`call_once`), and `[[unsequenced]]` / `[[reproducible]]`.

### 1.2 Compiler Flags and Warnings
Warnings are treated as fatal defects. Code must compile warning-free under both Clang on Linux and `ibm-clang` on z/OS.

Required compiler warning flags:
```text
-Wall -Wextra -Wshadow -Wstrict-prototypes -Wmissing-prototypes -Wconversion -Wpedantic -Werror
```

Every compile command in the Makefile carries `-Werror`, and so does every one in the `build.ninja` made from it, test helpers and tools included: a warning stops the build on both platforms.

Optimised code is compiled with `-O3`, never `-O2`. The sanitizer builds (`-O1`) and the debug and coverage builds (`-O0`) stay low so that their reports name the frames and lines of the source.

Required platform and feature macros on z/OS:
```text
-D_XOPEN_SOURCE=600 -D_POSIX_C_SOURCE=200809L -D_ALL_SOURCE -D_EXT -D_OPEN_SYS_FILE_EXT=1 -D_OPEN_SYS_EXT=1
```
Note: z/OS exposes SUSv4 and POSIX 2008 symbols through `-D_POSIX_C_SOURCE=200809L`; setting `_XOPEN_SOURCE=700` is rejected by z/OS system headers.

### 1.3 Addressing Mode Architecture
* Programs are built 64-bit (`-m64`) XPLINK or 31-bit (`-m32`) XPLINK depending on architectural requirements.
* If 64-bit mode is selected, ensure the 64-bit Language Environment runtime libraries (`CEE.SCEERUN2`, including `CELQLIB`, etc.) are placed in the dynamic LPA (`SETPROG LPA,ADD...`) to eliminate per-process DLL relocation overhead.
* 24-bit and 31-bit system routines (such as AMODE 31 system macros or catalog services) called from 64-bit code must be bridged through dedicated thunk layers and separate assembler stubs.

### 1.4 Target Platform and Verification
* z/OS is the target platform. A program that reads MVS control blocks, calls z/OS services or depends on the EBCDIC character set runs on z/OS and nowhere else, and its behaviour is verified there.
* The Linux build is a co-development aid: it keeps the sources warning-free for both compilers and lets the sanitizers (ASan/UBSan, and valgrind) run between z/OS runs. A test that passes only on Linux has proved something about the C, not about the program.
* The memory check of record is Language Environment's. Run the program under `RPTOPTS(ON) HEAPCHK(ON)`, keep the storage report, and compare every mode with the previous run: a get that is never freed is a defect even when the Linux run is silent, because the sanitizers do not see the Language Environment heap.
* Where the sources must still compile off z/OS for that build, the z/OS-only half sits behind `#ifdef __MVS__`. That guard exists for the co-development build; it is not a portability claim, and it is not a place to add a second operating system.

## 2. Type Definitions and Naming Conventions

### 2.1 Struct and Enum Declarations
All structures and enumerations that represent concrete types must be defined using the symmetrical typedef pattern:

```c
typedef struct name {
    /* members */
} name;

typedef enum name : uint8_t {
    /* enumerators */
} name;
```

References to the type must always use the bare typedef identifier `name`, never `struct name`.

When a struct contains a pointer to its own type, use `struct name *` inside the body:

```c
typedef struct node {
    struct node *next;
    void *data;
} node;
```

Enumerations used strictly to group related bit flags without creating a distinct type must still declare an explicit underlying type (`enum : unsigned`); standalone scalar limits should use `static constexpr` instead:

```c
enum : unsigned {
    FLAG_READ  = 1u << 0,
    FLAG_WRITE = 1u << 1,
};
static constexpr size_t MAX_ITEMS = 500;
```

### 2.2 Namespace Collision Prevention
In C, typedef names and variable/function/field identifiers share the same ordinary identifier namespace. To prevent shadowing and syntax errors:
* A typedef name must never collide with or match the name of any variable, function, global, or struct member.
* Disambiguation patterns from codebase:
  * When a global or parameter is named `input`, name the typedef `input_src`.
  * When a state variable is named `tok`, name the typedef `tok_kind`.
  * When an operation function is named `arena_mark()`, name the type `arena_marker`.
  * When an object variable is named `tui`, name the type `tui_context` or `tui_term`.

### 2.3 Identifier Casing Rules
Naming must adhere to the house `.clang-tidy` rules:
* `lower_case` (snake_case):
  * Typedefs: `typedef_name`
  * Structs, unions, enums: `struct_name`, `enum_name`
  * Functions: `parse_tokens()`, `sys_open()`
  * Variables, parameters, local variables: `arg_count`, `buffer_ptr`
  * Struct and union members: `next`, `len`, `item_count`
  * Global and local scalar constants: `constexpr size_t buffer_limit = 4096;`
* `UPPER_CASE`:
  * Macro definitions: `#define MVS_DSN_MAX 44`
  * Enum constants: `ENUM_VALUE_ONE`, `STATUS_OK`
  * Header guards: `PROJECT_MODULE_H`
  * Macro-style constants replaced by `constexpr`: `constexpr size_t CSI_WORK = 4096;` is permitted when mimicking MVS macro constants.

## 3. Formatting, Linting, and Documentation

### 3.1 Clang-Format Specification
Formatting is strictly enforced via `.clang-format` based on LLVM style, and CI runs `make format-check` (`clang-format --dry-run --Werror`):
* Indentation: 4 spaces (no tabs).
* Column limit: 80 characters.
* Braces: Attached (`BreakBeforeBraces: Attach`).
* Single-line statements:
  * `AllowShortFunctionsOnASingleLine: None`
  * `AllowShortIfStatementsOnASingleLine: Never` (every `if` body must be on its own line).
* Switch statements: `IndentCaseLabels: false`.
* Includes: `SortIncludes: false` (order of z/OS system headers is semantically significant).

### 3.2 Clang-Tidy Policy
* `.clang-tidy` is an absolute project gate. Run `make tidy` before committing.
* Clean ratchet rule: A patch or pull request must introduce zero new clang-tidy findings.
* Suppressions: A false positive must be suppressed locally with `// NOLINT(check-name): reason` explaining why the suppression is necessary. Check-level disabling in `.clang-tidy` requires documented justification.

### 3.3 Documentation Standards
* Header comments: Every file must begin with a description of its responsibility, system assumptions, and MVS interfaces.
* Doxygen markup is for interfaces: every function and every type gets a `/** @brief ... */` block at its point of definition. Header prototypes do not duplicate docblocks present at the definition.
* Do not document what the code already says: a variable, struct member, enum value or macro whose name and type explain it gets no comment, or a one-line `/* ... */` only for the unit, invariant or meaning the declaration cannot show.
* Keep the comments that carry information: MVS control-block names, offsets and bit layouts, enum-to-syntax mappings, and unusual invariants or caveats.
* Focus on Intent: Comments must explain *why* an operation is performed, which MVS control blocks are affected, or why specific error handling is in place, rather than restating the C syntax.

## 4. Memory Safety and Allocation Model

### 4.1 Zero Undefined Behavior Policy
* Absolute prohibition of uninitialized reads, signed integer overflows, and out-of-bounds array access.
* Banned functions: `strcpy`, `strcat`, `sprintf`, `vsprintf`, `gets`. Use bounded string builders, `snprintf`, or explicit length-tracked memory copies.
* Integer conversions: Avoid casting pointers to integers or integers to pointers unless interfacing with low-level MVS control blocks (e.g., PSA offset pointers).

### 4.2 Allocation Architecture
* Minimizing Dynamic Allocation: Prefer stack allocation, fixed-size structures, or caller-provided output buffers for predictable performance.
* Bump Arenas for Dynamic Work: When dynamic lifetime is required (e.g., AST construction, command expansion, token lists), use chunked bump arenas:
  * Allocate memory sequentially from pre-allocated blocks.
  * Release entire arenas or roll back to an `arena_marker` in one operation.
  * Disallow scattered individual `malloc`/`free` calls across data structures.
* Recursive Functions: Must be bounded by an explicit stack-depth guard or runtime stack-limit check, never unconstrained.
* Variable-Length Arrays (VLAs): Stack VLAs (`char buf[n];`) are strictly forbidden even though C23 separates variably-modified pointer types from VLAs.
* Single-Exit Resource Cleanup (`goto cleanup;`): Mandatory for every C function that acquires resources (heap memory, file descriptors, `FILE *`, `DIR *`, spawn attributes, temporary files/directories) and has more than one exit path:
  * Initialize every owned resource to a safe sentinel (`nullptr`, `-1`, `false`) before the first fallible operation, and initialize the return status to failure.
  * On error or early completion, assign the return status and jump with `goto cleanup;` instead of duplicating teardown calls across `return` statements.
  * At the `cleanup:` label, release every acquired resource in reverse order of acquisition with sentinel checks, then `return` once.

### 4.3 Parsers of Untrusted Input
Code that decodes bytes the shell did not write itself is where memory-safety bugs come from: script text (lexer, parser, here-documents), expansion and arithmetic, patterns, `printf` formats, history and completion input, MVS names, and anything read back from z/OS (catalog and CSI records, PDS directories, the TIOT, `__amrc`). Every such parser has to have been fuzzed or reviewed before a release that changes it.

* Fuzzed: a `libFuzzer` target under `fuzz/` reaches the changed code, and before the release it has run under ASan + UBSan for at least 10 minutes, or until its coverage stops growing, with no finding open. CI's `make fuzz` smoke run does not count; it only shows that the targets still build.
* Reviewed, where a target cannot reach the code (a z/OS control block, a decoder behind a system call): a written review in the pull request, done as its own pass and not by the change that wrote the code, naming what it reads, the bounds it trusts, and the test that holds each bound.
* A new parser of untrusted input does not merge without its fuzz target, or that review.
* The release notes say, for each such parser that changed, which of the two it had.

### 4.4 Proofs
The proofs in `formal/` (ESBMC, `make prove`) hold for every release. They are not run for each merge: `.github/workflows/release.yml` runs them on the release's pull request (branch `release/X`) and on its tag, and a release is not published until they pass. They need an ESBMC built with the Bitwuzla solver (`-DENABLE_BITWUZLA=ON`; the release binaries have it): with Z3 alone some run out of time.

* A proof counts only if it can fail. Mark what it has to get to with `REACH()`, and before merging a new one plant the bug it is there to catch and see it caught.
* A change that breaks a proof fixes the code or, with the reason in the commit, the proof. It does not lower what is proved to make it pass.

## 5. z/OS Platform and Character Set Rules

### 5.1 Dual-Encoding Awareness (ASCII and EBCDIC)
Projects build in ASCII mode (`-fzos-le-char-mode=ascii`, CCSID 819 / ISO8859-1) or native EBCDIC mode (CCSID 1047):
* No in-band control markers: Never use byte values in the `0x80`-`0xFF` range as internal state flags; in IBM-1047, `0x81` represents the letter `'a'`.
* Non-contiguous alphabet safety: In EBCDIC, letters `a`-`z` and `A`-`Z` are not contiguous. Never perform pointer or integer arithmetic assuming sequential alphabetic values. Character classification must always use standard `<ctype.h>` functions (`isalpha`, `isdigit`, `isspace`).
* Character literals: Always write character literals (`'a'`, `'\n'`), never hexadecimal ASCII numeric literals.
* Control codes: Where terminal or protocol escapes are required, abstract the values (e.g., via `charset.h`) so appropriate ASCII (`0x1B`) or EBCDIC sequences are selected at compile time.

### 5.2 File Tagging and Automatic Conversion
* Tagging: On z/OS UNIX, source code and text files are tagged ISO8859-1 (`chtag -t -c ISO8859-1`).
* Files the program creates: In an ASCII build, tag a file opened for writing ISO8859-1 (CCSID 819) at open time via `setccsid()`/`__fchattr()`, the call double-guarded with `#ifdef __MVS__` and `#if (__CHARSET_LIB == 1)`; the shell equivalent is `chtag -tc819`. Bytes and tag then agree, and Language Environment converts for whatever reads the file, EBCDIC tool or ASCII tool. This is the zopen community's convention: [C pipe, C open do not tag newly created file descriptors](https://zopen.community/Guides/CommonSolutions#c-pipe-c-open-do-not-tag-newly-created-file-descriptors).
* Never retag or reconvert a descriptor the program did not create: inherited stdin, stdout and stderr, and the open file description behind them, belong to whoever started the program. A tag or `F_CONTROL_CVT` change there is visible to every program that later shares it -- whoson 1.12 left a shell writing raw ASCII at an EBCDIC pty by switching conversion off at exit, and 1.13 briefly pinned a CCSID on a loop pipe by restoring a state it had read from that pipe. Saving the setting at startup and putting it back at exit (whoson 1.14) is not enough either: it still writes to the shell's description on every run, so a version mismatch or a crash between the two calls breaks the session. A terminal is left alone.
* A shell is the one program that creates the pipes and files other programs write into, so zash does not tag those 819 itself: a new file gets a deferred tag, which the system fills in with the CCSID of the first program to write, and conversion is switched on for the descriptor (`sys_redir_tag()` in `sys_zos.c`). What zash writes is therefore 819, as the rule above has it, and an EBCDIC program's output keeps its own bytes and its own tag. A pipe or FIFO is tagged outright, because a waiting reader would settle a deferred tag in the writer's place: 819, or 1047 when one of z/OS's own programs writes to it. `docs/tagging.md` has the rules and the test for each; change it before the code. Files only zash writes (here-documents, staged data sets) are tagged 819 outright. An untagged, non-terminal standard output or error that is a regular file or FIFO is EBCDIC by z/OS convention and is written as such (`sys_init()`).
* zash does not link zoslib, and leaves two things alone that zoslib changes. Standard input it inherits is never converted, so EBCDIC text on an untagged one reaches `read` as raw bytes (`tests/zos/untagged-stdin.sh`); an untagged file zash itself opens with `<` is converted when it is plainly text. And the environment: no `_BPXK_AUTOCVT`, `_EDC_SUSV3` or `_CEE_RUNOPTS` changes for its children, only `_EDC_SIG_DFLT` when unset, and `_BPXK_AUTOCVT=ON` when unset for a program that replaces the shell: a spawned one inherits that state, and exec drops it.
* Runtime Conversion: Use `fcntl(fd, F_CONTROL_CVT, ...)` with `cvtcmd` set to `SETCVTON` (IBM-1047 and ISO8859-1 only), `SETCVTALL` (any pair Unicode services support, before the first read or write) or `SETCVTOFF` to manage programmatic conversion, and `QUERYCVT` to read the setting in effect. Change it only on a descriptor the program created. A terminal is never one of them: the shell shares that open file description, so arming it, switching it off, or saving and restoring it all reach the shell's own writes. Write ASCII at a terminal and let the runtime convert it (measured: a plain `printf` of ASCII at an ssh pty arrives readable in zash, bash, zsh and `sh`, while the same bytes through a container that disarms conversion garble the session).

### 5.3 System Data Areas and Control Blocks
* Reading MVS Control Blocks:
  * Read control blocks (PSA, CVT, ASVT, ASCB, CSCB) using explicit `memcpy` into packed structures.
  * Never cast raw memory stream offsets directly to structs.
  * Offsets must be pinned by `static_assert` matching IBM macro specifications.
* Multi-byte Fields: All multi-byte integers stored in MVS data areas are big-endian. Read them explicitly using big-endian byte reconstruction or validated `memcpy`.

### 5.4 Alignment and Packing of Control-Block Structures
A structure that mirrors an MVS data area is a claim about storage the program does not own. The compiler is free to pad between members and at the end, so the claim is checked by the compiler, not trusted.

* Default layout: members are aligned on their natural boundary, a structure ends on its natural boundary, and the alignment of a structure is that of its strictest member. Padding therefore appears wherever the documented block has none (`z/OS XL C/C++ Language Reference`, `#pragma pack`, "Defaults").
* Pin the layout with `static_assert`: every field the code reads gets `static_assert(offsetof(type, field) == X, "type.field")`, and every interface size gets `static_assert(sizeof(type) == Y)`. Where the documented block does not include the compiler's trailing padding, assert the offset just past the last field instead of `sizeof`.
* State the alignment in the source even when the compiler's natural alignment already satisfies it. The alignment belongs to the interface, not to the current member list, so writing it records the requirement where the next editor will read it, and the build fails if a member change takes it away. This is code as documentation, and it is required rather than optional:

```c
typedef struct os31_blk {
    uint32_t parm[3];                  /**< +0   3-word OS parameter list */
    alignas(4) unsigned char save[72]; /**< +12  72-byte save area */
    unsigned char reason[4];           /**< +84  CSI reason area */
    uint32_t ep;                       /**< +88  cached EPA from LOAD */
    /* ... */
} os31_blk;

static_assert(alignof(os31_blk) == 4, "os31_blk: fullwords");
static_assert(offsetof(os31_blk, save) == 12, "os31_blk.save");
```

* `alignas` can only raise alignment, never lower it. Where the documented block has no padding and the compiler would insert some, the gap is stated explicitly: a reserved `unsigned char` member covering the documented unused bytes keeps every later offset checkable and readable, and a packed structure with `static_assert(alignof(type) == 1)` is the fallback when the block really is byte-dense. `#pragma pack` applies to every aggregate that follows it in the file and cannot be scoped to one type; do not use it in a header other structures share.
* Packed and non-packed structures are different, incompatible types: they cannot be assigned to each other or passed where the other is expected (`z/OS XL C/C++ Language Reference`, "Compatibility of structures, unions, and enumerations"). An interface that crosses C and HLASM, or two translation units, therefore has to agree on the packing as well as on the field order.
* Never cast a pointer to a structure over a data area and dereference it. Bytes read from a data area, a buffer or a stream carry no alignment guarantee, and the structure's alignment requirement is a promise the data area never made; copy them out with `memcpy` into a local first (4.1, 5.3). A packed overlay is the exception, and only when its accessors copy bytes rather than trusting the overlay's own layout.
* An object handed to an OS service or an AMODE 24/31/64 routine is aligned for that interface: `alignas` on the object, plus a `static_assert` on `alignof`. A 72-byte save area starts on a word boundary; a save area of 144 bytes or more starts on a doubleword boundary (`MVS Programming: Assembler Services Guide`, "Caller-provided save area").
* z/OS accepts an alignment attribute of at most 8 bytes in 32-bit mode and 16 bytes in 64-bit mode; a larger value is a compile error (`z/OS XL C/C++ Language Reference`, "The aligned variable attribute").

## 6. Assembler (HLASM) Integration Standards

### 6.1 Policy on Assembler Usage
* Assembler routines are strictly restricted to leaf functions requiring capabilities not accessible from C (such as MVS system macros without callable APIs, or hardware instructions like `TRTE` / `CLST` where performance benchmarks justify them).
* Every assembler routine must have an equivalent C reference implementation used for testing and off-platform Linux verification. Exception: `src/zos_os31.s` has no C reference -- it only switches to AMODE 31 to call OS-linkage system services (IGGCSI00, BPXWDY2), which C cannot express, so there is nothing to compare on Linux. It is tested on z/OS instead: `tests/zos/builtins.sh`, `tests/zos/dstest.sh` and `tests/zos/i-dsnarrow.sh` run it through `alloc`/`free` and the catalog, and `make zos-thunkcheck` (`tests/zos/os31.dbx`) proves its save-stack contract.
* Assembler files use the `.s` suffix and are assembled with `as -mgoff`.

### 6.2 Register Equates Placement and Format
Register equates must be placed at the very bottom of the assembler source file.

Every register equate must be explicitly defined from `R0` through `R15`:

```hlasm
* ====================================================================
* Register Equates (Mandatory at bottom of source)
* ====================================================================
R0       EQU   0
R1       EQU   1
R2       EQU   2
R3       EQU   3
R4       EQU   4
R5       EQU   5
R6       EQU   6
R7       EQU   7
R8       EQU   8
R9       EQU   9
R10      EQU   10
R11      EQU   11
R12      EQU   12
R13      EQU   13
R14      EQU   14
R15      EQU   15
         END
```

Instructions and macro operands must always refer to registers using their equate names (such as `R3`, `R11`, `R15`, or `MCSOPER NAME=(R5)`). Bare numeric register references (e.g., `LR 15,1` or `L 1,0(2)`) are forbidden so registers cannot be confused with lengths, displacements, or immediate constants.

### 6.3 Field and Offset Equates
Data area offsets and structure field offsets used in assembler routines must each have an explicit equate defined alongside comments:

```hlasm
ZR_RC    EQU   20                  Return code offset in request block
ZR_WORK  EQU   24                  Work area pointer offset
```

The C caller must verify these identical offsets using `static_assert`:

```c
static_assert(offsetof(zreq, rc) == 20, "zreq.rc offset mismatch with ZR_RC");
```

### 6.4 XPLINK Assembler Rules and Caveats
When interfacing assembler with XPLINK C modules:
* Read-Only CSECTs: In an XPLINK environment, assembler CSECTs are loaded into read-only storage. Attempting to write into a local data word within the CSECT causes an `0C4` abend. All dynamic work areas, save areas, and return buffers must reside in caller-supplied storage passed by address.
* Base Register Setup: Do not use address constants like `=A(csect_name)` to initialize base registers; the XPLINK binder resolves address constants to function descriptors rather than code entry points. Use relative instructions, or the `BASEREG` of `CELQPRLG`.
* Register Pairs in System Macros: When passing register pairs to MVS macros (e.g., `WKAREA`), use doubled parentheses: `WKAREA=((R4),(R5))`. Single parentheses like `WKAREA=(4,5)` are interpreted by HLASM as literal address constants rather than register specifications.
* LE Conformance: A routine called from C is an XPLINK function. Begin it with `CELQPRLG` and end it with `CELQEPLG` (`CEE.SCEEMAC`), declare it in C without `#pragma linkage`, take parameters from R1-R3 and return in R3. With `#pragma linkage(routine, OS)` it has no PPA1 and no stack frame, and tracebacks leave it out and give a wrong offset for its caller.
* Leaving the LE Stack: Before calling code that may use R4 for itself, such as any MVS service with OS linkage, store R4 in `CEELCA_SAVSTACK`; set the field back to zero after the call (*Language Environment Vendor Interfaces*, "Saving the stack pointer"). Without it an abend in the service ends the process with no handler and no CEEDUMP. No LE service may be called in between.
* Entry Names: Entry points exported by HLASM are uppercase; bind them in C with that name or with `__asm__("ENTRYNAME")`.

## 7. Build System (Makefiles)

### 7.1 POSIX Makefile Compliance
Makefiles must conform strictly to standard POSIX make specifications. They must execute correctly under both z/OS native `make` and GNU `make`.

Prohibited non-standard constructs:
* Do not use GNU extensions such as `:=`, `?=`, `ifeq`, `endif`, or `$(shell ...)`.
* Do not use pattern rules (such as `%.o: %.c`).

`tools/mk2ninja.c` (`make ninja`) reads the same subset and nothing more, so a construct it rejects does not belong in the Makefile.

Use standard inference rules:

```makefile
.c.o:
	$(CC) $(CFLAGS) $(CPPFLAGS) -c $< -o $@
```

Target naming conventions:
* `all`: Default build.
* `check`: Run the test suite.
* `format`: Run `clang-format -i` across all C headers and source files.
* `format-check`: Verify formatting with `clang-format --dry-run --Werror`; CI runs this.
* `tidy`: Run `clang-tidy` using `.clang-tidy`.
* `clean`: Remove binaries and intermediate build artifacts -- every one of them, by pattern rather than by an enumerated list of targets (7.2).

### 7.2 Build Output Discipline
A build writes files, and where they land decides whether `clean` can be trusted. Every generated file is either under one generated directory or matchable by a name pattern, and `clean` deletes by those patterns instead of naming individual targets.

* Generated files live under one directory: `build/` holds what a build writes and nothing else needs, including helpers compiled from `tests/tools/`, generated reference docs (`build/docs/`), logs, scratch and the z/OS work directories. `cov/` and `tests/out/` are the same idea for coverage and test output. A new generated directory is named in `clean` once, and nothing inside it ever is.
* Products keep their own names, and those names are a pattern. A program the user runs cannot hide in `build/`: it is `zash`, beside `zash-asan` and a hand-built `zash64`. The rule that keeps `clean` complete is that every product starts with the program name, so one `rm -f zash*` covers a variant nobody has thought of yet -- including the `zash64e23` an afternoon experiment leaves in the root.
* What else the root collects is named `*.o` or `*.txt`: object files wherever an ad-hoc compile dropped them, and the log a suite or benchmark run was redirected into. Both are deleted by pattern, so no target ever has to add a line.
* `clean` deletes by pattern, never by an enumerated list of targets. The list is correct the day it is written and stops being complete the first time a target is added, and the failure is silent: the tree fills with stale artifacts that a later build picks up or a `git status` has to explain, and every new variant becomes an edit plus a review.
* Nothing under version control lives in a directory `clean` removes: a generator script goes next to what it generates (`docs/spec-pdf.sh` beside `docs/zash-spec.typ`), because `rm -rf build` has to stay safe to run at any time.
* In-source builds are not prohibited: `make` is run from the source root and owns the build state there. This section fixes where the output goes and that `clean` removes all of it, not how the build is invoked.
* The usual cure is an out-of-tree build -- one object directory, `clean` is one `rm -rf`, the source tree stays pristine. POSIX make cannot express it without the extensions 7.1 forbids (`VPATH`, `%.o: %.c`), the inference rule writes `$@` beside its prerequisite by definition, and a recursive `cd build && make -f ../Makefile` costs every target its relative paths. The naming discipline above gets the same guarantee -- one `rm -rf` plus one glob at the end -- while keeping the flat, portable makefile, and that is why the rule is about names.

### 7.3 Unity Build
The builds of the shell compile one file, `src/unity.c`, which `#include`s the platform layer and then the other sources. Only `zash-dbg` and `zash-rdbg` compile the sources separately, because the z/OS listing formatter cannot take them all at once.

* File-scope names, `static` ones included, are unique across `src/`. The compiler reports two functions or types of one name. It does not report two uninitialized objects: `static int depth;` in two files is one object, shared without a warning.
* A function has the narrowest linkage that works (`src/linkage.h`): `static` when one file uses it; `UNITY_STATIC`, on the prototype and the definition, when other files of the shell do (`MVS_STATIC` when only z/OS defines it); no marker only when `zashcheck` or `zashfmt` uses it. `make zos-lint` checks this (`ci/check-linkage.sh`).
* A new source file goes into `src/unity.c` and into `COMMON` or `MVSSRC` in the Makefile. `make zos-lint` fails when the lists differ.
* Every source still compiles by itself and includes what it uses. `make zos-lint`, `make tidy` and the fuzz targets build the files separately.
* A macro a `.c` file defines for its own use is `#undef`ed when it is done with, or has a name no other file uses.
* `src/unity.c` is committed, not written by a recipe: text a z/OS shell writes is EBCDIC, and the sources are ISO8859-1.
