/**
 * @file runtest.c
 * @brief Fast, standalone parallel C23 test runner for POSIX and z/OS.
 *
 *     runtest [options] [path ...]
 *
 * Discovers and runs tests concurrently in isolated per-worker scratch
 * directories using spawn() on z/OS and posix_spawnp() on POSIX systems
 * (zero harness fork()s).  Supports both exit-code tests (0 = pass, 77 = skip)
 * and golden-file (.exp) tests with in-memory comparison and diff on failure.
 *
 * System assumptions:
 *   - Built as 64-bit ASCII C23 on z/OS (-fzos-le-char-mode=ascii) or Linux.
 *   - On z/OS, tags generated output files ISO8859-1 (CCSID 819) via F_SETTAG
 *     when __CHARSET_LIB == 1 and enables LE autoconversion if off.
 */
#ifdef __MVS__
#include <_Nascii.h>
#endif
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#if !defined(__MVS__) && __has_include(<stdckdint.h>)
#include <stdckdint.h>
#else
#define ckd_add(res, a, b) __builtin_add_overflow((a), (b), (res))
#define ckd_mul(res, a, b) __builtin_mul_overflow((a), (b), (res))
#endif

extern char **environ;

static constexpr size_t TIMING_TOP = 15;
static constexpr size_t MAX_PATTERNS = 32;
static constexpr int MAX_DEPTH = 32;
static const char DEFAULT_STATE_FILE[] = ".runtest-failed";

/** @brief Growable byte buffer. */
typedef struct buf {
    char *data;
    size_t len;
    size_t cap;
} buf;

/** @brief Growable list of heap strings. */
typedef struct strlist {
    char **v;
    size_t n;
    size_t cap;
} strlist;

/** @brief One discovered test case. */
typedef struct test_case {
    char *path;     /* absolute path to the test file */
    char *name;     /* display name relative to search root */
    char *exp_path; /* golden .exp path if present, else nullptr */
} test_case;

/** @brief One finished test's wall time, for -t. */
typedef struct timing {
    double secs;
    size_t test_idx;
} timing;

/** @brief Active worker slot. */
typedef struct slot {
    pid_t pid;
    double start;
    size_t test_idx;
    char dir[PATH_MAX];
    char pwd_env[PATH_MAX + 5];
    char out_path[PATH_MAX];
    char **envp;
} slot;

/** @brief Parsed CLI configuration. */
typedef struct config {
    const char *runner;
    const char *wrapper;
    const char *ext;
    const char *exp_suffix;
    const char *state_file;
    const char *patterns[MAX_PATTERNS];
    size_t npatterns;
    int jobs;
    int timeout_sec;
    bool verbose;
    bool timings;
    bool fail_fast;
    bool rerun_failed;
    bool update_exp;
    bool list_only;
    bool tap;
} config;

static char g_work[PATH_MAX];
static volatile sig_atomic_t g_interrupted;

/** @brief Reallocate an array of `n` elements of `size` bytes with overflow
 * check. */
[[nodiscard]] static void *xrealloc(void *p, size_t n, size_t size) {
    size_t total = 0;
    if (ckd_mul(&total, n, size))
        abort();
    void *q = realloc(p, total);
    if (!q)
        abort();
    return q;
}

/** @brief Duplicate a NUL-terminated string, aborting on OOM. */
[[nodiscard]] static char *xstrdup(const char *s) {
    char *p = strdup(s);
    if (!p)
        abort();
    return p;
}

/** @brief Append `n` bytes from `s` to `b`, keeping `b->data` NUL-terminated.
 */
static void buf_put(buf *b, const char *s, size_t n) {
    size_t need = 0;
    if (ckd_add(&need, b->len, n) || ckd_add(&need, need, 1))
        abort();
    if (!b->data || need > b->cap) {
        size_t ncap = b->cap ? b->cap : 4096;
        while (ncap < need) {
            if (ckd_mul(&ncap, ncap, 2))
                abort();
        }
        b->data = xrealloc(b->data, ncap, 1);
        b->cap = ncap;
    }
    if (n)
        memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
}

/** @brief Release buffer storage and reset to empty. */
static void buf_free(buf *b) {
    free(b->data);
    *b = (buf){};
}

/** @brief Append a copy of `s` to string list `l`. */
static void strlist_add(strlist *l, const char *s) {
    if (l->n == l->cap) {
        size_t ncap = 16;
        if (l->cap && ckd_mul(&ncap, l->cap, 2))
            abort();
        l->v = xrealloc(l->v, ncap, sizeof *l->v);
        l->cap = ncap;
    }
    l->v[l->n++] = xstrdup(s);
}

/** @brief Return true if `s` is present in `l`. */
static bool strlist_has(const strlist *l, const char *s) {
    for (size_t i = 0; i < l->n; i++)
        if (strcmp(l->v[i], s) == 0)
            return true;
    return false;
}

/** @brief Free all strings in `l` and reset it to empty. */
static void strlist_free(strlist *l) {
    for (size_t i = 0; i < l->n; i++)
        free(l->v[i]);
    free(l->v);
    *l = (strlist){};
}

