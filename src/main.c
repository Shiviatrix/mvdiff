#define _POSIX_C_SOURCE 200809L

#include "ast.h"
#include "diff.h"
#include "git.h"
#include "merge.h"
#include "mergedir.h"
#include "multi.h"
#include "patch.h"
#include "show.h"
#include "util.h"
#include "walk.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define MVDIFF_VERSION "0.1.0"

static bool is_help_flag(const char *s) {
    return strcmp(s, "-h") == 0 || strcmp(s, "--help") == 0;
}

static char *grab_txt(const char *path, size_t *out_n) {
    char *buf = grab_file(path, out_n);
    if (!buf) {
        fprintf(stderr, "fatal: cannot open '%s'\n", path);
        return NULL;
    }
    if (is_bin(buf, *out_n)) {
        fprintf(stderr, "fatal: binary file not supported: %s\n", path);
        free(buf);
        return NULL;
    }
    return buf;
}

static bool chk_mode(const char *s, ParseMode *m, bool *exp) {
    if (strcmp(s, "--braces") == 0) *m = PARSE_BRACES;
    else if (strcmp(s, "--indent") == 0) *m = PARSE_INDENT;
    else return false;
    *exp = true;
    return true;
}

static void usage(FILE *out) {
    fprintf(out,
            "usage: mvdiff [-v | --version] [-h | --help] [-P | --no-pager] <command> [<args>]\n"
            "\n"
            "Inspect changes\n"
            "   show         Show a move-aware unified diff\n"
            "   stat         Show line and move statistics\n"
            "   diff-dirs    Find code blocks moved between files\n"
            "\n"
            "Patch and merge\n"
            "   diff         Save a reversible move-aware patch\n"
            "   apply        Apply or undo (-R) a saved patch\n"
            "   merge        Move-aware 3-way merge of one file\n"
            "   merge-dirs   Cross-file 3-way merge across directories\n"
            "\n"
            "Git history and integration\n"
            "   trace        Walk a line range through git history\n"
            "   backport     Port a fix commit onto an older branch\n"
            "   git-install  Configure git merge driver and difftool\n"
            "   git-diff     Helper used when hooked into git diff\n"
            "\n"
            "Run 'mvdiff <command> --help' for details on a command.\n");
}

static void print_cmd_help(FILE *out, const char *cmd) {
    if (strcmp(cmd, "show") == 0) {
        fprintf(out, "usage: mvdiff show <old> <new> [-i] [--color[=auto|always|never] | --no-color] [--no-pager] [--braces | --indent]\n");
    } else if (strcmp(cmd, "diff") == 0) {
        fprintf(out, "usage: mvdiff diff <old> <new> [-o <out>] [--braces | --indent]\n");
    } else if (strcmp(cmd, "stat") == 0) {
        fprintf(out, "usage: mvdiff stat <old> <new> [--porcelain] [--color[=auto|always|never] | --no-color] [--braces | --indent]\n");
    } else if (strcmp(cmd, "apply") == 0) {
        fprintf(out, "usage: mvdiff apply [-R] <file> <patch> [-o <out>] [--braces | --indent]\n");
    } else if (strcmp(cmd, "merge") == 0) {
        fprintf(out, "usage: mvdiff merge <base> <ours> <theirs> [-o <out>] [--braces | --indent]\n");
    } else if (strcmp(cmd, "diff-dirs") == 0) {
        fprintf(out, "usage: mvdiff diff-dirs <old_dir> <new_dir> [--no-pager]\n");
    } else if (strcmp(cmd, "merge-dirs") == 0) {
        fprintf(out, "usage: mvdiff merge-dirs <base_dir> <ours_dir> <theirs_dir> -o <out_dir>\n");
    } else if (strcmp(cmd, "trace") == 0) {
        fprintf(out, "usage: mvdiff trace <file>:<start>-<end> [<from-ref>..<to-ref>] [--color[=auto|always|never] | --no-color] [--no-pager]\n");
    } else if (strcmp(cmd, "backport") == 0) {
        fprintf(out, "usage: mvdiff backport <fix-commit> [--onto <target-ref>] [--exclude <path>] [-i] [--dry-run]\n");
    } else if (strcmp(cmd, "git-install") == 0) {
        fprintf(out, "usage: mvdiff git-install [--local | --global] [--with-diff] [--uninstall]\n");
    } else if (strcmp(cmd, "git-diff") == 0) {
        fprintf(out, "usage: mvdiff git-diff <path> <old> <old-hex> <old-mode> <new> <new-hex> <new-mode>\n");
    } else {
        usage(out);
    }
}

