# crush — roadmap

*crush — C-based · Userland Shell*

Where crush is, how it got here, and what comes next. The detailed
backlog with cost estimates and acceptance tests lives in
[IDEAS.md](IDEAS.md); user-facing customisation is documented in
[CUSTOMIZATION.md](CUSTOMIZATION.md); the finite commitment for
the cycle that just finished, with its verification record, is in
[ACCEPTANCE.md](ACCEPTANCE.md). Everything in this project —
code, comments, docs, messages and tests — is written in English.
The one deliberate exception is the historical `atalhos-git` extra
id in `src/configurator.c`: it is written into users' startup
files' marker comments, so renaming it would orphan installed
blocks. The comment at its definition says so.

## Current state

Version **0.2.0**. A small interactive shell in C11 with no
dependencies beyond libc and libm — the line editor is crush's
own, there is no readline. Its specialty is child-process
control: jobs, `fg`/`bg`, reaping without zombies, and death
reports that say how a background job ended and how long it took.
Around that core it now has the modern interactive layer:
ghost autosuggestions, live syntax highlighting, a coloured and
iconned native `ls`, a fisher-style configurator, and
`startup.crush` created and loaded automatically.

**POSIX cycle landed in 0.2.0:** command substitution,
arithmetic, functions, here-docs, `if`/`for`/`while`/`case`,
`trap`, `set` options and the full parameter-expansion set —
backlog B1, B6, B7 and B8 taken together, since they share one
grammar. The design brief (highlighting, completion,
error-message voice, docs) is [POSIX.md](POSIX.md), with the
integrator checklist verified against the built shell. The one
deliberate divergence from POSIX `sh` is word splitting: off by
default, opt in with `set -o wordsplit`.

Working today:

- **Language**: pipelines, `&&`, `||`, `;`, `&`, `!`, groups
  `{ ...; }`, subshells `( ... )`, `if`/`elif`/`else`,
  `for`/`while`/`until`, `case`, function definitions
  (`name() { ...; }`, plus the `function` keyword), here-docs
  (`<<EOF`, `<<'EOF'`, `<<-EOF`, several on one line) and
  here-strings; ordered redirections (`>`, `>>`, `<`, `<>`,
  `>|`, `2>`, `2>&1`, `>&2`, `&>file`, `3>file`, `2>&-`, and
  dynamic targets like `>&$x`) applied strictly left to right;
  quotes and escapes; `#` comments; syntax errors with a column
  and status 2; incomplete lines continue. Reserved words are
  only special in command position.
- **Expansion**: `$VAR`, `${VAR}`, the full POSIX operator set
  (`:-`, `:=`, `:?`, `:+` and bare forms, `${#VAR}`, `#`/`##`,
  `%`/`%%` stripping), command substitution `$(...)` and
  backticks, arithmetic `$((...))`, `$?`, `$$`, `$!`, `$0`..`$n`,
  `$#`, `$@`, `$*`, `$-`, `$LINENO`, `~`, `~/`, `~user`,
  globbing. Bash extensions: pattern substitution, substrings,
  case modification. No word splitting after expansion by
  design (`set -o wordsplit` opts in). Abbreviations (`abbr`)
  expand visibly in the line; aliases win over a same-named
  abbreviation.
- **Aliases** in every command position (after `|`, `;`, `&&`,
  `||`, `&`), with chaining and the trailing-blank rule.
- **Jobs**: whole-pipeline registration, running/stopped/done,
  a single reaper with a status cache, death reports with
  duration and signal name, `jobs`/`jobs -l`, `fg`, `bg`, `kill`,
  `wait`, `reap`, `disown`, `set pipefail`. Ctrl-Z stops a
  foreground job, or the shell itself at the prompt; Ctrl-C
  reports status 130.
- **Builtins**: `cd`, `exit`, `export`, `unset`, `echo`, `pwd`,
  `history [<text>]`, `alias`/`unalias`, `abbr`, `source`/`.`,
  `env`, `set` (POSIX `-e/-u/-x/-a/-f/-C/-o` plus crush's
  `set trace`/`set pipefail`), `trace`, `type`, `ls`, `z`,
  `prevd`, `nextd`, `dirh`, `crush [reload|config|doctor]`,
  `help`, `true`, `false`, `:`, and the POSIX set `return`,
  `break`, `continue`, `local` (dynamically scoped), `trap`
  (including `EXIT` and `CHLD`), `eval`, `exec`, `shift`,
  `getopts`, `read`, `readonly`, `command`, `test`/`[`,
  `umask`, `hash`, `ulimit`, `times`. Plus autocd for path-like
  directories, did-you-mean on command-not-found (status stays
  127, nothing auto-runs), the `timeout N cmd` prefix and
  `--trace` narration of fork/pipe/dup2/execvp.
