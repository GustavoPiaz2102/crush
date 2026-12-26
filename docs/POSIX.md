# crush — POSIX language design brief <3

*crush — C-based · Userland Shell*

> **Status: implemented in 0.2.0.** This brief was the designer
> deliverable for the POSIX cycle (command substitution,
> arithmetic, functions, here-docs, `if`/`for`/`while`/`case`,
> `trap`, `set` options, parameter expansions). Highlighting
> and completion described here are implemented
> (`src/highlight.c`, `src/complete.c`, `src/listing.c`), the
> language core landed with them (`src/lexer.c`, `src/parser.c`,
> `src/posix.c`, `src/expand.c`, `src/exec.c`, `src/builtins.c`),
> and the integrator verified the checklist at the end against
> the built shell and the golden suite. What remains unchecked
> there is genuinely not done. User-facing documentation:
> [REFERENCE.md](REFERENCE.md), [../README.md](../README.md),
> [ROADMAP.md](ROADMAP.md).
>
> Since then, a conformance round against the yash test suite
> added an explicit **POSIX mode** (`set -o posix`, `--posix`,
> or invoking the binary as `sh`), described first below; the
> numbered sections after it remain the original design brief.

## POSIX mode

Plain crush already speaks the POSIX language, with two
deliberate accents: no field splitting after expansion, and
crush-only builtins (`z`, `help`, …) shadowing `$PATH`.
POSIX mode is the overlay that turns those accents off, for
scripts that expect a strict `sh`:

```sh
set -o posix        # in a running shell; set +o posix undoes it
crush --posix script.sh
crush -o posix -c '...'   # -o name works on the command line too
ln -s crush sh && ./sh script.sh   # invoked as sh (see below)
```

### What the overlay changes

Turning POSIX mode on saves the current `wordsplit`,
`pipefail` and `trace` settings, then forces:

| Option | In POSIX mode | Why |
|---|---|---|
| `wordsplit` | on | POSIX field splitting after unquoted expansion, on `$IFS` |
| `pipefail` | off | a pipeline's status is its last command's (POSIX has no pipefail) |
| `trace` | off | crush's fork/exec narration is not `sh` behaviour |

`set +o posix` restores the three saved settings, so
`set -o posix` … `set +o posix` is a clean round trip.
Explicit changes made while POSIX mode is on still win while
it lasts — `set -o posix; set -o pipefail` really does enable
pipefail — but they are discarded when the saved settings are
restored. `set -o` lists `posix` alongside every other option,
and `set +o` prints the same list in re-runnable form.

Two more behaviours switch with the overlay:

- **Bare `set`** lists all shell variables (quoted, one per
  line) followed by all function definitions, as POSIX
  requires. Outside POSIX mode it keeps the historical crush
  output: two lines, `trace on|off` and `pipefail on|off`.
- **Crush-only builtins stop shadowing `$PATH`.** In POSIX
  mode `history`, `reap`, `help`, `crush`, `trace`, `z`,
  `prevd`, `nextd`, `dirh`, `disown`, `abbr` and `local`
  resolve through `$PATH` like any external command — and
  fail with status 127 when nothing by that name is found.
  (`local` is the visible casualty: it is a `dash` extension,
  not POSIX, so strict mode drops it.) POSIX and special
  builtins are unaffected; `source` still works, as does `.`.

### `IFS`

`IFS` defaults to space, tab and newline. It drives field
splitting when `wordsplit` (or POSIX mode) is on, `read`'s
field splitting in every mode, and the join character of
`"$*"` (first character of `IFS`; empty `IFS` joins with
nothing and disables splitting; unset `IFS` splits on the
default whitespace). Outside POSIX mode, field splitting
stays off no matter what `IFS` holds — `$var` remains one
word until `set -o wordsplit`.

### Invoked as `sh`

When the basename of `argv[0]` is `sh` — a symlink or copy
named `sh`, or `-sh` for a login shell — crush starts in
POSIX mode and leaves its own personality at the door:

- No crush configuration at all: `config.json` and
  `startup.crush` are neither read nor created, there is no
  greeting, no crush history, and `config` is just a script
  name, not the configurator subcommand. The interactive
  prompt is `$PS1` (expanded), falling back to `$ ` (or `# `
  for root), instead of the crush prompt.
