#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <sched.h>

#define STACK_SIZE (1024 * 1024)

typedef struct {
    char **argv;
    int argc;
} command_t;

typedef struct {
    char **data;
    int size;
    int cap;
} vec_t;

static int g_quiet = 0;

struct child_ctx {
    command_t *cmd;
};

static double elapsed_sec(struct timespec a, struct timespec b) {
    long sec = b.tv_sec - a.tv_sec;
    long nsec = b.tv_nsec - a.tv_nsec;
    if (nsec < 0) {
        sec--;
        nsec += 1000000000L;
    }
    return (double)sec + (double)nsec / 1e9;
}

static void vpush(vec_t *v, char *s) {
    if (v->size == v->cap) {
        v->cap = v->cap ? v->cap * 2 : 16;
        v->data = realloc(v->data, v->cap * sizeof(char *));
    }
    v->data[v->size++] = s;
}

static char *substr(const char *s, size_t len) {
    char *p = malloc(len + 1);
    if (!p) return NULL;
    memcpy(p, s, len);
    p[len] = '\0';
    return p;
}

static vec_t tokenize(const char *line) {
    vec_t v = {0};
    const char *p = line;
    while (*p) {
        while (*p && isspace((unsigned char)*p)) p++;
        if (!*p) break;
        if (*p == ';') {
            vpush(&v, substr(p, 1));
            p++;
            continue;
        }
        if (*p == '\'' || *p == '"') {
            char q = *p++;
            const char *start = p;
            while (*p && *p != q) p++;
            vpush(&v, substr(start, (size_t)(p - start)));
            if (*p == q) p++;
            continue;
        }
        const char *start = p;
        while (*p && !isspace((unsigned char)*p) && *p != ';') p++;
        vpush(&v, substr(start, (size_t)(p - start)));
    }
    vpush(&v, NULL);
    return v;
}

static void free_tokens(vec_t *v) {
    for (int i = 0; i + 1 < v->size; ++i) free(v->data[i]);
    free(v->data);
    v->data = NULL;
    v->size = v->cap = 0;
}

static command_t *parse_commands(vec_t *tok, int *out_n, char **out_cmdline) {
    int n = 0;
    int cap = 8;
    command_t *arr = calloc(cap, sizeof(*arr));
    if (!arr) return NULL;

    size_t totlen = 0;
    for (int i = 0; i + 1 < tok->size; ++i) totlen += strlen(tok->data[i]) + 1;
    char *cmdline = malloc(totlen + 1);
    if (!cmdline) {
        free(arr);
        return NULL;
    }
    cmdline[0] = '\0';
    for (int i = 0; i + 1 < tok->size; ++i) {
        strcat(cmdline, tok->data[i]);
        if (i + 2 < tok->size) strcat(cmdline, " ");
    }
    if (out_cmdline) *out_cmdline = cmdline;
    else free(cmdline);

    char **argv = NULL;
    int argc = 0;
    int argc_cap = 0;

    for (int i = 0; i + 1 < tok->size; ++i) {
        char *t = tok->data[i];
        if (!strcmp(t, ";")) {
            if (argc > 0) {
                if (n == cap) {
                    cap *= 2;
                    arr = realloc(arr, cap * sizeof(*arr));
                }
                arr[n].argv = malloc((argc + 1) * sizeof(char *));
                for (int k = 0; k < argc; ++k) arr[n].argv[k] = strdup(argv[k]);
                arr[n].argv[argc] = NULL;
                arr[n].argc = argc;
                n++;
                free(argv);
                argv = NULL;
                argc = argc_cap = 0;
            }
        } else {
            if (argc == argc_cap) {
                argc_cap = argc_cap ? argc_cap * 2 : 8;
                argv = realloc(argv, argc_cap * sizeof(char *));
            }
            argv[argc++] = t;
        }
    }

    if (argc > 0) {
        if (n == cap) {
            cap *= 2;
            arr = realloc(arr, cap * sizeof(*arr));
        }
        arr[n].argv = malloc((argc + 1) * sizeof(char *));
        for (int k = 0; k < argc; ++k) arr[n].argv[k] = strdup(argv[k]);
        arr[n].argv[argc] = NULL;
        arr[n].argc = argc;
        n++;
        free(argv);
    }

    *out_n = n;
    return arr;
}

static void free_commands(command_t *arr, int n) {
    for (int i = 0; i < n; ++i) {
        for (int k = 0; k < arr[i].argc; ++k) free(arr[i].argv[k]);
        free(arr[i].argv);
    }
    free(arr);
}

static int child_fn(void *arg) {
    struct child_ctx *ctx = (struct child_ctx *)arg;
    command_t *cmd = ctx->cmd;

    execvp(cmd->argv[0], cmd->argv);
    if (errno == ENOENT) {
        printf("Command not found\n");
    } else {
        perror("execvp");
    }
    _exit(127);
}

