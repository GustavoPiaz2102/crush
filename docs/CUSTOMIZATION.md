# Customising crush 🦀

*crush — C-based · Userland Shell*

Two files, each with its own job. With neither of them crush opens
with the defaults and works the same — customising is optional,
never required.

| File | What it is | What it is for |
|---|---|---|
| `~/.config/crush/config.json` | declarative | prompt, colours, theme, editor, listing/icons, terminal, greeting, history, jobs, completion |
| `~/.config/crush/startup.crush` | executable | aliases, `export`, startup commands |

Load order: `config.json` first, then `startup.crush` — and the
`.crush` file only runs in interactive sessions (scripts and pipes
are unaffected). `startup.crush` is created automatically, with a
commented template, on the first interactive start. The old name,
`config.crush`, is legacy: when only it exists its contents are
migrated into `startup.crush` behind a migration header (the
legacy file is kept untouched, and the migrated copy runs alone
so nothing executes twice). When both files exist independently,
the legacy `config.crush` runs first and `startup.crush` second,
so the newer file wins on conflicts. Inside crush, `crush reload`
re-reads both without restarting; deleting a key from the JSON
really undoes its value, because a reload starts from the
defaults again.

Useful environment variables: `CRUSH_CONFIG_DIR` moves the config
directory, `XDG_CONFIG_HOME` is honoured (`$XDG_CONFIG_HOME/crush/`),
and `CRUSH_NO_CONFIG=1` ignores both files (handy for testing;
an empty value or `CRUSH_NO_CONFIG=0` means config is enabled,
everywhere — loader, prompt, configurator and doctor agree).
`NO_COLOR` (any value, including empty) and `TERM=dumb` disable
prompt and configurator colours.

## Interactive manager: `crush config`

No JSON editing needed. `crush config` — from the command line or
inside crush, where changes apply to the live shell immediately —
opens on the catalogue, like a plugin manager minus the confusion:
no browser, no repositories, no dependencies. Seven sections
(`Tab`/`Shift-Tab` or `1`–`7`):

- **Look** — identity presets (My distro, Arch rice, Pop!_OS clean,
  Dracula lab, Nord cabin, Gruvbox retro, Catppuccin, Tokyo Night,
  Crab shell, Colourblind-safe, Mono typewriter, Plain & fast),
  themes (`default`, `dracula`, `nord`, `gruvbox`, `mono`, `paper`,
  `okabe`) and prompt presets, each tagged `[applied]` /
  `[available]` with colour swatches.
- **Prompt** — format (presets or manual edit), symbol (including
  distro logos and 🦀), distro logo picker (auto-detected from
  `/etc/os-release`, or pick Arch, Pop!_OS, … yourself), and the
  prompt colours plus ghost colour from a palette grid.
- **Files & icons** — icon set (`auto`/`nerd`/`unicode`/`ascii`/`none`),
  listing colours, built-in `ls`, folders-first, `LS_COLORS`
  export, and per-category file colours.
- **Font** — a glyph self-test in your own terminal ("I see boxes"
  switches to simple symbols and remembers it), recommended Nerd
  Fonts, and the exact setting for your terminal. Your terminal
  owns the font; crush never installs one.
- **Shortcuts** — extras (useful aliases, git shortcuts, fast
  navigation, extract, coloured man pages, copypath, …) as cards
  showing the exact lines before Enter installs them.
- **Behaviour** — ghost autosuggestions, syntax highlighting,
  completion, job reports, history size, in plain language.
- **Startup** — where `config.json` and `startup.crush` live,
  their state (including legacy `config.crush`), and one Enter to
  create or migrate `startup.crush`.

A preview postcard is always visible (or one `p` away on small
terminals): the prompt after success and after failure, a sample
listing with colours and icons, and a sample edited line with
ghost text, highlighting and completion candidates. Browsing the
catalogue previews live; nothing is written until you choose.

| Key | What it does |
|---|---|
| `↑`/`↓` (or `j`/`k`) | move, preview updates live |
| `Enter` | catalogue: **apply/install and save**, one step; elsewhere open chooser / flip toggle |
| `r` | **remove/reset**: theme/preset back to the default, extra deleted, setting reset |
| `←`/`→` | change a value in place, preview live |
| `s` | save fine-tuning |
| `u` | undo the last change |
| `/` | search every setting, preset and extra |
| `?` | help overlay |
| `Esc` / `q` | back / quit (asks first if unsaved) |

**What gets written:**