- **Listings**: on a terminal `ls` is a native builtin —
  directories first, colours and icons by type/extension/special
  folder, a documented `LS_COLORS` subset honoured, per-category
  overrides in config. Pipes, scripts, unknown flags and
  `CRUSH_LS=external` delegate to the system `ls` with argv
  intact, so scripts never see the pretty output. Tab candidate
  lists and the completion menu use the same classification.
- **Line editor**: ghost-text autosuggestions from history
  (Right/End/Ctrl-F accepts, Alt-Right one word, Enter runs only
  what was typed), live syntax highlighting (valid/invalid
  command, strings, variables, operators, comments, existing
  paths underlined), Ctrl-R incremental history search, Up
  prefix search, kill ring (Ctrl-U/K/W, Ctrl-Y), Alt-. last
  argument, contextual Tab completion with a selectable menu
  (descriptions; `git` subcommands and branches, `crush`
  subcommands, `kill` signals, `cd`/`z` directories),
  multiline continuation, bracketed paste, wrap-safe redraw and
  wide-glyph-aware cursor movement.
- **Prompt and config**: configurable format with placeholders
  (`{cwd}`, `{git}`, `{git_status}`, `{venv}`, `{distro}`,
  `{status}`, `{duration}`, …), seven themes (`default`,
  `dracula`, `nord`, `gruvbox`, `mono`, `paper`, `okabe`), named /
  bright / styled / `#hex` colours, `NO_COLOR` and `TERM=dumb`
  honoured, OSC 7/133 terminal integration and window title.
  Declarative `config.json` plus executable `startup.crush`
  (created with a commented template on first interactive start;
  a legacy `config.crush` is migrated when it is the only startup
  file, and runs first when both exist independently), both under
  `~/.config/crush/`. `crush config` — from the command line or
  inside crush, where changes apply to the live shell — opens on
  a searchable catalogue (identity presets, themes, prompt
  presets, extras, editor toggles, font & icons) with a live
  preview of prompt, sample listing and edited line; Enter
  applies and saves in one step, `r` removes back to the default.
  `crush doctor` names unknown/typo'd config keys and invalid
  values instead of failing silently.
- **Modes**: interactive REPL, `-c` command strings (multi-line
  works), script files with positional parameters, stdin scripts,
  `--help`, `--version`, `--trace`, `--no-config`. Scripts, `-c`
  and pipes load no config and create nothing.
- **History**: persistent, atomic `0600` saves, dedup,
  leading-space opt-out, saved even on SIGTERM/SIGHUP.

Quality gate, verified from scratch at POSIX integration
(2026-12-26):

- `make clean && make CC=gcc` and `make CC=clang` — zero
  warnings under `-Wall -Wextra` with both compilers.
- `make test` — **463 golden + 162 PTY, all passing** (464
  entries in the golden runner, the last being the PTY suite; the
  golden suite includes the POSIX language tests: substitution,
  arithmetic, functions, here-docs, control flow, traps, `set`
  options, dynamic-fd redirections; the PTY suite covers
  ghost/highlight/search/menu, listings, the full configurator
  cycle, `crush config` inside crush, startup
  creation/migration, the shipped examples, `NO_COLOR` and
  `TERM=dumb` degradations).
- `make test-debug` — the same 463 + 162 under
  AddressSanitizer + UBSan, leak detection on, no reports.
- An independent PTY smoke of the headline flows (startup
  creation and alias, coloured/iconned `ls`, ghost text,
  highlighting, did-you-mean, `crush doctor`, in-process
  configurator with search, completion menu) passes 15/15.

## Phases completed

1. **Headers and design** — one header per subsystem under
   `include/`, carrying the design notes.
2. **Core implementation** — lexer/parser with raw words and
   ordered redirections, expansion, pipelines with process
   groups and terminal handover, the job table and single
   reaper, builtins, and the REPL with its signal handling.
3. **Interface** — crush's own line editor (no readline),
   contextual Tab completion, the configurable prompt with git
   branch, themes and colours, and persistent history.
4. **Research and acceptance** — what modern-shell users expect
   (fish/zsh/bash/nushell and their addons) audited against the
   product; Gustavo's corrections A–F (listings, `startup.crush`,
   `crush config` inside crush, fisher-style configurator, ghost
   autosuggestions, researched ideas implemented) turned into
   the finite P0-01…P0-13 commitment in
   [ACCEPTANCE.md](ACCEPTANCE.md), with a visual design spec in
   [DESIGN.md](DESIGN.md).
5. **Modern layer** — P0-01…P0-13 implemented: ghost
   suggestions, highlighting, history search, `z`/autocd, native
   `ls`, completion menu and specs, `{git_status}`/`{venv}`,
   catalogue-first configurator, automatic `startup.crush`,
   did-you-mean, OSC integration, pipefail/`jobs -l`/`disown`/
   doctor/kill-ring/`abbr`, distro identity and font/icons.
