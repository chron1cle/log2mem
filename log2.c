/* SPDX-License-Identifier: MIT */
/*
 * log2: a plain-file memory notebook for a coding agent.
 *
 * The journal is the only truth. Each journal entry occupies a fixed
 * slot, so entry i lives at byte i * JOURNAL_W. Summary files are a
 * rebuildable cache layered over the journal in matched power-of-two
 * blocks.
 *
 * Mutation discipline: one function formats and stores a record, one
 * fetches a record, one reports a record count for an open fd, and one
 * truncates a file. summary_file_count is a deliberate read-only
 * stat(2) counter so due-checking costs one stat per tree level with
 * no open/close. Other functions do not issue positional I/O or
 * truncation against store record files. Keep it that way; the whole
 * mutation surface is meant to fit on a screen.
 */
#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700
#define _FILE_OFFSET_BITS 64

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <locale.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define JOURNAL_W 384u
#define SUMMARY_W 320u
/* Record buffers are one byte wider than the widest record for a NUL
 * terminator that is never part of a record on disk. */
#define RECORD_BUF_BYTES (JOURNAL_W + 1u)
#define STORE_PATH_BYTES 4096u
#define TILE_MAX_BLOCKS 2048u
#define SEARCH_KEEP_MAX 256u
#define SEARCH_BATCH_RECORDS 2048u
#define PAGE_LINES_MAX 500u
#define JOIN_BUF_BYTES 8192u
#define LINE_BUF_BYTES 4096u
#define CONFIG_LINE_BYTES 512u

#define DEFAULT_BUDGET 160u
#define DEFAULT_PAGE_LINES 48u
#define DEFAULT_PAGE_BYTES 12000u
#define DEFAULT_SEARCH_CAP 80u

enum { CFG_BUDGET, CFG_PAGE_LINES, CFG_PAGE_BYTES, CFG_SEARCH_CAP, CFG_COUNT };

typedef struct {
    const char *name;
    uint64_t def, min, max;
} ConfigSpec;

static const ConfigSpec k_config_specs[CFG_COUNT] = {
    { "budget",     DEFAULT_BUDGET,     8u,   TILE_MAX_BLOCKS },
    { "page_lines", DEFAULT_PAGE_LINES, 1u,   PAGE_LINES_MAX },
    { "page_bytes", DEFAULT_PAGE_BYTES, 512u, 1000000u },
    { "search_cap", DEFAULT_SEARCH_CAP, 1u,   SEARCH_KEEP_MAX },
};

typedef struct { uint64_t v[CFG_COUNT]; } Config;
typedef struct { uint64_t lo, size; } TileBlock;
typedef struct { unsigned char line[RECORD_BUF_BYTES]; size_t len; } RenderedBlock;
typedef struct { int has; uint64_t lo, hi, size, remaining; } DueInfo;
typedef struct { uint64_t level; int fd; int state; /* 0 init, 1 open, 2 missing */ } SummaryReader;
typedef struct { uint32_t len; unsigned char line[RECORD_BUF_BYTES]; } SearchHit;

enum PathKind { PATH_DIR, PATH_JOURNAL, PATH_LOCK, PATH_CONFIG, PATH_CONFIG_TMP, PATH_SUMMARY };
enum FetchResult { FETCH_ERROR = -1, FETCH_MISSING = 0, FETCH_OK = 1, FETCH_BAD = 2 };

static const char *g_prog = "log2";
static const char *g_invocation = "log2";
static const char *g_argv0 = "log2";
static char g_prog_buf[128];
static char g_invocation_buf[STORE_PATH_BYTES];
static const char *g_store_arg = NULL;
static TileBlock g_tiles[TILE_MAX_BLOCKS];
static uint64_t g_tile_count = 0;
static int g_tile_overflow = 0;
static SearchHit g_search_hits[SEARCH_KEEP_MAX];
static unsigned char g_search_batch[SEARCH_BATCH_RECORDS * JOURNAL_W];
static RenderedBlock g_page_cache[PAGE_LINES_MAX];

#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 2, 3)))
#endif
static int err(int rc, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    return rc;
}

static int open_retry(const char *path, int flags, mode_t mode)
{
    for (;;) {
        int fd = open(path, flags, mode);
        if (fd >= 0 || errno != EINTR)
            return fd;
    }
}

static int fsync_retry(int fd)
{
    while (fsync(fd) != 0) {
        if (errno != EINTR)
            return -1;
    }
    return 0;
}

static void close_quietly(int fd)
{
    if (fd >= 0)
        (void)close(fd);
}

static int file_byte_size(int fd, uint64_t *size_out)
{
    struct stat st;
    while (fstat(fd, &st) != 0) {
        if (errno != EINTR)
            return -1;
    }
    if (st.st_size < 0)
        return -1;
    *size_out = (uint64_t)st.st_size;
    return 0;
}

static const char *sanitize_printable(const char *src, char *dst, size_t cap)
{
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)src; *p != '\0'; p++) {
        if (*p >= 0x20u && *p != 0x7fu && n + 1 < cap)
            dst[n++] = (char)*p;
    }
    dst[n] = '\0';
    return n > 0 ? dst : "log2";
}

/* Drop control bytes from argv[0] for both basename (g_prog) and full
 * invocation (g_invocation) so hostile argv[0] cannot emit escapes. */
static void set_program_names(const char *argv0)
{
    g_argv0 = argv0 != NULL && argv0[0] != '\0' ? argv0 : "log2";
    g_invocation = sanitize_printable(g_argv0, g_invocation_buf,
                                      sizeof(g_invocation_buf));
    const char *base = strrchr(g_argv0, '/');
    g_prog = sanitize_printable(base != NULL ? base + 1 : g_argv0,
                                g_prog_buf, sizeof(g_prog_buf));
}

static int build_store_path(char *out, size_t cap, enum PathKind kind,
                            uint64_t level)
{
    static const char *const leaves[] = {
        [PATH_JOURNAL]    = "entries.dat",
        [PATH_LOCK]       = "lock.dat",
        [PATH_CONFIG]     = "settings.cfg",
        [PATH_CONFIG_TMP] = "settings.cfg.tmp",
    };
    const char *base = g_store_arg;
    char home_buf[STORE_PATH_BYTES];
    int n;

    if (base == NULL || base[0] == '\0')
        base = getenv("LOG2_STORE");
    if (base == NULL || base[0] == '\0') {
        const char *home = getenv("HOME");
        if (home == NULL || home[0] == '\0')
            return err(-1, "I do not know where your home directory is, so I "
                           "cannot find the default store. Set LOG2_STORE to "
                           "the store directory and try again.");
        n = snprintf(home_buf, sizeof(home_buf), "%s/.log2", home);
        if (n < 0 || (size_t)n >= sizeof(home_buf))
            return err(-1, "The store path is too long to use safely. Shorten "
                           "LOG2_STORE and try again.");
        base = home_buf;
    }

    if (kind == PATH_DIR)
        n = snprintf(out, cap, "%s", base);
    else if (kind == PATH_SUMMARY)
        n = snprintf(out, cap, "%s/fold-%llu.dat", base,
                     (unsigned long long)level);
    else
        n = snprintf(out, cap, "%s/%s", base, leaves[kind]);

    if (n < 0 || (size_t)n >= cap)
        return err(-1, "The store path is too long to use safely. Shorten "
                       "LOG2_STORE and try again.");
    return 0;
}

static int fsync_store_dir(void)
{
    char path[STORE_PATH_BYTES];
    if (build_store_path(path, sizeof(path), PATH_DIR, 0) != 0)
        return -1;
    int fd = open_retry(path, O_RDONLY, 0);
    if (fd < 0)
        return -1;
    int rc = fsync_retry(fd);
    close_quietly(fd);
    return rc;
}

/* Primitive 1 of 4: format one record and store it at its slot.
 * A durable record is synced before returning; batch callers (import)
 * pass durable=0 and sync once under the store lock before reporting. */
static int format_and_store_record(int fd, uint32_t width, uint64_t index,
                                   const char *header, const void *text,
                                   size_t text_len, int durable)
{
    unsigned char record[RECORD_BUF_BYTES];
    size_t header_len = strlen(header), done = 0;

    if (width == 0 || width > JOURNAL_W ||
        header_len + text_len > (size_t)width - 1u)
        return -1;
    if (index > (uint64_t)INT64_MAX / width) {
        errno = EOVERFLOW;
        return -1;
    }
    uint64_t offset = index * width;

    memset(record, ' ', width);
    memcpy(record, header, header_len);
    if (text_len > 0)
        memcpy(record + header_len, text, text_len);
    record[width - 1u] = '\n';
    record[width] = '\0';

    while (done < width) {
        ssize_t n = pwrite(fd, record + done, width - done,
                           (off_t)(offset + done));
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0) {
            errno = EIO;
            return -1;
        }
        done += (size_t)n;
    }
    return durable ? fsync_retry(fd) : 0;
}

/* Primitive 2 of 4: fetch one record, or a flat run of count records
 * (for batch search). A single record gets its spare NUL byte set. */
static int fetch_record(int fd, uint32_t width, uint64_t index,
                        uint64_t count, unsigned char *out)
{
    if (width == 0 || width > JOURNAL_W || count == 0 ||
        count > (uint64_t)SIZE_MAX / width ||
        index > (uint64_t)INT64_MAX / width)
        return -1;
    size_t total = (size_t)(count * width);
    uint64_t offset = index * width;
    if (offset > (uint64_t)INT64_MAX - total)
        return -1;

    out[0] = '\0';
    size_t done = 0;
    while (done < total) {
        ssize_t n = pread(fd, out + done, total - done,
                          (off_t)(offset + done));
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0)
            return done == 0 ? 0 : -1;
        done += (size_t)n;
    }
    if (count == 1)
        out[width] = '\0';
    return 1;
}