/** @brief Recursively remove a directory or file, bounded by `MAX_DEPTH`. */
static void rm_rf(const char *path, int depth) {
    DIR *d = nullptr;
    struct stat st = {};
    if (depth > MAX_DEPTH)
        goto cleanup;
    if (lstat(path, &st) < 0)
        goto cleanup;
    if (!S_ISDIR(st.st_mode)) {
        (void)unlink(path);
        goto cleanup;
    }
    d = opendir(path);
    if (d) {
        const struct dirent *e;
        while ((e = readdir(d)) != nullptr) {
            if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
                continue;
            char child[PATH_MAX];
            int n = snprintf(child, sizeof child, "%s/%s", path, e->d_name);
            if (n > 0 && (size_t)n < sizeof child)
                rm_rf(child, depth + 1);
        }
    }
cleanup:
    if (d) {
        (void)closedir(d);
        (void)rmdir(path);
    }
}

/** @brief Async-signal-safe handler that requests clean shutdown. */
static void on_signal(int sig) {
    (void)sig;
    g_interrupted = 1;
}

/** @brief Write all `len` bytes to `fd`, retrying EINTR and short writes. */
static int write_all(int fd, const char *p, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, p + off, len - off);
        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0)
            return -1;
        off += (size_t)w;
    }
    return 0;
}

/** @brief Read an entire file into `b`. Returns false on open/read error. */
[[nodiscard]] static bool read_file_all(const char *path, buf *b) {
    bool ok = false;
    int fd = -1;
    b->len = 0;
    fd = open(path, O_RDONLY);
    if (fd < 0)
        goto cleanup;
    char tmp[8192];
    for (;;) {
        ssize_t n = read(fd, tmp, sizeof tmp);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            goto cleanup;
        }
        if (n == 0)
            break;
        buf_put(b, tmp, (size_t)n);
    }
    if (!b->data)
        buf_put(b, "", 0);
    ok = true;
cleanup:
    if (fd >= 0)
        (void)close(fd);
    return ok;
}

/** @brief Write `data[0..len)` to `path`, tagging ISO8859-1 on z/OS ASCII
 * builds. */
[[nodiscard]] static bool write_file_all(const char *path, const char *data,
                                         size_t len, mode_t mode) {
    bool ok = false;
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd < 0)
        goto cleanup;
#ifdef __MVS__
#if (__CHARSET_LIB == 1)
    struct file_tag tag = {.ft_ccsid = 819, .ft_txtflag = 1};
    (void)fcntl(fd, F_SETTAG, &tag);
#endif
#endif
    if (write_all(fd, data, len) != 0)
        goto cleanup;
    ok = true;
cleanup:
    if (fd >= 0)
        (void)close(fd);
    return ok;
}

/** @brief Find an executable `name` on PATH into `out`. */
static bool find_on_path(const char *name, char *out, size_t outsz) {
    const char *path = getenv("PATH");
    if (!path)
        return false;
    for (const char *p = path;;) {
        const char *colon = strchr(p, ':');
        size_t len = colon ? (size_t)(colon - p) : strlen(p);
        int n = snprintf(out, outsz, "%.*s/%s", (int)(len ? len : 1),
                         len ? p : ".", name);
        if (n > 0 && (size_t)n < outsz && access(out, X_OK) == 0)
            return true;
        if (!colon)
            break;
        p = colon + 1;
    }
    return false;
}