- Themes, presets and fine-tuning go to
  `~/.config/crush/config.json` (honouring `CRUSH_CONFIG_DIR` /
  `XDG_CONFIG_HOME`; the directory is created if needed). Known
  keys are written at their current values and unknown keys
  already in the file are preserved verbatim, both at the top
  level and nested inside the known objects (`prompt`, `colors`,
  `editor`, `listing`, `font`, `history`, `jobs`, `completion`).
  If the existing file is malformed, it is copied to
  `config.json.bak` before being replaced. Writes are atomic
  (temp file + fsync + rename) and keep the file's previous
  permissions.
- Extras are managed snippets inside `startup.crush`, delimited by
  `# >>> crush config: <id> >>>` … `# <<< crush config: <id> <<<`
  marker comments. Installing first ensures `startup.crush`
  exists (template or legacy migration), then appends the block;
  removing cuts exactly that block from every startup file that
  holds it (`startup.crush` and a legacy `config.crush` alike).
  Your own lines are never touched. Inside crush, installed
  aliases work immediately, and removing an extra also undoes
  its live aliases/exports in the running shell — unless you
  redefined that name yourself after installing, in which case
  your definition stays. Standalone, changes apply to the next
  crush (or `crush reload`).

The next crush already opens personalised. Outside a terminal (or
with `TERM=dumb`), `crush config` prints the current configuration
and exits with an error instead of opening the UI. `NO_COLOR`
keeps the whole UI usable — selection, badges and toggles are text,
not just colour.

> Future idea, deliberately not built: installable third-party
> themes/plugins. The built-in catalogue covers this cycle; a
> remote catalogue would only be worth it if it kept the same
> one-key apply/remove model, with no manifests or hooks for the
> user to learn.

## Listings that explain themselves

With no configuration at all, `ls` on a terminal shows
directories, executables, symlinks and file categories in
distinct colours with icons — `Documents`, `Downloads`,
`Pictures`, `Music`, `Videos`, `Desktop`, home, `.config` and
git repositories each get their own symbol and hue, code /
images / archives / documents theirs, hidden files recede, and
broken symlinks stand out in underlined red. The Tab-completion
menu uses the same icons and colours (the text inserted into
your command line never contains them).

```text
~ ❯ ls
Desktop/    Downloads/  Music/      Videos/
Documents/  Pictures/   crush/      notes.md
deploy      backup.zip  photo.png   main.c
```

The pretty `ls` is a builtin for the common cases
(`-a -A -l -F -p -h -1 -r -t -S -d`,
`--group-directories-first`). Anything else — unknown flags,
pipes, redirections, scripts — is delegated to your system `ls`
with the arguments unchanged, so scripts see exactly what they
see today: plain, one name per line, no escape codes.
`ls --color=always` forces the pretty rendering into a pipe;
`--color=never` / `--icons=none` turn parts off on a terminal;
`CRUSH_LS=external` or `"builtin_ls": false` always delegates,
even with `--icons=...`. Directories group first by default
(`"dirs_first": false` opts out; `-r` reverses within the
groups, not the grouping). With `-t` and `-S` together, the
last flag wins.

Icons come in four sets, chosen by `"icons"` in the `listing`
object (or `CRUSH_ICONS` for one session, or `--icons=` per
call):

| Value | Meaning |
|---|---|
| `auto` (default) | Nerd Font glyphs when a Nerd Font is detected (or `CRUSH_NERD_FONT=1`), else unicode; none on `TERM=dumb`/non-UTF-8 |
| `nerd` | always Nerd Font glyphs (needs a Nerd Font, see below) |
| `unicode` | simple symbols any font has: `▸ ↓ ♪ ▶ ⎇` |
| `ascii` | plain ASCII glyphs, any terminal |
| `none` | no icons; colour, `/`, `*`, `@` still tell types apart |

`NO_COLOR` and `TERM=dumb` keep disabling colour everywhere.
If you already export `LS_COLORS`, crush respects it for
listings; if you don't, crush exports a generated one (with
your category overrides folded in) so external tools agree
(`"export_ls_colors": false` opts out, and your own value is
never replaced). Per-category overrides live in the same
object and win over `$LS_COLORS` — including the generated
one — so a colour chosen in the configurator is the colour
`ls` uses:

```json
"listing": {
  "icons": "auto",
  "listing_colors": true,
  "builtin_ls": true,
  "dirs_first": true,
  "export_ls_colors": true,
  "color_dir": "bold blue",
  "color_exec": "bold green",
  "color_link": "italic cyan",
  "color_broken": "bold red underline",
  "color_code": "yellow",
  "color_image": "magenta",
  "color_archive": "red",
  "color_doc": "white"
}
```

