/*
 * brewsup - minimal supervisor. Spawns the controller and the dashboard,
 * and restarts either one within 100 ms if it exits or is killed.
 * brewsim and brewsafety are started by the boot script, not by brewsup,
 * so the safety chain never depends on this process.
 *
 * Copyright (c) 2026 FRONTIERA SpA. Licensed under the Apache License 2.0.
 */
#include <errno.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/wait.h>

extern char **environ;

typedef struct { const char *name; char *const *argv; pid_t pid; unsigned restarts; } child_t;

static char *ctl_argv[] = { "brewctl", NULL };
static char *web_argv[] = { "brewweb", NULL };
static child_t kids[] = {
    { "brewctl", ctl_argv, 0, 0 },
    { "brewweb", web_argv, 0, 0 },
};
#define NKIDS (sizeof(kids) / sizeof(kids[0]))

static void start(child_t *k)
{
    char path[256];
    snprintf(path, sizeof(path), "%s", k->name);
    if (posix_spawnp(&k->pid, path, NULL, NULL, k->argv, environ) != 0) {
        fprintf(stderr, "brewsup: spawn %s failed: %s\n", k->name, strerror(errno));
        k->pid = 0;
        return;
    }
    printf("brewsup: started %s pid %d (restart #%u)\n", k->name, k->pid, k->restarts);
    fflush(stdout);
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    for (size_t i = 0; i < NKIDS; i++) start(&kids[i]);
    for (;;) {
        int status;
        pid_t pid = waitpid(-1, &status, 0);
        if (pid == -1) {
            if (errno == ECHILD) { sleep(1); for (size_t i = 0; i < NKIDS; i++) if (!kids[i].pid) start(&kids[i]); }
            continue;
        }
        for (size_t i = 0; i < NKIDS; i++) {
            if (kids[i].pid != pid) continue;
            if (WIFSIGNALED(status))
                printf("brewsup: %s pid %d killed by signal %d\n", kids[i].name, pid, WTERMSIG(status));
            else
                printf("brewsup: %s pid %d exited %d\n", kids[i].name, pid, WEXITSTATUS(status));
            kids[i].restarts++;
            struct timespec d = { 0, 100000000 };
            nanosleep(&d, NULL);
            start(&kids[i]);
        }
    }
}
