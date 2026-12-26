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
expect_out_contains "crush builtin prints the version" "crush 0.2.1"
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
hi='echo aliased'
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
expect_out_contains "kill -l lists signal names" "15 TERM"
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
expect_rc "missing script file is an error" 127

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
expect_out_contains "doctor reports case-insensitive matching on by default" \
    "case-insensitive matching on"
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
# Smart-case matching opt-out: flat alias, and the scoped
# completion.case_insensitive form wins over it. Doctor knows
# both keys (no unknown-key warning).
mkdir -p "$TMP/cfg-case"
printf '{ "case_insensitive_completion": false }\n' \
    > "$TMP/cfg-case/config.json"
run_env CRUSH_NO_CONFIG= CRUSH_CONFIG_DIR="$TMP/cfg-case" -- \
    -c 'crush doctor; echo rc=$?'
expect_out_contains "case_insensitive_completion:false turns matching off" \
    "case-insensitive matching off"
expect_out_contains "doctor knows case_insensitive_completion key" \
    "doctor: ok"
printf '{ "case_insensitive_completion": true, "completion": { "case_insensitive": false } }\n' \
    > "$TMP/cfg-case/config.json"
run_env CRUSH_NO_CONFIG= CRUSH_CONFIG_DIR="$TMP/cfg-case" -- \
    -c 'crush doctor; echo rc=$?'
expect_out_contains "completion.case_insensitive wins over the flat alias" \
    "case-insensitive matching off"
expect_out_contains "doctor knows completion.case_insensitive key" \
    "doctor: ok"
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
echo "# POSIX: command substitution and arithmetic"
# ------------------------------------------------------------------ #
expect_c "command substitution \$(...) and backticks" 0 "inner bt" \
    'echo $(echo inner) `echo bt`'
expect_c "nested command substitution" 0 "deep" \
    'echo $(echo $(echo deep))'
expect_c "quoted substitution keeps newlines" 0 "a
b" 'echo "$(echo a; echo b)"'
expect_c "substitution strips trailing newlines" 0 "[a]" \
    'x=$(printf "a\n\n\n"); echo "[$x]"'
expect_c "substitution status reaches the assignment" 0 "rc=3" \
    'x=$(exit 3); echo rc=$?'
expect_c "substitution of a compound command" 0 "1
2
3" 'echo $(for i in 1 2 3; do echo $i; done)'
expect_c "substitution stderr is not captured" 0 "x=[]" \
    'x=$(echo hi >&2); echo "x=[$x]"'
run_crush -c 'x=$(echo hi >&2); echo done'
expect_err_contains "substitution stderr reaches the terminal" "hi"
expect_c "arithmetic precedence and parentheses" 0 "7 9 1" \
    'echo $((1 + 2 * 3)) $(( (1 + 2) * 3 )) $((10 % 3))'
expect_c "arithmetic comparison, shift, bitwise, not" 0 "1 16 -1 0 1" \
    'echo $((2 > 1)) $((1 << 4)) $((~0)) $((!5)) $((5 > 3 && 2 < 4))'
expect_c "arithmetic bare variables and assignment ops" 0 "7 7 7 8 9" \
    'a=5; echo $((a += 2)) $a $((a++)) $a $((++a))'
expect_c "arithmetic compound assignments" 0 "7 14 2 0 8 8 13 26 6" \
    'a=10; echo $((a-=3)) $((a*=2)) $((a/=7)) $((a%=1)) $((a|=8)) $((a&=12)) $((a^=5)) $((a<<=1)) $((a>>=2))'
expect_c "arithmetic ternary" 0 "10 20" \
    'a=5; echo $((a > 3 ? 10 : 20)) $((a < 3 ? 10 : 20))'
expect_c "arithmetic octal and hex constants" 0 "8 16 24" \
    'echo $((010)) $((0x10)) $((010 + 0x10))'
expect_c "arithmetic division by zero is an error, shell survives" 0 \
    "rc=1" 'echo $((1 / 0)); echo rc=$?'
run_crush -c 'echo $((1 / 0))'
expect_err_contains "division by zero message" "division by zero"
expect_c "arithmetic syntax error status" 0 "rc=1" \
    'echo $((1 + )); echo rc=$?'
expect_c "arithmetic inside substitution and vice versa" 0 "42" \
    'echo $(( $(echo 40) + 2 ))'

# ------------------------------------------------------------------ #
echo "# POSIX: parameter expansion"
# ------------------------------------------------------------------ #
expect_c "strip shortest/longest prefix and suffix" 0 "rld ld wor wor" \
    'x=world; echo ${x#wo} ${x##*r} ${x%ld} ${x%%l*}'
expect_c "strip with glob patterns" 0 "abc  abcab ab" \
    'x=abcabc; echo ${x#a*c} ${x##a*c} ${x%c} ${x%%c*}'
