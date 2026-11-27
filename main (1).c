#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

enum { MAX_LINE = 100, MAX_TOKENS = (MAX_LINE + 1) / 2 };

typedef struct {
    char *argv[MAX_TOKENS + 1];
    char *input_file;
    char *output_file;
} command_t;

static int tokenize(char *line, char *tokens[])
{
    const char *whitespace = " \t\n\r\f\v";
    char *save;
    int count = 0;

    for (char *word = strtok_r(line, whitespace, &save); word;
         word = strtok_r(NULL, whitespace, &save)) {
        tokens[count++] = word;
    }
    return count;
}

static int is_operator(const char *token)
{
    return token[1] == '\0' && strchr("<>|", token[0]) != NULL;
}

static int parse_pipeline(char *tokens[], int count, command_t commands[])
{
    int stage = 0;
    int argc = 0;

    for (int i = 0; i < count; ++i) {
        char *token = tokens[i];
        command_t *command = &commands[stage];

        if (!is_operator(token)) {
            command->argv[argc++] = token;
        } else if (token[0] == '|') {
            if (argc == 0) {
                return 0;
            }
            ++stage;
            argc = 0;
        } else {
            char **file = token[0] == '<'
                ? &command->input_file : &command->output_file;
            if (*file || i + 1 == count || is_operator(tokens[i + 1])) {
                return 0;
            }
            *file = tokens[++i];
        }
    }

    return argc > 0 ? stage + 1 : 0;
}

static void connect_fd(int fd, int target)
{
    if (fd != target && dup2(fd, target) == -1) {
        perror("dup2");
        _exit(1);
    }
}

static void redirect_file(const char *path, int target, int flags)
{
    int fd = open(path, flags, 0666);
    if (fd == -1) {
        perror(path);
        _exit(1);
    }
    connect_fd(fd, target);
    if (fd != target) {
        close(fd);
    }
}

static void close_extra_fds(void)
{
#ifdef SYS_close_range
    if (syscall(SYS_close_range, 3U, UINT_MAX, 0U) == 0) {
        return;
    }
#endif
    long limit = sysconf(_SC_OPEN_MAX);
    if (limit == -1) {
        perror("sysconf");
        _exit(1);
    }
    for (int fd = 3; fd < limit; ++fd) {
        close(fd);
    }
}

static _Noreturn void run_command(const command_t *command, int input, int output,
                        int unused_read_end)
{
    if (input != -1) {
        connect_fd(input, STDIN_FILENO);
        close(input);
    }
    if (output != -1) {
        connect_fd(output, STDOUT_FILENO);
        close(output);
    }
    if (unused_read_end != -1) {
        close(unused_read_end);
    }

    if (command->input_file) {
        redirect_file(command->input_file, STDIN_FILENO, O_RDONLY);
    }
    if (command->output_file) {
        redirect_file(command->output_file, STDOUT_FILENO,
                      O_WRONLY | O_CREAT | O_TRUNC);
    }

    close_extra_fds();

    execve(command->argv[0], command->argv, environ);
    int status = errno == ENOENT ? 127 : 126;
    perror(command->argv[0]);
    _exit(status);
}

static void run_pipeline(const command_t commands[], int count)
{
    pid_t children[MAX_TOKENS];
    int statuses[MAX_TOKENS];
    int started = 0;
    int input = -1;

    for (int i = 0; i < count; ++i) {
        int next[2] = {-1, -1};
        if (i + 1 < count && pipe(next) == -1) {
            perror("pipe");
            break;
        }

        pid_t child = fork();
        if (child == 0) {
            run_command(&commands[i], input, next[1], next[0]);
        }
        if (child == -1) {
            perror("fork");
        }
        if (next[1] != -1) {
            close(next[1]);
        }
        if (child == -1) {
            if (next[0] != -1) {
                close(next[0]);
            }
            break;
        }

        if (input != -1) {
            close(input);
        }
        input = next[0];
        children[started++] = child;
    }

    if (input != -1) {
        close(input);
    }

    for (int i = 0; i < started; ++i) {
        int status;
        pid_t result;
        do {
            result = waitpid(children[i], &status, 0);
        } while (result == -1 && errno == EINTR);

        if (result == -1) {
            perror("waitpid");
            statuses[i] = -1;
        } else if (WIFEXITED(status)) {
            statuses[i] = WEXITSTATUS(status);
        } else {
            statuses[i] = 128 + WTERMSIG(status);
        }
    }
    for (int i = 0; i < started; ++i) {
        if (statuses[i] != -1) {
            printf("exit status: %d\n", statuses[i]);
        }
    }
}

static void parse_and_run_command(char *line)
{
    char *tokens[MAX_TOKENS];
    int count = tokenize(line, tokens);
    if (count == 1 && strcmp(tokens[0], "exit") == 0) {
        exit(0);
    }

    command_t commands[MAX_TOKENS] = {0};
    int stages = parse_pipeline(tokens, count, commands);
    if (stages == 0) {
        fprintf(stderr, "Invalid command\n");
        return;
    }
    run_pipeline(commands, stages);
}

int main(void)
{
    char line[MAX_LINE + 2];

    // A child that reads from stdin must see the bytes after the current line.
    setvbuf(stdin, NULL, _IONBF, 0);
    for (;;) {
        fputs("> ", stdout);
        fflush(stdout);
        if (!fgets(line, sizeof line, stdin)) {
            break;
        }
        if (!strchr(line, '\n') && strlen(line) > MAX_LINE) {
            int ch;
            do {
                ch = getchar();
            } while (ch != '\n' && ch != EOF);
            fprintf(stderr, "Invalid command\n");
            continue;
        }
        parse_and_run_command(line);
    }
    return 0;
}
