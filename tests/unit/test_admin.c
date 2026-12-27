/* Teste pentru socketul de admin (C6): calea, protocolul, limitele */
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "admin.h"

static struct lb_shm shm;
static struct lb_supervisor sup;
static struct lb_stats stats;
static struct lb_admin adm;
static int ep;
static char dir[] = "/tmp/lb_test_admin.XXXXXX";
static char path[LB_ADMIN_PATH_LEN];
static char reply[LB_ADMIN_OUT_LEN + 1];

static int reload_rc;
static int reload_calls;

static int fake_reload(void *arg, char *err, size_t errlen)
{
    assert(arg == &reload_calls);
    reload_calls++;
    if (reload_rc == 0) {
        atomic_fetch_add(&shm.generation, 1);
    } else {
        snprintf(err, errlen, "lb.conf:3: unknown directive");
    }
    return reload_rc;
}

static int count_fds(void)
{
    DIR *d = opendir("/proc/self/fd");
    assert(d != NULL);
    int n = 0;
    while (readdir(d) != NULL) {
        n++;
    }
    closedir(d);
    return n;
}

static struct sockaddr_un addr(void)
{
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof sa);
    sa.sun_family = AF_UNIX;
    snprintf(sa.sun_path, sizeof sa.sun_path, "%s", path);
    return sa;
}

static int dial(void)
{
    struct sockaddr_un sa = addr();
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    assert(fd != -1);
    assert(connect(fd, (struct sockaddr *)&sa, sizeof sa) == 0);
    assert(fcntl(fd, F_SETFL, O_NONBLOCK) == 0);
    return fd;
}

/* o tura din bucla masterului */
static void pump(int ms)
{
    struct epoll_event evs[16];
    int n = epoll_wait(ep, evs, 16, ms);
    assert(n >= 0);
    for (int i = 0; i < n; i++) {
        lb_admin_event(&adm, evs[i].data.fd);
    }
    lb_admin_tick(&adm);
}

static void put(int fd, const void *buf, size_t len)
{
    assert(send(fd, buf, len, MSG_NOSIGNAL) == (ssize_t)len);
}

/* citeste pana inchide serverul */
static const char *finish(int fd)
{
    size_t len = 0;
    for (int i = 0; i < 1000; i++) {
        ssize_t n = read(fd, reply + len, sizeof reply - 1 - len);
        if (n > 0) {
            len += (size_t)n;
            continue;
        }
        if (n == 0 || errno == ECONNRESET) {
            close(fd);
            reply[len] = '\0';
            return reply;
        }
        assert(errno == EAGAIN);
        pump(10);
    }
    assert(!"no answer");
    return NULL;
}

static const char *ask(const char *cmd)
{
    int fd = dial();
    put(fd, cmd, strlen(cmd));
    return finish(fd);
}

static int starts(const char *s, const char *prefix)
{
    return strncmp(s, prefix, strlen(prefix)) == 0;
}

static void test_path(void)
{
    struct stat st;
    static struct lb_admin second;

    mode_t before = umask(022);
    assert(lb_admin_open(&adm, path) == 0);
    assert(umask(before) == 022);
    assert(stat(path, &st) == 0 && S_ISSOCK(st.st_mode) && (st.st_mode & 07777) == 0600);
    assert(fcntl(adm.lfd, F_GETFD) & FD_CLOEXEC);

    /* master viu: refuzat, socketul primului neatins */
    assert(lb_admin_open(&second, path) == -1);
    assert(stat(path, &st) == 0 && st.st_ino == adm.ino);
    lb_admin_close(&adm);
    assert(stat(path, &st) == -1 && errno == ENOENT);

    /* ramas dupa kill -9: socket pe disc, nimeni nu asculta */
    struct sockaddr_un sa = addr();
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(bind(fd, (struct sockaddr *)&sa, sizeof sa) == 0);
    close(fd);
    assert(stat(path, &st) == 0);
    assert(lb_admin_open(&adm, path) == 0);

    /* calea a fost luata de altcineva: close nu o sterge */
    assert(unlink(path) == 0);
    fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0600);
    assert(fd != -1);
    close(fd);
    lb_admin_close(&adm);
    assert(stat(path, &st) == 0 && S_ISREG(st.st_mode));

    /* un fisier obisnuit nu se sterge niciodata */
    assert(lb_admin_open(&adm, path) == -1);
    assert(stat(path, &st) == 0 && S_ISREG(st.st_mode));
    assert(unlink(path) == 0);

    char lung[LB_ADMIN_PATH_LEN + 1];
    memset(lung, 'a', sizeof lung - 1);
    lung[sizeof lung - 1] = '\0';
    assert(lb_admin_open(&adm, lung) == -1);
    assert(lb_admin_open(&adm, "") == -1);
}

