#define _POSIX_C_SOURCE 200809L

#include "git.h"

#include "ast.h"
#include "diff.h"
#include "mergedir.h"
#include "show.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

static const char *ATTR_LINE = "* merge=mvdiff";

#define chk_bin(b, n) is_bin((b), (n))
#define mk_par(p) mk_parent(p)

static size_t nlines(const char *buf, size_t len) {
    if (!len) return 0;
    size_t cnt = 0;
    for (size_t i = 0; i < len; ++i)
        if (buf[i] == '\n') ++cnt;
    if (buf[len-1] != '\n') ++cnt;
    return cnt;
}

static bool put_atomic(const char *path, const char *buf, size_t len) {
    // keep tmp next to target so rename stays same fs
    char sbuf[1024];
    size_t need = strlen(path) + 64;
    char *tmp = (need <= sizeof(sbuf)) ? sbuf : malloc(need);
    if (!tmp) return false;
    snprintf(tmp, need, "%s.tmp.%ld", path, (long)getpid());

    FILE *fp = fopen(tmp, "wb");
    if (!fp) {
        if (tmp != sbuf) free(tmp);
        return false;
    }
    bool ok = !len || fwrite(buf, 1, len, fp) == len;
    if (fclose(fp) != 0) ok = false;
    if (ok && rename(tmp, path) != 0) ok = false;
    if (!ok) unlink(tmp);
    if (tmp != sbuf) free(tmp);
    return ok;
}

static char *cat_pfx(const char *pfx, const char *s) {
    size_t pl = strlen(pfx), sl = strlen(s);
    char *p = malloc(pl + sl + 1);
    if (!p) return NULL;
    memcpy(p, pfx, pl);
    memcpy(p + pl, s, sl + 1);
    return p;
}

static char *cat_path(const char *dir, const char *rel) {
    size_t dl = strlen(dir), rl = strlen(rel);
    bool sl = dl > 0 && dir[dl-1] != '/';
    char *p = malloc(dl + (size_t)sl + rl + 1);
    if (!p) return NULL;
    memcpy(p, dir, dl);
    size_t off = dl;
    if (sl) p[off++] = '/';
    memcpy(p + off, rel, rl + 1);
    return p;
}

// hack quote path for spaces and sh specials
static char *sh_quote(const char *s) {
    size_t sl = strlen(s);
    char *q = malloc((sl << 1) + 3);
    if (!q) return NULL;
    size_t j = 0;
    q[j++] = '"';
    for (size_t i = 0; i < sl; ++i) {
        char c = s[i];
        if (c == '\\' || c == '"' || c == '$' || c == '`')
            q[j++] = '\\';
        q[j++] = c;
    }
    q[j++] = '"';
    q[j] = '\0';
    return q;
}

