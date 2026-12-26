# crush — acceptance criteria for the current cycle

This is the finite commitment for this cycle: **P0-01…P0-13, no
more**. Each item states exact behaviour, how to test it, a
suggested owner, and the acceptance criterion. An item is done only
when its tests exist, fail without the change, pass with it, and
the idealizer has verified the behaviour in the built product
(PTY for interactive behaviour, golden tests for the rest).
Rationale and research live in [IDEAS.md](IDEAS.md). Everything is
in English, like the rest of the project. No item may regress
`make test`, the ASan/UBSan suite, or zero-warning builds
(gcc + clang).

Owners are roles, not people: **editor** (line editor/completion),
**builtins** (core shell), **configurator** (TUI/config),
**prompt**, **integrator** (tests/docs/release gate).

Shared rules for every interactive item:

- Works with `NO_COLOR` and `TERM=dumb` (degrades, never breaks);
  nothing is emitted to non-tty stdout.
- New config keys are optional, documented in CUSTOMIZATION.md,
  shown in the configurator where user-facing, and preserved by
  configurator saves like existing keys.
- Cursor maths stay correct with wide glyphs, ANSI colour, ghost
  text and wrapped lines; content and execution are never affected
  by display state.

---

## P0-01 — Ghost autosuggestions (Gustavo E) · essential / M · owner: editor

**Behaviour.** While typing a single-line command with the cursor
at end of line, the most recent history entry that has the typed
text as a strict prefix is shown after the cursor in dim/grey
("ghost text"). The typed text is unchanged. Right, Ctrl-F and End
accept the whole suggestion; Alt-Right/Alt-F accept one word;
typing, Backspace, Left, Esc or Ctrl-C dismiss/recompute it;
Enter runs only the typed text, never the ghost. No ghost when:
line empty, cursor not at end, multiline/continuation/paste,
history navigation or Ctrl-R mode, no match, or the match equals
the typed text. Duplicate and leading-space history rules are
inherited from history itself. Config: `editor.autosuggestions`
(default `true`); configurator toggle. History only this cycle
(no path/option prediction).

**Test (PTY).** Seed history with `git status --short`; type
`git st`, assert ghost bytes (dim SGR + `atus --short`) after the
cursor; press Right, Enter → command runs. Type `git st`, Enter
directly → runs `git st` only (fails as git would), proving the
ghost is not executed. Alt-Right accepts one word. Esc dismisses.
With `editor.autosuggestions: false`, no ghost bytes. Cursor
position asserted after accept/dismiss.

**Acceptance.** All PTY cases pass; typing latency with a
5,000-entry history stays imperceptible (prefix scan is linear
over in-memory history, no I/O per keystroke).

## P0-02 — Syntax highlighting + wrap-safe refresh (Gustavo F) · essential / M · owner: editor

**Behaviour.** As you type: command word in command position is
coloured with the theme `ok` colour when it resolves (builtin,
alias, executable on `$PATH`, or executable path) and `error`
colour when it does not; quoted strings, `$VAR`/`${…}`, operators
(`| && || ; &`), redirections and `#` comments each get a
distinct, theme-derived style; an argument that is an existing
path is underlined. Highlighting is display-only: the buffer,
history and execution are byte-identical with it off. Command
existence is cached (invalidated when `PATH` or cwd changes); no
fork and no full `$PATH` scan per keystroke. Config:
`editor.syntax_highlighting` (default `true`); configurator
toggle. The editor refresh must handle lines that wrap the
terminal width (the documented limitation): redraw, cursor
placement, ghost text and highlighting stay correct on wrapped
lines and after resize.

**Test (PTY).** Type `echo hi` → `echo` carries ok-colour SGR;
type `gti` → error-colour SGR; complete it to a real command →
colour flips without Enter. String/variable/operator/comment
styles asserted by SGR presence. In a 40-column PTY, type 100
chars, Backspace ×10, Home, End, resize to 80 — final executed
line is exactly the expected text and no stale characters remain
in the captured screen. `NO_COLOR` → no SGR in the edited line.

**Acceptance.** PTY cases pass; per-keystroke work is O(line) plus
cached lookups; README/IDEAS limitation text removed only when
this passes.

## P0-03 — History search: Ctrl-R, Up prefix, `history <text>` · essential / M · owner: editor

