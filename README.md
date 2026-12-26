# crush 🦀

*crush — C-based · Userland Shell*

A small interactive shell in C (C11, no dependencies beyond libc
and libm), built around careful child-process control: jobs,
`fg`/`bg`, reaping without zombies, and death reports that tell
you how a background job ended and how long it took.

## Build, test, install

```sh
make            # builds ./crush (-Wall -Wextra, zero warnings)
make test       # shell golden suite + PTY suite, all green
make debug      # rebuild ./crush with AddressSanitizer + UBSan
make test-debug # run the whole suite under ASan + UBSan
make install    # install to $(PREFIX)/bin (PREFIX=/usr/local)
make clean      # remove ./crush, build/ and build-debug/
```

`make install` honours `PREFIX` and `DESTDIR`
(`make install PREFIX=$HOME/.local`, or
`make install DESTDIR=/tmp/stage` for packaging).
`make debug`/`make test-debug` replace `./crush` with the
sanitizer build; run `make clean && make` to get the plain
binary back.
`make test` needs `python3` for the PTY cases — without it the
PTY suite is reported as failed, not skipped, so a green run
always means both suites really ran.

## Use

```sh
crush                   # interactive shell (stdin not a tty: reads stdin)
crush -c 'echo hi'      # run a command string (multi-line works)
crush script.crush a b  # run a script ($0, $1, $2, ...)
crush -                 # read commands from stdin
crush config            # interactive configuration manager
crush --trace           # narrate fork/pipe/dup2/execvp while running
crush --no-config       # ignore config.json and startup.crush
crush --help            # full usage
crush --version
```

Outside a terminal, `crush config` prints the current
configuration and exits with status 1 instead of opening the UI.

## Language

Commands joined by `|` (pipeline), `&&`, `||`, `;` and `&`
(background), with ordered redirections — `>`, `>>`, `<`, `2>`,
`2>&1`, `>&2`, `&>file`, `3>file`, `2>&-`, … — applied strictly
left to right, exactly like a POSIX shell.

Expansion: `$VAR`, `${VAR}`, `${VAR:-default}`, `${VAR:=default}`,
`${VAR:+alt}`, `${#VAR}`, `$?`, `$$`, `$!`, `$0`..`$n`, `$#`,
`$@`, `~`, `~/`, `~user`, and globbing (`*?[`). Quotes and escapes
work as expected; there is no word splitting after expansion.
Aliases expand in every command position, including after `|`,
`;`, `&&` and `&` — an alias defined earlier on the same line
applies from the next line on. `timeout 5 cmd` bounds a command's
runtime (whole seconds; it shadows `/usr/bin/timeout`).

Builtins: `cd`, `exit`, `export`, `unset`, `echo`, `pwd`,
`history`, `alias`, `unalias`, `abbr`, `source`/`.`, `jobs`,
`fg`, `bg`, `kill`, `wait`, `reap`, `disown`, `env`,
`set trace`/`set pipefail`, `trace`, `type`, `ls`, `z`, `prevd`,
`nextd`, `dirh`, `crush [reload|config|doctor]`, `help`, `true`,
`false`, `:`.

On a terminal, `ls` is a pretty builtin: icons, colours by file
type (per-category overrides in config, `$LS_COLORS` honoured),
directories first. Pipes, scripts, unknown flags and
`CRUSH_LS=external` delegate to the system `ls` with argv intact,
so scripts never see the pretty output. `z words...` jumps to
the most frecent matching directory; `prevd`/`nextd`/`dirh` walk
the session directory history.

Job control is complete: Ctrl-Z stops a foreground job (or the
shell itself at the prompt), `bg`/`fg` resume it, Ctrl-C reports
status 130, and finished background jobs are announced before the
next prompt with their exit status or killing signal and duration.

The line editor is crush's own (no readline): history navigation,
ghost-text autosuggestions from history (Right/End accepts),
live syntax highlighting, Ctrl-R reverse search, and contextual
Tab completion — commands, builtins, aliases and `$PATH`
executables in first position, directories only after `cd`,
`$variables`, `%jobs`, files elsewhere — with a selectable
candidate menu (icons, colours, descriptions) on a second Tab.
Multiline continuation, bracketed paste, wrap-safe redraw and
wide-glyph-aware cursor movement included.

## Customising

Two optional files in `~/.config/crush/`:

- `config.json` — declarative: prompt format and placeholders
  (`{cwd}`, `{git}`, `{git_status}`, `{venv}`, `{distro}`,
  `{status}`, `{duration}`, …), themes (`default`, `dracula`,
  `nord`, `gruvbox`, `mono`, `paper`, `okabe`), colours (names,
  `bright-*`, styles, `bg:` backgrounds, `#hex`), editor
  autosuggestions/highlighting, listing icons and per-category
  colours, terminal integration/title, greeting, history, jobs,
  completion.
- `startup.crush` — executable: aliases, `export`, startup
  commands (interactive sessions only; scripts and `-c` are
  unaffected). Created with a commented template on first
  interactive start. A legacy `config.crush` is migrated into it
  when it is the only startup file; when both exist independently
  the legacy file runs first, then `startup.crush`.

Or skip the files: `crush config` opens a terminal manager with a
live preview (prompt, sample listing, edited line), a catalogue
of themes/presets/extras, and one-key apply/remove — Enter
applies and saves, `r` removes back to the default (inside crush,
removing an extra also undoes its live aliases), and saved
changes take effect in the running shell at once. `crush doctor`
checks the configuration and names problems (unknown keys,
invalid themes/icons, startup state) instead of failing silently.
Everything is documented in
[docs/CUSTOMIZATION.md](docs/CUSTOMIZATION.md), with copy-ready
files in [examples/](examples/).

`NO_COLOR` and `TERM=dumb` disable colours; `CRUSH_CONFIG_DIR`,
`XDG_CONFIG_HOME` and `CRUSH_NO_CONFIG=1` control where config is
read from. History lives in `$XDG_DATA_HOME/crush/history`, else
`~/.local/share/crush/history` (mode `0600`, written atomically).
A bad config never stops crush from opening: it warns and falls
back to the defaults.

## Limitations

Deliberate scope decisions, not oversights — the full list and
the backlog are in [docs/ROADMAP.md](docs/ROADMAP.md) and
[docs/IDEAS.md](docs/IDEAS.md):

- No control flow (`if`/`while`/`for`), functions, command
  substitution `$(...)`, arithmetic `$((...))`, brace expansion
  or here-docs; those are literal text or not special.
- No word splitting after expansion, by design.
- `timeout` only accepts whole seconds and shadows the
  coreutils program of the same name.
- The pretty builtin `ls` covers the common flags; anything it
  does not know delegates to the system `ls`.
- `config.json` is read by a tolerant flat-key extractor, not a
  full JSON parser: do not repeat a key name in two places —
  the first occurrence wins.

## Layout

```
src/        one .c per subsystem: lexer, parser, expand, exec,
            jobs, builtins, editor, complete, history, prompt,
            config, configurator, listing, highlight, suggest,
            repl, util
include/    the matching headers, with the design notes
tests/      run_tests.sh (golden suite) + pty_tests.py
docs/       ROADMAP.md (status, scope, backlog),
            CUSTOMIZATION.md, IDEAS.md (detailed backlog),
            ACCEPTANCE.md (this cycle's criteria + verification),
            DESIGN.md (visual design specification)
examples/   config.json, startup.crush
```

Start with `include/crush.h` for the shared state, then
`src/repl.c` for how a line flows through the shell.
