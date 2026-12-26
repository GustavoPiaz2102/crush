#!/bin/sh
# crush test suite: exit codes, stdout/stderr and file effects.
#
#   sh tests/run_tests.sh            (or: make test)
#   CRUSH_BIN=/path/to/crush sh tests/run_tests.sh
#
# Deterministic by construction: a fresh temporary HOME and working
# directory, CRUSH_NO_CONFIG unless a case opts into a temporary
# CRUSH_CONFIG_DIR, LC_ALL=C, no network, no wall-clock assertions
# (the one timeout case only checks the resulting status). The PTY
# autocomplete tests in tests/pty_tests.py run at the end.
# Set CRUSH_TEST_KEEP=1 to keep the temporary directory for debugging.

set -u

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ROOT_DIR=$(dirname -- "$SCRIPT_DIR")
CRUSH_BIN=${CRUSH_BIN:-"$ROOT_DIR/crush"}

if [ ! -x "$CRUSH_BIN" ]; then
    echo "run_tests: crush binary not found or not executable: $CRUSH_BIN" >&2
    echo "run_tests: build it first with 'make'" >&2
    exit 1
fi

TMP=$(mktemp -d /tmp/crush-tests.XXXXXX) || exit 1
WORK="$TMP/work"
FAKE_HOME="$TMP/home"
mkdir -p "$WORK/sub" "$WORK/appledir" "$WORK/bin" "$FAKE_HOME" "$TMP/cfg"

cleanup() {
    if [ "${CRUSH_TEST_KEEP:-0}" = "1" ]; then
        echo "run_tests: keeping temporary directory: $TMP"
    else
        rm -rf "$TMP"
    fi
}
trap cleanup EXIT INT TERM

# Fixtures. a.txt/b.txt/c.log make glob results predictable; apple.txt
# next to appledir/ lets the PTY tests prove `cd` completes dirs only.
printf 'alpha\n' > "$WORK/a.txt"
printf 'beta\n'  > "$WORK/b.txt"
printf 'log\n'   > "$WORK/c.log"
printf 'inner\n' > "$WORK/sub/inner.txt"
printf 'apple\n' > "$WORK/apple.txt"
printf '#!/bin/sh\necho fake-tool-ran\n' > "$WORK/bin/zzfake"
chmod +x "$WORK/bin/zzfake"

# Hermetic environment for every crush invocation below.
HOME="$FAKE_HOME"
PATH="$WORK/bin:/usr/bin:/bin"
LC_ALL=C
TZ=UTC
CRUSH_NO_CONFIG=1
export HOME PATH LC_ALL TZ CRUSH_NO_CONFIG
unset XDG_CONFIG_HOME CRUSH_CONFIG_DIR

PASS=0
FAIL=0
FAILED_NAMES=""

ok() {
    PASS=$((PASS + 1))
    printf 'ok %d - %s\n' $((PASS + FAIL)) "$1"
}

not_ok() {
    FAIL=$((FAIL + 1))
    FAILED_NAMES="$FAILED_NAMES
  - $1"
    printf 'not ok %d - %s\n' $((PASS + FAIL)) "$1"
    if [ $# -gt 1 ]; then
        printf '%s\n' "$2" | sed 's/^/    /'
    fi
}

# Run crush with the given arguments in $WORK; sets RC, OUT, ERR.
# Extra environment for one case: prefix with env assignments via
# run_env, e.g.  run_env CRUSH_CONFIG_DIR="$TMP/cfg" -- -c '...'
run_crush() {
    ( cd "$WORK" && timeout 10 "$CRUSH_BIN" "$@" ) \
        >"$TMP/out" 2>"$TMP/err"
    RC=$?
    OUT=$(cat "$TMP/out")
    ERR=$(cat "$TMP/err")
}

run_env() {
    # Collect VAR=value pairs up to the literal -- separator.
    _pairs=""
    while [ "$1" != "--" ]; do
        _pairs="$_pairs $1"
        shift
    done
    shift
    # shellcheck disable=SC2086 # pairs are simple VAR=value words
    ( cd "$WORK" && timeout 10 env $_pairs "$CRUSH_BIN" "$@" ) \
        >"$TMP/out" 2>"$TMP/err"
    RC=$?
    OUT=$(cat "$TMP/out")
    ERR=$(cat "$TMP/err")
}

# expect_c NAME EXPECTED_RC EXPECTED_STDOUT CODE [ARGS...]
# Runs: crush -c CODE [ARGS...]  (ARGS become $0, $1, ...)
expect_c() {
    _name=$1; _want_rc=$2; _want_out=$3; _code=$4; shift 4
    run_crush -c "$_code" "$@"
    if [ "$RC" -eq "$_want_rc" ] && [ "$OUT" = "$_want_out" ]; then
        ok "$_name"
    else
        not_ok "$_name" "code: $_code
want rc=$_want_rc stdout: [$_want_out]
got  rc=$RC stdout: [$OUT]
stderr: [$ERR]"
    fi
}

# expect_out_contains NAME NEEDLE   (checks OUT/ERR from the last run)
expect_out_contains() {
    case "$OUT" in
        *"$2"*) ok "$1" ;;
        *) not_ok "$1" "stdout [$OUT] does not contain [$2]; stderr [$ERR]" ;;
    esac
}

expect_err_contains() {
    case "$ERR" in
        *"$2"*) ok "$1" ;;
        *) not_ok "$1" "stderr [$ERR] does not contain [$2]; stdout [$OUT]" ;;
    esac
}

expect_rc() {
    if [ "$RC" -eq "$2" ]; then
        ok "$1"
    else
        not_ok "$1" "want rc=$2, got rc=$RC; stdout [$OUT]; stderr [$ERR]"
    fi
}

expect_file() { # NAME PATH EXPECTED_CONTENT
    if [ -f "$2" ] && [ "$(cat "$2")" = "$3" ]; then
        ok "$1"
    else
        not_ok "$1" "file $2: want [$3], got [$(cat "$2" 2>/dev/null)]"
    fi
}

expect_file_contains() { # NAME PATH NEEDLE
    if [ -f "$2" ] && grep -qF "$3" "$2"; then
        ok "$1"
    else
        not_ok "$1" "file $2 does not contain [$3]: [$(cat "$2" 2>/dev/null)]"
    fi
}

expect_not_contains() { # NAME NEEDLE (checks OUT from the last run)
    case "$OUT" in
        *"$2"*) not_ok "$1" "stdout [$OUT] unexpectedly contains [$2]" ;;
        *) ok "$1" ;;
    esac
}

expect_file_absent() { # NAME PATH
    if [ ! -e "$2" ]; then
        ok "$1"
    else
        not_ok "$1" "file $2 should not exist"
    fi
}

expect_file_empty() { # NAME PATH
    if [ -f "$2" ] && [ ! -s "$2" ]; then
        ok "$1"
    else
        not_ok "$1" "file $2 should exist and be empty: [$(cat "$2" 2>/dev/null)]"
    fi
}

echo "# crush test suite ($CRUSH_BIN)"

# ------------------------------------------------------------------ #
echo "# pipes and lists"
# ------------------------------------------------------------------ #
expect_c "pipe through two stages" 0 "OWT ENO" \
    'echo one two | tr a-z A-Z | rev'
expect_c "pipe status is the last stage (false|true)" 0 "0" \
    'false | true; echo $?'
