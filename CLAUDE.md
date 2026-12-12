# CLAUDE.md

Rules for working in this repository.

Project notes (layout, state, build and test, pitfalls) are in @SESSION.md. Read it
at the start of a session, and update it when something in it changes or you learn
something the next session will need.

## Git: no write commands

Never run a Git command that writes. The user does all Git writes themselves.

This covers anything that changes the index, working tree, history, refs, stashes,
configuration or a remote, for example `add`, `commit`, `push`, `pull`, `fetch`,
`merge`, `rebase`, `reset`, `checkout`, `switch`, `restore`, `rm`, `mv`, `clean`,
`stash`, `tag` and `branch` (creating or deleting).

Read-only commands such as `status`, `diff`, `log` and `show` are fine.

## Temporary files go in `tmp/`

Put all temporary files, scratch work and test runs in `tmp/`, for example
`tmp/scratchpad/`. Do not use `/tmp` or the session scratchpad. Point `TMPDIR` at
`tmp/` when running tests that create temporary files. Keep `build/` as it is
unless asked.

**Why:** `/tmp` is on the small root disk (about 4 GB free). `tmp/` is a symlink to
a large volume.

## No core dumps

Test programs that crash on purpose or may crash must call
`prctl(PR_SET_DUMPABLE, 0)` first (`tests/test_sandbox.c` does). Do not run ad-hoc
programs that may crash, especially TSan or ASan builds, unless they disable
dumping the same way.

**Why:** core dumps are piped to `systemd-coredump` with no size limit
(`ulimit -c` is ignored) and land on the root disk, bypassing `tmp/`. One crashing
ThreadSanitizer test has filled `/` completely.

If the root disk fills up, check `pgrep -fa coredump` and write diagnostics to
`tmp/`.
