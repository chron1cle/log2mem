/* SPDX-License-Identifier: MIT */
/*
 * Self-tests for log2. This translation unit includes the product
 * source (with its entry point renamed) so internal helpers can be
 * exercised directly, and it also drives the built program as a
 * subprocess for the end-to-end check. Stores live in a temporary
 * directory that is removed after a clean run.
 */
#define main log2_suppressed_main
#include "../log2.c"
#undef main

#include <stdarg.h>
#include <sys/wait.h>

#if defined(__GNUC__)
/* Test paths are short strings in a fresh temporary directory; the
 * compiler cannot know that from the fixed-size globals. */
#pragma GCC diagnostic ignored "-Wformat-truncation"
#endif

static int g_checks = 0;
static int g_failures = 0;
static char g_tmpdir[STORE_PATH_BYTES];
static char g_store[STORE_PATH_BYTES];
static char g_binary[STORE_PATH_BYTES];
static char g_out[1u << 20];
static uint64_t g_rng_state = 0x9e3779b97f4a7c15ULL;

static uint64_t rng_next(void)
{
    uint64_t x = g_rng_state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    g_rng_state = x;
    return x;
}

static uint64_t rng_below(uint64_t bound)
{
    if (bound == 0) {
        return 0;
    }
    return rng_next() % bound;
}

#define CHECK(cond, message)                                        \
    do {                                                            \
        g_checks++;                                                 \
        if (!(cond)) {                                              \
            g_failures++;                                           \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, \
                    (message));                                     \
        }                                                           \
    } while (0)

static int contains(const char *haystack, const char *needle)
{
    return haystack != NULL && needle != NULL &&
           strstr(haystack, needle) != NULL;
}

