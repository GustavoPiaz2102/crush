# crush 0.2.0 — a shell you'll fall for <3

*crush — C-based · Userland Shell. Make love, not war: it's a
crush `<3`, not crushing.*

0.2.0 is the POSIX release. crush was already a friendly
interactive shell — ghost autosuggestions, syntax highlighting,
a coloured `ls` with icons, real job control, and a configurator
you'll actually enjoy. What it could not do was run your scripts.
Now it can: crush speaks POSIX `sh`, so the `#!/bin/sh` scripts
you already have just run, and the interactive layer you fell for
is still exactly where you left it.

No new dependencies. Still one C11 binary, libc and libm only,
no readline. Still zero warnings under `-Wall -Wextra` with both
gcc and clang, and the whole suite — 463 golden tests plus 162
PTY tests — passes clean under AddressSanitizer and UBSan, leak
detection on.

## What's new

### Phase 1 — expansion: substitution, arithmetic, parameters

- **Command substitution** `$(...)` and backticks, nested as deep
  as you like, with trailing newlines stripped, quoted forms
  keeping their newlines, and the substitution's exit status
  reaching the assignment it sits in.
- **Arithmetic expansion** `$((...))` with the usual C-like
  operators: precedence, parentheses, comparison, shifts,
  bitwise, ternary, octal and hex constants, bare variable names
  (`$((count + 1))`), and assignment operators. Division by zero
  is a calm error, not a crash — the shell survives it.
- **The full POSIX parameter-expansion set**: `${VAR:-default}`,
  `${VAR:=default}`, `${VAR:?message}`, `${VAR:+alt}` and their
  bare `-`/`=`/`?`/`+` forms (which treat empty as set),
  `${#VAR}` for length, and `${VAR#pat}`/`${VAR##pat}`/
  `${VAR%pat}`/`${VAR%%pat}` for stripping shortest and longest
  matching prefixes and suffixes. Positional parameters beyond 9
  work with braces (`${10}`), `set --` replaces them, `$*` joins
  with the first IFS character, and quoted `"$@"` keeps its words.
- Special parameters `$?`, `$$`, `$!`, `$0`..`$n`, `$#`, `$@`,
  `$*`, `$-` and `$LINENO`, alongside tilde expansion and
  globbing as before.

### Phase 2 — the language: control flow, functions, here-docs

- **`if`/`elif`/`else`/`fi`**, **`for`** (over a word list or
  over `"$@"`), **`while`** and **`until`**, **`case`** with glob
  and alternation patterns, **`!`** negation, **`{ ...; }`**
  groups in the current shell, and **`( ... )`** subshells that
  isolate variables and cwd. Reserved words are only special in
  command position: `echo if` still prints `if`.
- **Functions**: `name() { ...; }`, positional parameters,
  `return [n]`, recursion, definition redirections applied on
  every call, and `local` variables that shadow and restore.
  A function overrides a builtin of the same name; `command`
  bypasses it. `unset -f` removes one, `type` reports one.
- **`break` and `continue`**, with an optional count
  (`break 2` leaves both loops) — and a `break` inside a function
  cannot break the caller's loop.
- **Here-documents**: `<<EOF` with expansion, `<<'EOF'` literal,
  `<<-EOF` stripping leading tabs, several on one line in order,
  inside functions (seeing call-time values), loops (re-expanding
  each iteration), command substitution, and feeding
  `while read` loops.
- Compound commands compose: they pipe, redirect, run in the
  background, and sit inside `if` conditions like any command.
  Syntax errors name the construct and carry status 2;
  unterminated constructs say what was expected.

### Phase 3 — the shell itself: traps, options, builtins, variables

- **`trap`**: `trap 'cmd' EXIT`, signal traps that run at the
  next command boundary, ignored traps that stay ignored in
  subshells, `trap` to list, `trap - SIG` to reset. `trap ...
  CHLD` runs in addition to the job reaper, never instead of it,
  and a trapped signal interrupts `wait` with status
  128 + signal, leaving the job in the table to wait for again.
  An `EXIT` trap set inside a subshell, command substitution,
  pipeline stage or background job runs when that context ends —
  and only then.
- **`set` options**, POSIX-style: `-e` (errexit, sparing tested
  failures, composing with pipefail and functions), `-u`
  (nounset; defaults and set-but-empty still fine), `-x`
  (xtrace to stderr, stdout stays clean), `-a` (allexport),
  `-f` (noglob), `-C` (noclobber, `>|` overrides), `-n`
  (noexec: read and parse, do not run), `-v` (verbose), `-b`,
  `-h`, `-m`, and `-o name` / `+o name` long forms with
  `set -o` listing every option and its state. `$-` reflects
  them. Options also work on the command line: `crush -eu script`,
  `crush -o pipefail -c '...'`, `crush -s` for stdin with
  arguments, `+x`-style clusters to turn one off.
- **The POSIX builtins**: `return`, `break`, `continue`,
  `local`, `trap`, `eval`, `exec` (including `exec` with only
  redirections rewiring the shell, and a failed `exec` exiting
  instead of falling through), `shift`, `getopts` (including
  silent mode and its `OPTARG`/`OPTIND` contract), `read`
  (`-r`, `-p`, IFS handling, EOF-without-newline semantics),
  `readonly`, `command` (including `command -v`), `test`/`[`,
  `umask`, `hash`, `ulimit` and `times`.