/** @brief Monotonic clock in seconds. */
static double now_sec(void) {
    struct timespec ts = {};
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/** @brief Sleep briefly while polling for timed-out children. */
static void sleep_ms(long ms) {
    struct timespec ts = {};
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (ms % 1000) * 1'000'000;
    (void)nanosleep(&ts, nullptr);
}

/** @brief Compare two test_case structs by display name for qsort(). */
static int cmp_test_case(const void *a, const void *b) {
    const test_case *ta = a;
    const test_case *tb = b;
    return strcmp(ta->name, tb->name);
}

/** @brief Compare two timing entries descending by wall seconds for qsort(). */
static int cmp_timing_desc(const void *a, const void *b) {
    double x = ((const timing *)a)->secs;
    double y = ((const timing *)b)->secs;
    return (x < y) - (x > y);
}

/** @brief Return true if `name` ends with `suffix`. */
static bool ends_with(const char *name, const char *suffix) {
    size_t nlen = strlen(name);
    size_t slen = strlen(suffix);
    return nlen >= slen && strcmp(name + nlen - slen, suffix) == 0;
}

/**
 * @brief Locate a sibling `.exp` file for `test_path`, if one exists.
 * @return Heap-allocated path, or nullptr if none exists.
 */
static char *find_exp_path(const char *test_path, const char *exp_suffix) {
    const char *slash = strrchr(test_path, '/');
    const char *dot = strrchr(test_path, '.');
    size_t base_len = (dot && (!slash || dot > slash))
                          ? (size_t)(dot - test_path)
                          : strlen(test_path);
    char cand[PATH_MAX];
    if (exp_suffix && *exp_suffix) {
        int n = snprintf(cand, sizeof cand, "%.*s%s.exp", (int)base_len,
                         test_path, exp_suffix);
        if (n > 0 && (size_t)n < sizeof cand && access(cand, R_OK) == 0)
            return xstrdup(cand);
    }
    int n = snprintf(cand, sizeof cand, "%.*s.exp", (int)base_len, test_path);
    if (n > 0 && (size_t)n < sizeof cand && access(cand, R_OK) == 0)
        return xstrdup(cand);
    return nullptr;
}

/** @brief Append a discovered test case to `list`. */
static void add_test_case(test_case **list, size_t *count, size_t *cap,
                          const char *full, const char *name,
                          const char *exp_suffix) {
    if (*count == *cap) {
        size_t ncap = 64;
        if (*cap && ckd_mul(&ncap, *cap, 2))
            abort();
        *list = xrealloc(*list, ncap, sizeof **list);
        *cap = ncap;
    }
    (*list)[*count] = (test_case){
        .path = xstrdup(full),
        .name = xstrdup(name),
        .exp_path = find_exp_path(full, exp_suffix),
    };
    (*count)++;
}

/** @brief Decide whether regular file `full` (basename `bname`) is a test. */
static bool is_candidate_test(const config *cfg, const char *full,
                              const char *bname) {
    if (bname[0] == '.' || ends_with(bname, ".exp"))
        return false;
    if (cfg->ext)
        return ends_with(bname, cfg->ext);
    if (cfg->runner)
        return ends_with(bname, ".sh");
    if (access(full, X_OK) == 0)
        return true;
    char *exp = find_exp_path(full, cfg->exp_suffix);
    bool has_exp = exp != nullptr;
    free(exp);
    return has_exp;
}

/** @brief Recursively discover tests under `dir`, bounded by `MAX_DEPTH`. */
static void collect_dir(const config *cfg, const char *dir, const char *prefix,
                        int depth, test_case **list, size_t *count,
                        size_t *cap) {
    DIR *d = nullptr;
    if (depth > MAX_DEPTH)
        goto cleanup;
    d = opendir(dir);
    if (!d)
        goto cleanup;
    const struct dirent *e;
    while ((e = readdir(d)) != nullptr) {
        if (e->d_name[0] == '.')
            continue;
        char full[PATH_MAX];
        int fn = snprintf(full, sizeof full, "%s/%s", dir, e->d_name);
        if (fn <= 0 || (size_t)fn >= sizeof full)
            continue;
        struct stat st = {};
        if (stat(full, &st) < 0)
            continue;
        char rel[PATH_MAX];
        int rn = prefix[0]
                     ? snprintf(rel, sizeof rel, "%s/%s", prefix, e->d_name)
                     : snprintf(rel, sizeof rel, "%s", e->d_name);
        if (rn <= 0 || (size_t)rn >= sizeof rel)
            continue;
        if (S_ISDIR(st.st_mode)) {
            collect_dir(cfg, full, rel, depth + 1, list, count, cap);
        } else if (S_ISREG(st.st_mode) &&
                   is_candidate_test(cfg, full, e->d_name)) {
            add_test_case(list, count, cap, full, rel, cfg->exp_suffix);
        }
    }
cleanup:
    if (d)
        (void)closedir(d);
}

/** @brief Build child envp with `PWD` updated to the slot's scratch dir. */
[[nodiscard]] static char **make_envp(char *pwd_entry) {
    size_t n = 0;
    while (environ[n])
        n++;
    size_t slots_n = 0;
    if (ckd_add(&slots_n, n, 2))
        abort();
    char **envp = xrealloc(nullptr, slots_n, sizeof *envp);
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        if (strncmp(environ[i], "PWD=", 4) == 0)
            continue;
        envp[k++] = environ[i];
    }
    envp[k++] = pwd_entry;
    envp[k] = nullptr;
    return envp;
}

/** @brief Spawn `argv` with stdin=`in_fd` and stdout/stderr=`out_fd`. */
static pid_t spawn_child(char *const *argv, char *const *envp, int in_fd,
                         int out_fd) {
#ifdef __MVS__
    int fd_map[3] = {in_fd, out_fd, out_fd};
    struct inheritance inh = {};
    return spawn(argv[0], 3, fd_map, &inh, (const char **)argv,
                 (const char **)envp);
#else
    posix_spawn_file_actions_t fa;
    posix_spawnattr_t attr;
    bool have_fa = false;
    bool have_attr = false;
    pid_t pid = -1;
    int rc = posix_spawn_file_actions_init(&fa);
    if (rc != 0)
        goto cleanup;
    have_fa = true;
    rc = posix_spawn_file_actions_adddup2(&fa, in_fd, 0);
    if (rc == 0)
        rc = posix_spawn_file_actions_adddup2(&fa, out_fd, 1);
    if (rc == 0)
        rc = posix_spawn_file_actions_adddup2(&fa, out_fd, 2);
    if (rc != 0)
        goto cleanup;
    rc = posix_spawnattr_init(&attr);
    if (rc != 0)
        goto cleanup;
    have_attr = true;
    sigset_t def;
    (void)sigemptyset(&def);
    (void)sigaddset(&def, SIGHUP);
    (void)sigaddset(&def, SIGINT);
    (void)sigaddset(&def, SIGQUIT);
    (void)sigaddset(&def, SIGTERM);
    (void)sigaddset(&def, SIGPIPE);
    rc = posix_spawnattr_setsigdefault(&attr, &def);
    if (rc == 0)
        rc = posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGDEF);
    if (rc == 0)
        rc = posix_spawnp(&pid, argv[0], &fa, &attr, argv, envp);