static int do_show(int argc, char **argv) {
    const char *op = NULL, *np = NULL;
    bool inter = false, no_pager = false, exp = false;
    ColorMode cm = COLOR_AUTO;
    ParseMode mode = PARSE_BRACES;

    for (int i = 0; i < argc; i++) {
        if (is_help_flag(argv[i])) {
            print_cmd_help(stdout, "show");
            return 0;
        } else if (strcmp(argv[i], "-i") == 0) inter = true;
        else if (strcmp(argv[i], "--no-pager") == 0 || strcmp(argv[i], "-P") == 0) no_pager = true;
        else if (parse_color_arg(argv[i], &cm)) continue;
        else if (chk_mode(argv[i], &mode, &exp)) continue;
        else if (!op) op = argv[i];
        else if (!np) np = argv[i];
        else {
            print_cmd_help(stderr, "show");
            return 2;
        }
    }
    if (!op || !np) {
        print_cmd_help(stderr, "show");
        return 2;
    }
    if (!exp) mode = ast_detect_mode(op);

    size_t ol = 0, nl = 0;
    char *os = grab_txt(op, &ol);
    char *ns = grab_txt(np, &nl);
    if (!os || !ns) {
        free(os);
        free(ns);
        return 2;
    }

    AstTree ta = { 0 }, tb = { 0 };
    DiffResult dr = { 0 };
    int rc = 2;
    if (!ast_parse(&ta, os, ol, mode) ||
        !ast_parse(&tb, ns, nl, mode) ||
        !ast_diff(&ta, &tb, &dr)) {
        fprintf(stderr, "fatal: failed to diff '%s' and '%s'\n", op, np);
        goto out;
    }

    bool tty = isatty(STDOUT_FILENO) != 0;
    bool col = want_color(cm, tty);
    pager_t pg;
    pager_open(&pg, no_pager || inter);
    rc = mvdiff_show(&ta, &tb, &dr, op, np, col, inter, pg.fp) ? 0 : 2;
    pager_close(&pg);

out:
    diff_result_free(&dr);
    ast_free(&tb);
    ast_free(&ta);
    free(ns);
    free(os);
    return rc;
}