- Startup follows POSIX `sh` instead: a login shell
  (`-sh`, or `-l`/`--login` together with `sh`) reads
  `/etc/profile` then `$HOME/.profile`; an interactive shell
  then expands `$ENV` and reads that file. Missing or
  unreadable files are skipped silently. Non-interactive,
  non-login `sh` reads neither.
- `IFS` is not imported from the environment in `sh` mode;
  it starts at the default whitespace value.

By contrast, `crush --posix` and `set -o posix` only flip
the overlay in an otherwise normal crush: configuration and
startup still apply as usual (use `--no-config` to skip
them), and `-l`/`--login` on a shell invoked as `crush` does
not read any profile. `-i` forces interactive semantics
(e.g. an interactive shell survives a syntax error) even
when stdin is a pipe; `+i` forces them off.

### Conformance: the yash suite

POSIX mode was hardened against the external yash shell test
suite (not vendored into this repository; the regressions it
found live on as golden tests in `tests/run_tests.sh`).
Latest results:

- Non-signal test files: **1949 OK, 33 skipped**, and 1
  reported as an error only because a test marked
  expected-to-fail now passes.
- Signal test files, sampled: **180 passing, 0 failing** in
  each sampled file.
- crush's own suite: `make test` green (489 entries: 488
  golden tests plus the 162-test PTY suite), and clean under
  AddressSanitizer/UBSan.

That is conformance-tested, not certified: crush is still
not bash (no arrays, `[[ ]]`, `select`, process
substitution or brace expansion), and the known gaps in §5
below still apply.

## 1. Principles

1. **POSIX is the contract, crush is the accent.** Syntax,
   semantics and exit statuses follow POSIX `sh` so scripts
   people already have just run. The crush identity — warm,
   plain-spoken, a shell you'll fall for — lives in help text,
   completion descriptions, the greeting and the tagline, never
   inside an error a script might parse and never as a `<3`
   sprinkled on a failure. Errors are where trust is earned:
   specific, calm, and actionable.
2. **Highlighting describes, the parser judges.** The editor
   never marks a construct INVALID just because it is new,
   half-typed or structurally incomplete. A keyword is a
   keyword, a pattern is a pattern, an unterminated `$(` runs
   to the end of the word. Only genuinely unknown command
   names and bad redirections get the invalid style, as today.
3. **Completion teaches.** Menu descriptions double as a tiny
   syntax reminder (`for name in words; do ...; done`), so a
   user who half-remembers the grammar can Tab their way back.
   Where nothing sensible can be offered — a loop variable
   name, a `return` status, a case pattern — completion offers
   nothing rather than misleading file names.
4. **No word splitting stays the default.** It is a
   deliberate crush decision (see ROADMAP scope decisions)
   and POSIX support does not silently reverse it; scripts
   that need POSIX field splitting opt in with
   `set -o wordsplit` (per `include/posix.h`), or wholesale
   with POSIX mode (`set -o posix`, `--posix`, invoked as
   `sh` — see "POSIX mode" above). Documented
   loudly, because it is the one place a POSIX script can
   behave differently here: quote `"$@"`, expect `$var` to
   stay one word.

## 2. Syntax highlighting (implemented)

New class `HIGHLIGHT_KEYWORD`: **bold `color_cwd`** — structural
like OPERATOR (same theme colour) but heavier, so the skeleton
of a construct reads at a glance in every theme, and follows
the user's prompt colours instead of hard-coding a hue.
`NO_COLOR`/`TERM=dumb` disable it with everything else.