expect_c "pipe status is the last stage (true|false)" 0 "1" \
    'true | false; echo $?'
expect_c "builtin in a pipeline runs in a child" 0 "PIPED" \
    'echo piped | tr a-z A-Z'
expect_c "&& runs on success only (status of the last list)" 1 "yes" \
    'true && echo yes; false && echo no'
expect_c "|| runs on failure only" 0 "fallback" \
    'false || echo fallback; true || echo skip'
expect_c "; always runs the next pipeline" 0 "a
b" 'echo a; echo b'
expect_c "&& / || chain" 0 "recovered" \
    'false && echo no || echo recovered'
expect_c "comment ends the line" 0 "a" \
    'echo a # comment; echo hidden'

# ------------------------------------------------------------------ #
echo "# redirections"
# ------------------------------------------------------------------ #
expect_c "> truncates and writes" 0 "hello" \
    'echo hello > out.txt; cat out.txt'
expect_file "> wrote the file" "$WORK/out.txt" "hello"
expect_c ">> appends" 0 "hello
more" 'echo more >> out.txt; cat out.txt'
expect_c "> truncates again" 0 "fresh" \
    'echo fresh > out.txt; cat out.txt'
expect_c "< reads stdin from a file" 0 "alpha" \
    'cat < a.txt'
expect_c "2> redirects stderr to a file" 0 "rc=2" \
    'ls no_such_file_xyz 2> err.txt; echo rc=$?'
expect_file_contains "2> captured the error" "$WORK/err.txt" "no_such_file_xyz"
expect_c "2>> appends stderr" 0 "done" \
    'ls no_such_file_xyz 2>> err.txt; echo done'
expect_c "> file 2>&1 merges stderr into the file" 0 "rc=2" \
    'ls no_such_file_xyz > both.txt 2>&1; echo rc=$?'
expect_file_contains "2>&1 after > landed in the file" \
    "$WORK/both.txt" "no_such_file_xyz"
run_crush -c 'ls no_such_file_xyz 2>&1 > only.txt; echo rc=$?'
expect_rc "2>&1 before > still reports the status" 0
expect_out_contains "2>&1 before > keeps stderr on the terminal" \
    "no_such_file_xyz"
expect_file_empty "2>&1 before > leaves the file empty" "$WORK/only.txt"
expect_c "redirection target may be quoted" 0 "hi" \
    'echo hi > "spaced name.txt"; cat "spaced name.txt"'
expect_c "missing input file is an error, status 1" 0 "rc=1" \
    'cat < no_such_input_xyz; echo rc=$?'
expect_c "unwritable output path is an error, status 1" 0 "rc=1" \
    'echo hi > /nonexistent_dir_xyz/f; echo rc=$?'
expect_c "builtin with redirection" 0 "from-builtin" \
    'echo from-builtin > builtin.txt; cat builtin.txt'
expect_c "redirection without a command creates the file" 0 "created" \
    '> created.txt; echo created'
expect_file_empty "bare > created an empty file" "$WORK/created.txt"
rm -f "$WORK/out.txt" "$WORK/err.txt" "$WORK/both.txt" "$WORK/only.txt" \
      "$WORK/spaced name.txt" "$WORK/builtin.txt" "$WORK/created.txt"

# ------------------------------------------------------------------ #
echo "# expansion"
# ------------------------------------------------------------------ #
expect_c "\$VAR and \${VAR}" 0 "hello-world world" \
    'X=world; echo hello-$X ${X}'
expect_c "unset variable expands to empty" 0 "unset=[]" \
    'echo unset=[$NOPE_XYZ]'
expect_c "\$? tracks the last status" 0 "status=1
status=0" 'false; echo status=$?; true; echo status=$?'
run_crush -c 'echo $$'
case "$OUT" in
    ''|*[!0-9]*) not_ok "\$\$ is the shell pid" "stdout [$OUT] is not a pid" ;;
    *) ok "\$\$ is the shell pid" ;;
esac
expect_c "~ expands to HOME" 0 "$FAKE_HOME" 'echo ~'
expect_c "~/path expands under HOME" 0 "$FAKE_HOME/sub" 'echo ~/sub'
expect_c "glob expands sorted" 0 "a.txt apple.txt b.txt" 'echo *.txt'
expect_c "glob [ab] class" 0 "a.txt b.txt" 'echo [ab].txt'
expect_c "glob ? wildcard" 0 "c.log" 'echo ?.log'
expect_c "unmatched glob stays literal" 0 "*.zzz" 'echo *.zzz'
expect_c "quoted glob stays literal" 0 "*.txt" 'echo "*.txt"'
expect_c "double quotes keep spaces, allow \$" 0 "a  b world" \
    'X=world; echo "a  b" "$X"'
expect_c "single quotes are literal" 0 '$X *.txt' \
    "echo '\$X *.txt'"
expect_c "backslash escapes the next character" 0 'c d $X' \
    'echo c\ d \$X'
expect_c "empty quotes are an empty argument" 0 " x" 'echo "" x'
expect_c "# inside quotes is not a comment" 0 "#not comment" \
    'echo "#not comment"'
expect_c "no word splitting after expansion" 0 "a b" \
    'X="a b"; echo "$X"'

# ------------------------------------------------------------------ #
echo "# assignments and environment"
# ------------------------------------------------------------------ #
expect_c "standalone assignment persists" 0 "12" 'A=1 B=2; echo $A$B'
expect_c "assignment value never globs" 0 "*.txt" 'VAR=*.txt; echo $VAR'
expect_c "prefix assignment reaches the command only" 0 "FOO=bar
after=[]" 'FOO=bar env | grep ^FOO=; echo after=[$FOO]'
expect_c "export then unset" 0 "FOO=baz
after=[]" 'export FOO=baz; env | grep ^FOO=; unset FOO; echo after=[$FOO]'
expect_c "export of an existing name keeps its value" 0 "kept" \
    'X=kept; export X; env | grep ^X= | cut -d= -f2'
expect_c "env builtin prints the environment" 0 "HOME=$FAKE_HOME" \
    'env | grep ^HOME='

# ------------------------------------------------------------------ #
echo "# builtins"
# ------------------------------------------------------------------ #
expect_c "cd and pwd" 0 "$WORK/sub
$WORK" 'cd sub; pwd; cd ..; pwd'
expect_c "cd - returns to the previous directory" 0 "$WORK/sub
$WORK/sub" 'cd sub; cd ..; cd -; pwd'
expect_c "cd to a missing directory fails" 0 "rc=1" \
    'cd no_such_dir_xyz; echo rc=$?'
expect_c "echo -n suppresses the newline" 0 "no-newlineend" \
    'echo -n no-newline; echo end'
expect_c "true, false and :" 0 "colon=0
true=0
false=1" ':; echo colon=$?; true; echo true=$?; false; echo false=$?'
expect_c "type reports builtins and PATH commands" 0 "echo is a shell builtin" \
    'type echo'
run_crush -c 'type ls'
expect_out_contains "type finds ls on PATH" "ls is "
run_crush -c 'type no_such_cmd_xyz; echo rc=$?'
expect_out_contains "type of an unknown name fails" "rc=1"
run_crush -c 'help'
expect_out_contains "help lists the builtins" "builtins:"
expect_out_contains "help mentions jobs and wait" "wait"
run_crush -c 'crush'
expect_out_contains "crush builtin prints the version" "crush 0.1.0"
expect_c "set trace reports and toggles" 0 "trace off
trace on
trace off" 'set trace; set trace on; set trace; set trace off; set trace'
expect_c "trace builtin toggles too" 0 "trace on
trace off" 'trace on; trace; trace off; trace'
expect_c "exit with a code" 7 "" 'exit 7; echo never'
expect_c "exit without a code keeps the last status" 1 "" 'false; exit'
expect_c "history is empty and harmless non-interactively" 0 "rc=0" \
    'history; echo rc=$?'