static int do_diff(int argc, char **argv, bool stat_only) {
    const char *op = NULL, *np = NULL, *outp = NULL;
    bool exp = false, porcelain = false;
    ColorMode cm = COLOR_AUTO;
    ParseMode mode = PARSE_BRACES;

    for (int i = 0; i < argc; i++) {
        if (is_help_flag(argv[i])) {
            print_cmd_help(stdout, stat_only ? "stat" : "diff");
            return 0;
        } else if (!stat_only && strcmp(argv[i], "-o") == 0 && i + 1 < argc) outp = argv[++i];
        else if (stat_only && strcmp(argv[i], "--porcelain") == 0) porcelain = true;
        else if (stat_only && parse_color_arg(argv[i], &cm)) continue;
        else if (chk_mode(argv[i], &mode, &exp)) continue;
        else if (!op) op = argv[i];
        else if (!np) np = argv[i];
        else {
            print_cmd_help(stderr, stat_only ? "stat" : "diff");
            return 2;
        }
    }
    if (!op || !np) {
        print_cmd_help(stderr, stat_only ? "stat" : "diff");
        return 2;
    }
    if (!exp) mode = ast_detect_mode(op);

    size_t ol = 0, nl = 0;
    char *os = grab_txt(op, &ol);
    char *ns = grab_txt(np, &nl);
    if (!os || !ns) {
        free(os);
        free(ns);
        return 2;
    }

    AstTree ta = { 0 }, tb = { 0 };
    DiffResult dr = { 0 };
    MovePatch p = { 0 };
    int rc = 2;
    if (!ast_parse(&ta, os, ol, mode) ||
        !ast_parse(&tb, ns, nl, mode) ||
        !ast_diff(&ta, &tb, &dr)) {
        fprintf(stderr, "fatal: failed to diff '%s' and '%s'\n", op, np);
        goto out;
    }

    if (stat_only) {
        uint32_t mv = 0, inn = 0;
        for (uint32_t i = 0; i < dr.op_cnt; i++) {
            if (dr.ops[i].kind == DIFF_MOVE) {
                mv++;
                inn += dr.ops[i].inner_cnt;
            }
        }
        if (porcelain) {
            printf("old_lines=%u new_lines=%u ops=%u moves=%u kept=%u moved=%u "
                   "deleted=%u inserted=%u move_inner_edits=%u\n",
                   ta.line_cnt, tb.line_cnt, dr.op_cnt, mv,
                   dr.kept_lines, dr.moved_lines,
                   dr.deleted_lines, dr.inserted_lines, inn);
        } else {
            bool col = want_color(cm, isatty(STDOUT_FILENO) != 0);
            printf(" %s => %s | %u moved (%u block%s), %u insertion%s(%s+%s), %u deletion%s(%s-%s)",
                   op, np,
                   dr.moved_lines, mv, mv == 1 ? "" : "s",
                   dr.inserted_lines, dr.inserted_lines == 1 ? "" : "s",
                   col ? "\x1b[32m" : "", col ? "\x1b[0m" : "",
                   dr.deleted_lines, dr.deleted_lines == 1 ? "" : "s",
                   col ? "\x1b[31m" : "", col ? "\x1b[0m" : "");
            if (inn > 0)
                printf(", %u inner edit%s", inn, inn == 1 ? "" : "s");
            fputc('\n', stdout);
        }
        rc = 0;
        goto out;
    }

    if (!patch_build(&ta, &tb, &dr, &p)) {
        fprintf(stderr, "fatal: failed to build patch\n");
        goto out;
    }

    FILE *fp = stdout;
    if (outp) {
        fp = fopen(outp, "wb");
        if (!fp) {
            fprintf(stderr, "fatal: cannot write '%s'\n", outp);
            goto out;
        }
    }
    bool ok = patch_serialize(&p, fp);
    if (outp && fclose(fp) != 0) ok = false;
    rc = ok ? 0 : 2;

out:
    patch_free(&p);
    diff_result_free(&dr);
    ast_free(&tb);
    ast_free(&ta);
    free(ns);
    free(os);
    return rc;
}

static int do_apply(int argc, char **argv) {
    const char *sp = NULL, *pp = NULL, *outp = NULL;
    bool rev = false, exp = false;
    ParseMode mode = PARSE_BRACES;

    for (int i = 0; i < argc; i++) {
        if (is_help_flag(argv[i])) {
            print_cmd_help(stdout, "apply");
            return 0;
        } else if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) outp = argv[++i];
        else if (strcmp(argv[i], "-R") == 0) rev = true;
        else if (chk_mode(argv[i], &mode, &exp)) continue;
        else if (!sp) sp = argv[i];
        else if (!pp) pp = argv[i];
        else {
            print_cmd_help(stderr, "apply");
            return 2;
        }
    }
    if (!sp || !pp) {
        print_cmd_help(stderr, "apply");
        return 2;
    }
    if (!exp) mode = ast_detect_mode(sp);

    size_t sl = 0, pl = 0;
    char *ss = grab_txt(sp, &sl);
    char *ps = grab_file(pp, &pl);
    if (!ss || !ps) {
        if (!ps && ss) fprintf(stderr, "fatal: cannot open '%s'\n", pp);
        free(ss);
        free(ps);
        return 2;
    }

    AstTree ts = { 0 };
    MovePatch p = { 0 };
    int rc = 2;
    if (!ast_parse(&ts, ss, sl, mode)) goto out;
    if (!patch_parse(ps, pl, &p)) {
        fprintf(stderr, "error: invalid patch file '%s'\n", pp);
        goto out;
    }

    FILE *tmp = tmpfile();
    if (!tmp) goto out;

    bool ok = rev ? patch_apply_reverse(&ts, &p, tmp)
                  : patch_apply_exact(&ts, &p, tmp);
    if (ok) {
        fflush(tmp);
        long sz = ftell(tmp);
        rewind(tmp);
        if (sz >= 0) {
            char *buf = malloc((size_t)sz + 1);
            if (buf && (!sz || fread(buf, 1, (size_t)sz, tmp) == (size_t)sz)) {
                if (outp) {
                    rc = dump_file(outp, buf, (size_t)sz) ? 0 : 2;
                    if (rc != 0) fprintf(stderr, "fatal: cannot write '%s'\n", outp);
                } else {
                    rc = (!sz || fwrite(buf, 1, (size_t)sz, stdout) == (size_t)sz) ? 0 : 2;
                }
            }
            free(buf);
        }
    } else {
        fprintf(stderr, "error: patch failed to apply\n");
    }
    fclose(tmp);