/* Run the tool in-process with stdout and stderr captured to g_out. */
static int runv(const char *first, ...)
{
    char *argv[16];
    int argc = 0;
    char capture_path[STORE_PATH_BYTES];
    int saved_out;
    int saved_err;
    int fd;
    int rc;
    ssize_t got;
    size_t used = 0;
    va_list ap;

    argv[argc++] = (char *)"log2";
    if (first != NULL) {
        const char *arg = first;
        va_start(ap, first);
        while (arg != NULL && argc < 15) {
            argv[argc++] = (char *)arg;
            arg = va_arg(ap, const char *);
        }
        va_end(ap);
    }
    argv[argc] = NULL;

    snprintf(capture_path, sizeof(capture_path), "%s/capture.txt",
             g_tmpdir);
    fd = open(capture_path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        fprintf(stderr, "test harness could not open its capture file\n");
        exit(2);
    }
    fflush(NULL);
    saved_out = dup(STDOUT_FILENO);
    saved_err = dup(STDERR_FILENO);
    if (saved_out < 0 || saved_err < 0 || dup2(fd, STDOUT_FILENO) < 0 ||
        dup2(fd, STDERR_FILENO) < 0) {
        fprintf(stderr, "test harness could not redirect output\n");
        exit(2);
    }
    rc = run_command(argc, argv);
    fflush(NULL);
    if (dup2(saved_out, STDOUT_FILENO) < 0 ||
        dup2(saved_err, STDERR_FILENO) < 0) {
        fprintf(stderr, "test harness could not restore output\n");
        exit(2);
    }
    close(saved_out);
    close(saved_err);

    if (lseek(fd, 0, SEEK_SET) < 0) {
        fprintf(stderr, "test harness could not rewind its capture\n");
        exit(2);
    }
    while (used + 1 < sizeof(g_out)) {
        got = read(fd, g_out + used, sizeof(g_out) - 1u - used);
        if (got < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (got == 0) {
            break;
        }
        used += (size_t)got;
    }
    g_out[used] = '\0';
    close(fd);
    return rc;
}

static void set_store_to(const char *path)
{
    snprintf(g_store, sizeof(g_store), "%s", path);
    if (setenv("LOG2_STORE", path, 1) != 0) {
        fprintf(stderr, "test harness could not set LOG2_STORE\n");
        exit(2);
    }
}

static void make_store_path(char *out, size_t cap, const char *name)
{
    snprintf(out, cap, "%s/%s", g_tmpdir, name);
}

static int init_fresh_store(const char *name)
{
    char path[STORE_PATH_BYTES];
    make_store_path(path, sizeof(path), name);
    set_store_to(path);
    return runv("init", path, NULL);
}

static int store_file_size(const char *leaf, uint64_t *size_out)
{
    char path[STORE_PATH_BYTES];
    struct stat st;

    snprintf(path, sizeof(path), "%s/%s", g_store, leaf);
    if (stat(path, &st) != 0) {
        return -1;
    }
    *size_out = (uint64_t)st.st_size;
    return 0;
}

static uint64_t summary_record_count(uint64_t level)
{
    char leaf[128];
    uint64_t size = 0;

    snprintf(leaf, sizeof(leaf), "fold-%llu.dat",
             (unsigned long long)level);
    if (store_file_size(leaf, &size) != 0) {
        return 0;
    }
    return size / SUMMARY_W;
}

static uint64_t journal_entry_count(void)
{
    char path[STORE_PATH_BYTES];
    int fd;
    uint64_t count = 0;

    snprintf(path, sizeof(path), "%s/entries.dat", g_store);
    fd = open(path, O_RDONLY);
    if (fd < 0) {
        return 0;
    }
    if (count_records(fd, JOURNAL_W, &count) != 0) {
        count = 0;
    }
    close(fd);
    return count;
}

static int fetch_entry_text(uint64_t id, char *out, size_t cap)
{
    char path[STORE_PATH_BYTES];
    unsigned char record[RECORD_BUF_BYTES];
    size_t len;
    int fd;
    int status;

    snprintf(path, sizeof(path), "%s/entries.dat", g_store);
    fd = open(path, O_RDONLY);
    if (fd < 0) {
        return -1;
    }
    status = fetch_journal_line(fd, id, record, &len);
    close(fd);
    if (status != FETCH_OK || len >= cap) {
        return -1;
    }
    memcpy(out, record, len);
    out[len] = '\0';
    return 0;
}

static int note_entry(const char *text)
{
    return runv("note", text, NULL);
}

static int note_dated_entry(const char *date, const char *text)
{
    return runv("note", "--date", date, text, NULL);
}

static void set_setting(const char *key, uint64_t value)
{
    char text[32];
    int rc;

    snprintf(text, sizeof(text), "%llu", (unsigned long long)value);
    rc = runv("set", key, text, NULL);
    CHECK(rc == 0, "setting a configuration value succeeds");
}

static int parse_fold_range(const char *output, uint64_t *lo_out,
                            uint64_t *hi_out)
{
    const char *p = strstr(output, "entries ");
    char *end = NULL;
    unsigned long long lo;
    unsigned long long hi;

    if (p == NULL) {
        return -1;
    }
    p += strlen("entries ");
    lo = strtoull(p, &end, 10);
    if (end == p || end == NULL || *end != '-') {
        return -1;
    }
    hi = strtoull(end + 1, &end, 10);
    if (end == NULL || end == end - 1) {
        return -1;
    }
    *lo_out = lo;
    *hi_out = hi;
    return 0;
}

static int fold_everything_owed(void)
{
    int iter;

    for (iter = 0; iter < 20000; iter++) {
        uint64_t lo = 0;
        uint64_t hi = 0;
        char range[64];
        char summary[160];
        int rc = runv("pending", NULL);

        if (rc != 0) {
            return 0;
        }
        if (contains(g_out, "No fold is owed")) {
            return 1;
        }
        if (parse_fold_range(g_out, &lo, &hi) != 0) {
            return 0;
        }
        snprintf(range, sizeof(range), "%llu-%llu",
                 (unsigned long long)lo, (unsigned long long)hi);
        snprintf(summary, sizeof(summary), "summary of %llu-%llu",
                 (unsigned long long)lo, (unsigned long long)hi);
        rc = runv("fold", range, summary, NULL);
        if (rc != 0) {
            return 0;
        }
    }
    return 0;
}

static int tiling_is_sound(uint64_t total, uint64_t budget)
{
    uint64_t pos = 0;
    uint64_t previous_size = UINT64_MAX;
    uint64_t i;

    if (build_tiling(total, budget) != 0) {
        return 0;
    }
    if (g_tile_count > budget) {
        return 0;
    }
    if (total <= budget && g_tile_count != total) {
        return 0;
    }
    for (i = 0; i < g_tile_count; i++) {
        uint64_t lo = g_tiles[i].lo;
        uint64_t size = g_tiles[i].size;
        if (lo != pos) {
            return 0;
        }
        if (size == 0 || (size & (size - 1u)) != 0) {
            return 0;
        }
        if (lo % size != 0) {
            return 0;
        }
        if (size > previous_size) {
            return 0;
        }
        if (total <= budget && size != 1) {
            return 0;
        }
        previous_size = size;
        pos += size;
        if (pos > total) {
            return 0;
        }
    }
    return pos == total;
}

static int descend_to_leaf(uint64_t lo, uint64_t hi)
{
    int steps;

    for (steps = 0; steps < 64; steps++) {
        char range[64];
        char *save = NULL;
        char *line;
        int rc;

        if (hi - lo == 1) {
            char text[512];
            uint64_t got = 0;
            return fetch_entry_text(lo, text, sizeof(text)) == 0 &&
                   sscanf(text, "#%llu", (unsigned long long *)&got) == 1 &&
                   got == lo;
        }
        snprintf(range, sizeof(range), "%llu-%llu",
                 (unsigned long long)lo, (unsigned long long)hi);
        rc = runv("open", range, NULL);
        if (rc != 0) {
            return 0;
        }
        line = strtok_r(g_out, "\n", &save);
        if (line == NULL) {
            return 0;
        }
        line = strtok_r(NULL, "\n", &save);
        if (line == NULL) {
            return 0;
        }
        if (line[0] == '[') {
            unsigned long long clo = 0;
            unsigned long long chi = 0;
            if (sscanf(line, "[%llu-%llu]", &clo, &chi) != 2) {
                return 0;
            }
            lo = clo;
            hi = chi;
        } else if (line[0] == '#') {
            unsigned long long id = 0;
            if (sscanf(line, "#%llu", &id) != 1 ||
                id != lo) {
                return 0;
            }
            return 1;
        } else {
            return 0;
        }
    }
    return 0;
}

static void test_tiling_fuzz(void)
{
    uint64_t iter;

    for (iter = 0; iter < 400; iter++) {
        uint64_t total = iter < 300 ? iter : rng_below(200000u);
        uint64_t budget = 8u + rng_below(500u);
        CHECK(tiling_is_sound(total, budget),
              "random (total, budget) tilings cover exactly, stay "
              "aligned, and respect monotonic coarseness");
        if (g_failures > 20) {
            return;
        }
    }
    for (iter = 0; iter < 4000; iter++) {
        uint64_t total = rng_below(1000000u);
        uint64_t budget = 8u + rng_below(2041u);
        uint64_t minimum = 0;
        uint64_t probe = total;
        int bit;
        for (bit = 0; bit < 64; bit++) {
            minimum += probe & 1u;
            probe >>= 1;
        }
        if (budget < minimum) {
            budget = minimum < 8u ? 8u : minimum;
        }
        CHECK(tiling_is_sound(total, budget),
              "large random tilings stay sound");
        if (g_failures > 20) {
            return;
        }
    }
    CHECK(tiling_is_sound(0, 8), "empty store tiles to nothing");
    CHECK(tiling_is_sound(1, 8), "one entry tiles verbatim");
    CHECK(tiling_is_sound(1000000, 160),
          "a million-entry tiling fits the default budget");

    g_tile_count = TILE_MAX_BLOCKS;
    g_tile_overflow = 0;
    tile_build_rec(0, 1, 1, 1.0);
    CHECK(g_tile_overflow && g_tile_count == TILE_MAX_BLOCKS,
          "tile overflow is flagged instead of silently dropping "
          "a block");
    CHECK(build_tiling(4, 8) == 0 && !g_tile_overflow,
          "the next tiling build resets the overflow flag");
}

static void test_round_trip_and_limits(void)
{
    char text[512];
    char fetched[512];
    char expected[512];
    int rc;
    size_t i;

    CHECK(init_fresh_store("roundtrip") == 0, "init creates a store");
    CHECK(init_fresh_store("roundtrip") == 0,
          "init on an existing store succeeds without touching it");
    CHECK(contains(g_out, "AGENTS.md") && contains(g_out, g_store),
          "re-running init reprints the agent setup block with "
          "the store path");
    rc = runv("add", "old command name", NULL);
    CHECK(rc != 0 && contains(g_out, "do not know a command named add"),
          "the entry command is note, not add");

    set_program_names("/tmp/weird\x1b]0;x/log2");
    CHECK(strcmp(g_prog, "log2") == 0 &&
              strcmp(g_invocation, "/tmp/weird]0;x/log2") == 0,
          "program names drop control bytes and basename the "
          "message name");
    rc = runv("help", NULL);
    CHECK(rc == 0 && contains(g_out, "half-open"),
          "help states that ranges are half-open");

    rc = note_dated_entry("2026-01-02",
                         "caf\xc3\xa9 \xe6\x97\xa5\xe6\x9c\xac "
                         "\xf0\x9f\x98\x80 end");
    CHECK(rc == 0, "multi-byte UTF-8 entry is accepted");
    CHECK(fetch_entry_text(0, fetched, sizeof(fetched)) == 0,
          "first entry can be fetched");
    snprintf(expected, sizeof(expected),
             "#0 2026-01-02 caf\xc3\xa9 \xe6\x97\xa5\xe6\x9c\xac "
             "\xf0\x9f\x98\x80 end");
    CHECK(strcmp(fetched, expected) == 0,
          "multi-byte entry round-trips byte-identically");

    rc = note_entry("bad\x1b]0;pwned\x07");
    CHECK(rc != 0 && contains(g_out, "control bytes") &&
              journal_entry_count() == 1,
          "control bytes are refused instead of being stored for "
          "every future read to replay");
    rc = note_entry("bad\xe9");
    CHECK(rc != 0 && contains(g_out, "control bytes") &&
              journal_entry_count() == 1,
          "invalid UTF-8 is refused at note time");
    rc = note_entry("\t");
    CHECK(rc != 0 && journal_entry_count() == 1,
          "a tab-only entry counts as blank");

    /* Header for entry 1 on a fixed date is 14 bytes, so the text
     * budget is 384 - 1 - 14 = 369 bytes. */
    for (i = 0; i < 369; i++) {
        text[i] = 'a';
    }
    text[369] = '\0';
    CHECK(note_dated_entry("2026-01-02", text) == 0,
          "an entry exactly at the byte limit is accepted");
    CHECK(fetch_entry_text(1, fetched, sizeof(fetched)) == 0 &&
              strlen(fetched) == 383u,
          "limit-sized entry keeps its full trimmed length");

    for (i = 0; i < 370; i++) {
        text[i] = 'b';
    }
    text[370] = '\0';
    rc = note_dated_entry("2026-01-02", text);
    CHECK(rc != 0, "an entry one byte over the limit is rejected");
    CHECK(contains(g_out, "370 bytes") && contains(g_out, "369 bytes") &&
              contains(g_out, "non-ASCII"),
          "over-limit message gives counts and the byte-cost fact");
    CHECK(journal_entry_count() == 2,
          "rejected entries do not enter the journal");

    rc = note_dated_entry("2026-02-30", "impossible date");
    CHECK(rc != 0, "an impossible calendar date is rejected");
    rc = runv("read", NULL);
    CHECK(rc == 0 && contains(g_out, "#0 2026-01-02") &&
              contains(g_out, "you have read everything") &&
              contains(g_out, "Fold owed"),
          "small-store read prints verbatim, completes, and still "
          "reminds about the owed fold");
}

static void test_rebuild_after_tree_loss(void)
{
    static char before[1u << 18];
    char text[128];
    int i;
    int rc;

    CHECK(init_fresh_store("rebuild") == 0, "rebuild store initializes");
    set_setting("budget", 8);
    set_setting("page_lines", 500);
    set_setting("page_bytes", 100000);
    for (i = 0; i < 40; i++) {
        snprintf(text, sizeof(text), "rebuild entry %d", i);
        if (note_entry(text) != 0) {
            CHECK(0, "rebuild entries append cleanly");
            return;
        }
    }
    CHECK(fold_everything_owed(), "all folds can be filed in order");
    rc = runv("read", NULL);
    CHECK(rc == 0, "fully folded read succeeds");
    snprintf(before, sizeof(before), "%s", g_out);

    for (i = 2; i <= 1024; i *= 2) {
        char leaf[128];
        char path[STORE_PATH_BYTES];
        snprintf(leaf, sizeof(leaf), "fold-%d.dat", i);
        snprintf(path, sizeof(path), "%s/%s", g_store, leaf);
        (void)unlink(path);
    }
    rc = runv("read", NULL);
    CHECK(rc != 0 && contains(g_out, "not been filed"),
          "read without its cache asks for the fold instead of "
          "printing a hole");
    CHECK(fold_everything_owed(), "tree rebuilds from the journal");
    rc = runv("read", NULL);
    CHECK(rc == 0, "read succeeds after rebuild");
    CHECK(strcmp(g_out, before) == 0,
          "rebuilt read is identical to the pre-loss read");
}

static void test_drop_and_blank_summary(void)
{
    char text[128];
    char path[STORE_PATH_BYTES];
    int i;
    int fd;
    unsigned char blanks[SUMMARY_W];
    uint64_t size = 0;
    int rc;

    CHECK(init_fresh_store("dropstore") == 0, "drop store initializes");
    set_setting("budget", 8);
    set_setting("page_lines", 500);
    set_setting("page_bytes", 100000);
    for (i = 0; i < 32; i++) {
        snprintf(text, sizeof(text), "drop entry %d", i);
        CHECK(note_entry(text) == 0, "drop-test entries append");
    }
    CHECK(fold_everything_owed(), "drop-test folds complete");
    CHECK(summary_record_count(8) == 4, "level 8 holds four summaries");

    memset(blanks, ' ', sizeof(blanks));
    snprintf(path, sizeof(path), "%s/fold-2.dat", g_store);
    fd = open(path, O_RDWR);
    CHECK(fd >= 0, "summary file opens for blanking");
    if (fd >= 0) {
        ssize_t ignored = pwrite(fd, blanks, sizeof(blanks), 0);
        CHECK(ignored == (ssize_t)sizeof(blanks),
              "blanking writes a full blank summary slot");
        close(fd);
    }
    rc = runv("open", "0-4", NULL);
    CHECK(rc != 0, "blank summary makes the descent fail cleanly");
    CHECK(contains(g_out, "entries 0-2") &&
              contains(g_out, "drop 0-2"),
          "blank summary message names the range and the drop "
          "command");

    rc = runv("drop", "0-2", NULL);
    CHECK(rc == 0 && contains(g_out, "journal was not touched"),
          "dropping a subtree succeeds and spares the journal");
    CHECK(summary_record_count(2) == 0 &&
              summary_record_count(4) == 0 &&
              summary_record_count(8) == 0,
          "dropping 0-2 removes it and everything folded from it");
    CHECK(journal_entry_count() == 32, "journal survives a drop");
    CHECK(fold_everything_owed(), "a dropped tree rebuilds");
    CHECK(runv("read", NULL) == 0, "read works after drop rebuild");

    rc = runv("drop", "4-6", NULL);
    CHECK(rc == 0, "dropping a middle summary succeeds");
    CHECK(summary_record_count(2) == 2,
          "middle drop keeps summaries before the dropped slot");
    CHECK(summary_record_count(4) == 1,
          "middle drop truncates the containing level at the "
          "ancestor");
    CHECK(summary_record_count(8) == 0,
          "middle drop discards the ancestor above it");
    CHECK(store_file_size("entries.dat", &size) == 0 &&
              size == 32u * JOURNAL_W,
          "journal bytes are untouched by drops");
    CHECK(fold_everything_owed(), "middle-drop rebuild completes");
    CHECK(runv("read", NULL) == 0, "read works after middle rebuild");
}

static void test_fold_ordering(void)
{
    int rc;

    CHECK(init_fresh_store("order") == 0, "order store initializes");
    CHECK(note_entry("one") == 0 && note_entry("two") == 0 &&
              note_entry("three") == 0 && note_entry("four") == 0,
          "order-test entries append");

    rc = runv("fold", "2-4", "too soon", NULL);
    CHECK(rc != 0 && contains(g_out, "next owed range is 0-2"),
          "out-of-order fold is refused and names the correct range");
    rc = runv("fold", "1-3", "crooked", NULL);
    CHECK(rc != 0 && contains(g_out, "Copy a range exactly"),
          "unaligned fold range is refused with guidance");
    rc = runv("fold", "0-2", "first pair", NULL);
    CHECK(rc == 0 && contains(g_out, "Filed the summary"),
          "the next owed fold files cleanly");
    rc = runv("fold", "2-4", "bad\x1b[31mred\x07", NULL);
    CHECK(rc != 0 && contains(g_out, "control bytes"),
          "control bytes are refused in fold summaries too");
    rc = runv("fold", "0-2", "again", NULL);
    CHECK(rc == 0 && contains(g_out, "already filed"),
          "refiling a settled range is a harmless no-op");
}

static void test_crash_repair(void)
{
    char path[STORE_PATH_BYTES];
    int fd;
    uint64_t size = 0;
    int rc;

    CHECK(init_fresh_store("crash") == 0, "crash store initializes");
    CHECK(note_entry("alpha") == 0 && note_entry("beta") == 0 &&
              note_entry("gamma") == 0,
          "crash-test entries append");

    snprintf(path, sizeof(path), "%s/entries.dat", g_store);
    fd = open(path, O_WRONLY | O_APPEND);
    CHECK(fd >= 0, "journal opens to simulate a torn write");
    if (fd >= 0) {
        ssize_t ignored = write(fd, "XYZ", 3);
        CHECK(ignored == 3, "torn tail bytes are written");
        close(fd);
    }
    CHECK(store_file_size("entries.dat", &size) == 0 &&
              size % JOURNAL_W != 0,
          "torn tail misaligns the file before repair");

    rc = note_entry("after the tear");
    CHECK(rc == 0 && contains(g_out, "Noted entry 3"),
          "append after a torn tail reuses the unacknowledged "
          "slot");
    CHECK(store_file_size("entries.dat", &size) == 0 &&
              size == 4u * JOURNAL_W,
          "append repairs the torn tail back to whole records");
    rc = runv("search", "XYZ", NULL);
    CHECK(rc == 0 && contains(g_out, "No journal entries"),
          "torn bytes never become an entry");
}

static void test_concurrent_appends(void)
{
    enum { WORKERS = 5, EACH = 50 };
    pid_t pids[WORKERS];
    int w;
    uint64_t id;

    CHECK(init_fresh_store("concurrent") == 0,
          "concurrent store initializes");

    for (w = 0; w < WORKERS; w++) {
        pid_t pid = fork();
        CHECK(pid >= 0, "worker forks");
        if (pid == 0) {
            int devnull = open("/dev/null", O_WRONLY);
            char text[128];
            int k;
            if (devnull >= 0) {
                (void)dup2(devnull, STDOUT_FILENO);
                (void)dup2(devnull, STDERR_FILENO);
            }
            for (k = 0; k < EACH; k++) {
                char *args[4];
                snprintf(text, sizeof(text), "worker %d item %d", w, k);
                args[0] = (char *)"log2";
                args[1] = (char *)"note";
                args[2] = text;
                args[3] = NULL;
                if (run_command(3, args) != 0) {
                    _exit(2);
                }
            }
            _exit(0);
        }
        pids[w] = pid;
    }
    for (w = 0; w < WORKERS; w++) {
        int status = 0;
        pid_t got = waitpid(pids[w], &status, 0);
        CHECK(got == pids[w] && WIFEXITED(status) &&
                  WEXITSTATUS(status) == 0,
              "every concurrent worker finishes cleanly");
    }

    CHECK(journal_entry_count() == (uint64_t)(WORKERS * EACH),
          "no concurrent append was lost");
    for (id = 0; id < (uint64_t)(WORKERS * EACH); id++) {
        char text[512];
        unsigned long long parsed = 999999;
        int ok = fetch_entry_text(id, text, sizeof(text)) == 0 &&
                 sscanf(text, "#%llu", &parsed) == 1 &&
                 parsed == (unsigned long long)id;
        CHECK(ok, "ids are unique, gapless, and aligned to slots");
        if (!ok) {
            break;
        }
    }
}

static void test_paging(void)
{
    char text[128];
    uint64_t snapshot = 0;
    uint64_t part = 1;
    uint64_t next_id = 0;
    int pages = 0;
    int rc;
    int i;

    CHECK(init_fresh_store("paging") == 0, "paging store initializes");
    set_setting("page_lines", 7);
    set_setting("page_bytes", 4096);
    for (i = 0; i < 120; i++) {
        snprintf(text, sizeof(text), "paging entry %d", i);
        CHECK(note_entry(text) == 0, "paging entries append");
    }

    rc = runv("read", NULL);
    CHECK(rc == 0, "first read part succeeds");

    for (;;) {
        char *save = NULL;
        char *line;
        const char *cont;
        int is_final;
        int have_continuation = 0;
        unsigned long long cont_snapshot = 0;
        unsigned long long cont_part = 0;
        int lines_this_page = 0;
        int in_fold_material = 0;

        CHECK(strlen(g_out) <= 4096u, "every part respects the byte cap");
        CHECK(pages < 100, "paging terminates");
        if (pages >= 100) {
            break;
        }
        pages++;

        /* Parse the footer before tokenising, which rewrites the
         * capture buffer in place. */
        is_final = contains(g_out, "you have read everything");
        cont = strstr(g_out, "Continue with:");
        if (cont != NULL) {
            have_continuation =
                sscanf(cont, "Continue with: %*s read %llu %llu",
                       &cont_snapshot, &cont_part) == 2;
        }

        line = strtok_r(g_out, "\n", &save);
        while (line != NULL) {
            if (strncmp(line, "Fold owed:", 10) == 0) {
                /* The final part may append a fold task whose
                 * material lines look like entries; they are not
                 * part of the paged delivery. */
                in_fold_material = 1;
            }
            if (line[0] == '#' && !in_fold_material) {
                unsigned long long id = 0;
                CHECK(sscanf(line, "#%llu", &id) == 1 &&
                          id == (unsigned long long)next_id,
                      "parts deliver every entry once, in order");
                next_id++;
                lines_this_page++;
            }
            line = strtok_r(NULL, "\n", &save);
        }
        CHECK(lines_this_page <= 7, "every part respects the line cap");

        if (is_final) {
            break;
        }
        CHECK(have_continuation,
              "unfinished parts carry the next command");
        if (!have_continuation) {
            break;
        }
        {
            char snap_text[32];
            char part_text[32];
            snapshot = cont_snapshot;
            part = cont_part;
            if (pages == 1) {
                char extra[512];
                (void)extra;
                CHECK(note_entry("appended between pages") == 0,
                      "an append can land between read parts");
            }
            snprintf(snap_text, sizeof(snap_text), "%llu",
                     (unsigned long long)snapshot);
            snprintf(part_text, sizeof(part_text), "%llu",
                     (unsigned long long)part);
            rc = runv("read", snap_text, part_text, NULL);
            CHECK(rc == 0, "continuation part succeeds");
            if (rc != 0) {
                break;
            }
        }
    }
    CHECK(next_id == 120,
          "following footers reaches the end with nothing lost or "
          "duplicated despite an interleaved append");
    CHECK(snapshot == 120,
          "every part renders from the same snapshot");

    CHECK(init_fresh_store("single") == 0, "single-entry store warms");
    CHECK(note_entry("only entry") == 0, "single entry appends");
    rc = runv("read", NULL);
    CHECK(rc == 0 && contains(g_out, "part 1 of 1") &&
              contains(g_out, "you have read everything"),
          "a one-part read still ends with the completion marker");
    rc = runv("read", "2", NULL);
    CHECK(rc != 0 && contains(g_out, "Usage:"),
          "read with a lone number is refused instead of guessing "
          "snapshot versus part");
    (void)part;
}

static void test_search(void)
{
    const char *pattern;
    int rc;

    CHECK(init_fresh_store("searchstore") == 0,
          "search store initializes");
    CHECK(note_entry("Alpha REPORT ready") == 0, "search entry 0");
    CHECK(note_entry("beta report draft") == 0, "search entry 1");
    CHECK(note_entry("Gamma summary") == 0, "search entry 2");
    CHECK(note_entry("caf\xc3\xa9 REPORT") == 0, "search entry 3");
    CHECK(note_entry("delta RePoRt final") == 0, "search entry 4");
    CHECK(note_entry("epsilon report last") == 0, "search entry 5");
    CHECK(note_entry("REPORT finale") == 0, "search entry 6");
    CHECK(note_entry("literal [a bracket") == 0, "search entry 7");

    set_setting("search_cap", 3);
    rc = runv("search", "report", NULL);
    CHECK(rc == 0 && contains(g_out, "Newest 3 of 6 matches"),
          "newest-K search reports the truncation");
    CHECK(contains(g_out, "#4 ") && contains(g_out, "#5 ") &&
              contains(g_out, "#6 "),
          "newest-K search keeps the newest matches");
    CHECK(!contains(g_out, "#0 ") && !contains(g_out, "#1 "),
          "newest-K search drops the oldest matches");

    rc = runv("search", "ALPHA rep", NULL);
    CHECK(rc == 0 && contains(g_out, "#0 "),
          "literal search is a case-insensitive substring");
    rc = runv("search", "*ready", NULL);
    CHECK(rc == 0 && contains(g_out, "#0 "),
          "glob star reaches the end of the line");
    rc = runv("search", "#0 * Alpha*", NULL);
    CHECK(rc == 0 && contains(g_out, "#0 "),
          "glob matches against the whole journal line");
    rc = runv("search", "[a", NULL);
    CHECK(rc == 0 && contains(g_out, "#7 "),
          "brackets are literal text, not a pattern language");

    pattern = "caf\xc3\xa9";
    rc = runv("search", pattern, NULL);
    CHECK(rc == 0 && contains(g_out, "#3 "),
          "multi-byte text matches itself exactly");
    pattern = "caf\xc3\x89";
    rc = runv("search", pattern, NULL);
    CHECK(rc == 0 && contains(g_out, "No journal entries"),
          "non-ASCII bytes are compared as bytes, not folded");

    CHECK(literal_contains((const unsigned char *)"A\x80Z", 3,
                           (const unsigned char *)"a\x80z", 3),
          "literal search folds ASCII around high bytes safely");
    CHECK(!literal_contains((const unsigned char *)"A\xc3\xa9Z", 4,
                            (const unsigned char *)"a\xc3\x89z", 4),
          "literal search never case-folds non-ASCII bytes");
    CHECK(glob_matches((const unsigned char *)"ab\x80" "c", 4,
                       (const unsigned char *)"AB?C", 4),
          "glob question mark matches exactly one byte");
    CHECK(!glob_matches((const unsigned char *)"ab\x80" "c", 4,
                        (const unsigned char *)"AB??C", 5),
          "glob without a star must consume the whole line");

    rc = runv("search", "zzz-no-such-word", NULL);
    CHECK(rc == 0 && contains(g_out, "No journal entries") &&
              !contains(g_out, "whole journal lines"),
          "a literal search with no hits still succeeds plainly");
    rc = runv("search", "zzz-no-such-word*", NULL);
    CHECK(rc == 0 && contains(g_out, "No journal entries") &&
              contains(g_out, "globs match whole journal lines"),
          "a glob with no hits explains the whole-line rule");
}

static int write_text_file(const char *path, const char *text)
{
    FILE *fp = fopen(path, "wb");
    size_t len = strlen(text);

    if (fp == NULL) {
        return -1;
    }
    if (len > 0 && fwrite(text, 1, len, fp) != len) {
        fclose(fp);
        return -1;
    }
    return fclose(fp) == 0 ? 0 : -1;
}

static void test_import(void)
{
    char path[STORE_PATH_BYTES];
    char text[FILENAME_MAX];
    char fetched[512];
    int rc;
    size_t i;

    CHECK(init_fresh_store("importstore") == 0,
          "import store initializes");
    snprintf(path, sizeof(path), "%s/dated.txt", g_tmpdir);

    CHECK(write_text_file(path, "2026-02-29 not a leap year\n") == 0,
          "bad-date import fixture writes");
    rc = runv("import", path, NULL);
    CHECK(rc != 0 && contains(g_out, "line 1") &&
              journal_entry_count() == 0,
          "impossible import dates are rejected before saving");

    {
        static const unsigned char bad_utf8[] = {
            '2','0','2','6','-', '0','1','-', '0','1',' ', 0xff, '\n'
        };
        FILE *fp = fopen(path, "wb");
        CHECK(fp != NULL, "bad-UTF-8 fixture opens");
        if (fp != NULL) {
            CHECK(fwrite(bad_utf8, 1, sizeof(bad_utf8), fp) ==
                      sizeof(bad_utf8),
                  "bad-UTF-8 fixture writes");
            fclose(fp);
        }
    }
    rc = runv("import", path, NULL);
    CHECK(rc != 0 && journal_entry_count() == 0,
          "non-UTF-8 import lines are rejected");

    {
        static const unsigned char embedded_nul[] = {
            '2','0','2','6','-', '0','1','-', '0','1',' ',
            't','e','x','t', 0x00, 'x', '\n'
        };
        FILE *fp = fopen(path, "wb");
        CHECK(fp != NULL, "embedded-NUL fixture opens");
        if (fp != NULL) {
            CHECK(fwrite(embedded_nul, 1, sizeof(embedded_nul), fp) ==
                      sizeof(embedded_nul),
                  "embedded-NUL fixture writes");
            fclose(fp);
        }
    }
    rc = runv("import", path, NULL);
    CHECK(rc != 0 && journal_entry_count() == 0,
          "import lines with embedded NUL bytes are rejected");

    CHECK(write_text_file(path,
                          "2026-01-03 later first\n"
                          "2026-01-02 earlier second\n") == 0,
          "backwards fixture writes");
    rc = runv("import", path, NULL);
    CHECK(rc != 0 && contains(g_out, "line 2") &&
              journal_entry_count() == 0,
          "backwards import dates are rejected wholesale");

    for (i = 0; i < 400; i++) {
        text[i] = 'x';
    }
    text[400] = '\0';
    {
        FILE *fp = fopen(path, "wb");
        CHECK(fp != NULL, "over-budget fixture opens");
        if (fp != NULL) {
            fprintf(fp, "2026-01-01 %s\n", text);
            fclose(fp);
        }
    }
    rc = runv("import", path, NULL);
    CHECK(rc != 0 && journal_entry_count() == 0,
          "over-budget import lines are rejected wholesale");

    CHECK(write_text_file(path,
                          "2026-01-01 first imported\n"
                          "2026-01-01 second same day caf\xc3\xa9\n"
                          "2026-01-02 third imported\n") == 0,
          "valid import fixture writes");
    rc = runv("import", path, NULL);
    CHECK(rc == 0 && journal_entry_count() == 3,
          "a valid dated import lands in order");
    CHECK(fetch_entry_text(1, fetched, sizeof(fetched)) == 0 &&
              contains(fetched, "2026-01-01 second same day"),
          "imported entries keep their supplied dates");
}

static void test_config_and_missing_store(void)
{
    char path[STORE_PATH_BYTES];
    char cfg_path[STORE_PATH_BYTES];
    uint64_t file_size = 0;
    int rc;

    make_store_path(path, sizeof(path), "never-created-store");
    set_store_to(path);
    rc = runv("note", "should not land", NULL);
    CHECK(rc != 0 && contains(g_out, "will not create") &&
              contains(g_out, "init"),
          "missing store is refused with init guidance");
    {
        struct stat st;
        CHECK(stat(path, &st) != 0,
              "refusing a missing store does not create it");
    }

    CHECK(init_fresh_store("configstore") == 0,
          "config store initializes");
    snprintf(cfg_path, sizeof(cfg_path), "%s/settings.cfg", g_store);
    CHECK(write_text_file(cfg_path,
                          "# a comment\n"
                          "budget=999999\n") == 0,
          "bad-config fixture writes");
    rc = runv("read", NULL);
    CHECK(rc != 0 && contains(g_out, "line 2") &&
              contains(g_out, cfg_path),
          "bad config names its file and line");
    rc = runv("set", "budget", "24", NULL);
    CHECK(rc == 0, "the fixing set command runs despite a bad "
                   "existing value");
    CHECK(store_file_size("settings.cfg.tmp", &file_size) != 0,
          "set leaves no temporary settings file behind");
    rc = runv("read", NULL);
    CHECK(rc == 0, "fixed config lets commands run again");
    rc = runv("set", "wat", "3", NULL);
    CHECK(rc != 0, "unknown setting names are refused");
}

static void test_open_descent(void)
{
    int i;
    int rc;

    CHECK(init_fresh_store("openstore") == 0, "open store initializes");
    for (i = 0; i < 8; i++) {
        char text[64];
        snprintf(text, sizeof(text), "open entry %d", i);
        CHECK(note_entry(text) == 0, "open-test entries append");
    }
    rc = runv("open", "0-8", NULL);
    CHECK(rc == 0 && contains(g_out, "[0-4] not folded yet") &&
              contains(g_out, "[4-8] not folded yet"),
          "unfolded children announce themselves instead of erroring");
    CHECK(fold_everything_owed(), "open-test folds complete");
    rc = runv("open", "0-8", NULL);
    CHECK(rc == 0 && contains(g_out, "[0-4] summary of 0-4") &&
              contains(g_out, "[4-8] summary of 4-8"),
          "folded children render as summaries");
    rc = runv("open", "0-2", NULL);
    CHECK(rc == 0 && contains(g_out, "#0 ") &&
              contains(g_out, "#1 "),
          "opening a pair reaches the raw entries");
    rc = runv("open", "1-3", NULL);
    CHECK(rc != 0 && contains(g_out, "Copy a range exactly"),
          "crooked descent ranges are refused");
    CHECK(descend_to_leaf(0, 8), "descent from the root reaches a "
                                 "real leaf");
}

static void test_torture(void)
{
    enum { OPERATIONS = 10000 };
    char text[160];
    int op;

    CHECK(init_fresh_store("torture") == 0, "torture store initializes");
    set_setting("budget", 32);
    set_setting("page_lines", 500);
    set_setting("page_bytes", 1000000);
    set_setting("search_cap", 20);

    for (op = 0; op < OPERATIONS; op++) {
        uint64_t choice = rng_below(100u);
        uint64_t total = journal_entry_count();

        if (choice < 45u || total == 0) {
            snprintf(text, sizeof(text), "torture op %d %llu", op,
                     (unsigned long long)rng_next());
            CHECK(note_entry(text) == 0, "torture appends succeed");
        } else if (choice < 65u) {
            uint64_t lo = 0;
            uint64_t hi = 0;
            int rc = runv("pending", NULL);
            if (rc == 0 && parse_fold_range(g_out, &lo, &hi) == 0) {
                char range[64];
                char summary[128];
                snprintf(range, sizeof(range), "%llu-%llu",
                         (unsigned long long)lo,
                         (unsigned long long)hi);
                snprintf(summary, sizeof(summary),
                         "torture summary %llu-%llu op %d",
                         (unsigned long long)lo,
                         (unsigned long long)hi, op);
                CHECK(runv("fold", range, summary, NULL) == 0,
                      "torture folds succeed");
            }
        } else if (choice < 73u) {
            uint64_t exponent = 1u + rng_below(5u);
            uint64_t size = 1ULL << exponent;
            uint64_t blocks = total / size;
            if (blocks > 0) {
                uint64_t k = rng_below(blocks);
                char range[64];
                snprintf(range, sizeof(range), "%llu-%llu",
                         (unsigned long long)(k * size),
                         (unsigned long long)((k + 1u) * size));
                (void)runv("drop", range, NULL);
            }
        } else if (choice < 88u) {
            int rc = runv("read", NULL);
            if (rc == 0) {
                CHECK(contains(g_out, "you have read everything"),
                      "complete torture reads end with the marker");
            }
        } else if (choice < 94u) {
            int rc = runv("search", "torture", NULL);
            CHECK(rc == 0, "torture searches succeed");
        } else {
            uint64_t exponent = 1u + rng_below(6u);
            uint64_t size = 1ULL << exponent;
            uint64_t blocks = total / size;
            if (blocks > 0) {
                uint64_t k = rng_below(blocks);
                char range[64];
                snprintf(range, sizeof(range), "%llu-%llu",
                         (unsigned long long)(k * size),
                         (unsigned long long)((k + 1u) * size));
                (void)runv("open", range, NULL);
            }
        }
        if (g_failures > 20) {
            break;
        }
    }

    {
        uint64_t size = 0;
        uint64_t total = journal_entry_count();
        uint64_t root = 1;
        CHECK(store_file_size("entries.dat", &size) == 0 &&
                  size % JOURNAL_W == 0,
              "torture leaves only whole journal records");
        CHECK(tiling_is_sound(total, 32),
              "coverage invariant still holds after torture");
        while (root * 2u <= total) {
            root *= 2u;
        }
        if (total >= 2) {
            CHECK(descend_to_leaf(0, root),
                  "a full torture descent reaches a real leaf");
        }
    }
}

static int run_binary_capture(const char *suffix)
{
    char capture_path[STORE_PATH_BYTES];
    char command[STORE_PATH_BYTES * 2];
    FILE *fp;
    size_t used = 0;
    int status;

    snprintf(capture_path, sizeof(capture_path), "%s/binary-out.txt",
             g_tmpdir);
    snprintf(command, sizeof(command),
             "LOG2_STORE='%s' '%s' %s > '%s' 2>&1", g_store, g_binary,
             suffix, capture_path);
    status = system(command);
    fp = fopen(capture_path, "rb");
    if (fp == NULL) {
        g_out[0] = '\0';
        return status == 0 ? 0 : 1;
    }
    for (;;) {
        size_t n = fread(g_out + used, 1, (sizeof(g_out) - 1u) - used, fp);
        if (n == 0) {
            break;
        }
        used += n;
        if (used + 1 >= sizeof(g_out)) {
            break;
        }
    }
    g_out[used] = '\0';
    fclose(fp);
    return status == 0 ? 0 : 1;
}

static int binary_descend_to_leaf(uint64_t lo, uint64_t hi)
{
    int steps;

    for (steps = 0; steps < 64; steps++) {
        char suffix[128];
        char *save = NULL;
        char *line;

        if (hi - lo == 1) {
            return 1;
        }
        snprintf(suffix, sizeof(suffix), "open %llu-%llu",
                 (unsigned long long)lo, (unsigned long long)hi);
        if (run_binary_capture(suffix) != 0) {
            return 0;
        }
        line = strtok_r(g_out, "\n", &save);
        if (line == NULL) {
            return 0;
        }
        line = strtok_r(NULL, "\n", &save);
        if (line == NULL) {
            return 0;
        }
        if (line[0] == '[') {
            unsigned long long clo = 0;
            unsigned long long chi = 0;
            if (sscanf(line, "[%llu-%llu]", &clo, &chi) != 2) {
                return 0;
            }
            lo = clo;
            hi = chi;
        } else if (line[0] == '#') {
            unsigned long long id = 0;
            return sscanf(line, "#%llu", &id) == 1 && id == lo;
        } else {
            return 0;
        }
    }
    return 0;
}

static void test_end_to_end(void)
{
    char text[128];
    char range[64];
    char summary[128];
    uint64_t total;
    uint64_t i;
    int rc;

    CHECK(init_fresh_store("endtoend") == 0,
          "end-to-end store initializes");
    set_setting("budget", 64);
    set_setting("page_lines", 500);
    set_setting("page_bytes", 1000000);

    for (i = 0; i < 10000; i++) {
        DueInfo due;
        snprintf(text, sizeof(text), "end to end entry %llu",
                 (unsigned long long)i);
        if (runv("note", text, NULL) != 0) {
            CHECK(0, "end-to-end appends succeed");
            return;
        }
        if (compute_due(i + 1u, &due) != 0) {
            CHECK(0, "end-to-end fold inspection succeeds");
            return;
        }
        if (due.has) {
            snprintf(range, sizeof(range), "%llu-%llu",
                     (unsigned long long)due.lo,
                     (unsigned long long)due.hi);
            snprintf(summary, sizeof(summary),
                     "summary of end to end %llu-%llu",
                     (unsigned long long)due.lo,
                     (unsigned long long)due.hi);
            if (runv("fold", range, summary, NULL) != 0) {
                CHECK(0, "interleaved end-to-end folds succeed");
                return;
            }
        }
    }

    total = journal_entry_count();
    CHECK(total == 10000, "end-to-end journal holds every append");
    CHECK(fold_everything_owed(),
          "end-to-end folds eventually catch up");

    rc = run_binary_capture("read");
    CHECK(rc == 0 && contains(g_out, "you have read everything"),
          "the built program reads the whole store");
    rc = run_binary_capture("search 'entry 9999'");
    CHECK(rc == 0 && contains(g_out, "#9999 "),
          "the built program searches the ground-truth journal");
    CHECK(binary_descend_to_leaf(0, 8192),
          "the built program descends from summaries to a leaf");
    rc = run_binary_capture("init");
    CHECK(rc == 0 && contains(g_out, "AGENTS.md") &&
              contains(g_out, g_store) &&
              contains(g_out, "The program is /"),
          "the built program's init prints the agent setup block "
          "with absolute paths");
}

int main(int argc, char **argv)
{
    const char *base;
    int n;

    (void)setlocale(LC_ALL, "C");
    if (argc > 1) {
        snprintf(g_binary, sizeof(g_binary), "%s", argv[1]);
    } else {
        snprintf(g_binary, sizeof(g_binary), "%s", "./log2");
    }

    base = getenv("TMPDIR");
    if (base == NULL || base[0] == '\0') {
        base = "/tmp";
    }
    n = snprintf(g_tmpdir, sizeof(g_tmpdir), "%s/log2-selftest-XXXXXX",
                 base);
    if (n < 0 || (size_t)n >= sizeof(g_tmpdir) ||
        mkdtemp(g_tmpdir) == NULL) {
        fprintf(stderr, "could not create a temporary test directory\n");
        return 2;
    }

    test_tiling_fuzz();
    test_round_trip_and_limits();
    test_rebuild_after_tree_loss();
    test_drop_and_blank_summary();
    test_fold_ordering();
    test_crash_repair();
    test_concurrent_appends();
    test_paging();
    test_search();
    test_import();
    test_config_and_missing_store();
    test_open_descent();
    test_torture();
    test_end_to_end();

    printf("log2 self-tests: %d checks, %d failures\n", g_checks,
           g_failures);
    if (g_failures == 0) {
        char command[STORE_PATH_BYTES * 2];
        snprintf(command, sizeof(command), "rm -rf '%s'", g_tmpdir);
        (void)system(command);
        return 0;
    }
    fprintf(stderr, "test store kept at %s\n", g_tmpdir);
    return 1;
}
