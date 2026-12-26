#!/usr/bin/env python3
"""PTY tests for crush: the editor, listings and the configurator.

These drive the real line editor through a pseudo-terminal, the way
a user would: type a partial word, press Tab, and check what the
editor inserted or listed, then run the completed line and check its
output. Covered contexts: builtins, aliases and $PATH executables in
the first word, directories only after `cd`, variables after `$`,
jobs after `%`, files elsewhere, the selectable completion menu
(descriptions, git branches, crush subcommands) and candidate
listing on a second Tab. Also: ghost autosuggestions (Right/End
accept, Enter never runs the ghost, completion disabled does not
confuse it), smart-case (case-insensitive) ghost suggestion and
completion with exact-case matches ranked first and the
candidate's casing inserted, syntax highlighting, Ctrl-R and
Up-prefix history
search, abbreviations, the kill ring, Alt-., native `ls` colours
and icons on a tty, OSC 7/133 terminal integration, distro/font/
icon fallbacks, greeting, startup.crush creation/migration/
execution and `crush reload`, `crush config` inside crush with
immediate effect, the catalogue-first configurator (search,
apply/save, restart, fine-tune, remove, extras, editor toggles,
font answers, narrow/NO_COLOR/TERM=dumb), history recall, Ctrl-C,
and the shipped examples/ files loading and running.

Sessions that must not see each other's history or config get a
fresh HOME/config directory under the fixture base; the shared
home is only for the original completion cases. A config session
unsets CRUSH_NO_CONFIG (extra_env value None) rather than setting
it empty, matching a real user shell. Host state the fixtures
cannot isolate (installed fonts) is forced through the product's
own overrides -- CRUSH_NERD_FONT=1/0 and a stub fc-list -- so the
suite passes identically on machines with and without a Nerd Font.

Run directly or via tests/run_tests.sh (which passes CRUSH_BIN and
CRUSH_TEST_TMP). Standalone, it creates its own fixtures in /tmp.
Exit status is 0 only when every case passes.
"""

import fcntl
import json
import os
import pty
import subprocess
import re
import select
import shutil
import signal
import struct
import sys
import tempfile
import termios
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CRUSH_BIN = os.environ.get("CRUSH_BIN", os.path.join(ROOT, "crush"))

PASS = 0
FAIL = 0
FAILED = []


def ok(name):
    global PASS
    PASS += 1
    print(f"ok {PASS + FAIL} - pty: {name}")


def not_ok(name, detail=""):
    global FAIL
    FAIL += 1
    FAILED.append(name)
    print(f"not ok {PASS + FAIL} - pty: {name}")
    if detail:
        for line in detail.splitlines():
            print(f"    {line}")


def check(name, condition, detail=""):
    if condition:
        ok(name)
    else:
        not_ok(name, detail)


ANSI = re.compile(r"\x1b\[[0-9;?]*[A-Za-z]|\x1b\][^\x07]*\x07")


def clean(raw: bytes) -> str:
    text = raw.decode("utf-8", "replace")
    text = ANSI.sub("", text)
    return text.replace("\r", "").replace("\x07", "").replace("\x01", "").replace("\x02", "")


class Session:
    """One interactive crush on a PTY, in the fixture directory."""

    def __init__(self, work, home, extra_env=None, argv=None,
                 cols=80, rows=24):
        self.work = work
        pid, fd = pty.fork()
        if pid == 0:  # child: become crush
            # Deterministic terminal size before exec, so the
            # configurator layout and editor wrapping do not depend
            # on the size of the terminal running the tests.
            fcntl.ioctl(0, termios.TIOCSWINSZ,
                        struct.pack("HHHH", rows, cols, 0, 0))
            os.chdir(work)
            env = {
                "HOME": home,
                "PATH": os.path.join(work, "bin") + ":/usr/bin:/bin",
                "TERM": "xterm",
                "LC_ALL": "C",
                "CRUSH_NO_CONFIG": "1",
            }
            if extra_env:
                for key, value in extra_env.items():
                    if value is None:
                        env.pop(key, None)
                    else:
                        env[key] = value
            os.execve(CRUSH_BIN, argv or [CRUSH_BIN], env)
        self.pid = pid
        self.fd = fd
        self.last_raw = b""
        self.initial = self._drain()
        self.initial_raw = self.last_raw

    def _drain(self, idle=0.3, cap=6.0):
        """Read until the terminal has been quiet for `idle` seconds."""
        out = b""
        deadline = time.time() + cap
        quiet_since = time.time()
        while time.time() < deadline:
            ready, _, _ = select.select([self.fd], [], [], 0.05)
            if ready:
                try:
                    data = os.read(self.fd, 65536)
                except OSError:
                    break
                if not data:
                    break
                out += data
                quiet_since = time.time()
            elif time.time() - quiet_since >= idle:
                break
        self.last_raw = out
        return clean(out)

    def send(self, data: bytes) -> str:
        os.write(self.fd, data)
        return self._drain()

    def send_each(self, data: bytes) -> str:
        """Send one key at a time; returns only the final frame.

        A combined write redraws once per keystroke, so the chunk
        contains every intermediate frame; filtering/search
        assertions need the last frame alone.
        """
        chunk = ""
        for i in range(len(data)):
            chunk = self.send(data[i:i + 1])
        return chunk

    def alive(self):
        try:
            pid, _ = os.waitpid(self.pid, os.WNOHANG)
            return pid == 0
        except (ChildProcessError, OSError):
            return False

    def close(self):
        try:
            os.write(self.fd, b"exit\r")
            self._drain(idle=0.2, cap=2.0)
        except OSError:
            pass
        try:
            _, status = os.waitpid(self.pid, os.WNOHANG)
            if status == 0 and os.waitpid(self.pid, os.WNOHANG) == (0, 0):
                os.kill(self.pid, signal.SIGKILL)
                os.waitpid(self.pid, 0)
        except (ChildProcessError, OSError):
            pass
        try:
            os.close(self.fd)
        except OSError:
            pass


def make_fixtures(base):
    work = os.path.join(base, "work")
    home = os.path.join(base, "home")
    for path in (work, home, os.path.join(work, "bin"),
                 os.path.join(work, "appledir"), os.path.join(work, "sub")):
        os.makedirs(path, exist_ok=True)
    files = {
        "a.txt": "alpha\n",
        "apple.txt": "apple\n",
        "zzfile1.txt": "one\n",
        "zzfile2.txt": "two\n",
    }
    for name, content in files.items():
        with open(os.path.join(work, name), "w") as fh:
            fh.write(content)
    for name in ("zzfake", "zzalpha", "zzalpine",
                 "zzcaseZexact", "zzCaseAother"):
        path = os.path.join(work, "bin", name)
        with open(path, "w") as fh:
            fh.write("#!/bin/sh\necho fake-tool-ran\n")
        os.chmod(path, 0o755)
    # Smart-case completion fixture: exact vs case-insensitive
    # candidates, names differing only by case, a common prefix
    # that only fixes case, directories, hidden and executable
    # files, all away from the other cases' listings.
    casefix = os.path.join(work, "casefix")
    for path in (casefix, os.path.join(casefix, "DocsDir"),
                 os.path.join(casefix, "sub"),
                 os.path.join(casefix, "AmbDir"),
                 os.path.join(casefix, "AMBDIR"),
                 os.path.join(casefix, "ExactDir"),
                 os.path.join(casefix, "exactdir")):
        os.makedirs(path, exist_ok=True)
    case_files = {
        "README.md": "readme-upper\n",
        "readme-notes.txt": "readme-lower\n",
        "MixedCase.txt": "mixed-content\n",
        "prefixone.txt": "prefix-one\n",
        "prefixtwo.txt": "prefix-two\n",
        "SameCase.txt": "same-mixed\n",
        "SAMECASE.txt": "same-upper\n",
        "docsfile.txt": "docs-file\n",
        ".HiddenFile": "hidden-content\n",
        os.path.join("sub", "README-sub.txt"): "readme-sub\n",
        os.path.join("AmbDir", "amb-a.txt"): "amb-a\n",
        os.path.join("AMBDIR", "amb-b.txt"): "amb-b\n",
        os.path.join("ExactDir", "only-exact.txt"): "only-exact\n",
        os.path.join("exactdir", "only-ci.txt"): "only-ci\n",
    }
    for name, content in case_files.items():
        with open(os.path.join(casefix, name), "w") as fh:
            fh.write(content)
    run_me = os.path.join(casefix, "RunMe.sh")
    with open(run_me, "w") as fh:
        fh.write("#!/bin/sh\necho run-me-ran\n")
    os.chmod(run_me, 0o755)
    # Listing fixture: one of each kind ls colours/icons classify.
    lsfix = os.path.join(work, "lsfix")
    for path in (lsfix, os.path.join(lsfix, "appledir"),
                 os.path.join(lsfix, "sub")):
        os.makedirs(path, exist_ok=True)
    for name in ("a.txt", "pic.png", "arc.zip", "code.c"):
        with open(os.path.join(lsfix, name), "w") as fh:
            fh.write("x\n")
    run_sh = os.path.join(lsfix, "run.sh")
    with open(run_sh, "w") as fh:
        fh.write("#!/bin/sh\necho run\n")
    os.chmod(run_sh, 0o755)
    for link, target in (("link.txt", "a.txt"), ("broken", "nowhere")):
        path = os.path.join(lsfix, link)
        if not os.path.lexists(path):
            os.symlink(target, path)
    # Git fixture without forking git: HEAD + branch refs are all
    # the prompt and branch completion read.
    gitfix = os.path.join(work, "gitfix")
    heads = os.path.join(gitfix, ".git", "refs", "heads")
    os.makedirs(heads, exist_ok=True)
    with open(os.path.join(gitfix, ".git", "HEAD"), "w") as fh:
        fh.write("ref: refs/heads/main\n")
    for branch in ("main", "feature-x", "fix-y"):
        with open(os.path.join(heads, branch), "w") as fh:
            fh.write("0" * 40 + "\n")
    return work, home


def fresh_dir(base, name):
    path = os.path.join(base, name)
    os.makedirs(path, exist_ok=True)
    return path


def cfg_env(cfg, extra=None):
    """Environment for a session that really loads cfg/config.json."""
    env = {"CRUSH_NO_CONFIG": None, "CRUSH_CONFIG_DIR": cfg}
    if extra:
        env.update(extra)
    return env


def write_file(path, content):
    with open(path, "w") as fh:
        fh.write(content)