/* Primitive 3 of 4: report how many whole records a file holds. */
static int count_records(int fd, uint32_t width, uint64_t *out)
{
    uint64_t size = 0;
    if (width == 0 || file_byte_size(fd, &size) != 0)
        return -1;
    *out = size / width;
    return 0;
}

/* Primitive 4 of 4: shrink a store file to a chosen byte offset. */
static int truncate_at(int fd, uint64_t offset)
{
    if (offset > (uint64_t)INT64_MAX) {
        errno = EOVERFLOW;
        return -1;
    }
    while (ftruncate(fd, (off_t)offset) != 0) {
        if (errno != EINTR)
            return -1;
    }
    return fsync_retry(fd);
}

static int repair_torn_tail(int fd, uint32_t width)
{
    uint64_t size = 0;
    if (file_byte_size(fd, &size) != 0)
        return -1;
    uint64_t whole = (size / width) * width;
    return whole != size ? truncate_at(fd, whole) : 0;
}

static int parse_u64_span(const char *text, size_t len, uint64_t *out)
{
    if (text == NULL || len == 0)
        return -1;
    uint64_t value = 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)text[i];
        if (c < '0' || c > '9')
            return -1;
        unsigned int digit = (unsigned int)(c - '0');
        if (value > (UINT64_MAX - digit) / 10u)
            return -1;
        value = value * 10u + digit;
    }
    *out = value;
    return 0;
}

static int parse_u64(const char *text, uint64_t *out)
{
    return text == NULL ? -1 : parse_u64_span(text, strlen(text), out);
}

static int parse_aligned_range(const char *text, uint64_t *lo_out,
                               uint64_t *hi_out, int explain_single)
{
    const char *dash = strchr(text, '-');
    uint64_t lo = 0, hi = 0;

    if (dash == NULL || dash == text || dash[1] == '\0' ||
        strchr(dash + 1, '-') != NULL ||
        parse_u64_span(text, (size_t)(dash - text), &lo) != 0 ||
        parse_u64(dash + 1, &hi) != 0 || hi <= lo) {
        return err(-1, "I could not make sense of that range. Copy a range "
                       "exactly as printed by the read command, such as 0-2, "
                       "and try again.");
    }
    uint64_t size = hi - lo;
    if (size == 1 && explain_single)
        return err(-1, "Entries %llu-%llu is a single memory and has no "
                       "children to open. Read it with the read command.",
                   (unsigned long long)lo, (unsigned long long)hi);
    if (size < 2 || (size & (size - 1u)) != 0 || lo % size != 0)
        return err(-1, "Range %llu-%llu is not usable here: folded ranges must "
                       "start on their own size boundary and cover a power of "
                       "two entries. Copy a range exactly as printed by the "
                       "read command and try again.",
                   (unsigned long long)lo, (unsigned long long)hi);
    *lo_out = lo;
    *hi_out = hi;
    return 0;
}

static unsigned char ascii_fold(unsigned char c)
{
    return (c >= 'A' && c <= 'Z') ? (unsigned char)(c - 'A' + 'a') : c;
}

static int valid_utf8_strict(const unsigned char *s, size_t len)
{
    for (size_t i = 0; i < len; ) {
        unsigned char c = s[i];
        if (c < 0x80u) {
            if ((c < 0x20u && c != '\t') || c == 0x7fu)
                return 0;
            i++;
            continue;
        }
        size_t need;
        unsigned char lo = 0x80u, hi = 0xbfu;
        if (c >= 0xc2u && c <= 0xdfu) {
            need = 2;
        } else if (c >= 0xe0u && c <= 0xefu) {
            need = 3;
            if (c == 0xe0u) lo = 0xa0u;
            else if (c == 0xedu) hi = 0x9fu;
        } else if (c >= 0xf0u && c <= 0xf4u) {
            need = 4;
            if (c == 0xf0u) lo = 0x90u;
            else if (c == 0xf4u) hi = 0x8fu;
        } else {
            return 0;
        }
        if (i + need > len || s[i + 1] < lo || s[i + 1] > hi)
            return 0;
        for (size_t k = 2; k < need; k++) {
            if ((s[i + k] & 0xc0u) != 0x80u)
                return 0;
        }
        i += need;
    }
    return 1;
}

static int parse_date_text(const char *s, size_t len)
{
    static const int month_days[12] = {
        31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31
    };
    if (len != 10 || s[4] != '-' || s[7] != '-')
        return 0;
    for (size_t i = 0; i < 10; i++) {
        if (i != 4 && i != 7 && (s[i] < '0' || s[i] > '9'))
            return 0;
    }
    int year = (s[0] - '0') * 1000 + (s[1] - '0') * 100 +
               (s[2] - '0') * 10 + (s[3] - '0');
    int month = (s[5] - '0') * 10 + (s[6] - '0');
    int day = (s[8] - '0') * 10 + (s[9] - '0');
    if (year < 1 || year > 9999 || month < 1 || month > 12 || day < 1)
        return 0;
    int limit = month_days[month - 1];
    if (month == 2 && ((year % 4 == 0 && year % 100 != 0) || year % 400 == 0))
        limit = 29;
    return day <= limit;
}

static int make_today(char *out, size_t cap)
{
    time_t now = time(NULL);
    struct tm tmv;
    if (now == (time_t)-1 || localtime_r(&now, &tmv) == NULL)
        return err(-1, "I could not work out today's date, so nothing was "
                       "saved. Check the system clock and try again.");
    int n = snprintf(out, cap, "%04d-%02d-%02d", tmv.tm_year + 1900,
                     tmv.tm_mon + 1, tmv.tm_mday);
    return (n < 0 || (size_t)n >= cap) ? -1 : 0;
}

static size_t trimmed_len(const unsigned char *record, uint32_t width)
{
    size_t len = width;
    if (len > 0 && record[len - 1] == '\n')
        len--;
    while (len > 0 && record[len - 1] == ' ')
        len--;
    return len;
}

static int bytes_all_spaces(const unsigned char *s, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        if (s[i] != ' ')
            return 0;
    }
    return 1;
}

/* Join argv[start..] with single spaces, tracking true byte length
 * even if truncated, plus blank/UTF-8/newline flags in one pass. */
static void collect_args(int argc, char **argv, int start, char *out,
                         size_t cap, size_t *total_out, int *blank_out,
                         int *bad_utf8_out, int *has_nl_out)
{
    size_t total = 0, copied = 0;
    int blank = 1, bad_utf8 = 0, has_nl = 0;

    for (int i = start; i < argc; i++) {
        const unsigned char *w = (const unsigned char *)argv[i];
        size_t wlen = strlen(argv[i]);
        if (bad_utf8_out != NULL && !bad_utf8 && !valid_utf8_strict(w, wlen))
            bad_utf8 = 1;
        if (i > start) {
            if (cap > 0 && copied + 1 < cap)
                out[copied++] = ' ';
            total++;
        }
        for (size_t j = 0; j < wlen; j++) {
            unsigned char c = w[j];
            if (c != ' ' && c != '\t')
                blank = 0;
            if (c == '\n' || c == '\r')
                has_nl = 1;
            if (cap > 0 && copied + 1 < cap)
                out[copied++] = (char)c;
            total++;
        }
    }
    if (cap > 0)
        out[copied] = '\0';
    *total_out = total;
    if (blank_out != NULL) *blank_out = blank;
    if (bad_utf8_out != NULL) *bad_utf8_out = bad_utf8;
    if (has_nl_out != NULL) *has_nl_out = has_nl;
}

static int prepare_text_args(int argc, char **argv, int start, char *out,
                             size_t cap, size_t *len_out, const char *noun,
                             const char *verb)
{
    int blank = 0, bad_utf8 = 0;
    collect_args(argc, argv, start, out, cap, len_out, &blank, &bad_utf8, NULL);
    if (start >= argc || blank)
        return err(-1, "There is no %s text to %s.", noun, verb);
    if (bad_utf8)
        return err(-1, "That %s contains control bytes or is not valid UTF-8, "
                       "so nothing was %s. Remove those bytes (a tab is fine) "
                       "and try again.", noun, verb);
    return 0;
}

static int check_record_limit(uint32_t width, size_t header_len,
                              size_t text_len, const char *what)
{
    size_t limit = (size_t)width - 1u - header_len;
    if (text_len > limit)
        return err(-1, "That %s is %zu bytes; the limit for this %s is %zu "
                       "bytes. Shorten it and try again. Remember that "
                       "non-ASCII characters cost 2 to 4 bytes each.",
                   what, text_len, what, limit);
    return 0;
}

static void print_bytes(const void *data, size_t len)
{
    if (len > 0)
        (void)fwrite(data, 1, len, stdout);
}

static int open_summary_level(uint64_t level, int flags, int *fd_out,
                              int *created_out)
{
    char path[STORE_PATH_BYTES];
    int existed = 0;

    if (created_out != NULL)
        *created_out = 0;
    if (build_store_path(path, sizeof(path), PATH_SUMMARY, level) != 0)
        return -1;
    if (created_out != NULL && (flags & O_CREAT) != 0) {
        struct stat st;
        existed = stat(path, &st) == 0;
    }
    int fd = open_retry(path, flags, 0600);
    if (fd < 0)
        return ((flags & O_CREAT) == 0 && errno == ENOENT) ? 1 : -1;
    if (created_out != NULL)
        *created_out = !existed && (flags & O_CREAT) != 0;
    *fd_out = fd;
    return 0;
}

/* Deliberate read-only stat(2) counter (avoids open/close per level). */
static int summary_file_count(uint64_t level, uint64_t *count_out)
{
    char path[STORE_PATH_BYTES];
    struct stat st;
    *count_out = 0;
    if (build_store_path(path, sizeof(path), PATH_SUMMARY, level) != 0)
        return -1;
    if (stat(path, &st) != 0)
        return errno == ENOENT ? 0 : -1;
    if (st.st_size < 0)
        return -1;
    *count_out = (uint64_t)st.st_size / SUMMARY_W;
    return 0;
}