Delete a `color_*` line to go back to the theme/`LS_COLORS`
default for that category. `color_dir` covers every directory
(including the well-known folders and repositories),
`color_link` only working symlinks and `color_broken` only
broken ones.

## Your distro in the prompt

crush detects your distro from `/etc/os-release`. With Nerd
Font icons the `{distro}` placeholder shows its logo in brand
colour — Arch, Pop!_OS, Ubuntu, Debian, Fedora, and a dozen
more; with unicode icons an explicitly chosen distro shows a
badge like `[A]`, while `auto` shows nothing (no badge noise);
with icons off there is no logo, except a custom glyph or
`crab`, which are text, not icons:

```text
 ~/projects/crush (main) ❯
```

Placeholders `{distro}`, `{distro_name}`, `{os}` and
`{cwd_icon}` work in any format; the logo can also *be* your
prompt symbol. `"distro": "auto"` is the default; set an id
(`"arch"`, `"pop"`, …), `"none"`, `"crab"` (🦀), or a custom
glyph to choose yourself — picking a distro you are not
running is allowed, identity is taste. `CRUSH_DISTRO=pop`
overrides for one session. Identity presets (**My distro**,
**Arch rice**, **Pop!_OS clean**, **Dracula lab**, **Nord
cabin**, **Mono typewriter**, **Crab shell** 🦀, …) apply a
whole look — theme, prompt, symbol, icons — in one Enter in
the configurator. The theme catalogue includes `paper` for
light terminals and `okabe`, a colourblind-safe palette.

Terminal integration is on by default: OSC 7 (cwd reporting),
OSC 133 prompt marks, and a terminal title with the cwd and
running command. `"terminal": { "integration": false }` or
`{ "title": false }` turns parts off; `CRUSH_TERMINAL_INTEGRATION`
and `CRUSH_TERMINAL_TITLE` override per session. An optional
one-line greeting with the distro logo can open interactive
sessions; it is off by default — `"greeting": { "enabled": true }`
(or `CRUSH_GREETING=1`) turns it on.

## Fonts: the honest part

Your **terminal** renders the font; crush cannot install one
or reliably detect which you use. What crush does:
`crush config` → **Font** shows a self-test row of icons in
your own terminal — if they look like boxes □, one choice
switches crush to simple unicode symbols and remembers it —
recommends Nerd Fonts that suit a shell (JetBrainsMono,
FiraCode, Hack, MesloLGS, CaskaydiaCove, IosevkaTerm; size
11–13), and shows the exact setting for your terminal
(kitty, Alacritty, WezTerm, Ghostty, foot, Konsole, GNOME
Terminal, Windows Terminal) to copy into that terminal's own
configuration — crush shows the snippet, it does not write
other programs' config files. Your preferred font name is
remembered as `"font_family"` (the aliases `"font_name"` and
`"font": { "name": ... }` are also read) for those snippets;
by itself it changes nothing until the terminal uses the font.

## config.json — the declarative file

Ground rules:

- **Every key is optional.** Whatever is missing uses the default.
- **Unknown keys are ignored** — including keys starting with `_`,
  which are the way to comment a JSON file:
  `"_note": "this is a comment"`.
- **Grouping is only organisation.** `prompt`, `colors`, `history`,
  `jobs` and `completion` keep the file readable, but the parser
  looks each key up by name, at any nesting level. Practical
  consequence: **do not repeat the same key name** in two places —
  the first occurrence wins. (A key name inside a string value,
  e.g. a prompt format mentioning `"theme":`, does not count.)

### Prompt

```json
"prompt": {
  "format": "{cwd} {git} {status}",
  "symbol": "❯",
  "show_exit_code": true,
  "show_git": true,
  "duration_over_ms": 2000
}
```

- `format` — the prompt layout, with placeholders (table below).
  Text outside the braces appears as-is: `"{user}@{host} {cwd} »"`
  is fine.
- `symbol` — the status arrow character: colour `ok` when the last
  command succeeded, `error` when it failed. Try `$`, `➜`, `»`, `λ`.
- `show_exit_code` — show `[code]` in the prompt after a failure.
- `show_git` — show the `{git}` branch segment at all.
- `duration_over_ms` — show `took 3.2s` only when the previous
  command ran at least this long, in milliseconds. `0` always
  shows it; a huge number effectively disables it.