static int spawn_wait(char *const argv[]) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        execvp(argv[0], argv);
        _exit(127);
    }
    int st = 0;
    while (waitpid(pid, &st, 0) < 0)
        if (errno != EINTR) return -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static int spawn_cap(char *const argv[], char **outp) {
    int fd[2];
    if (pipe(fd) != 0) return -1;

    pid_t pid = fork();
    if (pid < 0) {
        close(fd[0]);
        close(fd[1]);
        return -1;
    }
    if (pid == 0) {
        close(fd[0]);
        if (dup2(fd[1], STDOUT_FILENO) < 0) _exit(127);
        close(fd[1]);
        execvp(argv[0], argv);
        _exit(127);
    }
    close(fd[1]);

    size_t cap = 256, n = 0;
    char *buf = malloc(cap);
    if (!buf) {
        close(fd[0]);
        while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
        return -1;
    }

    for (;;) {
        if (n + 256 > cap) {
            cap <<= 1;
            char *p = realloc(buf, cap);
            if (!p) {
                free(buf);
                close(fd[0]);
                while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
                return -1;
            }
            buf = p;
        }
        ssize_t nr = read(fd[0], buf + n, cap - n - 1);
        if (nr < 0) {
            if (errno == EINTR) continue;
            free(buf);
            close(fd[0]);
            while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
            return -1;
        }
        if (nr == 0) break;
        n += (size_t)nr;
    }
    close(fd[0]);

    int st = 0;
    while (waitpid(pid, &st, 0) < 0) {
        if (errno != EINTR) {
            free(buf);
            return -1;
        }
    }
    // strip trailing crlf
    while (n > 0 && (buf[n-1] == '\n' || buf[n-1] == '\r')) --n;
    buf[n] = '\0';
    *outp = buf;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static char *find_bin(const char *argv0) {
    if (!argv0 || !*argv0) return NULL;

    char rp[PATH_MAX];
    if (strchr(argv0, '/') != NULL) {
        if (!realpath(argv0, rp)) return NULL;
        return strdup(rp);
    }

    const char *penv = getenv("PATH");
    if (!penv || !*penv) return NULL;

    const char *p = penv;
    for (;;) {
        const char *q = strchr(p, ':');
        size_t dl = q ? (size_t)(q - p) : strlen(p);
        char *dir = malloc(dl + 2);
        if (!dir) return NULL;
        if (!dl) {
            dir[0] = '.';
            dir[1] = '\0';
        } else {
            memcpy(dir, p, dl);
            dir[dl] = '\0';
        }
        char *cand = cat_path(dir, argv0);
        free(dir);
        if (!cand) return NULL;

        struct stat st;
        if (access(cand, X_OK) == 0 && stat(cand, &st) == 0 && S_ISREG(st.st_mode)) {
            if (realpath(cand, rp)) {
                free(cand);
                return strdup(rp);
            }
        }
        free(cand);

        if (!q) break;
        p = q + 1;
    }
    return NULL;
}

#if 0
/* old system() broke on spaces in repo path */
static int git_config_set_old(const char *scope, const char *key, const char *val) {
    char cmd[1024];
    snprintf(cmd, sizeof(cmd), "git config %s %s \"%s\"", scope, key, val);
    return system(cmd);
}
#endif

static int cfg_set(const char *sc, const char *k, const char *v) {
    char *cmd[6] = { "git", "config", (char *)sc, (char *)k, (char *)v, NULL };
    return spawn_wait(cmd);
}

static int cfg_unset(const char *sc, const char *k) {
    char *cmd[6] = { "git", "config", (char *)sc, "--unset-all", (char *)k, NULL };
    int rc = spawn_wait(cmd);
    // git exits 5 when key isnt set
    return (rc == 0 || rc == 5) ? 0 : rc;
}

static char *get_attrs_path(bool glb) {
    if (glb) {
        const char *xdg = getenv("XDG_CONFIG_HOME");
        if (xdg && *xdg) return cat_path(xdg, "git/attributes");
        const char *home = getenv("HOME");
        if (home && *home) return cat_path(home, ".config/git/attributes");
        fprintf(stderr, "fatal: neither XDG_CONFIG_HOME nor HOME is set\n");
        return NULL;
    }

    char *cmd[4] = { "git", "rev-parse", "--git-dir", NULL };
    char *gd = NULL;
    int rc = spawn_cap(cmd, &gd);
    if (rc != 0 || !gd || !*gd) {
        free(gd);
        fprintf(stderr, "fatal: not a git repository\n");
        return NULL;
    }
    char *ap = cat_path(gd, "info/attributes");
    free(gd);
    return ap;
}

static bool line_match(const char *s, size_t n, const char *tgt) {
    if (n > 0 && s[n-1] == '\r') --n;
    size_t tl = strlen(tgt);
    return n == tl && memcmp(s, tgt, tl) == 0;
}

static bool add_attr(const char *path, const char *tgt) {
    size_t len = 0;
    char *buf = grab_file(path, &len);
    if (!buf && errno != ENOENT) {
        fprintf(stderr, "fatal: cannot read '%s'\n", path);
        return false;
    }

    if (buf) {
        size_t pos = 0;
        while (pos < len) {
            const char *nl = memchr(buf + pos, '\n', len - pos);
            size_t llen = nl ? (size_t)(nl - (buf + pos)) : (len - pos);
            if (line_match(buf + pos, llen, tgt)) {
                free(buf);
                return true;
            }
            pos += llen + (nl ? 1 : 0);
        }
    }

    if (!mk_par(path)) {
        free(buf);
        fprintf(stderr, "fatal: cannot create directory for '%s'\n", path);
        return false;
    }

    size_t tl = strlen(tgt);
    bool add_nl = (buf && len > 0 && buf[len-1] != '\n');
    size_t sz = len + (size_t)add_nl + tl + 1;
    char *out = malloc(sz + 1);
    if (!out) {
        free(buf);
        return false;
    }
    size_t pos = 0;
    if (buf && len > 0) {
        memcpy(out, buf, len);
        pos += len;
    }
    if (add_nl) out[pos++] = '\n';
    memcpy(out + pos, tgt, tl);
    pos += tl;
    out[pos++] = '\n';
    out[pos] = '\0';
    free(buf);

    bool ok = put_atomic(path, out, pos);
    free(out);
    if (!ok) fprintf(stderr, "fatal: cannot write '%s'\n", path);
    return ok;
}

static bool rm_attr(const char *path, const char *tgt) {
    size_t len = 0;
    char *buf = grab_file(path, &len);
    if (!buf) {
        if (errno == ENOENT) return true;
        fprintf(stderr, "fatal: cannot read '%s'\n", path);
        return false;
    }

    char *out = malloc(len + 1);
    if (!out) {
        free(buf);
        return false;
    }

    bool hit = false;
    size_t r = 0, w = 0;
    while (r < len) {
        const char *nl = memchr(buf + r, '\n', len - r);
        size_t llen = nl ? (size_t)(nl - (buf + r)) : (len - r);
        size_t rl = llen + (nl ? 1 : 0);
        if (line_match(buf + r, llen, tgt)) {
            hit = true;
        } else {
            memcpy(out + w, buf + r, rl);
            w += rl;
        }
        r += rl;
    }
    free(buf);

    bool ok = true;
    if (hit) {
        ok = put_atomic(path, out, w);
        if (!ok) fprintf(stderr, "fatal: cannot write '%s'\n", path);
    }
    free(out);
    return ok;
}

int cmd_git_ext_diff(int argc, char **argv) {
    const char *path = NULL, *of = NULL, *nf = NULL;
    bool gmode = false;

    if (argc == 7) {
        // git ext diff: path old old-hex old-mode new new-hex new-mode
        path = argv[0];
        of = argv[1];
        nf = argv[4];
        gmode = true;
    } else if (argc == 2) {
        of = argv[0];
        nf = argv[1];
        path = (strcmp(nf, "/dev/null") == 0) ? of : nf;
    } else {
        fprintf(stderr,
                "Usage: mvdiff git-diff <path> <old-file> <old-hex> <old-mode> <new-file> <new-hex> <new-mode>\n"
                "       mvdiff git-diff <old-file> <new-file>\n");
        return 2;
    }
    // fprintf(stderr, "git diff %s %s\n", of, nf);

    bool onull = (strcmp(of, "/dev/null") == 0);
    bool nnull = (strcmp(nf, "/dev/null") == 0);
    int rc = 1;
    char *os = NULL, *ns = NULL;
    char *olbl = NULL, *nlbl = NULL;
    AstTree ta = { 0 }, tb = { 0 };
    DiffResult dr = { 0 };
    bool ta_ok = false, tb_ok = false, dr_ok = false;

    if (gmode) {
        olbl = onull ? strdup("/dev/null") : cat_pfx("a/", path);
        nlbl = nnull ? strdup("/dev/null") : cat_pfx("b/", path);
        if (!olbl || !nlbl) goto cleanup;
    } else {
        olbl = strdup(of);
        nlbl = strdup(nf);
        if (!olbl || !nlbl) goto cleanup;
    }

    if (onull && nnull) {
        printf("diff --mvdiff %s %s\n", olbl, nlbl);
        printf("--- /dev/null\n+++ /dev/null\n");
        rc = 0;
        goto cleanup;
    }

    size_t ol = 0, nl = 0;
    if (onull) {
        ns = grab_file(nf, &nl);
        if (!ns) {
            fprintf(stderr, "fatal: cannot open '%s'\n", nf);
            goto cleanup;
        }
        printf("diff --mvdiff a/%s b/%s\n", path, path);
        if (chk_bin(ns, nl)) {
            printf("Binary files /dev/null and %s differ\n", nlbl);
            rc = 0;
            goto cleanup;
        }
        printf("--- /dev/null\n+++ %s\nnew file (%zu lines)\n", nlbl, nlines(ns, nl));
        rc = 0;
        goto cleanup;
    }

    if (nnull) {
        os = grab_file(of, &ol);
        if (!os) {
            fprintf(stderr, "fatal: cannot open '%s'\n", of);
            goto cleanup;
        }
        printf("diff --mvdiff a/%s b/%s\n", path, path);
        if (chk_bin(os, ol)) {
            printf("Binary files %s and /dev/null differ\n", olbl);
            rc = 0;
            goto cleanup;
        }
        printf("--- %s\n+++ /dev/null\ndeleted file (%zu lines)\n", olbl, nlines(os, ol));
        rc = 0;
        goto cleanup;
    }

    os = grab_file(of, &ol);
    if (!os) {
        fprintf(stderr, "fatal: cannot open '%s'\n", of);
        goto cleanup;
    }
    ns = grab_file(nf, &nl);
    if (!ns) {
        fprintf(stderr, "fatal: cannot open '%s'\n", nf);
        goto cleanup;
    }

    if (chk_bin(os, ol) || chk_bin(ns, nl)) {
        printf("diff --mvdiff %s %s\n", olbl, nlbl);
        printf("Binary files %s and %s differ\n", olbl, nlbl);
        rc = 0;
        goto cleanup;
    }

    ParseMode mode = ast_detect_mode(path);
    if (!ast_parse(&ta, os, ol, mode)) goto cleanup;
    ta_ok = true;
    if (!ast_parse(&tb, ns, nl, mode)) goto cleanup;
    tb_ok = true;
    if (!ast_diff(&ta, &tb, &dr)) goto cleanup;
    dr_ok = true;

    bool col = want_color(COLOR_AUTO, isatty(fileno(stdout)) != 0);
    if (!mvdiff_show(&ta, &tb, &dr, olbl, nlbl, col, false, stdout))
        goto cleanup;
    rc = 0;

cleanup:
    if (dr_ok) diff_result_free(&dr);
    if (tb_ok) ast_free(&tb);
    if (ta_ok) ast_free(&ta);
    free(olbl);
    free(nlbl);
    free(os);
    free(ns);
    return rc;
}

int cmd_git_install(int argc, char **argv, const char *argv0) {
    bool loc = false, glb = false;
    bool wdiff = false, uninst = false;

    for (int i = 0; i < argc; ++i) {
        if (strcmp(argv[i], "--local") == 0) loc = true;
        else if (strcmp(argv[i], "--global") == 0) glb = true;
        else if (strcmp(argv[i], "--with-diff") == 0) wdiff = true;
        else if (strcmp(argv[i], "--uninstall") == 0) uninst = true;
        else {
            fprintf(stderr, "Usage: mvdiff git-install [--local|--global] [--with-diff] [--uninstall]\n");
            return 2;
        }
    }
    if (loc && glb) {
        fprintf(stderr, "mvdiff: cannot specify both --local and --global\n");
        return 2;
    }

    const char *sc = glb ? "--global" : "--local";
    int rc = 1;
    char *bin = NULL, *qbin = NULL;
    char *drv = NULL, *dt = NULL, *xd = NULL;
    char *ap = NULL;

    ap = get_attrs_path(glb);
    if (!ap) goto cleanup;
    // fprintf(stderr, "attrs=%s\n", ap);

    if (uninst) {
        if (cfg_unset(sc, "merge.mvdiff.name") != 0 ||
            cfg_unset(sc, "merge.mvdiff.driver") != 0 ||
            cfg_unset(sc, "difftool.mvdiff.cmd") != 0 ||
            cfg_unset(sc, "diff.external") != 0) {
            fprintf(stderr, "mvdiff: failed to unset git config entries\n");
            goto cleanup;
        }
        if (!rm_attr(ap, ATTR_LINE)) goto cleanup;
        printf("uninstalled mvdiff git integration (%s)\n", glb ? "global" : "local");
        rc = 0;
        goto cleanup;
    }

    bin = find_bin(argv0);
    if (!bin) {
        fprintf(stderr, "mvdiff: could not resolve absolute path for '%s'\n", argv0 ? argv0 : "");
        goto cleanup;
    }
    qbin = sh_quote(bin);
    if (!qbin) goto cleanup;

    size_t ql = strlen(qbin);
    drv = malloc(ql + 32);
    dt = malloc(ql + 32);
    if (!drv || !dt) goto cleanup;
    snprintf(drv, ql + 32, "%s merge %%O %%A %%B -o %%A", qbin);
    snprintf(dt, ql + 32, "%s show \"$LOCAL\" \"$REMOTE\"", qbin);

    if (wdiff) {
        xd = malloc(ql + 16);
        if (!xd) goto cleanup;
        snprintf(xd, ql + 16, "%s git-diff", qbin);
    }

    if (cfg_set(sc, "merge.mvdiff.name", "mvdiff move-aware 3-way merge") != 0 ||
        cfg_set(sc, "merge.mvdiff.driver", drv) != 0 ||
        cfg_set(sc, "difftool.mvdiff.cmd", dt) != 0) {
        fprintf(stderr, "mvdiff: failed to write git config entries\n");
        goto cleanup;
    }
    if (wdiff && cfg_set(sc, "diff.external", xd) != 0) {
        fprintf(stderr, "mvdiff: failed to write diff.external\n");
        goto cleanup;
    }

    if (!add_attr(ap, ATTR_LINE)) goto cleanup;

    printf("installed mvdiff git integration (%s): %s\n", glb ? "global" : "local", bin);
    printf("attributes: %s\n", ap);
    rc = 0;

cleanup:
    free(ap);
    free(xd);
    free(dt);
    free(drv);
    free(qbin);
    free(bin);
    return rc;
}

static int spawn_in(char *const argv[], const char *data, size_t len) {
    int fd[2];
    if (pipe(fd) != 0) return -1;
    pid_t pid = fork();
    if (pid < 0) {
        close(fd[0]);
        close(fd[1]);
        return -1;
    }
    if (pid == 0) {
        close(fd[1]);
        if (dup2(fd[0], STDIN_FILENO) < 0) _exit(127);
        close(fd[0]);
        execvp(argv[0], argv);
        _exit(127);
    }
    close(fd[0]);
    size_t off = 0;
    while (off < len) {
        ssize_t nw = write(fd[1], data + off, len - off);
        if (nw < 0) {
            if (errno == EINTR) continue;
            break;
        }
        off += (size_t)nw;
    }
    close(fd[1]);
    int st = 0;
    while (waitpid(pid, &st, 0) < 0)
        if (errno != EINTR) return -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

typedef struct {
    char   **v;
    uint32_t cnt;
    uint32_t cap;
} Svec;

static void gsv_free(Svec *sv) {
    for (uint32_t i = 0; i < sv->cnt; i++) free(sv->v[i]);
    free(sv->v);
    memset(sv, 0, sizeof(*sv));
}

static bool sv_uniq(Svec *sv, const char *s) {
    if (!s || !*s) return true;
    for (uint32_t i = 0; i < sv->cnt; i++) {
        if (strcmp(sv->v[i], s) == 0) return true;
    }
    if (sv->cnt >= sv->cap) {
        uint32_t cap = sv->cap ? sv->cap << 1 : 32;
        char **p = realloc(sv->v, (size_t)cap * sizeof(*p));
        if (!p) return false;
        sv->v = p;
        sv->cap = cap;
    }
    sv->v[sv->cnt] = strdup(s);
    if (!sv->v[sv->cnt]) return false;
    sv->cnt++;
    return true;
}

typedef struct {
    FileInput *v;
    uint32_t   cnt;
    uint32_t   cap;
} Sfv;

static void sfv_free(Sfv *fv) {
    for (uint32_t i = 0; i < fv->cnt; i++) {
        free((void *)fv->v[i].name);
        free((void *)fv->v[i].data);
    }
    free(fv->v);
    memset(fv, 0, sizeof(*fv));
}

static bool sfv_add(Sfv *fv, const char *name, char *data, size_t len) {
    if (fv->cnt >= fv->cap) {
        uint32_t cap = fv->cap ? fv->cap << 1 : 32;
        FileInput *p = realloc(fv->v, (size_t)cap * sizeof(*p));
        if (!p) return false;
        fv->v = p;
        fv->cap = cap;
    }
    char *nc = strdup(name);
    if (!nc) return false;
    fv->v[fv->cnt++] = (FileInput){ nc, data, len };
    return true;
}

static bool grab_changed(const char *a, const char *b, Svec *out) {
    char *cmd[] = { "git", "diff", "--name-only", (char *)a, (char *)b, NULL };
    char *buf = NULL;
    size_t len = 0;
    if (spawn_cap_raw(cmd, &buf, &len, true) != 0) {
        free(buf);
        return false;
    }
    char *p = buf;
    while (p && *p) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = '\0';
        if (!sv_uniq(out, p)) {
            free(buf);
            return false;
        }
        p = nl ? nl + 1 : NULL;
    }
    free(buf);
    return true;
}

static bool chk_special_mode(const char *rev, const char *path) {
    char *cmd[] = { "git", "ls-tree", (char *)rev, "--", (char *)path, NULL };
    char *out = NULL;
    int rc = spawn_cap(cmd, &out);
    bool sp = false;
    if (rc == 0 && out && (strncmp(out, "120000 ", 7) == 0 || strncmp(out, "160000 ", 7) == 0))
        sp = true;
    free(out);
    return sp;
}

static bool grab_blob(const char *rev, const char *path, char **outp, size_t *lenp) {
    size_t rl = strlen(rev), pl = strlen(path);
    char *spec = malloc(rl + pl + 2);
    if (!spec) return false;
    snprintf(spec, rl + pl + 2, "%s:%s", rev, path);
    char *cmd[] = { "git", "show", spec, NULL };
    char *buf = NULL;
    size_t len = 0;
    int rc = spawn_cap_raw(cmd, &buf, &len, true);
    free(spec);
    if (rc != 0) {
        free(buf);
        *outp = NULL;
        *lenp = 0;
        return false;
    }
    *outp = buf;
    *lenp = len;
    return true;
}

static bool get_oid(const char *rev, const char *path, char oid[65]) {
    size_t rl = strlen(rev), pl = strlen(path);
    char *spec = malloc(rl + pl + 2);
    if (!spec) return false;
    snprintf(spec, rl + pl + 2, "%s:%s", rev, path);
    char *cmd[] = { "git", "rev-parse", "--verify", "--quiet", spec, NULL };
    char *out = NULL;
    int rc = spawn_cap(cmd, &out);
    free(spec);
    bool ok = false;
    if (rc == 0 && out && strlen(out) >= 40 && strlen(out) <= 64) {
        memcpy(oid, out, strlen(out) + 1);
        ok = true;
    }
    free(out);
    return ok;
}

static bool stage_conflict(const char *b, const char *o, const char *t, const char *path) {
    char boid[65], ooid[65], toid[65];
    char buf[4096];
    int off = 0;
    if (get_oid(b, path, boid)) {
        int n = snprintf(buf + off, sizeof(buf) - (size_t)off, "100644 %s 1\t%s\n", boid, path);
        if (n > 0 && (size_t)(off + n) < sizeof(buf)) off += n;
    }
    if (get_oid(o, path, ooid)) {
        int n = snprintf(buf + off, sizeof(buf) - (size_t)off, "100644 %s 2\t%s\n", ooid, path);
        if (n > 0 && (size_t)(off + n) < sizeof(buf)) off += n;
    }
    if (get_oid(t, path, toid)) {
        int n = snprintf(buf + off, sizeof(buf) - (size_t)off, "100644 %s 3\t%s\n", toid, path);
        if (n > 0 && (size_t)(off + n) < sizeof(buf)) off += n;
    }
    if (!off) return false;
    char *cmd[] = { "git", "update-index", "--index-info", NULL };
    return spawn_in(cmd, buf, (size_t)off) == 0;
}

// git merge -s mvdiff: <base...> -- <head> <remote>
int cmd_git_merge_strategy(int argc, char **argv) {
    int sep = -1;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0) {
            sep = i;
            break;
        }
    }
    // punt rc 2 on octopus or criss-cross merges
    if (sep != 1 || argc - sep - 1 != 2)
        return 2;

    const char *brev = argv[0];
    const char *orev = argv[sep + 1];
    const char *trev = argv[sep + 2];

    Svec paths = { 0 };
    Sfv bfv = { 0 }, ofv = { 0 }, tfv = { 0 };
    MultiMergeResult res = { 0 };
    int rc = 2;

    if (!grab_changed(brev, orev, &paths) ||
        !grab_changed(brev, trev, &paths))
        goto cleanup;
    if (!paths.cnt) {
        rc = 0;
        goto cleanup;
    }

    // bail to git ort on symlinks submodules or conflicting binary files
    for (uint32_t i = 0; i < paths.cnt; i++) {
        const char *p = paths.v[i];
        if (chk_special_mode(brev, p) ||
            chk_special_mode(orev, p) ||
            chk_special_mode(trev, p))
            goto cleanup;

        char *bd = NULL, *od = NULL, *td = NULL;
        size_t bl = 0, ol = 0, tl = 0;
        bool hb = grab_blob(brev, p, &bd, &bl);
        bool ho = grab_blob(orev, p, &od, &ol);
        bool ht = grab_blob(trev, p, &td, &tl);

        bool bin = (hb && chk_bin(bd, bl)) ||
                   (ho && chk_bin(od, ol)) ||
                   (ht && chk_bin(td, tl));
        if (bin) {
            bool ochg = (ho != hb) || (ho && hb && (ol != bl || (bl && memcmp(od, bd, bl) != 0)));
            bool tchg = (ht != hb) || (ht && hb && (tl != bl || (bl && memcmp(td, bd, bl) != 0)));
            if (ochg && tchg) {
                free(bd); free(od); free(td);
                goto cleanup;
            }
            // take the non-conflicting binary side straight
            if (tchg) {
                if (ht) {
                    if (mk_par(p) && put_atomic(p, td, tl)) {
                        char *add_cmd[] = { "git", "add", "--", (char *)p, NULL };
                        spawn_wait(add_cmd);
                    }
                } else {
                    unlink(p);
                    char *rm_cmd[] = { "git", "rm", "-f", "--quiet", "--ignore-unmatch", "--", (char *)p, NULL };
                    spawn_wait(rm_cmd);
                }
            }
            free(bd); free(od); free(td);
            continue;
        }

        if (hb && !sfv_add(&bfv, p, bd, bl)) { free(bd); free(od); free(td); goto cleanup; }
        else if (!hb) free(bd);
        if (ho && !sfv_add(&ofv, p, od, ol)) { free(od); free(td); goto cleanup; }
        else if (!ho) free(od);
        if (ht && !sfv_add(&tfv, p, td, tl)) { free(td); goto cleanup; }
        else if (!ht) free(td);
    }

    if (!ast_merge_multifile(bfv.v, bfv.cnt, ofv.v, ofv.cnt, tfv.v, tfv.cnt, &res))
        goto cleanup;

    for (uint32_t i = 0; i < res.file_cnt; i++) {
        const MergedFile *mf = &res.files[i];
        if (mf->deleted) {
            unlink(mf->path);
            char *rm_cmd[] = { "git", "rm", "-f", "--quiet", "--ignore-unmatch", "--", mf->path, NULL };
            if (spawn_wait(rm_cmd) != 0) goto cleanup;
        } else if (mf->conflicts == 0) {
            if (!mk_par(mf->path) || !put_atomic(mf->path, mf->content, mf->len))
                goto cleanup;
            char *add_cmd[] = { "git", "add", "--", mf->path, NULL };
            if (spawn_wait(add_cmd) != 0) goto cleanup;
        } else {
            if (!mk_par(mf->path) || !put_atomic(mf->path, mf->content, mf->len))
                goto cleanup;
            if (!stage_conflict(brev, orev, trev, mf->path))
                goto cleanup;
        }
    }

    if (res.total_conflicts) {
        for (uint32_t i = 0; i < res.file_cnt; i++) {
            if (res.files[i].conflicts > 0)
                fprintf(stderr, "CONFLICT (content): Merge conflict in %s\n", res.files[i].path);
        }
        fprintf(stderr, "Automatic merge failed; fix conflicts and then commit the result.\n");
    } else if (res.cross_file_merges > 0) {
        fprintf(stderr, "mvdiff: merged %u file%s (%u cross-file move%s)\n",
                res.file_cnt, res.file_cnt == 1 ? "" : "s",
                res.cross_file_merges, res.cross_file_merges == 1 ? "" : "s");
    }
    rc = res.total_conflicts ? 1 : 0;

cleanup:
    multi_merge_free(&res);
    sfv_free(&tfv);
    sfv_free(&ofv);
    sfv_free(&bfv);
    gsv_free(&paths);
    return rc;
}
