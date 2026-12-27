/* lbctl [-s <socket>] [-r] <comanda>: clientul socketului de admin (C6).
 * Iesire: 0 = OK, 1 = ERR de la master, 2 = fara raspuns sau folosire gresita. */
#include <ctype.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include "config.h"
#include "net.h"

#define REPLY_LEN   65536
#define TIMEOUT_S   5
#define MAX_ROWS    128
#define MAX_COLS    16

struct row {
    int   n;
    char *key[MAX_COLS];
    char *val[MAX_COLS];
};

static int usage(void)
{
    fprintf(stderr,
            "usage: lbctl [-s <socket>] [-r] <command>\n"
            "  show backends | show stats | show workers\n"
            "  disable <name> | drain <name> | enable <name>\n"
            "  reload\n"
            "  -s  admin socket (default %s)\n"
            "  -r  raw key=value lines, for scripts\n", LB_ADMIN_SOCKET_DEFAULT);
    return 2;
}

static int build_line(char *line, size_t cap, int argc, char **argv)
{
    size_t len = 0;
    for (int i = 0; i < argc; i++) {
        if (strchr(argv[i], '\n') != NULL) {
            fprintf(stderr, "lbctl: newline in argument\n");
            return -1;
        }
        int n = snprintf(line + len, cap - len, "%s%s", i > 0 ? " " : "", argv[i]);
        if (n < 0 || (size_t)n >= cap - len - 1) {
            fprintf(stderr, "lbctl: command too long\n");
            return -1;
        }
        len += (size_t)n;
    }
    line[len] = '\n';
    return (int)len + 1;
}

static int connect_master(const char *path)
{
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof sa);
    sa.sun_family = AF_UNIX;
    size_t len = strlen(path);
    if (len == 0 || len >= sizeof sa.sun_path) {
        fprintf(stderr, "lbctl: socket path must have 1..%zu characters\n", sizeof sa.sun_path - 1);
        return -1;
    }
    memcpy(sa.sun_path, path, len + 1);

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd == -1) {
        fprintf(stderr, "lbctl: socket: %s\n", strerror(errno));
        return -1;
    }
    struct timeval tv = { .tv_sec = TIMEOUT_S };
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv) == -1 ||
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv) == -1) {
        fprintf(stderr, "lbctl: setsockopt: %s\n", strerror(errno));
        close(fd);
        return -1;
    }
    if (connect(fd, (const struct sockaddr *)&sa, sizeof sa) == -1) {
        switch (errno) {
        case ENOENT:
            fprintf(stderr, "lbctl: %s: master not running or wrong path (ENOENT)\n", path);
            break;
        case ECONNREFUSED:
            fprintf(stderr, "lbctl: %s: stale socket, master not running (ECONNREFUSED)\n", path);
            break;
        case EACCES:
            fprintf(stderr, "lbctl: %s: permission denied, use the master's user or root (EACCES)\n", path);
            break;
        default:
            fprintf(stderr, "lbctl: %s: %s\n", path, strerror(errno));
            break;
        }
        close(fd);
        return -1;
    }
    return fd;
}

/* citeste pana inchide masterul; lungimea sau -1 */
static ssize_t read_reply(int fd, char *buf, size_t cap)
{
    size_t len = 0;
    while (len < cap - 1) {
        ssize_t n = read(fd, buf + len, cap - 1 - len);
        if (n == -1 && errno == EINTR) {
            continue;
        }
        /* masterul a inchis fara sa citeasca tot ce i-am trimis */
        if (n == 0 || (n == -1 && errno == ECONNRESET)) {
            buf[len] = '\0';
            return (ssize_t)len;
        }
        if (n == -1) {
            fprintf(stderr, "lbctl: %s\n",
                    errno == EAGAIN ? "no answer from the master (timeout)" : strerror(errno));
            return -1;
        }
        len += (size_t)n;
    }
    fprintf(stderr, "lbctl: reply too long\n");
    return -1;
}

static int same_keys(const struct row *a, const struct row *b)
{
    if (a->n != b->n) {
        return 0;
    }
    for (int i = 0; i < a->n; i++) {
        if (strcmp(a->key[i], b->key[i]) != 0) {
            return 0;
        }
    }
    return 1;
}

