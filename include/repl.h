/**
 * @file repl.h
 * @brief Program entry: CLI parsing, the interactive REPL, signals.
 *
 * main() is a thin wrapper over crush_main(), which wires everything
 * together: defaults -> config -> signals -> history -> one of
 * (REPL | -c command | script file) -> save history -> exit code.
 *
 * Command line:
 *
 *     crush [--trace]                 interactive shell
 *     crush [--trace] -c 'command'    run one command string
 *     crush [--trace] script.crush [args...]
 *     crush --help | --version
 *
 * Interactive means stdin is a terminal and neither -c nor a script
 * was given; only then are startup.crush (created from the template
 * or migrated from config.crush on first interactive start, see
 * config.h), history and the line editor engaged. `crush config`
 * on the command line is the script-path form above with the
 * literal path "config" (a script so named still runs as
 * ./config); it loads config.json but neither creates nor runs
 * startup.crush before the configurator opens, and the same
 * configurator is reachable from inside the shell through the
 * `crush config` builtin (builtins.h). --no-config ignores
 * config.json and startup.crush and creates neither.
 */
#ifndef CRUSH_REPL_H
#define CRUSH_REPL_H

#include <stdio.h>

/**
 * @brief Parsed command-line options.
 *
 * All pointers are borrowed from argv; nothing here is owned.
 * Zero-initialise before crush_parse_args().
 */
typedef struct {
    int trace;              /**< --trace: narrate fork/pipe/dup2/exec. */
    int show_help;          /**< --help / -h was given. */
    int show_version;       /**< --version / -V was given. */
    const char *command;    /**< -c argument, or NULL. */
    const char *script_path; /**< Script file argument, or NULL. */
    char **script_argv;     /**< Arguments after the script path,
                                 borrowed from argv; reserved for
                                 future $1..$n expansion. */
    int script_argc;        /**< Number of @ref script_argv entries. */
} CrushOptions;

/**
 * @brief Parse the shell's own command line.
 * @param argc Argument count, as passed to main().
 * @param argv Argument vector; argv[0] is the program name.
 * @param out Receives the options; zeroed first by this function.
 * @return 0 on success (inspect @p out, including help/version
 *         flags), -1 on a usage error, with the problem and a
 *         short usage already printed to stderr.
 */
int crush_parse_args(int argc, char **argv, CrushOptions *out);

/**
 * @brief Print the --help text.
 * @param out Stream to print to (stdout for --help, stderr after a
 *            usage error).
 * @note The help names startup.crush (with config.crush as the
 *       migrated legacy name), the `crush config` subcommand and
 *       its in-shell builtin form, and the CRUSH_CONFIG_DIR /
 *       XDG_CONFIG_HOME / CRUSH_NO_CONFIG / CRUSH_ICONS
 *       environment variables.
 */
void print_help(FILE *out);

/**
 * @brief Print the --version line: name, version and tagline.
 * @param out Stream to print to.
 */
void print_version(FILE *out);

/**
 * @brief Install the shell's signal dispositions.
 * @note SIGINT, SIGQUIT and SIGTSTP are ignored in the shell itself
 *       (children reset them to SIG_DFL in exec_pipeline()); the
 *       SIGCHLD handler only sets `g_child_died` so the main loop
 *       can jobs_reap() safely between lines — the mechanism that
 *       keeps background jobs from becoming zombies while still
 *       reporting their deaths promptly.
 */
void shell_install_signals(void);

/**
 * @brief Run the interactive read-eval-print loop until exit/EOF.
 * @return The shell's exit code: `g_exit_code` when the `exit`
 *         builtin ended the session, otherwise the last command's
 *         status.
 * @note Each iteration reaps/reports finished jobs, builds the
 *       prompt with the previous command's duration, reads a line
 *       through the editor, records it in history and runs it.
 *       Assumes config, signals and history are already set up.
 */
int run_repl(void);

/**
 * @brief Run a single command string (the `-c` mode).
 * @param command Command text; borrowed, may contain ;, &&, |, ...
 * @return The command's exit status, or `g_exit_code` if it ran
 *         the `exit` builtin.
 * @note Non-interactive: no prompt, no history, no startup.crush.
 */
int run_command_string(const char *command);

/**
 * @brief Whole-program entry point; main() forwards to this.
 * @param argc Argument count, as passed to main().
 * @param argv Argument vector.
 * @return Process exit code: 0/1 for --help/--version/usage
 *         outcomes, otherwise the REPL/script/-c status.
 * @note Owns the global-state lifecycle: initialises `g_shell_pid`,
 *       `g_interactive`, `g_trace`, config, signals, history and
 *       the editor, and tears them down (history_save(), frees)
 *       before returning.
 */
int crush_main(int argc, char **argv);

#endif /* CRUSH_REPL_H */