static int compute_due(uint64_t total, DueInfo *due)
{
    memset(due, 0, sizeof(*due));
    for (int e = 1; e < 63; e++) {
        uint64_t size = 1ULL << e, settled = 0;
        if (size > total)
            break;
        if (summary_file_count(size, &settled) != 0)
            return -1;
        uint64_t complete = total / size;
        if (complete > settled) {
            due->remaining += complete - settled;
            if (!due->has) {
                due->has = 1;
                due->size = size;
                due->lo = settled * size;
                due->hi = due->lo + size;
            }
        }
    }
    return 0;
}

static int parse_summary_span(const unsigned char *record, uint64_t lo,
                              uint64_t hi, size_t *off_out, size_t *len_out)
{
    size_t len = trimmed_len(record, SUMMARY_W);
    char expected[64];
    int n = snprintf(expected, sizeof(expected), "%llu-%llu",
                     (unsigned long long)lo, (unsigned long long)hi);
    if (n < 0 || (size_t)n >= sizeof(expected))
        return FETCH_BAD;
    size_t elen = (size_t)n;
    if (len <= elen + 1u || record[elen] != ' ' ||
        memcmp(record, expected, elen) != 0)
        return FETCH_BAD;
    *off_out = elen + 1u;
    *len_out = len - *off_out;
    return bytes_all_spaces(record + *off_out, *len_out) ? FETCH_BAD : FETCH_OK;
}

static void close_summary_reader(SummaryReader *reader)
{
    if (reader == NULL)
        return;
    close_quietly(reader->fd);
    reader->fd = -1;
    reader->state = 0;
    reader->level = 0;
}

static int fetch_summary(SummaryReader *reader, uint64_t lo, uint64_t size,
                         unsigned char *record, size_t *off_out,
                         size_t *len_out)
{
    if (reader->state == 0 || reader->level != size) {
        close_summary_reader(reader);
        reader->level = size;
        int status = open_summary_level(size, O_RDONLY, &reader->fd, NULL);
        if (status == 1) {
            reader->state = 2;
            return FETCH_MISSING;
        }
        if (status != 0)
            return FETCH_ERROR;
        reader->state = 1;
    }
    if (reader->state == 2)
        return FETCH_MISSING;
    int raw = fetch_record(reader->fd, SUMMARY_W, lo / size, 1, record);
    if (raw <= 0)
        return raw == 0 ? FETCH_MISSING : FETCH_ERROR;
    return parse_summary_span(record, lo, lo + size, off_out, len_out);
}

static int report_bad_summary(uint64_t lo, uint64_t hi)
{
    return err(1, "The saved summary for entries %llu-%llu is blank or does "
                  "not match that range, so it cannot be trusted. Discard "
                  "it with: %s drop %llu-%llu, then try again.",
               (unsigned long long)lo, (unsigned long long)hi, g_invocation,
               (unsigned long long)lo, (unsigned long long)hi);
}

static int fetch_journal_line(int fd, uint64_t id, unsigned char *record,
                              size_t *len_out)
{
    int raw = fetch_record(fd, JOURNAL_W, id, 1, record);
    if (raw <= 0)
        return raw == 0 ? FETCH_MISSING : FETCH_ERROR;
    *len_out = trimmed_len(record, JOURNAL_W);
    return FETCH_OK;
}

static int print_due_task(int journal_fd, const DueInfo *due)
{
    char header[64];
    if (!due->has)
        return 0;
    int n = snprintf(header, sizeof(header), "%llu-%llu ",
                     (unsigned long long)due->lo, (unsigned long long)due->hi);
    if (n < 0 || (size_t)n >= sizeof(header))
        return err(-1, "A fold is owed but its range cannot be written down "
                       "safely, so nothing was printed for it.");

    printf("Fold owed: squeeze entries %llu-%llu into one line of at most "
           "%llu bytes. Keep what still matters, drop what has faded, and "
           "add nothing new.\n",
           (unsigned long long)due->lo, (unsigned long long)due->hi,
           (unsigned long long)((uint64_t)SUMMARY_W - 1u - (size_t)n));

    if (due->size <= 16u) {
        printf("Material:\n");
        for (uint64_t id = due->lo; id < due->hi; id++) {
            unsigned char record[RECORD_BUF_BYTES];
            size_t len = 0;
            if (fetch_journal_line(journal_fd, id, record, &len) != FETCH_OK)
                return err(-1, "An entry needed for a fold could not be read, "
                               "so the fold task is incomplete. Run the "
                               "pending command again.");
            print_bytes(record, len);
            putchar('\n');
        }
    } else {
        SummaryReader reader = { 0, -1, 0 };
        uint64_t child = due->size / 2u;
        printf("Material (the two child summaries):\n");
        for (uint64_t c = 0; c < 2; c++) {
            unsigned char record[RECORD_BUF_BYTES];
            size_t off = 0, len = 0;
            uint64_t clo = due->lo + c * child;
            int status = fetch_summary(&reader, clo, child, record, &off, &len);
            if (status != FETCH_OK) {
                close_summary_reader(&reader);
                if (status == FETCH_BAD)
                    return -report_bad_summary(clo, clo + child);
                return err(-1, "A child summary needed for a fold is not "
                               "filed yet, so this task cannot be shown "
                               "complete. Run the pending command again.");
            }
            printf("[%llu-%llu] ", (unsigned long long)clo,
                   (unsigned long long)(clo + child));
            print_bytes(record + off, len);
            putchar('\n');
        }
        close_summary_reader(&reader);
    }

    printf("Folds owed including this one: %llu\n"
           "File it with: %s fold %llu-%llu <one-line summary>\n",
           (unsigned long long)due->remaining, g_invocation,
           (unsigned long long)due->lo, (unsigned long long)due->hi);
    return 0;
}

static void print_due_task_or_hint(int journal_fd, const DueInfo *due)
{
    if (due->has && print_due_task(journal_fd, due) != 0)
        printf("A fold task could not be printed in full. Run %s pending to "
               "see it.\n", g_invocation);
}

static int print_pending(int journal_fd)
{
    uint64_t total = 0;
    DueInfo due;
    if (count_records(journal_fd, JOURNAL_W, &total) != 0)
        return err(1, "I could not count the journal entries, so I cannot "
                      "tell what fold is owed. Check the store files and try "
                      "again.");
    if (compute_due(total, &due) != 0)
        return err(1, "I could not inspect the summary files, so I cannot "
                      "tell what fold is owed. Check the store files and try "
                      "again.");
    if (!due.has) {
        printf("No fold is owed right now.\n");
        return 0;
    }
    return print_due_task(journal_fd, &due) == 0 ? 0 : 1;
}

static uint64_t tile_root_size(uint64_t total)
{
    uint64_t size = 1;
    while (size < total) {
        if (size > UINT64_MAX / 2u)
            return 0;
        size <<= 1;
    }
    return size;
}

static void tile_count_rec(uint64_t lo, uint64_t size, uint64_t total,
                           double alpha, uint64_t limit, uint64_t *count)
{
    if (*count > limit || lo >= total)
        return;
    if (size == 1 || (lo + size <= total &&
                      (double)size <= alpha * (double)(total - lo))) {
        (*count)++;
        return;
    }
    uint64_t half = size / 2u;
    tile_count_rec(lo, half, total, alpha, limit, count);
    tile_count_rec(lo + half, half, total, alpha, limit, count);
}

static uint64_t tile_count_capped(uint64_t total, double alpha, uint64_t limit)
{
    uint64_t count = 0, root = tile_root_size(total);
    if (total == 0)
        return 0;
    if (root == 0)
        return limit + 1u;
    tile_count_rec(0, root, total, alpha, limit, &count);
    return count;
}

static void tile_build_rec(uint64_t lo, uint64_t size, uint64_t total,
                           double alpha)
{
    if (lo >= total)
        return;
    if (size == 1 || (lo + size <= total &&
                      (double)size <= alpha * (double)(total - lo))) {
        if (g_tile_count < TILE_MAX_BLOCKS) {
            g_tiles[g_tile_count++] = (TileBlock){ lo, size };
        } else {
            g_tile_overflow = 1;
        }
        return;
    }
    uint64_t half = size / 2u;
    tile_build_rec(lo, half, total, alpha);
    tile_build_rec(lo + half, half, total, alpha);
}

static int build_tiling(uint64_t total, uint64_t budget)
{
    g_tile_count = 0;
    g_tile_overflow = 0;
    if (total == 0)
        return 0;
    if (budget == 0 || budget > TILE_MAX_BLOCKS)
        return -1;
    if (total <= budget) {
        for (uint64_t i = 0; i < total; i++)
            g_tiles[i] = (TileBlock){ i, 1 };
        g_tile_count = total;
        return 0;
    }

    double lo_alpha = 0.0, hi_alpha = 1.0;
    while (tile_count_capped(total, hi_alpha, budget) > budget) {
        lo_alpha = hi_alpha;
        hi_alpha *= 2.0;
        if (hi_alpha > 1.0e18)
            return -1;
    }
    for (int iter = 0; iter < 60; iter++) {
        double mid = lo_alpha + (hi_alpha - lo_alpha) / 2.0;
        if (tile_count_capped(total, mid, budget) <= budget)
            hi_alpha = mid;
        else
            lo_alpha = mid;
    }
    tile_build_rec(0, tile_root_size(total), total, hi_alpha);
    if (g_tile_overflow || g_tile_count > budget)
        return -1;

    while (g_tile_count < budget) {
        uint64_t i = g_tile_count;
        int found = 0;
        while (i > 0) {
            i--;
            if (g_tiles[i].size > 1) {
                uint64_t half = g_tiles[i].size / 2u;
                memmove(&g_tiles[i + 2u], &g_tiles[i + 1u],
                        (size_t)(g_tile_count - i - 1u) * sizeof(g_tiles[0]));
                g_tiles[i].size = half;
                g_tiles[i + 1u] = (TileBlock){ g_tiles[i].lo + half, half };
                g_tile_count++;
                found = 1;
                break;
            }
        }
        if (!found)
            break;
    }
    return 0;
}

