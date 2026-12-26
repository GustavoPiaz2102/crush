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
crush --posix script.sh # strict POSIX mode (also: -o posix)
crush -i                # force interactive semantics (even on a pipe)
crush -l                # login shell (also: --login; see below)
crush --trace           # narrate fork/pipe/dup2/execvp while running
crush --no-config       # ignore config.json and startup.crush
crush --help            # usage (does not list --posix/-i/-l yet)
crush --version
```

Outside a terminal, `crush config` prints the current
configuration and exits with status 1 instead of opening the UI.

Invoked under the name `sh` (symlink/copy), or `-sh` for a
login shell, crush starts in POSIX mode with no crush
configuration at all — no `config.json`, `startup.crush`,
greeting or history. A login `sh` (also `sh -l`/`sh --login`)
reads `/etc/profile` then `$HOME/.profile`; an interactive
`sh` then expands and reads `$ENV`; missing files are
skipped. Its prompt is `$PS1`, falling back to `$ ` (`# ` for
root). `crush --posix` alone does none of that startup
switching: config still applies (add `--no-config` to skip
it), and `crush -l` reads no profile. Full details:
[POSIX.md](POSIX.md).

## Language

crush speaks POSIX `sh`: scripts written for `sh`/`dash` run
here, with two deliberate differences — there is **no word
splitting after expansion by default** (`X="a b";
printf '[%s]\n' $X` prints one bracketed word; quote `"$@"`
as usual, or opt in with `set -o wordsplit`), and the
interactive layer (highlighting, completion, pretty `ls`)
never changes what scripts and pipes see. POSIX mode
(`set -o posix`, `--posix`, invoked as `sh`) removes the
first difference and more; see "Builtins and options" below
and [POSIX.md](POSIX.md).

Commands joined by `|` (pipeline), `&&`, `||`, `;`, `&`
(background) and newlines, with ordered redirections — `>`,
`>>`, `<`, `<>`, `>|`, `2>`, `2>&1`, `>&2`, `&>file`, `3>file`,
`2>&-`, … — applied strictly left to right, exactly like a
POSIX shell. A redirection target that needs expansion is
classified after it expands: `x=2; echo hi >&$x` dups onto
stderr, `x=log; cmd >&$x` sends both streams to the file, and
`2>&$x` with a non-numeric `x` is an ambiguous redirect.
`! cmd` negates a pipeline's status, `{ cmd; }`
groups in the current shell, `( cmd )` runs a subshell.

### Control flow and functions

```sh
if grep -q crush notes.txt; then
    echo found
elif [ -f notes.txt ]; then
    echo "present, but no crush <3"
else
    echo missing
fi

for f in *.txt; do echo "$f"; done
for arg; do echo "$arg"; done          # over "$@"
while read -r line; do echo "$line"; done < list.txt
until [ -f lock ]; do sleep 1; done

case $answer in
    y|yes) echo yes ;;
    n|no)  echo no ;;
    *)     echo "say again?" ;;
esac

greet() {
    local name=${1:-friend}
    echo "hello, $name"
}
greet Gustavo
```

`break`/`continue` leave or repeat a loop (with an optional
count), `return [n]` leaves a function or sourced script.
`local` is the widespread `dash`/`busybox` extension, not
strict POSIX; it is dynamically scoped, so a function called
from the defining function sees the local value. The `function`
keyword, here-strings (`<<<`) and the `case` terminators `;&`
and `;;&` are accepted bash extensions. Reserved words are
only special in command position: `echo if` prints `if`.

### Expansion

Parameters: `$VAR`, `${VAR}`, `$?`, `$$`, `$!`, `$0`..`$n`,
`$#`, `$@`, `$*`, `$-`, `$LINENO`, plus the POSIX operators
`${VAR:-default}`, `${VAR:=default}`, `${VAR:?message}`,
`${VAR:+alt}` (and the bare `-`/`=`/`?`/`+` forms, which treat
empty as set), `${#VAR}` (length), `${VAR#pat}`/`${VAR##pat}`
and `${VAR%pat}`/`${VAR%%pat}` (strip shortest/longest
matching prefix/suffix). As bash extensions, pattern
substitution (`${VAR/pat/rep}`, `${VAR//pat/rep}`), substrings
(`${VAR:offset:length}`) and case modification (`${VAR^^}`,
`${VAR,}`) also work. A `${VAR:?message}` failure, like a
`set -u` failure, exits a non-interactive shell (a subshell or
command substitution exits alone); interactive shells report
the error and carry on.

Command substitution `$(...)` and backticks, arithmetic
`$((...))` with the usual C-like operators and bare variable
names (`$((count + 1))`), tilde expansion (`~`, `~/`, `~user`)
and globbing (`*?[`). Quotes and escapes work as expected.

Aliases expand in every command position, including after `|`,
`;`, `&&`, `&` and the control-flow openers — an alias defined
earlier on the same line applies from the next line on.
`timeout 5 cmd` bounds a command's runtime (whole seconds; it
shadows `/usr/bin/timeout`).

### Here-documents

```sh
cat <<EOF
hello, $USER
EOF

cat <<'EOF'      # quoted delimiter: no expansion in the body
literal $USER
EOF

cat <<-EOF       # <<- strips leading tabs
	indented body
	EOF

cat <<<"one line of text"   # here-string
```

### Builtins and options