expect_c "\${#VAR} length, \${#@} count, \${#1}" 0 "5 2 2" \
    'x=hello; set -- aa bb; echo ${#x} ${#@} ${#1}'
expect_c "\${VAR:?msg} on a set variable, \${VAR:+alt}" 0 "set yes end" \
    'x=set; echo ${x:?} ${x:+yes} ${UNSET_XYZ:+no}end'
expect_c "\${VAR?msg} treats empty as set" 0 "
rc=0" \
    'x=; echo ${x?empty-is-set}; echo rc=$?'
run_crush -c 'echo ${UNSET_XYZ:?need it}; echo never'
expect_rc "\${VAR:?msg} exits a non-interactive shell" 1
expect_err_contains "\${VAR:?msg} message" "UNSET_XYZ: need it"
case "$OUT" in
    *never*) not_ok "\${VAR:?msg} stops later commands" "stdout [$OUT]" ;;
    *) ok "\${VAR:?msg} stops later commands" ;;
esac
expect_c "pattern substitution (bash extension)" 0 \
    "heLlo heLLo Hello hellO" \
    'x=hello; echo ${x/l/L} ${x//l/L} ${x/#h/H} ${x/%o/O}'
expect_c "substring and case modification (bash extensions)" 0 \
    "ell lo HELLO Hello" \
    'x=hello; echo ${x:1:3} ${x: -2} ${x^^} ${x^}'
expect_c "positional parameters beyond 9 need braces" 0 "j a0" \
    'set -- a b c d e f g h i j k; echo ${10} $10'
expect_c "set -- replaces positional parameters" 0 "3 b
2 b" 'set -- a b c; echo "$# $2"; shift; echo "$# $1"'
expect_c "\$* joins with the first IFS character" 0 "a:b" \
    'IFS=:; set -- a b; echo "$*"'
expect_c "quoted \$@ keeps words, quoted \$* joins" 0 "[a b]
[c]
[a b c]" 'set -- "a b" c; printf "[%s]\n" "$@"; printf "[%s]\n" "$*"'

# ------------------------------------------------------------------ #
echo "# POSIX: control flow"
# ------------------------------------------------------------------ #
expect_c "if/elif/else" 0 "elif" \
    'if false; then echo if; elif true; then echo elif; else echo else; fi'
expect_c "if with no branch taken has status 0" 0 "rc=0" \
    'if false; then echo x; fi; echo rc=$?'
expect_c "reserved words are plain arguments" 0 "if then fi for do done" \
    'echo if then fi for do done'
expect_c "for over a word list" 0 "1
2
3" 'for i in 1 2 3; do echo $i; done'
expect_c "for over positional parameters" 0 "arg:x
arg:y" 'for i; do echo arg:$i; done' name x y
expect_c "for with an empty list runs zero times" 0 "rc=0" \
    'for i in; do echo never; done; echo rc=$?'
expect_c "while loop" 0 "3" \
    'i=0; while [ $i -lt 3 ]; do i=$((i + 1)); done; echo $i'
expect_c "until loop" 0 "3" \
    'i=0; until [ $i -ge 3 ]; do i=$((i + 1)); done; echo $i'
expect_c "while/until that never run have status 0" 0 "rc=0
rc=0" 'while false; do echo never; done; echo rc=$?; until true; do echo never; done; echo rc=$?'
expect_c "break and continue" 0 "1
3
1" 'for i in 1 2 3; do [ $i = 2 ] && continue; echo $i; done; for i in 1 2 3; do [ $i = 2 ] && break; echo $i; done'
expect_c "break 2 leaves both loops" 0 "1a
outer-done" 'for i in 1 2 3; do for j in a b c; do [ $j = b ] && break 2; echo "$i$j"; done; echo inner-done; done; echo outer-done'
expect_c "case with glob and alternation patterns" 0 "A
xy
star" 'case abc in a*) echo A;; b) echo B;; *) echo star;; esac; case x in (x|y) echo xy;; esac; case z in a) echo a;; *) echo star;; esac'
expect_c "case quoted pattern is literal, class pattern globs" 0 \
    "literal
class" 'case "a*" in "a*") echo literal;; a*) echo glob;; esac; case abc in [a-z]*) echo class;; esac'
expect_c "case with no arms and empty subject" 0 "empty
rc=0" 'case "" in "") echo empty;; *) echo other;; esac; case x in esac; echo rc=$?'
expect_c "case ;& fallthrough (bash extension)" 0 "a
fall" 'case a in a) echo a ;& b) echo fall;; esac'
expect_c "case ;;& retest (bash extension)" 0 "b
star" 'case b in a) echo a;;& b) echo b;;& *) echo star;; esac'
expect_c "! negates a pipeline" 0 "rc=1
rc=0
rc=1" '! true; echo rc=$?; ! false; echo rc=$?; ! echo hi | grep -q hi; echo rc=$?'
expect_c "! in an if condition" 0 "neg-cond" \
    'if ! false; then echo neg-cond; fi'