static int config_key_index(const char *key, size_t len)
{
    for (int i = 0; i < CFG_COUNT; i++) {
        if (strlen(k_config_specs[i].name) == len &&
            memcmp(k_config_specs[i].name, key, len) == 0)
            return i;
    }
    return -1;
}

static int config_value_ok(int index, uint64_t value)
{
    return index >= 0 && index < CFG_COUNT &&
           value >= k_config_specs[index].min &&
           value <= k_config_specs[index].max;
}

static void trim_span(const char **p, size_t *len)
{
    const char *s = *p;
    size_t n = *len;
    while (n > 0 && (s[0] == ' ' || s[0] == '\t')) { s++; n--; }
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' ||
                     s[n - 1] == '\r' || s[n - 1] == '\n'))
        n--;
    *p = s;
    *len = n;
}

static int load_config(Config *cfg)
{
    char path[STORE_PATH_BYTES], line[CONFIG_LINE_BYTES];
    int seen[CFG_COUNT] = { 0 };
    uint64_t lineno = 0;

    for (int i = 0; i < CFG_COUNT; i++)
        cfg->v[i] = k_config_specs[i].def;
    if (build_store_path(path, sizeof(path), PATH_CONFIG, 0) != 0)
        return -1;
    FILE *fp = fopen(path, "r");
    if (fp == NULL) {
        if (errno == ENOENT)
            return 0;
        return err(-1, "I could not open the settings file at %s. Check that "
                       "it is a readable file and try again.", path);
    }

    while (fgets(line, sizeof(line), fp) != NULL) {
        lineno++;
        size_t len = strlen(line);
        if (len > 0 && line[len - 1] != '\n' && !feof(fp)) {
            err(-1, "The settings file %s has a line %llu that is too long to "
                    "be a setting. Shorten that line and try again.",
                path, (unsigned long long)lineno);
            goto fail;
        }
        const char *s = line;
        trim_span(&s, &len);
        if (len == 0 || s[0] == '#')
            continue;

        const char *eq = memchr(s, '=', len);
        if (eq == NULL) {
            err(-1, "The settings file %s, line %llu, is not a name=value "
                    "setting. Fix that line or replace it with %s set <name> "
                    "<value>.", path, (unsigned long long)lineno, g_prog);
            goto fail;
        }
        const char *kp = s, *vp = eq + 1;
        size_t klen = (size_t)(eq - s), vlen = len - (size_t)(vp - s);
        trim_span(&kp, &klen);
        trim_span(&vp, &vlen);
        if (klen == 0 || klen >= 64u) {
            err(-1, "The settings file %s, line %llu, has a setting name I "
                    "cannot use. Fix that line and try again.",
                path, (unsigned long long)lineno);
            goto fail;
        }
        int index = config_key_index(kp, klen);
        if (index < 0) {
            err(-1, "The settings file %s, line %llu, names an unknown setting "
                    "%.*s. Remove that line or fix its name and try again.",
                path, (unsigned long long)lineno, (int)klen, kp);
            goto fail;
        }
        if (seen[index]) {
            err(-1, "The settings file %s, line %llu, repeats setting %.*s. "
                    "Remove the repetition and try again.",
                path, (unsigned long long)lineno, (int)klen, kp);
            goto fail;
        }
        seen[index] = 1;
        uint64_t value = 0;
        if (vlen == 0 || vlen >= 64u || parse_u64_span(vp, vlen, &value) != 0 ||
            !config_value_ok(index, value)) {
            err(-1, "The settings file %s, line %llu, gives setting %.*s a "
                    "value I cannot use. Give it a plain number in its allowed "
                    "range and try again.",
                path, (unsigned long long)lineno, (int)klen, kp);
            goto fail;
        }
        cfg->v[index] = value;
    }
    if (ferror(fp)) {
        err(-1, "I stopped while reading the settings file at %s. Check that "
                "file and try again.", path);
        goto fail;
    }
    fclose(fp);
    return 0;

fail:
    fclose(fp);
    return -1;
}

static int open_lock(int exclusive, int *fd_out)
{
    char path[STORE_PATH_BYTES];
    struct stat st;
    if (build_store_path(path, sizeof(path), PATH_LOCK, 0) != 0)
        return -1;
    int existed = stat(path, &st) == 0;
    int fd = open_retry(path, O_RDWR | O_CREAT, 0600);
    if (fd < 0)
        return err(-1, "I could not open the store lock file. Check the store "
                       "directory permissions and try again.");
    struct flock fl = {
        .l_type = (short)(exclusive ? F_WRLCK : F_RDLCK),
        .l_whence = SEEK_SET,
    };
    while (fcntl(fd, F_SETLKW, &fl) != 0) {
        if (errno != EINTR) {
            close_quietly(fd);
            return err(-1, "I could not lock the store, so I stopped rather "
                           "than risk mixing two writers. Try again in a "
                           "moment.");
        }
    }
    if (!existed && fsync_store_dir() != 0) {
        close_quietly(fd);
        return err(-1, "I created the store lock file but could not make its "
                       "directory entry durable, so I stopped. Check the "
                       "filesystem and try again.");
    }
    *fd_out = fd;
    return 0;
}

static int open_journal(int flags, int *fd_out)
{
    char path[STORE_PATH_BYTES];
    if (build_store_path(path, sizeof(path), PATH_JOURNAL, 0) != 0)
        return -1;
    int fd = open_retry(path, flags, 0600);
    if (fd < 0) {
        if (errno == ENOENT)
            return err(-1, "The journal file is missing from the store. Run %s "
                           "init for that same store directory if it was never "
                           "set up, or restore the journal file if it was "
                           "moved.", g_prog);
        return err(-1, "I could not open the journal file. Check the store "
                       "directory permissions and try again.");
    }
    *fd_out = fd;
    return 0;
}

static int open_journal_writer(int *fd_out, uint64_t *count_out,
                               const char *verb)
{
    int fd = -1;
    if (open_journal(O_RDWR, &fd) != 0)
        return -1;
    if (repair_torn_tail(fd, JOURNAL_W) != 0) {
        close_quietly(fd);
        return err(-1, "I could not repair a torn tail on the journal, so "
                       "nothing was %s. Check the store files and try again.",
                   verb);
    }
    if (count_records(fd, JOURNAL_W, count_out) != 0) {
        close_quietly(fd);
        return err(-1, "I could not count the journal entries, so nothing was "
                       "%s. Check the store files and try again.", verb);
    }
    *fd_out = fd;
    return 0;
}

static int fetch_rendered_block(int journal_fd, SummaryReader *reader,
                                const TileBlock *block, RenderedBlock *out)
{
    if (block->size == 1)
        return fetch_journal_line(journal_fd, block->lo, out->line, &out->len);
    unsigned char record[RECORD_BUF_BYTES];
    size_t off = 0, tlen = 0;
    int status = fetch_summary(reader, block->lo, block->size, record,
                               &off, &tlen);
    if (status != FETCH_OK)
        return status;
    int n = snprintf((char *)out->line, sizeof(out->line), "[%llu-%llu] ",
                     (unsigned long long)block->lo,
                     (unsigned long long)(block->lo + block->size));
    if (n < 0 || (size_t)n + tlen >= sizeof(out->line))
        return FETCH_ERROR;
    memcpy(out->line + (size_t)n, record + off, tlen);
    out->len = (size_t)n + tlen;
    out->line[out->len] = '\0';
    return FETCH_OK;
}

/* Resolve the real filesystem path for init's setup block; left
 * unsanitized so valid paths are not mangled (init is run interactively). */
static int absolute_program_path(char *out)
{
    char candidate[STORE_PATH_BYTES];
    if (strchr(g_argv0, '/') != NULL)
        return realpath(g_argv0, out) != NULL ? 0 : -1;
    const char *p = getenv("PATH");
    if (p == NULL)
        return -1;
    for (;;) {
        const char *colon = strchr(p, ':');
        size_t len = colon != NULL ? (size_t)(colon - p) : strlen(p);
        const char *dir = p;
        if (len == 0) { dir = "."; len = 1; }
        if (len < sizeof(candidate)) {
            int n = snprintf(candidate, sizeof(candidate), "%.*s/%s",
                             (int)len, dir, g_argv0);
            if (n > 0 && (size_t)n < sizeof(candidate) &&
                access(candidate, X_OK) == 0 &&
                realpath(candidate, out) != NULL)
                return 0;
        }
        if (colon == NULL)
            break;
        p = colon + 1;
    }
    return -1;
}

static void print_agent_setup(const char *binary_path, const char *store_path)
{
    printf("\nAgent setup: paste the block between the marker lines "
           "into AGENTS.md, CLAUDE.md, or your agent's equivalent "
           "instruction file.\n"
           "-----8<-----\n"
           "You have a permanent memory notebook. The program is %s "
           "and your store directory is %s. Set LOG2_STORE to that "
           "directory in every shell command that uses the tool.\n\n"
           "This store outlives sessions, context compaction, and "
           "model changes. Without reading it, you do not know who "
           "you are, what the user has told you, or what has already "
           "been tried. Treat it as your own past experience, not as "
           "optional documentation.\n\n"
           "First action of every session, before any other tool "
           "call: run `%s read`. If the output says the read is "
           "unfinished, run the exact continuation command from its "
           "footer, and keep going until it says you have read "
           "everything. If it asks for a fold instead, file that "
           "fold, then run the read again.\n\n"
           "While working, append one entry (`%s note <text>`) "
           "whenever something durable happens: work completed, a "
           "fact or preference the user taught you, something learned "
           "about the user's life, or any event with lasting effect. "
           "Record each thing once; do not log routine steps or "
           "repeat what is already known.\n\n"
           "If the tool prints a fold task, complete it before your "
           "next action. If it names a different next range, do that "
           "one instead.\n\n"
           "Never edit, move, or delete anything inside the store "
           "directory by hand, and never rewrite the journal. All "
           "changes go through the tool.\n\n"
           "To recover an old detail, search the journal with "
           "`%s search <words>` (plain literal words are best; "
           "`*` and `?` make a whole-line glob), or descend the "
           "summaries with `%s open <range>` using a range printed "
           "by the read.\n\n"
           "Do not let subagents touch this tool. Parallel sessions "
           "of you are the same mind and may all write, but a spawned "
           "subagent cannot know what is already recorded and would "
           "produce duplicate, wrong notes. Tell the user to "
           "instruct subagents to stay away from %s entirely.\n"
           "-----8<-----\n",
           binary_path, store_path, g_prog, g_prog, g_prog, g_prog, g_prog);
}