out:
    patch_free(&p);
    ast_free(&ts);
    free(ps);
    free(ss);
    return rc;
}

static int do_merge(int argc, char **argv) {
    const char *bp = NULL, *op = NULL, *tp = NULL, *outp = NULL;
    bool exp = false;
    ParseMode mode = PARSE_BRACES;

    for (int i = 0; i < argc; i++) {
        if (is_help_flag(argv[i])) {
            print_cmd_help(stdout, "merge");
            return 0;
        } else if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) outp = argv[++i];
        else if (chk_mode(argv[i], &mode, &exp)) continue;
        else if (!bp) bp = argv[i];
        else if (!op) op = argv[i];
        else if (!tp) tp = argv[i];
        else {
            print_cmd_help(stderr, "merge");
            return 2;
        }
    }
    if (!bp || !op || !tp) {
        print_cmd_help(stderr, "merge");
        return 2;
    }
    if (!exp) mode = ast_detect_mode(bp);

    size_t bl = 0, ol = 0, tl = 0;
    char *bs = grab_txt(bp, &bl);
    char *os = grab_txt(op, &ol);
    char *ts = grab_txt(tp, &tl);
    if (!bs || !os || !ts) {
        free(bs);
        free(os);
        free(ts);
        return 2;
    }

    AstTree tb = { 0 }, to = { 0 }, tt = { 0 };
    int rc = 2;
    if (!ast_parse(&tb, bs, bl, mode) ||
        !ast_parse(&to, os, ol, mode) ||
        !ast_parse(&tt, ts, tl, mode)) {
        goto out;
    }

#if 0
    // broke when git passed -o ours (truncated input before read)
    FILE *fp = outp ? fopen(outp, "wb") : stdout;
#endif
    // spool via tmpfile so -o ours works in place
    FILE *tmp = tmpfile();
    if (tmp) {
        MergeResult st = { 0 };
        if (ast_merge3(&tb, &to, &tt, tmp, &st)) {
            fflush(tmp);
            long sz = ftell(tmp);
            rewind(tmp);
            if (sz >= 0) {
                char *buf = malloc((size_t)sz + 1);
                if (buf && (!sz || fread(buf, 1, (size_t)sz, tmp) == (size_t)sz)) {
                    bool ok = outp ? dump_file(outp, buf, (size_t)sz)
                                   : (!sz || fwrite(buf, 1, (size_t)sz, stdout) == (size_t)sz);
                    if (ok) {
                        if (st.conflicts) {
                            fprintf(stderr, "CONFLICT (content): Merge conflict in %s (%u conflict%s)\n",
                                    op, st.conflicts, st.conflicts == 1 ? "" : "s");
                            fprintf(stderr, "Automatic merge failed; fix conflicts and then commit the result.\n");
                        } else if (st.auto_merged_moves && st.auto_merged_edits) {
                            fprintf(stderr, "Auto-merging %s (%u moved block%s, %u edit%s)\n",
                                    op, st.auto_merged_moves, st.auto_merged_moves == 1 ? "" : "s",
                                    st.auto_merged_edits, st.auto_merged_edits == 1 ? "" : "s");
                        } else if (st.auto_merged_moves) {
                            fprintf(stderr, "Auto-merging %s (%u moved block%s)\n",
                                    op, st.auto_merged_moves, st.auto_merged_moves == 1 ? "" : "s");
                        } else if (st.auto_merged_edits) {
                            fprintf(stderr, "Auto-merging %s (%u edit%s)\n",
                                    op, st.auto_merged_edits, st.auto_merged_edits == 1 ? "" : "s");
                        } else {
                            fprintf(stderr, "Auto-merging %s\n", op);
                        }
                        rc = st.conflicts ? 1 : 0;
                    } else if (outp) {
                        fprintf(stderr, "fatal: cannot write '%s'\n", outp);
                    }
                }
                free(buf);
            }
        }
        fclose(tmp);
    }