expect_c "group in the current shell" 0 "grouped
x=2" '{ echo grouped; x=2; }; echo x=$x'
expect_c "group with redirection" 0 "a
b" '{ echo a; echo b; } > group.txt; cat group.txt'
expect_c "group piped" 0 "A
B" '{ echo a; echo b; } | tr a-z A-Z'
expect_c "subshell isolates variables and cwd" 0 "sub2
main1
$WORK" 'x=1; (x=2; echo sub$x); echo main$x; (cd sub); pwd'
expect_c "compound commands in pipelines" 0 "cond
then
sub" 'if echo cond; then echo then; fi | cat; (echo sub) | cat'
run_crush -c 'if true; echo missing-then; fi'
expect_rc "if without then is a syntax error" 2
run_crush -c 'case x in x) echo x;;'
expect_rc "unterminated case is a syntax error" 2
expect_err_contains "unterminated case names the construct" "case"

# ------------------------------------------------------------------ #
echo "# POSIX: functions, local, shift, return"
# ------------------------------------------------------------------ #
expect_c "function definition and call with parameters" 0 \
    "f:a 2 a b" 'f() { echo "f:$1 $# $@"; }; f a b'
expect_c "function return status" 0 "rc=3" \
    'f() { return 3; }; f; echo rc=$?'
expect_c "return without an argument keeps the last status" 0 "rc=1" \
    'f() { return; }; false; f; echo rc=$?'
expect_c "local shadows and restores" 0 "inner
rc=0 x=outer" 'f() { local x=inner; echo $x; }; x=outer; f; echo rc=$? x=$x'
expect_c "local without a value starts empty" 0 "x=[]
x=set
x=outer" 'f() { local x; echo "x=[$x]"; x=set; echo "x=$x"; }; x=outer; f; echo x=$x'
expect_c "local is dynamically scoped" 0 "g sees x=dynamic
x=global" 'f() { echo "g sees x=$x"; }; g() { local x=dynamic; f; }; x=global; g; echo x=$x'
expect_c "shift in a function" 0 "b 2" \
    'f() { shift; echo "$1 $#"; }; f a b c'
expect_c "shift past the end fails and changes nothing" 0 \
    "rc=1 first=a" 'f() { shift 5; echo rc=$? first=$1; }; f a b'
expect_c "function recursion" 0 "120" \
    'fact() { if [ $1 -le 1 ]; then echo 1; else echo $(( $1 * $(fact $(($1 - 1))) )); fi; }; fact 5'
expect_c "function with a subshell body" 0 "subshell-fn
x=outer" 'x=outer; f() ( x=inner; echo subshell-fn ); f; echo x=$x'
expect_c "function keyword (bash extension)" 0 "func-kw" \
    'function g { echo func-kw; }; g'
expect_c "definition redirections apply on every call" 0 "fn" \
    'f() { echo fn; } > fnredir.txt; f; f; cat fnredir.txt'
expect_c "prefix assignments before a function are temporary" 0 \
    "A=inner
A=" 'f() { echo "A=$A"; }; A=inner f; echo A=$A'
expect_c "function overrides a builtin, command bypasses it" 0 \
    "fn-echo hi
hi" 'echo() { printf "fn-echo %s\n" "$1"; }; echo hi; command echo hi'
expect_c "type reports a function" 0 "f2 is a function" \
    'f2() { echo hi; }; type f2 | head -1'
expect_c "unset -f removes a function" 0 "rc=127" \
    'f() { echo hi; }; unset -f f; f 2>/dev/null; echo rc=$?'
expect_c "return outside a function is an error" 0 "rc=1" \
    'return 5 2>/dev/null; echo rc=$?'
expect_c "break outside a loop is an error" 0 "rc=1" \
    'break 2>/dev/null; echo rc=$?'
expect_c "local outside a function is an error" 0 "rc=1" \
    'local x=1 2>/dev/null; echo rc=$?'

# ------------------------------------------------------------------ #
echo "# POSIX: here-documents"
# ------------------------------------------------------------------ #
expect_c "here-doc expands the body" 0 "hello world" \
    'x=world; cat <<HD
hello $x
HD'
expect_c "quoted here-doc delimiter is literal" 0 'literal $x' \
    "cat <<'HD'
literal \$x
HD"
expect_c "here-doc <<- strips leading tabs" 0 "tabbed" \
    'cat <<-HD
		tabbed
	HD'
