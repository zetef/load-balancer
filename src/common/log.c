/* Logul comun (C7): timestamp UTC, nivel, rol[pid], mesaj */
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "log.h"

static const struct {
    const char *name;
    const char *tag;
} levels[] = {
    [LB_LOG_ERROR] = { "error", "ERROR" },
    [LB_LOG_WARN]  = { "warn",  "WARN " },
    [LB_LOG_INFO]  = { "info",  "INFO " },
    [LB_LOG_DEBUG] = { "debug", "DEBUG" },
};

/* scrise doar in lb_log_init, inainte de threaduri, deci citite fara lock */
static enum lb_log_level max_level = LB_LOG_INFO;
static char who[48] = "lb";

void lb_log_init(enum lb_log_level max, const char *role)
{
    max_level = max;
    snprintf(who, sizeof who, "%s[%d]", role, (int)getpid());
}

int lb_log_parse_level(const char *s, enum lb_log_level *out)
{
    for (int i = LB_LOG_ERROR; i <= LB_LOG_DEBUG; i++) {
        if (strcmp(s, levels[i].name) == 0) {
            *out = (enum lb_log_level)i;
            return 0;
        }
    }
    return -1;
}

const char *lb_log_level_name(enum lb_log_level level)
{
    return levels[level].name;
}

static size_t put_prefix(char *buf, size_t cap, enum lb_log_level level)
{
    struct timespec ts = { 0, 0 };
    struct tm tm;
    char when[32];
    clock_gettime(CLOCK_REALTIME, &ts);
    /* gmtime are un buffer static, comun tuturor threadurilor */
    if (gmtime_r(&ts.tv_sec, &tm) == NULL ||
        strftime(when, sizeof when, "%Y-%m-%dT%H:%M:%S", &tm) == 0) {
        snprintf(when, sizeof when, "?");
    }
    return (size_t)snprintf(buf, cap, "%s.%03ldZ %s %s ", when, ts.tv_nsec / 1000000,
                            levels[level].tag, who);
}

void lb_log(enum lb_log_level level, const char *fmt, ...)
{
    if (level > max_level) {
        return;
    }
    int saved = errno;

    char buf[LB_LOG_LINE_MAX];
    size_t start = put_prefix(buf, sizeof buf, level);
    size_t room = sizeof buf - start;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + start, room, fmt, ap);
    va_end(ap);

    /* vsnprintf intoarce cat ar fi vrut sa scrie, nu cat a scris */
    size_t len = start;
    if (n >= 0 && (size_t)n < room) {
        len += (size_t)n;
    } else if (n >= 0) {
        len = sizeof buf - 1;
        memcpy(buf + len - 3, "...", 3);
    }
    /* un eveniment = o linie, orice ar contine argumentele */
    for (size_t i = start; i < len; i++) {
        if ((unsigned char)buf[i] < 0x20 || buf[i] == 0x7f) {
            buf[i] = ' ';
        }
    }
    buf[len++] = '\n';

    /* singurul write; daca logul nu merge, nu avem unde sa ne plangem */
    ssize_t w = write(STDERR_FILENO, buf, len);
    (void)w;
    errno = saved;
}

int lb_log_to_file(const char *path)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0640);
    if (fd == -1) {
        return -1;
    }
    /* copia de pe fd 2 nu are CLOEXEC, deci trece prin exec la workeri */
    int rc = dup2(fd, STDERR_FILENO);
    int saved = errno;
    close(fd);
    errno = saved;
    return rc == -1 ? -1 : 0;
}
