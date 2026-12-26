/**
 * @file repl.c
 * @brief CLI parsing, signals, REPL loop, -c mode (see repl.h).
 *
 * Positional parameters live in posix.c (pos_set/pos_push);
 * crush_main() seeds them from the script/-c arguments: the
 * script path (or the name after a -c command) is $0 and the
 * remaining arguments are $1..$n.
 */
#include "crush.h"
#include "configurator.h"
#include <signal.h>
#include <time.h>

/* Terminal integration + greeting are declared in prompt.h;
 * their toggles live in g_cfg (config.c). */


/* ------------------------------------------------------------------ */
/* Help / version                                                      */
/* ------------------------------------------------------------------ */

void print_version(FILE *out)
{
    fprintf(out, "%s %s — %s\n", CRUSH_NAME, CRUSH_VERSION, CRUSH_TAGLINE);
}

static void print_usage(FILE *out)
{
    fprintf(out,
        "Usage: %s [--trace] [--no-config] [-euxnv]\n"
        "       %s config\n"
        "       %s [--trace] [-euxnv] -c 'command' [name [args...]]\n"
        "       %s [--trace] [-euxnv] script.crush [args...]\n"
        "       %s --help | --version\n",
        CRUSH_NAME, CRUSH_NAME, CRUSH_NAME, CRUSH_NAME, CRUSH_NAME);
}

void print_help(FILE *out)
{
    print_version(out);
    fputc('\n', out);
    print_usage(out);
    fprintf(out,
        "\n"
        "Subcommands:\n"
        "  config         interactive personalisation manager: themes,\n"
        "                 prompt presets and extras, with live preview;\n"
        "                 Enter applies and saves, r removes\n"
        "\n"
        "Options:\n"
        "  -c 'command'   run one command string, then exit with its status;\n"
        "                 the next argument becomes $0, the rest $1..$n\n"
        "  -e -u -x       errexit / nounset / xtrace, as in `set -e` etc.;\n"
        "                 combinable, also -C -f -a -b -m -n -v,\n"
        "                 -o name, -s (read stdin) and +x-style\n"
        "                 clusters to turn an option off\n"
        "  --trace        narrate fork/pipe/dup2/execvp on stderr\n"
        "  --no-config    ignore config.json and startup.crush\n"
        "  -h, --help     show this help\n"
        "  -V, --version  show the version\n"
        "\n"
        "With no arguments crush is an interactive shell when stdin is a\n"
        "terminal; otherwise it reads commands from stdin without a prompt.\n"
        "A script argument runs that file; extra arguments are $1..$n\n"
        "($0 is the script path, $# the count, $@ all of them).\n"
        "\n"
        "Configuration: ~/.config/crush/config.json (declarative) and\n"
        "~/.config/crush/startup.crush (startup script, interactive\n"
        "only; the legacy config.crush name is migrated automatically).\n"
        "Environment: CRUSH_CONFIG_DIR, XDG_CONFIG_HOME, CRUSH_NO_CONFIG,\n"
        "CRUSH_ICONS, CRUSH_DISTRO.\n"
        "Type 'help' inside crush for the builtin list.\n");
}

/* ------------------------------------------------------------------ */
/* Argument parsing                                                    */
/* ------------------------------------------------------------------ */