expect_c "multiple here-docs on one line, in order" 0 "first
second" 'cat <<A; cat <<B
first
A
second
B'
expect_c "here-doc in a function sees call-time values" 0 "in-fn hello
in-fn world" 'f() { cat <<HD
in-fn $1
HD
}; f hello; f world'
expect_c "here-doc in a loop re-expands each iteration" 0 "iter 1
iter 2" 'for i in 1 2; do cat <<HD
iter $i
HD
done'
expect_c "here-doc inside command substitution" 0 "cmdsub heredoc" \
    'x=$(cat <<HD
cmdsub heredoc
HD
); echo "$x"'
expect_c "here-doc with redirection to a file" 0 "body" \
    'cat <<HD > hd.txt
body
HD
cat hd.txt'
expect_c "while read loop fed by a here-doc" 0 "L:first
L:second" 'while read -r l; do echo "L:$l"; done <<HD
first
second
HD'
expect_c "here-string (bash extension)" 0 "here string" \
    'cat <<< "here string"'

# ------------------------------------------------------------------ #
echo "# POSIX: trap, set options"
# ------------------------------------------------------------------ #
expect_c "trap EXIT runs at shell exit" 0 "body
bye" 'trap "echo bye" EXIT; echo body'
expect_c "trap EXIT does not run in a subshell" 0 "sub
main
exit-trap" 'trap "echo exit-trap" EXIT; (echo sub); echo main'
expect_c "trap on a signal runs at the next command boundary" 0 \
    "usr1
after" 'trap "echo usr1" USR1; kill -USR1 $$; echo after'
expect_c "ignored trap stays ignored in a subshell" 0 "sub-alive
main-alive" 'trap "" USR1; (kill -USR1 $$; echo sub-alive); kill -USR1 $$; echo main-alive'
expect_c "trap lists and resets" 0 "trap -- 'echo x' EXIT
reset-done" 'trap "echo x" EXIT; trap; trap - EXIT; trap; echo reset-done'
run_crush -c 'trap "echo chld" CHLD; sleep 0.05 & wait; echo done'
expect_out_contains "trap CHLD runs when a child dies" "chld"
expect_out_contains "trap CHLD does not eat the wait" "done"
run_crush -c 'trap "echo trapped" USR1; sleep 1 & p=$!; (sleep 0.2; kill -USR1 $$) & wait $p; echo wait_rc=$?; wait $p; echo wait2_rc=$?'
expect_out_contains "wait returns 128+signal on a trapped signal" \
    "wait_rc=138"
expect_out_contains "the job is still waitable afterwards" "wait2_rc=0"
expect_out_contains "the trap action ran" "trapped"
expect_c "set -e exits on failure" 1 "" 'set -e; false; echo never'
expect_c "set -e spares tested failures" 0 "alive
alive2
alive3" 'set -e; false || true; echo alive; if false; then :; fi; echo alive2; ! false; echo alive3'
expect_c "set -e with pipefail" 1 "alive" \
    'set -e; false | true; echo alive; set -o pipefail; false | true; echo never'
expect_c "set -e inside a function" 1 "" \
    'set -e; f() { false; echo in-f; }; f; echo after'
run_crush -c 'set -u; echo $NOPE_XYZ; echo never'
expect_rc "set -u exits a non-interactive shell" 1
expect_err_contains "set -u message" "NOPE_XYZ: parameter not set"
case "$OUT" in
    *never*) not_ok "set -u stops later commands" "stdout [$OUT]" ;;
    *) ok "set -u stops later commands" ;;
esac
expect_c "set -u in a subshell only exits the subshell" 0 "main rc=1" \
    '(set -u; echo $NOPE_XYZ 2>/dev/null; echo sub-never); echo main rc=$?'
expect_c "set -u allows defaults and set-but-empty" 0 "fallback []" \
    'set -u; x=; echo ${NOPE_XYZ:-fallback} [$x]'
run_crush -c 'set -x; echo traced; set +x; echo quiet'
expect_out_contains "set -x keeps stdout clean" "traced"
expect_err_contains "set -x traces to stderr" "+ echo traced"
expect_err_contains "set +x traces itself, then stops" "+ set +x"
case "$ERR" in
    *"echo quiet"*) not_ok "set +x stops tracing" "stderr [$ERR]" ;;
    *) ok "set +x stops tracing" ;;
esac
expect_c "set -o lists options" 0 "errexit         off
nounset         off
xtrace          off" 'set -o | head -3'
expect_c "\$- reflects set options" 0 "eu
Cfa
[]" 'set -eu; echo $-; set +eu -Cfa; echo $-; set +Cfa; echo "[$-]"'
expect_c "set -a exports assignments, set +a stops" 0 "X=exported
done" 'set -a; X=exported; env | grep ^X=; set +a; Y=notexp; env | grep ^Y=; echo done'
expect_c "set -f disables globbing" 0 "*.txt" \
    'set -f; echo *.txt; set +f'