- `distro` — `auto`, `none`, a distro id, `crab`, or a custom
  glyph (see "Your distro in the prompt").

When the format contains `{status}`, `{exit_code}` or `{duration}`,
crush does not add the automatic version of that piece (the
trailing arrow, the `[code]` prefix, the `took` prefix). A
placeholder that expands to nothing swallows one neighbouring
space, so `"{cwd} {git} {status}"` has no double space outside a
repository.

### Prompt placeholders

| Placeholder | Becomes |
|---|---|
| `{cwd}` | current directory, `~` for home, in colour `cwd` |
| `{cwd_short}` | just the last path component |
| `{cwd_icon}` | folder/repo icon for the cwd (icon set permitting) |
| `{git}` | `(branch)` in colour `git`; empty outside a repo (detached HEAD shows the short hash; worktrees/submodules via a `.git` file work) |
| `{git_status}` | dirty/ahead/behind marks for the repo; empty when clean or outside one |
| `{venv}` | active Python virtualenv name; empty when none |
| `{distro}` / `{os}` | distro logo (see the distro section for when it shows) |
| `{distro_name}` | distro display name, e.g. `Arch Linux` |
| `{user}` | your user name, colour `user` |
| `{host}` | short machine name, colour `host` |
| `{time}` | current time `HH:MM`, colour `time` |
| `{status}` | the arrow (`symbol`), colour `ok`/`error` |
| `{exit_code}` | `[code]`, only after a failure (respects `show_exit_code`) |
| `{duration}` | `took 3.2s`, only above `duration_over_ms` |
| `{jobs}` | `[2 jobs]`, only when background jobs exist |
| `{newline}` | line break (two-line prompt) |

A two-line prompt, for example:

```json
"format": "{user}@{host} {cwd} {git}{newline}{status}"
```

### Colours

```json
"colors": {
  "cwd": "cyan", "git": "magenta", "ok": "green", "error": "red",
  "user": "blue", "host": "white", "time": "yellow",
  "ghost": "bright-black"
}
```

| Value | Example |
|---|---|
| basic name | `black red green yellow blue magenta cyan white` |
| no colour | `none` (any unknown name also means no colour) |
| bright name | `bright-cyan`, `bright-red`, … |
| style + colour | `bold cyan`, `dim white`, `italic magenta`, `underline green` (combinable) |
| background | `bg:blue`, `bold white bg:#123456` |
| hex (truecolor) | `#bd93f9` |

An invalid colour never breaks the prompt — at worst it is plain.
`NO_COLOR` and `TERM=dumb` turn all colours off.

### Themes

A theme is a built-in colour set. One line and done:

```json
{ "theme": "dracula" }
```

**Precedence:** default < theme < explicit colours in your
`config.json`. So pick a theme and override a colour or two on top
of it. (If you copy the full example, delete the `colors` block
for the theme to apply whole.)

| Theme | cwd | git | ok | error | user | host | time |
|---|---|---|---|---|---|---|---|
| `default` | cyan | magenta | green | red | blue | white | yellow |
| `dracula` | `#bd93f9` | `#ff79c6` | `#50fa7b` | `#ff5555` | `#8be9fd` | `#6272a4` | `#f1fa8c` |
| `nord` | `#88c0d0` | `#b48ead` | `#a3be8c` | `#bf616a` | `#81a1c1` | `#4c566a` | `#ebcb8b` |
| `gruvbox` | `#83a598` | `#d3869b` | `#b8bb26` | `#fb4934` | `#fabd2f` | `#928374` | `#fe8019` |
| `mono` | none | none | none | red | none | none | none |
| `paper` | `#1d4ed8` | `#be185d` | `#15803d` | `#b91c1c` | `#0e7490` | `#6b7280` | `#b45309` |
| `okabe` | `#0072b2` | `#cc79a7` | `#009e73` | `#d55e00` | `#56b4e9` | `#999999` | `#e69f00` |

A theme changes **colours only** — the prompt format stays yours.
An unknown theme name warns and falls back to the default.

### Editor, navigation, terminal and greeting

```json
"editor":     { "autosuggestions": true,
                "syntax_highlighting": true },
"navigation": { "z": true },
"terminal":   { "integration": true, "title": true },
"greeting":   { "enabled": true },
"font":       { "font_family": "JetBrainsMono Nerd Font" }
```

- `editor.autosuggestions` — ghost text from history while you
  type (Right/End accepts it; Enter always runs only what you
  typed). Matching is smart-case by default (see
  `completion.case_insensitive` below): typing `GIT` suggests
  `git status`, shown and accepted in the history entry's own
  casing. `editor.syntax_highlighting` — live colouring of the
  line being edited. Both need a colour terminal.
