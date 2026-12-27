/* log_race one|three|noappend [linii] (C7, pasul 4): 4 procese scriu linii de 200 de octeti pe fd 2.
 *   one       un write pe linie
 *   three     linia facuta din 3 fprintf(stderr)
 *   noappend  un write pe linie, dar fiecare proces deschide singur ./race.out fara O_APPEND
 * O linie buna: "<proces> <numar> xxx...x|" */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define PROCS 4
#define LINE  200

static int child(int id, const char *mode, long lines)
{
    int fd = STDERR_FILENO;
    if (strcmp(mode, "noappend") == 0) {
        fd = open("race.out", O_WRONLY | O_CLOEXEC);
        if (fd == -1) {
            perror("race.out");
            return 1;
        }
    }
    char fill[LINE + 1];
    memset(fill, 'x', LINE);
    for (long i = 0; i < lines; i++) {
        char head[32], line[LINE + 1];
        int h = snprintf(head, sizeof head, "%d %07ld ", id, i);
        int pad = LINE - h - 2;
        if (strcmp(mode, "three") == 0) {
            fprintf(stderr, "%s", head);
            fprintf(stderr, "%.*s", pad, fill);
            fprintf(stderr, "|\n");
            continue;
        }
        snprintf(line, sizeof line, "%s%.*s|\n", head, pad, fill);
        if (write(fd, line, LINE) != LINE) {
            return 1;
        }
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2 || (strcmp(argv[1], "one") != 0 && strcmp(argv[1], "three") != 0 &&
                     strcmp(argv[1], "noappend") != 0)) {
        fprintf(stderr, "usage: %s one|three|noappend [lines]\n", argv[0]);
        return 2;
    }
    long lines = argc > 2 ? atol(argv[2]) : 100000;
    for (int i = 0; i < PROCS; i++) {
        pid_t pid = fork();
        if (pid == -1) {
            perror("fork");
            return 1;
        }
        if (pid == 0) {
            _exit(child(i, argv[1], lines));
        }
    }
    int st, bad = 0;
    while (wait(&st) > 0) {
        bad |= st;
    }
    return bad != 0;
}