| Construct | Style | Notes |
|---|---|---|
| `if then elif else fi`, `for while until do done`, `case esac`, `function`, `{`, `}`, `!` in command position | KEYWORD | Argument position stays plain: `echo if` is not a keyword, exactly as POSIX reserves words only in command position |
| `in` after `for NAME` / `case WORD` | KEYWORD | Tracked by a shallow state machine in `highlight_line()` |
| Loop variable (`for f …`), `name()` / `function name` | ASSIGNMENT / COMMAND | A binding and a definition, never INVALID |
| Case patterns (`a\|b)`, `*)`) | plain | Globs, not commands; `;;`/`;;&` return to pattern position, `;&` to clause body |
| `return break continue local trap eval exec shift getopts read readonly command` | BUILTIN | Recognised in highlighting/completion even before the core registers them in `builtin_names`, so a half-landed core never flashes them INVALID; dedup makes registration seamless |
| `$(...)`, `` `...` ``, `$((...))` | VARIABLE | Balanced parentheses, quotes inside honoured; unterminated runs to end of word |
| `${A:-${B}}`, `${#VAR}` | VARIABLE | Nesting honoured (previously truncated at the first `}`) |
| `<<EOF` operator / delimiter | REDIRECTION / STRING | Delimiter styled so the eye pairs it with the body; the body itself gets no spans yet (see §5) |
| `<<<word` target | STRING | It is text, not a path |
| `(`, `)` subshell / pattern | OPERATOR | After `(` a command follows; after a pattern `)` the clause body does |

After an opener (`if`, `then`, `elif`, `else`, `while`,
`until`, `do`, `{`, `!`) the next word is again in command
position, so conditions and bodies highlight — and validate —
like any command. `exec cmd` treats `cmd` as a command word,
like `sudo`/`command`/`env` already did. Unknown future token
kinds fall through plain rather than guessing.

Deliberate shallowness, documented in the code: one `case`
level is tracked (a nested `case` inside a clause still
highlights its keywords, but pattern tracking may drift),
here-doc bodies are unstyled, and nothing is validated.

## 3. Completion (implemented)

New kind `COMPLETION_KEYWORD` (bold blue, ◆/# icon row in the
menu, appended to the enum so existing kind values are
unchanged). A reserved word beats a same-named `$PATH`
executable in dedup.

| Context | Offers |
|---|---|
| Command position (incl. after `if`/`then`/`do`/`{`/`!`/`exec`, inside `$(...)` and backticks) | Keywords with syntax-reminder descriptions, POSIX builtins, existing builtins/aliases/`$PATH` |
| `for NAME <Tab>` / `case WORD <Tab>` | `in` (and `do` for `for`) |
| `trap 'cmd' <Tab>` | Signal names (`EXIT INT TERM …`), no dash, unlike `kill` |
| `set <Tab>` | `-e +e -u +u -x +x -a +a -f +f -C +C -o +o --` plus crush's `pipefail`/`trace`, each described by effect |
| `set -o <Tab>` / `set +o <Tab>` | Option names (`errexit nounset xtrace pipefail allexport noglob noclobber notify hashall monitor noexec verbose wordsplit trace`; `posix` and `ignoreeof` are valid `set -o` names but are not offered yet — see §5) |
| `set pipefail <Tab>` | `on`/`off` (existing crush spelling, unchanged) |
| `local <Tab>` | Variable names, like `export`/`unset` |
| `$((COU<Tab>` | Bare variable names (arithmetic needs no `$`) |
| `${#HO<Tab>` | `${#HOME}` — length form, described as such |
| `for <Tab>`, `return <Tab>`, `break`/`continue`/`shift`/`getopts` args, `trap <Tab>` action, after `fi`/`done`/`esac`/`}` | Nothing — a name, number or pattern goes there; file names would mislead |
| `for f in <Tab>` | Files (the word list is often paths/globs) |

## 4. Error messages and help text (adopted, with variations)

Existing voice, kept: `crush: <where>: <what>` on stderr,
syntax errors carry a column and status 2, builtin errors
name the builtin. The POSIX additions should add three things
the current messages mostly lack: **what was expected**,
**where the construct opened**, and **one short hint** when a
common mistake has a known fix. No heart, no exclamation, no
"oops" — warmth here is clarity.

Templates (wording is the design; the core adopted the voice
and several messages verbatim — `return`/`break`/`trap`/
`getopts`, the unterminated-construct form — while syntax
errors keep the established `syntax error near unexpected
token 'fi' (column N)` shape and `set` reports
`unknown option 'errexitt'` without a did-you-mean. Statuses
are as designed. The `help` lines below landed as written):

