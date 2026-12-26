/**
 * @file repl.c
 * @brief CLI parsing, signals, REPL loop, -c mode (see repl.h).
 *
 * Positional parameters: the script path (or the name after a -c
 * command) is $0, the remaining arguments are $1..$n, $# is their
 * count and $@/$* join them. They are exposed to the expander via
 * the globals below (declared in expand.h).
 */
#include "crush.h"
#include "configurator.h"
#include <signal.h>
#include <time.h>

/* Terminal integration + greeting are declared in prompt.h;
 * their toggles live in g_cfg (config.c). */

/* $0 / $1..$n / $#: borrowed from argv, set by crush_parse_args(). */
char *g_script_name = NULL;       /**< $0: script path or -c name. */
char **g_script_argv = NULL;      /**< $1..$n, borrowed from argv. */
int g_script_argc = 0;            /**< $#: number of positional args. */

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
        "Usage: %s [--trace] [--no-config]\n"
        "       %s config\n"
        "       %s [--trace] -c 'command' [name [args...]]\n"
        "       %s [--trace] script.crush [args...]\n"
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
    g_script_name = argc > 0 ? argv[0] : (char *)CRUSH_NAME;
    g_script_argv = NULL;
    g_script_argc = 0;

    int i = 1;
    for (; i < argc; i++) {
        const char *arg = argv[i];
        if (strcmp(arg, "--") == 0) {
            i++;
            break; /* next argument is the script, even if dashed */
        }
        if (strcmp(arg, "--trace") == 0) {
            out->trace = 1;
        } else if (strcmp(arg, "--no-config") == 0) {
            setenv("CRUSH_NO_CONFIG", "1", 1);
        } else if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
            out->show_help = 1;
        } else if (strcmp(arg, "--version") == 0 || strcmp(arg, "-V") == 0) {
            out->show_version = 1;
        } else if (strcmp(arg, "-c") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "crush: -c requires a command argument\n");
                print_usage(stderr);
                return -1;
            }
            out->command = argv[++i];
            /* POSIX: first argument after the command is $0. */
            if (i + 1 < argc) {
                g_script_name = argv[i + 1];
                out->script_argv = &argv[i + 2];
                out->script_argc = argc - (i + 2);
            }
            break;
        } else if (arg[0] == '-' && arg[1] != '\0') {
            fprintf(stderr, "crush: unknown option '%s'\n", arg);
            print_usage(stderr);
            return -1;
        } else {
            break; /* script path */
        }
    }

    if (!out->command && i < argc) {
        out->script_path = argv[i];
        out->script_argv = &argv[i + 1];
        out->script_argc = argc - (i + 1);
        g_script_name = (char *)out->script_path;
    }
    g_script_argv = out->script_argv;
    g_script_argc = out->script_argc;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Signals                                                             */
/* ------------------------------------------------------------------ */

static void on_sigchld(int sig)
{
    (void)sig;
    g_child_died = 1; /* the loop does the real work: jobs_reap() */
}

/* g_terminate_sig (crush.h) is set by the handler below. */

static void on_terminate(int sig)
{
    g_terminate_sig = sig;
}

void shell_install_signals(void)
{
    struct sigaction ign;
    memset(&ign, 0, sizeof(ign));
    ign.sa_handler = SIG_IGN;
    sigemptyset(&ign.sa_mask);
    /* The shell itself must survive Ctrl-C/Ctrl-\/Ctrl-Z; children
     * reset these to SIG_DFL in exec_pipeline(). */
    sigaction(SIGINT, &ign, NULL);
    sigaction(SIGQUIT, &ign, NULL);
    sigaction(SIGTSTP, &ign, NULL);

    struct sigaction chld;
    memset(&chld, 0, sizeof(chld));
    chld.sa_handler = on_sigchld;
    sigemptyset(&chld.sa_mask);
    chld.sa_flags = SA_RESTART; /* don't break the editor's read() */
    sigaction(SIGCHLD, &chld, NULL);

    if (g_interactive) {
        /* No SA_RESTART: the editor's read() must wake up so the
         * REPL can save history and exit with 128 + signal. In
         * script/-c mode these keep their default disposition. */
        struct sigaction term;
        memset(&term, 0, sizeof(term));
        term.sa_handler = on_terminate;
        sigemptyset(&term.sa_mask);
        sigaction(SIGHUP, &term, NULL);
        sigaction(SIGTERM, &term, NULL);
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
    /* run_line() itself splits a multi-line string into logical
     * lines, honouring quotes and pending operators, so
     * -c 'echo "a\nb"' and -c 'true &&\necho x' work. */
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
         * in the middle of a line being edited. */
        jobs_reap(1);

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
                    isatty(STDIN_FILENO);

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

    jobs_free_all();
    alias_free_all();
    config_free();
    return status;
}