out:
    ast_free(&tt);
    ast_free(&to);
    ast_free(&tb);
    free(ts);
    free(os);
    free(bs);
    return rc;
}

typedef struct {
    FileInput *v;
    uint32_t   cnt;
    uint32_t   cap;
} Fvec;

static void fv_free(Fvec *fv) {
    for (uint32_t i = 0; i < fv->cnt; i++) {
        free((void *)fv->v[i].name);
        free((void *)fv->v[i].data);
    }
    free(fv->v);
    fv->v = NULL;
    fv->cnt = 0;
    fv->cap = 0;
}

static bool fv_add(Fvec *fv, const char *name, char *data, size_t len) {
    if (fv->cnt >= fv->cap) {
        uint32_t cap = fv->cap ? fv->cap << 1 : 32;
        FileInput *p = realloc(fv->v, (size_t)cap * sizeof(*p));
        if (!p) return false;
        fv->v = p;
        fv->cap = cap;
    }
    size_t n = strlen(name);
    char *cp = malloc(n + 1);
    if (!cp) return false;
    memcpy(cp, name, n + 1);
    fv->v[fv->cnt++] = (FileInput){ cp, data, len };
    return true;
}

static bool walk_dir(const char *root, const char *rel, Fvec *fv) {
    DIR *dp = opendir(root);
    if (!dp) {
        fprintf(stderr, "fatal: cannot open directory '%s'\n", root);
        return false;
    }
    struct dirent *de;
    char path[4096], rp[4096];
    while ((de = readdir(dp)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 ||
            strcmp(de->d_name, "..") == 0 ||
            strcmp(de->d_name, ".git") == 0)
            continue;
        int n = snprintf(path, sizeof(path), "%s/%s", root, de->d_name);
        int rn = (rel && *rel) ? snprintf(rp, sizeof(rp), "%s/%s", rel, de->d_name)
                               : snprintf(rp, sizeof(rp), "%s", de->d_name);
        if (n < 0 || (size_t)n >= sizeof(path) || rn < 0 || (size_t)rn >= sizeof(rp)) continue;
        struct stat st;
        if (lstat(path, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            if (!walk_dir(path, rp, fv)) {
                closedir(dp);
                return false;
            }
        } else if (S_ISREG(st.st_mode)) {
            size_t len = 0;
            char *buf = grab_file(path, &len);
            if (!buf) continue;
            if (is_bin(buf, len)) {
                free(buf);
                continue;
            }
            if (!fv_add(fv, rp, buf, len)) {
                free(buf);
                closedir(dp);
                return false;
            }
        }
    }
    closedir(dp);
    return true;
}

static int do_diff_dirs(int argc, char **argv) {
    const char *od = NULL, *nd = NULL;
    bool no_pager = false;
    for (int i = 0; i < argc; i++) {
        if (is_help_flag(argv[i])) {
            print_cmd_help(stdout, "diff-dirs");
            return 0;
        } else if (strcmp(argv[i], "--no-pager") == 0 || strcmp(argv[i], "-P") == 0) {
            no_pager = true;
        } else if (!od) od = argv[i];
        else if (!nd) nd = argv[i];
        else {
            print_cmd_help(stderr, "diff-dirs");
            return 2;
        }
    }
    if (!od || !nd) {
        print_cmd_help(stderr, "diff-dirs");
        return 2;
    }
    Fvec ofv = { 0 }, nfv = { 0 };
    if (!walk_dir(od, "", &ofv) || !walk_dir(nd, "", &nfv)) {
        fv_free(&nfv);
        fv_free(&ofv);
        return 2;
    }

    CrossFileMove *mv = NULL;
    uint32_t cnt = 0;
    if (!ast_diff_multifile(ofv.v, ofv.cnt, nfv.v, nfv.cnt, &mv, &cnt)) {
        fprintf(stderr, "fatal: failed to diff directories\n");
        fv_free(&nfv);
        fv_free(&ofv);
        return 2;
    }

    pager_t pg;
    pager_open(&pg, no_pager);
    if (cnt == 0) {
        fprintf(pg.fp, "No cross-file moves found.\n");
    } else {
        for (uint32_t i = 0; i < cnt; i++) {
            const CrossFileMove *m = &mv[i];
            fprintf(pg.fp, " %s:%u-%u => %s:%u-%u | %u line%s moved",
                    ofv.v[m->old_file].name, m->old_line + 1, m->old_line + m->old_len,
                    nfv.v[m->new_file].name, m->new_line + 1, m->new_line + m->new_len,
                    m->matched_lines, m->matched_lines == 1 ? "" : "s");
            if (m->delta_indent != 0 && m->inner_cnt > 0)
                fprintf(pg.fp, " (%+d indent, %u edit%s)", (int)m->delta_indent, m->inner_cnt, m->inner_cnt == 1 ? "" : "s");
            else if (m->delta_indent != 0)
                fprintf(pg.fp, " (%+d indent)", (int)m->delta_indent);
            else if (m->inner_cnt > 0)
                fprintf(pg.fp, " (%u edit%s)", m->inner_cnt, m->inner_cnt == 1 ? "" : "s");
            fputc('\n', pg.fp);
        }
        fprintf(pg.fp, "%u cross-file move%s\n", cnt, cnt == 1 ? "" : "s");
    }
    pager_close(&pg);

    free(mv);
    fv_free(&nfv);
    fv_free(&ofv);
    return 0;
}

static int do_merge_dirs(int argc, char **argv) {
    const char *bd = NULL, *od = NULL, *td = NULL, *outd = NULL;
    for (int i = 0; i < argc; i++) {
        if (is_help_flag(argv[i])) {
            print_cmd_help(stdout, "merge-dirs");
            return 0;
        } else if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) outd = argv[++i];
        else if (!bd) bd = argv[i];
        else if (!od) od = argv[i];
        else if (!td) td = argv[i];
        else {
            print_cmd_help(stderr, "merge-dirs");
            return 2;
        }
    }
    if (!bd || !od || !td || !outd) {
        print_cmd_help(stderr, "merge-dirs");
        return 2;
    }

    Fvec bfv = { 0 }, ofv = { 0 }, tfv = { 0 };
    MultiMergeResult res = { 0 };
    int rc = 2;

    if (!walk_dir(bd, "", &bfv) ||
        !walk_dir(od, "", &ofv) ||
        !walk_dir(td, "", &tfv))
        goto out;
    if (!ast_merge_multifile(bfv.v, bfv.cnt, ofv.v, ofv.cnt, tfv.v, tfv.cnt, &res)) {
        fprintf(stderr, "fatal: directory merge failed\n");
        goto out;
    }
    if (!mk_dirs(outd)) {
        fprintf(stderr, "fatal: cannot create '%s'\n", outd);
        goto out;
    }

    char dst[4096], par[4096];
    for (uint32_t i = 0; i < res.file_cnt; i++) {
        const MergedFile *mf = &res.files[i];
        if (mf->deleted) continue;
        int n = snprintf(dst, sizeof(dst), "%s/%s", outd, mf->path);
        if (n < 0 || (size_t)n >= sizeof(dst)) goto out;
        char *sl = strrchr(dst, '/');
        if (sl && sl != dst) {
            size_t pn = (size_t)(sl - dst);
            memcpy(par, dst, pn);
            par[pn] = '\0';
            if (!mk_dirs(par)) goto out;
        }
        if (!dump_file(dst, mf->content, mf->len)) {
            fprintf(stderr, "fatal: cannot write '%s'\n", dst);
            goto out;
        }
    }

    if (res.total_conflicts) {
        for (uint32_t i = 0; i < res.file_cnt; i++) {
            if (res.files[i].conflicts > 0)
                fprintf(stderr, "CONFLICT (content): Merge conflict in %s\n", res.files[i].path);
        }
        fprintf(stderr, "Automatic merge failed; fix conflicts and then commit the result.\n");
    } else if (res.cross_file_merges > 0) {
        fprintf(stderr, "Merged %u file%s into %s (%u cross-file move%s)\n",
                res.file_cnt, res.file_cnt == 1 ? "" : "s", outd,
                res.cross_file_merges, res.cross_file_merges == 1 ? "" : "s");
    } else {
        fprintf(stderr, "Merged %u file%s into %s\n",
                res.file_cnt, res.file_cnt == 1 ? "" : "s", outd);
    }
    rc = res.total_conflicts ? 1 : 0;

out:
    multi_merge_free(&res);
    fv_free(&tfv);
    fv_free(&ofv);
    fv_free(&bfv);
    return rc;
}