def read_file(path):
    with open(path) as fh:
        return fh.read()


def read_json(path):
    with open(path) as fh:
        return json.load(fh)


def main():
    if not os.access(CRUSH_BIN, os.X_OK):
        print(f"pty_tests: crush binary not executable: {CRUSH_BIN}",
              file=sys.stderr)
        return 1

    shared = os.environ.get("CRUSH_TEST_TMP")
    if shared and os.path.isdir(os.path.join(shared, "work")):
        base = shared
        work, home = make_fixtures(base)  # adds PTY-only fixtures too
        own_tmp = None
    else:
        own_tmp = tempfile.mkdtemp(prefix="crush-pty-tests.", dir="/tmp")
        base = own_tmp
        work, home = make_fixtures(base)

    try:
        run_cases(work, home, base)
    finally:
        if own_tmp:
            shutil.rmtree(own_tmp, ignore_errors=True)

    print(f"# pty: {PASS} passed, {FAIL} failed")
    if FAIL:
        print("failed pty cases:")
        for name in FAILED:
            print(f"  - {name}")
        return 1
    return 0


def run_cases(work, home, base):
    # -- first word: builtin -------------------------------------------
    s = Session(work, home)
    try:
        chunk = s.send(b"ech\t")
        check("Tab completes a builtin (ech -> echo)",
              "echo " in chunk, f"chunk: {chunk!r}")
        chunk = s.send(b"hello-from-completion\r")
        check("completed builtin line runs",
              "hello-from-completion" in chunk, f"chunk: {chunk!r}")
    finally:
        s.close()

    # -- first word: $PATH executable ----------------------------------
    s = Session(work, home)
    try:
        chunk = s.send(b"zzf\t")
        check("Tab completes a PATH executable (zzf -> zzfake)",
              "zzfake" in chunk, f"chunk: {chunk!r}")
        chunk = s.send(b"\r")
        check("completed PATH command runs",
              "fake-tool-ran" in chunk, f"chunk: {chunk!r}")
    finally:
        s.close()

    # -- first word: alias ---------------------------------------------
    s = Session(work, home)
    try:
        s.send(b"alias zzhi='echo alias-ran'\r")
        chunk = s.send(b"zzh\t")
        check("Tab completes an alias (zzh -> zzhi)",
              "zzhi" in chunk, f"chunk: {chunk!r}")
        chunk = s.send(b"\r")
        check("completed alias runs", "alias-ran" in chunk,
              f"chunk: {chunk!r}")
    finally:
        s.close()

    # -- second Tab lists candidates ------------------------------------
    s = Session(work, home)
    try:
        s.send(b"zzal\t")  # common prefix of zzalpha/zzalpine
        chunk = s.send(b"\t")
        check("second Tab lists command candidates",
              "zzalpha" in chunk and "zzalpine" in chunk,
              f"chunk: {chunk!r}")
        s.send(b"\x03")
        chunk = s.send(b"cat zzfile\t")
        chunk += s.send(b"\t")
        check("second Tab lists file candidates",
              "zzfile1.txt" in chunk and "zzfile2.txt" in chunk,
              f"chunk: {chunk!r}")
        s.send(b"\x03")
    finally:
        s.close()

    # -- cd completes directories only ----------------------------------
    s = Session(work, home)
    try:
        chunk = s.send(b"cd app\t")
        check("cd Tab completes the directory (app -> appledir/)",
              "appledir/" in chunk, f"chunk: {chunk!r}")
        check("cd Tab does not offer the file apple.txt",
              "apple.txt" not in chunk, f"chunk: {chunk!r}")
        s.send(b"\r")
        chunk = s.send(b"pwd\r")
        check("completed cd lands in the directory",
              os.path.join(work, "appledir") in chunk, f"chunk: {chunk!r}")
    finally:
        s.close()

    # -- variables after $ ----------------------------------------------
    s = Session(work, home)
    try:
        chunk = s.send(b"echo $HO\t")
        check("Tab completes a variable ($HO -> $HOME)",
              "$HOME" in chunk, f"chunk: {chunk!r}")
        chunk = s.send(b"\r")
        check("completed variable expands when run",
              home in chunk, f"chunk: {chunk!r}")
    finally:
        s.close()

    # -- jobs after % ----------------------------------------------------
    s = Session(work, home)
    try:
        s.send(b"sleep 5 &\r")
        chunk = s.send(b"kill %\t")
        check("Tab completes a job id (% -> %1)",
              "%1" in chunk, f"chunk: {chunk!r}")
        s.send(b"\r")
        chunk = s.send(b"wait %1; echo killed=$?\r")
        check("completed kill terminated the job",
              "killed=143" in chunk, f"chunk: {chunk!r}")
    finally:
        s.close()

    # -- files in argument position --------------------------------------
    s = Session(work, home)
    try:
        chunk = s.send(b"cat a.t\t")
        check("Tab completes a file argument (a.t -> a.txt)",
              "a.txt" in chunk, f"chunk: {chunk!r}")
        chunk = s.send(b"\r")
        check("completed file argument runs",
              "alpha" in chunk, f"chunk: {chunk!r}")
    finally:
        s.close()

    # -- B: startup.crush creation, execution, reload -------------------
    cfg_fresh = os.path.join(base, "pty-cfg-fresh")
    s = Session(work, fresh_dir(base, "home-fresh"), cfg_env(cfg_fresh))
    try:
        startup = os.path.join(cfg_fresh, "startup.crush")
        check("first interactive run creates startup.crush",
              os.path.isfile(startup)
              and "# startup.crush" in read_file(startup)
              and "alias ll=" in read_file(startup),
              f"cfg contents: {os.listdir(cfg_fresh) if os.path.isdir(cfg_fresh) else 'missing'}")
        check("startup template prints nothing and creates no config.json",
              "startup.crush" not in s.initial
              and not os.path.exists(os.path.join(cfg_fresh, "config.json")),
              f"initial: {s.initial!r}")
    finally:
        s.close()
    with open(startup, "a") as fh:
        fh.write("export ZZSTART=live\n")
        fh.write("alias zzstart='echo startup-alias-ran'\n")
    s = Session(work, fresh_dir(base, "home-fresh"), cfg_env(cfg_fresh))
    try:
        chunk = s.send(b"zzstart; echo val=$ZZSTART\r")
        check("startup.crush alias and export are live next run",
              "startup-alias-ran" in chunk and "val=live" in chunk,
              f"chunk: {chunk!r}")
        # crush reload re-runs the edited file without restarting.
        with open(startup, "a") as fh:
            fh.write("alias zzreloaded='echo reload-alias-ran'\n")
        s.send(b"crush reload\r")
        chunk = s.send(b"zzreloaded\r")
        check("crush reload re-runs startup.crush",
              "reload-alias-ran" in chunk, f"chunk: {chunk!r}")
    finally:
        s.close()
    # CRUSH_NO_CONFIG creates nothing, even interactively.
    cfg_disabled = os.path.join(base, "pty-cfg-disabled")
    s = Session(work, fresh_dir(base, "home-disabled"),
                {"CRUSH_CONFIG_DIR": cfg_disabled})
    try:
        check("CRUSH_NO_CONFIG creates no startup.crush",
              not os.path.exists(os.path.join(cfg_disabled, "startup.crush")),
              f"cfg exists: {os.path.isdir(cfg_disabled)}")
    finally:
        s.close()

    # -- B: legacy config.crush migrates, then is ignored ---------------
    cfg_legacy = fresh_dir(base, "pty-cfg-legacy")
    legacy_text = ("export CRUSH_TEST_FROM_CONFIG=loaded\n"
                   "alias zzfromconfig='echo from-config-alias'\n"
                   "echo config-crush-ran\n")
    write_file(os.path.join(cfg_legacy, "config.crush"), legacy_text)
    s = Session(work, fresh_dir(base, "home-legacy"), cfg_env(cfg_legacy))
    try:
        check("legacy config.crush runs at interactive startup",
              "config-crush-ran" in s.initial, f"initial: {s.initial!r}")
        chunk = s.send(b"echo value=$CRUSH_TEST_FROM_CONFIG; zzfromconfig\r")
        check("legacy export and alias are live",
              "value=loaded" in chunk and "from-config-alias" in chunk,
              f"chunk: {chunk!r}")
        migrated = read_file(os.path.join(cfg_legacy, "startup.crush"))
        check("config.crush is migrated into startup.crush verbatim",
              "migrated from config.crush" in migrated
              and "alias zzfromconfig='echo from-config-alias'" in migrated,
              f"startup.crush: {migrated!r}")
        check("migration leaves config.crush untouched as a backup",
              read_file(os.path.join(cfg_legacy, "config.crush")) == legacy_text,
              "config.crush changed during migration")
    finally:
        s.close()
    write_file(os.path.join(cfg_legacy, "config.crush"),
               "alias zzfromconfig='echo legacy-should-not-run'\n"
               "echo legacy-should-not-run\n")
    s = Session(work, fresh_dir(base, "home-legacy"), cfg_env(cfg_legacy))
    try:
        chunk = s.send(b"zzfromconfig\r")
        check("once migrated, config.crush next to startup.crush is ignored",
              "legacy-should-not-run" not in s.initial
              and "from-config-alias" in chunk
              and "legacy-should-not-run" not in chunk,
              f"initial: {s.initial!r} chunk: {chunk!r}")
    finally:
        s.close()

    # -- config.json prompt symbol ---------------------------------------
    cfg_symbol = fresh_dir(base, "pty-cfg-symbol")
    write_file(os.path.join(cfg_symbol, "startup.crush"), "# mine\n")
    write_file(os.path.join(cfg_symbol, "config.json"),
               '{ "prompt": { "format": "{cwd} {status}",'
               ' "symbol": ">>" } }\n')
    s = Session(work, fresh_dir(base, "home-symbol"), cfg_env(cfg_symbol))
    try:
        check("config.json prompt symbol is used",
              ">>" in s.initial, f"initial: {s.initial!r}")
    finally:
        s.close()

    # -- E: ghost autosuggestions -----------------------------------------
    ghost_home = fresh_dir(base, "home-ghost")
    s = Session(work, ghost_home)
    try:
        s.send(b"echo ghost-target-xyz\r")
        s.send(b"ech")
        check("ghost text is dim after the cursor",
              b"\x1b[2m\x1b[90mo ghost-target-xyz" in s.last_raw,
              f"raw: {s.last_raw!r}")
        chunk = s.send(b"\x1b[C")  # Right accepts the whole ghost
        check("Right accepts the ghost into the line",
              "echo ghost-target-xyz" in chunk
              and b"90m" not in s.last_raw,
              f"chunk: {chunk!r} raw: {s.last_raw!r}")
        chunk = s.send(b"\r")
        check("accepted ghost runs", "\nghost-target-xyz\n" in chunk,
              f"chunk: {chunk!r}")
        s.send(b"echo alpha beta gamma\r")
        s.send(b"echo al")
        chunk = s.send(b"\x1b[F")  # End accepts too
        check("End accepts the ghost",
              "echo alpha beta gamma" in chunk, f"chunk: {chunk!r}")
        s.send(b"\x03")
        s.send(b"echo al")
        chunk = s.send(b"\r")  # Enter must run only the typed text
        check("Enter runs only the typed text, never the ghost",
              "\nal\n" in chunk and "\nalpha beta gamma\n" not in chunk,
              f"chunk: {chunk!r}")
        s.send(b"echo one two three\r")
        s.send(b"echo o")
        s.send(b"\x1b[1;3C")  # Alt-Right accepts one word
        check("Alt-Right accepts one ghost word",
              b"one\x1b[2m\x1b[90m two three" in s.last_raw,
              f"raw: {s.last_raw!r}")
        chunk = s.send(b"\x1b")  # Esc dismisses the rest
        check("Esc dismisses the ghost",
              chunk.rstrip().endswith("echo one")
              and b"90m" not in s.last_raw,
              f"chunk: {chunk!r} raw: {s.last_raw!r}")
        s.send(b"\x03")
    finally:
        s.close()
    # Autosuggestions off: no ghost bytes at all.
    cfg_noghost = fresh_dir(base, "pty-cfg-noghost")
    write_file(os.path.join(cfg_noghost, "startup.crush"), "# mine\n")
    write_file(os.path.join(cfg_noghost, "config.json"),
               '{ "editor": { "autosuggestions": false } }\n')
    s = Session(work, ghost_home, cfg_env(cfg_noghost))
    try:
        chunk = s.send(b"ech")
        check("autosuggestions:false shows no ghost",
              b"90m" not in s.last_raw
              and "ghost-target-xyz" not in chunk,
              f"chunk: {chunk!r} raw: {s.last_raw!r}")
        s.send(b"\x03")
    finally:
        s.close()

    # -- completion disabled must not be confused with the ghost ----------
    cfg_nocomplete = fresh_dir(base, "pty-cfg-nocomplete")
    write_file(os.path.join(cfg_nocomplete, "startup.crush"), "# mine\n")
    write_file(os.path.join(cfg_nocomplete, "config.json"),
               '{ "completion": { "enabled": false } }\n')
    s = Session(work, fresh_dir(base, "home-nocomplete"),
                cfg_env(cfg_nocomplete))
    try:
        s.send(b"echo completion-ghost-target\r")
        s.send(b"ech")
        check("completion disabled: ghost still shows (it is not Tab)",
              b"\x1b[2m\x1b[90mo completion-ghost-target" in s.last_raw,
              f"raw: {s.last_raw!r}")
        chunk = s.send(b"\t")
        check("completion disabled: Tab neither completes nor accepts ghost",
              chunk == "" and b"\x07" in s.last_raw,
              f"chunk: {chunk!r} raw: {s.last_raw!r}")
        chunk = s.send(b"\r")
        check("completion disabled: Enter runs the typed ech only",
              "command not found" in chunk
              and "\ncompletion-ghost-target\n" not in chunk,
              f"chunk: {chunk!r}")
    finally:
        s.close()

    # -- smart-case ghost autosuggestions --------------------------------
    s = Session(work, fresh_dir(base, "home-ghost-case"))
    try:
        s.send(b"echo ghost-case-target\r")
        s.send_each(b"ECH")
        check("ghost: ECH suggests echo in the entry's casing",
              b"ech\x1b[0m\x1b[2m\x1b[90mo ghost-case-target"
              in s.last_raw and b"ECH" not in s.last_raw,
              f"raw: {s.last_raw!r}")
        chunk = s.send(b"\x1b[C")  # Right accepts
        check("ghost: accepting ECH yields echo, not ECH, casing",
              "echo ghost-case-target" in chunk
              and "ECH ghost" not in chunk,
              f"chunk: {chunk!r}")
        chunk = s.send(b"\r")
        check("ghost: accepted case-insensitive suggestion runs",
              "\nghost-case-target\n" in chunk, f"chunk: {chunk!r}")
        s.send_each(b"EcH")
        chunk = s.send(b"\x06")  # Ctrl-F accepts like Right
        check("ghost: mixed-case EcH accepts to echo casing",
              "echo ghost-case-target" in chunk, f"chunk: {chunk!r}")
        s.send(b"\x03")
        s.send(b"echo alpha beta gamma\r")
        s.send(b"ECHO AL")
        s.send(b"\x1b[1;3C")  # Alt-Right accepts one word
        check("ghost: Alt-Right one word keeps candidate casing",
              b"alpha\x1b[2m\x1b[90m beta gamma" in s.last_raw,
              f"raw: {s.last_raw!r}")
        s.send(b"\x03")
        # Ranking: an older exact-case match beats a newer
        # case-insensitive one; recency decides within a tier.
        s.send(b"echo TIER-exact-old\r")
        s.send(b"echo tier-ci-new\r")
        s.send_each(b"echo TIER")
        check("ghost: older exact-case match beats newer insensitive",
              b"\x1b[2m\x1b[90m-exact-old" in s.last_raw
              and b"ci-new" not in s.last_raw,
              f"raw: {s.last_raw!r}")
        s.send(b"\x03")
        s.send_each(b"echo tier")
        check("ghost: exact-case tier wins from the other side too",
              b"\x1b[2m\x1b[90m-ci-new" in s.last_raw,
              f"raw: {s.last_raw!r}")
        s.send(b"\x03")
    finally:
        s.close()

    # -- smart-case Tab completion: commands and specs -------------------
    s = Session(work, fresh_dir(base, "home-complete-case"))
    try:
        chunk = s.send(b"ECH\t")
        check("complete: ECH completes the echo builtin",
              "echo " in chunk, f"chunk: {chunk!r}")
        chunk = s.send(b"case-builtin-ran\r")
        check("complete: case-completed builtin runs",
              "case-builtin-ran" in chunk, f"chunk: {chunk!r}")
        chunk = s.send(b"ZZF\t")
        check("complete: ZZF completes the PATH executable zzfake",
              "zzfake" in chunk, f"chunk: {chunk!r}")
        s.send(b"\x03")
        s.send(b"alias zzhi='echo alias-case-ran'\r")
        chunk = s.send(b"ZZH\t")
        check("complete: ZZH completes the alias zzhi",
              "zzhi" in chunk, f"chunk: {chunk!r}")
        chunk = s.send(b"\r")
        check("complete: case-completed alias runs",
              "alias-case-ran" in chunk, f"chunk: {chunk!r}")
        chunk = s.send(b"IF\t")
        check("complete: IF completes the if keyword",
              "if " in chunk, f"chunk: {chunk!r}")
        s.send(b"\x03")
        # Exact-case command ranks before a case-insensitive one.
        s.send(b"zzcase")
        chunk = s.send(b"\t")
        check("complete: exact-case command listed before insensitive",
              "zzcaseZexact" in chunk and "zzCaseAother" in chunk
              and chunk.index("zzcaseZexact")
              < chunk.index("zzCaseAother"),
              f"chunk: {chunk!r}")
        s.send(b"\x1b")
        s.send(b"\x03")
        chunk = s.send(b"git STAT\t")
        check("complete: git STAT completes the status subcommand",
              "git status" in chunk, f"chunk: {chunk!r}")
        s.send(b"\x03")
        chunk = s.send(b"GIT STAT\t")
        check("complete: GIT context still offers git subcommands",
              "GIT status" in chunk, f"chunk: {chunk!r}")
        s.send(b"\x03")
        chunk = s.send(b"crush DOC\t")
        check("complete: crush DOC completes doctor",
              "crush doctor" in chunk, f"chunk: {chunk!r}")
        s.send(b"\x03")
        chunk = s.send(b"kill -term\t")
        check("complete: kill -term completes -TERM",
              "kill -TERM" in chunk, f"chunk: {chunk!r}")
        s.send(b"\x03")
        chunk = s.send(b"set PIPE\t")
        check("complete: set PIPE completes pipefail",
              "set pipefail" in chunk, f"chunk: {chunk!r}")
        s.send(b"\x03")
        chunk = s.send(b"set -o ERR\t")
        check("complete: set -o ERR completes errexit",
              "set -o errexit" in chunk, f"chunk: {chunk!r}")
        s.send(b"\x03")
        chunk = s.send(b"trap 'echo x' int\t")
        check("complete: trap int completes INT",
              "trap 'echo x' INT" in chunk, f"chunk: {chunk!r}")
        s.send(b"\x03")
        chunk = s.send(b"history CLE\t")
        check("complete: history CLE completes clear",
              "history clear" in chunk, f"chunk: {chunk!r}")
        s.send(b"\x03")
        chunk = s.send(b"echo $ho\t")
        check("complete: $ho completes $HOME",
              "$HOME" in chunk, f"chunk: {chunk!r}")
        chunk = s.send(b"\r")
        check("complete: case-completed variable expands",
              fresh_dir(base, "home-complete-case") in chunk,
              f"chunk: {chunk!r}")
        chunk = s.send(b"export ho\t")
        check("complete: export ho completes HOME",
              "export HOME" in chunk, f"chunk: {chunk!r}")
        s.send(b"\x03")
        # Variables differing only by case are never merged.
        s.send(b"export ZZFoo=1; export ZZFOO=2\r")
        s.send(b"echo $zzfo")
        chunk = s.send(b"\t")
        check("complete: $ZZFoo and $ZZFOO both offered, not merged",
              "$ZZFoo" in chunk and "$ZZFOO" in chunk,
              f"chunk: {chunk!r}")
        s.send(b"\x1b")
        s.send(b"\x03")
    finally:
        s.close()
    gitfix = os.path.join(work, "gitfix")
    s = Session(gitfix, fresh_dir(base, "home-branch-case"))
    try:
        chunk = s.send(b"git checkout FEA\t")
        check("complete: git checkout FEA completes feature-x",
              "git checkout feature-x" in chunk, f"chunk: {chunk!r}")
        s.send(b"\x03")
    finally:
        s.close()

    # -- smart-case Tab completion: paths --------------------------------
    casefix = os.path.join(work, "casefix")
    s = Session(casefix, fresh_dir(base, "home-path-case"))
    try:
        chunk = s.send(b"cat readm\t")
        check("complete: readm menu ranks exact readme before README",
              "readme-notes.txt" in chunk and "README.md" in chunk
              and chunk.index("readme-notes.txt")
              < chunk.index("README.md"),
              f"chunk: {chunk!r}")
        s.send(b"\x1b[B")  # Down to README.md
        chunk = s.send(b"\r")  # menu Enter inserts, does not run
        check("complete: menu inserts README.md in its own casing",
              "cat README.md" in chunk, f"chunk: {chunk!r}")
        chunk = s.send(b"\r")
        check("complete: case-completed path runs",
              "readme-upper" in chunk, f"chunk: {chunk!r}")
        chunk = s.send(b"cat MIXED\t")
        check("complete: MIXED completes MixedCase.txt",
              "MixedCase.txt" in chunk, f"chunk: {chunk!r}")
        chunk = s.send(b"\r")
        check("complete: mixed-case path runs",
              "mixed-content" in chunk, f"chunk: {chunk!r}")
        chunk = s.send(b"cat sub/read\t")
        check("complete: sub/read completes sub/README-sub.txt",
              "sub/README-sub.txt" in chunk, f"chunk: {chunk!r}")
        s.send(b"\x03")
        # No-file contexts are recognised smart-case too: TRAP's
        # action and FOR's variable name offer no file names,
        # exactly like trap/for (README.md must not appear).
        chunk = s.send(b"TRAP read\t")
        check("complete: TRAP context offers no files",
              "README" not in chunk and b"\x07" in s.last_raw,
              f"chunk: {chunk!r} raw: {s.last_raw!r}")
        s.send(b"\x03")
        chunk = s.send(b"FOR read\t")
        check("complete: FOR context offers no files",
              "README" not in chunk and b"\x07" in s.last_raw,
              f"chunk: {chunk!r} raw: {s.last_raw!r}")
        s.send(b"\x03")
        chunk = s.send(b"cd docs\t")
        check("complete: cd docs completes DocsDir/ only",
              "DocsDir/" in chunk and "docsfile" not in chunk,
              f"chunk: {chunk!r}")
        s.send(b"\x03")
        chunk = s.send(b"CD docs\t")
        check("complete: CD context still completes directories",
              "CD DocsDir/" in chunk, f"chunk: {chunk!r}")
        s.send(b"\x03")
        chunk = s.send(b"./runme\t")
        check("complete: ./runme completes ./RunMe.sh",
              "./RunMe.sh" in chunk, f"chunk: {chunk!r}")
        chunk = s.send(b"\r")
        check("complete: case-completed executable path runs",
              "run-me-ran" in chunk, f"chunk: {chunk!r}")
        # Common prefix that only fixes case: first Tab rewrites
        # PREFIX to prefix, second Tab opens the menu.
        s.send(b"cat PREFIX")
        chunk = s.send(b"\t")
        check("complete: PREFIX Tab fixes case to the common prefix",
              "cat prefix" in chunk and "prefixone" not in chunk,
              f"chunk: {chunk!r}")
        chunk = s.send(b"\t")
        check("complete: second Tab lists the prefix candidates",
              "prefixone.txt" in chunk and "prefixtwo.txt" in chunk,
              f"chunk: {chunk!r}")
        s.send(b"\x1b")
        s.send(b"\x03")
        # Candidates differing only by case: menu, both listed,
        # selection inserts the chosen casing.
        s.send(b"cat samecase")
        chunk = s.send(b"\t")
        check("complete: samecase lists both case variants",
              "SameCase.txt" in chunk and "SAMECASE.txt" in chunk,
              f"chunk: {chunk!r}")
        s.send(b"\x1b[B")  # Down: SAMECASE.txt sorts first
        chunk = s.send(b"\r")
        check("complete: menu choice keeps its exact casing",
              "cat SameCase.txt" in chunk, f"chunk: {chunk!r}")
        chunk = s.send(b"\r")
        check("complete: chosen case variant is the file that runs",
              "same-mixed" in chunk, f"chunk: {chunk!r}")
        # Hidden files still need the dot.
        s.send(b"cat hid")
        chunk = s.send(b"\t")
        check("complete: hidden file not offered without the dot",
              chunk == "" and b"\x07" in s.last_raw,
              f"chunk: {chunk!r} raw: {s.last_raw!r}")
        s.send(b"\x03")
        chunk = s.send(b"cat .hid\t")
        check("complete: .hid completes .HiddenFile",
              ".HiddenFile" in chunk, f"chunk: {chunk!r}")
        s.send(b"\x03")
        # Directory components resolve case-insensitively too.
        chunk = s.send(b"cat SUB/READ\t")
        check("complete: SUB/READ completes sub/README-sub.txt",
              "sub/README-sub.txt" in chunk, f"chunk: {chunk!r}")
        chunk = s.send(b"\r")
        check("complete: resolved directory path runs",
              "readme-sub" in chunk, f"chunk: {chunk!r}")
        s.send(b"cat ambdir/amb")
        chunk = s.send(b"\t")
        check("complete: ambiguous case-variant dirs both listed",
              "amb-a.txt" in chunk and "amb-b.txt" in chunk,
              f"chunk: {chunk!r}")
        chunk = s.send(b"\r")  # menu Enter inserts the full path
        check("complete: ambiguous menu choice keeps directory casing",
              "cat AMBDIR/amb-b.txt" in chunk, f"chunk: {chunk!r}")
        s.send(b"\x03")
        chunk = s.send(b"cat ExactDir/only\t")
        check("complete: existing typed directory is not merged",
              "ExactDir/only-exact.txt" in chunk
              and "only-ci" not in chunk,
              f"chunk: {chunk!r}")
        s.send(b"\x03")
    finally:
        s.close()

    # -- case_insensitive off: exact-case matching everywhere ------------
    cfg_case_off = fresh_dir(base, "pty-cfg-case-off")
    write_file(os.path.join(cfg_case_off, "startup.crush"), "# mine\n")
    write_file(os.path.join(cfg_case_off, "config.json"),
               '{ "completion": { "case_insensitive": false } }\n')
    s = Session(work, fresh_dir(base, "home-case-off"),
                cfg_env(cfg_case_off))
    try:
        s.send(b"echo case-off-target\r")
        chunk = s.send_each(b"ECH")
        check("case off: ECH shows no ghost",
              b"90m" not in s.last_raw
              and "case-off-target" not in chunk,
              f"chunk: {chunk!r} raw: {s.last_raw!r}")
        chunk = s.send(b"\t")
        check("case off: ECH Tab does not complete echo",
              chunk == "" and b"\x07" in s.last_raw,
              f"chunk: {chunk!r} raw: {s.last_raw!r}")
        s.send(b"\x03")
        s.send(b"ech")
        check("case off: exact-case ghost still shows",
              b"\x1b[2m\x1b[90mo case-off-target" in s.last_raw,
              f"raw: {s.last_raw!r}")
        s.send(b"\x03")
    finally:
        s.close()

    # -- history recall and the history builtin --------------------------
    s = Session(work, home)
    try:
        s.send(b"echo history-marker\r")
        chunk = s.send(b"\x1b[A")  # Up
        check("Up recalls the previous command",
              "echo history-marker" in chunk, f"chunk: {chunk!r}")
        chunk = s.send(b"\r")
        check("recalled command runs again",
              "history-marker" in chunk, f"chunk: {chunk!r}")
        chunk = s.send(b"history\r")
        check("history builtin lists past commands",
              "echo history-marker" in chunk, f"chunk: {chunk!r}")
    finally:
        s.close()

    # -- Ctrl-C cancels the line, shell survives -------------------------
    s = Session(work, home)
    try:
        s.send(b"echo should-not-run")
        chunk = s.send(b"\x03")
        chunk += s.send(b"echo after-ctrl-c\r")
        check("Ctrl-C cancels the line and the shell survives",
              "after-ctrl-c" in chunk, f"chunk: {chunk!r}")
        check("cancelled line never ran",
              chunk.count("should-not-run") == 0, f"chunk: {chunk!r}")
    finally:
        s.close()

    # -- Ctrl-Z stops a foreground job; bg/fg/Ctrl-C ---------------------
    s = Session(work, home)
    try:
        s.send(b"sleep 30\r")
        chunk = s.send(b"\x1a")  # Ctrl-Z
        check("Ctrl-Z stops the foreground job",
              "Stopped" in chunk, f"chunk: {chunk!r}")
        chunk = s.send(b"bg\r")
        chunk += s.send(b"jobs\r")
        check("bg resumes the stopped job",
              "Running" in chunk, f"chunk: {chunk!r}")
        s.send(b"fg\r")
        chunk = s.send(b"\x03")  # Ctrl-C kills the foregrounded job
        chunk += s.send(b"echo status=$?\r")
        check("fg then Ctrl-C reports 130 and the shell survives",
              "status=130" in chunk, f"chunk: {chunk!r}")
    finally:
        s.close()

    # -- Ctrl-Z at the prompt suspends the shell itself ------------------
    # Nested crush: the inner shell's process group is not orphaned,
    # so SIGTSTP really stops it and the outer shell reports the job.
    s = Session(work, home)
    try:
        s.send((CRUSH_BIN + "\r").encode())
        chunk = s.send(b"\x1a")  # Ctrl-Z in the inner shell
        check("Ctrl-Z at the prompt stops the inner shell",
              "Stopped" in chunk, f"chunk: {chunk!r}")
        s.send(b"fg\r")
        chunk = s.send(b"echo inner-alive\r")
        check("fg resumes the inner shell",
              "inner-alive" in chunk, f"chunk: {chunk!r}")
        s.send(b"exit\r")
        chunk = s.send(b"echo outer-alive\r")
        check("outer shell survives the nested suspend",
              "outer-alive" in chunk, f"chunk: {chunk!r}")
    finally:
        s.close()

    # -- bracketed paste does not execute on pasted newlines -------------
    s = Session(work, home)
    try:
        chunk = s.send(b"\x1b[200~echo pasted-one\necho pasted-two\n\x1b[201~")
        check("bracketed paste is inserted, not executed",
              chunk.count("pasted-one") <= 1 and "pasted-two" in chunk,
              f"chunk: {chunk!r}")
        chunk = s.send(b"\r")
        check("pasted lines run on Enter",
              "pasted-one" in chunk and "pasted-two" in chunk,
              f"chunk: {chunk!r}")
    finally:
        s.close()

    # -- bare Esc does not eat the next keystroke -------------------------
    s = Session(work, home)
    try:
        s.send(b"\x1b")
        chunk = s.send(b"echo after-esc\r")
        check("bare Esc is ignored, typing still works",
              "after-esc" in chunk, f"chunk: {chunk!r}")
    finally:
        s.close()

    # -- wide glyphs count two columns ------------------------------------
    s = Session(work, home)
    try:
        s.send("echo \u4e16\u754c".encode("utf-8"))
        s.send(b"\x01")  # Ctrl-A
        cols_home = [int(n) for n in
                     re.findall(rb"\x1b\[(\d+)C", s.last_raw)]
        s.send(b"\x1b[C" * 5)  # Right x5: past "echo "
        s.send(b"\x1b[C")      # Right: past the wide glyph
        cols_wide = [int(n) for n in
                     re.findall(rb"\x1b\[(\d+)C", s.last_raw)]
        check("cursor moves two columns over a wide glyph",
              bool(cols_home) and bool(cols_wide) and
              cols_wide[-1] == cols_home[-1] + 5 + 2,
              f"home cols {cols_home}, wide cols {cols_wide}")
        s.send(b"\x03")
    finally:
        s.close()

    # -- NO_COLOR disables prompt colours ---------------------------------
    s = Session(work, home, {"NO_COLOR": "1"})
    try:
        check("NO_COLOR: prompt has no colour escapes",
              b"\x1b[3" not in s.initial_raw and
              b"\x1b[9" not in s.initial_raw,
              f"initial raw: {s.initial_raw!r}")
    finally:
        s.close()
    s = Session(work, home)
    try:
        check("without NO_COLOR the prompt is coloured",
              b"\x1b[3" in s.initial_raw or b"\x1b[9" in s.initial_raw,
              f"initial raw: {s.initial_raw!r}")
    finally:
        s.close()

    # -- exit warns once about running jobs --------------------------------
    s = Session(work, home)
    try:
        s.send(b"sleep 5 &\r")
        chunk = s.send(b"exit\r")
        check("exit warns about running jobs",
              "running jobs" in chunk, f"chunk: {chunk!r}")
        chunk = s.send(b"echo still-alive\r")
        check("shell survives the first exit",
              "still-alive" in chunk, f"chunk: {chunk!r}")
        s.send(b"kill %1\r")
        s.send(b"wait\r")
    finally:
        s.close()

    # -- SIGTERM saves history and exits 143 --------------------------------
    s = Session(work, home)
    try:
        s.send(b"echo sigterm-history-marker\r")
        os.kill(s.pid, signal.SIGTERM)
        _, status = os.waitpid(s.pid, 0)
        hist = os.path.join(home, ".local", "share", "crush", "history")
        saved = ""
        if os.path.exists(hist):
            with open(hist) as fh:
                saved = fh.read()
        check("SIGTERM exits with 143",
              os.WIFEXITED(status) and os.WEXITSTATUS(status) == 143,
              f"status: {status}")
        check("SIGTERM still saves history",
              "sigterm-history-marker" in saved, f"history: {saved!r}")
    finally:
        s.close()

    # -- E: syntax highlighting -------------------------------------------
    s = Session(work, fresh_dir(base, "home-highlight"))
    try:
        s.send(b'echo "hi" $HOME | cat ./a.txt # note')
        raw = s.last_raw
        check("highlighting: builtin, string, variable, operator, path, comment",
              b"\x1b[1;32mecho" in raw and b'\x1b[33m"hi"' in raw
              and b"\x1b[34m$HOME" in raw and b"\x1b[36m|" in raw
              and b"\x1b[4m./a.txt" in raw and b"\x1b[2m# note" in raw,
              f"raw: {raw!r}")
        s.send(b"\x03")
        s.send(b"gti")
        check("highlighting: unknown command is error-coloured underlined",
              b"\x1b[31;4mgti" in s.last_raw, f"raw: {s.last_raw!r}")
        s.send(b"\x03")
        chunk = s.send(b"zzfak\t")
        check("highlighting: completing to a real command flips the colour",
              "zzfake" in chunk and b"\x1b[32mzzfake" in s.last_raw,
              f"chunk: {chunk!r} raw: {s.last_raw!r}")
        s.send(b"\x03")
    finally:
        s.close()
    cfg_nohl = fresh_dir(base, "pty-cfg-nohighlight")
    write_file(os.path.join(cfg_nohl, "startup.crush"), "# mine\n")
    write_file(os.path.join(cfg_nohl, "config.json"),
               '{ "editor": { "syntax_highlighting": false } }\n')
    s = Session(work, fresh_dir(base, "home-nohighlight"), cfg_env(cfg_nohl))
    try:
        s.send(b"echo hi")
        check("syntax_highlighting:false leaves the line plain",
              b"\x1b[1;32mecho" not in s.last_raw, f"raw: {s.last_raw!r}")
        s.send(b"\x03")
    finally:
        s.close()
    s = Session(work, fresh_dir(base, "home-nocolor-hl"), {"NO_COLOR": "1"})
    try:
        s.send(b"echo hi")
        check("NO_COLOR: no highlighting escapes in the edited line",
              b"\x1b[1;32m" not in s.last_raw
              and b"\x1b[31;4m" not in s.last_raw,
              f"raw: {s.last_raw!r}")
        s.send(b"\x03")
    finally:
        s.close()

    # -- E: completion menu with descriptions ------------------------------
    s = Session(work, fresh_dir(base, "home-menu"))
    try:
        chunk = s.send(b"crush \t")
        check("menu: crush subcommands with descriptions",
              "config" in chunk and "open the configurator" in chunk
              and "doctor" in chunk
              and "check configuration health" in chunk
              and "reload" in chunk,
              f"chunk: {chunk!r}")
        chunk = s.send(b"\x1b[B")  # Down to doctor
        check("menu: Down moves the selection",
              "> doctor" in chunk, f"chunk: {chunk!r}")
        chunk = s.send(b"\r")  # Enter inserts, does not run
        check("menu: Enter inserts without running",
              "crush doctor" in chunk and "doctor: ok" not in chunk,
              f"chunk: {chunk!r}")
        chunk = s.send(b"\r")
        check("menu: inserted line then runs on Enter",
              "doctor: ok" in chunk, f"chunk: {chunk!r}")
    finally:
        s.close()
    gitfix = os.path.join(work, "gitfix")
    s = Session(gitfix, fresh_dir(base, "home-gitmenu"))
    try:
        check("prompt shows the git branch in a repository",
              "(main)" in s.initial, f"initial: {s.initial!r}")
        chunk = s.send(b"git ch\t")
        check("git completion inserts the common prefix first",
              "git che" in chunk, f"chunk: {chunk!r}")
        chunk = s.send(b"\t")
        check("menu: git subcommands with descriptions",
              "checkout" in chunk
              and "switch branch or restore files" in chunk
              and "cherry-pick" in chunk,
              f"chunk: {chunk!r}")
        chunk = s.send(b"\x1b")  # Esc cancels, line untouched
        check("menu: Esc leaves the line unchanged",
              chunk.rstrip().endswith("git che"), f"chunk: {chunk!r}")
        s.send(b"\x03")
        chunk = s.send(b"git checkout \t")
        check("menu: git checkout lists branch names",
              "feature-x" in chunk and "fix-y" in chunk
              and "main" in chunk and "branch" in chunk,
              f"chunk: {chunk!r}")
        chunk = s.send(b"f")  # typing filters the menu
        check("menu: typing filters candidates",
              "feature-x" in chunk and "\n  main" not in chunk,
              f"chunk: {chunk!r}")
        chunk = s.send(b"\r")
        check("menu: branch Enter inserts without running git",
              "git checkout feature-x" in chunk, f"chunk: {chunk!r}")
        s.send(b"\x03")
    finally:
        s.close()

    # -- E: Ctrl-R, Up-prefix search, history <text> ------------------------
    s = Session(work, fresh_dir(base, "home-ctrlr"))
    try:
        for cmd in (b"echo alpha-one\r", b"echo alpha-two\r",
                    b"echo beta-three\r"):
            s.send(cmd)
        s.send(b"echo alpha")
        chunk = s.send(b"\x1b[A")
        check("Up with typed text recalls the newest prefix match",
              "echo alpha-two" in chunk, f"chunk: {chunk!r}")
        chunk = s.send(b"\x1b[A")
        check("Up again walks to the older prefix match",
              "echo alpha-one" in chunk, f"chunk: {chunk!r}")
        chunk = s.send(b"\x1b[B")
        check("Down walks back through prefix matches",
              "echo alpha-two" in chunk, f"chunk: {chunk!r}")
        s.send(b"\x1b[B")
        chunk = s.send(b"\x03")
        check("Down past the newest restores the typed text",
              "echo alpha^C" in chunk, f"chunk: {chunk!r}")
        chunk = s.send(b"\x12alpha")  # Ctrl-R + query
        check("Ctrl-R shows the reverse search match",
              "(reverse-i-search)`alpha': echo alpha-two" in chunk,
              f"chunk: {chunk!r}")
        chunk = s.send(b"\x12")  # Ctrl-R again: older match
        check("Ctrl-R again cycles to the older match",
              "echo alpha-one" in chunk, f"chunk: {chunk!r}")
        chunk = s.send(b"\x1b")  # Esc accepts into the line, unexecuted
        check("Ctrl-R Esc accepts into the line without running",
              "echo alpha-one" in chunk and "\nalpha-one\n" not in chunk,
              f"chunk: {chunk!r}")
        s.send(b"\x03")
        s.send(b"echo original-line")
        s.send(b"\x12beta")
        chunk = s.send(b"\x07")  # Ctrl-G cancels, restores the original
        check("Ctrl-R Ctrl-G restores the original line",
              "echo original-line" in chunk, f"chunk: {chunk!r}")
        s.send(b"\x03")
        chunk = s.send(b"history alpha\r")
        check("history <text> lists only matching entries",
              "echo alpha-one" in chunk and "echo alpha-two" in chunk
              and "beta-three" not in chunk,
              f"chunk: {chunk!r}")
    finally:
        s.close()

    # -- abbreviations, kill ring, Alt-. ------------------------------------
    s = Session(work, fresh_dir(base, "home-abbr"))
    try:
        s.send(b"abbr gs 'echo abbr-expanded'\r")
        chunk = s.send(b"gs ")
        check("abbr expands visibly on Space",
              "echo abbr-expanded" in chunk, f"chunk: {chunk!r}")
        chunk = s.send(b"\r")
        check("expanded abbr runs", "\nabbr-expanded\n" in chunk,
              f"chunk: {chunk!r}")
        chunk = s.send(b"history\r")
        check("history contains the abbr expansion, not the abbr",
              "echo abbr-expanded" in chunk, f"chunk: {chunk!r}")
        s.send(b"echo killme-xyz")
        s.send(b"\x15")  # Ctrl-U kills the line
        chunk = s.send(b"\x19")  # Ctrl-Y yanks it back
        check("Ctrl-U/Ctrl-Y kill ring restores the line",
              "echo killme-xyz" in chunk, f"chunk: {chunk!r}")
        chunk = s.send(b"\r")
        check("yanked line runs", "\nkillme-xyz\n" in chunk,
              f"chunk: {chunk!r}")
        s.send(b"mkdir zzaltfoo\r")
        chunk = s.send(b"cd \x1b.")  # Alt-. : last argument
        check("Alt-. inserts the previous command's last argument",
              "cd zzaltfoo" in chunk, f"chunk: {chunk!r}")
        s.send(b"\r")
        chunk = s.send(b"pwd; cd ..; rmdir zzaltfoo\r")
        check("Alt-. cd lands in the directory",
              os.path.join(work, "zzaltfoo") in chunk, f"chunk: {chunk!r}")
    finally:
        s.close()

    # -- A: ls on a tty, candidate colours, plain pipe -----------------------
    # CRUSH_NERD_FONT=1: auto icons resolve to nerd only when a
    # Nerd Font is present; force the answer for determinism.
    s = Session(work, fresh_dir(base, "home-ls"),
                {"LC_ALL": "C.UTF-8", "CRUSH_NERD_FONT": "1"})
    try:
        chunk = s.send(b"cd lsfix; ls\r")
        check("ls on a tty: nerd icons and colours by type",
              "\uf07b appledir/" in chunk and "\uf1c6 arc.zip" in chunk
              and b"\x1b[1;34m" in s.last_raw
              and b"\x1b[31m" in s.last_raw,
              f"chunk: {chunk!r} raw: {s.last_raw!r}")
        chunk = s.send(b"ls | cat\r")
        check("ls into a pipe from a tty is plain names",
              "a.txt\nappledir\narc.zip\n" in chunk, f"chunk: {chunk!r}")
        s.send(b"cd ..\r")
        chunk = s.send(b"cat \t")
        check("candidate menu uses ls icons/colours for directories",
              "appledir/" in chunk and "directory" in chunk
              and b"\x1b[1;34m" in s.last_raw,
              f"chunk: {chunk!r} raw: {s.last_raw!r}")
        s.send(b"\x1b")
        s.send(b"\x03")
    finally:
        s.close()
    s = Session(work, fresh_dir(base, "home-ls-nocolor"),
                {"LC_ALL": "C.UTF-8", "NO_COLOR": "1"})
    try:
        chunk = s.send(b"cd lsfix; ls\r")
        check("NO_COLOR: ls on a tty has icons but no colour",
              "appledir/" in chunk and b"\x1b[1;34m" not in s.last_raw,
              f"chunk: {chunk!r} raw: {s.last_raw!r}")
    finally:
        s.close()

    # -- F: OSC terminal integration, TERM=dumb ------------------------------
    s = Session(work, fresh_dir(base, "home-osc"))
    try:
        check("OSC 7 and OSC 133;A precede the prompt",
              b"\x1b]7;file://" in s.initial_raw
              and b"\x1b]133;A\x07" in s.initial_raw
              and b"\x1b]133;B\x07" in s.initial_raw,
              f"initial raw: {s.initial_raw!r}")
        s.send(b"false\r")
        raw = s.last_raw
        check("OSC 133;C then D;<status> bracket the command",
              b"\x1b]133;C\x07" in raw and b"\x1b]133;D;1\x07" in raw
              and raw.index(b"\x1b]133;C") < raw.index(b"\x1b]133;D;1"),
              f"raw: {raw!r}")
    finally:
        s.close()
    s = Session(work, fresh_dir(base, "home-noosc"),
                {"CRUSH_TERMINAL_INTEGRATION": "0"})
    try:
        check("terminal integration off emits no OSC sequences",
              b"\x1b]7;" not in s.initial_raw
              and b"133;" not in s.initial_raw,
              f"initial raw: {s.initial_raw!r}")
        s.send(b"false\r")
        check("terminal integration off: no OSC around commands either",
              b"133;" not in s.last_raw, f"raw: {s.last_raw!r}")
    finally:
        s.close()
    s = Session(work, fresh_dir(base, "home-dumb"), {"TERM": "dumb"})
    try:
        check("TERM=dumb: prompt has no colour or OSC",
              b"\x1b[3" not in s.initial_raw
              and b"133;" not in s.initial_raw,
              f"initial raw: {s.initial_raw!r}")
        chunk = s.send(b"echo dumb-ok\r")
        check("TERM=dumb: shell still runs commands",
              "\ndumb-ok\n" in chunk, f"chunk: {chunk!r}")
        chunk = s.send(b"cd lsfix; ls\r")
        check("TERM=dumb: ls degrades without colour",
              "appledir" in chunk and b"\x1b[1;34m" not in s.last_raw,
              f"chunk: {chunk!r} raw: {s.last_raw!r}")
    finally:
        s.close()

    # -- F: distro identity, greeting, venv, icon fallbacks ------------------
    cfg_distro = fresh_dir(base, "pty-cfg-distro")
    write_file(os.path.join(cfg_distro, "startup.crush"), "# mine\n")
    write_file(os.path.join(cfg_distro, "config.json"), json.dumps({
        "greeting": {"enabled": True},
        "prompt": {"format": "{distro} {cwd} {status}", "distro": "arch"},
        "listing": {"icons": "unicode"}}))
    s = Session(work, fresh_dir(base, "home-distro"), cfg_env(cfg_distro))
    try:
        check("greeting appears once at interactive startup",
              "🦀 crush" in s.initial and "crush config" in s.initial,
              f"initial: {s.initial!r}")
        check("explicit distro with unicode icons shows its badge",
              "[A]" in s.initial
              and b"38;2;23;147;209" in s.initial_raw,
              f"initial: {s.initial!r} raw: {s.initial_raw!r}")
    finally:
        s.close()
    write_file(os.path.join(cfg_distro, "config.json"), json.dumps({
        "prompt": {"format": "{distro} {cwd} {status}", "distro": "arch"},
        "listing": {"icons": "nerd"}}))
    s = Session(work, fresh_dir(base, "home-distro"), cfg_env(cfg_distro))
    try:
        check("distro with nerd icons shows the logo glyph in brand colour",
              "\uf303" in s.initial
              and b"38;2;23;147;209" in s.initial_raw
              and "🦀 crush" not in s.initial,
              f"initial: {s.initial!r} raw: {s.initial_raw!r}")
    finally:
        s.close()
    write_file(os.path.join(cfg_distro, "config.json"), json.dumps({
        "prompt": {"format": "{distro} {cwd} {status}", "distro": "crab"},
        "listing": {"icons": "none"}}))
    s = Session(work, fresh_dir(base, "home-distro"), cfg_env(cfg_distro))
    try:
        check("distro crab shows the crab even with icons none",
              "🦀" in s.initial and "\uf303" not in s.initial,
              f"initial: {s.initial!r}")
        chunk = s.send(b"cd lsfix; ls\r")
        check("icons none: ls has no icon glyphs",
              "appledir/" in chunk and "\uf07b" not in chunk
              and "▸" not in chunk,
              f"chunk: {chunk!r}")
    finally:
        s.close()
    os_release = os.path.join(base, "os-release-pop")
    write_file(os_release, "ID=pop\nID_LIKE=ubuntu\n")
    write_file(os.path.join(cfg_distro, "config.json"), json.dumps({
        "prompt": {"format": "{distro} {distro_name} {venv} {cwd} {status}"},
        "listing": {"icons": "nerd"}}))
    s = Session(work, fresh_dir(base, "home-distro"),
                cfg_env(cfg_distro, {"CRUSH_OS_RELEASE": os_release,
                                     "VIRTUAL_ENV": "/x/myenv"}))
    try:
        check("os-release detection: Pop!_OS glyph, name and venv segment",
              "\uf32a" in s.initial and "Pop!_OS" in s.initial
              and "(myenv)" in s.initial,
              f"initial: {s.initial!r}")
    finally:
        s.close()

    # -- D: configurator opens on the catalogue, search filters ------------
    cfg_cycle = os.path.join(base, "pty-cfg-cycle")
    cycle_env = cfg_env(cfg_cycle)
    s = Session(work, fresh_dir(base, "home-config"), cycle_env,
                argv=[CRUSH_BIN, "config"])
    try:
        check("configurator opens catalogue-first with group headers",
              all(name in s.initial for name in
                  ("Identity presets", "My distro", "Arch rice",
                   "Themes", "Theme: default", "[applied]",
                   "Preview", "Desktop/", "Enter apply+save")),
              f"initial: {s.initial!r}")
        s.send(b"/dracul")
        chunk = s.send(b"a")  # final search frame only
        check("configurator / search filters to dracula entries",
              "Search: /dracula" in chunk and "Dracula lab" in chunk
              and "Theme: dracula" in chunk and "Nord cabin" not in chunk,
              f"chunk: {chunk!r}")
        chunk = s.send(b"\x1b[B")  # Down to Theme: dracula
        chunk = s.send(b"\r")  # Enter applies and saves in one step
        check("configurator applies a theme and saves it",
              "dracula applied and saved" in chunk, f"chunk: {chunk!r}")
        s.send(b"q")
        s._drain()
    finally:
        s.close()
    saved = read_json(os.path.join(cfg_cycle, "config.json"))
    check("applied theme is written to config.json",
          saved.get("theme") == "dracula"
          and saved.get("colors", {}).get("cwd") == "#bd93f9",
          f"saved: {saved!r}")
    # Restart: the prompt must already carry the dracula cwd colour
    # (#bd93f9 as a truecolor escape).
    s = Session(work, fresh_dir(base, "home-config"), cycle_env)
    try:
        check("restarted crush opens with the applied theme",
              b"38;2;189;147;249" in s.initial_raw,
              f"initial raw: {s.initial_raw!r}")
    finally:
        s.close()

    # Fine-tune one colour in the Prompt section and save with s.
    s = Session(work, fresh_dir(base, "home-config"), cycle_env,
                argv=[CRUSH_BIN, "config"])
    try:
        s.send(b"2")              # Prompt section
        s.send(b"j" * 7)         # format..duration, header skipped, cwd
        s.send(b"\x1b[C")         # Right cycles the colour in place
        chunk = s.send(b"s")      # save fine-tuning
        check("configurator fine-tuning saves with s",
              "Saved to" in chunk, f"chunk: {chunk!r}")
        s.send(b"q")
        s._drain()
    finally:
        s.close()
    saved = read_json(os.path.join(cfg_cycle, "config.json"))
    check("configurator colour fine-tuning is written",
          saved.get("theme") == "dracula"
          and saved.get("colors", {}).get("cwd") not in (None, "#bd93f9"),
          f"saved: {saved!r}")

    # Remove the theme. Fine-tuning changed a colour, so re-apply
    # dracula whole first (search + Enter), then r removes it.
    s = Session(work, fresh_dir(base, "home-config"), cycle_env,
                argv=[CRUSH_BIN, "config"])
    try:
        s.send(b"/dracul")
        s.send(b"a")
        s.send(b"\x1b[B")
        s.send(b"\r")
        chunk = s.send(b"r")
        check("configurator removes the theme back to the default",
              "removed" in chunk and "back to the default" in chunk,
              f"chunk: {chunk!r}")
        s.send(b"q")
        s._drain()
    finally:
        s.close()
    saved = read_json(os.path.join(cfg_cycle, "config.json"))
    check("removed theme is written back as the default",
          saved.get("theme") == "default"
          and saved.get("colors", {}).get("cwd") == "cyan",
          f"saved: {saved!r}")
    s = Session(work, fresh_dir(base, "home-config"), cycle_env)
    try:
        check("restarted crush is back to the default prompt",
              b"38;2;189;147;249" not in s.initial_raw
              and b"36m" in s.initial_raw,
              f"initial raw: {s.initial_raw!r}")
    finally:
        s.close()

    # -- D: identity preset apply -> restart -> remove -> restart ------------
    cfg_identity = os.path.join(base, "pty-cfg-identity")
    identity_env = cfg_env(cfg_identity)
    s = Session(work, fresh_dir(base, "home-identity"), identity_env,
                argv=[CRUSH_BIN, "config"])
    try:
        s.send(b"j")              # My distro -> Arch rice
        chunk = s.send(b"\r")
        check("configurator applies an identity preset in one Enter",
              "Arch rice applied and saved" in chunk, f"chunk: {chunk!r}")
        s.send(b"q")
        s._drain()
    finally:
        s.close()
    saved = read_json(os.path.join(cfg_identity, "config.json"))
    check("identity preset writes symbol, distro and icons together",
          saved.get("prompt", {}).get("symbol") == "\uf303"
          and saved.get("prompt", {}).get("distro") == "arch"
          and saved.get("listing", {}).get("icons") == "nerd",
          f"saved: {saved!r}")
    s = Session(work, fresh_dir(base, "home-identity"), identity_env)
    try:
        check("restarted crush shows the Arch identity",
              "\uf303" in s.initial, f"initial: {s.initial!r}")
    finally:
        s.close()
    s = Session(work, fresh_dir(base, "home-identity"), identity_env,
                argv=[CRUSH_BIN, "config"])
    try:
        s.send(b"g")              # first catalogue row (My distro)
        s.send(b"j")              # Arch rice
        chunk = s.send(b"r")
        check("configurator removes an identity preset",
              "Arch rice" in chunk and "[available]" in chunk,
              f"chunk: {chunk!r}")
        s.send(b"q")
        s._drain()
    finally:
        s.close()
    saved = read_json(os.path.join(cfg_identity, "config.json"))
    check("removed identity preset restores symbol/distro/icons defaults",
          saved.get("prompt", {}).get("symbol") == "❯"
          and saved.get("prompt", {}).get("distro") == "auto"
          and saved.get("listing", {}).get("icons") == "auto",
          f"saved: {saved!r}")

    # -- CRUSH_NO_CONFIG=0 means config enabled, greeting included --------
    cfg_nc0 = fresh_dir(base, "pty-cfg-nc0")
    write_file(os.path.join(cfg_nc0, "startup.crush"), "# mine\n")
    write_file(os.path.join(cfg_nc0, "config.json"), json.dumps({
        "greeting": {"enabled": True},
        "terminal": {"integration": True}}))
    s = Session(work, fresh_dir(base, "home-nc0"),
                cfg_env(cfg_nc0, {"CRUSH_NO_CONFIG": "0"}))
    try:
        check("CRUSH_NO_CONFIG=0 still loads config (greeting shows)",
              "🦀 crush" in s.initial, f"initial: {s.initial!r}")
    finally:
        s.close()

    # -- SIGTERM mid-edit never runs the typed line -------------------------
    s = Session(work, fresh_dir(base, "home-sigterm"))
    try:
        s.send(b"echo sigterm-should-not-run")
        os.kill(s.pid, signal.SIGTERM)
        chunk = s._drain()
        check("SIGTERM mid-edit does not execute the typed line",
              "\nsigterm-should-not-run" not in chunk
              and not s.alive(),
              f"chunk: {chunk!r} alive: {s.alive()}")
    finally:
        s.close()

    # -- D: extra install/remove keeps user startup content ------------------
    cfg_extra = fresh_dir(base, "pty-cfg-extra")
    write_file(os.path.join(cfg_extra, "startup.crush"),
               "# my own line\nalias mine='echo mine'\n")
    s = Session(work, fresh_dir(base, "home-extra"), cfg_env(cfg_extra),
                argv=[CRUSH_BIN, "config"])
    try:
        s.send(b"5")              # Shortcuts section
        s.send(b"j")              # Extra: git shortcuts
        chunk = s.send(b"\r")
        check("configurator installs an extra into startup.crush",
              "installed in startup.crush" in chunk, f"chunk: {chunk!r}")
        startup = read_file(os.path.join(cfg_extra, "startup.crush"))
        check("extra snippet is marker-delimited, user lines intact",
              "crush config: atalhos-git" in startup
              and "alias gs='git status'" in startup
              and "alias mine='echo mine'" in startup,
              f"startup.crush: {startup!r}")
        chunk = s.send(b"r")
        check("configurator removes the extra",
              "removed from startup.crush" in chunk, f"chunk: {chunk!r}")
        startup = read_file(os.path.join(cfg_extra, "startup.crush"))
        check("removed extra leaves user content intact",
              "alias gs=" not in startup
              and "alias mine='echo mine'" in startup,
              f"startup.crush: {startup!r}")
        s.send(b"q")
        s._drain()
    finally:
        s.close()

    # -- D: editor toggle in Behaviour, saved, effective next shell ----------
    cfg_behaviour = fresh_dir(base, "pty-cfg-behaviour")
    write_file(os.path.join(cfg_behaviour, "startup.crush"), "# mine\n")
    behaviour_home = fresh_dir(base, "home-behaviour")
    s = Session(work, behaviour_home, cfg_env(cfg_behaviour))
    try:
        s.send(b"echo behaviour-ghost-target\r")
    finally:
        s.close()
    s = Session(work, behaviour_home, cfg_env(cfg_behaviour),
                argv=[CRUSH_BIN, "config"])
    try:
        chunk = s.send(b"6")      # Behaviour section
        check("configurator Behaviour lists editor toggles",
              "Ghost autosuggestions" in chunk
              and "Syntax highlighting" in chunk
              and "Tab completion" in chunk,
              f"chunk: {chunk!r}")
        chunk = s.send(b" ")      # toggle autosuggestions off
        check("configurator toggles autosuggestions off in the draft",
              "[ ] off (autosuggestions)" in chunk, f"chunk: {chunk!r}")
        s.send(b"s")
        s.send(b"q")
        s._drain()
    finally:
        s.close()
    saved = read_json(os.path.join(cfg_behaviour, "config.json"))
    check("autosuggestions toggle is saved to config.json",
          saved.get("editor", {}).get("autosuggestions") is False,
          f"saved: {saved!r}")
    s = Session(work, behaviour_home, cfg_env(cfg_behaviour))
    try:
        chunk = s.send(b"ech")
        check("new shell has no ghost after the toggle",
              b"90m" not in s.last_raw
              and "behaviour-ghost-target" not in chunk,
              f"chunk: {chunk!r} raw: {s.last_raw!r}")
        s.send(b"\x03")
    finally:
        s.close()

    # -- D/F: Font section: boxes answer and preferred family ----------------
    cfg_font = fresh_dir(base, "pty-cfg-font")
    write_file(os.path.join(cfg_font, "startup.crush"), "# mine\n")
    # Force a host with no Nerd Font, whatever is installed on the
    # machine running the tests. CRUSH_NERD_FONT=0 bypasses the
    # font-directory scan that resolves auto icons, so the boxes
    # answer below is preselected (with a Nerd Font present, "Yes,
    # they look right" is preselected instead and Enter/jj land on
    # different rows). A stub fc-list first on PATH likewise keeps
    # the installed-fonts line -- whose text could otherwise even
    # satisfy the chooser assertion -- host-independent.
    font_bin = fresh_dir(base, "font-bin")
    fc_list = os.path.join(font_bin, "fc-list")
    write_file(fc_list, "#!/bin/sh\necho 'DejaVu Sans Mono'\n")
    os.chmod(fc_list, 0o755)
    font_env = cfg_env(cfg_font, {
        "LC_ALL": "C.UTF-8",
        "CRUSH_NERD_FONT": "0",
        "PATH": font_bin + ":/usr/bin:/bin",
    })
    s = Session(work, fresh_dir(base, "home-font"), font_env,
                argv=[CRUSH_BIN, "config"])
    try:
        chunk = s.send(b"4")      # Font section
        check("Font section shows the glyph self-test and answers",
              "Can you see these symbols" in chunk
              and "Yes, they look right" in chunk
              and "I see boxes" in chunk
              and "crush cannot install" in chunk
              and "Installed Nerd Fonts: none found via fc-list"
              in chunk,
              f"chunk: {chunk!r}")
        # CRUSH_NERD_FONT=0: auto icons resolve to unicode, so the
        # boxes answer is preselected on any host.
        chunk = s.send(b"\r")
        check("answering boxes stores unicode icons",
              "Icons set to unicode and saved" in chunk,
              f"chunk: {chunk!r}")
        s.send(b"jj")             # boxes -> none -> Preferred font family
        chunk = s.send(b"\r")     # font chooser
        check("font chooser lists recommended Nerd Fonts",
              "Choose: preferred font family" in chunk
              and "JetBrainsMono Nerd Font" in chunk
              and "FiraCode Nerd Font" in chunk,
              f"chunk: {chunk!r}")
        s.send(b"j")              # wrap to JetBrainsMono
        s.send(b"\r")             # confirm into the draft
        chunk = s.send(b"s")
        check("preferred font family saves",
              "Saved to" in chunk, f"chunk: {chunk!r}")
        s.send(b"q")
        s._drain()
    finally:
        s.close()
    saved = read_json(os.path.join(cfg_font, "config.json"))
    check("font answers are written (icons unicode, font_family)",
          saved.get("listing", {}).get("icons") == "unicode"
          and saved.get("font", {}).get("font_family")
          == "JetBrainsMono Nerd Font",
          f"saved: {saved!r}")
    s = Session(work, fresh_dir(base, "home-font"), font_env)
    try:
        chunk = s.send(b"cd lsfix; ls\r")
        check("unicode icons from the Font answer drive ls",
              "▸ appledir/" in chunk and "\uf07b" not in chunk,
              f"chunk: {chunk!r}")
    finally:
        s.close()

    # -- C: crush config inside crush, immediate effect -----------------------
    cfg_inside = fresh_dir(base, "pty-cfg-inside")
    write_file(os.path.join(cfg_inside, "startup.crush"), "# mine\n")
    s = Session(work, fresh_dir(base, "home-inside"), cfg_env(cfg_inside))
    try:
        chunk = s.send(b"crush config\r")
        check("crush config inside crush opens the catalogue",
              "Identity presets" in chunk and "Theme: default" in chunk,
              f"chunk: {chunk!r}")
        s.send(b"/dracul")
        s.send(b"a")
        s.send(b"\x1b[B")         # Theme: dracula
        chunk = s.send(b"\r")
        check("inside crush, applying reports it is already live",
              "already live in this shell" in chunk, f"chunk: {chunk!r}")
        s.send(b"q")              # back to the shell, no restart
        check("prompt immediately reflects the saved theme",
              b"38;2;189;147;249" in s.last_raw,
              f"raw: {s.last_raw!r}")
        chunk = s.send(b"echo after-config\r")
        check("shell keeps working after in-process configurator",
              "\nafter-config\n" in chunk, f"chunk: {chunk!r}")
        s.send(b"crush config\r")
        s.send(b"5")
        s.send(b"j")
        chunk = s.send(b"\r")     # install git shortcuts extra
        check("inside crush, extra install reports aliases live",
              "aliases are live" in chunk,
              f"chunk: {chunk!r}")
        s.send(b"q")
        chunk = s.send(b"alias gs\r")
        check("installed extra alias runs without restart",
              "gs='git status'" in chunk, f"chunk: {chunk!r}")
        # Removing the extra inside crush undoes the live alias.
        s.send(b"crush config\r")
        s.send(b"5")
        s.send(b"j")
        chunk = s.send(b"r")
        check("inside crush, extra removal reports aliases gone",
              "removed from startup.crush" in chunk
              and "aliases are gone" in chunk,
              f"chunk: {chunk!r}")
        s.send(b"q")
        chunk = s.send(b"alias gs; echo alias-rc=$?\r")
        check("removed extra alias is gone from the live shell",
              "alias-rc=1" in chunk and "git status" not in chunk,
              f"chunk: {chunk!r}")
        # Reinstall, redefine by hand, remove: the user's own
        # definition must survive the removal.
        s.send(b"crush config\r")
        s.send(b"5")
        s.send(b"j")
        s.send(b"\r")
        s.send(b"q")
        s.send(b"alias gs='echo my-gs'\r")
        s.send(b"crush config\r")
        s.send(b"5")
        s.send(b"j")
        s.send(b"r")
        s.send(b"q")
        chunk = s.send(b"alias gs\r")
        check("user-redefined alias survives extra removal",
              "gs='echo my-gs'" in chunk, f"chunk: {chunk!r}")
    finally:
        s.close()

    # -- D: narrow terminal, NO_COLOR and TERM=dumb configurator --------------
    s = Session(work, fresh_dir(base, "home-narrow"),
                cfg_env(fresh_dir(base, "pty-cfg-narrow")),
                argv=[CRUSH_BIN, "config"], cols=50, rows=24)
    try:
        check("50-column configurator is usable with footer keys",
              "Look" in s.initial and "q quit" in s.initial,
              f"initial: {s.initial!r}")
        chunk = s.send(b"j")
        check("50-column configurator still navigates",
              "Arch rice" in chunk, f"chunk: {chunk!r}")
        s.send(b"q")
        s._drain()
        check("50-column configurator quits cleanly", not s.alive(),
              "still running")
    finally:
        s.close()
    s = Session(work, fresh_dir(base, "home-nocolor-cfg"),
                cfg_env(fresh_dir(base, "pty-cfg-nocolor"),
                        {"NO_COLOR": "1"}),
                argv=[CRUSH_BIN, "config"])
    try:
        check("NO_COLOR configurator keeps every label, drops hue",
              "Identity presets" in s.initial
              and "My distro" in s.initial
              and b"\x1b[36m" not in s.initial_raw
              and b"\x1b[35m" not in s.initial_raw,
              f"initial: {s.initial!r} raw: {s.initial_raw!r}")
        s.send(b"q")
        s._drain()
    finally:
        s.close()
    s = Session(work, fresh_dir(base, "home-dumb-cfg"),
                cfg_env(fresh_dir(base, "pty-cfg-dumb"), {"TERM": "dumb"}),
                argv=[CRUSH_BIN, "config"])
    try:
        check("TERM=dumb configurator prints the summary and exits",
              "theme:" in s.initial and not s.alive(),
              f"initial: {s.initial!r} alive: {s.alive()}")
    finally:
        s.close()

    # -- the shipped examples load and run interactively ---------------------
    cfg_examples = os.path.join(base, "pty-cfg-examples")
    os.makedirs(cfg_examples, exist_ok=True)
    for name in ("config.json", "startup.crush"):
        shutil.copy(os.path.join(ROOT, "examples", name),
                    os.path.join(cfg_examples, name))
    with open(os.path.join(cfg_examples, "config.json")) as fh:
        example_json = json.load(fh)  # must be valid JSON
    check("examples/config.json is valid JSON",
          example_json.get("theme") == "default",
          f"example: {example_json!r}")
    s = Session(work, fresh_dir(base, "home-examples"),
                cfg_env(cfg_examples))
    try:
        chunk = s.send(b"echo EDITOR=$EDITOR\r")
        check("examples/startup.crush runs at interactive startup",
              "EDITOR=nvim" in chunk, f"chunk: {chunk!r}")
        chunk = s.send(b"alias ll; alias gs\r")
        check("examples/startup.crush aliases are live",
              "ls -la" in chunk and "git status" in chunk,
              f"chunk: {chunk!r}")
        check("examples ship startup.crush, no legacy migration needed",
              os.path.isfile(os.path.join(cfg_examples, "startup.crush"))
              and not os.path.exists(
                  os.path.join(cfg_examples, "config.crush")),
              f"cfg contents: {os.listdir(cfg_examples)}")
    finally:
        s.close()

    # -- configurator: nested unknown keys survive a save -------------------
    cfg = os.path.join(base, "pty-cfg-nested")
    os.makedirs(cfg, exist_ok=True)
    with open(os.path.join(cfg, "config.json"), "w") as fh:
        json.dump({"theme": "nord", "custom_top": {"a": 1},
                   "prompt": {"my_prompt_key": "keepme"},
                   "colors": {"my_color": "#123456"},
                   "history": {"my_hist": True},
                   "jobs": {"my_job": "x"},
                   "completion": {"my_comp": 7}}, fh)
    s = Session(work, home,
                cfg_env(cfg),
                argv=[CRUSH_BIN, "config"])
    try:
        s.send(b"s")   # save
        s.send(b"q")   # quit (nothing unsaved)
        s._drain()
        with open(os.path.join(cfg, "config.json")) as fh:
            saved_cfg = json.load(fh)
        check("configurator preserves unknown nested keys",
              saved_cfg.get("custom_top") == {"a": 1} and
              saved_cfg["prompt"].get("my_prompt_key") == "keepme" and
              saved_cfg["colors"].get("my_color") == "#123456" and
              saved_cfg["history"].get("my_hist") is True and
              saved_cfg["jobs"].get("my_job") == "x" and
              saved_cfg["completion"].get("my_comp") == 7,
              f"saved: {saved_cfg!r}")
    finally:
        s.close()

    # -- configurator: a failed save in the confirm dialog stays open -------
    blocker = os.path.join(base, "pty-blocker")
    with open(blocker, "w") as fh:
        fh.write("not a directory\n")
    bad_cfg = os.path.join(blocker, "sub")
    s = Session(work, home,
                cfg_env(bad_cfg),
                argv=[CRUSH_BIN, "config"])
    try:
        s.send(b"\x1b[C")  # Right: cycle theme -> unsaved changes
        s.send(b"q")        # confirm dialog
        chunk = s.send(b"s")  # save fails: must stay in the UI
        check("configurator stays open when saving fails",
              s.alive() and "Could not save" in chunk,
              f"alive={s.alive()} chunk: {chunk!r}")
        s.send(b"q")        # confirm again
        s.send(b"q")        # discard and quit
        s._drain()
        check("configurator quits after discarding",
              not s.alive(), "still running")
    finally:
        s.close()

    # -- configurator: stdin EOF exits instead of spinning ------------------
    master, slave = pty.openpty()
    proc = subprocess.Popen(
        [CRUSH_BIN, "config"], stdin=slave, stdout=slave, stderr=slave,
        cwd=work,
        env={"HOME": home, "PATH": "/usr/bin:/bin", "TERM": "xterm",
             "CRUSH_CONFIG_DIR": cfg})
    os.close(slave)
    time.sleep(0.5)
    os.close(master)  # terminal goes away
    try:
        rc = proc.wait(timeout=5)
        check("configurator exits when the terminal goes away", True,
              f"rc={rc}")
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait()
        check("configurator exits when the terminal goes away", False,
              "still running after EOF")


if __name__ == "__main__":
    sys.exit(main())
