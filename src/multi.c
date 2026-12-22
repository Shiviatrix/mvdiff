#include "multi.h"
#include "diff.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MIN_CF_LINES 4u

typedef struct {
    char  *p;
    size_t n;
    size_t cap;
} Mb;

static bool mb_add(Mb *b, const char *s, size_t n) {
    if (b->n + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap << 1 : 4096;
        while (cap < b->n + n + 1) cap <<= 1;
        char *q = realloc(b->p, cap);
        if (!q) return false;
        b->p = q;
        b->cap = cap;
    }
    if (n) memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = '\0';
    return true;
}

typedef struct {
    uint32_t st;
    uint32_t len;
    uint32_t sep; // sep idx or UINT32_MAX
} Fspan;

static bool glue_files(const FileInput *fs, uint32_t cnt, const char *tag,
                       AstTree *tr, Fspan **sp_out) {
    Mb buf = { 0 };
    Fspan *sp = cnt ? malloc((size_t)cnt * sizeof(*sp)) : NULL;
    if (cnt && !sp) return false;

    uint32_t ln = 0;
    char sep[128];

    for (uint32_t i = 0; i < cnt; ++i) {
        sp[i].st = ln;
        uint32_t nf = 0;
        for (size_t k = 0; k < fs[i].len; ++k)
            if (fs[i].data[k] == '\n') ++nf;
        bool nl = (fs[i].len > 0 && fs[i].data[fs[i].len-1u] != '\n');
        if (nl) ++nf;

        if (!mb_add(&buf, fs[i].data, fs[i].len)) {
            free(buf.p);
            free(sp);
            return false;
        }
        if (nl && !mb_add(&buf, "\n", 1u)) {
            free(buf.p);
            free(sp);
            return false;
        }

        sp[i].len = nf;
        ln += nf;

        if (i + 1u < cnt) {
            /* sentinel line stops blocks from merging across files */
            int n = snprintf(sep, sizeof(sep), "__MVDIFF_%s_FILE_SEP_%u__\n", tag, i);
            if (!mb_add(&buf, sep, (size_t)n)) {
                free(buf.p);
                free(sp);
                return false;
            }
            sp[i].sep = ln++;
        } else {
            sp[i].sep = UINT32_MAX;
        }
    }

    bool ok = ast_parse(tr, buf.p, buf.n, PARSE_BRACES);
    free(buf.p);
    if (!ok) {
        free(sp);
        return false;
    }
    *sp_out = sp;
    return true;
}

static bool find_fspan(const Fspan *sp, uint32_t cnt, uint32_t ln,
                       uint32_t *fidx, uint32_t *lidx) {
    for (uint32_t i = 0; i < cnt; ++i) {
        if (ln >= sp[i].st && ln < sp[i].st + sp[i].len) {
            *fidx = i;
            *lidx = ln - sp[i].st;
            return true;
        }
    }
    return false; // sep
}

static bool add_cfm(CrossFileMove **arr, uint32_t *cnt, uint32_t *cap, CrossFileMove cm) {
    if (*cnt >= *cap) {
        uint32_t ncap = *cap ? (*cap << 1) : 16;
        CrossFileMove *p = realloc(*arr, (size_t)ncap * sizeof(*p));
        if (!p) return false;
        *arr = p;
        *cap = ncap;
    }
    (*arr)[(*cnt)++] = cm;
    return true;
}

bool ast_diff_multifile(const FileInput *old_files, uint32_t old_cnt,
                        const FileInput *new_files, uint32_t new_cnt,
                        CrossFileMove **out_moves, uint32_t *out_cnt) {
    if (!out_moves || !out_cnt || (old_cnt > 0 && !old_files) || (new_cnt > 0 && !new_files))
        return false;
    *out_moves = NULL;
    *out_cnt = 0;
    if (!old_cnt || !new_cnt)
        return true;

    AstTree ot = { 0 }, nt = { 0 };
    Fspan *osp = NULL, *nsp = NULL;
    DiffResult dr = { 0 };
    CrossFileMove *mv = NULL;
    uint32_t n = 0, cap = 0;
    bool ok = false;

    if (!glue_files(old_files, old_cnt, "OLD", &ot, &osp) ||
        !glue_files(new_files, new_cnt, "NEW", &nt, &nsp))
        goto done;
    if (!ast_diff(&ot, &nt, &dr)) goto done;

    // split on file bounds so seps dont bleed across
    for (uint32_t i = 0; i < dr.op_cnt; i++) {
        const DiffOp *op = &dr.ops[i];
        if (op->kind != DIFF_KEEP && op->kind != DIFF_MOVE) continue;

        bool in_run = false;
        CrossFileMove cur = { 0 };
        uint32_t oe = 0, ne = 0;
        uint32_t oq = 0, nq = 0;

        for (uint32_t e = 0; e <= op->inner_cnt; e++) {
            uint32_t oend = (e < op->inner_cnt)
                                ? dr.inners[op->inner_start + e].old_off
                                : op->old_len;
            uint32_t slen = oend - oq;

            for (uint32_t k = 0; k < slen; ++k) {
                uint32_t og = op->old_start + oq + k;
                uint32_t ng = op->new_start + nq + k;
                uint32_t of = 0, ol = 0, nf = 0, nl = 0;
                if (!find_fspan(osp, old_cnt, og, &of, &ol) ||
                    !find_fspan(nsp, new_cnt, ng, &nf, &nl))
                    continue;
                if (strcmp(old_files[of].name, new_files[nf].name) == 0)
                    continue; // same path skip

                if (in_run && cur.old_file == of && cur.new_file == nf &&
                    ol >= oe && (ol - oe) <= 16u &&
                    nl >= ne && (nl - ne) <= 16u) {
                    if (ol > oe || nl > ne)
                        cur.inner_cnt++;
                    oe = ol + 1u;
                    ne = nl + 1u;
                    cur.old_len = oe - cur.old_line;
                    cur.new_len = ne - cur.new_line;
                    cur.matched_lines++;
                } else {
                    if (in_run && cur.matched_lines >= MIN_CF_LINES) {
                        // fprintf(stderr, "cfm %s:%u -> %s:%u (%u)\n", old_files[cur.old_file].name, cur.old_line, new_files[cur.new_file].name, cur.new_line, cur.matched_lines);
                        if (!add_cfm(&mv, &n, &cap, cur)) goto done;
                    }
                    cur.old_file = of;
                    cur.old_line = ol;
                    cur.old_len = 1u;
                    cur.new_file = nf;
                    cur.new_line = nl;
                    cur.new_len = 1u;
                    cur.delta_indent = op->delta_indent;
                    cur.matched_lines = 1u;
                    cur.inner_cnt = 0u;
                    oe = ol + 1u;
                    ne = nl + 1u;
                    in_run = true;
                }
            }

            if (e < op->inner_cnt) {
                const InnerEdit *ed = &dr.inners[op->inner_start + e];
                oq = ed->old_off + ed->old_len;
                nq = ed->new_off + ed->new_len;
            }
        }

        if (in_run && cur.matched_lines >= MIN_CF_LINES) {
            if (!add_cfm(&mv, &n, &cap, cur)) goto done;
        }
    }

    *out_moves = mv;
    *out_cnt = n;
    mv = NULL;
    ok = true;

done:
    free(mv);
    diff_result_free(&dr);
    free(nsp);
    free(osp);
    ast_free(&nt);
    ast_free(&ot);
    return ok;
}