printf 'alias hi="echo aliased"\nhi\nalias\nunalias hi\nhi\necho rc=$?\n' \
    > "$TMP/stdin-alias"
( cd "$WORK" && timeout 10 "$CRUSH_BIN" < "$TMP/stdin-alias" ) \
    >"$TMP/out" 2>"$TMP/err"
RC=$?; OUT=$(cat "$TMP/out"); ERR=$(cat "$TMP/err")
if [ "$OUT" = "aliased
alias hi='echo aliased'
rc=127" ]; then
    ok "alias, alias listing and unalias over stdin lines"
else
    not_ok "alias, alias listing and unalias over stdin lines" \
        "stdout [$OUT]; stderr [$ERR]"
fi

# ------------------------------------------------------------------ #
echo "# background jobs, wait, kill, fg, bg"
# ------------------------------------------------------------------ #
run_crush -c 'sleep 0.2 & jobs; wait; echo done=$?; jobs'
expect_out_contains "jobs lists the running job" "Running sleep 0.2"
expect_out_contains "wait with no argument waits for all" "done=0"
run_crush -c 'sleep 0.05 & echo bgpid=$!; wait %1; echo waited=$?'
case "$OUT" in
    *"bgpid="*[0-9]*"waited=0"*) ok "\$! is the background pid, wait %1 status" ;;
    *) not_ok "\$! is the background pid, wait %1 status" "stdout [$OUT]" ;;
esac
# The [1] pid line goes to stdout too, so check for the tail:
run_crush -c 'sleep 5 & kill -TERM %1; wait %1; echo rc=$?'
expect_out_contains "kill -TERM %1, wait reports 128+15" "rc=143"
run_crush -c 'sleep 5 & kill $!; wait %1; echo rc=$?'
expect_out_contains "kill by \$! pid" "rc=143"
run_crush -c 'sleep 0.05 & fg; echo fg_rc=$?'
expect_out_contains "fg waits for the job" "fg_rc=0"
run_crush -c 'sleep 2 & bg %1; echo bg_rc=$?; kill %1; wait %1; echo done'
expect_out_contains "bg on a running job is an error" "bg_rc=1"
expect_c "wait for an unknown job is 127" 0 "rc=127" \
    'wait %9; echo rc=$?'
expect_c "fg with no jobs fails" 0 "rc=1" 'fg; echo rc=$?'
run_crush -c 'kill -l'
expect_out_contains "kill -l lists signal names" "SIGTERM"
expect_c "kill with an unknown signal fails" 0 "rc=1" \
    'kill -99 12345; echo rc=$?'
run_crush -c 'echo one; echo two & wait; echo three'
expect_out_contains "& runs in the background, wait joins" "two"

# ------------------------------------------------------------------ #
echo "# timeout prefix"
# ------------------------------------------------------------------ #
expect_c "timeout lets a fast command finish" 0 "rc=0" \
    'timeout 2 sleep 0.05; echo rc=$?'
expect_c "timeout kills an overrunning command (128+SIGALRM)" 0 "rc=142" \
    'timeout 1 sleep 5; echo rc=$?'

# ------------------------------------------------------------------ #
echo "# trace"
# ------------------------------------------------------------------ #
run_crush --trace -c 'cat a.txt'
expect_rc "--trace runs the command" 0
expect_err_contains "--trace narrates execvp on stderr" '[trace] execvp("cat")'
expect_out_contains "--trace keeps stdout clean" "alpha"
run_crush -c 'set trace on; cat a.txt; set trace off; cat b.txt'
expect_err_contains "set trace on narrates later commands" "[trace] fork()"
case "$ERR" in
    *'execvp("cat")'*'execvp("cat")'*)
        not_ok "set trace off stops the narration" "stderr [$ERR]" ;;
    *) ok "set trace off stops the narration" ;;
esac

# ------------------------------------------------------------------ #
echo "# scripts, -c and stdin"
# ------------------------------------------------------------------ #
cat > "$WORK/script.crush" <<'EOF'
echo script $0 $1 $2 $#
X=fromscript
echo X=$X
EOF
run_crush script.crush alpha beta
if [ "$RC" -eq 0 ] && [ "$OUT" = "script script.crush alpha beta 2
X=fromscript" ]; then
    ok "script file receives \$0 \$1 \$2 \$#"
else
    not_ok "script file receives \$0 \$1 \$2 \$#" \
        "rc=$RC stdout [$OUT] stderr [$ERR]"
fi
expect_c "-c positional parameters" 0 "myname one two 2 one two" \
    'echo $0 $1 $2 $# $@' myname one two
run_crush -c 'source ./script.crush one; echo after-source'
expect_out_contains "source runs the file with its own \$1" \
    "script ./script.crush one  1"
expect_out_contains "source returns to the caller" "after-source"
run_crush -c '. ./script.crush two'
expect_out_contains ". is source" "X=fromscript"
printf 'echo first\nfalse\necho status=$?\nexit 3\necho never\n' \
    > "$TMP/stdin-lines"
( cd "$WORK" && timeout 10 "$CRUSH_BIN" < "$TMP/stdin-lines" ) \
    >"$TMP/out" 2>"$TMP/err"
RC=$?; OUT=$(cat "$TMP/out"); ERR=$(cat "$TMP/err")
if [ "$RC" -eq 3 ] && [ "$OUT" = "first
status=1" ]; then
    ok "stdin mode runs lines, exit code propagates"
else
    not_ok "stdin mode runs lines, exit code propagates" \
        "rc=$RC stdout [$OUT] stderr [$ERR]"
fi
run_crush no_such_script_xyz.crush
expect_rc "missing script file is an error" 1

# ------------------------------------------------------------------ #
echo "# command line interface"
# ------------------------------------------------------------------ #
run_crush --help
expect_rc "--help exits 0" 0
expect_out_contains "--help shows usage" "Usage: crush"
expect_out_contains "--help documents -c" "-c 'command'"
run_crush -h
expect_rc "-h exits 0" 0
run_crush --version
expect_rc "--version exits 0" 0
case "$OUT" in
    "crush "[0-9]*.[0-9]*.[0-9]*) ok "--version prints name and version" ;;
    *) not_ok "--version prints name and version" "stdout [$OUT]" ;;
esac
run_crush -V
expect_rc "-V exits 0" 0
run_crush --bogus
expect_rc "unknown option is a usage error" 1
run_crush -c
expect_rc "-c without a command is a usage error" 1
expect_c "unknown command is 127" 0 "rc=127" \
    'no_such_cmd_xyz; echo rc=$?'
run_crush -c 'no_such_cmd_xyz'
expect_rc "unknown command as the whole -c is 127" 127
expect_err_contains "unknown command message" "command not found"
expect_c "non-executable file is 126" 0 "rc=126" './a.txt; echo rc=$?'