cleanup:
    if (have_attr)
        (void)posix_spawnattr_destroy(&attr);
    if (have_fa)
        (void)posix_spawn_file_actions_destroy(&fa);
    if (rc != 0) {
        errno = rc;
        return -1;
    }
    return pid;
#endif
}

/** @brief Check whether `line[0..len)` is a z/OS LE signal banner. */
static bool is_cee5_banner(const char *line, size_t len) {
    static const char mid[] = "S The signal SIG";
    static const char tail[] = " was received.";
    if (len < 8 + sizeof mid - 1 + sizeof tail - 1)
        return false;
    if (memcmp(line, "CEE5", 4) != 0)
        return false;
    for (size_t i = 4; i < 7; i++) {
        if (!isdigit((unsigned char)line[i]))
            return false;
    }
    if (memcmp(line + 7, mid, sizeof mid - 1) != 0)
        return false;
    return memcmp(line + len - (sizeof tail - 1), tail, sizeof tail - 1) == 0;
}

/**
 * @brief Normalize golden-file test output: replace test/runner paths and
 *        strip z/OS LE banners when running on z/OS.
 */
static void normalize_output(const char *in, size_t inlen, const char *script,
                             const char *runner, bool zos, buf *out) {
    out->len = 0;
    size_t slen = script ? strlen(script) : 0;
    size_t rlen = runner ? strlen(runner) : 0;
    buf line = {};
    size_t pos = 0;
    while (pos < inlen) {
        const char *nl = memchr(in + pos, '\n', inlen - pos);
        size_t end = nl ? (size_t)(nl - in) : inlen;
        line.len = 0;
        for (size_t i = pos; i < end;) {
            if (slen && end - i >= slen && memcmp(in + i, script, slen) == 0) {
                buf_put(&line, "SCRIPT", 6);
                i += slen;
            } else if (rlen && end - i >= rlen &&
                       memcmp(in + i, runner, rlen) == 0) {
                buf_put(&line, "RUNNER", 6);
                i += rlen;
            } else {
                buf_put(&line, in + i, 1);
                i++;
            }
        }
        if (zos && line.data) {
            if (is_cee5_banner(line.data, line.len)) {
                pos = nl ? end + 1 : inlen;
                continue;
            }
            for (size_t i = 0; i + 9 <= line.len; i++) {
                if (memcmp(line.data + i, "EDC", 3) == 0 &&
                    isdigit((unsigned char)line.data[i + 3]) &&
                    isdigit((unsigned char)line.data[i + 4]) &&
                    isdigit((unsigned char)line.data[i + 5]) &&
                    isdigit((unsigned char)line.data[i + 6]) &&
                    line.data[i + 7] == 'I' && line.data[i + 8] == ' ') {
                    memmove(line.data + i, line.data + i + 9,
                            line.len - (i + 9));
                    line.len -= 9;
                    if (line.len && line.data[line.len - 1] == '.')
                        line.len--;
                    break;
                }
            }
        }
        if (line.data)
            buf_put(out, line.data, line.len);
        if (nl)
            buf_put(out, "\n", 1);
        pos = nl ? end + 1 : inlen;
    }
    if (!out->data)
        buf_put(out, "", 0);
    buf_free(&line);
}

/** @brief Print captured output indented by 4 spaces on stderr. */
static void show_output(const buf *b) {
    if (!b->data || !b->len)
        return;
    size_t pos = 0;
    while (pos < b->len) {
        const char *nl = memchr(b->data + pos, '\n', b->len - pos);
        size_t end = nl ? (size_t)(nl - b->data) : b->len;
        (void)fprintf(stderr, "    %.*s\n", (int)(end - pos), b->data + pos);
        pos = nl ? end + 1 : b->len;
    }
}

/** @brief Run `diffcmd -u exp got` without a shell, indented on stderr. */
static void show_diff(const char *diffcmd, const char *exp, const char *got,
                      int devnull, const char *work) {
    int fd = -1;
    buf out = {};
    char diff_path[PATH_MAX];
    (void)snprintf(diff_path, sizeof diff_path, "%s/diff.out", work);
    fd = open(diff_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0)
        goto cleanup;
#ifndef __MVS__
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
#endif
    char *argv[] = {(char *)diffcmd, "-u", (char *)exp, (char *)got, nullptr};
    pid_t pid = spawn_child(argv, environ, devnull, fd);
    (void)close(fd);
    fd = -1;
    if (pid < 0)
        goto cleanup;
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
        ;
    if (read_file_all(diff_path, &out))
        show_output(&out);
cleanup:
    if (fd >= 0)
        (void)close(fd);
    (void)unlink(diff_path);
    buf_free(&out);
}

/** @brief Parse a positive integer string with full error checking. */
[[nodiscard]] static bool parse_pos_int(const char *s, int *out) {
    if (!s || !*s)
        return false;
    errno = 0;
    char *end = nullptr;
    long v = strtol(s, &end, 10);
    if (errno != 0 || !end || *end != '\0' || v <= 0 || v > INT_MAX)
        return false;
    *out = (int)v;
    return true;
}

/** @brief Load newline-separated test names from `path` into `out`. */
static void load_failed_list(const char *path, strlist *out) {
    FILE *f = fopen(path, "r");
    if (!f)
        goto cleanup;
    char line[PATH_MAX];
    while (fgets(line, sizeof line, f)) {
        size_t n = strlen(line);
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r'))
            line[--n] = '\0';
        if (n)
            strlist_add(out, line);
    }
cleanup:
    if (f)
        (void)fclose(f);
}