**Behaviour.** Ctrl-R enters incremental reverse search: prompt
shows `(reverse-i-search)`query': match`; typing refines by
substring (case-insensitive) with subsequence (fuzzy) fallback,
most recent first; Ctrl-R again goes to the next older match,
Ctrl-S/Down forward; Enter accepts and runs, Right/Tab/Esc accept
into the edit line without running, Ctrl-G/Ctrl-C cancel and
restore the original line. Up with non-empty typed text cycles
only history entries with that prefix (Down walks back, past the
newest restores the typed text); Up on an empty line keeps
today's behaviour. `history <text>` prints numbered entries
containing `<text>`; bare `history` unchanged.

**Test (PTY + golden).** Seed history `git status`, `git stash`,
`ls -la`. Type `git`, Up → `git stash`, Up → `git status`, Down,
Down → back to `git`. Ctrl-R, type `sts`, assert a match is shown,
Ctrl-R cycles, Esc puts it in the line unexecuted, Ctrl-G restores.
Golden: `history git` lists exactly the two git entries.

**Acceptance.** PTY + golden pass; search never executes on
accept-to-edit; original line always recoverable.

## P0-04 — Smart cd: `z`, directory history, autocd · essential / M · owner: builtins

**Behaviour.** Every successful directory change (cd/z/autocd/
prevd/nextd) records the directory in a frecency store
(`$XDG_DATA_HOME/crush/dirs`, else `~/.local/share/crush/dirs`,
atomic writes, capped at 500 entries, stale entries pruned when
the directory no longer exists). `z <words…>` jumps to the
highest-frecency directory whose path contains all words
(case-insensitive, last word matches the basename preferably);
`z` alone goes home; `z -` goes to the previous directory; no
match → error, status 1, cwd unchanged. `prevd`/`nextd` walk the
session directory history (Alt-Left/Alt-Right when the line is
empty), `dirh` prints it with the current position marked.
Autocd: a lone word that is a path-like existing directory
(starting `./`, `../`, `/`, `~`, or exactly `..`/`...`) changes
into it instead of "command not found"; a bare name that is also a
command always runs the command. `cd` completion and `z`
completion offer known directories. Config: `navigation.z`
(default `true`) can disable the store.

**Test (golden + PTY).** In temp dirs: cd a, cd b, cd a, then
`z b` lands in b; `z nonexistent-xyz` fails and cwd is unchanged;
`prevd`/`nextd`/`dirh` sequence asserted; typing `../` + Enter
moves up; a directory named like a command does not shadow it.
Store file exists, is capped, and a deleted directory is pruned.

**Acceptance.** Golden + PTY pass; `cd -`, `PWD`/`OLDPWD` and
prompt cwd stay consistent after every jump.

## P0-05 — Native listings: `ls` colours/icons + candidate lists (Gustavo A) · essential / M · owner: builtins + editor

**Behaviour.** `ls` becomes a builtin (so it is native, not an
alias to whatever is installed): default grid on a tty, one per
line when piped; directories first, then name order; colours by
type (directory, symlink, executable, archive/image/code by
extension) honouring a documented `LS_COLORS` subset (`di ln ex
or` and `*.ext`) and `NO_COLOR`; icons per type/extension when
`icons.mode` allows (P0-13), with unicode/ascii/none fallbacks.
Flags: `-a -A -l -h -1 -F -r -t -S --color=auto|always|never
--icons=auto|always|never --group-directories-first`, `--` and
multiple paths; `-l` shows permissions, links, owner, group,
human size, date, name and `-> target` for symlinks. Unknown
flags delegate to the external `ls` found on `$PATH` (skipping
the builtin) so scripts keep working; if none exists, a clear
error. `type ls` reports the builtin; `/bin/ls` still reaches the
external program; config `listing.enabled: false` disables the
builtin entirely. Tab candidate lists (second Tab / menu) use the
same colour/icon classification. Piped output is plain names with
no ANSI and no icons unless `--color=always`/`--icons=always`.

**Test (golden + PTY).** Fixture dir with dir/file/executable/
symlink/broken symlink/archive: piped `ls` is plain and sorted;
PTY `ls` contains colour SGR and icon glyphs; `ls -la` rows match
expected fields; `ls --color=never` has no SGR; unknown flag
delegates (output equals external `ls`); `listing.enabled:false`
makes `type ls` find the external one. Candidate list PTY shows
coloured directory entry.

**Acceptance.** Golden + PTY pass; no ANSI ever leaks into pipes
by default; broken symlinks and unreadable dirs error like `ls`
(status ≠ 0, message on stderr, other operands still listed).

