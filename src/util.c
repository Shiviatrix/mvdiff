#define _POSIX_C_SOURCE 200809L

#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

bool sb_cat(sbuf_t *b, const char *s, size_t n) {
    if (n == 0) return true;
    if (b->n + n + 1u > b->cap) {
        size_t nc = b->cap ? b->cap << 1 : 256u;
        while (nc < b->n + n + 1u) nc <<= 1;
        char *q = realloc(b->p, nc);
        if (!q) return false;
        b->p = q;
        b->cap = nc;
    }
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = '\0';
    return true;
}

void sb_free(sbuf_t *b) {
    if (!b) return;
    free(b->p);
    b->p = NULL;
    b->n = 0;
    b->cap = 0;
}

bool sv_add(svec_t *sv, const char *s, size_t n) {
    if (sv->cnt >= sv->cap) {
        uint32_t nc = sv->cap ? sv->cap << 1 : 16u;
        char **q = realloc(sv->v, (size_t)nc * sizeof(*q));
        if (!q) return false;
        sv->v = q;
        sv->cap = nc;
    }
    char *c = malloc(n + 1u);
    if (!c) return false;
    memcpy(c, s, n);
    c[n] = '\0';
    sv->v[sv->cnt++] = c;
    return true;
}

bool sv_has(const svec_t *sv, const char *s) {
    for (uint32_t i = 0; i < sv->cnt; i++) {
        if (strcmp(sv->v[i], s) == 0) return true;
    }
    return false;
}

void sv_free(svec_t *sv) {
    if (!sv) return;
    for (uint32_t i = 0; i < sv->cnt; i++) free(sv->v[i]);
    free(sv->v);
    sv->v = NULL;
    sv->cnt = 0;
    sv->cap = 0;
}