expect_c "set -C refuses to overwrite, >| overrides" 0 "rc=1
rc2=0
y" 'echo x > nc.txt; set -C; echo y > nc.txt 2>/dev/null; echo rc=$?; echo y >| nc.txt; echo rc2=$?; cat nc.txt'
expect_c "wordsplit off by default, on with set -o wordsplit" 0 \
    "[a]
[b]
[c]
[a b  c]" 'x="a b  c"; set -o wordsplit; printf "[%s]\n" $x; set +o wordsplit; printf "[%s]\n" $x'
expect_c "wordsplit splits unquoted \$@, never quoted" 0 "[a]
[b]
[c]
[a b]
[c]" 'set -o wordsplit; set -- "a b" c; printf "[%s]\n" $@; printf "[%s]\n" "$@"'
expect_c "wordsplit affects for lists" 0 "[a]
[b]
[a b]" 'x="a b"; set -o wordsplit; for i in $x; do echo "[$i]"; done; set +o wordsplit; for i in $x; do echo "[$i]"; done'
run_crush -eu -c 'echo cli-flags; echo $-'
expect_out_contains "crush -eu sets options from the command line" "eu"

# ------------------------------------------------------------------ #
echo "# POSIX: eval, exec, getopts, read, test, readonly, command"
# ------------------------------------------------------------------ #
expect_c "eval runs a string in the current shell" 0 "evaluated
5" 'eval "echo evaluated"; x="a=5"; eval $x; echo $a'
expect_c "eval with no arguments succeeds" 0 "rc=0" 'eval; echo rc=$?'
expect_c "exec replaces the shell" 0 "replaced" \
    'exec echo replaced; echo never'
expect_c "exec with only redirections rewires the shell" 0 \
    "via-exec" 'exec 3>&1 > execredir.txt; echo via-exec; exec >&3 3>&-; cat execredir.txt'
run_crush -c 'exec no_such_cmd_xyz; echo never'
expect_rc "exec of a missing command exits 127" 127
case "$OUT" in
    *never*) not_ok "failed exec does not fall through" "stdout [$OUT]" ;;
    *) ok "failed exec does not fall through" ;;
esac
expect_c "getopts loop in a function" 0 "a:
b:val
rest:x y
b:v2
rest:z" 'f() { local OPTIND=1; while getopts "ab:" o; do echo "$o:$OPTARG"; done; shift $((OPTIND - 1)); echo "rest:$*"; }; f -a -b val x y; f -b v2 z'
run_crush -c 'getopts "a" o -z; echo "o=$o"'
expect_out_contains "getopts reports an unknown option as ?" "o=?"
expect_err_contains "getopts diagnoses the unknown option" \
    "illegal option"
expect_c "getopts silent mode sets OPTARG" 0 "o=? arg=z" \
    'getopts ":a" o -z; echo "o=$o arg=$OPTARG"'
expect_c "read splits into variables, last keeps the rest" 0 \
    "one|two three" 'read a b <<HD
one two three
HD
echo "$a|$b"'
expect_c "read -r keeps backslashes, IFS= keeps spaces" 0 '[a\b c]' \
    'printf "a\\\\b c\n" | { IFS= read -r x; echo "[$x]"; }'
expect_c "read at EOF without a newline still assigns, status 1" 0 \
    "rc=1 x=[no-newline]" \
    'printf "no-newline" | { read x; echo "rc=$? x=[$x]"; }'
expect_c "read from an empty file fails" 0 "rc=1" \
    'read x < /dev/null; echo rc=$?'
run_crush -c 'read -p "prompt: " x <<HD
value
HD
echo x=$x'
expect_out_contains "read -p reads the value" "x=value"
expect_err_contains "read -p prompts on stderr" "prompt: "
expect_c "test and [ ] basics" 0 "eq
ne
gt
dir
nonempty
exists
notfile" '[ abc = abc ] && echo eq; [ abc != abd ] && echo ne; [ 5 -gt 3 ] && echo gt; [ -d sub ] && echo dir; [ -n x ] && echo nonempty; test -e a.txt && echo exists; [ ! -f sub ] && echo notfile'
expect_c "test -a and -o" 0 "and
or" '[ a = a -a b = b ] && echo and; [ a = b -o b = b ] && echo or'
expect_c "test statuses" 0 "rc=1
rc2=0
rc3=1
rc4=0" '[ 1 -eq 2 ]; echo rc=$?; [ -z "" ]; echo rc2=$?; test; echo rc3=$?; [ x ]; echo rc4=$?'
expect_c "readonly assignment is fatal non-interactively" 2 "" \
    'readonly R=1; R=2; echo never'
