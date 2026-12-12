# log2

**Give your agent a memory that outlasts the session.**

Last week you ruled out a CSV importer. Today a new session starts, and your agent suggests it again. One line can save you both another round of debugging.

~~~sh
log2 note "Keep the old CSV importer. The new one drops leading zeros from ZIP codes."
~~~

`log2` is a local notebook for AI agents. At the start of the next session, the agent runs `log2 read` to pick up where it left off.

- **Keep startup small.** The agent folds older notes into summaries of 2, 4, 8 or more entries. `log2 read` gives recent work the most detail within the line budget you set.
- **Recover what a summary missed.** `log2 search` checks the original notes. `log2 open` lets the agent follow a summary back to its sources.
- **Switch models and keep your history.** The notebook lives in one directory of plain files. Any agent that can run the C executable can use it. No server or background process required.

Want the exact test output too? Save it with [cat2log](https://github.com/chron1cle/cat2log) and put its card address in the note. The next agent can check what happened to ZIP code `02139`.

[Build log2](#building-and-testing) · [Give it to your agent](#giving-it-to-your-agent) · [Commands](#commands)

## The shape of the store

A store directory holds:

| File | Meaning |
| --- | --- |
| `entries.dat` | The journal. The only source of truth. |
| `fold-<size>.dat` | Summary caches, one file per block size (2, 4, 8, ...). Disposable. |
| `settings.cfg` | Small `name=value` settings file. |
| `lock.dat` | File used for advisory locking between cooperating processes. |

### The journal

The journal is append-only. Each entry occupies a fixed 384-byte
slot: `#<id> <YYYY-MM-DD> <text>`, padded with spaces to 383 bytes
plus a newline. Entry `i` therefore starts at byte `i * 384`. There
is no index to keep in sync, and finding an entry is one
multiplication and one seek.

Entries are never edited, deleted, or reordered. If a write is
interrupted mid-entry, the torn tail is recognised (file size not a
multiple of the slot width) and truncated under the lock before the
next append, because a partial entry was never acknowledged and
would otherwise misalign everything after it.

All lengths are byte counts. An entry that does not fit is refused
with the byte count and the limit; remember that non-ASCII UTF-8
characters cost 2-4 bytes each. Entry and summary text must be
clean UTF-8 with no control bytes (a tab is fine), so a stored
escape sequence can never be replayed into a future terminal;
otherwise record bytes are stored and printed exactly as given —
the tool never decodes, normalises, or transliterates them.

### The fold tree

Adjacent entries can be compressed into a one-line summary, pairs of
summaries into a bigger summary, and so on: a binary tree whose
leaves are the journal. For each block size `s` in {2, 4, 8, ...}
there is a file `fold-s.dat`; slot `k` of that file summarises
entries `[k*s, (k+1)*s)` and lives at byte `k * 320` (summary slots
are 320 bytes). A block is only legal when its size is a power of
two and its start is aligned to its size; ranges such as `4-5` or
`5-6` would collide in the same slot and silently mislead, so they
are refused with a request to copy the range from the read output.

Slots are filled strictly in increasing order, so each summary file
is always a dense prefix: file size divided by 320 is exactly the
number of settled blocks at that level. "How much folding is left?"
is a handful of file stats, never a scan. The tree holds roughly as
many records as the journal (N/2 + N/4 + ...), each a little
narrower, so the cache costs at most about another journal's worth
of disk: expect roughly **2x total disk** for a fully folded store.

The tree is a cache. Delete every `fold-*.dat` file and nothing is
lost: folding rebuilds the identical tree from the journal alone
(the test suite proves the rendered read is unchanged).

### The bounded read

At session start the agent reads a view of its whole past that fits
a line budget (default 160 lines):

- If the journal has no more entries than the budget, everything
  prints verbatim and no summaries are needed.
- Otherwise the range is tiled with aligned power-of-two blocks:
  recent entries verbatim, ancient ranges as single summary lines.
  A block may stay whole when its size is at most `alpha` times its
  age (entries between its start and the present); otherwise it
  splits. Alpha is found by binary search (60 rounds of pure
  arithmetic, no data touched) for the smallest value whose tiling
  fits the budget. Because block sizes jump in powers of two, any
  leftover lines are spent splitting the most recent block larger
  than one entry, repeatedly, so detail concentrates near the
  present.

Output is paged under both a line cap and a byte cap. Every part
carries a header (`part k of n`) and a footer. The footer of every
unfinished part gives the exact next command, including a snapshot
count: `read <snapshot> <next-part>` renders every part as of the
same journal length, so an entry appended between parts cannot
shift a boundary and silently drop a line. The final part — even a
one-part read — ends with an explicit "you have read everything"
marker, because the contract is "keep reading until you see it".

If a needed summary has not been filed yet, the read prints no
hole: it names the missing range, emits the next fold task, and
exits non-zero. A blank or mismatched summary slot is corruption
and is reported loudly, naming the range and the `drop` command
that discards it.

### Lazy folding

Folding happens one block at a time, as a side effect of appending
and as a reminder at the end of every complete read (a small
journal still reads verbatim without waiting on the tree; the
reminder simply stops small stores from silently accumulating a
fold backlog). The next fold is always the
smallest unsettled block whose entries all exist, which guarantees
children are filed before parents. A fold task asks for one line of
at most 319-header bytes covering a stated range, keeping what has
lasting effect, dropping what has faded, and inventing nothing. The
material supplied is constant-size forever: the raw entries for
blocks up to 16, otherwise just the two child summaries. Filing is
validated: the range must be a legal aligned block and exactly the
next one owed, settled ranges are a harmless no-op, and out-of-order
requests are refused naming the correct next range.

### Two ways back

- **Search** is exact recall over the journal only (summaries are
  lossy, so they are never searched). There is deliberately **no
  regular-expression mode**: a pattern without `*` or `?` is a
  case-insensitive literal substring; a pattern containing `*`
  (any run of bytes) or `?` (exactly one byte) is a case-insensitive
  glob matched against the whole journal line (so a glob like
  `postgres*` matches nothing — the line starts with the entry
  number and date — and a zero-hit glob prints a reminder to add a
  leading `*`). No other marks are special, there is no escaping,
  and no pattern can fail to "compile". Letter folding is
  ASCII-only on raw bytes, so UTF-8 text still matches itself
  exactly. The journal streams past in large batches (2,048 records
  per positional read); only the newest `search_cap` matches
  (default 80) are
  kept, in a fixed ring buffer, with a "newest X of Y" report.
- **Descent** (`open`) splits one tree node into its two children,
  each shown as a summary or, at size 1, the raw entry. A child
  that is not folded yet is shown as such rather than as an error.
  With branching factor 2, reaching a leaf costs at most ~20 hops
  even at a million entries.

## Commands

The store directory comes from `$LOG2_STORE`, or `~/.log2` when that
is unset. Only `init` creates the directory; every other command
refuses with guidance when it is missing, so a typo in the variable
can never silently open a fresh, empty identity.

| Command | What it does |
| --- | --- |
| `log2 init [dir]` | Create the store directory and its files, and print the ready-to-paste agent instruction block with this installation's absolute binary and store paths. Re-running on an existing store leaves the journal untouched and prints the block again. |
| `log2 note [--date YYYY-MM-DD] <text>` | Append one entry dated today (local time), or --date to deliberately backfill an earlier event (it may precede the previous entry's date, unlike `import`, whose file must be chronological). Prints any fold that became owed. |
| `log2 import <file>` | Bootstrap from `YYYY-MM-DD <text>` lines. The whole file is validated first (clean UTF-8, real dates, non-decreasing, within budget): a bad line rejects the import before anything is saved. |
| `log2 read [<snapshot-count> <part-number>]` | Print the bounded read. With no arguments it snapshots the current journal and prints part 1; continuations (both numbers together, never just one) are printed in every footer. |
| `log2 pending` | Print the next fold task, or say none is owed. |
| `log2 fold <lo-hi> <text>` | File one summary line for exactly the next owed range. `log2 fold` alone is the same as `pending`. |
| `log2 open <lo-hi>` | Show the two children of one tree node. |
| `log2 search <pattern>` | Literal or glob search over the journal, newest matches first-class. |
| `log2 drop <lo-hi>` | Discard a bad summary and everything folded from it (itself plus ancestors), by truncating the affected summary files. The journal is untouched and folding rebuilds. |
| `log2 set <name> <value>` | Change a setting; works even when the current settings file is broken, so it can repair it. |
| `log2 help` | Print a short usage summary. |

Ranges are written `lo-hi` with `hi` exclusive, exactly as printed
by `read`. Settings (`settings.cfg`, one `name=value` per line):

| Setting | Default | Allowed range |
| --- | --- | --- |
| `budget` | 160 | 8-2048 (read line budget) |
| `page_lines` | 48 | 1-500 (lines per printed part) |
| `page_bytes` | 12000 | 512-1000000 (bytes per printed part) |
| `search_cap` | 80 | 1-256 (search keeps newest this many) |

A bad setting is reported with its file and line number. Note the
read budget must be at least the minimum block count for your
journal size (for example, 511 entries need at least 9 blocks);
raise `budget` if `read` says it cannot plan a tiling.

## Guarantees

- The journal is append-only; no command rewrites or truncates it.
- Every write holds an exclusive advisory lock on `lock.dat`, and
  entry ids are assigned inside the lock, so concurrent sessions
  get unique, gapless ids. **The lock is advisory**: it coordinates
  processes that cooperate (like `log2` itself) and cannot stop a
  human or a rogue program from clobbering store files by hand —
  which is why the agent prompt forbids doing exactly that.
- `note` and `fold` sync before reporting success. `import` is one
  logical operation under the lock, so it syncs once before
  reporting instead of paying a flush per line (the lock is held
  throughout, so no cooperating reader sees a partial import).
  The store directory is synced after any new file appears, so
  acknowledged entries and file names are durable.
- A torn trailing record is truncated under the lock before the
  next append (`make test` simulates this byte-by-byte).
- Corruption is loud and recoverable: blank summary slots produce
  the exact `drop` command for the affected range, never a crash.
- No command runs on a timer, in a thread, or in a second process.

## Building and testing

Requirements: a C11 compiler and `make`, on Linux or macOS.
Windows is intentionally out of scope.

```sh
make            # builds ./log2 (release, -O2)
make test       # builds a sanitizer-instrumented test binary and runs the suite
make conversion # extra -Wconversion review pass
make STATIC=1   # Linux only: statically linked binary
```

Release flags pin `-std=c11` with the POSIX feature-test macro
defined before any header (without it, 64-bit positional-I/O results
can be silently truncated by implicit declarations, which the build
also treats as errors), plus `-D_FILE_OFFSET_BITS=64` so offsets
stay 64-bit on 32-bit hosts. The test build adds AddressSanitizer
and UndefinedBehaviorSanitizer. `make test` also re-verifies the
four-primitive rule (see the header comment in `log2.c`): positional
reads, writes, and truncation may only appear inside the four named
primitive functions, enforced by `tools/check_primitives.sh`.

The suite covers tiling coverage across thousands of random shapes,
byte-exact round-trips including entries at and over the budget,
cache-deletion rebuild identity, concurrent append storms, torn-tail
repair, fold ordering, subtree drops, blank-summary recovery,
paging across an interleaved append, search semantics (literal,
glob, ASCII-only folding, newest-K reporting), a 10,000-operation
random torture run, and a 10,000-append end-to-end run through the
built program — all under the sanitizers. A million-entry store
reads back in a small fraction of the 100 ms startup-plus-read
target: the bounded read touches only the blocks it prints.

## Giving it to your agent

`log2 init` prints this short prompt block (under 500 tokens) with
the real absolute paths filled in, ready to paste into your
agent's instruction file (`AGENTS.md`, `CLAUDE.md`, or equivalent) —
including when re-run on an existing store.
[`agent-instructions.md`](agent-instructions.md) holds the same
text with placeholder paths, for reading on GitHub. It makes
reading the notebook the mandatory first action of every session,
recording durable facts as they happen, doing requested folds
immediately, and it keeps manual hands and subagents out of the
store.

## Distribution notes

Source is the primary artifact; a compiled binary is a convenience.

- Linux release binaries are built statically (`make STATIC=1`) so
  they run on older glibc.
- macOS downloads may carry the quarantine attribute. Remove it with
  `xattr -d com.apple.quarantine ./log2` before first run (or build
  from source).
- Every release publishes `checksums.txt` (SHA-256). Verify with:

  ```sh
  sha256sum -c checksums.txt        # Linux
  shasum -a 256 -c checksums.txt    # macOS
  ```

## Implementation

This is an independent implementation of a known design idea. No code
or text was copied from any existing implementation; the design above
was followed from requirements, and all wording in the program,
documentation, and agent prompt was written for this release.

## License

MIT. See [LICENSE](LICENSE).
