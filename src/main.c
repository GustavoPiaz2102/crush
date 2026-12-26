/**
 * @file main.c
 * @brief Thin entry point and the global shell state (see crush.h).
 */
#include "crush.h"

int g_last_status = 0;
int g_trace = 0;
int g_should_exit = 0;
int g_exit_code = 0;
int g_interactive = 0;
int g_invoked_as_sh = 0;
int g_login_shell = 0;
pid_t g_shell_pid = 0;
volatile sig_atomic_t g_terminate_sig = 0;

int main(int argc, char **argv)
{
    return crush_main(argc, argv);
}