static int run_command(command_t *cmd, const char *cmdline, int *out_status) {
    if (cmd->argc == 0) {
        *out_status = 0;
        return 0;
    }

    if (strcmp(cmd->argv[0], "cd") == 0) {
        const char *dir = cmd->argc >= 2 ? cmd->argv[1] : getenv("HOME");
        if (!dir) dir = "/";
        int rc = chdir(dir);
        if (rc != 0) perror("cd");
        *out_status = (rc == 0) ? 0 : 1;
        return 0;
    }

    if (strcmp(cmd->argv[0], "exit") == 0) {
        exit(0);
    }

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    void *stack = malloc(STACK_SIZE);
    if (!stack) {
        perror("malloc");
        *out_status = 1;
        return -1;
    }
    void *stack_top = (char *)stack + STACK_SIZE;

    struct child_ctx ctx = { .cmd = cmd };

    int flags = SIGCHLD;
    pid_t pid = clone(child_fn, stack_top, flags, &ctx);
    if (pid < 0) {
        perror("clone");
        free(stack);
        *out_status = 1;
        return -1;
    }

    int status;
    if (waitpid(pid, &status, 0) < 0) {
        perror("waitpid");
        free(stack);
        *out_status = 1;
        return -1;
    }

    clock_gettime(CLOCK_MONOTONIC, &t1);
    double dt = elapsed_sec(t0, t1);

    if (WIFEXITED(status)) {
        int code = WEXITSTATUS(status);
        if (!g_quiet) {
            printf("exit=%d, time=%.6f s — %s\n", code, dt, cmdline);
        }
        *out_status = code;
    } else if (WIFSIGNALED(status)) {
        int sig = WTERMSIG(status);
        if (!g_quiet) {
            printf("signal=%d, time=%.6f s — %s\n", sig, dt, cmdline);
        }
        *out_status = 128 + sig;
    } else {
        *out_status = 1;
    }

    free(stack);
    return 0;
}

static int run_proc_clone_mode(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "Usage: %s --proc-clone <program> [args...]\n", argv[0]);
        return 2;
    }

    command_t cmd = {
        .argv = &argv[2],
        .argc = argc - 2
    };

    void *stack = malloc(STACK_SIZE);
    if (!stack) {
        perror("malloc");
        return 1;
    }
    void *stack_top = (char *)stack + STACK_SIZE;

    struct child_ctx ctx = { .cmd = &cmd };

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    int flags = SIGCHLD;
    pid_t pid = clone(child_fn, stack_top, flags, &ctx);
    if (pid < 0) {
        perror("clone");
        free(stack);
        return 1;
    }

    int status = 0;
    if (waitpid(pid, &status, 0) < 0) {
        perror("waitpid");
        free(stack);
        return 1;
    }

    clock_gettime(CLOCK_MONOTONIC, &t1);
    double dt = elapsed_sec(t0, t1);

    if (WIFEXITED(status)) {
        int code = WEXITSTATUS(status);
        printf("clone: pid=%d exit=%d time=%.6f s\n", pid, code, dt);
        free(stack);
        return code;
    }
    if (WIFSIGNALED(status)) {
        int sig = WTERMSIG(status);
        printf("clone: pid=%d signaled=%d time=%.6f s\n", pid, sig, dt);
        free(stack);
        return 128 + sig;
    }

    printf("clone: pid=%d status=0x%x time=%.6f s\n", pid, status, dt);
    free(stack);
    return 1;
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "--proc-clone") == 0) {
        return run_proc_clone_mode(argc, argv);
    }

    g_quiet = !isatty(STDIN_FILENO);

    if (g_quiet) {
        setvbuf(stdin, NULL, _IONBF, 0);
    }

    char *line = NULL;
    size_t cap = 0;

    for (;;) {
        if (!g_quiet) {
            printf("vtsh> ");
            fflush(stdout);
        }

        ssize_t n = getline(&line, &cap, stdin);
        if (n < 0) {
            if (!g_quiet) printf("\n");
            break;
        }
        if (n == 0) continue;
        if (line[n - 1] == '\n') line[n - 1] = '\0';

        vec_t tok = tokenize(line);
        if (tok.size <= 1) {
            free_tokens(&tok);
            continue;
        }

        int ncmd = 0;
        char *cmdline = NULL;
        command_t *arr = parse_commands(&tok, &ncmd, &cmdline);
        free_tokens(&tok);
        if (!arr || ncmd == 0) {
            free(cmdline);
            continue;
        }

        int last_status = 0;
        for (int i = 0; i < ncmd; ++i) {
            run_command(&arr[i], cmdline, &last_status);
        }

        free_commands(arr, ncmd);
        free(cmdline);
    }

    free(line);
    return 0;
}