/** @brief Save failed test names to `path`, or remove `path` if none failed. */
static void save_failed_list(const char *path, const strlist *failed) {
    FILE *f = nullptr;
    if (!failed->n) {
        (void)unlink(path);
        goto cleanup;
    }
    f = fopen(path, "w");
    if (!f)
        goto cleanup;
    for (size_t i = 0; i < failed->n; i++)
        (void)fprintf(f, "%s\n", failed->v[i]);
cleanup:
    if (f)
        (void)fclose(f);
}

/** @brief Print command-line usage help to stderr. */
static void usage(void) {
    (void)fputs(
        "usage: runtest [options] [path ...]\n"
        "  -j, --jobs N          max parallel jobs (default: CPU count, up to "
        "8)\n"
        "  -r, --runner CMD      runner/interpreter command for test files\n"
        "  -w, --wrapper CMD     wrapper prefix (e.g. \"valgrind "
        "--error-exitcode=1\")\n"
        "  -e, --ext EXT         discover files ending with EXT (e.g. .sh)\n"
        "  -k, --pattern PAT     only run tests whose name contains PAT "
        "(repeatable)\n"
        "  -T, --timeout SECS    per-test timeout in seconds\n"
        "  -x, --fail-fast       stop launching new tests after first "
        "failure\n"
        "  -F, --rerun-failed    rerun only tests that failed in the previous "
        "run\n"
        "  -s, --exp-suffix SFX  prefer <base><SFX>.exp over <base>.exp\n"
        "  -u, --update          update .exp golden files with actual output\n"
        "  -t, --timings         print timing summary (slowest tests)\n"
        "  -l, --list            list matched tests without running them\n"
        "  -v, --verbose         verbose output (print ok and skip lines)\n"
        "      --tap             emit TAP version 13 output\n"
        "  -h, --help            show this help message\n",
        stderr);
}

/** @brief Return true if `name` matches any configured `-k` pattern. */
static bool matches_patterns(const config *cfg, const char *name) {
    if (!cfg->npatterns)
        return true;
    for (size_t i = 0; i < cfg->npatterns; i++)
        if (strstr(name, cfg->patterns[i]))
            return true;
    return false;
}

/** @brief Entry point: parse options, discover tests, run in parallel, report.
 */