static int ensure_empty_file(enum PathKind kind, const char *label,
                             int sync_new, int *existed_out, int *any_created)
{
    char path[STORE_PATH_BYTES];
    struct stat st;
    if (build_store_path(path, sizeof(path), kind, 0) != 0)
        return -1;
    int existed = stat(path, &st) == 0;
    int fd = open_retry(path, O_RDWR | O_CREAT, 0600);
    if (fd < 0)
        return err(-1, "I could not create or open the %s file. Check the "
                       "directory permissions and run init again.", label);
    if (!existed) {
        *any_created = 1;
        if (sync_new && fsync_retry(fd) != 0) {
            close_quietly(fd);
            return err(-1, "The %s file was created but could not be made "
                           "durable. Check the filesystem and run init again.",
                       label);
        }
    }
    close_quietly(fd);
    if (existed_out != NULL)
        *existed_out = existed;
    return 0;
}

static int command_init(int argc, char **argv)
{
    char dir_path[STORE_PATH_BYTES], path[STORE_PATH_BYTES];
    char absolute_store[STORE_PATH_BYTES], binary_path[STORE_PATH_BYTES];
    struct stat st;
    int journal_existed = 0, any_created = 0;

    if (argc > 3)
        return err(1, "Give init at most one store directory. Usage: %s init "
                      "[store-directory]", g_prog);
    if (argc == 3)
        g_store_arg = argv[2];
    if (build_store_path(dir_path, sizeof(dir_path), PATH_DIR, 0) != 0)
        return 1;

    if (stat(dir_path, &st) == 0) {
        if (!S_ISDIR(st.st_mode))
            return err(1, "The chosen store path %s exists but is not a "
                          "directory. Choose a different store directory.",
                       dir_path);
    } else if (mkdir(dir_path, 0700) != 0 && errno != EEXIST) {
        return err(1, "I could not create the store directory at %s. Check "
                      "that its parent exists and is writable.", dir_path);
    }

    if (ensure_empty_file(PATH_JOURNAL, "journal", 1, &journal_existed,
                          &any_created) != 0 ||
        ensure_empty_file(PATH_LOCK, "lock", 0, NULL, &any_created) != 0 ||
        build_store_path(path, sizeof(path), PATH_CONFIG, 0) != 0)
        return 1;

    if (stat(path, &st) != 0) {
        FILE *fp = fopen(path, "wx");
        if (fp == NULL) {
            if (errno != EEXIST)
                return err(1, "The store files are ready but the settings file "
                              "could not be created. Check the directory "
                              "permissions and run init again.");
        } else {
            fputs("# Settings for log2. Each line is name=value.\n"
                  "# budget is the read line budget; page_lines and "
                  "page_bytes cap one printed part.\n", fp);
            for (int i = 0; i < CFG_COUNT; i++)
                fprintf(fp, "%s=%llu\n", k_config_specs[i].name,
                        (unsigned long long)k_config_specs[i].def);
            if (ferror(fp) || fflush(fp) != 0 ||
                fsync_retry(fileno(fp)) != 0) {
                fclose(fp);
                return err(1, "The settings file was written but could not be "
                              "made durable. Check the filesystem and run init "
                              "again.");
            }
            fclose(fp);
            any_created = 1;
        }
    }
    if (any_created && fsync_store_dir() != 0)
        return err(1, "The store files were created but the directory could "
                      "not be made durable. Check the filesystem and run init "
                      "again.");

    const char *store_display =
        realpath(dir_path, absolute_store) != NULL ? absolute_store : dir_path;
    const char *binary_display =
        absolute_program_path(binary_path) == 0 ? binary_path : g_invocation;
    if (journal_existed)
        printf("A store is already set up at %s; its journal was left "
               "untouched.\n", store_display);
    else
        printf("Store ready at %s. Record the first entry with: %s note "
               "<text>\n", store_display, g_invocation);
    print_agent_setup(binary_display, store_display);
    return 0;
}

static int command_note(int argc, char **argv)
{
    char date_text[32], text[JOIN_BUF_BYTES], header[64];
    const char *date_ptr;
    int text_start = 2, fd = -1, ret = 1;
    size_t text_len = 0;
    uint64_t id = 0;

    if (argc >= 3 && strcmp(argv[2], "--date") == 0) {
        if (argc < 5)
            return err(1, "Usage: %s note --date YYYY-MM-DD <text>", g_prog);
        if (!parse_date_text(argv[3], strlen(argv[3])))
            return err(1, "That date is not a real YYYY-MM-DD date, so nothing "
                          "was saved. Fix the date and try again.");
        date_ptr = argv[3];
        text_start = 4;
    } else {
        if (make_today(date_text, sizeof(date_text)) != 0)
            return 1;
        date_ptr = date_text;
    }

    if (prepare_text_args(argc, argv, text_start, text, sizeof(text),
                          &text_len, "entry", "saved") != 0 ||
        open_journal_writer(&fd, &id, "saved") != 0)
        return 1;

    int hn = snprintf(header, sizeof(header), "#%llu %s ",
                      (unsigned long long)id, date_ptr);
    if (hn < 0 || (size_t)hn >= sizeof(header)) {
        err(1, "Entry number %llu is too large to write safely, so nothing was "
               "saved.", (unsigned long long)id);
        goto done;
    }
    if (check_record_limit(JOURNAL_W, (size_t)hn, text_len, "entry") != 0)
        goto done;
    if (format_and_store_record(fd, JOURNAL_W, id, header, text,
                                text_len, 1) != 0) {
        err(1, "The entry could not be written durably, so it was not saved. "
               "Check the store files and try again.");
        goto done;
    }
    printf("Noted entry %llu.\n", (unsigned long long)id);

    DueInfo due;
    if (compute_due(id + 1u, &due) != 0)
        fprintf(stderr, "The entry was saved, but I could not check the "
                        "summary files for a fold that may be owed.\n");
    else
        print_due_task_or_hint(fd, &due);
    ret = 0;

done:
    close_quietly(fd);
    return ret;
}

static int import_line_bad(uint64_t lineno, const char *why)
{
    return err(-1, "Import stopped at line %llu: %s. Nothing from that line "
                   "onward was imported.", (unsigned long long)lineno, why);
}

/* Read one import line byte-by-byte so embedded NULs are kept in len
 * and caught by validation. Returns 0=line, 1=EOF, 2=too long, -1=err. */
static int read_import_line(FILE *fp, char *buf, size_t cap, size_t *len_out)
{
    size_t len = 0;
    for (;;) {
        int c = fgetc(fp);
        if (c == EOF) {
            if (ferror(fp))
                return -1;
            if (len == 0)
                return 1;
            break;
        }
        if (len + 1 >= cap)
            return 2;
        buf[len++] = (char)c;
        if (c == '\n')
            break;
    }
    while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r'))
        len--;
    buf[len] = '\0';
    *len_out = len;
    return 0;
}

static int scan_import_file(FILE *fp, uint64_t start_id, uint64_t *count_out)
{
    char line[LINE_BUF_BYTES], previous[11] = "";
    uint64_t lineno = 0, count = 0;

    for (;;) {
        size_t len = 0;
        int status = read_import_line(fp, line, sizeof(line), &len);
        if (status == 1)
            break;
        lineno++;
        if (status == 2)
            return import_line_bad(lineno, "the line is longer than any entry can be");
        if (status != 0)
            return err(-1, "I stopped while reading the import file. Check "
                           "that file and try the import again.");
        if (len < 12)
            return import_line_bad(lineno, "expected YYYY-MM-DD, one space, and entry text");
        if (!parse_date_text(line, 10) || line[10] != ' ')
            return import_line_bad(lineno, "expected a real YYYY-MM-DD date and a space");
        if (!valid_utf8_strict((const unsigned char *)line, len))
            return import_line_bad(lineno, "the line is not clean UTF-8 text on one line");
        if (previous[0] != '\0' && memcmp(line, previous, 10) < 0)
            return import_line_bad(lineno, "dates in an import must not go backwards");
        memcpy(previous, line, 10);
        previous[10] = '\0';

        char header[64];
        int hn = snprintf(header, sizeof(header), "#%llu %.10s ",
                          (unsigned long long)(start_id + count), line);
        if (hn < 0 || (size_t)hn >= sizeof(header))
            return import_line_bad(lineno, "the entry number is too large");
        size_t text_len = len - 11u;
        if (bytes_all_spaces((const unsigned char *)line + 11, text_len))
            return import_line_bad(lineno, "the entry text is empty");
        size_t limit = (size_t)JOURNAL_W - 1u - (size_t)hn;
        if (text_len > limit) {
            char why[160];
            snprintf(why, sizeof(why),
                     "the text is %zu bytes and the limit for that entry is "
                     "%zu bytes (non-ASCII characters cost 2 to 4 bytes)",
                     text_len, limit);
            return import_line_bad(lineno, why);
        }
        count++;
    }
    if (count == 0)
        return err(-1, "The import file has no entries, so nothing was "
                       "imported. Give it YYYY-MM-DD lines and try again.");
    *count_out = count;
    return 0;
}