## P0-06 — Completion menu with descriptions + starter specs · essential / M · owner: editor (completion)

**Behaviour.** Second Tab (or Tab when only the common prefix is
already inserted) opens a selectable menu below the line:
candidates with a short description where known, coloured/iconed
by kind (P0-05 classification), arrows/j/k move, Tab cycles,
Enter or Right accepts into the line (does not run it), Esc
cancels leaving the line untouched, typing filters. Starter
native specs: `git` subcommands with descriptions and branch
names after `checkout`/`switch`/`merge`/`rebase` (read from
`.git/refs`, no fork), `crush` subcommands
(`config`/`reload`/`doctor`), `kill` signals, `cd`/`z`
directories, existing contexts unchanged. Menu respects terminal
height (scrolls) and `completion.enabled: false` disables Tab
entirely as today.

**Test (PTY).** In a git repo fixture: `git ch` Tab Tab → menu
shows `checkout` with description; Down/Enter inserts it;
`git checkout ` Tab Tab lists branch names; Esc leaves line
unchanged. `crush ` Tab Tab lists config/reload/doctor. Menu
navigation does not execute anything.

**Acceptance.** PTY passes; single-candidate and common-prefix
behaviour unchanged from today (existing PTY cases stay green).

## P0-07 — Prompt segments `{git_status}` and `{venv}` · essential / S–M · owner: prompt

**Behaviour.** `{git_status}` renders compact repo state next to
the branch: `●` modified, `+` staged, `?` untracked, `⇡n`/`⇣n`
ahead/behind, `≡` stashed — only the parts that apply, empty
outside a repo or when clean-and-even. Implementation must not
fork per prompt on the hot path without a bound: either read
`.git` state files plus a cached `git status --porcelain=v2
--branch` keyed by index/HEAD mtimes, or document and enforce a
short timeout; prompt latency outside a repo unchanged. `{venv}`
shows `(name)` from `VIRTUAL_ENV`/`CONDA_DEFAULT_ENV`, empty
otherwise. Both respect theme colours, `show_git`, `NO_COLOR`,
and the neighbouring-space swallowing rule.

**Test (golden/PTY).** Fixture repo: clean → no status; modify →
`●`; stage → `+`; new file → `?`; commit ahead of a local remote
→ `⇡1`. `VIRTUAL_ENV=/x/myenv` → `(myenv)`. Outside a repo both
expand to nothing with no double spaces.

**Acceptance.** Tests pass; measured prompt build stays <10 ms
outside a repo and does not visibly stall inside one.

## P0-08 — Configurator redesign, fisher-style (Gustavo D) · essential / M · owner: configurator

**Behaviour.** `crush config` opens directly on the **catalogue**,
grouped with headers: Themes, Prompt presets (including P0-13
identity presets), Extras, Editor (autosuggestions, highlighting,
completion, listing icons), Font & icons (P0-13). Rows show an
icon/swatch, name, one-line description and a status chip
(`✓ applied` / `✓ installed` / `available`). `/` starts
type-to-filter search over names/descriptions; arrows/j/k move
with live preview; Enter applies/installs **and saves** in one
step; `r` removes (theme/preset → default, extra → snippet
deleted, toggle → default); Tab or Right opens fine-tuning
(format, symbol, seven colours, toggles) with the existing
chooser/edit behaviour; Esc goes back, `q` quits (confirming
unsaved fine-tuning as today). The preview pane always shows:
prompt success + failure variants, a sample `ls` listing, and a
sample edited line with ghost text + highlighting — so every
catalogue choice is visible before applying. Extras catalogue
grows: git aliases, useful aliases, navigation, `extract`/`x`,
coloured man pages, `copypath`, sudo-Esc-Esc note — all as managed
snippets in `startup.crush` (legacy `config.crush` blocks still
detected and removable). Responsive: single column under 60
columns, no truncation of the footer keys; `NO_COLOR`/`TERM=dumb`
behaviour preserved; unknown config keys still preserved on save;
atomic writes unchanged.

**Test (PTY).** Open → catalogue is first screen with group
headers; `/dra` filters to dracula; Enter applies+saves, restart
shows the theme; `r` returns to default; toggle autosuggestions
off in Editor group, saved to config.json, new shell has no ghost;
install an extra, snippet present in `startup.crush`, remove it,
snippet gone and user content intact; 50-column PTY still usable;
preview contains listing and ghost sample.