expect_c "readonly and export listings" 0 "readonly R='1'
export E='2'" 'readonly R=1; readonly; export E=2; export | grep ^export.E'
run_crush -c 'command -v echo; command -v zzfake'
expect_out_contains "command -v finds builtins" "echo"
expect_out_contains "command -v finds PATH commands" "bin/zzfake"
expect_c "command -v of an unknown name fails" 0 "rc=1" \
    'command -v no_such_xyz; echo rc=$?'
expect_c "umask reports and sets" 0 "0022
0077" 'umask 022; umask; umask 077; umask; umask 022'
expect_c "help lists the POSIX builtins and language" 0 "help-ok" \
    'help > help.txt; grep -q trap help.txt && grep -q "if/for/while/case" help.txt && echo help-ok'

# ------------------------------------------------------------------ #
echo "# POSIX: redirections (dynamic fd, <>, close)"
# ------------------------------------------------------------------ #
run_crush -c 'x=2; echo to-err >&$x; echo to-out'
expect_out_contains ">&\$x with x=2 leaves stdout alone" "to-out"
expect_err_contains ">&\$x with x=2 dups onto stderr" "to-err"
expect_c ">&\$x with a file name sends both streams there" 0 \
    "out
err
after" 'x=bothdyn.txt; /bin/sh -c "echo out; echo err >&2" >&$x; cat bothdyn.txt; echo after'
expect_c "2>&\$x dups stderr onto the named fd" 0 "err-line
rc=1" 'x=1; echo err-line 2>&$x; x=file; echo hi 2>&$x 2>/dev/null; echo rc=$?'
expect_c ">&\$x with x=- closes stdout" 0 "rc=1" \
    'x=-; echo hi >&$x 2>/dev/null; echo rc=$?'
expect_c "<&\$x dups stdin" 0 "alpha" \
    'x=0; cat <&$x < a.txt'
expect_c "<> opens read-write" 0 "data" \
    'exec 3<> rw.txt; echo data >&3; exec 3>&-; cat rw.txt'
expect_c "exec fd dup and close" 0 "to3
done" 'exec 3>&1; echo to3 >&3; exec 3>&-; echo done'
expect_c ">&- closes stdout for one command" 0 "rc=1
alive" 'echo hi >&- 2>/dev/null; echo rc=$?; echo alive'
rm -f "$WORK/group.txt" "$WORK/fnredir.txt" "$WORK/hd.txt" \
      "$WORK/nc.txt" "$WORK/execredir.txt" "$WORK/help.txt" \
      "$WORK/bothdyn.txt" "$WORK/rw.txt"

# ------------------------------------------------------------------ #
echo "# POSIX: adversarial review regressions"
# ------------------------------------------------------------------ #
expect_c "case pattern from an unquoted expansion is a pattern" 0 \
    "match
quoted-lit
no" 'p="a*"; case abc in $p) echo match;; *) echo no;; esac; case "a*" in "$p") echo quoted-lit;; *) echo quoted-no;; esac; case abc in $(echo "b*")) echo sub-match;; *) echo no;; esac'
expect_c "parameter strip pattern from an expansion is a pattern" 0 \
    "bc bc abc" 'p="a*"; x=abc; echo ${x#$p} "${x#$p}" ${x#"$p"}'
expect_c "wordsplit unquoted expansion is pathname-expanded" 0 \
    "a.txt b.txt
[ab].txt" 'set -o wordsplit; x="[ab].txt"; echo $x; echo "$x"'
expect_c "EXIT trap set in a subshell runs when it ends" 0 \
    "body
inner
after" '(trap "echo inner" EXIT; echo body); echo after'
expect_c "EXIT trap set in a command substitution runs" 0 \
    "x=body
inner" 'x=$(trap "echo inner" EXIT; echo body); echo "x=$x"'
expect_c "EXIT trap set in a pipeline stage runs" 0 \
    "body
inner
after" '{ trap "echo inner" EXIT; echo body; } | cat; echo after'
expect_c "EXIT trap set in a background job runs" 0 \
    "bg-body
bg-trap
after" '{ trap "echo bg-trap" EXIT; echo bg-body; } & wait; echo after'
expect_c "subshell EXIT trap exit replaces the subshell status" 0 \
    "st=9" '(trap "exit 9" EXIT; exit 5); echo st=$?'
expect_c "getopts silent missing argument reports colon" 0 \
    "o=: arg=b" 'set -- -b; getopts ":ab:" o; echo "o=$o arg=$OPTARG"'
expect_c "kill with an invalid signal kills nothing" 0 \
    "alive rc=1" 'kill -Z $$ 2>/dev/null; echo "alive rc=$?"'
expect_c "kill -l converts names and exit statuses" 0 \
    "15