static void add_backend(int i, const char *name)
{
    struct lb_backend *b = &shm.backends[i];
    snprintf(b->name, sizeof b->name, "%s", name);
    char ip_port[32];
    snprintf(ip_port, sizeof ip_port, "127.0.0.1:%d", 9001 + i);
    assert(parse_ip_port(ip_port, &b->addr) == 0);
    b->weight = 1;
    b->in_use = 1;
}

static void test_show(void)
{
    atomic_store(&shm.backends[0].active_conns, 3);
    atomic_store(&shm.backends[0].total_conns, 10);
    atomic_store(&shm.backends[0].bytes_in, 5000000000ULL);
    assert(strcmp(ask("show backends\n"),
                  "name=web1 addr=127.0.0.1:9001 state=UP health=UP weight=1 active=3\n"
                  "name=web2 addr=127.0.0.1:9002 state=UP health=UP weight=1 active=0\n"
                  "name=web4 addr=127.0.0.1:9004 state=UP health=UP weight=1 active=0\n"
                  "OK\n") == 0);
    sup.n = 2;
    sup.slots[0] = (struct lb_worker_slot){ .pid = 123, .state = LB_SLOT_RUNNING,
                                            .started_ms = lb_now_ms() - 7500, .restarts = 1 };
    sup.slots[1] = (struct lb_worker_slot){ .state = LB_SLOT_WAITING };
    lb_stats_init(&stats, &shm, lb_now_ms() - 12300);
    stats.slot[0].cps = 9.96;
    stats.slot[0].in_bps = 1048576.4;
    assert(starts(ask("show stats\n"),
                  "uptime_s=12 generation=0 workers=2 running=1\n"
                  "name=web1 state=UP active=3 total=10 cps=10.0 fails=0"
                  " bytes_in=5000000000 bytes_out=0 in_Bps=1048576 out_Bps=0\n"
                  "name=web2 state=UP "));
    assert(strcmp(ask("show workers\n"),
                  "worker=0 pid=123 state=RUNNING uptime_s=7 restarts=1 active=0 total=0\n"
                  "worker=1 pid=0 state=WAITING uptime_s=0 restarts=0 active=0 total=0\n"
                  "OK\n") == 0);
}

static void test_state(void)
{
    struct lb_backend *b = &shm.backends[1];
    assert(strcmp(ask("disable web2\n"), "OK name=web2 state=DISABLED health=UP\n") == 0);
    assert(atomic_load(&b->admin_state) == LB_ADMIN_DISABLED);

    /* moare cat e scos: enable trebuie sa arate DOWN, nu UP */
    atomic_store(&b->health_state, LB_HEALTH_DOWN);
    assert(strstr(ask("show backends\n"), "state=DISABLED health=DOWN") != NULL);
    assert(strcmp(ask("enable web2\n"), "OK name=web2 state=DOWN health=DOWN\n") == 0);
    assert(atomic_load(&b->admin_state) == LB_ADMIN_ENABLED);

    atomic_store(&b->health_state, LB_HEALTH_UP);
    assert(strcmp(ask("drain web2\n"), "OK name=web2 state=DRAIN health=UP\n") == 0);
    assert(atomic_load(&b->admin_state) == LB_ADMIN_DRAIN);
    assert(strcmp(ask("enable web2\n"), "OK name=web2 state=UP health=UP\n") == 0);

    assert(strcmp(ask("disable web9\n"), "ERR no such backend: web9\n") == 0);
    /* slotul 2 e liber, numele lui vechi nu mai exista */
    assert(strcmp(ask("disable old\n"), "ERR no such backend: old\n") == 0);
}

static void test_reload(void)
{
    reload_rc = 0;
    assert(strcmp(ask("reload\n"), "OK generation=1\n") == 0);
    reload_rc = 1;
    assert(strcmp(ask("reload\n"), "ERR lb.conf:3: unknown directive\n") == 0);
    assert(strcmp(ask("reload now\n"), "ERR usage: reload\n") == 0);
    assert(reload_calls == 2);
}

static void test_framing(void)
{
    /* o comanda in doua bucati */
    int fd = dial();
    put(fd, "show back", 9);
    pump(50);
    pump(50);
    put(fd, "ends\n", 5);
    assert(strstr(finish(fd), "\nOK\n") != NULL);

    /* doua comenzi: se executa doar prima */
    assert(starts(ask("disable web1\ndisable web4\n"), "OK name=web1"));
    assert(atomic_load(&shm.backends[3].admin_state) == LB_ADMIN_ENABLED);
    ask("enable web1\n");

    /* taiata inainte de newline: nu se executa */
    fd = dial();
    put(fd, "disable web1", 12);
    assert(shutdown(fd, SHUT_WR) == 0);
    assert(starts(finish(fd), "ERR incomplete command"));
    assert(atomic_load(&shm.backends[0].admin_state) == LB_ADMIN_ENABLED);

    fd = dial();
    put(fd, "disable web1\0x\n", 15);
    assert(starts(finish(fd), "ERR NUL byte"));

    assert(starts(ask("\n"), "ERR unknown command"));
    assert(starts(ask("show\n"), "ERR unknown command"));
    assert(starts(ask("show all\n"), "ERR unknown command"));
    assert(strcmp(ask("disable\n"), "ERR usage: disable <name>\n") == 0);
    assert(strcmp(ask("show stats web1 now please\n"), "ERR usage: show stats\n") == 0);
    assert(starts(ask("  show \t stats \r\n"), "uptime_s="));

    char mare[2000];
    memset(mare, 'x', sizeof mare);
    fd = dial();
    put(fd, mare, sizeof mare);
    assert(starts(finish(fd), "ERR line too long"));

    /* pleaca fara sa trimita nimic */
    fd = dial();
    close(fd);
    pump(50);
    pump(50);
    assert(lb_admin_next_timeout_ms(&adm) == -1);
}