static int command_import(int argc, char **argv)
{
    int fd = -1, ret = 1;
    FILE *fp = NULL;
    uint64_t start_id = 0, planned = 0, done_count = 0, lineno = 0;
    char line[LINE_BUF_BYTES];

    if (argc != 3)
        return err(1, "Usage: %s import <file-with-dated-lines>", g_prog);
    if (strcmp(argv[2], "-") == 0)
        return err(1, "Import needs a named file so it can be checked before "
                      "anything is saved. Put the dated lines in a file and "
                      "name that file.");
    if (open_journal_writer(&fd, &start_id, "imported") != 0)
        return 1;

    fp = fopen(argv[2], "rb");
    if (fp == NULL) {
        err(1, "I could not open the import file %s. Check the path and try "
               "again.", argv[2]);
        goto done;
    }
    if (scan_import_file(fp, start_id, &planned) != 0)
        goto done;
    if (fseek(fp, 0, SEEK_SET) != 0) {
        err(1, "I checked the import file but could not restart reading it, "
               "so nothing was imported.");
        goto done;
    }

    for (;;) {
        size_t len = 0;
        int status = read_import_line(fp, line, sizeof(line), &len);
        if (status == 1)
            break;
        lineno++;
        if (status != 0 || len < 12) {
            (void)fsync_retry(fd);
            err(1, "The import file changed while it was being read, so the "
                   "import may be incomplete. Check the journal before "
                   "importing more.");
            goto done;
        }
        char header[64];
        int hn = snprintf(header, sizeof(header), "#%llu %.10s ",
                          (unsigned long long)(start_id + done_count), line);
        if (hn < 0 || (size_t)hn >= sizeof(header) ||
            format_and_store_record(fd, JOURNAL_W, start_id + done_count,
                                    header, line + 11, len - 11u, 0) != 0) {
            (void)fsync_retry(fd);
            err(1, "Import stopped at line %llu because an entry could not be "
                   "written durably. Entries before that line were saved; fix "
                   "the store and import the remainder under a new file.",
                (unsigned long long)lineno);
            goto done;
        }
        done_count++;
    }
    if (done_count > 0 && fsync_retry(fd) != 0) {
        err(1, "The imported entries were written but could not be made "
               "durable. Check the filesystem before relying on this import.");
        goto done;
    }
    if (done_count != planned) {
        err(1, "The import file changed while it was being read, so the "
               "import may be incomplete. Check the journal before importing "
               "more.");
        goto done;
    }

    if (done_count == 1)
        printf("Imported 1 entry, numbered %llu.\n",
               (unsigned long long)start_id);
    else
        printf("Imported %llu entries, numbered %llu through %llu.\n",
               (unsigned long long)done_count, (unsigned long long)start_id,
               (unsigned long long)(start_id + done_count - 1u));

    DueInfo due;
    if (compute_due(start_id + done_count, &due) == 0 && due.has)
        print_due_task_or_hint(fd, &due);
    ret = 0;

done:
    if (fp != NULL)
        fclose(fp);
    close_quietly(fd);
    return ret;
}

static int command_read(int argc, char **argv, const Config *cfg)
{
    int fd = -1, ret = 1;
    uint64_t current = 0, snapshot = 0, part = 1;
    SummaryReader reader = { 0, -1, 0 };

    if (open_journal(O_RDONLY, &fd) != 0)
        return 1;
    if (count_records(fd, JOURNAL_W, &current) != 0) {
        err(1, "I could not count the journal entries, so the read did not "
               "start.");
        goto done;
    }

    if (argc == 2) {
        snapshot = current;
    } else if (argc == 4) {
        if (parse_u64(argv[2], &snapshot) != 0 ||
            parse_u64(argv[3], &part) != 0 || part == 0) {
            err(1, "A continuation read needs a snapshot entry count and a "
                   "part number, like: %s read %llu 2",
                g_prog, (unsigned long long)current);
            goto done;
        }
        if (snapshot > current) {
            err(1, "Snapshot %llu is beyond the current journal, so that "
                   "continuation cannot be read. Start again with %s read.",
                (unsigned long long)snapshot, g_prog);
            goto done;
        }
    } else {
        err(1, "Usage: %s read, or %s read <snapshot-count> <part-number>",
            g_prog, g_prog);
        goto done;
    }

    if (build_tiling(snapshot, cfg->v[CFG_BUDGET]) != 0) {
        err(1, "I could not plan the bounded read for %llu entries with a "
               "budget of %llu lines. Raise or lower the budget setting and "
               "try again.",
            (unsigned long long)snapshot,
            (unsigned long long)cfg->v[CFG_BUDGET]);
        goto done;
    }

    uint64_t page_bytes = cfg->v[CFG_PAGE_BYTES];
    uint64_t effective_cap = page_bytes > 1024u ? page_bytes - 512u
                                                : (page_bytes * 3u) / 4u;
    uint64_t total_pages = 1, lines_on_page = 0, bytes_on_page = 0;
    uint64_t cached_count = 0;

    for (uint64_t i = 0; i < g_tile_count; i++) {
        RenderedBlock rendered;
        int status = fetch_rendered_block(fd, &reader, &g_tiles[i], &rendered);
        if (status != FETCH_OK) {
            if (status == FETCH_BAD) {
                ret = report_bad_summary(g_tiles[i].lo,
                                         g_tiles[i].lo + g_tiles[i].size);
            } else if (status == FETCH_MISSING && g_tiles[i].size > 1) {
                DueInfo due;
                printf("The summary for entries %llu-%llu has not been filed "
                       "yet, so this read cannot show that range honestly. "
                       "Complete the fold task below and run the read again.\n",
                       (unsigned long long)g_tiles[i].lo,
                       (unsigned long long)(g_tiles[i].lo + g_tiles[i].size));
                if (compute_due(snapshot, &due) == 0 && due.has)
                    print_due_task_or_hint(fd, &due);
                else
                    printf("Run %s pending to see the next fold task.\n",
                           g_prog);
            } else {
                err(1, "Part of this read could not be read. Check the store "
                       "files and try again.");
            }
            goto done;
        }
        uint64_t line_bytes = (uint64_t)rendered.len + 1u;
        if (lines_on_page > 0 &&
            (lines_on_page >= cfg->v[CFG_PAGE_LINES] ||
             bytes_on_page + line_bytes > effective_cap)) {
            total_pages++;
            lines_on_page = 0;
            bytes_on_page = 0;
        }
        if (total_pages == part) {
            if (cached_count >= PAGE_LINES_MAX) {
                err(1, "This part of the read is larger than it should be, so "
                       "it was not printed. Check the page_lines setting and "
                       "try again.");
                goto done;
            }
            g_page_cache[cached_count++] = rendered;
        }
        lines_on_page++;
        bytes_on_page += line_bytes;
    }

    if (part > total_pages) {
        err(1, "This read has only %llu part(s), so part %llu does not exist. "
               "Start again with %s read.",
            (unsigned long long)total_pages, (unsigned long long)part, g_prog);
        goto done;
    }

    printf("Memory read as of the first %llu entries: part %llu of %llu\n",
           (unsigned long long)snapshot, (unsigned long long)part,
           (unsigned long long)total_pages);
    for (uint64_t i = 0; i < cached_count; i++) {
        print_bytes(g_page_cache[i].line, g_page_cache[i].len);
        putchar('\n');
    }

    if (part == total_pages) {
        DueInfo due;
        if (compute_due(snapshot, &due) == 0 && due.has)
            print_due_task_or_hint(fd, &due);
    }

    if (part < total_pages)
        printf("This read is not finished. Continue with: %s read %llu %llu\n",
               g_invocation, (unsigned long long)snapshot,
               (unsigned long long)(part + 1u));
    else if (snapshot == 0)
        printf("End of this read: you have read everything (the store is "
               "empty).\n");
    else
        printf("End of this read: you have read everything through entry "
               "%llu.\n", (unsigned long long)(snapshot - 1u));
    ret = 0;

done:
    close_summary_reader(&reader);
    close_quietly(fd);
    return ret;
}

static int command_pending(void)
{
    int fd = -1;
    if (open_journal(O_RDONLY, &fd) != 0)
        return 1;
    int ret = print_pending(fd);
    close_quietly(fd);
    return ret;
}