- **A real variable table** (see Upgrade notes): exported and
  unexported variables are different things now, `readonly` is
  enforced, and `set -a` exports assignments as they happen.
- **Dynamic redirections**: a target that needs expansion is
  classified after it expands — `x=2; echo hi >&$x` dups onto
  stderr, `x=log; cmd >&$x` sends both streams to the file,
  `>&-` closes, `<>` opens read-write, and a non-numeric `2>&$x`
  is an ambiguous redirect, reported as such.
- **The interactive layer learned the new language**:
  highlighting knows keywords in command position, `$(...)`,
  `$((...))`, nested `${...}` and here-doc delimiters;
  completion offers keywords with syntax reminders, `trap`
  signal names, `set` options, `local` variable names and bare
  names inside `$((...))` — and offers nothing where a name,
  number or pattern belongs, rather than misleading file names.
  `help` lists the new builtins and language in two lines.

## Intentional deviations

crush is POSIX `sh` with an accent. These are deliberate, and
documented wherever they bite:

- **No word splitting after expansion by default.** This is the
  one real divergence from POSIX: `X="a b"` then
  `printf '[%s]\n' $X` prints one bracketed word, because one raw
  word yielding one word is how crush has always behaved and
  existing crush scripts rely on it. Scripts that need POSIX
  field splitting opt in with **`set -o wordsplit`** (and back
  out with `set +o wordsplit`). Quoted `"$@"` always keeps its
  words either way. If a POSIX script behaves oddly in crush,
  this is the first place to look — quote `"$@"`, expect `$var`
  to stay one word, or opt in.
- **Accepted bashisms**, because real scripts use them and
  refusing them helps nobody: `local` (the widespread
  `dash`/`busybox` extension; dynamically scoped, so a function
  called from the defining function sees the local value), the
  `function` keyword, here-strings `<<<`, the `case`
  terminators `;&` (fall through) and `;;&` (retest the remaining
  patterns), pattern substitution `${var/pat/rep}` (with `//`,
  `/#` and `/%` forms), substrings `${var:offset:length}`,
  case modification `${var^^}`/`${var,}`, arithmetic `++`/`--`,
  and `pipefail` (`set -o pipefail`, or crush's older
  `set pipefail on|off` spelling, which keeps working alongside
  `set trace on|off`).

## Remaining limitations

Deliberate scope decisions, not oversights — crush speaks POSIX
`sh`, not bash:

- No **arrays**, no **`[[ ]]`**, no **process substitution**
  `<(...)`, no **brace expansion** `{a,b}.txt`, and no `select`.
  `**` is a plain glob, not recursive. Use `case`, `[ ]` and
  loops instead; the backlog is public and prioritised in
  [ROADMAP.md](ROADMAP.md) and [IDEAS.md](IDEAS.md).
- Smaller known gaps from this cycle: here-doc bodies are not
  syntax-highlighted yet (the delimiter is), the continuation
  prompt does not name the open construct, and nested `case`
  pattern tracking in highlighting is single-level. All recorded
  in [POSIX.md](POSIX.md).

## Upgrade notes

Three behaviours changed because POSIX requires it. If a script
or `startup.crush` relied on the old behaviour, these are the
places it will notice:

- **Unexported variables no longer leak to children.** Variables
  used to live directly in the process environment, so `x=1`
  alone put `x` in every child's environment. Now there is a
  variable table with an exported flag, as POSIX requires:
  `x=1` sets a shell variable, `export x` (or `export x=1`, or
  `set -a`) is what children see. If a child program suddenly
  misses a variable, export it.
- **Prefix assignments before special builtins and functions
  persist.** `X=after :` and `Y=kept some_function` now leave
  `X`/`Y` set in the shell afterwards, per POSIX. Before a
  regular builtin or an external command they remain temporary,
  as before.
- **Redirection targets no longer glob.** `echo hi > a*.txt`
  creates a file literally named `a*.txt`; the target is
  expanded (variables, substitution, tilde) but not
  pathname-expanded. Quote it or not, the name you write is the
  name you get.

Everything else about upgrading is boring, the way it should be:
`config.json` and `startup.crush` are unchanged, scripts and
`-c` still load no config and create nothing, and a bad config
still warns and falls back to defaults instead of stopping crush
from opening.

## Verification

Verified from scratch for this release (2026-12-26):

- `make clean && make CC=gcc` and `make CC=clang` — zero
  warnings under `-Wall -Wextra` with both compilers.
- `make test` — **463 golden + 162 PTY, all passing** (464
  entries in the golden runner, the last being the PTY suite).
- `make test-debug` — the same suite under AddressSanitizer +
  UBSan, leak detection on, no reports.
- `./crush --version` reports `crush 0.2.0`.

The full reference is [REFERENCE.md](REFERENCE.md); the design
brief and integrator checklist for this cycle are in
[POSIX.md](POSIX.md).

---

<p align="center">
  <i>crush — a shell you'll fall for &lt;3</i>
</p>