bool is_ws(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

bool is_bin(const char *buf, size_t len) {
    size_t n = len < 8192u ? len : 8192u;
    return n > 0 && memchr(buf, '\0', n) != NULL;
}

// skip blanks, comments, imports, and pure punctuation lines
bool is_junk_line(const char *s, size_t n) {
    size_t i = 0;
    while (i < n && is_ws(s[i])) i++;
    while (n > i && is_ws(s[n - 1u])) n--;
    if (i >= n) return true;
    const char *p = s + i;
    size_t len = n - i;

    if ((len >= 2 && p[0] == '/' && p[1] == '/') ||
        (len >= 2 && p[0] == '/' && p[1] == '*') ||
        (len >= 2 && p[0] == '*' && p[1] == '/') ||
        (p[0] == '*' && (len == 1 || p[1] == ' ' || p[1] == '\t')) ||
        (p[0] == '#' && (len < 8 || memcmp(p, "#include", 8) != 0)) ||
        (len >= 2 && p[0] == '-' && p[1] == '-') ||
        (len >= 7 && memcmp(p, "import ", 7) == 0) ||
        (len >= 7 && memcmp(p, "import(", 7) == 0) ||
        (len >= 8 && memcmp(p, "#include", 8) == 0) ||
        (len >= 8 && memcmp(p, "package ", 8) == 0) ||
        (len >= 4 && memcmp(p, "use ", 4) == 0) ||
        (len >= 5 && memcmp(p, "from ", 5) == 0)) {
        return true;
    }
    // go quoted imports
    if (p[0] == '"' && p[len - 1u] == '"') return true;
    size_t k = 0;
    while (k < len && ((p[k] >= 'a' && p[k] <= 'z') || (p[k] >= 'A' && p[k] <= 'Z') ||
                       (p[k] >= '0' && p[k] <= '9') || p[k] == '_')) k++;
    if (k > 0 && k + 2u < len && (p[k] == ' ' || p[k] == '\t')) {
        while (k < len && (p[k] == ' ' || p[k] == '\t')) k++;
        if (k < len && p[k] == '"' && p[len - 1u] == '"') return true;
    }
    for (size_t j = 0; j < len; j++) {
        char c = p[j];
        if (c != '{' && c != '}' && c != '(' && c != ')' &&
            c != '[' && c != ']' && c != ';' && c != ',' && c != ' ' && c != '\t') {
            return false;
        }
    }
    return true;
}

bool is_code_kw(const char *s, size_t n) {
    static const char *const kws[] = {
        "if", "else", "for", "while", "do", "switch", "case", "default",
        "break", "continue", "return", "goto", "sizeof", "struct", "union",
        "enum", "typedef", "const", "static", "extern", "inline", "volatile",
        "void", "char", "short", "int", "long", "float", "double", "signed",
        "unsigned", "bool", "true", "false", "NULL", "nil", "None", "True",
        "False", "def", "class", "func", "function", "fn", "let", "mut",
        "pub", "impl", "match", "var", "new", "try", "catch", "finally",
        "throw", "async", "await", "import", "from", "export", "package",
        "use", "mod", "in", "and", "or", "not", "is", "self", "cls", "this",
        "super", "uint8_t", "uint16_t", "uint32_t", "uint64_t",
        "int8_t", "int16_t", "int32_t", "int64_t",
        "size_t", "ssize_t", "ptrdiff_t", "elif", "except", "with", "as",
        "pass", "yield", "lambda", "begin", "end", "then", "module", "type",
        "str", "dict", "list", "tuple", "set", "bytes", "object",
        "Exception", "Optional", "Union", "Any", "Callable", "Sequence",
        "Mapping", "Iterable"
    };
    for (size_t i = 0; i < sizeof(kws) / sizeof(kws[0]); i++) {
        size_t kl = strlen(kws[i]);
        if (kl == n && memcmp(s, kws[i], n) == 0) return true;
    }
    return false;
}

char *grab_file(const char *path, size_t *out_len) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    size_t cap = 4096u, len = 0;
    char *buf = malloc(cap);
    if (!buf) { fclose(fp); return NULL; }
    for (;;) {
        if (len + 4096u > cap) {
            cap <<= 1;
            char *q = realloc(buf, cap);
            if (!q) { free(buf); fclose(fp); return NULL; }
            buf = q;
        }
        size_t nr = fread(buf + len, 1, 4096u, fp);
        len += nr;
        if (nr < 4096u) {
            if (ferror(fp)) { free(buf); fclose(fp); return NULL; }
            break;
        }
    }
    fclose(fp);
    buf[len] = '\0';
    *out_len = len;
    return buf;
}

bool mk_dirs(const char *dir) {
    size_t dl = strlen(dir);
    if (!dl) return false;
    char *tmp = malloc(dl + 1u);
    if (!tmp) return false;
    memcpy(tmp, dir, dl + 1u);
    for (size_t i = 1; i < dl; i++) {
        if (tmp[i] == '/') {
            tmp[i] = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
                free(tmp);
                return false;
            }
            tmp[i] = '/';
        }
    }
    bool ok = (mkdir(tmp, 0755) == 0 || errno == EEXIST);
    free(tmp);
    return ok;
}

bool mk_parent(const char *file_path) {
    const char *sl = strrchr(file_path, '/');
    if (!sl || sl == file_path) return true;
    size_t dl = (size_t)(sl - file_path);
    char *dir = malloc(dl + 1u);
    if (!dir) return false;
    memcpy(dir, file_path, dl);
    dir[dl] = '\0';
    bool ok = mk_dirs(dir);
    free(dir);
    return ok;
}

bool dump_file(const char *path, const char *data, size_t len) {
    if (!mk_parent(path)) return false;
    FILE *fp = fopen(path, "wb");
    if (!fp) return false;
    bool ok = (len == 0) || (fwrite(data, 1, len, fp) == len);
    if (fclose(fp) != 0) ok = false;
    return ok;
}

