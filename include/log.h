#ifndef LB_LOG_H
#define LB_LOG_H

/* sub PIPE_BUF (4096): un singur write pe un pipe e atomic */
#define LB_LOG_LINE_MAX 1024

enum lb_log_level {
    LB_LOG_ERROR,
    LB_LOG_WARN,
    LB_LOG_INFO,
    LB_LOG_DEBUG
};

/* Inainte de orice thread. role: "master", "worker0". */
void lb_log_init(enum lb_log_level max, const char *role);

/* O linie, un singur write pe fd 2. Fara '\n' in fmt. errno ramane neschimbat. */
__attribute__((format(printf, 2, 3)))
void lb_log(enum lb_log_level level, const char *fmt, ...);

/* error | warn | info | debug; 0 sau -1 */
int lb_log_parse_level(const char *s, enum lb_log_level *out);
const char *lb_log_level_name(enum lb_log_level level);

/* Muta fd 2 in fisier (O_APPEND); workerii il mostenesc. 0 sau -1 cu errno. */
int lb_log_to_file(const char *path);

#endif