# ------------------------------------------------------------------ #
echo "# syntax errors (status 2)"
# ------------------------------------------------------------------ #
for code in 'echo |' '| echo' 'echo >' 'echo "unterminated' \
            "echo 'unterminated" 'true &&' 'false ||' 'echo hi | | cat'; do
    run_crush -c "$code"
    if [ "$RC" -eq 2 ]; then
        ok "syntax error status 2: $code"
    else
        not_ok "syntax error status 2: $code" \
            "rc=$RC stdout [$OUT] stderr [$ERR]"
    fi
done
run_crush -c 'echo |'
expect_err_contains "syntax error message names the problem" "syntax error"

# ------------------------------------------------------------------ #
echo "# configuration"
# ------------------------------------------------------------------ #
# The shipped example must load silently.
cp "$ROOT_DIR/examples/config.json" "$TMP/cfg/config.json"
run_env CRUSH_NO_CONFIG= CRUSH_CONFIG_DIR="$TMP/cfg" -- -c 'echo config-json-ok'
expect_rc "example config.json loads" 0
expect_out_contains "example config.json: shell still runs" "config-json-ok"
if [ -z "$ERR" ]; then
    ok "example config.json loads silently"
else
    not_ok "example config.json loads silently" "stderr [$ERR]"
fi
# Declarative settings take effect (trace from JSON).
cat > "$TMP/cfg/config.json" <<'EOF'
{ "theme": "nord", "prompt": { "format": "{user} {cwd}", "symbol": ">>" },
  "colors": { "cwd": "red", "user": "bright-green" }, "trace": true }
EOF
run_env CRUSH_NO_CONFIG= CRUSH_CONFIG_DIR="$TMP/cfg" -- -c 'cat a.txt'
expect_err_contains "config.json trace:true enables tracing" "[trace]"
# The non-tty `crush config` summary reflects theme/symbol/colours,
# which exercises the Config struct fields end to end.
run_env CRUSH_NO_CONFIG= CRUSH_CONFIG_DIR="$TMP/cfg" -- config
expect_rc "crush config without a tty reports and exits 1" 1
expect_out_contains "config summary: theme from JSON" "theme: nord"
expect_out_contains "config summary: symbol from JSON" "symbol: >>"
expect_out_contains "config summary: explicit colour wins over theme" \
    "color cwd: red"
expect_out_contains "config summary: user colour from JSON" \
    "color user: bright-green"
expect_out_contains "config summary: theme colour fills the rest" \
    "color git: #b48ead"
# Malformed JSON and unknown themes warn but keep the shell usable.
echo 'not json at all' > "$TMP/cfg/config.json"
run_env CRUSH_NO_CONFIG= CRUSH_CONFIG_DIR="$TMP/cfg" -- -c 'echo after-bad-json'
expect_out_contains "malformed config.json keeps defaults" "after-bad-json"
expect_err_contains "malformed config.json warns" "invalid JSON"
echo '{ "theme": "no_such_theme" }' > "$TMP/cfg/config.json"
run_env CRUSH_NO_CONFIG= CRUSH_CONFIG_DIR="$TMP/cfg" -- -c 'echo after-bad-theme'
expect_out_contains "unknown theme falls back" "after-bad-theme"
expect_err_contains "unknown theme warns" "unknown theme"
# config.crush must NOT run for -c (interactive only; the PTY suite
# proves it does run interactively).
rm -f "$TMP/cfg/config.json"
cat > "$TMP/cfg/config.crush" <<'EOF'
export CRUSH_TEST_FROM_CONFIG=loaded
alias zzfromconfig='echo from-config'
EOF
run_env CRUSH_NO_CONFIG= CRUSH_CONFIG_DIR="$TMP/cfg" -- \
    -c 'echo "value=[$CRUSH_TEST_FROM_CONFIG]"'
expect_out_contains "config.crush does not run for -c" "value=[]"
# CRUSH_NO_CONFIG skips even a present config.json.
echo '{ "trace": true }' > "$TMP/cfg/config.json"
run_env CRUSH_NO_CONFIG=1 CRUSH_CONFIG_DIR="$TMP/cfg" -- -c 'cat a.txt'
if [ -z "$ERR" ]; then
    ok "CRUSH_NO_CONFIG skips config.json"
else
    not_ok "CRUSH_NO_CONFIG skips config.json" "stderr [$ERR]"
fi
# crush reload re-reads config.json (and resets removed keys).
cat > "$TMP/cfg/config.json" <<'EOF'
{ "trace": true }
EOF
run_env CRUSH_NO_CONFIG= CRUSH_CONFIG_DIR="$TMP/cfg" -- \
    -c 'set trace off; crush reload; cat a.txt'
expect_err_contains "crush reload re-applies config.json" "[trace]"

# ------------------------------------------------------------------ #
echo "# ordered redirections: >&2, &>file, fd forms, closed fds"
# ------------------------------------------------------------------ #
run_crush -c 'echo to-stderr >&2'
expect_rc ">&2 runs" 0
expect_err_contains ">&2 sends stdout to stderr" "to-stderr"
if [ -z "$OUT" ]; then ok ">&2 leaves stdout empty"; else
    not_ok ">&2 leaves stdout empty" "stdout [$OUT]"; fi
run_crush -c 'echo to-stderr 1>&2'
expect_err_contains "1>&2 sends stdout to stderr" "to-stderr"
expect_c "&>file captures both streams" 0 "out-line
err-line" \
    '/bin/sh -c "echo out-line; echo err-line >&2" &> both.txt; cat both.txt'
expect_c ">&file captures both streams" 0 "out-line
err-line" \
    '/bin/sh -c "echo out-line; echo err-line >&2" >& both.txt; cat both.txt'
expect_c "&>> appends both streams" 0 "first
second" \
    'echo first &> app.txt; echo second &>> app.txt; cat app.txt'
expect_c "overridden redirect target is still created" 0 "kept" \
    'echo kept > overridden.txt > final.txt; cat final.txt'
expect_file_empty "overridden target exists and is empty" \
    "$WORK/overridden.txt"
run_crush -c 'echo hi 2>&file; echo rc=$?'
expect_rc "2>&file is an ambiguous redirect (status 2)" 2
expect_err_contains "ambiguous redirect message" "ambiguous redirect"
expect_c "<&0 duplicates stdin" 0 "alpha" 'cat <&0 < a.txt'
expect_c "2>&- closes stderr" 0 "rc=2" \
    'ls no_such_file_xyz 2>&-; echo rc=$?'
expect_c "3>file wires fd 3 for the child" 0 "to-fd3" \
    '/bin/sh -c "echo to-fd3 >&3" 3> fd3.txt; cat fd3.txt'
expect_c "builtin with 3>file does not leak fd 3 into the shell" 0 "hi
0
1
2" 'echo hi 3> fd3b.txt; ls /proc/$$/fd'
expect_c "swap stdout/stderr via fd 3" 0 "err-line
out-line" \
    '/bin/sh -c "echo out-line; echo err-line >&2" 3>&1 1>&2 2>&3 > swap.txt; cat swap.txt'
( cd "$WORK" && timeout 10 "$CRUSH_BIN" -c 'cat < a.txt' <&- ) \
    >"$TMP/out" 2>"$TMP/err"
RC=$?; OUT=$(cat "$TMP/out"); ERR=$(cat "$TMP/err")
if [ "$RC" -eq 0 ] && [ "$OUT" = "alpha" ]; then
    ok "redirect works when stdin starts closed"