int spawn_cap_raw(char *const argv[], char **out_buf, size_t *out_len, bool quiet_err) {
    *out_buf = NULL;
    *out_len = 0;

    int pfd[2];
    if (pipe(pfd) != 0) return -1;

    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }
    if (pid == 0) {
        close(pfd[0]);
        if (dup2(pfd[1], STDOUT_FILENO) < 0) _exit(127);
        close(pfd[1]);
        if (quiet_err) {
            int dn = open("/dev/null", O_WRONLY);
            if (dn >= 0) { dup2(dn, STDERR_FILENO); close(dn); }
        }
        execvp(argv[0], argv);
        _exit(127);
    }
    close(pfd[1]);

    size_t cap = 4096u, len = 0;
    char *buf = malloc(cap);
    if (!buf) {
        close(pfd[0]);
        while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
        return -1;
    }
    for (;;) {
        if (len + 4096u + 1u > cap) {
            cap <<= 1;
            char *q = realloc(buf, cap);
            if (!q) {
                free(buf);
                close(pfd[0]);
                while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
                return -1;
            }
            buf = q;
        }
        ssize_t nr = read(pfd[0], buf + len, 4096u);
        if (nr < 0) {
            if (errno == EINTR) continue;
            free(buf);
            close(pfd[0]);
            while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
            return -1;
        }
        if (nr == 0) break;
        len += (size_t)nr;
    }
    close(pfd[0]);

    int st = 0;
    while (waitpid(pid, &st, 0) < 0) {
        if (errno != EINTR) { free(buf); return -1; }
    }
    buf[len] = '\0';
    *out_buf = buf;
    *out_len = len;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

bool parse_color_arg(const char *arg, ColorMode *cm) {
    if (!arg || !cm) return false;
    if (strcmp(arg, "--color") == 0 || strcmp(arg, "--color=always") == 0) {
        *cm = COLOR_ALWAYS;
        return true;
    }
    if (strcmp(arg, "--color=auto") == 0) {
        *cm = COLOR_AUTO;
        return true;
    }
    if (strcmp(arg, "--color=never") == 0 || strcmp(arg, "--no-color") == 0) {
        *cm = COLOR_NEVER;
        return true;
    }
    return false;
}

bool want_color(ColorMode cm, bool is_tty) {
    if (cm == COLOR_ALWAYS) return true;
    if (cm == COLOR_NEVER) return false;
    if (!is_tty) return false;
    const char *nc = getenv("NO_COLOR");
    if (nc && nc[0] != '\0') return false;
    const char *term = getenv("TERM");
    if (term && strcmp(term, "dumb") == 0) return false;
    return true;
}

void pager_open(pager_t *pg, bool no_pager) {
    if (!pg) return;
    pg->fp = stdout;
    pg->pid = -1;
    pg->active = false;
    if (no_pager || !isatty(STDOUT_FILENO)) return;

    const char *pager = getenv("MVDIFF_PAGER");
    if (!pager || !pager[0]) pager = getenv("GIT_PAGER");
    if (!pager || !pager[0]) pager = getenv("PAGER");
    if (!pager || !pager[0]) pager = "less";
    if (strcmp(pager, "cat") == 0) return;

    int fd[2];
    if (pipe(fd) != 0) return;

    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0) {
        close(fd[0]);
        close(fd[1]);
        return;
    }
    if (pid == 0) {
        close(fd[1]);
        if (dup2(fd[0], STDIN_FILENO) < 0) _exit(127);
        close(fd[0]);
        setenv("LESS", "FRX", 0);
        setenv("LV", "-c", 0);
        execl("/bin/sh", "sh", "-c", pager, (char *)NULL);
        _exit(127);
    }
    close(fd[0]);
    signal(SIGPIPE, SIG_IGN);
    FILE *fp = fdopen(fd[1], "w");
    if (!fp) {
        close(fd[1]);
        while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
        return;
    }
    pg->fp = fp;
    pg->pid = pid;
    pg->active = true;
}

void pager_close(pager_t *pg) {
    if (!pg || !pg->active) return;
    fflush(pg->fp);
    fclose(pg->fp);
    while (waitpid(pg->pid, NULL, 0) < 0 && errno == EINTR) {}
    pg->fp = stdout;
    pg->pid = -1;
    pg->active = false;
}
