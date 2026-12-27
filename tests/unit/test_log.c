/* Teste pentru log (C7): formatul, un singur write pe linie, trunchierea, errno, log_file */
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "log.h"

static int saved_err;
static int rx = -1;

/* SEQPACKET pastreaza limitele: un recv = exact un write */
static void capture(void)
{
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv) == 0);
    assert(dup2(sv[1], STDERR_FILENO) == STDERR_FILENO);
    close(sv[1]);
    rx = sv[0];
}

/* stderr-ul adevarat inapoi, ca sa se vada assert-urile */
static void restore(void)
{
    assert(dup2(saved_err, STDERR_FILENO) == STDERR_FILENO);
    if (rx != -1) {
        close(rx);
        rx = -1;
    }
}

/* lungimea unui write sau -1 daca nu mai e nimic */
static ssize_t next(char *buf, size_t cap)
{
    ssize_t n = recv(rx, buf, cap - 1, 0);
    if (n == -1) {
        assert(errno == EAGAIN);
        return -1;
    }
    buf[n] = '\0';
    return n;
}

static void test_format(void)
{
    char line[8192], want[128];
    time_t before = time(NULL);
    lb_log_init(LB_LOG_INFO, "worker3");
    capture();
    lb_log(LB_LOG_WARN, "backend %s DOWN after %d", "web2", 3);
    ssize_t n = next(line, sizeof line);
    char extra[64];
    ssize_t more = next(extra, sizeof extra);
    restore();

    assert(n > 0 && more == -1);
    snprintf(want, sizeof want, "Z WARN  worker3[%d] backend web2 DOWN after 3\n", (int)getpid());
    assert(strcmp(line + strlen("2026-12-27T12:03:22.117"), want) == 0);
    assert(line[10] == 'T' && line[19] == '.');

    struct tm tm;
    memset(&tm, 0, sizeof tm);
    assert(strptime(line, "%Y-%m-%dT%H:%M:%S", &tm) == line + 19);
    time_t t = timegm(&tm);
    assert(t >= before && t <= time(NULL));
}

static void test_levels(void)
{
    char line[8192];
    int seen[4];
    for (int max = LB_LOG_ERROR; max <= LB_LOG_DEBUG; max++) {
        lb_log_init((enum lb_log_level)max, "master");
        capture();
        for (int l = LB_LOG_ERROR; l <= LB_LOG_DEBUG; l++) {
            lb_log((enum lb_log_level)l, "x");
            seen[l] = next(line, sizeof line) > 0;
        }
        restore();
        for (int l = LB_LOG_ERROR; l <= LB_LOG_DEBUG; l++) {
            assert(seen[l] == (l <= max));
        }
    }

    enum lb_log_level out = LB_LOG_DEBUG;
    for (int l = LB_LOG_ERROR; l <= LB_LOG_DEBUG; l++) {
        assert(lb_log_parse_level(lb_log_level_name((enum lb_log_level)l), &out) == 0 && (int)out == l);
    }
    out = LB_LOG_WARN;
    assert(lb_log_parse_level("WARN", &out) == -1 && lb_log_parse_level("", &out) == -1);
    assert(out == LB_LOG_WARN);
}

static void test_truncate(void)
{
    static char big[3000], line[8192];
    memset(big, 'a', sizeof big - 1);
    lb_log_init(LB_LOG_INFO, "master");
    capture();
    lb_log(LB_LOG_INFO, "%s", big);
    ssize_t n = next(line, sizeof line);
    ssize_t prefix = strchr(line, ']') + 2 - line;

    /* exact cat incape, fara "...", apoi cu un octet mai mult */
    int fits = (int)(LB_LOG_LINE_MAX - prefix - 1);
    char exact[8192], over[8192];
    lb_log(LB_LOG_INFO, "%.*s", fits, big);
    ssize_t ne = next(exact, sizeof exact);
    lb_log(LB_LOG_INFO, "%.*s", fits + 1, big);
    ssize_t no = next(over, sizeof over);
    restore();

    assert(n == LB_LOG_LINE_MAX && strcmp(line + n - 5, "a...\n") == 0);
    assert(ne == LB_LOG_LINE_MAX && strcmp(exact + ne - 5, "aaaa\n") == 0);
    assert(no == LB_LOG_LINE_MAX && strcmp(over + no - 5, "a...\n") == 0);
}