int main(int argc, char **argv) {
#ifdef __MVS__
    if (__ae_autoconvert_state(_CVTSTATE_QUERY) == _CVTSTATE_OFF)
        __ae_autoconvert_state(_CVTSTATE_ON);
    const bool is_zos = true;
#else
    const bool is_zos = false;
#endif
    int rc = 1;
    int devnull = -1;
    test_case *all = nullptr;
    size_t nall = 0;
    size_t cap = 0;
    size_t *queue = nullptr;
    slot *slots = nullptr;
    timing *times = nullptr;
    char *wrap_copy = nullptr;
    strlist prev_failed = {};
    strlist now_failed = {};
    buf raw = {};
    buf got = {};
    buf exp = {};
    int jobs = 0;

    config cfg = {
        .state_file = getenv("RUNTEST_STATE"),
    };
    if (!cfg.state_file || !*cfg.state_file)
        cfg.state_file = DEFAULT_STATE_FILE;

    enum : int {
        OPT_TAP = 256,
    };
    static const struct option long_opts[] = {
        {"help", no_argument, nullptr, 'h'},
        {"jobs", required_argument, nullptr, 'j'},
        {"runner", required_argument, nullptr, 'r'},
        {"wrapper", required_argument, nullptr, 'w'},
        {"ext", required_argument, nullptr, 'e'},
        {"pattern", required_argument, nullptr, 'k'},
        {"timeout", required_argument, nullptr, 'T'},
        {"fail-fast", no_argument, nullptr, 'x'},
        {"rerun-failed", no_argument, nullptr, 'F'},
        {"exp-suffix", required_argument, nullptr, 's'},
        {"update", no_argument, nullptr, 'u'},
        {"timings", no_argument, nullptr, 't'},
        {"list", no_argument, nullptr, 'l'},
        {"verbose", no_argument, nullptr, 'v'},
        {"tap", no_argument, nullptr, OPT_TAP},
        {},
    };
#ifdef __MVS__
    static const char optstr[] = ":hj:r:w:e:k:T:xFs:utlv";
#else
    static const char optstr[] = "+:hj:r:w:e:k:T:xFs:utlv";
#endif

    opterr = 0;
    int opt;
    while ((opt = getopt_long(argc, argv, optstr, long_opts, nullptr)) != -1) {
        switch (opt) {
        case 'h':
            usage();
            rc = 0;
            goto cleanup;
        case 'v':
            cfg.verbose = true;
            break;
        case 't':
            cfg.timings = true;
            break;
        case 'x':
            cfg.fail_fast = true;
            break;
        case 'F':
            cfg.rerun_failed = true;
            break;
        case 'u':
            cfg.update_exp = true;
            break;
        case 'l':
            cfg.list_only = true;
            break;
        case OPT_TAP:
            cfg.tap = true;
            break;
        case 'j':
            if (!parse_pos_int(optarg, &cfg.jobs)) {
                (void)fprintf(stderr, "runtest: invalid -j value: %s\n",
                              optarg);
                rc = 2;
                goto cleanup;
            }
            break;
        case 'T':
            if (!parse_pos_int(optarg, &cfg.timeout_sec)) {
                (void)fprintf(stderr, "runtest: invalid -T value: %s\n",
                              optarg);
                rc = 2;
                goto cleanup;
            }
            break;
        case 'r':
            cfg.runner = optarg;
            break;
        case 'w':
            cfg.wrapper = optarg;
            break;
        case 'e':
            cfg.ext = optarg;
            break;
        case 's':
            cfg.exp_suffix = optarg;
            break;
        case 'k':
            if (cfg.npatterns < MAX_PATTERNS)
                cfg.patterns[cfg.npatterns++] = optarg;
            break;
        case ':':
            (void)fprintf(stderr, "runtest: option -%c requires an argument\n",
                          optopt);
            rc = 2;
            goto cleanup;
        default:
            usage();
            rc = 2;
            goto cleanup;
        }
    }
    int argi = optind;

    char orig_cwd[PATH_MAX];
    if (!getcwd(orig_cwd, sizeof orig_cwd)) {
        perror("getcwd");
        goto cleanup;
    }

    char runner_abs[PATH_MAX] = {};
    const char *runner_cmd = cfg.runner;
    if (cfg.runner && strchr(cfg.runner, '/') && cfg.runner[0] != '/') {
        (void)snprintf(runner_abs, sizeof runner_abs, "%s/%s", orig_cwd,
                       cfg.runner);
        runner_cmd = runner_abs;
    }

    const char *default_paths[] = {"tests"};
    const char *const *roots =
        argi < argc ? (const char *const *)&argv[argi] : default_paths;
    int nroots = argi < argc ? argc - argi : 1;
    for (int i = 0; i < nroots; i++) {
        char full[PATH_MAX];
        if (roots[i][0] == '/')
            (void)snprintf(full, sizeof full, "%s", roots[i]);
        else
            (void)snprintf(full, sizeof full, "%s/%s", orig_cwd, roots[i]);
        struct stat st = {};
        if (stat(full, &st) < 0) {
            perror(roots[i]);
            goto cleanup;
        }
        if (S_ISDIR(st.st_mode)) {
            collect_dir(&cfg, full, "", 0, &all, &nall, &cap);
        } else if (S_ISREG(st.st_mode)) {
            add_test_case(&all, &nall, &cap, full, roots[i], cfg.exp_suffix);
        }
    }
    if (nall > 1)
        qsort(all, nall, sizeof *all, cmp_test_case);

    if (cfg.rerun_failed)
        load_failed_list(cfg.state_file, &prev_failed);

    queue = xrealloc(nullptr, nall ? nall : 1, sizeof *queue);
    size_t nqueue = 0;
    for (size_t i = 0; i < nall; i++) {
        if (!matches_patterns(&cfg, all[i].name))
            continue;
        if (cfg.rerun_failed && !strlist_has(&prev_failed, all[i].name))
            continue;
        queue[nqueue++] = i;
    }

    if (cfg.list_only) {
        for (size_t i = 0; i < nqueue; i++)
            (void)printf("%s\n", all[queue[i]].name);
        rc = 0;
        goto cleanup;
    }

    if (cfg.tap)
        (void)printf("TAP version 13\n1..%zu\n", nqueue);

    if (nqueue == 0) {
        if (!cfg.tap)
            (void)printf("runtest: 0 passed, 0 skipped, 0 failed\n");
        rc = 0;
        goto cleanup;
    }

    const char *tmpdir = getenv("TMPDIR");
    (void)snprintf(g_work, sizeof g_work, "%s/runtest.%ld",
                   tmpdir && *tmpdir ? tmpdir : "/tmp", (long)getpid());
    if (mkdir(g_work, 0700) < 0) {
        perror(g_work);
        g_work[0] = '\0';
        goto cleanup;
    }
    (void)signal(SIGINT, on_signal);
    (void)signal(SIGTERM, on_signal);

    char diffcmd[PATH_MAX];
    if (!find_on_path("gdiff", diffcmd, sizeof diffcmd))
        (void)snprintf(diffcmd, sizeof diffcmd, "diff");

    devnull = open("/dev/null", O_RDONLY);
    if (devnull < 0) {
        perror("/dev/null");
        goto cleanup;
    }
#ifndef __MVS__
    (void)fcntl(devnull, F_SETFD, FD_CLOEXEC);
#endif

    char *wrap_argv[32];
    int nwrap = 0;
    if (cfg.wrapper && *cfg.wrapper) {
        wrap_copy = xstrdup(cfg.wrapper);
        for (char *p = wrap_copy; *p && nwrap < 28;) {
            while (*p == ' ' || *p == '\t')
                p++;
            if (!*p)
                break;
            wrap_argv[nwrap++] = p;
            while (*p && *p != ' ' && *p != '\t')
                p++;
            if (*p)
                *p++ = '\0';
        }
    }

    jobs = cfg.jobs;
    if (jobs <= 0) {
#ifdef __MVS__
        jobs = 4;
#else
        long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
        jobs = ncpu > 8 ? 8 : (ncpu > 1 ? (int)ncpu : 1);
#endif
    }
    if ((size_t)jobs > nqueue)
        jobs = (int)nqueue;
    if (jobs < 1)
        jobs = 1;

    slots = calloc((size_t)jobs, sizeof *slots);
    times = calloc(nqueue, sizeof *times);
    if (!slots || !times)
        abort();
    for (int s = 0; s < jobs; s++) {
        (void)snprintf(slots[s].dir, sizeof slots[s].dir, "%s/d%d", g_work, s);
        (void)snprintf(slots[s].pwd_env, sizeof slots[s].pwd_env, "PWD=%s",
                       slots[s].dir);
        (void)snprintf(slots[s].out_path, sizeof slots[s].out_path, "%s/out%d",
                       g_work, s);
    }

    int pass = 0;
    int fail = 0;
    int skip = 0;
    size_t tap_seq = 0;
    size_t ntimes = 0;
    double suite_start = now_sec();
    size_t next = 0;
    int active = 0;
    bool stop_launching = false;

    while (!g_interrupted &&
           ((next < nqueue && !stop_launching) || active > 0)) {
        while (!g_interrupted && next < nqueue && !stop_launching &&
               active < jobs) {
            int s = -1;
            for (int k = 0; k < jobs; k++) {
                if (slots[k].pid == 0) {
                    s = k;
                    break;
                }
            }
            if (s < 0)
                break;
            size_t idx = queue[next++];
            rm_rf(slots[s].dir, 0);
            if (mkdir(slots[s].dir, 0700) < 0) {
                perror(slots[s].dir);
                fail++;
                strlist_add(&now_failed, all[idx].name);
                if (cfg.fail_fast)
                    stop_launching = true;
                continue;
            }
            (void)unlink(slots[s].out_path);
            int ofd = open(slots[s].out_path, O_WRONLY | O_CREAT | O_TRUNC,
                           S_IRUSR | S_IWUSR);
            if (ofd < 0) {
                perror(slots[s].out_path);
                fail++;
                strlist_add(&now_failed, all[idx].name);
                if (cfg.fail_fast)
                    stop_launching = true;
                continue;
            }
#ifdef __MVS__
#if (__CHARSET_LIB == 1)
            /* Tag child transcript IBM-1047 text so both EBCDIC (/bin/sh) and
             * ASCII programs land consistently and LE converts on read-back. */
            struct file_tag otag = {.ft_ccsid = 1047, .ft_txtflag = 1};
            (void)fcntl(ofd, F_SETTAG, &otag);
#endif
#else
            (void)fcntl(ofd, F_SETFD, FD_CLOEXEC);
#endif
            char *cargv[36];
            int ca = 0;
            for (int w = 0; w < nwrap; w++)
                cargv[ca++] = wrap_argv[w];
            if (runner_cmd)
                cargv[ca++] = (char *)runner_cmd;
            cargv[ca++] = all[idx].path;
            cargv[ca] = nullptr;

            slots[s].envp = make_envp(slots[s].pwd_env);
            if (chdir(slots[s].dir) < 0) {
                (void)close(ofd);
                free(slots[s].envp);
                slots[s].envp = nullptr;
                fail++;
                strlist_add(&now_failed, all[idx].name);
                if (cfg.fail_fast)
                    stop_launching = true;
                continue;
            }
            pid_t pid = spawn_child(cargv, slots[s].envp, devnull, ofd);
            (void)chdir(orig_cwd);
            (void)close(ofd);
            if (pid < 0) {
                (void)fprintf(stderr, "FAIL %s (spawn: %s)\n", all[idx].name,
                              strerror(errno));
                free(slots[s].envp);
                slots[s].envp = nullptr;
                fail++;
                strlist_add(&now_failed, all[idx].name);
                if (cfg.fail_fast)
                    stop_launching = true;
                continue;
            }
            slots[s].pid = pid;
            slots[s].start = now_sec();
            slots[s].test_idx = idx;
            active++;
        }

        if (active == 0)
            break;

        int wstatus = 0;
        pid_t done = waitpid(-1, &wstatus, cfg.timeout_sec > 0 ? WNOHANG : 0);
        if (done < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        bool timed_out = false;
        if (done == 0) {
            double now = now_sec();
            for (int k = 0; k < jobs; k++) {
                if (slots[k].pid > 0 &&
                    now - slots[k].start >= (double)cfg.timeout_sec) {
                    (void)kill(slots[k].pid, SIGKILL);
                    done = waitpid(slots[k].pid, &wstatus, 0);
                    timed_out = true;
                    break;
                }
            }
            if (done <= 0) {
                sleep_ms(20);
                continue;
            }
        }

        int s = -1;
        for (int k = 0; k < jobs; k++) {
            if (slots[k].pid == done) {
                s = k;
                break;
            }
        }
        if (s < 0)
            continue;

        slots[s].pid = 0;
        times[ntimes].secs = now_sec() - slots[s].start;
        times[ntimes].test_idx = slots[s].test_idx;
        ntimes++;
        free(slots[s].envp);
        slots[s].envp = nullptr;
        active--;

        const test_case *tc = &all[slots[s].test_idx];
        int code = WIFEXITED(wstatus)     ? WEXITSTATUS(wstatus)
                   : WIFSIGNALED(wstatus) ? 128 + WTERMSIG(wstatus)
                                          : 1;
        (void)read_file_all(slots[s].out_path, &raw);
        tap_seq++;

        if (timed_out) {
            fail++;
            strlist_add(&now_failed, tc->name);
            if (cfg.tap)
                (void)printf("not ok %zu - %s # TIMEOUT (%ds)\n", tap_seq,
                             tc->name, cfg.timeout_sec);
            else
                (void)fprintf(stderr, "TIMEOUT %s (%ds)\n", tc->name,
                              cfg.timeout_sec);
            if (cfg.fail_fast)
                stop_launching = true;
            continue;
        }

        if (code == 77) {
            skip++;
            if (cfg.tap)
                (void)printf("ok %zu - %s # SKIP\n", tap_seq, tc->name);
            else if (cfg.verbose)
                (void)printf("skip %s\n", tc->name);
            continue;
        }

        if (tc->exp_path) {
            char stline[32];
            int stn = snprintf(stline, sizeof stline, "[status %d]\n", code);
            buf_put(&raw, stline, (size_t)stn);
            normalize_output(raw.data, raw.len, tc->path, runner_cmd, is_zos,
                             &got);
            if (cfg.update_exp) {
                if (write_file_all(tc->exp_path, got.data, got.len, 0644)) {
                    pass++;
                    if (cfg.tap)
                        (void)printf("ok %zu - %s\n", tap_seq, tc->name);
                    else if (cfg.verbose)
                        (void)printf("upd  %s\n", tc->name);
                } else {
                    fail++;
                    strlist_add(&now_failed, tc->name);
                    (void)fprintf(stderr, "FAIL %s (cannot update %s)\n",
                                  tc->name, tc->exp_path);
                }
                continue;
            }
            bool matched =
                read_file_all(tc->exp_path, &exp) && got.len == exp.len &&
                (got.len == 0 || memcmp(got.data, exp.data, got.len) == 0);
            if (matched) {
                pass++;
                if (cfg.tap)
                    (void)printf("ok %zu - %s\n", tap_seq, tc->name);
                else if (cfg.verbose)
                    (void)printf("ok   %s\n", tc->name);
            } else {
                fail++;
                strlist_add(&now_failed, tc->name);
                if (cfg.tap)
                    (void)printf("not ok %zu - %s\n", tap_seq, tc->name);
                else
                    (void)fprintf(stderr, "FAIL %s\n", tc->name);
                char got_path[PATH_MAX];
                (void)snprintf(got_path, sizeof got_path, "%s/got%d", g_work,
                               s);
                if (write_file_all(got_path, got.data, got.len, 0600))
                    show_diff(diffcmd, tc->exp_path, got_path, devnull, g_work);
                if (cfg.fail_fast)
                    stop_launching = true;
            }
        } else if (code == 0) {
            pass++;
            if (cfg.tap)
                (void)printf("ok %zu - %s\n", tap_seq, tc->name);
            else if (cfg.verbose)
                (void)printf("ok   %s\n", tc->name);
        } else {
            fail++;
            strlist_add(&now_failed, tc->name);
            if (cfg.tap)
                (void)printf("not ok %zu - %s # exit %d\n", tap_seq, tc->name,
                             code);
            else
                (void)fprintf(stderr, "FAIL %s (exit %d)\n", tc->name, code);
            show_output(&raw);
            if (cfg.fail_fast)
                stop_launching = true;
        }
    }

    if (g_interrupted) {
        for (int s = 0; s < jobs; s++) {
            if (slots[s].pid > 0) {
                (void)kill(slots[s].pid, SIGTERM);
                int st = 0;
                (void)waitpid(slots[s].pid, &st, 0);
                slots[s].pid = 0;
            }
        }
        rc = 130;
        goto cleanup;
    }

    save_failed_list(cfg.state_file, &now_failed);

    if (cfg.timings && ntimes && !cfg.tap) {
        double suite = now_sec() - suite_start;
        double sum = 0;
        for (size_t i = 0; i < ntimes; i++)
            sum += times[i].secs;
        qsort(times, ntimes, sizeof *times, cmp_timing_desc);
        (void)printf("slowest tests (wall seconds):\n");
        for (size_t i = 0; i < ntimes && i < TIMING_TOP; i++)
            (void)printf("  %8.3f  %s\n", times[i].secs,
                         all[times[i].test_idx].name);
        (void)printf("suite %.3f s wall, %zu tests, %.3f s summed, -j %d\n",
                     suite, ntimes, sum, jobs);
    }
    if (!cfg.tap)
        (void)printf("runtest: %d passed, %d skipped, %d failed\n", pass, skip,
                     fail);
    rc = fail == 0 ? 0 : 1;

cleanup:
    if (devnull >= 0)
        (void)close(devnull);
    if (slots) {
        for (int s = 0; s < jobs; s++)
            free(slots[s].envp);
        free(slots);
    }
    free(times);
    free(queue);
    free(wrap_copy);
    strlist_free(&prev_failed);
    strlist_free(&now_failed);
    buf_free(&raw);
    buf_free(&got);
    buf_free(&exp);
    if (all) {
        for (size_t i = 0; i < nall; i++) {
            free(all[i].path);
            free(all[i].name);
            free(all[i].exp_path);
        }
        free(all);
    }
    if (g_work[0]) {
        rm_rf(g_work, 0);
        g_work[0] = '\0';
    }
    return rc;
}