static int command_fold(int argc, char **argv)
{
    int fd = -1, sfd = -1, created = 0, ret = 1;
    uint64_t lo = 0, hi = 0, total = 0, settled = 0, here = 0;
    char text[JOIN_BUF_BYTES], header[64];
    size_t text_len = 0;
    DueInfo due;

    if (argc == 2 || (argc == 3 && strcmp(argv[2], "due") == 0))
        return command_pending();
    if (argc < 4)
        return err(1, "Usage: %s fold <lo-hi> <one-line summary>, or %s fold "
                      "with no range to see what is owed.", g_prog, g_prog);
    if (parse_aligned_range(argv[2], &lo, &hi, 0) != 0 ||
        prepare_text_args(argc, argv, 3, text, sizeof(text), &text_len,
                          "summary", "filed") != 0 ||
        open_journal(O_RDONLY, &fd) != 0)
        return 1;

    uint64_t size = hi - lo;
    if (count_records(fd, JOURNAL_W, &total) != 0 ||
        compute_due(total, &due) != 0) {
        err(1, "I could not work out what fold is owed, so nothing was filed. "
               "Check the store files and try again.");
        goto done;
    }
    if (summary_file_count(size, &settled) != 0) {
        err(1, "I could not inspect the summaries for that range, so nothing "
               "was filed. Check the store files and try again.");
        goto done;
    }
    if (lo / size < settled) {
        printf("Entries %llu-%llu are already filed. Moving on.\n",
               (unsigned long long)lo, (unsigned long long)hi);
        if (due.has)
            print_due_task_or_hint(fd, &due);
        ret = 0;
        goto done;
    }
    if (!due.has) {
        err(1, "No fold is owed right now, so %llu-%llu cannot be filed yet. "
               "Run %s pending before filing a fold.",
            (unsigned long long)lo, (unsigned long long)hi, g_prog);
        goto done;
    }
    if (lo != due.lo || hi != due.hi) {
        err(1, "That fold is out of order. The next owed range is %llu-%llu; "
               "file that one first.",
            (unsigned long long)due.lo, (unsigned long long)due.hi);
        goto done;
    }

    int hn = snprintf(header, sizeof(header), "%llu-%llu ",
                      (unsigned long long)lo, (unsigned long long)hi);
    if (hn < 0 || (size_t)hn >= sizeof(header)) {
        err(1, "That range is written too long to file safely. Copy the next "
               "owed range from the pending command.");
        goto done;
    }
    if (check_record_limit(SUMMARY_W, (size_t)hn, text_len, "summary") != 0)
        goto done;
    if (open_summary_level(size, O_RDWR | O_CREAT, &sfd, &created) != 0) {
        err(1, "The summary file for that range could not be opened, so "
               "nothing was filed. Check the store files and try again.");
        goto done;
    }
    if (repair_torn_tail(sfd, SUMMARY_W) != 0 ||
        count_records(sfd, SUMMARY_W, &here) != 0) {
        err(1, "The summary file for that range could not be prepared safely, "
               "so nothing was filed.");
        goto done;
    }
    if (here != lo / size) {
        err(1, "The summaries are not in the state this fold expects. Run %s "
               "pending and file the range it names.", g_prog);
        goto done;
    }
    if (format_and_store_record(sfd, SUMMARY_W, here, header, text,
                                text_len, 1) != 0) {
        err(1, "The summary could not be written durably, so it was not filed. "
               "Check the store files and try again.");
        goto done;
    }
    close_quietly(sfd);
    sfd = -1;
    if (created && fsync_store_dir() != 0) {
        err(1, "The summary was filed but its new file could not be made "
               "durable. Check the filesystem.");
        goto done;
    }

    printf("Filed the summary for entries %llu-%llu.\n",
           (unsigned long long)lo, (unsigned long long)hi);
    if (compute_due(total, &due) == 0 && due.has)
        print_due_task_or_hint(fd, &due);
    ret = 0;

done:
    close_quietly(sfd);
    close_quietly(fd);
    return ret;
}

static int command_open(int argc, char **argv)
{
    uint64_t lo = 0, hi = 0, total = 0;
    int fd = -1, ret = 1;
    SummaryReader reader = { 0, -1, 0 };

    if (argc != 3)
        return err(1, "Usage: %s open <lo-hi>", g_prog);
    if (parse_aligned_range(argv[2], &lo, &hi, 1) != 0 ||
        open_journal(O_RDONLY, &fd) != 0)
        return 1;
    if (count_records(fd, JOURNAL_W, &total) != 0) {
        err(1, "I could not count the journal entries, so this range cannot "
               "be opened.");
        goto done;
    }
    if (hi > total) {
        err(1, "Range %llu-%llu reaches past the %llu entries in the journal. "
               "Open a range inside those entries.",
            (unsigned long long)lo, (unsigned long long)hi,
            (unsigned long long)total);
        goto done;
    }

    uint64_t child = (hi - lo) / 2u;
    printf("Entries %llu-%llu, opened one level:\n",
           (unsigned long long)lo, (unsigned long long)hi);
    for (uint64_t c = 0; c < 2; c++) {
        uint64_t clo = lo + c * child, chi = clo + child;
        unsigned char record[RECORD_BUF_BYTES];
        if (child == 1) {
            size_t len = 0;
            if (fetch_journal_line(fd, clo, record, &len) != FETCH_OK) {
                err(1, "A single entry inside that range could not be read. "
                       "Check the journal file and try again.");
                goto done;
            }
            print_bytes(record, len);
            putchar('\n');
        } else {
            size_t off = 0, len = 0;
            int status = fetch_summary(&reader, clo, child, record, &off, &len);
            if (status == FETCH_MISSING) {
                printf("[%llu-%llu] not folded yet\n",
                       (unsigned long long)clo, (unsigned long long)chi);
            } else if (status == FETCH_BAD) {
                ret = report_bad_summary(clo, chi);
                goto done;
            } else if (status != FETCH_OK) {
                err(1, "A child summary inside that range could not be read. "
                       "Check the summary files and try again.");
                goto done;
            } else {
                printf("[%llu-%llu] ", (unsigned long long)clo,
                       (unsigned long long)chi);
                print_bytes(record + off, len);
                putchar('\n');
            }
        }
    }
    ret = 0;

done:
    close_summary_reader(&reader);
    close_quietly(fd);
    return ret;
}

static int literal_contains(const unsigned char *line, size_t len,
                            const unsigned char *pattern, size_t plen)
{
    if (plen == 0)
        return 1;
    if (plen > len)
        return 0;
    for (size_t i = 0; i + plen <= len; i++) {
        size_t j = 0;
        while (j < plen && ascii_fold(line[i + j]) == ascii_fold(pattern[j]))
            j++;
        if (j == plen)
            return 1;
    }
    return 0;
}

static int glob_matches(const unsigned char *line, size_t len,
                        const unsigned char *pattern, size_t plen)
{
    size_t si = 0, pi = 0, star = SIZE_MAX, matched = 0;
    while (si < len) {
        if (pi < plen &&
            (pattern[pi] == '?' ||
             ascii_fold(line[si]) == ascii_fold(pattern[pi]))) {
            si++;
            pi++;
        } else if (pi < plen && pattern[pi] == '*') {
            star = pi++;
            matched = si;
        } else if (star != SIZE_MAX) {
            pi = star + 1u;
            si = ++matched;
        } else {
            return 0;
        }
    }
    while (pi < plen && pattern[pi] == '*')
        pi++;
    return pi == plen;
}

static int command_search(int argc, char **argv, const Config *cfg)
{
    char pattern[JOIN_BUF_BYTES];
    size_t plen = 0;
    int blank = 0, has_nl = 0, fd = -1, ret = 1;
    uint64_t total = 0, matches = 0;

    collect_args(argc, argv, 2, pattern, sizeof(pattern), &plen,
                 &blank, NULL, &has_nl);
    if (argc < 3 || blank)
        return err(1, "Search needs some text to look for. Give a plain word "
                      "or phrase, or a glob with * and ?.");
    if (plen >= sizeof(pattern))
        return err(1, "That search pattern is too long to use safely. Shorten "
                      "it and search again.");
    if (has_nl)
        return err(1, "Search text must fit on one line. Remove the line break "
                      "and search again.");
    int glob_mode = memchr(pattern, '*', plen) != NULL ||
                    memchr(pattern, '?', plen) != NULL;

    if (open_journal(O_RDONLY, &fd) != 0)
        return 1;
    if (count_records(fd, JOURNAL_W, &total) != 0) {
        err(1, "I could not count the journal entries, so the search did not "
               "run.");
        goto done;
    }

    uint64_t cap = cfg->v[CFG_SEARCH_CAP];
    const unsigned char *pat = (const unsigned char *)pattern;
    for (uint64_t start = 0; start < total; ) {
        uint64_t batch = total - start;
        if (batch > SEARCH_BATCH_RECORDS)
            batch = SEARCH_BATCH_RECORDS;
        if (fetch_record(fd, JOURNAL_W, start, batch, g_search_batch) != 1) {
            err(1, "An entry could not be read during the search. Check the "
                   "journal file and try again.");
            goto done;
        }
        for (uint64_t b = 0; b < batch; b++) {
            const unsigned char *rec = g_search_batch + b * JOURNAL_W;
            size_t len = trimmed_len(rec, JOURNAL_W);
            int hit = glob_mode ? glob_matches(rec, len, pat, plen)
                                : literal_contains(rec, len, pat, plen);
            if (hit) {
                SearchHit *dest = &g_search_hits[matches % cap];
                dest->len = (uint32_t)len;
                memcpy(dest->line, rec, len);
                dest->line[len] = '\0';
                matches++;
            }
        }
        start += batch;
    }

    if (matches == 0) {
        printf("No journal entries match that pattern.\n");
        if (glob_mode)
            printf("Hint: globs match whole journal lines, including the "
                   "leading entry number and date, so try adding * at the "
                   "start.\n");
        ret = 0;
        goto done;
    }
    uint64_t shown = matches < cap ? matches : cap;
    if (matches > shown)
        printf("Newest %llu of %llu matches; narrow your pattern.\n",
               (unsigned long long)shown, (unsigned long long)matches);
    else if (matches == 1)
        printf("Found 1 matching entry.\n");
    else
        printf("Found %llu matching entries.\n", (unsigned long long)matches);

    for (uint64_t seq = matches - shown; seq < matches; seq++) {
        const SearchHit *hit = &g_search_hits[seq % cap];
        print_bytes(hit->line, hit->len);
        putchar('\n');
    }
    ret = 0;

done:
    close_quietly(fd);
    return ret;
}

