# crush — ideas, backlog and known limitations

> Tagline: **C-based · Userland Shell**. crush's technical specialty
> is **child-process control**: jobs, `fg`/`bg`, reaping without
> zombies, and death reporting. This document is the living backlog:
> what already works (so it is not re-proposed), what users of a
> modern shell expect that crush does not yet show, and what comes
> next. The finite, testable commitment for the current cycle is in
> [ACCEPTANCE.md](ACCEPTANCE.md); this file explains *why* those
> items were chosen and what was deliberately deferred.

Costs: **S** = up to half a day / ≲150 lines · **M** = half a day to
two days · **L** = more than two days or a subsystem redesign.
Value: **essential** = a modern-shell user notices its absence in
the first session · **differentiator** = delightful, but nobody
files a bug for its absence · **niche** = real, for a minority.

## Audit verdict (2026-12-25): promises that do not show in the product

> **Closed 2026-12-26:** gaps A–N below were all implemented as
> P0-01…P0-13 and verified in the built product — see the
> verification record in [ACCEPTANCE.md](ACCEPTANCE.md). The
> audit is kept as the record of why the cycle existed.

An audit of this file, the README, CUSTOMIZATION.md and the code
found the core shell honest — almost everything claimed as built is
built and tested. The failures are of a different kind: things a
user reasonably expects from the *category* "modern interactive
shell" were never promised, so they were never missed in review.
Autosuggestions are the canonical case: fish ships them built in,
zsh users install a plugin for them, bash users install ble.sh for
them — and crush had them filed under "known limitations", next to
syntax highlighting, as if they were exotic. They are not. They are
table stakes, and this cycle treats them that way.

Concrete gaps confirmed in the product (not just in docs):

| # | Gap | Evidence in current code |
|---|---|---|
| A | Listings are plain: external `ls` with no colours/icons by default, Tab candidate lists are uncoloured text | no `ls` builtin or default alias (`type ls` → `/usr/bin/ls`); `ed_list_candidates()` in `src/editor.c` prints bare names |
| B | No `startup.crush`: the startup script is called `config.crush`, is never created for the user, and a `startup.crush` file is silently ignored | `config_load()` in `src/config.c` only runs `config.crush`, only if it already exists |
| C | `crush config` does not work *inside* crush | the `crush` builtin in `src/builtins.c` accepts only `reload`; `crush config` at the prompt prints `usage: crush [reload]`, status 1. It only works as a process argument (`src/repl.c`) |
| D | The configurator works but does not feel like fisher: it opens on a fine-tuning list, the catalogue is one row inside it, there is no search/filter, no grouping, no icons, and the preview shows only the prompt | `src/configurator.c` (2,164 lines): `MODE_MAIN` first, catalogue behind row 0, flat list, text-only rows |
| E | No ghost autosuggestions | editor has no suggestion state at all; history is only reachable with Up |
| F | No syntax highlighting while typing | `ed_refresh()` writes the raw buffer; an invalid command looks identical to a valid one until Enter |
| G | No Ctrl-R history search; Up always walks the whole history, ignoring what was typed | no `0x12` handling in `src/editor.c`; `ed_history_move()` is positional only |
| H | No smart `cd`: no frecency jump (`z`), no directory history (`prevd`/`nextd`/`dirh`), no autocd, no `pushd`/`popd` | `cd` + `cd -` only, in `src/builtins.c` |
| I | Completion is contextual but shallow: no selectable menu, no descriptions, no subcommand/branch completion (e.g. `git ch<Tab>` completes files) | `src/complete.c` knows contexts, not commands; second Tab prints a static list |
| J | Command-not-found is a dead end: no "did you mean…?" | `src/exec.c` prints `crush: gti: command not found`, status 127, nothing else (backlog B3, never built) |
| K | Prompt shows the git branch only — no dirty/staged/untracked/ahead-behind state, no virtualenv segment | `{git}` reads `.git/HEAD` only (`src/prompt.c`) |
| L | No terminal integration: no OSC 7 (cwd) or OSC 133 (prompt/command marks), so terminals cannot restore tabs, jump between prompts or mark failures | no OSC emission anywhere |
| M | Editor lacks small obvious keys: Ctrl-Y (yank what Ctrl-U/K/W killed), Alt-. (last argument of previous command), edit-line-in-`$EDITOR` | kill operations discard text; no kill ring in `src/editor.c` |
| N | Backlog items B2/B3/B4/B7 (pipefail, did-you-mean, `jobs -l`/`disown`, `crush doctor`) were listed cheapest-first and still never landed | `false \| true; echo $?` → `0`; `disown` → 127; `jobs -l` silently ignores `-l` |