- `navigation.z` — `z words...` frecency jumps (`CRUSH_NO_Z`
  also disables; `prevd`/`nextd`/`dirh` are session history).
- `terminal.integration` / `terminal.title` — OSC 7/133 marks
  and the terminal title. Flat aliases `terminal_integration` /
  `terminal_title` work too.
- `greeting.enabled` — the one-line greeting on interactive
  start (off by default). Flat `greeting: true/false` and `greeting_enabled`
  work too.
- `font.font_family` — preferred font name for snippets
  (aliases `font_name`, `font.name`).

### History, jobs and completion

```json
"history":    { "file": "~/.local/share/crush/history",
                "max_entries": 5000, "ignore_dups": true },
"jobs":       { "report_deaths": true },
"completion": { "enabled": true, "case_insensitive": true },
"trace": false
```

- `history.file` — where history is saved (`~` expands). Without
  it, the default is `$XDG_DATA_HOME/crush/history`, else
  `~/.local/share/crush/history`. The file is written atomically
  with mode `0600`. `max_entries: 0` (or negative) disables
  history entirely. `ignore_dups` skips a line identical to the
  previous entry; a line starting with a space is never recorded.
- `jobs.report_deaths` — announce background jobs as they finish,
  with exit status or killing signal and duration, before the next
  prompt. `false` means silence (jobs still show in `jobs`/`wait`).
- `completion.enabled` — Tab completion in the line editor.
- `completion.case_insensitive` — smart-case matching for Tab
  completion and ghost autosuggestions (on by default; flat
  alias `case_insensitive_completion`). `GIT` completes and
  suggests `git`, `read` completes `README.md`, `$ho` completes
  `$HOME`, `git STAT` completes `git status`. Exact-case
  matches rank before case-insensitive ones, and the
  candidate's own casing replaces what you typed. Names that
  differ only by case (files, variables) are never merged.
  `false` restores exact-case prefix matching everywhere.
- `trace` — start with `--trace` diagnostics on (`set trace off`
  turns it off live; the `--trace` flag wins over the file).

## startup.crush — the executable file

crush code, line by line, interactive sessions only:

```sh
# a comment starts with #
export EDITOR=nvim

alias ll='ls -la'
alias gs='git status'
alias ..='cd ..'

# fastfetch   # uncomment if you have it installed
```

If one line fails, the next ones still run. And remember:
`crush reload` re-executes the whole file, so prefer lines that
can run again without side effects (aliases and exports are
perfect; appending to `PATH` duplicates on every reload —
harmless, but know it).

Aliases expand in every command position — after `|`, `;`, `&&`,
`||` and `&`, not just at the start of the line — and an alias
value ending in a blank makes the next word eligible too
(`alias sudo='sudo '`).

## Ready-made presets

### 1. Dracula in one line

```json
{ "theme": "dracula" }
```

### 2. Nord, classic user@machine

```json
{
  "theme": "nord",
  "prompt": { "format": "{user}@{host} {cwd} {git} {status}" }
}
```

### 3. Minimal mono

```json
{
  "theme": "mono",
  "prompt": { "format": "{cwd_short} {git} {status}", "symbol": "$",
              "show_exit_code": false, "duration_over_ms": 10000 }
}
```

### 4. Explicit gruvbox, no theme needed

```json
{
  "prompt": { "format": "{cwd} {git} {status}" },
  "colors": { "cwd": "yellow", "git": "magenta",
              "ok": "green", "error": "red" }
}
```

## What if the config is broken?

Soft failure, always — a bad config never stops crush from opening:

- **Missing file**: silence, all defaults.
- **Invalid JSON**: a warning
  (`crush: ...: invalid JSON, using defaults`) and crush opens
  with the defaults. A key with a value of the wrong type is
  ignored and that option keeps its default.
- **Unknown colour or theme**: no colour / default theme, prompt
  intact.
- **A bad line in `startup.crush`**: that line errors, the rest run.

To check the JSON before reloading:
`python3 -m json.tool ~/.config/crush/config.json` — if it prints
the file formatted, it is valid. Or run `crush doctor`: it
reports the config/startup state, theme, icons, distro and font
crush actually resolved, and warns about unknown keys (typos),
unknown themes and invalid icon modes. A `config.json` that is
not a regular file, is unreadable, or is absurdly large is
reported and ignored (defaults), never blocked on.