static int command_drop(int argc, char **argv)
{
    uint64_t lo = 0, hi = 0, total = 0;
    int fd = -1, dropped_any = 0, ret = 1;

    if (argc != 3)
        return err(1, "Usage: %s drop <lo-hi>", g_prog);
    if (parse_aligned_range(argv[2], &lo, &hi, 0) != 0 ||
        open_journal(O_RDONLY, &fd) != 0)
        return 1;
    if (count_records(fd, JOURNAL_W, &total) != 0) {
        err(1, "I could not count the journal entries, so nothing was "
               "discarded.");
        goto done;
    }
    if (hi > total) {
        err(1, "Range %llu-%llu reaches past the %llu entries in the journal, "
               "so there is no filed summary there to discard.",
            (unsigned long long)lo, (unsigned long long)hi,
            (unsigned long long)total);
        goto done;
    }

    for (uint64_t level_size = hi - lo; ; level_size <<= 1) {
        int sfd = -1;
        uint64_t count = 0;
        int status = open_summary_level(level_size, O_RDWR, &sfd, NULL);
        if (status == 0) {
            if (count_records(sfd, SUMMARY_W, &count) != 0) {
                close_quietly(sfd);
                err(1, "A summary file could not be inspected, so the discard "
                       "stopped partway. Check the summary files before "
                       "relying on this store.");
                goto done;
            }
            uint64_t ancestor_k = lo / level_size;
            if (ancestor_k < count) {
                if (truncate_at(sfd, ancestor_k * SUMMARY_W) != 0) {
                    close_quietly(sfd);
                    err(1, "A summary file could not be shortened, so the "
                           "discard stopped partway. Check the summary files "
                           "before relying on this store.");
                    goto done;
                }
                dropped_any = 1;
                printf("Discarded filed summaries of block size %llu starting "
                       "at entry %llu.\n",
                       (unsigned long long)level_size,
                       (unsigned long long)(ancestor_k * level_size));
            }
            close_quietly(sfd);
        } else if (status != 1) {
            err(1, "A summary file could not be inspected, so the discard "
                   "stopped partway. Check the summary files before relying "
                   "on this store.");
            goto done;
        }
        if (level_size > total / 2u)
            break;
    }

    if (!dropped_any) {
        err(1, "Nothing is filed for entries %llu-%llu, so there was nothing "
               "to discard.", (unsigned long long)lo, (unsigned long long)hi);
        goto done;
    }
    printf("The journal was not touched; folding will rebuild what was "
           "discarded.\n");
    DueInfo due;
    if (compute_due(total, &due) == 0 && due.has)
        print_due_task_or_hint(fd, &due);
    ret = 0;

done:
    close_quietly(fd);
    return ret;
}

static int config_line_key_index(const char *line, size_t len)
{
    trim_span(&line, &len);
    size_t klen = 0;
    while (klen < len && line[klen] != '=' &&
           line[klen] != ' ' && line[klen] != '\t')
        klen++;
    return config_key_index(line, klen);
}

static int command_set(int argc, char **argv)
{
    char path[STORE_PATH_BYTES], temp_path[STORE_PATH_BYTES];
    char line[CONFIG_LINE_BYTES];
    uint64_t value = 0;

    if (argc != 4)
        return err(1, "Usage: %s set <name> <value>", g_prog);
    const char *key = argv[2];
    int index = config_key_index(key, strlen(key));
    if (index < 0)
        return err(1, "I do not know a setting named %s. The settings are "
                      "budget, page_lines, page_bytes, and search_cap.", key);
    if (parse_u64(argv[3], &value) != 0 || !config_value_ok(index, value))
        return err(1, "That value cannot be used for setting %s. Give a plain "
                      "number in the allowed range and try again.", key);
    if (build_store_path(path, sizeof(path), PATH_CONFIG, 0) != 0 ||
        build_store_path(temp_path, sizeof(temp_path), PATH_CONFIG_TMP, 0) != 0)
        return 1;

    FILE *in = fopen(path, "r");
    if (in == NULL && errno != ENOENT)
        return err(1, "I could not open the settings file for reading. Check "
                      "that file and try again.");
    FILE *out = fopen(temp_path, "w");
    if (out == NULL) {
        if (in != NULL)
            fclose(in);
        return err(1, "I could not open a temporary settings file for writing, "
                      "so nothing was changed. Check the store directory "
                      "permissions.");
    }

    int found = 0, ok = 1;
    if (in != NULL) {
        while (fgets(line, sizeof(line), in) != NULL) {
            size_t len = strlen(line);
            if (len > 0 && line[len - 1] != '\n' && !feof(in)) {
                err(1, "The settings file is too large for me to rewrite "
                       "safely. Shorten it by hand and try again.");
                ok = 0;
                break;
            }
            if (config_line_key_index(line, len) == index) {
                if (!found) {
                    ok = fprintf(out, "%s=%llu\n", key,
                                 (unsigned long long)value) >= 0;
                    found = 1;
                    if (!ok)
                        break;
                }
            } else if ((len > 0 && fwrite(line, 1, len, out) != len) ||
                       ((len == 0 || line[len - 1] != '\n') &&
                        fputc('\n', out) == EOF)) {
                ok = 0;
                break;
            }
        }
        if (ok && ferror(in)) {
            err(1, "I could not read the whole settings file, so nothing was "
                   "changed.");
            ok = 0;
        }
        fclose(in);
    }
    if (ok && !found &&
        fprintf(out, "%s=%llu\n", key, (unsigned long long)value) < 0)
        ok = 0;
    if (ok && (fflush(out) != 0 || fsync_retry(fileno(out)) != 0))
        ok = 0;
    if (fclose(out) != 0)
        ok = 0;
    if (!ok) {
        (void)unlink(temp_path);
        return err(1, "A temporary settings file could not be written durably, "
                      "so nothing was changed.");
    }
    if (rename(temp_path, path) != 0) {
        (void)unlink(temp_path);
        return err(1, "The new settings could not replace the old file, so "
                      "nothing was changed. Check the store directory "
                      "permissions.");
    }
    if (fsync_store_dir() != 0)
        return err(1, "The settings were replaced but the directory could not "
                      "be synced, so the change may not be durable. Check the "
                      "filesystem.");
    printf("Setting %s is now %llu.\n", key, (unsigned long long)value);
    return 0;
}

static void print_help(void)
{
    printf("%s - a plain-file notebook for an agent\n\n"
           "Store location: $LOG2_STORE, or ~/.log2 when that is unset.\n"
           "Only init creates the store directory.\n\n"
           "Commands:\n"
           "  %s init [store-directory]\n"
           "  %s note [--date YYYY-MM-DD] <text>\n"
           "  %s import <file-with-YYYY-MM-DD-lines>\n"
           "  %s read [<snapshot-count> <part-number>]\n"
           "  %s pending\n"
           "  %s fold <lo-hi> <one-line summary>\n"
           "  %s open <lo-hi>\n"
           "  %s search <pattern>\n"
           "  %s drop <lo-hi>\n"
           "  %s set <name> <value>\n\n"
           "Ranges such as 0-2 are half-open: entry 0 is included and entry "
           "2 is one past the last.\n"
           "Search patterns are literal text, matched without regard to "
           "ASCII letter case.\n"
           "A pattern containing * or ? is instead matched against whole "
           "journal lines:\n"
           "* matches any run of bytes and ? matches exactly one byte. "
           "There are no other\n"
           "special marks and no way to quote them. Search looks in the "
           "journal only.\n",
           g_prog, g_prog, g_prog, g_prog, g_prog, g_prog,
           g_prog, g_prog, g_prog, g_prog, g_prog);
}

static int run_command(int argc, char **argv)
{
    static const char *const names[] = {
        "init", "note", "import", "read", "pending",
        "fold", "open", "search", "drop", "set"
    };
    enum {
        C_INIT, C_NOTE, C_IMPORT, C_READ, C_PENDING,
        C_FOLD, C_OPEN, C_SEARCH, C_DROP, C_SET, C_COUNT
    };

    set_program_names(argc > 0 ? argv[0] : NULL);
    g_store_arg = NULL;

    if (argc < 2 || strcmp(argv[1], "help") == 0 ||
        strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0) {
        print_help();
        return 0;
    }

    int cmd = -1;
    for (int i = 0; i < C_COUNT; i++) {
        if (strcmp(argv[1], names[i]) == 0) {
            cmd = i;
            break;
        }
    }
    if (cmd < 0)
        return err(1, "I do not know a command named %s. Run %s help to see "
                      "the available commands.", argv[1], g_prog);
    if (cmd == C_INIT) {
        int ret = command_init(argc, argv);
        g_store_arg = NULL;
        return ret;
    }

    char dir_path[STORE_PATH_BYTES];
    struct stat st;
    if (build_store_path(dir_path, sizeof(dir_path), PATH_DIR, 0) != 0)
        return 1;
    if (stat(dir_path, &st) != 0 || !S_ISDIR(st.st_mode))
        return err(1, "There is no store directory at %s. I will not create "
                      "one by accident. Run %s init %s if that is really "
                      "where the store belongs.", dir_path, g_prog, dir_path);

    int exclusive = cmd == C_NOTE || cmd == C_IMPORT || cmd == C_DROP ||
                    cmd == C_SET || (cmd == C_FOLD && argc > 2 &&
                                     !(argc == 3 && strcmp(argv[2], "due") == 0));
    int lock_fd = -1;
    if (open_lock(exclusive, &lock_fd) != 0)
        return 1;

    Config cfg;
    if (cmd != C_SET && load_config(&cfg) != 0) {
        close_quietly(lock_fd);
        return 1;
    }

    int ret = 1;
    switch (cmd) {
    case C_NOTE:    ret = command_note(argc, argv); break;
    case C_IMPORT:  ret = command_import(argc, argv); break;
    case C_READ:    ret = command_read(argc, argv, &cfg); break;
    case C_PENDING: ret = command_pending(); break;
    case C_FOLD:    ret = command_fold(argc, argv); break;
    case C_OPEN:    ret = command_open(argc, argv); break;
    case C_SEARCH:  ret = command_search(argc, argv, &cfg); break;
    case C_DROP:    ret = command_drop(argc, argv); break;
    case C_SET:     ret = command_set(argc, argv); break;
    default: break;
    }
    close_quietly(lock_fd);
    return ret;
}

int main(int argc, char **argv)
{
    (void)setlocale(LC_ALL, "C");
    return run_command(argc, argv);
}