else
    not_ok "redirect works when stdin starts closed" \
        "rc=$RC stdout [$OUT] stderr [$ERR]"
fi
( cd "$WORK" && timeout 10 "$CRUSH_BIN" -c 'echo piped | cat' <&- ) \
    >"$TMP/out" 2>"$TMP/err"
RC=$?; OUT=$(cat "$TMP/out"); ERR=$(cat "$TMP/err")
if [ "$RC" -eq 0 ] && [ "$OUT" = "piped" ]; then
    ok "pipe works when stdin starts closed"
else
    not_ok "pipe works when stdin starts closed" \
        "rc=$RC stdout [$OUT] stderr [$ERR]"
fi
( cd "$WORK" && timeout 10 "$CRUSH_BIN" -c 'echo x | cat' >&- ) \
    >"$TMP/out" 2>"$TMP/err"
RC=$?
if [ "$RC" -eq 1 ]; then
    ok "pipe to closed stdout fails instead of closing the pipe"
else
    not_ok "pipe to closed stdout fails instead of closing the pipe" \
        "rc=$RC"
fi
rm -f "$WORK/both.txt" "$WORK/app.txt" "$WORK/overridden.txt" \
      "$WORK/final.txt" "$WORK/fd3.txt" "$WORK/fd3b.txt" "$WORK/swap.txt"

