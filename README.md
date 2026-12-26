<p align="center">
  <img src="assets/banner.png" alt="crush — a shell you'll fall for" width="100%">
</p>

<p align="center">
  <b>crush</b> is a small, fast shell written in C.
  Make love, not war: it's a crush <code>&lt;3</code>, not crushing.
</p>

<p align="center">
  Autosuggestions · syntax highlighting · coloured <code>ls</code> with icons ·
  real job control · a configurator you'll actually enjoy
</p>

---

<p align="center">
  <img src="assets/screenshot-shell.png" alt="crush in action" width="88%">
</p>

## Why crush?

Most shells make you assemble the nice parts yourself: a plugin
manager here, an autosuggestion plugin there, a prompt theme, an
`ls` replacement… crush ships the good stuff **built in**, in one
dependency-free C11 binary.

- 💗 **Ghost autosuggestions** from your history — `→` accepts,
  smart-case: typing `GIT` suggests `git status`
- 🎨 **Syntax highlighting** and a contextual, case-insensitive
  completion menu as you type (`read` completes `README.md`)
- 📂 **Pretty `ls`** — icons and colours per file type, folders first
- 💼 **Real job control** — `fg`/`bg`, Ctrl-Z, no zombies, honest death reports
- 🧭 **`z` jumping**, Ctrl-R fuzzy history, did-you-mean for typos
- 🛠 **`crush config`** — a fisher-style TUI to make it yours, live preview included
- 🐚 **Real POSIX `sh`** — `if`/`for`/`while`/`case`, functions, `$(...)`,
  `$((...))`, here-docs, `trap`, `set -euo pipefail`: your scripts run.
  Need it strict? `set -o posix`, `crush --posix`, or invoke it as
  `sh` (then it reads `/etc/profile`, `~/.profile` and `$ENV`, and
  none of crush's own config) — hardened against the yash test
  suite: 1949 passing, 33 skipped in the non-signal files

## Install

```sh
git clone https://github.com/GustavoPiaz2102/crush.git
cd crush
make
make install PREFIX=$HOME/.local   # or sudo make install
```

On Debian/Ubuntu, add the apt repository (amd64 + arm64):

```sh
curl -fsSL https://crush.servercontrol.dev.br/crush.gpg.key | sudo gpg --dearmor -o /usr/share/keyrings/crush.gpg
echo "deb [signed-by=/usr/share/keyrings/crush.gpg] https://crush.servercontrol.dev.br stable main" | sudo tee /etc/apt/sources.list.d/crush.list
sudo apt update && sudo apt install crush
```

On Arch, add the pacman repository (x86_64), then install:

```sh
curl -fsSL https://crush.servercontrol.dev.br/arch/crush-pacman.gpg.key | sudo pacman-key --add -
sudo pacman-key --lsign-key 8E75D3A82AAB79C6EDC9735706E8FC21727EC1C9
```

```ini
# add to /etc/pacman.conf
[crush]
Server = https://crush.servercontrol.dev.br/arch/$arch
```

```sh
sudo pacman -Sy crush
```

There's also a ready `PKGBUILD` in [packaging/aur/](packaging/aur/)
for building it yourself with `makepkg -si`.

Then just run it:

```sh
crush
```

Want it as your default shell?

```sh
sudo install -m 0755 ~/.local/bin/crush /usr/local/bin/crush
echo /usr/local/bin/crush | sudo tee -a /etc/shells
chsh -s /usr/local/bin/crush
```

## Make it yours

<p align="center">
  <img src="assets/screenshot-config.png" alt="crush config" width="88%">
</p>

Run `crush config` — inside or outside crush — and pick themes,
prompt styles, distro logos, icon sets and colours with a live
preview. Enter applies, `r` removes. No config file editing
required.

Prefer files? Two of them, in `~/.config/crush/`:

| File | What it's for |
|---|---|
| `config.json` | prompt, theme, colours, icons, behaviour |
| `startup.crush` | aliases and commands that run when crush opens |

`startup.crush` is created for you, with a commented template, the
first time you open crush. Full guide:
[docs/CUSTOMIZATION.md](docs/CUSTOMIZATION.md) ·
copy-ready examples in [examples/](examples/).

## Everyday use

```sh
crush                      # interactive shell
crush -c 'echo hi'         # run a command string
crush script.crush a b     # run a script ($0, $1, $2, ...)
crush config               # configuration manager
crush doctor               # check your config for problems
crush --posix script.sh    # strict POSIX mode (or: set -o posix)
crush --help               # everything else
```

Symlink or copy the binary as `sh` and it behaves as a POSIX
`sh`: POSIX mode on, profile/`$ENV` startup, no crush config.
Details in [docs/POSIX.md](docs/POSIX.md).

Pipelines, `&&`/`||`/`;`/`&`, ordered redirections, expansion,
globbing, aliases and abbreviations all work the way you'd expect —
and so does the full POSIX language:

```sh
for f in *.txt; do
    if grep -q crush "$f"; then echo "found a crush in $f <3"; fi
done
```

The complete reference lives in [docs/REFERENCE.md](docs/REFERENCE.md);
what changed in 0.2.0 is in [docs/RELEASE-0.2.0.md](docs/RELEASE-0.2.0.md).

## Honest limitations

crush is young and deliberately scoped. It speaks POSIX `sh`,
not bash: no arrays, `[[ ]]`, `select`, process substitution or
brace expansion, and no word splitting after expansion by
default (by design — `$var` stays one word; `set -o wordsplit`
opts in, and POSIX mode — `set -o posix`, `--posix`, or
invoking crush as `sh` — turns splitting on, `pipefail`/`trace`
off, and stops crush-only builtins like `z` and `local` from
shadowing `$PATH`). POSIX mode is conformance-tested against
the yash suite, not certified; see
[docs/POSIX.md](docs/POSIX.md) for the numbers and the known
gaps. The backlog is public and
prioritised in [docs/ROADMAP.md](docs/ROADMAP.md) and
[docs/IDEAS.md](docs/IDEAS.md).

## Development

```sh
make            # build (-Wall -Wextra, zero warnings)
make test       # 488 golden tests + 162 PTY tests (489 entries)
make debug      # AddressSanitizer + UBSan build
```

One `.c` per subsystem in `src/`, documented headers in
`include/`. Start with `include/crush.h`, then `src/repl.c`.

---

<p align="center">
  <img src="assets/logo.png" alt="crush logo" width="90"><br>
  <i>crush — a shell you'll fall for &lt;3</i>
</p>