static void print_group(const struct row *r, int rows)
{
    int width[MAX_COLS];
    for (int c = 0; c < r[0].n; c++) {
        width[c] = (int)strlen(r[0].key[c]);
        for (int i = 0; i < rows; i++) {
            int w = (int)strlen(r[i].val[c]);
            if (w > width[c]) {
                width[c] = w;
            }
        }
    }
    for (int c = 0; c < r[0].n; c++) {
        char head[64];
        size_t k = 0;
        for (; r[0].key[c][k] != '\0' && k < sizeof head - 1; k++) {
            head[k] = (char)toupper((unsigned char)r[0].key[c][k]);
        }
        head[k] = '\0';
        printf("%-*s%s", c + 1 < r[0].n ? width[c] : 0, head, c + 1 < r[0].n ? "  " : "\n");
    }
    for (int i = 0; i < rows; i++) {
        for (int c = 0; c < r[i].n; c++) {
            printf("%-*s%s", c + 1 < r[i].n ? width[c] : 0, r[i].val[c], c + 1 < r[i].n ? "  " : "\n");
        }
    }
}

static void print_table(char *data)
{
    static struct row rows[MAX_ROWS];
    int n = 0;
    char *save_line = NULL;
    for (char *l = strtok_r(data, "\n", &save_line); l != NULL && n < MAX_ROWS; l = strtok_r(NULL, "\n", &save_line)) {
        struct row *r = &rows[n];
        r->n = 0;
        char *save = NULL;
        for (char *f = strtok_r(l, " ", &save); f != NULL && r->n < MAX_COLS; f = strtok_r(NULL, " ", &save)) {
            char *eq = strchr(f, '=');
            if (eq == NULL) {
                continue;
            }
            *eq = '\0';
            r->key[r->n] = f;
            r->val[r->n++] = eq + 1;
        }
        if (r->n > 0) {
            n++;
        }
    }
    /* un antet nou cand se schimba cheile */
    for (int i = 0; i < n; ) {
        int j = i + 1;
        while (j < n && same_keys(&rows[i], &rows[j])) {
            j++;
        }
        if (i > 0) {
            printf("\n");
        }
        print_group(&rows[i], j - i);
        i = j;
    }
}

int main(int argc, char **argv)
{
    const char *path = LB_ADMIN_SOCKET_DEFAULT;
    int raw = 0;
    int opt;
    while ((opt = getopt(argc, argv, "+s:r")) != -1) {
        switch (opt) {
        case 's': path = optarg; break;
        case 'r': raw = 1; break;
        default:  return usage();
        }
    }
    if (optind == argc) {
        return usage();
    }

    char line[512];
    int len = build_line(line, sizeof line, argc - optind, argv + optind);
    if (len == -1) {
        return 2;
    }

    signal(SIGPIPE, SIG_IGN);
    int fd = connect_master(path);
    if (fd == -1) {
        return 2;
    }
    /* EPIPE: refuzati inainte sa citeasca; motivul e deja in socket */
    if (lb_write_all(fd, line, (size_t)len) == -1 && errno != EPIPE) {
        fprintf(stderr, "lbctl: write: %s\n", strerror(errno));
        close(fd);
        return 2;
    }

    static char reply[REPLY_LEN];
    ssize_t n = read_reply(fd, reply, sizeof reply);
    close(fd);
    if (n == -1) {
        return 2;
    }

    /* ultima linie = statusul; fara ea raspunsul e taiat */
    char *status = NULL;
    if (n > 0 && reply[n - 1] == '\n') {
        reply[n - 1] = '\0';
        char *nl = strrchr(reply, '\n');
        status = nl != NULL ? nl + 1 : reply;
        if (nl != NULL) {
            *nl = '\0';
        }
    }
    if (status != NULL && strncmp(status, "ERR ", 4) == 0) {
        fprintf(stderr, "lbctl: %s\n", status + 4);
        return 1;
    }
    if (status == NULL || strncmp(status, "OK", 2) != 0) {
        fprintf(stderr, "lbctl: connection closed without a complete answer\n");
        return 2;
    }

    if (status == reply) {
        printf("%s\n", status);
    } else if (raw) {
        printf("%s\n", reply);
    } else {
        print_table(reply);
    }
    return 0;
}