# ------------------------------------------------------------------ #
echo "# alias expansion after operators"
# ------------------------------------------------------------------ #
cat > "$WORK/alias.crush" <<'EOF'
alias ll='echo aliased'
alias wrap='echo wrapped'
alias sudo2='wrap '
ll
true && ll
false || ll
echo x | ll
ll; ll
X=1 ll
echo ll
sudo2 ll
EOF
run_crush alias.crush
if [ "$OUT" = "aliased
aliased
aliased
aliased
aliased
aliased
aliased
ll
wrapped echo aliased" ]; then
    ok "alias expands after &&, ||, |, ; and trailing-blank aliases"
else
    not_ok "alias expands after &&, ||, |, ; and trailing-blank aliases" \
        "stdout [$OUT]; stderr [$ERR]"
fi
expect_c "alias in a comment or quotes is not expanded" 0 "ll" \
    "alias ll='echo aliased'
echo 'll' # ll"

# ------------------------------------------------------------------ #
echo "# parameter expansion forms"
# ------------------------------------------------------------------ #
expect_c "\${VAR:-default} and \${VAR:+alt}" 0 "fallback set []" \
    'echo ${UNSET_XYZ:-fallback} ${HOME:+set} [${UNSET_XYZ:+alt}]'
expect_c "\${VAR-default} distinguishes unset from null" 0 "[def] [] [alt]" \
    'X=; echo [${X:-def}] [${X-def}] [${X+alt}]'
expect_c "\${VAR:=default} assigns" 0 "assigned
assigned" 'echo ${NEWVAR_XYZ:=assigned}; echo $NEWVAR_XYZ'
expect_c "\${#VAR} is the length" 0 "5" 'X=hello; echo ${#X}'
expect_c "nested default expansion" 0 "nested" \
    'echo ${UNSET_XYZ:-${ALSO_UNSET_XYZ:-nested}}'
expect_c "positional default" 0 "first second" \
    'echo ${1:-noarg} ${2:-second}' name first

# ------------------------------------------------------------------ #
echo "# multi-line -c and stdin, write errors, PATH edge cases"
# ------------------------------------------------------------------ #
run_crush -c 'echo "line1
line2"'
if [ "$RC" -eq 0 ] && [ "$OUT" = "line1
line2" ]; then
    ok "-c keeps a quoted newline in one command"
else
    not_ok "-c keeps a quoted newline in one command" \
        "rc=$RC stdout [$OUT] stderr [$ERR]"
fi
run_crush -c 'true &&
echo continued'
if [ "$RC" -eq 0 ] && [ "$OUT" = "continued" ]; then
    ok "-c continues after a trailing &&"
else
    not_ok "-c continues after a trailing &&" \
        "rc=$RC stdout [$OUT] stderr [$ERR]"
fi
printf 'echo "a\nb"\ntrue &&\necho stdin-continued\n' > "$TMP/stdin-multi"
( cd "$WORK" && timeout 10 "$CRUSH_BIN" - < "$TMP/stdin-multi" ) \
    >"$TMP/out" 2>"$TMP/err"
RC=$?; OUT=$(cat "$TMP/out"); ERR=$(cat "$TMP/err")
if [ "$RC" -eq 0 ] && [ "$OUT" = "a
b
stdin-continued" ]; then
    ok "crush - joins continuation lines like a script"
else
    not_ok "crush - joins continuation lines like a script" \
        "rc=$RC stdout [$OUT] stderr [$ERR]"
fi
expect_c "echo to /dev/full fails" 0 "rc=1" \
    'echo x > /dev/full; echo rc=$?'
expect_c "builtin in a pipeline to /dev/full fails" 0 "rc=1" \
    'true | echo x > /dev/full; echo rc=$?'
printf '#!/bin/sh\necho cwd-tool-ran\n' > "$WORK/zzcwdtool"
chmod +x "$WORK/zzcwdtool"
expect_c "empty PATH element means the current directory" 0 \
    "zzcwdtool is ./zzcwdtool
cwd-tool-ran" 'export PATH=:/usr/bin; type zzcwdtool; zzcwdtool'
rm -f "$WORK/zzcwdtool"
run_crush -c 'exit 300'
expect_rc "exit code is masked to 8 bits" 44

# ------------------------------------------------------------------ #
echo "# config robustness"
# ------------------------------------------------------------------ #
# A key name inside a string value must not false-match the real key.
cat > "$TMP/cfg/config.json" <<'EOF'
{ "prompt": { "format": "say \"theme\": nord {cwd} {status}" },
  "theme": "mono" }
EOF
run_env CRUSH_NO_CONFIG= CRUSH_CONFIG_DIR="$TMP/cfg" -- config
expect_out_contains "key inside a string value does not shadow the real key" \
    "theme: mono"
# A truncated \u escape at end of file must not crash or hang.
printf '{"symbol":"\\u1' > "$TMP/cfg/config.json"
run_env CRUSH_NO_CONFIG= CRUSH_CONFIG_DIR="$TMP/cfg" -- -c 'echo survived'
expect_out_contains "truncated unicode escape in config.json is survivable" \
    "survived"
rm -f "$TMP/cfg/config.json" "$TMP/cfg/config.crush"


# ------------------------------------------------------------------ #
echo "# A: native ls colours/icons, delegation, plain pipes"
# ------------------------------------------------------------------ #
LSFIX="$WORK/lsfix"
mkdir -p "$LSFIX/appledir" "$LSFIX/sub" "$TMP/fakebin"
printf 'alpha\n' > "$LSFIX/a.txt"
printf 'x\n' > "$LSFIX/pic.png"
printf 'x\n' > "$LSFIX/arc.zip"
printf 'int main(void){return 0;}\n' > "$LSFIX/code.c"
printf '#!/bin/sh\necho run\n' > "$LSFIX/run.sh"
chmod +x "$LSFIX/run.sh"
ln -s a.txt "$LSFIX/link.txt"
ln -s nowhere "$LSFIX/broken"
printf 'hidden\n' > "$LSFIX/.hidden"
printf 'inner\n' > "$LSFIX/sub/inner.txt"
head -c 2048 /dev/zero > "$LSFIX/big.bin"
ESC=$(printf '\033')
# Piped output is plain, sorted, one per line: no ANSI, no icons,
# no trailing slash (scripts parsing ls keep working).
run_crush -c 'ls lsfix'
if [ "$OUT" = "a.txt
appledir
arc.zip
big.bin
broken
code.c
link.txt
pic.png
run.sh
sub" ]; then
    ok "ls piped output is plain and sorted"
else
    not_ok "ls piped output is plain and sorted" "stdout [$OUT]"
fi
run_crush -c 'ls lsfix | cat'
expect_not_contains "ls into a pipe emits no ANSI" "$ESC"
# Forced pretty form: directories first, colours and unicode icons
# by type (directory/archive/broken symlink/symlink/image/code).
run_crush -c 'ls --color=always --icons=unicode -1 lsfix'
expect_out_contains "ls pretty: directory colour+icon, dirs first" \
    "${ESC}[1;34m▸ appledir/${ESC}[0m"
expect_out_contains "ls pretty: archive colour+icon" \
    "${ESC}[31m▩ arc.zip${ESC}[0m"
expect_out_contains "ls pretty: broken symlink is bold red underlined" \
    "${ESC}[1;31;4m✗ broken${ESC}[0m"
expect_out_contains "ls pretty: symlink colour+icon" \
    "${ESC}[3;36m↪ link.txt${ESC}[0m"
expect_out_contains "ls pretty: image colour+icon" \
    "${ESC}[35m▦ pic.png${ESC}[0m"
expect_out_contains "ls pretty: code colour+icon" \
    "${ESC}[33m✎ code.c${ESC}[0m"
case "$OUT" in
    *appledir/*sub/*a.txt*) ok "ls pretty lists directories before files" ;;
    *) not_ok "ls pretty lists directories before files" "stdout [$OUT]" ;;
esac
# Icon flavours: ascii fallback, none, and colour without icons.
run_crush -c 'ls --color=never --icons=ascii -1 lsfix'
expect_out_contains "ls --icons=ascii: directory fallback" "/ appledir/"
expect_out_contains "ls --icons=ascii: archive fallback" "# arc.zip"
expect_out_contains "ls --icons=ascii: broken symlink fallback" "x broken"
expect_not_contains "ls --color=never emits no ANSI" "$ESC"
run_crush -c 'ls --color=always --icons=none -1 lsfix'
expect_out_contains "ls --icons=none keeps colour, drops icons" \
    "${ESC}[1;34mappledir/${ESC}[0m"
run_env CRUSH_ICONS=unicode -- -c 'ls --color=always -1 lsfix'
expect_out_contains "CRUSH_ICONS=unicode selects unicode icons" "▸ appledir/"
run_env CRUSH_ICONS=none -- -c 'ls --color=always -1 lsfix'
expect_not_contains "CRUSH_ICONS=none drops icons" "▸"
# NO_COLOR and TERM=dumb beat --color=always (icons may stay).
run_env NO_COLOR=1 -- -c 'ls --color=always --icons=unicode -1 lsfix'
expect_not_contains "NO_COLOR: ls --color=always has no ANSI" "$ESC"
expect_out_contains "NO_COLOR: ls icons still render" "▸ appledir/"
run_env TERM=dumb -- -c 'ls --color=always --icons=unicode -1 lsfix'
expect_not_contains "TERM=dumb: ls --color=always has no ANSI" "$ESC"
# LS_COLORS subset: di/ln/or and *.ext override the defaults.
run_crush -c "export LS_COLORS='di=35:ln=33:or=31:*.png=36'; ls --color=always --icons=none -1 lsfix"
expect_out_contains "LS_COLORS di= overrides directory colour" \
    "${ESC}[35mappledir/${ESC}[0m"
expect_out_contains "LS_COLORS *.png= overrides image colour" \
    "${ESC}[36mpic.png${ESC}[0m"
expect_out_contains "LS_COLORS or= overrides broken symlink colour" \
    "${ESC}[31mbroken@${ESC}[0m"
# Flags: -a/-A hidden, -F indicators, -r, -S, -l/-h, --, operands.
run_crush -c 'ls --color=never --icons=none -A lsfix'
expect_out_contains "ls -A shows dotfiles" ".hidden"
run_crush -c 'ls --color=never --icons=none lsfix'
expect_not_contains "ls hides dotfiles by default" ".hidden"
run_crush -c 'ls --color=never --icons=none -F lsfix'
expect_out_contains "ls -F marks directories" "appledir/"
expect_out_contains "ls -F marks symlinks" "link.txt@"
run_crush -c 'ls --color=never --icons=none -F bin/zzfake'
expect_out_contains "ls -F marks executables" "zzfake*"
expect_c "ls -r reverses name order" 0 "lsfix/pic.png
lsfix/arc.zip
lsfix/a.txt" 'ls --color=never --icons=none -r -1 lsfix/a.txt lsfix/arc.zip lsfix/pic.png'
expect_c "ls -S sorts largest first" 0 "lsfix/big.bin
lsfix/a.txt
lsfix/arc.zip" 'ls --color=never --icons=none -S -1 lsfix/big.bin lsfix/a.txt lsfix/arc.zip'
run_crush -c 'ls -lh --color=never --icons=none lsfix/big.bin lsfix/link.txt lsfix/broken'
expect_out_contains "ls -lh shows human size" "2.0K"
expect_out_contains "ls -l shows symlink target" "link.txt -> a.txt"
expect_out_contains "ls -l shows broken symlink target" "broken -> nowhere"
run_crush -c 'ls --color=never --icons=none lsfix/sub lsfix/appledir'
expect_out_contains "ls multiple directories get headers" "lsfix/sub:"
expect_out_contains "ls multiple directories list contents" "inner.txt"
run_crush -c 'ls --color=never --icons=unicode lsfix/no-such-xyz lsfix/a.txt; echo rc=$?'
expect_out_contains "ls missing operand still lists the rest" "a.txt"
expect_out_contains "ls missing operand reports status 1" "rc=1"
expect_err_contains "ls missing operand errors on stderr" "cannot access"
printf 'dash\n' > "$WORK/-dashfile"
expect_c "ls -- takes dash operands literally" 0 "-dashfile" \
    'ls --color=never --icons=none -- -dashfile'
rm -f "$WORK/-dashfile"
# Delegation: unknown flags, pipes and CRUSH_LS=external reach the
# external ls on PATH with argv intact (a fake ls proves it).
printf '#!/bin/sh\necho fake-ls "$@"\n' > "$TMP/fakebin/ls"
printf '#!/bin/sh\necho fake-git\n' > "$TMP/fakebin/git"
chmod +x "$TMP/fakebin/ls" "$TMP/fakebin/git"
run_env PATH="$TMP/fakebin:/usr/bin:/bin" -- -c 'ls --bogus-xyz lsfix/a.txt'
expect_out_contains "ls unknown flag delegates to external ls" \
    "fake-ls --bogus-xyz lsfix/a.txt"
run_env PATH="$TMP/fakebin:/usr/bin:/bin" -- -c 'ls lsfix | cat'
expect_out_contains "ls into a pipe delegates to external ls" "fake-ls lsfix"
run_env PATH="$TMP/fakebin:/usr/bin:/bin" CRUSH_LS=external -- \
    -c 'ls --color=always lsfix'
expect_out_contains "CRUSH_LS=external always delegates" \
    "fake-ls --color=always lsfix"
run_crush -c 'type ls'
expect_out_contains "type ls reports the builtin" "ls is a shell builtin"
# listing.enabled/builtin_ls off: type and ls find the external one.
mkdir -p "$TMP/cfg-ls"
printf '{ "listing": { "builtin_ls": false } }\n' > "$TMP/cfg-ls/config.json"
run_env CRUSH_NO_CONFIG= CRUSH_CONFIG_DIR="$TMP/cfg-ls" \
    PATH="$TMP/fakebin:/usr/bin:/bin" -- -c 'type ls; ls lsfix/a.txt'
expect_out_contains "builtin_ls:false makes type ls find external ls" \
    "ls is $TMP/fakebin/ls"
expect_out_contains "builtin_ls:false delegates ls" "fake-ls lsfix/a.txt"
# Config icons never force icons into a pipe.
printf '{ "listing": { "icons": "unicode" } }\n' > "$TMP/cfg-ls/config.json"
run_env CRUSH_NO_CONFIG= CRUSH_CONFIG_DIR="$TMP/cfg-ls" \
    PATH="$TMP/fakebin:/usr/bin:/bin" -- -c 'ls lsfix'
expect_out_contains "config icons do not icon a pipe" "fake-ls lsfix"

# Per-category colour overrides: ls reads them, they beat LS_COLORS,
# and doctor knows the keys.
mkdir -p "$TMP/cfg-colors"
cat > "$TMP/cfg-colors/config.json" <<'EOF'
{ "listing": { "color_dir": "bold magenta", "color_exec": "bright-red",
               "color_link": "yellow", "color_broken": "underline white",
               "color_code": "cyan", "color_image": "bright-green",
               "color_archive": "bright-blue", "color_doc": "dim white" } }
EOF
run_env CRUSH_NO_CONFIG= CRUSH_CONFIG_DIR="$TMP/cfg-colors" -- \
    -c "export LS_COLORS='di=31:ln=31:or=31:*.png=31'; ls --color=always --icons=none -1 lsfix; ls --color=always --icons=none -1 bin/zzfake"
expect_out_contains "color_dir override beats LS_COLORS" \
    "${ESC}[1;35mappledir/${ESC}[0m"
expect_out_contains "color_link override beats LS_COLORS" \
    "${ESC}[33mlink.txt@${ESC}[0m"
expect_out_contains "color_broken override beats LS_COLORS" \
    "${ESC}[4;37mbroken@${ESC}[0m"
expect_out_contains "color_image override beats LS_COLORS" \
    "${ESC}[92mpic.png${ESC}[0m"
expect_out_contains "color_archive override applies" \
    "${ESC}[94marc.zip${ESC}[0m"
expect_out_contains "color_code override applies" \
    "${ESC}[36mcode.c${ESC}[0m"
expect_out_contains "color_doc override applies" \
    "${ESC}[2;37ma.txt${ESC}[0m"
expect_out_contains "color_exec override applies" \
    "${ESC}[91mbin/zzfake*${ESC}[0m"
run_env CRUSH_NO_CONFIG=0 CRUSH_CONFIG_DIR="$TMP/cfg-colors" -- \
    -c 'crush doctor'
expect_out_contains "doctor knows color_* keys, CRUSH_NO_CONFIG=0 loads" \
    "doctor: ok"
# Hard delegation beats --icons= (the builtin stays off).
run_env PATH="$TMP/fakebin:/usr/bin:/bin" CRUSH_LS=external -- \
    -c 'ls --icons=unicode lsfix'
expect_out_contains "CRUSH_LS=external delegates even with --icons" \
    "fake-ls --icons=unicode lsfix"
printf '{ "listing": { "builtin_ls": false } }\n' > "$TMP/cfg-ls/config.json"
run_env CRUSH_NO_CONFIG= CRUSH_CONFIG_DIR="$TMP/cfg-ls" \
    PATH="$TMP/fakebin:/usr/bin:/bin" -- -c 'ls --icons=unicode lsfix'
expect_out_contains "builtin_ls:false delegates even with --icons" \
    "fake-ls --icons=unicode lsfix"
# -r reverses within the dirs-first groups, not the grouping.
run_crush -c 'ls --color=never --icons=unicode -r -1 lsfix'
case "$OUT" in
    *sub/*appledir/*run.sh*) ok "ls -r keeps directories first" ;;
    *) not_ok "ls -r keeps directories first" "stdout [$OUT]" ;;
esac
# Hostile config: a FIFO config.json must not block, defaults apply.
mkdir -p "$TMP/cfg-fifo"
mkfifo "$TMP/cfg-fifo/config.json"
run_env CRUSH_NO_CONFIG= CRUSH_CONFIG_DIR="$TMP/cfg-fifo" -- \
    -c 'echo fifo-survived'
expect_out_contains "FIFO config.json does not hang the shell" \
    "fifo-survived"
expect_err_contains "FIFO config.json warns" "not a regular file"
rm -f "$TMP/cfg-fifo/config.json"
# Malformed bool/int values keep defaults instead of truncating.
printf '{ "listing": { "builtin_ls": truex }, "prompt": { "duration_over_ms": 1.5 } }\n' \
    > "$TMP/cfg-fifo/config.json"
run_env CRUSH_NO_CONFIG= CRUSH_CONFIG_DIR="$TMP/cfg-fifo" -- \
    -c 'type ls; echo bool-int-survived'
expect_out_contains "truex/1.5 config values are survivable" \
    "bool-int-survived"
expect_out_contains "truex does not flip builtin_ls" \
    "ls is a shell builtin"
# Source cycles and pathological ${} nesting terminate with grace.
printf 'source ./loop.crush\n' > "$WORK/loop.crush"
run_crush loop.crush
expect_err_contains "source cycle reports nesting, does not hang" \
    "nesting too deep"
_nest='x'
_i=0
while [ $_i -lt 200 ]; do _nest="\${ZZUNSET:-$_nest}"; _i=$((_i + 1)); done
run_crush -c "echo nest-ok $_nest"
expect_out_contains "deep \${} nesting is survivable" "nest-ok"
rm -f "$WORK/loop.crush"

# ------------------------------------------------------------------ #
echo "# B: startup.crush creation/migration/execution (golden half)"
# ------------------------------------------------------------------ #
mkdir -p "$TMP/cfg-start"
run_env CRUSH_NO_CONFIG= CRUSH_CONFIG_DIR="$TMP/cfg-start" -- -c 'echo hi'
expect_file_absent "-c creates no startup.crush" \
    "$TMP/cfg-start/startup.crush"
printf 'echo from-script\n' > "$WORK/plain.crush"
run_env CRUSH_NO_CONFIG= CRUSH_CONFIG_DIR="$TMP/cfg-start" -- plain.crush
expect_file_absent "script mode creates no startup.crush" \
    "$TMP/cfg-start/startup.crush"
cat > "$TMP/cfg-start/startup.crush" <<'EOF'
export ZZSTARTUP=loaded
alias zzstartup='echo startup-alias'
EOF
run_env CRUSH_NO_CONFIG= CRUSH_CONFIG_DIR="$TMP/cfg-start" -- \
    -c 'echo "value=[$ZZSTARTUP]"'
expect_out_contains "startup.crush does not run for -c" "value=[]"
run_env CRUSH_NO_CONFIG=1 CRUSH_CONFIG_DIR="$TMP/cfg-start" -- \
    -c 'echo "value=[$ZZSTARTUP]"'
expect_out_contains "CRUSH_NO_CONFIG skips startup.crush" "value=[]"
# Greeting and terminal integration never leak into -c output.
printf '{ "greeting": { "enabled": true } }\n' > "$TMP/cfg-start/config.json"
run_env CRUSH_NO_CONFIG= CRUSH_CONFIG_DIR="$TMP/cfg-start" TERM=xterm -- \
    -c 'echo only-this'
if [ "$OUT" = "only-this" ] && [ -z "$ERR" ]; then
    ok "greeting/OSC stay out of -c output"
else
    not_ok "greeting/OSC stay out of -c output" "stdout [$OUT] stderr [$ERR]"
fi
rm -f "$TMP/cfg-start/config.json"

# ------------------------------------------------------------------ #
echo "# C/F: crush panel, doctor, did-you-mean, pipefail, jobs"
# ------------------------------------------------------------------ #
run_crush -c 'crush'
expect_out_contains "bare crush prints the status panel" "jobs: 0 active"
expect_out_contains "bare crush panel shows config paths" "startup:"
run_crush -c 'set pipefail on; crush config | cat; echo rc=$?'
expect_out_contains "crush config in a pipeline exits 1 (pipefail)" "rc=1"
expect_out_contains "crush config in a pipeline prints the summary" \
    "theme: default"
run_crush -c 'crush doctor; echo rc=$?'
expect_out_contains "doctor reports config dir" "config dir:"
expect_out_contains "doctor reports editor features" \
    "editor: autosuggestions on"
expect_out_contains "doctor reports distro and font" "distro:"
expect_out_contains "doctor clean config exits 0" "doctor: ok"
expect_out_contains "doctor clean status" "rc=0"
mkdir -p "$TMP/cfg-doctor"
printf '{ "colour_cwd": "red", "theme": "dracula", "font_family": "JetBrainsMono Nerd Font", "listing": { "icons": "unicode" } }\n' \
    > "$TMP/cfg-doctor/config.json"
run_env CRUSH_NO_CONFIG= CRUSH_CONFIG_DIR="$TMP/cfg-doctor" \
    CRUSH_DISTRO=arch TERM=xterm -- -c 'crush doctor; echo rc=$?'
expect_out_contains "doctor names the typo key" \
    "warning: unknown config key 'colour_cwd'"
expect_out_contains "doctor warnings exit 1" "doctor: 1 warning(s)"
expect_out_contains "doctor warning status" "rc=1"
expect_out_contains "doctor reports chosen font" \
    "font: JetBrainsMono Nerd Font"
expect_out_contains "doctor reports icon mode" "icons: unicode"
expect_out_contains "doctor reports detected distro" "distro: arch"
# Did-you-mean: deterministic fake git on PATH, status stays 127,
# suggestion on stderr only, paths get no suggestion.
run_env PATH="$TMP/fakebin:/usr/bin:/bin" -- -c 'gti; echo rc=$?'
expect_err_contains "gti suggests git" "did you mean 'git'"
expect_out_contains "did-you-mean keeps status 127" "rc=127"
expect_not_contains "did-you-mean stays off stdout" "did you mean"
run_crush -c 'echoo; echo rc=$?'
expect_err_contains "echoo suggests echo" "did you mean 'echo'"
run_crush -c 'zzzzqq; echo rc=$?'
case "$ERR" in
    *"did you mean"*) not_ok "far-off command gets no suggestion" "stderr [$ERR]" ;;
    *) ok "far-off command gets no suggestion" ;;
esac
run_crush -c './gti; echo rc=$?'
case "$ERR" in
    *"did you mean"*) not_ok "path command gets no suggestion" "stderr [$ERR]" ;;
    *) ok "path command gets no suggestion" ;;
esac
expect_c "set pipefail on/off" 0 "pf=1
pf=0" 'set pipefail on; false | true; echo pf=$?; set pipefail off; false | true; echo pf=$?'
expect_c "set lists trace and pipefail" 0 "trace off
pipefail off" 'set'
run_crush -c 'sleep 0.3 & jobs -l; disown; jobs; echo disowned'
expect_out_contains "jobs -l shows pid and state" "Running"
expect_out_contains "disown removes the job from jobs" "disowned"
case "$OUT" in
    *"disowned"*"sleep"*) not_ok "disowned job no longer listed" "stdout [$OUT]" ;;
    *) ok "disowned job no longer listed" ;;
esac
expect_c "jobs unknown flag is an error" 0 "rc=1" 'jobs --bogus; echo rc=$?'
expect_c "abbr define/list/erase" 0 "abbr gs 'git status'" \
    "abbr gs 'git status'; abbr; abbr -e gs; abbr"

# ------------------------------------------------------------------ #
echo "# F: z, directory history and autocd"
# ------------------------------------------------------------------ #
mkdir -p "$TMP/data"
run_env XDG_DATA_HOME="$TMP/data" -- -c \
    'cd sub; cd ..; cd appledir; cd ..; z sub; pwd; z apple; pwd; z -; pwd'
expect_out_contains "z jumps to a known directory" "$WORK/sub"
expect_out_contains "z matches a basename fragment" "$WORK/appledir"
if [ -f "$TMP/data/crush/dirs" ]; then
    ok "z frecency store is written"
else
    not_ok "z frecency store is written" "no $TMP/data/crush/dirs"
fi
run_env XDG_DATA_HOME="$TMP/data" -- -c \
    'z no-such-dir-xyz; echo rc=$?; pwd'
expect_out_contains "z no match fails with status 1" "rc=1"
expect_out_contains "z no match leaves cwd unchanged" "$WORK"
expect_err_contains "z no match explains itself" "no match"
run_crush -c 'cd sub; cd ..; prevd; pwd; nextd; pwd; dirh'
expect_out_contains "prevd walks directory history back" "$WORK/sub"
expect_out_contains "dirh marks the current directory" "* "
expect_c "autocd .. and ... and ./dir" 0 "$WORK
$WORK/sub
$TMP" 'cd sub; ..; pwd; ./sub; pwd; ...; pwd'
mkdir -p "$WORK/zzfake"
run_crush -c 'zzfake'
expect_out_contains "bare name that is a command runs the command" \
    "fake-tool-ran"
rmdir "$WORK/zzfake"
run_env XDG_DATA_HOME="$TMP/data" -- -c 'z; pwd'
expect_out_contains "z alone goes home" "$FAKE_HOME"

# ------------------------------------------------------------------ #
echo "# PTY autocomplete and interactive behaviour"
# ------------------------------------------------------------------ #
if command -v python3 >/dev/null 2>&1; then
    if CRUSH_BIN="$CRUSH_BIN" CRUSH_TEST_TMP="$TMP" \
            python3 "$SCRIPT_DIR/pty_tests.py"; then
        ok "PTY suite (editor, configurator, startup, ls, examples)"
    else
        not_ok "PTY suite (editor, configurator, startup, ls, examples)" \
            "see the PTY output above"
    fi
else
    not_ok "PTY suite (editor, configurator, startup, ls, examples)" \
        "python3 not found; PTY tests cannot run"
fi

echo "# $PASS passed, $FAIL failed"
if [ "$FAIL" -ne 0 ]; then
    echo "failed cases:$FAILED_NAMES"
    exit 1
fi
exit 0
