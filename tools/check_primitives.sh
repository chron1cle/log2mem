#!/bin/sh
# Verify that positional reads, positional writes, and truncation in
# log2.c occur only inside the four primitive functions.
set -eu

src=${1:-log2.c}

awk '
BEGIN { bad = 0; cur = "" }
/^static int (format_and_store_record|fetch_record|count_records|truncate_at)\(/ {
    cur = $3
    sub(/\(.*/, "", cur)
    seen[cur] = 1
}
{
    if (index($0, "pread(") && cur != "fetch_record") {
        printf "%s:%d: positional read outside fetch_record\n", FILENAME, FNR
        bad = 1
    }
    if (index($0, "pwrite(") && cur != "format_and_store_record") {
        printf "%s:%d: positional write outside format_and_store_record\n", FILENAME, FNR
        bad = 1
    }
    if (index($0, "ftruncate(") && cur != "truncate_at") {
        printf "%s:%d: truncation outside truncate_at\n", FILENAME, FNR
        bad = 1
    }
    if (cur != "" && $0 == "}") {
        cur = ""
    }
}
END {
    if (!seen["format_and_store_record"] || !seen["fetch_record"] ||
        !seen["count_records"] || !seen["truncate_at"]) {
        print "one of the four primitive functions is missing"
        bad = 1
    }
    exit bad
}
' "$src"