6. **Integration and correction** — the integrator's new test
   suite, a deep-correction pass, and the idealizer's
   item-by-item verification of P0-01…P0-13 in the built product
   (recorded in ACCEPTANCE.md).
7. **Finalisation** — this roadmap rewritten against the real
   product, README/CUSTOMIZATION/IDEAS/DESIGN accuracy passes,
   examples checked, and the full quality gate re-run from
   scratch (gcc + clang, `make test`, `make test-debug`, PTY
   smoke).
8. **POSIX cycle (0.2.0)** — the full POSIX `sh` language:
   command substitution, arithmetic, functions with `local`,
   here-docs, `if`/`for`/`while`/`until`/`case`, groups and
   subshells, `trap`, `set` options, the parameter-expansion
   set, and the POSIX builtins, with highlighting/completion
   for the new syntax and no word splitting by default
   (`set -o wordsplit` opts in). Backlog B1, B6, B7 and B8
   retired; design brief and integrator checklist in
   [POSIX.md](POSIX.md).

## Scope decisions

These are deliberate, not oversights.

- **POSIX, not bash**: arrays, `[[ ]]`, `select`, process
  substitution and brace expansion stay out; `**` is a plain
  glob, not recursive. `local`, the `function` keyword,
  here-strings, `;&`/`;;&`, pattern substitution, substrings
  and case modification are the accepted extensions,
  documented as such.
- **No word splitting after expansion by default**:
  `X="a b"` then `printf '[%s]\n' $X` prints one bracketed
  word. This is the one deliberate divergence from POSIX `sh`;
  `set -o wordsplit` opts into field splitting. Quoted `"$@"`
  always keeps its words.
- **`timeout` is a prefix, not the coreutils program**: it
  shadows `/usr/bin/timeout` in command position and only
  accepts whole seconds (`timeout 2 cmd`, `timeout 2s cmd`).
- **Aliases are expanded when a line is parsed**, so an alias
  defined earlier on the same line does not affect that line;
  it applies from the next line on (and in `startup.crush`).
- **The configurator catalogue is built in**: no third-party
  themes/plugins, no repositories, no manifests. A remote
  catalogue would only be worth it if it kept the same one-key
  apply/remove model.
- **Config JSON is read by a tolerant flat-key extractor**, not
  a full parser: the first occurrence of a key name wins at any
  nesting level (a few dotted keys are looked up scoped inside
  their object), and a malformed file warns and falls back to
  defaults. Soft failure always — a bad config never stops
  crush from opening; `crush doctor` names the problems.
- **Ghost suggestions come from history only** — no path or
  option prediction this cycle — and the pretty `ls` covers the
  common flags, delegating anything unknown to the system `ls`.
- **The terminal owns the font**: crush detects, guides and
  falls back (auto icons resolve to unicode when no Nerd Font is
  found, so a fresh user sees no tofu), but it never installs a
  font or writes another program's config.
- **Per-job terminal modes are not saved/restored**: a job that
  changes termios and is stopped may leave the terminal odd
  until `fg`; most commands cope.

## Backlog next

In order; full descriptions, costs and acceptance tests in
[IDEAS.md](IDEAS.md#backlog-after-this-cycle-in-order). The old
cheapest-first items (pipefail, did-you-mean, `jobs -l`/`disown`,
`crush doctor`) landed in P0-10/P0-12 and are retired.

| Item | What | Cost |
|---|---|---|
| B2 | Brace expansion and opt-in globstar | S–M |
| B3 | Hooks and per-directory environment | M |
| B4 | Shared history and universal variables | M |
| B5 | Programmable completion specs | L |
| B9 | Editor depth: vi mode, autopair, edit-in-`$EDITOR`, undo | M |
| B10 | Fuzzing harness and startup benchmark | M |

B1 (command substitution), B6 (here-docs), B7 (arithmetic) and
B8 (functions and control flow) landed together as the POSIX
cycle in 0.2.0 and are retired; B2 is next. Smaller known
gaps from that cycle — here-doc body highlighting, a
continuation prompt that names the open construct, nested
`case` pattern tracking in highlighting — are recorded in
[POSIX.md](POSIX.md#5-known-gaps-and-uncertain-items--integrator-checklist).

## Definition of done for the next cycle

Same gate as this one, on a clean machine: `make clean && make`
with zero warnings (gcc and clang), `make test` green from
scratch (golden + PTY), and `make test-debug` running the whole
suite under ASan/UBSan with no reports. New behaviour lands with
a test that fails without it, is verified in the built product,
and docs are updated in the same change — in English.