Builtins: `cd`, `exit`, `export`, `unset`, `echo`, `pwd`,
`history`, `alias`, `unalias`, `abbr`, `source`/`.`, `jobs`,
`fg`, `bg`, `kill`, `wait`, `reap`, `disown`, `env`, `set`,
`trace`, `type`, `ls`, `z`, `prevd`, `nextd`, `dirh`,
`crush [reload|config|doctor]`, `help`, `true`, `false`, `:`,
and the POSIX set `return`, `break`, `continue`, `local`,
`trap`, `eval`, `exec`, `shift`, `getopts`, `read`, `readonly`,
`command`, `test`/`[`, `umask`, `hash`, `ulimit`, `times`.

```sh
set -e            # errexit: exit on a failing command
set -u            # nounset: error on unset variables
set -x            # xtrace: echo commands as they run
set -a -f -C      # allexport, noglob, noclobber
set -n            # noexec: read and parse, do not run (crush -n script)
set -v            # verbose: print input lines as read
set -o pipefail   # pipeline status from the last failure
set -o wordsplit  # POSIX field splitting after expansion
set -o posix      # POSIX overlay (see below); set +o posix undoes
set +e            # turn an option off again
set -o            # list every option and its state
set +o            # same, printed as re-runnable set commands
set               # trace/pipefail state; in POSIX mode, all
                  # variables and function definitions
trap 'echo bye' EXIT
trap 'echo interrupted' INT
trap 'echo child done' CHLD   # runs in addition to reaping
shift             # drop $1, renumber the rest
while getopts "ab:" opt; do echo "$opt $OPTARG"; done
eval "$cmd"       # run a string as a command
exec ls           # replace the shell with ls
```

crush's own spellings `set pipefail on|off` and
`set trace on|off` keep working alongside the POSIX forms.
`crush -eux script` (combinable, plus `-C -f -a -b -m -n -v`,
`-o name`, `-s` for stdin, `-i`, `-l` and `+x`-style clusters)
sets options from the command line.

`set -o posix` is an overlay: it saves `wordsplit`,
`pipefail` and `trace`, forces `wordsplit` on and
`pipefail`/`trace` off, and `set +o posix` restores the
saved values (explicit changes in between win while POSIX
mode lasts, then are discarded). In POSIX mode, crush-only
builtins — `history`, `reap`, `help`, `crush`, `trace`, `z`,
`prevd`, `nextd`, `dirh`, `disown`, `abbr`, `local` — no
longer shadow `$PATH`: they resolve as external commands, or
fail with status 127 when not found. `IFS` (default space,
tab, newline; not imported from the environment when invoked
as `sh`) drives that field splitting, `read`'s splitting in
every mode, and the `"$*"` join character; empty `IFS`
disables splitting, unset `IFS` splits on default whitespace.
A trapped signal that arrives while `wait` is waiting makes
`wait` return at once
with status 128 + signal, leaving the job in the table; the
trap action then runs. `SIGCHLD` never interrupts `wait`.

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
live syntax highlighting (POSIX keywords, `$(...)`/`$((...))`,
here-doc delimiters included), Ctrl-R reverse search, and
contextual Tab completion — commands, builtins, keywords,
aliases and `$PATH` executables in first position (also after
`if`/`then`/`do` and inside `$(...)`), directories only after
`cd`, `$variables`, `%jobs`, `trap` signal names, `set` options,
files elsewhere — with a selectable candidate menu (icons,
colours, descriptions) on a second Tab. Suggestion and
completion matching is smart-case by default: `GIT` suggests
and completes `git`, `read` completes `README.md`, `$ho`
completes `$HOME`; exact-case matches rank first, and the
candidate's own casing replaces what you typed. Turn it off
with `"completion": { "case_insensitive": false }` in
config.json.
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

- No arrays, `[[ ]]`, `select`, process substitution `<(...)`
  or brace expansion `{a,b}.txt`; `**` is a plain glob, not
  recursive. Those are bash features, deliberately not POSIX
  ones — use `case`, `[ ]` and loops instead.
- No word splitting after expansion by default, by design;
  `set -o wordsplit` opts into the POSIX behaviour, and
  POSIX mode (`set -o posix`, `--posix`, invoked as `sh`)
  opts in wholesale — at the price of `pipefail`/`trace`
  (forced off) and the crush-only builtins, `local` included,
  which then resolve through `$PATH` instead. POSIX mode is
  conformance-tested against the yash suite (1949 OK, 33
  skipped, non-signal files; see [POSIX.md](POSIX.md)), not
  certified.
- `timeout` only accepts whole seconds and shadows the
  coreutils program of the same name.
- The pretty builtin `ls` covers the common flags; anything it
  does not know delegates to the system `ls`.
- `config.json` is read by a tolerant flat-key extractor, not a
  full JSON parser: do not repeat a key name in two places —
  the first occurrence wins.

## Layout

```
src/        one .c per subsystem: lexer, parser, posix, expand,
            exec, jobs, builtins, editor, complete, history,
            prompt, config, configurator, listing, highlight,
            suggest, repl, util
include/    the matching headers, with the design notes
tests/      run_tests.sh (golden suite) + pty_tests.py
docs/       ROADMAP.md (status, scope, backlog),
            POSIX.md (POSIX mode, yash results, design brief),
            RELEASE-0.2.0.md (0.2.0 release notes),
            CUSTOMIZATION.md, IDEAS.md (detailed backlog),
            ACCEPTANCE.md (this cycle's criteria + verification),
            DESIGN.md (visual design specification)
examples/   config.json, startup.crush
```

Start with `include/crush.h` for the shared state, then
`src/repl.c` for how a line flows through the shell.