INT" 'kill -l TERM; kill -l 130'
run_crush -c 'kill -l BADSIGXYZ; echo rc=$?'
expect_out_contains "kill -l of a bad name fails" "rc=1"
expect_c "break in a function does not break the caller loop" 0 \
    "f-after
loop-1
f-after
loop-2" 'f() { break 2>/dev/null; echo f-after; }; for i in 1 2; do f; echo loop-$i; done'
expect_c "continue in a function does not skip the caller loop" 0 \
    "after-1
after-2" 'f() { continue 2>/dev/null; }; for i in 1 2; do f; echo after-$i; done'
expect_c "command -v and type report shell keywords" 0 \
    "if
if is a shell keyword
keyword" 'command -v if; type if; type -t if'
expect_c "hash resolves, lists and forgets" 0 \
    "$WORK/bin/zzfake
rc=0
bad=1" 'hash zzfake; hash; hash -r; hash; echo rc=$?; hash no_such_xyz 2>/dev/null; echo bad=$?'
expect_c "ulimit reports and sets the open-files limit" 0 \
    "1024" 'ulimit -n 1024; ulimit -n'
run_crush -c 'ulimit -a'
expect_out_contains "ulimit -a lists limits" "open files"
run_crush -c 'times'
expect_out_contains "times reports cpu time" "0m"
expect_c "background job notice stays off script stdout" 0 \
    "done
x=[done]" 'sleep 0.05 & wait; echo done; x=$(sleep 0.05 & wait; echo done); echo "x=[$x]"'
expect_c "dollar-bang is unset before any background job" 0 \
    "[unset]" 'echo "[${!-unset}]"'
expect_c "set -n reads but does not execute" 0 \
    "" 'set -n; echo never; false'
expect_c "set -b -h -m -v are accepted and shown in dollar-dash" 0 \
    "bhmv
[]" 'set -bmhv; echo $-; set +bmhv; echo "[$-]"'
run_crush -n -c 'echo never'
expect_rc "crush -n -c exits 0 without running" 0
if [ -z "$OUT" ]; then
    ok "crush -n -c prints nothing"
else
    not_ok "crush -n -c prints nothing" "stdout [$OUT]"
fi
run_crush +x -c 'echo plus-x-ok'
expect_out_contains "crush +x cluster is accepted" "plus-x-ok"
printf 'echo one\nset -v\necho two\n' > "$WORK/verbose.sh"
run_crush "$WORK/verbose.sh"
expect_out_contains "set -v script still runs" "two"
expect_err_contains "set -v echoes later input lines" "echo two"
printf 'echo before\nif true; then\n' > "$WORK/syntax.sh"
run_crush -n "$WORK/syntax.sh"
expect_rc "crush -n reports a syntax error with status 2" 2
OUT=$(printf 'echo stdin:$1\n' | "$CRUSH_BIN" -s hello)
if [ "$OUT" = "stdin:hello" ]; then
    ok "crush -s reads commands from stdin with arguments"
else
    not_ok "crush -s reads commands from stdin with arguments" \
        "stdout [$OUT]"
fi
# Installer-style script: set -eu, trap cleanup, case on uname,
# command -v, here-doc config, die/log functions, getopts-free
# argument parsing. Output must match a POSIX sh run.
cat > "$WORK/installer.sh" <<'INSTALLER'
#!/bin/sh
set -eu
TMPD=$(mktemp -d)
cleanup() { rm -rf "$TMPD"; echo "cleanup done"; }
trap cleanup EXIT
log() { printf '[install] %s\n' "$*"; }
die() { printf 'error: %s\n' "$*" >&2; exit 1; }
PREFIX=/usr/local
while [ $# -gt 0 ]; do
    case "$1" in
        --prefix=*) PREFIX=${1#--prefix=} ;;
        -v) log "verbose" ;;
        *) die "unknown argument: $1" ;;
    esac
    shift
done
case "$(uname -s)" in
    Linux|Darwin) OS=$(uname -s) ;;
    *) die "unsupported OS" ;;
esac
command -v cat >/dev/null 2>&1 || die "cat missing"
mkdir -p "$TMPD/etc"
cat > "$TMPD/etc/app.conf" <<EOF
prefix=$PREFIX
os=$OS
EOF
cat "$TMPD/etc/app.conf"
hash -r
log "done"
INSTALLER
run_crush "$WORK/installer.sh" --prefix=/opt/app -v
expect_rc "installer-style script exits 0" 0
expect_out_contains "installer-style script writes its config" \
    "prefix=/opt/app"
expect_out_contains "installer-style script cleans up via trap" \
    "cleanup done"
rm -f "$WORK/verbose.sh" "$WORK/syntax.sh" "$WORK/installer.sh"