static void test_one_line(void)
{
    char line[8192];
    lb_log_init(LB_LOG_INFO, "master");
    capture();
    lb_log(LB_LOG_INFO, "a%sb", "\nERROR fake\r\x1b[31m");
    next(line, sizeof line);
    restore();
    assert(strcmp(strchr(line, ']') + 2, "a ERROR fake  [31mb\n") == 0);
}

static void test_errno(void)
{
    lb_log_init(LB_LOG_INFO, "master");
    int fd = open("/dev/full", O_WRONLY | O_CLOEXEC);
    assert(fd != -1);
    assert(dup2(fd, STDERR_FILENO) == STDERR_FILENO);
    close(fd);
    /* write-ul din lb_log pica cu ENOSPC */
    errno = ECONNREFUSED;
    lb_log(LB_LOG_ERROR, "x");
    int e = errno;
    errno = ECONNREFUSED;
    lb_log(LB_LOG_DEBUG, "x");
    int e2 = errno;
    restore();
    assert(e == ECONNREFUSED && e2 == ECONNREFUSED);
}

static void run_child(void)
{
    pid_t pid = fork();
    assert(pid != -1);
    if (pid == 0) {
        execl("/bin/sh", "sh", "-c", "echo from-child >&2", (char *)NULL);
        _exit(127);
    }
    int st;
    assert(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);
}

static void test_file(void)
{
    char dir[] = "/tmp/lb_test_log.XXXXXX";
    char path[64], buf[4096];
    assert(mkdtemp(dir) != NULL);
    snprintf(path, sizeof path, "%s/lb.log", dir);
    FILE *f = fopen(path, "we");
    assert(f != NULL && fputs("old line\n", f) >= 0 && fclose(f) == 0);

    lb_log_init(LB_LOG_INFO, "master");
    int free_fd = dup(0);
    close(free_fd);
    assert(lb_log_to_file(path) == 0);
    /* originalul s-a inchis, a ramas doar fd 2, fara CLOEXEC si cu O_APPEND */
    int again = dup(0);
    close(again);
    int fdflags = fcntl(STDERR_FILENO, F_GETFD);
    int flflags = fcntl(STDERR_FILENO, F_GETFL);
    lb_log(LB_LOG_INFO, "from master");
    run_child();

    /* copytruncate: urmatoarea linie incepe la 0, fara gaura */
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    ssize_t n = read(fd, buf, sizeof buf - 1);
    assert(truncate(path, 0) == 0);
    lb_log(LB_LOG_INFO, "after truncate");
    struct stat st;
    assert(fstat(fd, &st) == 0);
    close(fd);
    restore();

    assert(again == free_fd);
    assert((fdflags & FD_CLOEXEC) == 0 && (flflags & O_APPEND) != 0);
    assert(n > 0);
    buf[n] = '\0';
    assert(strncmp(buf, "old line\n", 9) == 0);
    char *m = strstr(buf, "from master\n");
    char *c = strstr(buf, "from-child\n");
    assert(m != NULL && c != NULL && m < c);
    assert(st.st_size > 0 && st.st_size < 128);

    assert(unlink(path) == 0 && rmdir(dir) == 0);

    /* cale imposibila: -1, errno, fd 2 neatins */
    struct stat a, b;
    assert(fstat(STDERR_FILENO, &a) == 0);
    assert(lb_log_to_file("/nonexistent/lb.log") == -1 && errno == ENOENT);
    assert(fstat(STDERR_FILENO, &b) == 0 && a.st_ino == b.st_ino && a.st_dev == b.st_dev);
}

int main(void)
{
    saved_err = fcntl(STDERR_FILENO, F_DUPFD_CLOEXEC, 10);
    assert(saved_err != -1);
    test_format();
    test_levels();
    test_truncate();
    test_one_line();
    test_errno();
    test_file();
    close(saved_err);
    printf("test_log: all passed\n");
    return 0;
}