**Acceptance.** PTY cycle passes end-to-end (apply → restart →
see it → remove → restart → default) for a theme, a preset, an
extra and an editor toggle.

## P0-09 — `startup.crush` automatic + `crush config` inside crush (Gustavo B, C) · essential / S–M · owner: configurator/config

**Behaviour.** Interactive startup runs, in order: `config.json`,
then legacy `config.crush` if present, then `startup.crush` if
present (later wins for aliases/exports). On first interactive
run with neither script present and config not disabled, crush
creates the config directory and a commented `startup.crush`
template (never overwrites anything; creation failure is silent).
Scripts, `-c`, pipes and `CRUSH_NO_CONFIG=1` run neither file and
create nothing. `crush reload` re-runs the same sequence.
Examples and docs name `startup.crush` as the file to edit;
`config.crush` is documented as legacy-but-supported. Inside
crush, the `crush` builtin gains `config` (opens the P0-08 TUI
in-process; on exit the prompt immediately reflects saved changes
and newly installed extras' aliases are live without restart),
`reload`, `doctor` (P0-12), and bare `crush` prints the status
panel (version, jobs, last status, config/startup paths, theme).
`crush config` in a pipeline/background or without a tty prints
the current configuration and exits 1, like the CLI form. Help,
`type` and completion (P0-06) know the subcommands.

**Test (PTY + golden).** Fresh temp HOME: first interactive run
creates `startup.crush`, an alias added to it is live next run;
legacy `config.crush` alias and `startup.crush` alias both live,
startup wins on conflict; `-c` sees neither. PTY: type
`crush config`, apply a theme, quit → next prompt uses it without
restarting; install an extra inside, quit → its alias runs.
Golden: `crush config | cat` exits 1 with the summary.

**Acceptance.** PTY + golden pass; no file is created in
non-interactive modes; existing config.crush users lose nothing.

## P0-10 — Did-you-mean on command-not-found · essential / S · owner: builtins/exec

**Behaviour.** On status 127 for a bare command name (no `/`),
stderr adds `crush: <name>: command not found — did you mean
'<closest>'?` when a builtin, alias or `$PATH` executable is
within edit distance 2 (ties: shortest distance, then
alphabetical); otherwise the current message unchanged. Status
stays 127; nothing is auto-executed or auto-corrected; paths with
`/` get no suggestion. The `$PATH` scan reuses the P0-02 command
cache.

**Test (golden).** `gti` → suggests `git` (fixture `$PATH` with a
fake `git` for determinism); `echoo` → suggests `echo`;
`zzzzqq` → no suggestion; `./gti` → no suggestion; all status 127.

**Acceptance.** Golden passes; suggestion never appears on stdout.

## P0-11 — Terminal integration: OSC 7 / OSC 133 / title · differentiator / S · owner: prompt/repl

**Behaviour.** Interactive sessions emit OSC 7 (`file://host/path`,
percent-encoded) before each prompt, OSC 133 `A` at prompt start,
`B` at input start, `C` when a command starts, `D;<status>` when
it finishes, and set the window title to `cwd — crush` (OSC 0/2)
unless `terminal.title: false`. Config `terminal.integration`
(default `true`) disables all of it. Nothing is emitted in
scripts, `-c`, pipes, or when stdout is not a tty. Sequences must
not disturb prompt width maths or the editor refresh.

**Test (PTY).** Capture raw bytes: prompt contains OSC 7 with the
fixture cwd and `133;A`/`133;B`; running `false` yields `133;C`
then `133;D;1` before the next prompt; with integration off, none
of the sequences appear; piped run emits none.

**Acceptance.** PTY byte assertions pass; editor PTY suite stays
green (no width regressions).

## P0-12 — Small essentials bundle · essential / S each · owner: builtins + editor

**Behaviour.**
(a) `set pipefail on|off`: pipeline status is the last stage that
failed (0 if all succeed); `set` with no args lists `trace` and
`pipefail`. Default off (current behaviour).
(b) `jobs -l` adds pid/pgid/state/runtime columns; plain `jobs`
unchanged; unknown `jobs` flags are an error, not silently
ignored. `disown [%n…]` removes jobs from the table without
signalling them; they survive shell exit and no longer appear in
`jobs`/death reports.
(c) `crush doctor`: prints config dir, files actually read
(config.json, config.crush, startup.crush), theme, history path
and entry count, job counts, editor feature states, icon mode and
detected distro/font (P0-13), and **warns by name** about unknown
or typo'd config keys (e.g. `colour_cwd`) and invalid values.
Exit 0 when healthy, 1 when warnings exist.
(d) Editor: Ctrl-U/K/W save killed text to a kill ring; Ctrl-Y
yanks it back at the cursor; Alt-. inserts the last argument of
the previous history command (repeated presses cycle older
commands' last arguments).
(e) Abbreviations: `abbr name 'expansion'` defines, `abbr` lists,
`abbr -e name` erases; typing the name in command position
followed by Space or Enter expands it visibly in the line before
execution, so history contains the full command; expansion does
not trigger inside quotes, after `sudo`-style prefixes it still
works in command position only, and a name that is also an alias
keeps alias behaviour (alias wins, documented). Definitions live
in `startup.crush` like aliases.

**Test (golden + PTY).** `set pipefail on; false | true; echo $?`
→ 1, off → 0. PTY/golden: background job, `jobs -l` shows pid,
`disown`, `jobs` empty, process still alive. `crush doctor` in a
fixture config with a typo key names the key and exits 1; clean
config exits 0. PTY: type text, Ctrl-U, Ctrl-Y restores it;
`mkdir foo` then `cd ` + Alt-. → `cd foo`. PTY: `abbr gs 'git
status'`, type `gs` + Space → line shows `git status`, Enter
runs it, history contains the expansion.

**Acceptance.** Each sub-item has its own passing test; none
changes default behaviour for users who do not opt in (except
`jobs` flag errors and doctor being new).

## P0-13 — Visual identity: distro symbol, font/icons, presets, greeting · differentiator / S–M · owner: designer + configurator

**Behaviour.**
(a) `{distro}` placeholder: auto-detect from `/etc/os-release`
(`ID`, fallback `ID_LIKE`, fallback generic Linux) and render the
Nerd Font `nf-linux-*` logo glyph in the distro brand colour for
at least Arch, Pop!_OS, Debian, Ubuntu, Fedora, NixOS, openSUSE,
Manjaro, EndeavourOS, Gentoo, Void, Alpine, Mint; generic Tux
otherwise. `prompt.distro` overrides: `auto` (default), a distro
id, `crab` (🦀), `none`, or a literal custom glyph. In
`unicode`/`ascii`/`none` icon modes it degrades to a documented
fallback (e.g. `▲` Arch / text tag / empty), never tofu.
(b) Font & icons: configurator "Font & icons" section lists
installed Nerd Fonts via `fc-list` when available (absent
fontconfig is handled gracefully), shows a glyph test line
(distro logos, folder/file/git icons, separators), asks whether
they render as icons, and stores `icons.mode`
(`nerd`/`unicode`/`ascii`/`none`, default: `nerd` only after the
test passes or when explicitly chosen, else `unicode`) and
`font.name`. It displays the exact snippet to set that font in
kitty/Alacritty/WezTerm/Ghostty/foot/GNOME Terminal and states
plainly that the terminal owns the font. `ls`, completion menu,
configurator and `{distro}` all honour `icons.mode`.
(c) Identity presets in the catalogue: Arch, Pop!_OS, Crab,
Catppuccin theme, Tokyo Night theme, Powerline, Plain — each
applies format+symbol+theme+distro together, previewed live,
removable back to default (P0-08 mechanics).
(d) Optional greeting: `greeting.enabled` (default `false`)
prints one small native line/block at interactive startup (crab,
distro logo, version, hint to `crush config`); never in
scripts/`-c`/pipes; adds no measurable startup delay.
(e) `crush doctor` reports detected distro, icon mode and chosen
font.

**Test (PTY + golden).** Fixture `os-release` via documented test
override (env or config) for `arch` and `pop`: prompt contains
the expected glyph bytes and brand colour; `prompt.distro: crab`
shows 🦀; `icons.mode: ascii` shows the fallback and `ls` icons
become ascii. Configurator PTY: Font & icons section shows glyph
test, answering "boxes" stores `unicode`, answering "icons"
stores `nerd`; apply Arch preset → restart prompt shows Arch
identity; remove → default. Greeting on → appears once
interactively, absent with `-c`.

**Acceptance.** PTY + golden pass; with no Nerd Font and default
settings a fresh user sees no tofu boxes anywhere (prompt, `ls`,
menu, configurator); identity presets are removable like every
catalogue entry.

---

## Verification protocol (idealizer)

1. Build clean (`make clean && make`, gcc and clang), run
   `make test` and the ASan/UBSan suite; record results.
2. For each P0 item, run its named tests, then exercise the
   behaviour manually in a PTY session (temp HOME/config) —
   including the failure/degradation cases (`NO_COLOR`,
   `TERM=dumb`, piped output, missing files).
3. Any item that fails, is missing, or is only documented is
   reported as an orphan with the exact gap; the idealizer then
   implements orphaned high-value items personally rather than
   re-listing them as ideas.
4. Docs (README, CUSTOMIZATION, IDEAS limitations) are updated in
   the same cycle; a claim without a passing test is removed.

## Out of scope this cycle

Command substitution, brace expansion/globstar, here-docs,
arithmetic, functions/control flow, hooks/direnv, shared history/
universal variables, generic completion-spec format, vi mode/
autopair, third-party plugins or any network access, desktop
notifications. Each is queued with justification in IDEAS.md.

---

## Verification record (idealizer, 2026-12-26)

Verified in the built product (PTY with temporary HOME/config,
golden `-c`/pipe runs, `NO_COLOR` / `TERM=dumb` / piped
degradations), on top of the integrator's suites:
`make clean && make` zero warnings with gcc and clang;
`make test` 259 golden + 157 PTY, all passing; ASan/UBSan build
(`make debug`, leak detection on) runs the whole suite clean.

| Item | Verdict | Evidence (product, not docs) |
|---|---|---|
| P0-01 | pass | Ghost `atus --short` dim after cursor; Right/Ctrl-F/End accept whole, Alt-Right one word (`git status`, no `--short` executed), Esc dismisses, Enter runs only typed text, `editor.autosuggestions: false` no ghost, no ghost mid-line, 5,000-entry history responsive |
| P0-02 | pass | `echo` ok-colour, `gti` error-colour + underline, colour flips on correction, string/var/operator/redirect/comment styles, existing path underlined, 40-column wrap (100 chars, Backspace×10, Home/End, resize to 80) executes exactly, `NO_COLOR` no SGR in the line, `TERM=dumb` works |
| P0-03 | pass | Up prefix `git`→stash→status→Down→Down restores typed text; Ctrl-R prompt, `sts` fuzzy match, Ctrl-R cycles, Esc/Right accept-to-edit, Enter runs, Ctrl-G/Ctrl-C restore original; `history git` lists only git entries |
| P0-04 | pass | `z` frecency jump, no-match status 1 cwd unchanged, `z` home / `z -`, `prevd`/`nextd`/`dirh`, Alt-Left on empty line, autocd `../` and `...`, bare command beats same-named directory, store capped/atomic, deleted directory pruned (persisted), `navigation.z: false` disables |
| P0-05 | pass | Piped `ls` plain/sorted/no ANSI; PTY colour+icons; `-la` fields + `-> target`; `--color=always` forces, `--color=never`/`--icons=always` honoured; unknown flag delegates to external `ls`; missing operand errors, others listed, status 2; `type ls` builtin, `listing.enabled: false` disables; `LS_COLORS` `di`/`*.ext` honoured; candidate menu coloured/iconed |
| P0-06 | pass | `git ch` Tab Tab menu `checkout` + description, Down/j/Tab move, Enter inserts without running, Esc leaves line, typing filters; `git checkout` lists branches; `crush` lists config/reload/doctor; `kill -` lists signals; small terminal renders; `completion.enabled: false` Tab inert |
| P0-07 | pass | Clean repo empty, modified `●`, staged `+`, untracked `?`, ahead `⇡1`, stash `≡`; `VIRTUAL_ENV`/`CONDA_DEFAULT_ENV` → `(name)`; outside repo both empty, no double spaces |
| P0-08 | pass with note | Catalogue first (Look: identity presets/themes/prompt presets with `[applied]`/`[available]` chips), `/dra` filters to Dracula rows, Enter applies+saves, restart shows it, `r` in catalogue removes to default, preview shows prompt success/failure + listing + ghost/completion sample, extras install/remove as marker snippets with user lines intact, unknown keys preserved, 50-column usable, `NO_COLOR` labels intact (bold/reverse only), `TERM=dumb` summary. Note: Extras/Editor/Font are sections (5/6/4) reached by Tab/number/search rather than groups on the first screen, and editor toggles are fine-tuning (Enter flips, `s` saves) while catalogue entries save in one step |
| P0-09 | pass | First interactive run creates commented `startup.crush`, alias live next run, `-c`/pipe create and run nothing; legacy + startup both run with startup winning conflicts, migrated legacy runs once; `crush config` inside crush applies theme to the live prompt and extra aliases run without restart; bare `crush` status panel; `crush config \| cat` summary with status 1 |
| P0-10 | pass | `gti`→`git`, `echoo`→`echo` on stderr, status 127; `zzzzqq` and `./gti` no suggestion; nothing on stdout |
| P0-11 | pass | OSC 7 percent-encoded cwd, OSC 133 A/B at prompt, C then `D;1` after `false`, title `cwd — crush`; `terminal.integration: false` emits none, `terminal.title: false` drops only the title; `-c`/pipe emit none |
| P0-12 | pass | pipefail on/off + `set` lists both; `jobs -l` pid/pgid/state/runtime (pgid real on a tty), bad flag errors, `disown` keeps process alive and unlisted; doctor names typo keys and invalid theme/icons/bool values, exit 1, clean exit 0; Ctrl-U/W + Ctrl-Y yank, Alt-. last argument; `abbr` expands visibly on Space, history holds expansion, alias wins, no expansion in quotes, `-e` erases |
| P0-13 | pass | `{distro}` glyph+brand colour for arch/pop/debian/ubuntu/fedora/nixos/opensuse/manjaro/endeavouros/gentoo/void/alpine/mint, `CRUSH_OS_RELEASE` override, `prompt.distro: crab` 🦀; Font section glyph test, boxes→`unicode`, icons→`nerd`, installed Nerd Fonts listed via `fc-list`, per-terminal snippets (kitty/Alacritty/WezTerm/Ghostty/foot/GNOME), `font.name`/`font_family` recorded and reported by doctor; identity presets apply/remove; greeting opt-in interactive-only, off by default; **auto icons resolve to unicode when no Nerd Font is installed** (cached font-dir scan, `CRUSH_NERD_FONT=1/0` forces), so a fresh user sees no tofu in prompt/`ls`/menu/configurator |

Gaps found during verification and fixed by the idealizer in the
same cycle: dotted config keys `navigation.z`, `listing.enabled`,
`icons.mode` (incl. the ascii glyph column) and `font.name` were
ignored (flat aliases only) and `completion.enabled` could be
shadowed by `listing.enabled`; legacy `config.crush` was ignored
when `startup.crush` also existed; `z` pruning was not persisted
after a failed jump; auto icons assumed a Nerd Font (tofu for
fresh users); the Font section did not list installed fonts;
`g_cfg` distro/font/terminal/greeting fields declared in
`config.h` were never populated.

Remaining known deviations, deliberately not hidden: P0-08
grouping/toggle-save note above; `examples/` still ships
`config.crush` as the copy-me file (integrator territory);
README/CUSTOMIZATION still describe some pre-cycle behaviour
(e.g. listing as "planned", legacy file "ignored") and need the
integrator/designer pass. No P0 item is left unimplemented.

## Finalisation record (2026-12-26)

Independent final check, from scratch: `make clean`, gcc and
clang builds with zero `-Wall -Wextra` warnings, `make test`
**277 golden + 162 PTY all passing**, `make test-debug` the
same suite under ASan/UBSan (leak detection on) with no
reports, and a 15/15 PTY smoke of the headline flows (startup
auto-creation and alias, coloured/iconned `ls`, ghost text,
highlighting, did-you-mean, `crush doctor`, in-process
configurator catalogue + search, completion menu). Gustavo's
corrections map to P0-05 (A listings), P0-09 (B `startup.crush`,
C `crush config` inside crush), P0-08 (D fisher-style
configurator), P0-01 (E ghost autosuggestions) and
P0-02/P0-03/P0-04/P0-06/P0-07/P0-10…P0-13 (F researched ideas);
all pass. The deviations noted above were closed at
finalisation: `examples/` ships `startup.crush`,
README/CUSTOMIZATION/ROADMAP/IDEAS/DESIGN describe the shipped
product, and the greeting is documented as off by default
(matching the code and `examples/config.json`). The one
remaining deviation is the P0-08 grouping note in the table:
Extras/Editor/Font are configurator sections reached by
Tab/number/search, and editor toggles save with `s` rather than
in the catalogue's one step.