Items A–F are Gustavo's corrections and are mandatory this cycle.
G–N come from the research below; the cheap, essential ones join
the cycle, the rest are explicitly deferred with reasons.

## Research: what modern-shell users expect

Method: read what fish, zsh, bash, nushell, elvish and xonsh ship,
and — more revealing — what their users *install on top*. A popular
addon is evidence of a missing native feature: nobody maintains a
plugin for something the shell already does well. The table after
this section maps each popular addon to the gap it reveals and to
the native crush proposal.

### What the shells themselves ship

- **fish** is the reference for "works with nothing to configure":
  autosuggestions (grey ghost text from history, Right/Ctrl-F
  accepts, Alt-Right accepts one word), syntax highlighting
  (invalid commands red, valid paths underlined), tab completions
  with descriptions generated from man pages plus hand-written
  specs, abbreviations that expand visibly as you type, universal
  variables shared across sessions, directory history
  (`prevd`/`nextd`/`dirh`/`cdh`, Alt-Left/Right), private mode,
  and `fish_config` for colours/prompts. Its startup file is
  `~/.config/fish/config.fish`, read automatically.
  ([fish tutorial](https://manpages.debian.org/unstable/fish-common/fish-tutorial.1.en.html),
  [fish interactive use](https://fishshell.com/docs/4.0/interactive.html))
- **zsh** ships the machinery (programmable completion with menus
  and descriptions, spelling correction, shared history, directory
  stack with `AUTO_PUSHD`, hooks `precmd`/`preexec`/`chpwd`, vi
  mode, glob qualifiers and `**`) and leaves the experience to
  frameworks: Oh My Zsh (300+ plugins, 150+ themes) plus external
  plugins for the two features everyone wants first.
  ([Oh My Zsh plugins](https://www.ohmyzsh.org/oh-my-zsh-plugins),
  [zsh hooks](https://blog.blackwell-systems.com/posts/zsh-hooks-guide/))
- **bash** ships Ctrl-R reverse search, history expansion
  (`!!`, `!$`), programmable completion, and options users enable
  in every guide: `autocd`, `cdspell`/`dirspell`, `globstar`,
  `histappend`. What bash does *not* ship — highlighting and
  autosuggestions — is exactly what ble.sh exists to bolt on.
  ([bash productivity](https://bluz71.github.io/2023/06/02/maximize-productivity-of-the-bash-shell.html),
  [ble.sh](https://github.com/akinomyoga/ble.sh/wiki/Manual-%C2%A71-Introduction))
- **nushell** differentiates on structured data (tables you can
  `where`/`sort-by`/`select`), a configurable completion/history
  menu system, keybindings, hooks, and rich error reporting; its
  `ls` is a built-in, coloured, typed listing — not an external
  program. ([Nushell 0.117](https://www.nushell.sh/blog/2026-11-09-nushell_v0_117_0.html))
- **elvish** differentiates on editor modes: completion mode with
  arrow-key candidate navigation, a searchable history list mode, a
  location mode listing visited directories, a file-navigation
  mode, right prompt, and programmable argument completers.
  ([elvish edit reference](https://elv.sh/ref/edit.html))
- **xonsh** differentiates on Python integration, and gets its
  editor (highlighting, completion menus, Ctrl-R) from
  prompt-toolkit, with fish-like autosuggestions as an extension
  (xontrib). ([xonsh prompt](http://Xon.sh/prompt.html))

### Addon mining: popular addon → gap → native crush proposal

| Popular addon / integration | Gap it reveals | Native crush proposal | Cycle |
|---|---|---|---|
| zsh-autosuggestions; ble.sh auto-complete; xontrib-autosuggestions (fish: built in) | The shell does not predict from history; retyping long commands | Ghost autosuggestions from history, Right/Ctrl-F/End accept, Alt-Right one word, config toggle | **This cycle (P0-01)** |
| zsh-syntax-highlighting / fast-syntax-highlighting; ble.sh highlighting (fish/nushell/xonsh: built in) | Typos are only discovered after Enter | Live highlighting: valid/invalid command, strings, variables, operators, existing paths underlined | **This cycle (P0-02)** |
| fzf shell integration (Ctrl-R/Ctrl-T/Alt-C); atuin; zsh-history-substring-search; elvish histlist | History is a list you walk, not a database you search | Native Ctrl-R incremental fuzzy/substring search + Up prefix search; no external fzf/atuin needed | **This cycle (P0-03)** |
| z / zoxide / autojump; Oh My Zsh `z`; fish `z` plugin | `cd` has no memory; full paths every time | Native frecency `z` builtin + directory history `prevd`/`nextd`/`dirh` + autocd for path-like words | **This cycle (P0-04)** |
| eza/exa, `ls --color` aliases, nushell built-in `ls` | Default listings are unreadable: no colour, no icons, no type cues | Native `ls` builtin: colours (LS_COLORS subset), icons, dirs first, `-l`/`-a`/`-1`/`-h`/`-F`; Tab candidate list gets the same treatment | **This cycle (P0-05)** |
| Oh My Zsh `git`/`docker`/`kubectl` plugins; zsh-completions; fish man-page completions; carapace; fzf-tab | Completion knows files, not commands: no subcommands, flags, branches, descriptions, or selectable menu | Selectable completion menu with descriptions + native starter specs (`git` subcommands/branches, `crush` subcommands, common flags); generic spec format later | **This cycle (P0-06)**, format later |
| Powerlevel10k; Tide; Starship; Oh My Zsh themes | Prompt does not show repo *state*, context, or duration well; configuration needs a wizard | Keep crush's format/themes; add `{git_status}` (dirty/staged/untracked/ahead/behind) and `{venv}`; configurator preview shows them | **This cycle (P0-07)** |
| fisher; Oh My Zsh; antidote/zinit; xontribs | Users want one-key install/remove/list of extras, themes and prompts without editing files | The configurator *is* crush's fisher: catalogue first, grouped, searchable, apply/remove in one key, built-in catalogue, no network | **This cycle (P0-08)** |
| fish_config; `p10k configure`; Tide configure wizard | Configuration by editing JSON/rc files is undiscoverable | `crush config` TUI reachable from inside crush and from the CLI, live preview, toggles for the new editor features | **This cycle (P0-08/P0-09)** |
| Oh My Zsh `command-not-found`; distro command-not-found handlers | A typo is a dead end | "Did you mean…?" from builtins/aliases/`$PATH` (edit distance ≤ 2); package suggestions later (needs distro data) | **This cycle (P0-10)** |
| Oh My Zsh `sudo` (Esc-Esc), `extract`/`x`, `colored-man-pages`, `copypath`/`copyfile`, `web-search`, `git` aliases; fish sponge/puffer | Small daily frictions have no native answer | Ship as one-key extras in the configurator catalogue (snippets in `startup.crush`), not as builtins; Esc-Esc sudo as editor key if cheap | **This cycle (P0-08 extras)**, Esc-Esc later |
| autopair.fish; zsh-autopair | Quotes/brackets are typed twice and mismatched | Auto-close pairs in the editor, typing over the closer | Later: easy to make annoying; needs its own design pass with paste/continuation |
| `done` (fish), bgnotify (Oh My Zsh) | Long commands finish unnoticed in another tab | OSC 133 marks let the terminal notify; native duration already in prompt | **This cycle via OSC (P0-11)**; desktop notification later |
| direnv; mise/asdf shell hooks; zsh `chpwd` hooks | Per-directory environment is manual | Hook system (`precmd`/`preexec`/`chpwd`) + direnv-style loading | Later: needs functions or a hook-command design; security model (allow-list) must come first |
| atuin sync; zsh `SHARE_HISTORY`; fish universal variables | History/settings do not follow the user across sessions/machines | Append history immediately and merge across sessions; universal variables | Later: merge semantics and privacy need care; local Ctrl-R first |
| fzf-tab; elvish completion mode; nushell menus | Static candidate lists force retyping | Selectable menu (see completions row) | **This cycle (P0-06)** |
| bat, ripgrep, fd integrations | Viewing/searching files is plain | Not the shell's job; crush should not clone general tools. Catalogue extra may alias them if installed | Later / catalogue only |
| Oh My Zsh `history`, `aliases` (`als`) plugins | `history`/`alias` output is hard to search | `history` gains substring argument; `alias` output sorted | **This cycle (P0-03/P0-12)** |

Sources for the addon rows:
[zsh plugins ranked](https://devresourc.es/blog/best-zsh-plugins),
[Oh My Zsh plugins](https://www.ohmyzsh.org/oh-my-zsh-plugins),
[Oh My Zsh plugin wiki](https://github.com/ohmyzsh/ohmyzsh/wiki/Plugins-Overview),
[fish plugins](https://www.bitdoze.com/best-fish-shell-plugins/),
[fisher](https://github.com/jorgebucaran/fisher),
[fzf/zoxide/atuin/eza](https://zyvop.com/your-terminal-deserves-better-10-command-line-tools-developers-are-switching-to-ijfpa.md),
[eza manual](https://man.archlinux.org/man/extra/eza/eza.1.en),
[Starship](https://terminal-life.com/tools/starship/),
[ble.sh](https://github.com/akinomyoga/ble.sh/wiki/Manual-%C2%A71-Introduction),
[OSC 7/133](https://kaku.fun/blog/shell-integration-osc),
[direnv](https://man.archlinux.org/man/direnv.1.en).

### Essentials vs differentiators

**Obvious/essential — absence is a defect** (all in this cycle
unless marked): ghost autosuggestions, syntax highlighting,
Ctrl-R history search, Up prefix search, selectable completion
menu with descriptions, subcommand/branch completion for common
tools, coloured/icon listings, smart `cd` (`z`, directory history,
autocd), did-you-mean, git-state prompt segment, startup file that
exists and runs automatically, configuration reachable from inside
the shell, kill/yank and Alt-. in the editor, `pipefail`,
`jobs -l`/`disown`, config doctor/validation. Command
substitution `$(...)`, brace expansion and functions/control flow
are also essential *language* features, but they are a separate,
riskier jump; they are first in the deferred queue below, not
silently dropped.

**Differentiators — crush can be better than the incumbents**:
child-process control and death reports (already the specialty),
a fisher-style configurator with no network and no plugin files,
native `ls`/`z`/history-search with zero external dependencies,
`--trace` narration, OSC 133 marks by default, abbreviations that
expand visibly (fish-style) on top of aliases.

**Explicitly not chasing**: structured-data pipelines (nushell),
Python-in-shell (xonsh), a plugin repository with third-party code
(fisher/Oh My Zsh model — crush's catalogue stays built-in),
cloning bat/ripgrep/fd as builtins.

## Already built (do not re-propose)

- **Lexer/parser**: raw words (quotes/escapes preserved for the
  expander), `#` comments, `|`, `&&`, `||`, `;`, `&`, and ordered
  redirections: `>`, `>>`, `<`, `2>`, `2>>`, `1>&2`, `>&2`, `<&0`,
  `3>file`, `2>&-`, `&>file`, `&>>file`, `>&file`. Syntax errors
  report a column and exit status 2; incomplete lines continue.
- **Expansion**: `$VAR`, `${VAR}`, `${VAR:-default}` and friends
  (`-`, `:=`, `=`, `:+`, `+`, `${#VAR}`), `$?`, `$$`, `$!`, `$0`..`$n`,
  `$#`, `$@`/`$*`, `~`, `~/`, `~user`, glob (`*?[` unquoted only, no
  match keeps the literal). No word splitting after expansion.
- **Aliases**: every command position (after `|`, `;`, `&&`, `||`,
  `&`), chaining, self-reference guard, trailing-blank rule.
- **Exec**: pipelines with process groups and terminal handover,
  lone builtins in-process (with redirection save/restore),
  `timeout N cmd` via `alarm`, 127/126 conventions, signal →
  `128+n`, `--trace` narration of fork/pipe/dup2/execvp.
- **Jobs**: whole-pipeline registration, running/stopped/done
  states, single reaper with a status cache (no stolen statuses, no
  zombies), death reports with duration and signal name, `jobs`,
  `fg`, `bg`, `kill` (pid and `%job`), `wait`, `reap`. Ctrl-Z stops
  a foreground job; Ctrl-Z at the prompt suspends the shell itself.
- **Builtins**: `cd` (with `-`, `PWD`/`OLDPWD`), `exit`, `export`,
  `unset`, `echo -n`, `pwd`, `history [<text>]`, `alias`/`unalias`,
  `abbr`, `source`/`.`, `env`, `set trace`/`set pipefail`, `trace`,
  `crush [reload|config|doctor]`, `type`, `ls`, `z`, `prevd`/
  `nextd`/`dirh`, `disown`, `help`, `true`/`false`/`:`, `wait`.
  Autocd and did-you-mean included.
- **Line editor** (own, no readline): ghost autosuggestions,
  syntax highlighting, Ctrl-R search, Up prefix search, kill ring,
  Alt-., arrows/Home/End, Ctrl-A/E/B/F/K/U/W/L, contextual Tab
  completion with a selectable menu (builtins, aliases, `$PATH`,
  directories after `cd`/`z`, `$VAR`, `%job`, files, `git`/`crush`
  subcommands, branches, signals), multiline continuation,
  bracketed paste, wide-glyph cursor maths, wrap-safe redraw.
- **Prompt**: configurable format with `{cwd}`, `{cwd_short}`,
  `{cwd_icon}`, `{git}`, `{git_status}`, `{venv}`, `{distro}`,
  `{user}`, `{host}`, `{time}`, `{status}`, `{exit_code}`,
  `{duration}`, `{jobs}`, `{newline}`; seven themes,
  bright/style/hex colours, `NO_COLOR` and `TERM=dumb` honoured,
  OSC 7/133 integration.
- **Config**: `config.json` (tolerant flat-key reader) +
  `startup.crush` (auto-created, interactive only; legacy
  `config.crush` migrated/supported), `crush config` catalogue
  manager (also inside crush) with presets/extras/font & icons,
  unknown keys preserved on save (top level and nested), atomic
  writes, `CRUSH_CONFIG_DIR` / `XDG_CONFIG_HOME` /
  `CRUSH_NO_CONFIG`, `crush doctor`.
- **History**: persistent, atomic `0600` saves, dedup, leading-space
  opt-out, saved even on SIGTERM/SIGHUP.
- **Modes**: interactive REPL, `-c` (multi-line strings work),
  script files with positional parameters, stdin scripts with
  continuation, `--help`, `--version`, `--trace`, `--no-config`.

## Known limitations (deliberate, for now)

These are scope decisions, not oversights. Scripts for crush are
sequences of commands joined by `&&`/`||`/`;`/`|`/`&`.
**Cycle status (2026-12-26): P0-01…P0-13 are implemented and
verified in the product** — see the verification record at the end
of [ACCEPTANCE.md](ACCEPTANCE.md). The audit gaps A–N above are
closed; what remains below is the deliberate scope boundary.

- **No control flow or functions**: no `if`/`while`/`for`/`case`,
  no `name() { ...; }`, no arrays, no `[[ ]]`. `exec`, `trap`,
  `read`, `umask`, `ulimit` are also absent.
- **No command substitution or arithmetic**: `$(...)`, backticks
  and `$((1 + 2))` are literal text. `${VAR#pat}`, `${VAR:?msg}`
  and friends expand to empty. First deferred language item (B1).
- **No brace expansion or here-docs**: `{a,b}.txt`, `<<EOF` and
  `<<<"text"` are not special. `**` is a plain glob, not recursive.
- **No word splitting** after expansion (by design): `X="a b";
  printf '[%s]\n' $X` prints one bracketed word. `$@`/`$*` join
  with single spaces.
- **`timeout` is a prefix, not the coreutils program**: it shadows
  `/usr/bin/timeout` in command position and only accepts whole
  seconds (`timeout 2 cmd`, `timeout 2s cmd`).
- **Editor**: syntax highlighting, ghost autosuggestions and
  wrap-safe refresh are built (P0-01/P0-02, verified at 40 columns
  with resize). Very long pasted blocks still redraw as one
  logical line; content and execution are unaffected.
- **Per-job terminal modes** are not saved/restored (a job that
  changes termios and is stopped may leave the terminal odd until
  `fg`); most commands cope.
- **Config JSON reader** is a flat-key extractor, not a full
  parser: the first occurrence of a key name wins at any nesting
  level (the dotted keys whose leaf is not unique —
  `listing.enabled`, `navigation.z`, `icons.mode`, `font.name`,
  `terminal.*`, `greeting.enabled`, `completion.enabled` — are
  looked up scoped inside their object), and a malformed file
  warns and falls back to defaults. `crush doctor` names
  unknown/typo'd keys and invalid values (P0-12).

## This cycle (finite set)

The cycle implements exactly P0-01…P0-13 in
[ACCEPTANCE.md](ACCEPTANCE.md) — no more, so it can finish and be
verified item by item in the product:

| Item | What | Value / cost | Owner |
|---|---|---|---|
| P0-01 | Ghost autosuggestions from history | essential / M | editor |
| P0-02 | Syntax highlighting + wrap-safe refresh | essential / M | editor |
| P0-03 | Ctrl-R fuzzy history search, Up prefix search, `history <text>` | essential / M | editor |
| P0-04 | Smart `cd`: `z` frecency, `prevd`/`nextd`/`dirh`, autocd | essential / M | builtins |
| P0-05 | Native `ls` with colours/icons + coloured candidate lists | essential / M | builtins + editor |
| P0-06 | Completion menu with descriptions; `git`/`crush` starter specs | essential / M | completion |
| P0-07 | `{git_status}` and `{venv}` prompt segments | essential / S–M | prompt |
| P0-08 | Configurator redesign: catalogue-first, grouped, searchable, preview of prompt+listing+ghost | essential / M | configurator |
| P0-09 | `startup.crush` automatic (+ legacy `config.crush`), `crush config` inside crush | essential / S–M | config |
| P0-10 | Did-you-mean on command-not-found | essential / S | exec |
| P0-11 | OSC 7 + OSC 133 terminal integration, window title | differentiator / S | repl/editor |
| P0-12 | `set pipefail`, `jobs -l`, `disown`, `crush doctor`, Ctrl-Y/Alt-. editor keys, abbreviations (`abbr`) | essential / S each | core + editor |
| P0-13 | Visual identity: `{distro}` logo symbol (auto-detected, Arch/Pop!_OS/…), font & icon-mode chooser with glyph test and fallback, identity presets, optional greeting | differentiator / S–M | designer + configurator |

### Visual identity (P0-13): font, distro symbols, presets

Gustavo asked the idealizer and the designer to shine here, so this
is deliberately more than a checklist item. Research anchors:
Starship's `[os]` module maps the detected OS/distro to a Nerd
Font logo glyph in the prompt
([OS symbols](https://deepwiki.com/vegcom/Starship-Twilite/2.6-os-symbols));
Nerd Fonts patch developer fonts with icon sets including
`nf-linux-*` distro logos, and the honest constraint is that a
shell **cannot change the terminal's font** — it can only detect,
guide, preview and fall back gracefully
([Nerd Fonts](https://gitlab.agsys.io/mirror/github.com/ryanoasis/nerdfonts/-/tree/b3c1735f4c3de81fdb932e365858b065ef45b7ea));
fastfetch shows how much identity a distro logo plus a colour
palette carries at startup
([fastfetch](https://tux.fan/2026/08/13/fastfetch-linux-system-info-2026/)).

Proposals, in cycle order:

1. **`{distro}` prompt placeholder** — auto-detects from
   `/etc/os-release` (`ID`, then `ID_LIKE`) and renders the Nerd
   Font logo glyph in the distro's brand colour: Arch, Pop!_OS,
   Debian, Ubuntu, Fedora, NixOS, openSUSE, Manjaro, EndeavourOS,
   Gentoo, Void, Alpine, Mint, plus generic Linux/Tux and a crush
   crab. Manual override (`prompt.distro`: `auto`, a distro id,
   `crab`, `none`, or a literal custom glyph) for SSH/containers/
   showing off. Unknown distro → generic glyph, never a box.
2. **Font & icon chooser in the configurator** — a "Font & icons"
   catalogue section that (a) lists installed Nerd Fonts via
   `fc-list` when available, (b) shows a live glyph test line
   (distro logos, folder/file/git icons, powerline separators),
   (c) asks the only question that matters — "do these render as
   icons, not boxes? y/n" — and stores `icons.mode`
   (`nerd`/`unicode`/`ascii`/`none`) accordingly, (d) prints the
   exact one-line snippet to set the chosen font in kitty,
   Alacritty, WezTerm, Ghostty, foot and GNOME Terminal, and
   (e) records `font.name` in config.json so `crush doctor` can
   report it. Every icon consumer (`ls`, candidate menu,
   configurator, `{distro}`) honours the mode with a real
   fallback, so no Nerd Font never means tofu boxes.
3. **Identity presets** — one-key catalogue presets that bundle
   format+symbol+theme+distro: *Arch* (logo + blue), *Pop!_OS*
   (logo + teal/orange), *Crab* (🦀 symbol, crush colours),
   *Catppuccin* and *Tokyo Night* themes (the two palettes users
   currently install Starship/Tide to get), *Powerline* (segment
   separators, needs the glyph test to pass), *Plain* (no icons,
   no colour, for servers/SSH).
4. **Optional greeting** — a small, fast, native startup greeting
   (crab + distro logo + version + one-line hint), off by default,
   toggle in the configurator; the fastfetch itch without forking
   an external tool or slowing startup. Never in scripts/`-c`.
5. **Surprises worth prototyping after P0-13** (not this cycle):
   transient prompt (collapse old prompts to just the symbol,
   Powerlevel10k-style), right prompt (`{time}`/`{duration}` on
   the right), per-directory prompt accent colour, seasonal/
   time-of-day symbol, and a `crush fetch` mini system summary.
   Each needs editor redraw work that must not destabilise
   P0-01/P0-02.

Abbreviations are in P0-12 deliberately: fish treats them as a
headline feature, they are cheap once the editor can rewrite the
line visibly, and aliases alone do not cover "expand where I can
see it, full command in history".

## Backlog after this cycle, in order

### B1. Command substitution `$(...)` — M, essential language
`echo today is $(date +%F)`, with nesting and quotes inside; capture
the child's stdout, strip trailing newlines. The lexer must balance
parentheses; the expander runs `run_line` in a child with stdout
wired to a pipe. Test: `echo $(echo a; echo b)` → `a b`;
`X=$(exit 3); echo $?` → `3`. Deferred only because the editor/
config corrections are this cycle's mandate; it is the first item
of the next cycle.

### B2. Brace expansion and opt-in globstar — S–M, essential language
`echo {one,two}.txt`, `mkdir -p proj/{src,tests}`, `{1..10}`;
recursive `**/*.c` behind `set globstar on` so current globbing is
unchanged. (Was B6.)

### B3. Hooks and per-directory environment — M, differentiator
`precmd`/`preexec`/`chpwd` hook commands registered from
`startup.crush`, then direnv-style `.envrc` loading with an
allow-list. Needs a security design before code: entering a
directory must never execute untrusted code silently.

### B4. Shared history and universal variables — M, differentiator
Append each command to the history file immediately and merge other
sessions' entries before each prompt (zsh `SHARE_HISTORY`, atuin
local mode); `set -U`-style variables persisted and shared across
sessions (fish). Privacy and merge-order semantics first.

### B5. Programmable completion specs — L, essential eventually
Declarative per-command specs (subcommands, flags, descriptions)
loaded from `~/.config/crush/completions/`, plus generation from
`--help`/man pages (fish/carapace model). P0-06's native starter
specs prove the menu/descriptions UX first. (Was B10.)

### B6. Here-docs `<<EOF` and here-strings `<<<"text"` — M
Input redirection from the line/script itself, with `$VAR`
expansion switchable via `<<'EOF'`. Needs multiline lexing in the
REPL and scripts. (Was B5.)

### B7. Arithmetic `$((...))` — M
Integer expression evaluator with bare variable names. Division by
zero is a clear error, status ≠ 0, shell stays alive. (Was B8.)

### B8. Functions and minimal control flow — L
`name() { ...; }` with its own positional parameters, then
`if cmd; then ...; fi` and `while cmd; do ...; done` over the same
AST. The biggest parser/executor jump on this list; a scope
decision of its own. (Was B9.)

### B9. Editor depth: vi mode, autopair, edit-in-`$EDITOR`, undo — M
Vi keybindings (zsh/ble.sh/nushell all offer them), auto-closing
pairs, Ctrl-X Ctrl-E to edit the line in `$EDITOR`, Ctrl-_ undo.
Each is small; together they need an editor-mode design so they do
not fight ghost text and highlighting.

### B10. Fuzzing and startup benchmark — M
libFuzzer/AFL harness over `lex_line` + `parse_list` +
`expand_word` with a corpus of real lines; prompt latency measured
(target <10 ms outside a git repo, and the new highlighting/ghost
path measured per keystroke) and recorded here. (Was B11.)

Retired from the old backlog because this cycle absorbs them:
old B2 (`pipefail`; `set -e` remains unbuilt and unpromised — it
interacts badly with interactive use and needs its own decision),
old B3 (did-you-mean → P0-10), old B4 (`jobs -l`/`disown`/status
panel → P0-12), old B7 (`crush doctor` → P0-12).

## Quality gate

The cycle is done when all of this passes on a clean machine:

- `make clean && make` with zero warnings (`-Wall -Wextra`, gcc
  and clang), `make test` green from scratch.
- Every P0 item in ACCEPTANCE.md verified *in the product* by the
  idealizer, one by one, using the PTY/golden tests named there —
  an item with no failing-then-passing test is not done.
- The golden suite covers pipes, every redirection form in both
  orders, `&&`/`||`/`;`/`&`, quotes/escapes, expansion, glob,
  aliases in every command position, `source`, config in a
  temporary HOME — checking stdout, stderr and status.
- PTY tests pass: Ctrl-C/Ctrl-Z (job and shell), completion,
  history across sessions, bracketed paste, the configurator, and
  the new ghost/highlight/search/menu behaviour.
- The ASan/UBSan build (`make debug`) runs the whole suite with
  no reports, leaks included.