# ------------------------------------------------------------------ #
echo "# POSIX conformance regressions (yash round 2)"
# ------------------------------------------------------------------ #
OUT=$(printf 'echo "[$1][$2]"\n' | "$CRUSH_BIN" -s -- a b)
if [ "$OUT" = "[a][b]" ]; then
    ok "posix: -s -- args are positional parameters"
else
    not_ok "posix: -s -- args are positional parameters" "stdout [$OUT]"
fi
OUT=$(printf 'fi\necho reached\n' | "$CRUSH_BIN" -i +m 2>/dev/null)
if [ "$OUT" = "reached" ]; then
    ok "posix: -i on a pipe spares interactive shell after syntax error"
else
    not_ok "posix: -i on a pipe spares interactive shell" "stdout [$OUT]"
fi
expect_c "posix: readonly prefix assignment kills non-interactive shell" \
    2 "" 'readonly a=1; a=2 echo hi; echo not'
expect_c "posix: syntax error kills non-interactive shell" 2 "" \
    'fi; echo not'
expect_c "posix: set -o posix enables wordsplit, explicit pipefail wins" \
    0 "a
b
pipefail-on" \
    'set -o posix; x="a b"; printf "%s\n" $x; set -o pipefail; false | true; echo pipefail-$([ $? -ne 0 ] && echo on || echo off)'
expect_c "posix: bare set lists variables in posix mode" 0 \
    "posixvar='shown'" \
    'set -o posix; posixvar=shown; set | grep "^posixvar="'
expect_c "posix: alias print escapes single quotes" 0 \
    "q='echo '\''hi'\'''" "alias q=\"echo 'hi'\"; alias q"
expect_c "posix: recursive alias with trailing blank" 0 "% echo % !" \
    "alias echo='echo % ' e='echo echo'
e !"
expect_c "posix: tilde uses unexported HOME and strips trailing slash" 0 \
    "/foo/bar/x" 'HOME=/foo/bar/; echo ~/x'
expect_c "posix: getopts unsets OPTARG for flag options" 0 "unset" \
    'getopts a o -a; echo "${OPTARG-un}${OPTARG-set}"'
expect_c "posix: umask symbolic multiple ops and copy" 0 "0007" \
    'umask 077; umask u=rwx,g=u,o=; umask'
expect_c "posix: dollar-single-quote escapes" 0 "a	b" \
    "printf '%s\n' \$'a\\tb'"
expect_c "posix: declaration utility assignment does not split" 0 \
    "1 * 2" 'a="1 * 2"; export A=$a; sh -c '\''printf "%s\n" "$A"'\'''
expect_c "posix: PATH empty hides substitutive echo but not read" 0 \
    "rc=127
got" 'set -o posix; PATH= echo hi 2>/dev/null; rc=$?; PATH=/usr/bin:/bin; echo rc=$rc; printf "got\n" | { IFS= read -r v; echo "$v"; }'
expect_c "posix: function overrides command builtin" 0 \
    "function overrides command" \
    'command() { echo function overrides command; }; command XXX'
expect_c "posix: line-wise alias in -c text" 0 "" \
    'alias false=:
false'
expect_c "posix: trap numeric operand resets" 0 "alive" \
    'trap "echo trapped" 2; trap 2; echo alive'
expect_c "posix: read escaped IFS delimiter" 0 "[A A] [B]" \
    'printf "A\\ A B\n" | { IFS=" " read a b; printf "[%s] [%s]\n" "$a" "$b"; }'
expect_c "posix: backquote quote unescape in double quotes" 0 "1" \
    'echo "`echo \"1\"`"'
expect_c "posix: redirection-only expansion does not persist" 0 "unset" \
    'unset x; <<END
${x=foo}
END
echo ${x-unset}'
run_crush -c '3</dev/null >&3; echo rc=$?'
expect_out_contains "posix: dup of unreadable fd for output fails" "rc=1"
expect_c "posix: wait unknown job is 127 without diagnostic" 0 "rc=127" \
    'exit 1 & wait $! $(($! + 100000)); echo rc=$?'
expect_c "posix: jobs are not inherited by subshells" 0 "rc=127" \
    'exit 1 & p=$!; (wait $p); echo rc=$?'
expect_c "posix: async stdin is null without job control" 0 "kept" \
    'cat & wait; echo kept'
ln -sf "$CRUSH_BIN" "$TMP/sh"
OUT=$(HOME="$TMP/nohome" "$TMP/sh" -c 'x="a b"; printf "%s\n" $x; set -o | grep "^posix"')
case "$OUT" in
    "a
b
posix"*"on"*) ok "posix: invoked as sh enables posix mode" ;;
    *) not_ok "posix: invoked as sh enables posix mode" "stdout [$OUT]" ;;
esac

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