int main(int argc, char **argv) {
    // symlink git-merge-mvdiff dispatches here for git merge -s mvdiff
    if (argc >= 1 && argv[0]) {
        const char *b = strrchr(argv[0], '/');
        b = b ? b + 1 : argv[0];
        if (strcmp(b, "git-merge-mvdiff") == 0)
            return cmd_git_merge_strategy(argc - 1, argv + 1);
    }

    int idx = 1;
    while (idx < argc) {
        if (strcmp(argv[idx], "-P") == 0 || strcmp(argv[idx], "--no-pager") == 0) {
            setenv("MVDIFF_PAGER", "cat", 1);
            idx++;
        } else if (strcmp(argv[idx], "-v") == 0 || strcmp(argv[idx], "--version") == 0) {
            printf("mvdiff version %s\n", MVDIFF_VERSION);
            return 0;
        } else if (is_help_flag(argv[idx])) {
            usage(stdout);
            return 0;
        } else {
            break;
        }
    }

    if (idx >= argc) {
        usage(stderr);
        return 2;
    }

    const char *cmd = argv[idx];
    int sub_argc = argc - idx - 1;
    char **sub_argv = argv + idx + 1;

    if (strcmp(cmd, "help") == 0) {
        if (sub_argc >= 1) print_cmd_help(stdout, sub_argv[0]);
        else usage(stdout);
        return 0;
    }
    if (strcmp(cmd, "show") == 0) return do_show(sub_argc, sub_argv);
    if (strcmp(cmd, "diff") == 0) return do_diff(sub_argc, sub_argv, false);
    if (strcmp(cmd, "stat") == 0) return do_diff(sub_argc, sub_argv, true);
    if (strcmp(cmd, "apply") == 0) return do_apply(sub_argc, sub_argv);
    if (strcmp(cmd, "merge") == 0) return do_merge(sub_argc, sub_argv);
    if (strcmp(cmd, "merge-dirs") == 0) return do_merge_dirs(sub_argc, sub_argv);
    if (strcmp(cmd, "diff-dirs") == 0) return do_diff_dirs(sub_argc, sub_argv);
    if (strcmp(cmd, "trace") == 0) return cmd_trace(sub_argc, sub_argv);
    if (strcmp(cmd, "backport") == 0) return cmd_backport(sub_argc, sub_argv);
    if (strcmp(cmd, "git-install") == 0) {
        if (sub_argc >= 1 && is_help_flag(sub_argv[0])) {
            print_cmd_help(stdout, "git-install");
            return 0;
        }
        return cmd_git_install(sub_argc, sub_argv, argv[0]);
    }
    if (strcmp(cmd, "git-diff") == 0) {
        if (sub_argc >= 1 && is_help_flag(sub_argv[0])) {
            print_cmd_help(stdout, "git-diff");
            return 0;
        }
        return cmd_git_ext_diff(sub_argc, sub_argv);
    }
    if (strcmp(cmd, "git-merge-strategy") == 0) return cmd_git_merge_strategy(sub_argc, sub_argv);

    fprintf(stderr, "mvdiff: '%s' is not a mvdiff command. See 'mvdiff --help'.\n", cmd);
    return 2;
}