static void test_limits(void)
{
    int fds[LB_ADMIN_MAX_CLIENTS];
    for (int i = 0; i < LB_ADMIN_MAX_CLIENTS; i++) {
        fds[i] = dial();
        pump(50);
    }
    assert(starts(finish(dial()), "ERR busy"));
    close(fds[0]);
    pump(50);
    assert(starts(ask("show stats\n"), "uptime_s="));

    long left = lb_admin_next_timeout_ms(&adm);
    assert(left > 0 && left <= LB_ADMIN_TIMEOUT_MS);
    for (int i = 0; i < LB_ADMIN_MAX_CLIENTS; i++) {
        adm.clients[i].deadline_ms = 0;
    }
    lb_admin_tick(&adm);
    assert(lb_admin_next_timeout_ms(&adm) == -1);
    for (int i = 1; i < LB_ADMIN_MAX_CLIENTS; i++) {
        assert(strcmp(finish(fds[i]), "ERR timeout\n") == 0);
    }
}

/* 64 de backend-uri si un buffer de trimitere mic: raspunsul pleaca in bucati */
static void test_slow_reader(void)
{
    for (int i = 0; i < LB_MAX_BACKENDS; i++) {
        char name[LB_NAME_LEN];
        snprintf(name, sizeof name, "backend-cu-nume-lung-numarul-%02d", i);
        add_backend(i, name);
        atomic_store(&shm.backends[i].total_conns, UINT64_MAX);
        atomic_store(&shm.backends[i].passive_failures, UINT64_MAX);
        atomic_store(&shm.backends[i].bytes_in, UINT64_MAX);
        atomic_store(&shm.backends[i].bytes_out, UINT64_MAX);
        atomic_store(&shm.backends[i].active_conns, UINT32_MAX);
        atomic_store(&shm.backends[i].admin_state, LB_ADMIN_DISABLED);
        stats.slot[i].cps = stats.slot[i].in_bps = stats.slot[i].out_bps = 1.8e19;
    }
    int fd = dial();
    pump(50);
    struct lb_admin_client *c = NULL;
    for (int i = 0; i < LB_ADMIN_MAX_CLIENTS; i++) {
        if (adm.clients[i].fd != -1) {
            c = &adm.clients[i];
        }
    }
    assert(c != NULL);
    int small = 1;
    assert(setsockopt(c->fd, SOL_SOCKET, SO_SNDBUF, &small, sizeof small) == 0);
    put(fd, "show stats\n", 11);
    pump(50);
    assert(c->replying && c->out_off > 0 && c->out_off < c->out_len);

    const char *r = finish(fd);
    int lines = 0;
    for (const char *p = r; (p = strchr(p, '\n')) != NULL; p++) {
        lines++;
    }
    assert(lines == LB_MAX_BACKENDS + 2);
    assert(strcmp(r + strlen(r) - 4, "\nOK\n") == 0);
}

int main(void)
{
    assert(mkdtemp(dir) != NULL);
    snprintf(path, sizeof path, "%s/admin.sock", dir);
    int fds = count_fds();

    test_path();

    add_backend(0, "web1");
    add_backend(1, "web2");
    add_backend(2, "old");
    shm.backends[2].in_use = 0;
    add_backend(3, "web4");

    ep = epoll_create1(EPOLL_CLOEXEC);
    assert(ep != -1);
    struct lb_admin_ctx ctx = { .shm = &shm, .sup = &sup, .stats = &stats, .reload = fake_reload, .reload_arg = &reload_calls };
    assert(lb_admin_open(&adm, path) == 0);
    assert(lb_admin_start(&adm, ep, &ctx) == 0);

    test_show();
    test_state();
    test_reload();
    test_framing();
    test_limits();
    test_slow_reader();

    lb_admin_close(&adm);
    close(ep);
    assert(count_fds() == fds);
    assert(rmdir(dir) == 0);
    printf("test_admin: all passed\n");
    return 0;
}
