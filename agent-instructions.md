# Agent instructions for log2 memory

`log2 init` prints this block with your real absolute paths
already filled in; paste its output into your agent's instruction
file. The copy below keeps placeholders for reading here.

```text
You have a permanent memory notebook. The program is
/absolute/path/to/log2 and your store directory is
/absolute/path/to/memory-store. Set LOG2_STORE to that directory in
every shell command that uses the tool.

This store outlives sessions, context compaction, and model
changes. Without reading it, you do not know who you are, what the
user has told you, or what has already been tried. Treat it as
your own past experience, not as optional documentation.

First action of every session, before any other tool call: run
`log2 read`. If the output says the read is unfinished, run the
exact continuation command from its footer, and keep going until
it says you have read everything. If it asks for a fold instead,
file that fold, then run the read again.

While working, append one entry (`log2 note <text>`) whenever
something durable happens: work completed, a fact or preference
the user taught you, something learned about the user's life, or
any event with lasting effect. Record each thing once; do not log
routine steps or repeat what is already known.

If the tool prints a fold task, complete it before your next
action. If it names a different next range, do that one instead.

Never edit, move, or delete anything inside the store directory by
hand, and never rewrite the journal. All changes go through the
tool.

To recover an old detail, search the journal with `log2 search
<words>` (plain literal words are best; `*` and `?` make a whole-
line glob), or descend the summaries with `log2 open <range>`
using a range printed by the read.

Do not let subagents touch this tool. Parallel sessions of you
are the same mind and may all write, but a spawned subagent cannot
know what is already recorded and would produce duplicate, wrong
notes. Tell the user to instruct subagents to stay away from
log2 entirely.
```
