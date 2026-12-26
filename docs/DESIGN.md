# crush — visual design specification 🦀

*crush — C-based · Userland Shell*

> **Status: implemented.** This was the normative specification
> for the visual cycle (P0-05/P0-08/P0-13 in
> [ACCEPTANCE.md](ACCEPTANCE.md)); the product now ships it, with
> the deviations recorded in ACCEPTANCE.md's verification record
> (notably the configurator's section layout). It is kept as the
> design rationale. User-facing summary:
> [CUSTOMIZATION.md](CUSTOMIZATION.md). Section 0 describes the
> pre-cycle product, for context.

## 0. Why this document exists

Before this cycle, crush was functionally strong and visually plain:

- There is **no `ls` builtin**, so `ls` is whatever external `ls`
  is on `$PATH`, with whatever `LS_COLORS` the environment happens
  to have (usually none set by crush). Directories and files share
  the same base colour, `Documents`/`Downloads`/`Pictures` carry
  no symbol, and nothing distinguishes code from images from
  archives at a glance.
- Tab-completion candidate lists are plain text (`src/editor.c`,
  `ed_list_candidates()`): a directory, an executable and a broken
  symlink look identical.
- `crush config` works, but it is one flat list of fourteen rows
  with a prompt-only preview. It feels like a settings form, not
  like a place a beginner would enjoy personalising their shell.
  There is no listing preview, no icon choice, no font guidance,
  no distro identity, no search, no help overlay, no undo.
- The prompt has no identity: no distro logo, no folder glyph,
  and the five themes are all dark-terminal palettes.

The fix is not "add some colours". It is a small, coherent visual
system — identity, listings, prompt and configurator sharing one
palette, one icon set and one preview — that looks good **with
zero configuration**, degrades gracefully on terminals and fonts
that cannot show it, and never changes what scripts and pipes see.

## 1. Principles

1. **Beautiful by default, configurable by choice.** A fresh
   crush with no config files already shows coloured, iconned
   listings, a distro-aware prompt and a welcoming configurator.
   Configuration exists to change taste, not to unlock basics.
2. **Pretty is for humans on terminals only.** Colour, icons and
   layout tricks appear only when stdout is a tty (or the user
   explicitly forces them with a flag). Pipes, redirections,
   scripts and `-c` output that is not a terminal stay byte-clean:
   no escapes, no icons, no reordering surprises.
3. **Never break the familiar tool.** The built-in `ls` handles
   the common cases beautifully and delegates everything else —
   unknown flags included — to the external `ls`, argv unchanged.
4. **Colour is never the only signal.** Directory vs file is also
   icon + trailing `/`; executable is also bold + `*` in no-icon
   mode; selected rows are also `❯` + reverse video; toggles are
   also `[x]`/`[ ]` text. `NO_COLOR` must lose decoration, not
   information.
5. **Honest about the terminal.** The terminal emulator renders
   the font; crush cannot install a font or reliably detect one.
   crush controls symbols, colours, presets, recommendations and
   — only with explicit opt-in — a backed-up edit of a known
   terminal's config file. It never pretends otherwise (§7).
6. **One system, four surfaces.** Prompt, listings, completion
   and the configurator preview all render through the same
   classifier, palette and icon tables, so what the configurator
   previews is exactly what the shell shows.
7. **Fast and quiet.** No subprocesses for listing colour, no
   network, no animation, no greeting banner by default, no
   per-entry `stat` storms beyond one `lstat` (plus at most one
   `.git` probe per directory). Startup stays instant.

Non-goals for this cycle: a file manager, image previews,
third-party theme/plugin downloads, and replacing GNU `ls` for
scripting. (Syntax highlighting and fish-style autosuggestions
were originally non-goals here; they landed anyway as
P0-01/P0-02.) The rest stays in [IDEAS.md](IDEAS.md) territory.

## 2. The visual identity system

### 2.1 Palette: one default, themes recolour everything

Today a theme is seven prompt colours. A theme becomes a full
identity: prompt colours **plus** listing colours **plus** the
configurator accent. The default palette uses ANSI colour names
(not hex) so it adapts to the user's terminal theme; named
themes use hex for a fixed look. Every colour value keeps the
existing spec syntax (`bold blue`, `bright-cyan`, `#bd93f9`,
`none`) parsed by `config_color_escape()`.

Default listing palette (dark and light terminals both legible,
because ANSI names follow the terminal's own scheme):

| Role | Default | Why |
|---|---|---|
| directory | `bold blue` | the classic, instantly read as "folder" |
| special directory (Documents, Downloads, …) | own hue per folder, bold (§3.3) | identity, not just type |
| git repository directory | `bold #f05033` (git orange) | a repo is not just a folder |
| home / `.config` | `bold bright-blue` / `bold bright-black` | landmarks |
| executable | `bold green` | "you can run this" |
| symlink (healthy) | `italic cyan` | a pointer, visually lighter |
| broken symlink | `bold red underline` | danger, also underlined |
| image | `magenta` | media family |
| video | `bright-magenta` | media family, hotter |
| audio | `bright-cyan` | media family, cooler |
| archive / disk image | `red` | "packed, careful" |
| code | `yellow` | the work product |
| shell script | `bold yellow` | code you can run |
| document / text | `white` (terminal foreground) | calm default |
| PDF / ebook | `bright-red` | document, but a sealed one |
| data (json/yaml/toml/csv/db) | `green` | structured, machine-read |
| config / dotfile config | `dim yellow` | present, not shouting |
| lock / key / secret (`.env`, `*.pem`) | `bold red` | handle with care |
| build file (Makefile, Dockerfile) | `bold magenta` | project machinery |
| README / LICENSE | `bold white underline` | read me first |
| hidden (any type) | category colour + `dim` | recessed, still typed |
| pipe / socket / device | `yellow` on black / `magenta` / `bold yellow` | rare, unmistakable |
| setuid / setgid | `bold white` on red background | LS_COLORS convention |
| sticky other-writable dir | black on green background | LS_COLORS convention |
| regular file, unknown type | terminal foreground (`none`) | silence is a colour too |

Background colours need one syntax extension to the colour spec:
a `bg:` prefix token, e.g. `"bold white bg:red"`, `"black
bg:green"`, `"bg:#3a3a3a"`. `config_color_escape()` learns it;
everything else about the spec is unchanged.

Theme listing palettes (directory / executable / symlink / code /
image / archive / document / hidden treatment). Prompt colours
stay as already documented; these are the additions:

| Theme | dir | exec | link | code | image | archive | doc | accent |
|---|---|---|---|---|---|---|---|---|
| `default` | bold blue | bold green | italic cyan | yellow | magenta | red | white | cyan |
| `dracula` | bold #bd93f9 | bold #50fa7b | italic #8be9fd | #f1fa8c | #ff79c6 | #ff5555 | #f8f8f2 | #bd93f9 |
| `nord` | bold #81a1c1 | bold #a3be8c | italic #88c0d0 | #ebcb8b | #b48ead | #bf616a | #d8dee9 | #88c0d0 |
| `gruvbox` | bold #83a598 | bold #b8bb26 | italic #8ec07c | #fabd2f | #d3869b | #fb4934 | #ebdbb2 | #fabd2f |
| `mono` | bold none | bold none | italic none | none | none | none | none | none |
| `paper` *(new, light)* | bold #1d4ed8 | bold #15803d | italic #0e7490 | #b45309 | #be185d | #b91c1c | #1f2937 | #1d4ed8 |
| `okabe` *(new, colourblind-safe)* | bold #0072b2 | bold #009e73 | italic #56b4e9 | #e69f00 | #cc79a7 | #d55e00 | none | #0072b2 |
| `distro` *(new, auto)* | brand colour, bold | bold green | italic cyan | yellow | magenta | red | white | brand colour |

Notes:

- `mono` keeps exactly one colour: broken symlink / error red.
  Everything else is weight and style only — the `NO_COLOR`
  experience, chosen on purpose.
- `paper` exists because every current theme assumes a dark
  terminal. `okabe` uses the Okabe–Ito palette, distinguishable
  under the common colour-vision deficiencies, and pairs every
  colour with a distinct icon so hue is never load-bearing.
- `distro` derives its accent and directory colour from the
  detected distro's brand colour (§6.2): Arch blue, Pop!_OS
  teal, Ubuntu orange, and so on. It is the "my machine, my
  shell" theme, and the configurator offers it first when a
  distro is detected.
- Special-folder hues (§3.3) and category hues are derived per
  theme from the table above (image hue for Pictures, exec hue
  for Downloads, and so on) rather than stored per theme, so a
  new theme is one row, not forty values. The `default` theme
  uses the explicit per-folder hues in §3.3.

### 2.2 Icon sets: nerd, unicode, none

Three sets, one meaning per slot. `icons` config (§9) selects:
`auto` (default), `nerd`, `unicode`, `none`.

- **nerd** — Nerd Font glyphs (private-use codepoints). One cell
  wide by design; `utf8_width()` must count the private-use
  ranges U+E000–U+F8FF and U+F0000–U+FFFFD as width 1.
- **unicode** — ordinary Unicode symbols present in virtually
  every font (no private use). Also one cell wide.
- **none** — no icon column at all (not blank spaces). Type is
  carried by colour, weight and the `-F`-style indicators.

`auto` resolution, in order (first match wins):

| Condition | Resolves to |
|---|---|
| `CRUSH_ICONS` env set (`nerd`/`unicode`/`none`/`auto`) | that value |
| `CRUSH_NO_ICONS` set (any value) | `none` |
| `TERM=dumb`, or stdout not a tty | `none` (and no colour) |
| `TERM=linux` (virtual console) | `unicode` |
| locale is not UTF-8 (`LC_ALL`/`LC_CTYPE`/`LANG` has no `UTF-8`) | `none` |
| otherwise (interactive, UTF-8, real terminal) | `nerd` |

Rationale: a modern terminal on a UTF-8 locale is overwhelmingly
likely to have — or to fall back to — a font with these glyphs,
and the configurator's icon self-test (§7.2) is one keystroke
away when it does not. `auto` never guesses `unicode`: if the
user sees boxes, the fix is explicit and remembered, not a
heuristic that flips between sessions.

`NO_COLOR` (any value, including empty) and `TERM=dumb` disable
**colour** everywhere, exactly as today. They do not by
themselves disable icons: a monochrome terminal with a Nerd Font
still gets shapes. `TERM=dumb` additionally forces `icons=none`
and makes `crush config` print its summary instead of opening
the TUI, as today.

### 2.3 Typography

crush does not choose the font — the terminal does (§7). What
crush owns typographically: one space after every icon, a
two-space gutter between listing columns, labels in sentence
case in the configurator, config keys shown dim next to their
plain-language label, and no ALL-CAPS shouting outside key names.

## 3. Listings: beautiful by default

### 3.1 Decision: a built-in `ls` that knows when to step aside

crush gains an `ls` **builtin**. It is not a GNU `ls` clone; it
is a pretty printer for the common cases with a strict
delegation rule for everything else:

- The builtin renders itself **only** when all of these hold:
  stdout is a tty, the session is interactive or `-c` (not a
  script file, not piped stdin), `builtin_ls` config is on, and
  every argument is in the supported set below.
- Otherwise — pipe, redirection, script, unknown flag, operand
  that looks like a flag after `--` mishandling, `CRUSH_LS=external`
  in the environment — it **execs the external `ls`** found on
  `$PATH` (in a child, waiting for it, returning its status)
  with the original argv byte-for-byte. Scripts therefore see
  exactly the `ls` they see today, including `--help`, `--version`,
  `--sort=…`, `-R`, `--time-style=…` and every other GNU/BSD flag.
- Explicit forcing beats the tty rule: `ls --color=always`
  renders pretty into a pipe (icons follow `--icons=always|auto|never`,
  defaulting to the resolved icon set); `--color=never` /
  `--icons=never` render plain on a tty. These two flags are
  consumed by the builtin and never delegated. Any other
  `--color` value delegates.
- Aliases keep working untouched: `ll='ls -la'` expands into the
  builtin; `alias ls='ls --color=auto'` terminates via the
  existing self-reference guard and lands in the builtin, which
  treats `--color=auto` as "tty decides" and renders.
- If no external `ls` exists on `$PATH` and delegation is
  required, the builtin renders plainly itself rather than
  failing: one name per line, no colour, no icons. A shell
  without `ls` is broken; crush should not make it worse.

Supported flags (combined short forms allowed, e.g. `-laht`):
`-a` (include `.`/`..`), `-A` (hidden, no `.`/`..`), `-l`
(long), `-1` (one per line), `-h` (human sizes in `-l`; implied
by `-l` — see §3.5), `-r` (reverse), `-t` (newest first), `-S`
(largest first), `-d` (list directories themselves), `-F`
(indicators on everything), `--` (end of flags), plus
`--color=auto|always|never`, `--icons=auto|always|never` and
`--group-directories-first` / `--no-group-directories-first`.
Anything else delegates. This set covers what people type
interactively; everything exotic is GNU's job.

The same renderer — one classifier, one palette, one icon
table, in a new `src/listing.c` / `include/listing.h` — also
powers completion candidate lists (§4) and the configurator
preview (§8.4). There is no second implementation to drift.

### 3.2 Classification: precedence

Each entry is classified once, from `lstat` (never following
symlinks for the entry itself) plus its name. First match wins:

1. **Broken symlink** (`lstat` is a link, `stat` fails).
2. **Symlink** (healthy). Target type noted for the indicator
   and the long format, but the entry is a link first.
3. **Special directory by name** (§3.3), including home itself,
   `.config`, and a directory containing `.git` (file or
   directory — one `lstat` probe, only for directories, only
   when `git_markers` is on; never a subprocess, never a dirty
   check).
4. **Directory.**
5. **Pipe / socket / device** by mode.
6. **Exact filename** (`Makefile`, `Dockerfile`, `README*`,
   `LICENSE*`, `.env`, `.gitignore`, `Cargo.toml`, … §3.4).
7. **Extension category** (§3.4), case-insensitive, last
   extension wins except compound archive extensions
   (`.tar.gz`, `.tar.xz`, `.tar.bz2`, `.tar.zst`).
8. **Executable** (any execute bit) — deliberately *after*
   extension, so `photo.png` with +x is still a picture, while
   an extensionless `deploy` with +x is an executable. Shell
   scripts are the one exception: `.sh`/`.bash`/`.zsh`/`.fish`/
   `.crush` classify as shell script at step 7 and get the
   executable weight when +x.
9. **Regular file.**

Hidden entries (name starts with `.`) then get `dim` added to
whatever colour they earned — except the landmark dot-directories
(`.config`, `.git`, `.ssh`, `.local`) and secret files, which
keep full strength: they are landmarks and warnings, not clutter.
Setuid/setgid and sticky-other-writable styling override the
foreground/background at the very end, LS_COLORS-style.

### 3.3 Special directories: the landmarks

Matched by exact name, at any depth, case-sensitive (these are
the xdg-user-dirs names; localised names are a documented
non-goal for this cycle). Also matched: the entry that *is*
`$HOME` (by device+inode, so `ls /home` marks your home), and
any directory containing `.git`.

| Name | Nerd glyph | Codepoint | Unicode | Default colour |
|---|---|---|---|---|
| *(home itself)* |  | U+F015 | ⌂ U+2302 | bold bright-blue |
| `Desktop` |  | U+F108 | ▭ U+25AD | bold cyan |
| `Documents` |  | U+F02D | ▤ U+25A4 | bold yellow |
| `Downloads` |  | U+F019 | ↓ U+2193 | bold green |
| `Pictures` |  | U+F03E | ▦ U+25A6 | bold magenta |
| `Music` |  | U+F001 | ♪ U+266A | bold bright-red |
| `Videos` |  | U+F008 | ▶ U+25B6 | bold bright-magenta |
| `Projects` / `dev` / `src` |  | U+F121 | ✎ U+270E | bold bright-cyan |
| `.config` |  | U+E615 | ⚙ U+2699 | bold bright-black |
| `.git` |  | U+E702 | ⎇ U+2387 | bold #f05033 |
| *(contains `.git`)* |  | U+E5FB | ⎇ U+2387 | bold #f05033 |
| `.ssh` |  | U+F023 | ⚿ U+26BF | bold red |
| `.local` / `.cache` |  | U+F115 | ▸ U+25B8 | dim blue |
| `node_modules` / `target` / `build` / `dist` / `__pycache__` / `.venv` |  | U+F115 | ▸ U+25B8 | dim blue |
| *(any other directory)* |  | U+F07B | ▸ U+25B8 | bold blue |

Every unicode fallback is exactly one cell wide and present in
ordinary fonts; a fallback needing two cells (`</>`, `<>`) is
rejected by design, or column maths rots.

Generated/dependency directories are dimmed on purpose: they are
the visual noise of every project listing, and recessing them is
half of why eza-style listings feel calm. This is the
`dim_generated` toggle (§9), on by default.

### 3.4 Files by category

| Category | Extensions / names (lowercase match) | Nerd | Unicode | Colour |
|---|---|---|---|---|
| image | png jpg jpeg gif webp svg bmp ico avif heic tif |  U+F03E | ▦ | magenta |
| video | mp4 mkv webm mov avi m4v |  U+F008 | ▶ | bright-magenta |
| audio | mp3 flac ogg opus wav m4a |  U+F001 | ♪ | bright-cyan |
| archive | zip tar gz xz bz2 zst 7z rar |  U+F1C6 | ▩ U+25A9 | red |
| disk image | iso img dmg |  U+F0A0 | ◎ U+25CE | red |
| pdf / ebook | pdf epub mobi |  U+F1C1 | ▤ | bright-red |
| document | md txt rst doc docx odt tex |  U+F15C | ▤ | white |
| spreadsheet | xls xlsx ods csv tsv |  U+F1C3 | ▦ | green |
| presentation | ppt pptx odp |  U+F1C4 | ▭ | bright-yellow |
| code | c h cpp hpp rs go py js ts jsx tsx java rb php lua pl swift kt scala hs ml ex erl clj |  U+F1C9 | ✎ | yellow |
| shell script | sh bash zsh fish crush |  U+F120 | `$` | bold yellow |
| web | html htm css scss |  U+F0AC | ◎ | bright-yellow |
| data | json yaml yml toml ini cfg conf xml |  U+F085 | ▦ | green |
| database | db sqlite sqlite3 |  U+F1C0 | ▦ | bold green |
| font | ttf otf woff woff2 |  U+F031 | `A` | magenta |
| executable (no ext, +x) | — |  U+F120 | ⚙ | bold green |
| symlink | — |  U+F0C1 | ↪ U+21AA | italic cyan |
| broken symlink | — |  U+F127 | ✗ U+2717 | bold red underline |
| lock / secret | `.env*`, `*.pem`, `*.key`, `id_rsa*`, `id_ed25519*`, `*.gpg` |  U+F023 | ⚿ | bold red |
| git file | `.gitignore`, `.gitmodules`, `.gitattributes` |  U+E702 | ⎇ | #f05033 |
| build file | `Makefile`, `Dockerfile*`, `CMakeLists.txt`, `meson.build`, `justfile` |  U+F0AD | ⚙ | bold magenta |
| readme / licence | `README*`, `LICENSE*`, `LICENCE*`, `CHANGELOG*`, `COPYING*` |  U+F02D | ▤ | bold white underline |
| regular file | everything else |  U+F15B | · U+00B7 | foreground |

Per-language devicons (a Rust crab for `.rs`, a snake for `.py`)
are a **stretch goal** behind the same table: the category icon
is the contract; language glyphs may replace the code icon for
the top languages (C, Rust, Python, Go, JS/TS) if the table
stays readable. Not required for acceptance.

### 3.5 Layout: grid, long, one-per-line

**Grid (default).** Column-major like GNU `ls` (read down, then
across), computed from the widest entry: icon (1) + space +
name + indicator, two-space gutter, as many columns as fit the
terminal width. Names are never truncated in `ls`; an entry
wider than the terminal forces one column and wraps naturally.
Directories sort first (`dirs_first`, on by default;
`--no-group-directories-first` or config turns it off), then
case-insensitive alphabetical within each group; `-t`/`-S`
replace the key (mtime/size, newest/largest first), `-r`
reverses the whole order. Hidden entries are omitted unless
`-a`/`-A`. An empty directory prints nothing and exits 0 —
familiar beats chatty.

Indicators: directories always get a trailing `/` (it is
information, not decoration, and it survives `NO_COLOR`).
Symlinks get `@` and executables `*` **only** in `icons=none`
mode or with `-F`; with icons, the glyph already says it and
the extra punctuation is noise. `-F` adds `/ @ * | =` for
dir/link/exec/pipe/socket in every mode.

**Long (`-l`).** One entry per line, human sizes always
(`4.0K`, `12M` — `-h` accepted, never required; raw bytes are a
scripting need and scripts delegate):

```
total 1.2M
drwxr-xr-x  5 gustavo gustavo 4.0K Dec 25 20:41  Documents/
-rwxr-xr-x  1 gustavo gustavo  18K Dec 25 20:40  deploy*
lrwxrwxrwx  1 gustavo gustavo   11 Dec 25 20:39  notes -> Documents/
lrwxrwxrwx  1 gustavo gustavo    9 Dec 25 20:39  old -> /gone
```

Columns: mode string (coloured by type: `d` blue, `l` cyan,
`-` dim, permission `rwx` with `w` yellow and `x` green when
colour is on), link count, owner, group (names, numeric
fallback), human size right-aligned (size heat: dim under 1K,
foreground to 10M, yellow to 1G, red above — the
`size_heat` toggle, on by default), date (`MMM DD HH:MM`
within six months, `MMM DD  YYYY` otherwise, local time),
icon, name, ` -> target` for symlinks (target dim, or red when
broken). `total` is the sum of allocated blocks in human units.
Owner/group columns drop out when every entry shares the
current user/group *and* the terminal is narrower than 80
columns — narrow terminals keep the name readable first.

**Multiple operands** print a bold header per directory
(`path:` in directory colour), blank line between groups,
files before directories, exactly the GNU shape people parse
with their eyes. **Errors** (missing operand, unreadable
directory) go to stderr, one per operand, other operands still
list, exit status 2 if any operand failed, 0 otherwise —
matching GNU. Error text is plain; only the `crush: ls:` prefix
is red, and only on a tty.

**Freshness (optional, off by default).** `freshness_dim`
recesses entries untouched for over a year to `dim` and bolds
entries touched today. Off by default because mtime is not
importance; offered because some people love it.

### 3.6 What it looks like

Home directory, nerd icons, default palette (colours described
in §2.1; glyphs are the point here):



(Hidden entries stay hidden without `-a`; `./` never appears in
a grid.)

```
~ ❯ ls
 Desktop/     Downloads/   Music/       Videos/
 Documents/   Pictures/    crush/       notes.md
 deploy       backup.zip   photo.png    main.c
```

Same directory, `icons=unicode` (any font, no private use):

```
~ ❯ ls
▸ Desktop/    ↓ Downloads/  ♪ Music/      ▶ Videos/
▤ Documents/  ▦ Pictures/   ⎇ crush/      ▤ notes.md
⚙ deploy      ▩ backup.zip  ▦ photo.png   ✎ main.c
```

Same directory, `NO_COLOR=1` + `icons=none` (information kept,
decoration gone — note `/`, `*`, and no icon column):

```
~ ❯ ls
Desktop/    Downloads/  Music/      Videos/
Documents/  Pictures/   crush/      notes.md
deploy*     backup.zip  photo.png   main.c
```

And in a pipe, none of this exists:

```
~ ❯ ls | cat
Desktop
Documents
Downloads
Music
Pictures
Videos
backup.zip
crush
deploy
main.c
notes.md
photo.png
```

(One per line, plain, alphabetical — the external `ls` did
that, because stdout was not a tty and crush delegated.)

### 3.7 `LS_COLORS`: respected, and provided

- If the user already exports `LS_COLORS`, the builtin parses
  the subset it understands — `di ex ln or mi pi so bd cd su sg
  tw ow st` and `*.ext` entries — as an override layer between
  theme and explicit config colours (§9 precedence). Values are
  raw SGR parameter lists, emitted as-is. Unparseable entries
  are ignored, never fatal.
- If `LS_COLORS` is **unset**, crush exports one generated from
  the active palette at startup (and on `crush reload` / theme
  change), so delegated external `ls`, `tree`, `grep --color`
  and friends agree with the builtin instead of contradicting
  it. It never overwrites a user's own `LS_COLORS`, and
  `export_ls_colors=false` turns the generation off.
- `NO_COLOR` suppresses both directions: no escapes emitted,
  and crush does not export a generated `LS_COLORS`.

### 3.8 Safety: filenames are hostile input

A filename can contain ESC, newline, invalid UTF-8 or a
right-to-left override. Display rendering therefore sanitises:
control characters (including ESC and newline) render as `?`,
invalid UTF-8 bytes render as `�` (one cell each), and no byte
sequence from a filename or symlink target is ever emitted raw
to the terminal. This applies to grid, long, completion lists
and the configurator preview. The *inserted* completion text
and all delegated output are untouched — sanitising is a
display-layer rule only. Long names are not truncated in `ls`;
in completion lists they truncate with `…` to the column width.

## 4. Completion: the same eyes

The second-Tab candidate list uses the listing renderer. What
changes is only the *display*; the candidate strings, the
common-prefix logic and the inserted text are byte-identical to
today. An icon must never end up in the command line.

- **Path candidates** get their §3 icon and colour, directories
  keep the trailing `/`, hidden entries are dim. The display
  name is the last path component, as today.
- **Command candidates** get a kind badge, so the three sources
  stop looking alike: builtin `⚙`/`` in accent colour, alias
  `↪`/`` in italic cyan, `$PATH` executable `▶`/`` in green.
  A dim kind label (`builtin`, `alias`, `command`) appears at
  the right of the list only when the list mixes kinds and the
  terminal is at least 80 columns wide.
- **Variable candidates** (`$HO…`) get `$` in yellow; **job
  candidates** (`%1`) get `●` in magenta. No icon column shift:
  every candidate in a list uses the same icon width, so columns
  stay aligned.
- Layout keeps today's column maths, with the icon counted:
  column width = widest display name + icon (2) + gutter (2).
  Overlong names truncate with `…` in the list only.
- `completion_icons` toggle (default on) and the global
  `icons`/`NO_COLOR` rules apply. With icons off, the list is
  exactly today's plain list plus colour; with colour off too,
  exactly today's list.

```
~ ❯ cd Do<Tab><Tab>
 Documents/     Downloads/
~ ❯ ec<Tab><Tab>
 echo           editor        ▶ ecryptfs-migrate-home
   builtin         command         command
```

(The kind labels sit under their columns in this sketch; in the
implementation they are dim text after each name when space
allows, never a separate row that shifts the prompt redraw.)

Implementation note: `Completion` gains a parallel display-kind
array (kind + optional filesystem path per candidate) filled by
`complete.c`; `editor.c` renders from it and falls back to
plain text when it is absent. Candidate strings are not
modified, sorted or deduplicated any differently.

## 5. Prompt identity

### 5.1 Distro detection

crush detects the distro once at startup (and on `crush reload`)
from `/etc/os-release`, falling back to `/usr/lib/os-release`:
parse `ID`, `ID_LIKE`, `NAME`, `PRETTY_NAME`, `VERSION_ID`
with proper shell-style unquoting. `ID` wins; if it is unknown,
each `ID_LIKE` token is tried in order (a Pop!_OS derivative
still gets the right family glyph). `CRUSH_DISTRO=<id>` in the
environment overrides detection (also the testing hook);
`distro` in config (§9) overrides both. Detection failure is
silent and total: no glyph, no placeholder text, no warning —
a shell must open cleanly in a container with no os-release.

### 5.2 Distro symbols

Nerd Font `nf-linux-*` glyphs (private use, one cell). The
unicode fallback is a bracketed initial badge, shown only when
the user explicitly chose a distro symbol; in `auto` with
unicode/none icons the logo simply does not appear, because a
badge pretending to be a logo is worse than none.

| os-release `ID` | Name | Glyph | Codepoint | Brand colour | Badge |
|---|---|---|---|---|---|
| `arch` | Arch Linux |  | U+F303 | `#1793d1` | `[A]` |
| `pop` | Pop!_OS |  | U+F32A | `#48b9c7` | `[P!]` |
| `ubuntu` | Ubuntu |  | U+F31B | `#e95420` | `[U]` |
| `debian` | Debian |  | U+F306 | `#a80030` | `[D]` |
| `fedora` | Fedora |  | U+F30A | `#51a2da` | `[F]` |
| `manjaro` | Manjaro |  | U+F312 | `#35bf5c` | `[M]` |
| `opensuse*` / `sles` | openSUSE |  | U+F314 | `#73ba25` | `[S]` |
| `linuxmint` | Linux Mint |  | U+F30E | `#87cf3e` | `[M]` |
| `gentoo` | Gentoo |  | U+F30D | `#54487a` | `[G]` |
| `nixos` | NixOS |  | U+F313 | `#5277c3` | `[N]` |
| `void` | Void Linux |  | U+F32E | `#478061` | `[V]` |
| `alpine` | Alpine |  | U+F300 | `#0d597f` | `[A]` |
| `centos` | CentOS |  | U+F304 | `#932279` | `[C]` |
| `rhel` | Red Hat |  | U+F316 | `#ee0000` | `[R]` |
| `elementary` | elementary OS |  | U+F309 | `#3689e6` | `[e]` |
| `endeavouros` | EndeavourOS |  | U+F322 | `#7f3fbf` | `[E]` |
| `kali` | Kali Linux |  | U+F327 | `#557c94` | `[K]` |
| `raspbian` / `raspberrypi` | Raspberry Pi OS |  | U+F315 | `#c51a4a` | `[π]` |
| *(unknown Linux)* | Linux |  | U+F17C | foreground | `[L]` |
| *(macOS, if ever)* | macOS |  | U+F179 | foreground | `[M]` |
| `none` | — | *(nothing)* | — | — | — |

Codepoints are the contract; if a glyph above renders as a box
in this document, that is the font problem §7 exists to solve,
not a typo. The table in code carries `id`, display name,
glyph, brand colour and badge; adding a distro is one row.

### 5.3 Where the logo appears

- **Default prompt.** When a distro is detected *and* icons
  resolve to `nerd`, the default format becomes
  `{distro} {cwd} {git} {status}` — logo in brand colour, then
  the familiar prompt. With unicode/none icons or no detection,
  the placeholder expands to nothing and swallows its space
  (existing placeholder rule), so the prompt is exactly today's.
  A user-set `format` is never rewritten; `{distro}` is simply
  available in it.
- **New placeholders:** `{distro}` (glyph/badge or empty),
  `{distro_name}` (`Arch Linux`, `Pop!_OS`, … or empty),
  `{cwd_icon}` (the §3.3 glyph for the current directory —
  home, Documents, repo, plain folder), `{os}` (alias of
  `{distro}`). All obey the empty-swallows-a-space rule and
  `NO_COLOR` (glyph stays, colour goes).
- **The symbol picker** gains the distro glyphs as first-class
  choices next to `❯ ➜ » $ λ`, so `` can *be* the prompt
  arrow: `~/projects/crush (main) `. A custom symbol typed by
  hand always wins over every preset.
- **Git state, cheaply:** `{git}` gains a state marker read
  from `.git` files only (no subprocess): `●` appended when
  `MERGE_HEAD`, `REBASE_HEAD` or `CHERRY_PICK_HEAD` exists —
  "(main ●) merging" is the moment you most want the prompt to
  speak up. Dirty-tree detection is explicitly *not* done; it
  costs a worktree scan per prompt.

```
 ~/projects/crush (main) ❯          Arch, nerd icons, default
 ~/Documents ❯                       Pop!_OS, in Documents
~/projects/crush (main) ❯             unicode/none icons: no logo, no gap
[A] ~/projects/crush (main) ❯         unicode icons, badge explicitly chosen
~/projects/crush (main)              distro glyph as the symbol itself
```

### 5.4 Cursor and terminal title (things crush really controls)

- `cursor_style`: `default` (leave the terminal's), `block`,
  `bar`, `underline`; `cursor_blink`: true/false. Implemented
  with DECSCUSR (`CSI Ps SP q`) emitted before the prompt and
  restored to the terminal default before running a command, so
  full-screen programs inherit a sane cursor. Ignored under
  `TERM=dumb`. Default: `default` — crush does not touch your
  cursor until asked.
- `terminal_title`: when on, crush sets the window title via
  OSC 0 to `crush — ~/projects/crush` at the prompt and to the
  running command's first word while it runs. Default off;
  identity presets may turn it on. Sanitised like filenames.

## 6. Identity presets: one choice, whole look

A preset is a bundle — theme + prompt format + symbol + icon
mode + toggles — applied and saved in one Enter, previewed live
while browsing, removable back to defaults with `r`, exactly
like today's catalogue entries but for the whole identity.
Presets never install anything, never edit `config.crush`
extras, and never override a hand-typed custom symbol/format
without the preview showing it first.

| Preset | Look |
|---|---|
| **My distro** *(first when detected)* | `distro` theme, `{distro} {cwd} {git} {status}`, `❯`, nerd icons, title on |
| **Arch rice** | `distro` theme, two-line prompt, distro glyph as symbol, nerd icons, bar cursor |
| **Pop!_OS clean** | `paper`-leaning light accents on dark, minimal format, `➜`, nerd icons |
| **Dracula lab** | `dracula`, classic user@host, `❯`, nerd icons |
| **Nord cabin** | `nord`, minimal, `$`, unicode icons (calm, font-proof) |
| **Gruvbox retro** | `gruvbox`, with clock, `»`, nerd icons |
| **Mono typewriter** | `mono`, minimal, `$`, no icons, block cursor — the focus look |
| **Crab shell** 🦀 | `default`, `{cwd} {git} 🦀` symbol, nerd icons, greeting extra suggested |
| **Colourblind-safe** | `okabe`, classic, `❯`, nerd icons, kind labels on |
| **Plain & fast** | `mono`, minimal, no icons, completion icons off, title off — the reset button |

Presets are data rows in the configurator, not code paths.
Applying one writes the same config keys a hand edit would;
there is no hidden "preset mode" state to get stuck in. The
catalogue marks a preset `[applied]` only when every key it
sets still matches, so tweaking one colour honestly un-applies
it (today's theme rule, generalised).

## 7. Fonts: honest guidance, graceful fallback

### 7.1 What crush can and cannot do

The terminal emulator chooses and renders the font. There is no
portable escape sequence to set it, and no reliable way to ask
which font is in use. Therefore crush:

- **controls** which glyphs it emits (nerd / unicode / none),
  the colours, and the presets;
- **recommends** fonts and shows a self-test so the user can
  see, in their own terminal, whether icons render;
- **generates** the exact config snippet for common terminals;
- **optionally writes** that snippet, only on explicit
  confirmation, with a diff and a backup (§7.3);
- **never** downloads or installs fonts, never edits a terminal
  config silently, and never claims a font is installed.

### 7.2 The font screen and icon self-test

`crush config` → **Font & icons** shows, live in the user's
terminal:

```
  Font & icons
  ────────────────────────────────────────────────────────────
  Can you see these symbols correctly?

                        

  If they look like boxes □, empty spaces or question marks,
  your terminal font has no Nerd Font glyphs yet.

  ❯ Yes, they look right          icons: nerd
    I see boxes — use simple symbols   icons: unicode
    No symbols at all              icons: none

  Recommended fonts (pick one, install it, set it in your
  terminal's preferences, then come back):
    JetBrainsMono Nerd Font   FiraCode Nerd Font
    Hack Nerd Font            MesloLGS NF
    CaskaydiaCove Nerd Font   IosevkaTerm Nerd Font
  Size 11–13 suits most screens. Ligatures are your choice;
  crush looks right either way.
```

Choosing a row sets `icons` immediately (preview updates,
`s` saves, catalogue-style Enter applies and saves). The
preferred font name is stored as `font_family` purely so
snippets (§7.3) and future visits remember the choice; it does
not change rendering by itself, and the screen says so in one
plain sentence. Font size is *not* stored as a crush setting —
it belongs to the terminal — except inside a generated snippet
when the user asks for one.

Install guidance is text, per family, kept short and honest:
"your distro's package manager (e.g. `ttf-jetbrains-mono-nerd`
on Arch, `fonts-jetbrains-mono` plus the Nerd Fonts release on
Debian/Ubuntu), or the downloads at nerdfonts.com; then select
the font in your terminal's preferences and restart the
terminal." crush prints the hint matching the detected distro
when it knows one, and the generic hint otherwise. It never
runs the install command for the user.

### 7.3 Terminal snippets, and opt-in writing

Detected from environment (`KITTY_WINDOW_ID`, `WEZTERM_PANE`,
`ALACRITTY_WINDOW_ID`/`ALACRITTY_LOG`, `GHOSTTY_RESOURCES_DIR`,
`FOOT_…`, `VTE_VERSION` for GNOME Terminal/Ptyxis,
`KONSOLE_VERSION`, `WT_SESSION` for Windows Terminal,
`TERM_PROGRAM`), the font screen offers **"Show me the setting
for my terminal"**: the exact line(s) for the chosen
`font_family`, e.g.

```ini
# ~/.config/kitty/kitty.conf
font_family JetBrainsMono Nerd Font
font_size 12
```

```toml
# ~/.config/alacritty/alacritty.toml
[font]
normal = { family = "JetBrainsMono Nerd Font" }
size = 12
```

and equivalents for WezTerm (Lua), Ghostty, foot, Konsole
(profile), GNOME Terminal (`gsettings` command shown, not run)
and Windows Terminal (JSON fragment). **"Write it for me"** is
a separate, explicit action that: shows the file path and a
before/after diff of the single font line, requires Enter on a
confirmation that names the file, copies the original to
`<file>.bak-crush` (never overwriting an existing backup
without saying so), writes atomically, and refuses — with a
plain explanation — when the file is a symlink, is not
parseable enough to edit safely, or the terminal is unknown.
After writing, it tells the user to restart the terminal; it
does not pretend the change is live. This is a P2 feature: the
snippets and self-test ship first, writing second.

## 8. The configurator: `crush config`, redesigned

Same engine, same persistence guarantees (atomic writes, unknown
keys preserved verbatim top-level and nested, malformed file
backed up to `config.json.bak`, extras as marker-delimited
`config.crush` snippets, terminal restored on every exit path
including signals). New information architecture, new preview,
new manners. It should feel like a friendly shop window for
your shell — fisher's catalogue idea, simplified until a
beginner needs no manual — not like a form.

### 8.1 Layout

Three responsive shapes, chosen by terminal size on every
resize (SIGWINCH redraw, selection and draft preserved):

- **Wide (≥ 100 cols):** left navigation rail (sections),
  centre settings list, right **preview postcard** (§8.4)
  always visible. Footer: status line + context keys.
- **Standard (80–99 cols):** sections as a top tab row,
  settings list below, preview postcard collapsed to its top
  lines (prompt + one listing row) above the footer; `p`
  toggles the full preview as an overlay.
- **Compact (60–79 cols or < 20 rows):** single column, tabs
  abbreviated to numbers, preview hidden behind `p`, help
  behind `?`. Below 60×16 the TUI still opens, shows one
  setting at a time with the same keys, and says plainly that
  a bigger terminal shows more. It never renders garbage or
  refuses to start on a real tty.

Borders are rounded box-drawing (`╭─╮│╰─╯`) when icons are
unicode/nerd, plain ASCII (`+---+|`) when `icons=none`, and
absent-but-aligned under `TERM=dumb` (which prints the summary
instead, as today). The accent colour comes from the active
theme; the selected row is `❯` + bold + reverse video, so it
survives `NO_COLOR` and `mono`.

### 8.2 Sections (the navigation rail)

```
  1  Look            themes & identity presets
  2  Prompt          format, symbol, distro logo, cursor
  3  Files & icons   listing colours, icon set, ls behaviour
  4  Font            self-test, recommendations, terminal snippet
  5  Shortcuts       extras (aliases) with exact preview
  6  Behaviour       toggles in plain language
  7  Startup         config.crush: view, edit in $EDITOR, extras
  ?  Help            every key, on one screen
```

`Tab`/`Shift-Tab` (or `1`–`7`) switch sections, `↑`/`↓` (or
`j`/`k`) move, `←`/`→` change a value in place with live
preview, `Enter` opens a chooser or applies a catalogue entry
**and saves** (today's one-step rule, kept), `Space` flips a
toggle, `/` searches, `?` help, `u` undo, `s`/`Ctrl-S` save,
`r` remove/reset the highlighted thing, `q`/`Esc` back or quit
(asking first when dirty). Every key is also spelled out in
the footer for the current screen; nobody must memorise this
paragraph.

### 8.3 Mockup: home, wide terminal

```
╭─ crush config ──────────────────────── ● unsaved changes ─╮
│  Make crush yours. Nothing here can break your shell:     │
│  every change previews live, Esc undoes, s saves.         │
│                                                           │
│  1 Look            │  Identity presets                   │
│  2 Prompt          │  ❯ My distro        [applied]       │
│  3 Files & icons   │    Arch rice        [available]     │
│  4 Font            │    Pop!_OS clean    [available]     │
│  5 Shortcuts       │    Dracula lab      [available]    │
│  6 Behaviour       │    Nord cabin       [available]    │
│  7 Startup         │    Mono typewriter  [available]     │
│  ? Help            │    Crab shell 🦀    [available]     │
│                    │                                     │
│  Theme: distro     │  Themes                             │
│  Icons: nerd       │    default  ●●●●●●●  cyan/magenta  │
│  Distro: Arch     │    dracula  ●●●●●●●  purple/pink   │
│                    │    nord     ●●●●●●●  ice blue      │
│                    │    paper    ●●●●●●●  light terminal│
│                    │    okabe    ●●●●●●●  colourblind-ok│
├────────────────────┴──────────────────────────────────────┤
│  Preview                                                  │
│   ~/projects/crush (main) ❯ echo hi                      │
│  [1]  ~/projects/crush (main) ❯ false                    │
│   Desktop/   Documents/   Downloads/   crush/        │
│   deploy     backup.zip   photo.png    main.c       │
│  cd Do<Tab>   Documents/   Downloads/                   │
├───────────────────────────────────────────────────────────┤
│  ✓ Saved to ~/.config/crush/config.json                   │
│  ↑↓ move · ←→ preview · Enter apply+save · / search · ? help · q quit │
╰───────────────────────────────────────────────────────────╯
```

First run (no config files yet) replaces the greeting line
with: *"Welcome! crush already looks like this — no setup
needed. Change anything you like; Esc always brings you back."*
and highlights **My distro** (or **Dracula lab** when no distro
is detected). There is no forced wizard and no question blocks
the first prompt; the configurator is an invitation, not a
gate.

### 8.4 The preview postcard

Always visible (wide) or one key away (`p`), rendered by the
real prompt builder, listing renderer and completion renderer
from the current draft — never a mock of them:

1. Prompt after success, with a dim example command.
2. Prompt after failure (`[1]` + error-coloured symbol).
3. A two-row sample listing mixing landmarks, a repo, code,
   image, archive and an executable (fixed sample names, so
   previews are comparable across themes).
4. A completion line: `cd Do<Tab>` with its candidates.

Every keystroke that changes the draft re-renders the
postcard in the same frame. Browsing a theme/preset/colour/
icon set previews it; `Esc` reverts to the snapshot taken when
the screen opened; `Enter` applies and saves; `s` saves
fine-tuning. The postcard title says what is being previewed
when it differs from what is saved: `Preview — not saved yet`.

### 8.5 Mockup: Files & icons

```
╭─ crush config · Files & icons ────────────────────────────╮
│  ❯ Icon set            nerd        (auto → nerd)          │
│    Built-in ls         [x] on      pretty ls on terminals │
│    Folders first       [x] on                             │
│    Dim generated dirs  [x] on      node_modules, target…  │
│    Dim hidden files    [x] on                             │
│    Git repo marker     [x] on       + git orange         │
│    Size colours in -l  [x] on                             │
│    Freshness dimming   [ ] off     old files recede       │
│    Completion icons    [x] on                             │
│  ── File colours ──────────────────────────────────────   │
│    Directory           ● bold blue                        │
│    Executable          ● bold green                       │
│    Symlink             ● italic cyan                      │
│    Code                ● yellow                           │
│    Image               ● magenta                          │
│    Archive             ● red                              │
│    Document            ● white                            │
│    Reset file colours to theme                            │
├───────────────────────────────────────────────────────────┤
│  Preview — not saved yet                                  │
│   Desktop/   Documents/   Downloads/   crush/        │
│   deploy     backup.zip   photo.png    main.c       │
├───────────────────────────────────────────────────────────┤
│  ↑↓ move · ←→ change · Enter choose · s save · Esc back   │
╰───────────────────────────────────────────────────────────╯
```

Colour rows open a **palette grid** (swatches in rows of 8:
basic, bright, styled, theme hexes, plus `none` and a manual
hex entry), navigable with arrows in two dimensions, previewing
live. This replaces today's 41-row vertical palette list.

### 8.6 Mockup: Prompt, with distro identity

```
╭─ crush config · Prompt ───────────────────────────────────╮
│  ❯ Format preset       Default with distro logo           │
│    Format              {distro} {cwd} {git} {status}      │
│    Symbol              ❯   (←→: ❯ ➜ » $ λ  🦀)          │
│    Distro logo         auto — Arch Linux  detected      │
│    Folder icon in cwd  [ ] off                            │
│    Show error code     [x] on                             │
│    Show git branch     [x] on                             │
│    Cursor              bar, blinking                      │
│    Terminal title      [ ] off                            │
│  ── Prompt colours ────────────────────────────────────   │
│    Directory ● cyan   Git ● magenta   OK ● green          │
│    Error ● red        User ● blue     Host ● white        │
├───────────────────────────────────────────────────────────┤
│   ~/projects/crush (main) ❯ echo hi                      │
│  [1]  ~/projects/crush (main) ❯ false                    │
├───────────────────────────────────────────────────────────┤
│  ↑↓ move · ←→ change · Enter choose/edit · ? help         │
╰───────────────────────────────────────────────────────────╯
```

The distro row opens a picker: `Auto (detected: Arch Linux)`,
every distro in §5.2 with its glyph and brand swatch, `None`,
and `Custom glyph…` (manual entry, one grapheme). Picking a
distro the machine is not running is allowed — identity is
taste, not telemetry — and the row then reads e.g.
`Pop!_OS  (chosen; detected Arch)`.

### 8.7 Shortcuts, Behaviour, Startup

- **Shortcuts** lists the extras as cards showing the *exact*
  aliases that will be written before Enter installs them
  (`ll='ls -la'  la='ls -A'  l='ls -CF'  cls='clear'`), their
  `[installed]`/`[available]` state, and `r` to remove. New
  extras join the existing three: *pretty ls shortcuts*
  (`ll`, `la`, `lt='ls -lt'`, `lS='ls -lS'` — now landing in
  the builtin), *git identity* (status/log/diff plus a
  `groot='cd $(git rev-parse --show-toplevel)'`… no command
  substitution exists in crush, so this extra is aliases only
  until B1 lands; the card must not promise what the language
  cannot run), *navigation* (`..`, `...`, `home='cd ~'`).
  When the configurator runs inside a live crush (the `crush
  config` builtin), installing an extra also defines its
  aliases immediately; standalone, the status line says it
  applies to the next crush or `crush reload`. The UI must
  know which case it is in — `configurator_run()` gains an
  `in_shell` parameter.
- **Behaviour** toggles in plain language with the config key
  dim beside each: report finished jobs, Tab completion, show
  error code, show git branch, export `LS_COLORS` for other
  tools, plus history size as a small stepper. No toggle
  without a one-line explanation of what changes.
- **Startup** shows both file paths, whether each exists, the
  installed extras, and actions: *Open config.crush in
  $EDITOR* (suspends the TUI, restores the terminal, runs the
  editor, returns and re-reads), *Open config.json in
  $EDITOR* (same, with a warning that hand edits win on
  reload), *Reload now* (in-shell only), *Reset everything to
  defaults* (confirmation naming both files; writes defaults
  to JSON and removes only managed extra blocks — it never
  deletes the user's own `config.crush` lines). When
  `config.crush` does not exist, the screen offers *Create it
  from the example* — writing the documented example file —
  instead of showing an empty void.

### 8.8 Search, help, undo

- `/` opens a search line filtering every setting, preset,
  theme and extra across sections by label, config key and
  synonyms (`icon`, `logo`, `arch`, `font`, `colour`/`color`
  both match). Enter jumps to the setting in its section.
  No matches is a designed state, not a blank screen:
  `No matches for "xyz" — Esc clears the search.`
- `?` opens the help overlay: every key for the current
  screen, the three icon modes in one line each, and where
  the files live. Any key closes it.
- `u` undoes the last draft change (a 20-step in-session
  history of draft snapshots; saving does not clear it, so
  undo-after-save marks the draft dirty again honestly).
  `Ctrl-Z` is *not* undo here — it suspends, as terminals
  expect.

### 8.9 States: empty, error, saved, dirty

| State | Presentation |
|---|---|
| First run, no files | Welcome line (§8.3), defaults previewed, nothing written until Enter/`s` |
| Dirty draft | `● unsaved changes` in the title bar, preview titled *not saved yet* |
| Saved | `✓ Saved to <path>` status; in-shell adds `— already live in this shell`, standalone `— the next crush opens like this` |
| Save failure | Red `✗ Could not save: <reason>` banner, draft kept, `s` retries, quit asks before discarding; the existing confirm dialog behaviour is kept |
| Malformed existing JSON | Amber banner on entry: `config.json could not be read; saving keeps a copy as config.json.bak` — before any overwrite, not after |
| `CRUSH_NO_CONFIG` set | Banner: saving writes the file but crush is ignoring config (today's note, promoted to a banner) |
| Empty search / empty section | Centred plain sentence + the key that fixes it |
| Unknown terminal (font screen) | Snippet area shows generic guidance; "write it for me" is absent, not disabled-looking |
| Quit while dirty | Confirm: `s` save and quit · `q` quit without saving · `Esc` keep editing (today's dialog, kept verbatim) |

### 8.10 Keyboard accessibility

Full keyboard operation, no mouse required and none captured.
Focus is always visible by three signals (`❯`, bold, reverse).
No information is colour-only (§1.4). No animation, no
blinking UI elements, no timed dismissal of messages. Key
repeat is safe everywhere (holding `↓` scrolls; holding `←`
cycles). `j`/`k` mirror arrows outside text entry; `g`/`G`
jump to first/last row; `PgUp`/`PgDn` page; `Home`/`End` work
in lists and text fields. Text entry (format, symbol, hex,
search) supports `Ctrl-U` clear, `Ctrl-W` delete word,
`←`/`→`/`Home`/`End`, and `Esc` cancel restoring the snapshot.
The footer always names the keys for the current screen, so
the interface teaches itself while being used.

## 9. Configuration schema

All keys optional; missing means default; unknown keys ignored
and preserved on configurator save. **Key names must be globally
unique** — the flat-key JSON reader takes the first occurrence
of a name at any nesting level, so no new key may reuse an
existing name (`theme format symbol show_exit_code show_git
duration_over_ms cwd git ok error user host time file
max_entries ignore_dups report_deaths enabled trace`) or another
new one. Grouping below is organisation only.

```json
{
  "theme": "distro",
  "prompt": {
    "format": "{distro} {cwd} {git} {status}",
    "symbol": "❯",
    "show_exit_code": true,
    "show_git": true,
    "duration_over_ms": 2000,
    "distro": "auto",
    "cwd_icon": false,
    "cursor_style": "bar",
    "cursor_blink": true,
    "terminal_title": false
  },
  "colors": {
    "cwd": "cyan", "git": "magenta", "ok": "green",
    "error": "red", "user": "blue", "host": "white",
    "time": "yellow"
  },
  "listing": {
    "icons": "auto",
    "builtin_ls": true,
    "dirs_first": true,
    "dim_generated": true,
    "dim_hidden": true,
    "git_markers": true,
    "size_heat": true,
    "freshness_dim": false,
    "completion_icons": true,
    "export_ls_colors": true,
    "color_dir": "bold blue",
    "color_exec": "bold green",
    "color_link": "italic cyan",
    "color_broken": "bold red underline",
    "color_code": "yellow",
    "color_image": "magenta",
    "color_archive": "red",
    "color_doc": "white"
  },
  "font": {
    "font_family": "JetBrainsMono Nerd Font"
  },
  "history": { "file": "~/.local/share/crush/history",
               "max_entries": 5000, "ignore_dups": true },
  "jobs": { "report_deaths": true },
  "completion": { "enabled": true },
  "trace": false
}
```

| Key | Values | Default | Meaning |
|---|---|---|---|
| `distro` | `auto`, an os-release id (`arch`, `pop`, …), `none`, or a custom glyph | `auto` | identity for `{distro}`, symbol picker, `distro` theme |
| `cwd_icon` | bool | `false` | prepend the folder glyph to `{cwd}` |
| `cursor_style` | `default` `block` `bar` `underline` | `default` | DECSCUSR at the prompt |
| `cursor_blink` | bool | `true` | blink variant of the cursor style |
| `terminal_title` | bool | `false` | OSC 0 title with cwd / running command |
| `icons` | `auto` `nerd` `unicode` `none` | `auto` | icon set (§2.2) |
| `builtin_ls` | bool | `true` | pretty builtin vs always delegate |
| `dirs_first` | bool | `true` | directories before files in listings |
| `dim_generated` | bool | `true` | recess `node_modules`, `target`, … |
| `dim_hidden` | bool | `true` | recess dotfiles (landmarks exempt) |
| `git_markers` | bool | `true` | repo glyph/colour via `.git` probe |
| `size_heat` | bool | `true` | size colour scale in `ls -l` |
| `freshness_dim` | bool | `false` | recess year-old entries, bold today's |
| `completion_icons` | bool | `true` | icons in candidate lists |
| `export_ls_colors` | bool | `true` | generate `LS_COLORS` when unset |
| `color_dir` … `color_doc` | colour spec | theme | per-category listing overrides |
| `font_family` | string | unset | remembered font choice for snippets (§7) |

Precedence, lowest to highest: **built-in defaults < theme <
user's `LS_COLORS` (listing categories only) < explicit config
colours < environment** (`NO_COLOR`, `TERM=dumb`, `CRUSH_ICONS`,
`CRUSH_NO_ICONS`, `CRUSH_DISTRO`, `CRUSH_LS`). The configurator
writes a `color_*` key only when the user changed it away from
the theme value, and *Reset file colours to theme* removes
those keys — otherwise merely opening the configurator would
freeze today's palette into the file and silently defeat both
themes and `LS_COLORS`. Invalid values never break startup:
unknown `icons`/`distro`/`cursor_style` warn once and fall back
to the default, exactly like an unknown theme today.

Environment variables (new ones marked •):

| Variable | Effect |
|---|---|
| `NO_COLOR` | no colour anywhere (unchanged) |
| `TERM=dumb` | no colour, no icons, configurator prints summary (unchanged + icons) |
| • `CRUSH_ICONS=nerd\|unicode\|none\|auto` | force icon set for this session |
| • `CRUSH_NO_ICONS=1` | `icons=none` for this session |
| • `CRUSH_DISTRO=arch` | pretend this distro (identity, testing) |
| • `CRUSH_LS=external` | always delegate `ls` |
| `CRUSH_CONFIG_DIR`, `XDG_CONFIG_HOME`, `CRUSH_NO_CONFIG` | unchanged |

## 10. Startup file and easy personalisation

The startup file keeps its name — **`config.crush`** — because
renaming it would orphan every existing user's file for zero
functional gain. Documents call it "the startup file
(`config.crush`)" so the mental model is clear. It remains
interactive-only, line-by-line, failure-tolerant, and
re-runnable by `crush reload`.

What changes around it:

- The shipped example is rewritten to teach the new defaults:
  `ll`/`la` aliases now land in the pretty builtin (comment
  says so), the greeting stays commented out (quiet startup is
  a feature), and a short commented block shows
  `export CRUSH_ICONS=unicode` for font-less terminals.
- First interactive startup with **no config at all** prints
  nothing extra. The invitation to personalise lives in
  `crush config`'s welcome line and in `help`, not in a banner
  taxed on every launch. A one-line hint is allowed exactly
  once, ever, guarded by a marker file in the config dir:
  `Tip: crush config personalises prompt, colours and icons.`
  — and only when stderr is a tty. If the marker cannot be
  written, the hint never shows (fail quiet, never nag).
- **Quick commands** for people who know what they want,
  implemented through the same persistence as the TUI:
  `crush theme <name>`, `crush icons <auto|nerd|unicode|none>`,
  `crush distro <auto|id|none>` — each validates, saves,
  applies live when run as a builtin, and prints one confirming
  line with a swatch/glyph. Unknown values list the valid ones
  and exit 2. Bare `crush theme` lists themes with swatches.
- **Profile export/import:** `crush config --export <file>`
  writes the current identity keys (theme, prompt, listing,
  font family — not history paths, not extras) as one JSON
  file a friend can `crush config --import <file>` after
  seeing a preview diff in the TUI. Sharing a look should be
  as easy as sharing a dotfile screenshot. P2.

## 11. Implementation plan (for the phase that builds this)

Order matters: each step is independently shippable and
testable, and the configurator comes last because it previews
everything else.

1. **Colour spec `bg:` extension** + private-use width in
   `utf8_width()` + filename sanitiser. (`config.c`, `util.c`)
2. **Listing core** `include/listing.h` / `src/listing.c`:
   classifier (§3.2), icon/colour tables (§3.3–3.4), grid/long
   renderers, `LS_COLORS` parse + generate. Pure functions over
   entry structs so the configurator preview and tests feed it
   fake entries without touching a filesystem.
3. **Config fields** for §9 + theme table extension (listing
   palette, `paper`/`okabe`/`distro`) + distro detection
   (§5.1) in `config.c`; `CRUSH_*` env handling.
4. **`ls` builtin** + delegation + `builtin_names`/`help`/
   completion integration. (`builtins.c`)
5. **Prompt**: `{distro}`, `{distro_name}`, `{cwd_icon}`,
   git-state marker, cursor style, terminal title. (`prompt.c`,
   `repl.c`)
6. **Completion display kinds** + candidate rendering.
   (`complete.c`, `editor.c`)
7. **Configurator redesign** (§8): sections, postcard preview,
   palette grid, font/distro screens, search/help/undo, states,
   `in_shell` parameter, save-schema extension with
   unknown-key preservation for the new `listing`/`font`
   objects. (`configurator.c` — expect a near-rewrite of the
   drawing layer; persistence layer is reused.)
8. **Quick commands, examples, docs**: `crush theme/icons/
   distro`, `examples/config.json` + `examples/config.crush`
   refresh, CUSTOMIZATION.md planned-markers removed,
   README/ROADMAP accuracy pass.

Stretch, only if the above is green: per-language devicons,
OSC 8 hyperlinks in `ls -l` (`listing_links`, default off),
profile export/import, terminal-config writing (§7.3).

## 12. Acceptance criteria and PTY tests

### 12.1 Visual acceptance (human-checkable)

- [ ] Fresh crush, no config, UTF-8 terminal: `ls` in `$HOME`
      shows landmark folders with distinct glyphs and hues,
      a repo folder in git orange, code/image/archive/exec in
      their category colours; prompt shows the distro logo.
- [ ] The same on a font without Nerd glyphs: boxes are
      visible, `crush config` → Font → "I see boxes" fixes it
      in under ten seconds, and the choice survives restart.
- [ ] `NO_COLOR=1`: no colour anywhere; `/`, `*`, `@`, icons
      and bold still distinguish every type.
- [ ] `icons=none`: no icon column, no alignment holes.
- [ ] `ls | cat`, `ls > file`, script `ls`: plain, one per
      line, alphabetical, zero escape bytes.
- [ ] Configurator at 120×40, 80×24, 60×16: no clipped
      footer, no overlapping text, preview always reachable,
      every screen names its keys.
- [ ] A beginner can change theme, icon set and distro logo
      without reading documentation, using only footer hints.

### 12.2 PTY / golden test matrix

Extend `tests/pty_tests.py` (PTY, raw-byte assertions where
colour is the point) and `tests/run_tests.sh` (golden):

**Listings**
1. Fixture tree (landmark dirs, repo dir with `.git`, code,
   image, archive, exec, symlink, broken symlink, hidden,
   `.env`, generated dir): `ls` output contains the expected
   glyphs and SGR sequences per entry; dirs sort first.
2. `CRUSH_ICONS=unicode` / `=none`: expected fallback glyphs /
   no icon column, indicators present.
3. `NO_COLOR=1`: zero `\033[` in `ls`, prompt and completion
   list; `TERM=dumb`: same plus no icons.
4. `ls | cat` and `ls > file`: delegated, plain, no escapes,
   alphabetical; `ls --color=always | cat`: escapes present.
5. Delegation: fake `ls` on `$PATH` records argv; `ls -R`,
   `ls --sort=size`, `CRUSH_LS=external ls` reach it unchanged;
   exit status propagates.
6. `ls -l`: mode/owner/size/date columns, `-> target`, broken
   target red, human sizes, `total` line.
7. Missing operand: stderr message, other operands listed,
   status 2. Empty dir: no output, status 0.
8. Hostile filename containing ESC + newline: output contains
   `?` substitutions and no raw ESC from the name.
9. `LS_COLORS='di=35:*.png=31'` set: directory magenta, png
   red; unset: crush exports a generated `LS_COLORS` visible
   to `env`; user's own value never overwritten.

**Prompt & identity**
10. `CRUSH_DISTRO=arch`: prompt contains U+F303; `=pop`:
    U+F32A; `=none`: neither, and no double space.
11. `{distro_name}` renders `Arch Linux`; unknown distro
    renders empty with the space swallowed.
12. Distro glyph as `symbol`: prompt ends with the glyph in
    ok/error colour on success/failure.
13. `cursor_style=bar`: DECSCUSR sequence before prompt,
    reset before command output. `terminal_title=true`: OSC 0
    emitted, sanitised.

**Completion**
14. Second Tab on paths: icons + colours in the list; the
    inserted candidate text contains no icon or escape.
15. Command completion mixes builtin/alias/PATH with distinct
    badges; `completion_icons=false` restores the plain list.

**Configurator**
16. Open at 120×40: sections, presets, postcard (prompt ok +
    error, listing rows, completion line) all present.
17. Browse themes: preview changes per keystroke; `Esc`
    reverts; `Enter` applies+saves; restart shows the theme
    in prompt *and* `ls` colours; `r` returns to default.
18. Files & icons: cycle icon set with `←`/`→`, postcard
    listing changes glyphs; save; `config.json` contains
    `"icons"`; restart honours it.
19. Font screen: self-test glyphs present; choosing "I see
    boxes" sets `icons=unicode` after save.
20. Distro picker: choose Pop!_OS on an Arch-detected session;
    row shows chosen-vs-detected; prompt uses U+F32A after save.
21. Search `/icon`: jumps to Files & icons; `/xyz`: empty
    state sentence; `Esc` clears.
22. `?` help overlay lists keys; any key closes. `u` undoes a
    colour change; dirty marker tracks undo-after-save.
23. Save failure (read-only config dir): banner, draft kept,
    quit-confirm, discard exits, file untouched.
24. Malformed existing `config.json`: banner on entry, save
    creates `config.json.bak` with the original bytes, unknown
    keys (including inside `listing`) preserved verbatim.
25. Resize 120→60 cols mid-session: redraws compact, selection
    and draft intact; `p` shows preview; footer keys visible.
26. `NO_COLOR=1 crush config`: TUI fully usable, selection
    visible via `❯`+reverse, no SGR colour sequences.
27. Extras: card shows exact aliases before install; install
    writes marker block; in-shell aliases work immediately;
    `r` removes exactly the block.
28. Quick commands: `crush theme nord` saves+applies;
    `crush icons bogus` exits 2 listing valid values.

**Regression gate** (unchanged): `make` zero warnings,
`make test` green, `make debug` ASan/UBSan clean, and every
pre-existing PTY case still passing — in particular scripts,
pipes and `-c` output byte-identical to before this design.