```
crush: syntax error at column 14: expected 'then' after the if condition
crush: syntax error: unterminated 'if' opened at line 3: expected 'fi'
crush: syntax error: unterminated here-doc: expected delimiter 'EOF' on its own line
crush: syntax error at column 9: unexpected 'fi' (no matching 'if')
crush: return: only meaningful inside a function or sourced script
crush: break: no enclosing loop
crush: trap: 'FOO' is not a signal name (try EXIT, INT, TERM, ...)
crush: set: unknown option 'errexitt' (did you mean 'errexit'?)
crush: arithmetic: division by zero in '$((1 / 0))'
crush: arithmetic: expected a number or variable, got 'x +'
crush: ${name:?message}  ->  crush: name: message        (status 1, non-interactive shells exit)
crush: getopts: option requires an argument -- 'o'
```

Rules of thumb: quote the offending text; name the expected
token in the same quotes; for unterminated constructs always
give the opening line (the user is staring at the end of the
file, the mistake is at the start); did-you-mean only when a
single close candidate exists, mirroring command-not-found;
statuses stay POSIX (2 syntax, 127 not found, 1 runtime).

`help` gains two lines in the same terse style, and the
builtin list grows automatically from `builtin_names`:

```
language: if/for/while/case  name() { ...; }  $(...)  $((...))  <<EOF
set -e/-u/-x/-o pipefail   trap 'cmd' EXIT   local/return/break/continue
```

## 5. Known gaps and uncertain items — integrator checklist

Flagged rather than guessed; the integrator verified each
against the built shell (0.2.0) and the golden suite:

- [x] **`read`, `readonly`, `command`** (plus `test`/`[` and
      `umask`) are real builtins, highlighted and completed.
      The `set -o` list above matches `include/posix.h`,
      including crush's opt-in `wordsplit`.
- [x] **`local`** is a `dash`/`busybox` extension, not POSIX,
      and is **dynamically scoped**: a function called from the
      defining function sees the local value. Documented in
      REFERENCE and covered by a golden test.
- [x] **`function` keyword, here-strings `<<<`, `;&`/`;;&`**
      are accepted by the parser and executor, not just
      highlighted. Documented as bash extensions, with tests.
- [x] **`set` flag spellings**: `-a/-f/-C` (and `+` forms)
      work alongside `-e/-u/-x/-o`, on the command line too
      (`crush -eu script`). Completion now offers them.
- [x] **Parameter expansions**: the POSIX set works, and the
      bash extensions are present too — pattern substitution
      `${var/pat/rep}` (with `//`, `/#`, `/%` anchors),
      substrings `${var:offset:length}` and case modification
      `${var^^}`/`${var,}`. Now documented as extensions.
      `${var:?msg}` and `set -u` failures exit a
      non-interactive shell, as §4 promised.
- [ ] **`--posix`/`-i`/`-l` in `--help`, `posix` in
      completion**: the flags work (`--posix`, `-o posix`,
      `-i`, `-l`/`--login`) and `set -o` lists `posix`, but
      `crush --help` does not mention them yet and Tab after
      `set -o` does not offer `posix`/`ignoreeof`.
- [ ] **Here-doc body highlighting** needs lexer/editor
      support (body spans or a side channel like the comment
      start). Until then bodies render plain in continuation;
      delimiter styling is implemented.
- [ ] **Multiline editing UX**: continuation prompt should
      arguably name the open construct (`if>`/`for>`/`case>`)
      or at least differ for here-doc bodies. Not implemented;
      needs the parser's incompleteness reason, not just a
      column. Recommended follow-up, small.
- [ ] **Nested `case` pattern tracking** in highlighting is
      single-level (see §2). Acceptable; revisit only if it
      visibly misleads.
- [x] **Arrays, `[[ ]]`, `select`, process substitution,
      brace expansion** remain out of scope and are documented
      as limitations in README and REFERENCE.
- [x] Test counts in README/ROADMAP refreshed from the real
      suite at integration (see ROADMAP's quality gate).
- [x] **Integration seams** (found and fixed at integration,
      each with a golden test): the SIGCHLD reaper now notes
      the signal so `trap ... CHLD` runs; installing the
      shell's signal dispositions no longer overwrites trap
      dispositions, and `trap - TERM`/`HUP` in an interactive
      shell restores the graceful-terminate handler instead of
      SIG_DFL; `>&$x`/`2>&$x`/`<&$x` classify their target
      after expansion (digits dup, `-` closes, a file name
      sends both streams for `>&`, ambiguous otherwise);
      `wait` returns 128 + signal when a trapped signal
      arrives mid-wait (SIGCHLD excepted), leaving the job in
      the table.