int crush_parse_args(int argc, char **argv, CrushOptions *out)
{
    memset(out, 0, sizeof(*out));

    int i = 1;
    for (; i < argc; i++) {
        const char *arg = argv[i];
        if (strcmp(arg, "--") == 0) {
            i++;
            break; /* next argument is the script, even if dashed */
        }
        if (strcmp(arg, "--trace") == 0) {
            out->trace = 1;
            continue;
        }
        if (strcmp(arg, "--no-config") == 0) {
            setenv("CRUSH_NO_CONFIG", "1", 1);
            continue;
        }
        if (strcmp(arg, "--help") == 0) {
            out->show_help = 1;
            continue;
        }
        if (strcmp(arg, "--version") == 0) {
            out->show_version = 1;
            continue;
        }
        if ((arg[0] == '-' || arg[0] == '+') && arg[1] != '\0' &&
            strcmp(arg, "-") != 0) {
            /* Short-option cluster: -e -u -x -C -f -a -b -m
             * -n -v, -o name, -c command, -s, -h, -V;
             * combinable as in -eu, -ec. A '+' cluster turns
             * options off, as in `sh +x script`. */
            int on = arg[0] == '-';
            int bad = 0;
            int consumed_next = 0;
            for (const char *p = arg + 1; *p && !bad; p++) {
                switch (*p) {
                case 'e': out->errexit = on; break;
                case 'u': out->nounset = on; break;
                case 'x': out->xtrace = on; break;
                case 'C':
                    shell_option_set(OPT_NOCLOBBER, on);
                    break;
                case 'f':
                    shell_option_set(OPT_NOGLOB, on);
                    break;
                case 'a':
                    shell_option_set(OPT_ALLEXPORT, on);
                    break;
                case 'b':
                    shell_option_set(OPT_NOTIFY, on);
                    break;
                case 'm':
                    shell_option_set(OPT_MONITOR, on);
                    break;
                case 'n':
                    shell_option_set(OPT_NOEXEC, on);
                    break;
                case 'v':
                    shell_option_set(OPT_VERBOSE, on);
                    break;
                case 's':
                    if (on) out->read_stdin = 1;
                    break;
                case 'h':
                    if (on) out->show_help = 1;
                    else shell_option_set(OPT_HASHALL, 0);
                    break;
                case 'V': out->show_version = 1; break;
                case 'o': {
                    const char *name = p[1] ? p + 1 : NULL;
                    if (!name && i + 1 < argc) {
                        name = argv[i + 1];
                        consumed_next = 1;
                    }
                    ShellOption opt;
                    if (!name ||
                        shell_option_from_name(name, &opt) < 0) {
                        fprintf(stderr,
                                "crush: unknown option '%s'\n",
                                name ? name : "-o");
                        bad = 1;
                    } else {
                        shell_option_set(opt, on);
                    }
                    p += strlen(p) - 1;
                    break;
                }
                case 'c': {
                    /* The command is the rest of this argument
                     * or the next argument. */
                    const char *command = p[1] ? p + 1 : NULL;
                    int cmd_index = i;
                    if (!command) {
                        if (i + 1 >= argc) {
                            fprintf(stderr, "crush: -c requires "
                                            "a command argument\n");
                            print_usage(stderr);
                            return -1;
                        }
                        command = argv[i + 1];
                        cmd_index = i + 1;
                        consumed_next = 1;
                    }
                    out->command = command;
                    /* POSIX: first argument after the command
                     * is $0, the rest are $1..$n. script_argv
                     * points just past $0, so crush_main()
                     * recovers $0 as script_argv[-1]. */
                    if (cmd_index + 1 < argc) {
                        out->script_argv = &argv[cmd_index + 2];
                        out->script_argc =
                            argc - (cmd_index + 2);
                    }
                    i = argc; /* everything else is positional */
                    p += strlen(p) - 1;
                    break;
                }
                default:
                    fprintf(stderr, "crush: unknown option '-%c'\n",
                            *p);
                    bad = 1;
                    break;
                }
            }
            if (bad) {
                print_usage(stderr);
                return -1;
            }
            if (out->command)
                break;
            if (out->read_stdin) {
                out->script_argv = &argv[i + 1];
                out->script_argc = argc - (i + 1);
                i = argc;
                break;
            }
            i += consumed_next;
            continue;
        }
        break; /* script path (or "-" for stdin) */
    }

    if (!out->command && !out->read_stdin && i < argc) {
        out->script_path = argv[i];
        out->script_argv = &argv[i + 1];
        out->script_argc = argc - (i + 1);
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Signals                                                             */
/* ------------------------------------------------------------------ */

static void on_sigchld(int sig)
{
    g_child_died = 1; /* the loop does the real work: jobs_reap() */
    /* A CHLD trap, if any, runs at the next command boundary in
     * addition to reaping; noting it here is async-signal-safe. */
    trap_note_signal(sig);
}

/* g_terminate_sig (crush.h) is set by the handler below. */

static void on_terminate(int sig)
{
    g_terminate_sig = sig;
}

/* 1 when the user has a trap (action or ignore) on this signal:
 * its disposition is theirs, and installing the shell's defaults
 * must not overwrite it. */
static int signal_is_trapped(int sig)
{
    const Trap *trap = trap_get(sig);
    return trap && trap->state != TRAP_DEFAULT;
}

void shell_restore_signal(int sig)
{
    if (sig == SIGCHLD)
        return; /* the job reaper owns SIGCHLD */
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    if (g_interactive &&
        (sig == SIGINT || sig == SIGQUIT || sig == SIGTSTP))
        sa.sa_handler = SIG_IGN;
    else if (g_interactive && (sig == SIGHUP || sig == SIGTERM))
        sa.sa_handler = on_terminate; /* graceful exit, history saved */
    else
        sa.sa_handler = SIG_DFL;
    sigaction(sig, &sa, NULL);
}

void shell_install_signals(void)
{
    /* The shell itself must survive Ctrl-C/Ctrl-\/Ctrl-Z, in
     * scripts too; children reset these to SIG_DFL in
     * exec_pipeline(). A signal the user has trapped keeps the
     * trap's disposition instead. (trap - SIG is different: it
     * restores the default, via shell_restore_signal().) */
    struct sigaction ign;
    memset(&ign, 0, sizeof(ign));
    ign.sa_handler = SIG_IGN;
    sigemptyset(&ign.sa_mask);
    static const int ignored[] = { SIGINT, SIGQUIT, SIGTSTP };
    for (size_t i = 0; i < sizeof(ignored) / sizeof(ignored[0]); i++)
        if (!signal_is_trapped(ignored[i]))
            sigaction(ignored[i], &ign, NULL);

    struct sigaction chld;
    memset(&chld, 0, sizeof(chld));
    chld.sa_handler = on_sigchld;
    sigemptyset(&chld.sa_mask);
    chld.sa_flags = SA_RESTART; /* don't break the editor's read() */
    sigaction(SIGCHLD, &chld, NULL);

    if (g_interactive) {
        /* No SA_RESTART (shell_restore_signal leaves sa_flags 0):
         * the editor's read() must wake up so the REPL can save
         * history and exit with 128 + signal. In script/-c mode
         * these keep their default disposition. */
        static const int terminate[] = { SIGHUP, SIGTERM };
        for (size_t i = 0;
             i < sizeof(terminate) / sizeof(terminate[0]); i++)
            if (!signal_is_trapped(terminate[i]))
                shell_restore_signal(terminate[i]);
    }
}

/* ------------------------------------------------------------------ */
/* Execution modes                                                     */
/* ------------------------------------------------------------------ */

static double now_seconds(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static int is_blank_line(const char *s)
{
    for (; *s; s++)
        if (*s != ' ' && *s != '\t' && *s != '\n' && *s != '\r')
            return 0;
    return 1;
}

int run_command_string(const char *command)
{
    if (!command)
        return CRUSH_EXIT_ERROR;
    if (shell_option_get(OPT_VERBOSE)) {
        fputs(command, stderr);
        size_t len = strlen(command);
        if (len == 0 || command[len - 1] != '\n')
            fputc('\n', stderr);
        fflush(stderr);
    }
    /* run_line() parses the whole string as one program, so
     * multi-line -c text with compounds and here-docs works. */
    int status = run_line(command);
    if (g_should_exit)
        return g_exit_code;
    return status;
}

/** `crush -`: commands from stdin, no prompt, with the same
 *  continuation rules as a script file. */
static int run_stdin_script(void)
{
    int status = run_script_stream(stdin);
    if (g_should_exit)
        return g_exit_code;
    return status;
}

int run_repl(void)
{
    double last_duration = 0; /* 0 before the first command */
    int eof_warned = 0;
    int exit_warned = 0;

    if (g_interactive) {
        char *greeting = crush_greeting_line();
        if (greeting) {
            printf("%s\n", greeting);
            free(greeting);
        }
    }

    for (;;) {
        if (g_terminate_sig)
            return 128 + g_terminate_sig;
        if (g_should_exit)
            return g_exit_code;

        /* Report finished background jobs before the prompt, never
         * in the middle of a line being edited. Trap actions
         * also run here, at a command boundary. */
        jobs_reap(1);
        trap_run_pending();
        if (g_should_exit)
            return g_exit_code;

        char *prompt = build_prompt(last_duration);
        /* OSC 7 + OSC 133;A + title; the editor adds OSC 133;B
         * after printing the prompt. No-ops when integration is
         * off or stdout is not a terminal. */
        crush_terminal_before_prompt();
        EditorResult result = EDITOR_OK;
        char *line = editor_readline(prompt, &result);
        free(prompt);

        if (result == EDITOR_EOF) {
            free(line);
            if (g_terminate_sig)
                return 128 + g_terminate_sig;
            if (g_interactive && !eof_warned &&
                jobs_active_count() > 0) {
                fprintf(stderr,
                        "crush: there are running jobs; "
                        "Ctrl-D again to exit anyway\n");
                eof_warned = 1;
                continue;
            }
            if (g_interactive && isatty(STDOUT_FILENO))
                printf("exit\n");
            return g_last_status;
        }
        if (result == EDITOR_INTERRUPTED) {
            free(line);
            g_last_status = 130; /* 128 + SIGINT */
            last_duration = 0;
            eof_warned = 0;
            continue;
        }
        eof_warned = 0;
        if (is_blank_line(line)) {
            free(line);
            continue; /* keep status/duration for the next prompt */
        }
        if (g_interactive)
            history_add(line); /* before running: `history` sees itself */
        crush_terminal_command_start(); /* OSC 133;C */
        double start = now_seconds();
        run_line(line);
        last_duration = now_seconds() - start;
        crush_terminal_command_done(g_last_status); /* OSC 133;D;n */
        free(line);
        if (g_terminate_sig)
            return 128 + g_terminate_sig;
        if (g_should_exit) {
            /* Like bash: warn once about running jobs, exit on the
             * second `exit` (any other line re-arms the warning). */
            jobs_reap(0);
            if (g_interactive && !exit_warned &&
                jobs_active_count() > 0) {
                fprintf(stderr,
                        "crush: there are running jobs; "
                        "exit again to exit anyway\n");
                exit_warned = 1;
                g_should_exit = 0;
                continue;
            }
            return g_exit_code;
        }
        exit_warned = 0;
    }
}

/* ------------------------------------------------------------------ */
/* Whole-program entry                                                 */
/* ------------------------------------------------------------------ */

int crush_main(int argc, char **argv)
{
    g_shell_pid = getpid();
    g_last_status = 0;
    g_should_exit = 0;
    g_exit_code = 0;

    CrushOptions opts;
    if (crush_parse_args(argc, argv, &opts) != 0)
        return CRUSH_EXIT_ERROR;
    if (opts.show_help) {
        print_help(stdout);
        return CRUSH_EXIT_OK;
    }
    if (opts.show_version) {
        print_version(stdout);
        return CRUSH_EXIT_OK;
    }

    g_interactive = !opts.command && !opts.script_path &&
                    !opts.read_stdin && isatty(STDIN_FILENO);

    /* Variable table before config, so startup.crush sees the
     * imported environment and its assignments are shell
     * variables. Positional parameters: script path or the
     * name after -c is $0, the rest $1..$n. */
    var_init_from_environ();
    if (opts.command) {
        const char *name0 = opts.script_argv
                                ? opts.script_argv[-1]
                                : (argc > 0 ? argv[0] : CRUSH_NAME);
        pos_set(name0, opts.script_argv, opts.script_argc);
    } else if (opts.script_path) {
        pos_set(opts.script_path, opts.script_argv,
                opts.script_argc);
    } else if (opts.read_stdin) {
        pos_set(argc > 0 ? argv[0] : CRUSH_NAME,
                opts.script_argv, opts.script_argc);
    } else {
        pos_set(argc > 0 ? argv[0] : CRUSH_NAME, NULL, 0);
    }
    if (opts.errexit) shell_option_set(OPT_ERREXIT, 1);
    if (opts.nounset) shell_option_set(OPT_NOUNSET, 1);
    if (opts.xtrace) shell_option_set(OPT_XTRACE, 1);

    /* Signals before config: startup.crush runs commands, and a
     * Ctrl-C there must not kill the shell. */
    shell_install_signals();

    config_load(); /* resets to defaults, applies JSON, runs script */
    if (opts.trace)
        g_trace = 1; /* CLI --trace wins over the config file */
    g_last_status = 0; /* clean slate: startup failures don't
                          colour the first prompt */
    if (!g_interactive)
        g_should_exit = 0; /* an interactive startup `exit` is
                              honoured by run_repl() instead */

    int status;
    if (opts.script_path && strcmp(opts.script_path, "config") == 0) {
        /* `crush config`: personalisation manager. config.json is
         * already loaded above; startup.crush did not run because
         * this is not an interactive session (g_interactive is 0
         * whenever a script path is present). A script literally
         * named "config" can still run as ./config. */
        if (opts.script_argc > 0) {
            fprintf(stderr, "crush: config takes no arguments\n");
            print_usage(stderr);
            status = CRUSH_EXIT_ERROR;
        } else {
            status = configurator_run();
        }
    } else if (opts.command) {
        status = run_command_string(opts.command);
    } else if (opts.read_stdin) {
        status = run_stdin_script();
    } else if (opts.script_path) {
        if (strcmp(opts.script_path, "-") == 0)
            status = run_stdin_script();
        else
            status = run_script_file(opts.script_path);
        if (g_should_exit)
            status = g_exit_code;
    } else if (g_interactive) {
        editor_init();
        history_load();
        status = run_repl();
        history_save(); /* persist even when exiting via `exit` */
        history_free();
        editor_shutdown();
    } else {
        status = run_repl(); /* piped stdin: editor falls to getline,
                                no prompt, no history */
    }

    /* The EXIT trap runs exactly once on every shell-exit
     * path (not for --help/--version, handled above, and not
     * for the configurator, which ran no shell program). Its
     * `exit n`, if any, replaces the status. */
    int is_configurator = opts.script_path &&
                          strcmp(opts.script_path, "config") == 0;
    if (!is_configurator)
        status = trap_run_exit(status);

    jobs_free_all();
    alias_free_all();
    function_free_all();
    trap_free_all();
    var_free_all();
    config_free();
    return status;
}
