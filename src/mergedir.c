#define _POSIX_C_SOURCE 200809L

#include "mergedir.h"
#include "ast.h"
#include "diff.h"
#include "merge.h"
#include "rename.h"
#include "util.h"

#include <stdlib.h>
#include <string.h>

#define MD_MIN_MOVE_LINES    8u
#define MD_MIN_MATCHED_LINES 6u
#define MIN(a, b)            ((a) < (b) ? (a) : (b))

typedef struct {
    char  *data;
    size_t len;
    size_t cap;
} MdBuf;

static bool b_add(MdBuf *b, const char *s, size_t n) {
    if (!n) return true;
    if (b->len+n+1u > b->cap) {
        size_t cap = b->cap ? b->cap << 1 : 256u;
        while (cap < b->len+n+1u) cap <<= 1;
        char *p = realloc(b->data, cap);
        if (!p) return false;
        b->data = p;
        b->cap = cap;
    }
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
    return true;
}

static char *b_takez(MdBuf *b) {
    if (!b->data) {
        char *empty = malloc(1u);
        if (!empty) return NULL;
        empty[0] = '\0';
        return empty;
    }
    b->data[b->len] = '\0';
    char *p = b->data;
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
    return p;
}

static char *dup_s(const char *s) {
    size_t n = strlen(s);
    char *p = malloc(n + 1u);
    if (!p) return NULL;
    memcpy(p, s, n + 1u);
    return p;
}

static bool beq(const char *a, size_t alen, const char *b, size_t blen) {
    if (alen != blen) return false;
    return !alen || memcmp(a, b, alen) == 0;
}

static bool ovlp(uint32_t a0, uint32_t a1, uint32_t b0, uint32_t b1) {
    return a0 < b1 && b0 < a1;
}

static bool is_blank(const char *s, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        char c = s[i];
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') return false;
    }
    return true;
}

static bool is_mark(const char *s, size_t n) {
    if (n >= 8u && memcmp(s, "<<<<<<< ", 8u) == 0) return true;
    if (n >= 8u && memcmp(s, ">>>>>>> ", 8u) == 0) return true;
    if (n == 8u && memcmp(s, "=======\n", 8u) == 0) return true;
    if (n == 7u && memcmp(s, "=======", 7u) == 0) return true;
    if (n == 9u && memcmp(s, "=======\r\n", 9u) == 0) return true;
    return false;
}

static bool b_reind(MdBuf *b, const char *raw, size_t rlen,
                         int16_t dind, bool skip_mk) {
    /* dont indent conflict markers or git hates it */
    if (!dind || !rlen ||
        is_blank(raw, rlen) ||
        (skip_mk && is_mark(raw, rlen))) {
        return b_add(b, raw, rlen);
    }
    if (dind > 0) {
        size_t add = (size_t)dind;
        if (b->len+add+rlen+1u > b->cap) {
            size_t cap = b->cap ? b->cap << 1 : 256u;
            while (cap < b->len+add+rlen+1u) cap <<= 1;
            char *p = realloc(b->data, cap);
            if (!p) return false;
            b->data = p;
            b->cap = cap;
        }
        memset(b->data + b->len, ' ', add);
        b->len += add;
        memcpy(b->data + b->len, raw, rlen);
        b->len += rlen;
        b->data[b->len] = '\0';
        return true;
    }
    int32_t strip = -(int32_t)dind;
    size_t skip = 0;
    int32_t cols = 0;
    while (skip < rlen && cols < strip) {
        char c = raw[skip];
        if (c == ' ') { cols += 1; ++skip; }
        else if (c == '\t') {
            if (cols+4 > strip) break;
            cols += 4;
            ++skip;
        } else break;
    }
    return b_add(b, raw + skip, rlen - skip);
}

static bool reind_txt(const char *src, size_t len, int16_t dind,
                          bool skip_mk, MdBuf *out) {
    size_t pos = 0;
    while (pos < len) {
        size_t start = pos;
        while (pos < len && src[pos] != '\n') ++pos;
        if (pos < len && src[pos] == '\n') ++pos;
        if (!b_reind(out, src + start, pos - start,
                          dind, skip_mk)) {
            return false;
        }
    }
    return true;
}

static bool grab_lns(const AstTree *t, uint32_t lo, uint32_t hi, MdBuf *out) {
    if (lo >= hi || lo >= t->line_cnt) return true;
    if (hi > t->line_cnt) hi = t->line_cnt;
    size_t start = t->lines[lo].byte_off;
    size_t end = (size_t)t->lines[hi - 1u].byte_off + t->lines[hi - 1u].byte_len;
    return b_add(out, t->src + start, end - start);
}

static int16_t chk_dind(const AstTree *base_t, uint32_t ol, uint32_t olen,
                                   const AstTree *dst_t, uint32_t nl, uint32_t nlen,
                                   int16_t fallback) {
    uint32_t lim = MIN(olen, nlen);
    for (uint32_t k = 0; k < lim; ++k) {
        uint32_t bl = ol+k, dl = nl+k;
        if (bl >= base_t->line_cnt || dl >= dst_t->line_cnt) break;
        const LineRec *br = base_t->lines + bl;
        const LineRec *dr = dst_t->lines + dl;
        if (!br->trim_len || !dr->trim_len) continue;
        if (br->norm_hash == dr->norm_hash && br->trim_len == dr->trim_len)
            return (int16_t)((int32_t)dr->indent - (int32_t)br->indent);
    }
    return fallback;
}

static bool run_merge3(const AstTree *base_t, const AstTree *ours_t,
                           const AstTree *theirs_t, MdBuf *out, MergeResult *stats) {
    FILE *tmp = tmpfile();
    if (!tmp) return false;
    bool ok = ast_merge3(base_t, ours_t, theirs_t, tmp, stats);
    if (ok) {
        if (fflush(tmp) != 0) ok = false;
        long sz = ok ? ftell(tmp) : -1;
        if (sz < 0) ok = false;
        if (ok && sz > 0) {
            rewind(tmp);
            size_t need = (size_t)sz;
            char *buf = malloc(need + 1u);
            if (!buf) {
                ok = false;
            } else {
                if (fread(buf, 1u, need, tmp) != need || !b_add(out, buf, need)) {
                    ok = false;
                }
                free(buf);
            }
        }
    }
    fclose(tmp);
    return ok;
}

static bool m3_bytes(const char *path,
                         const char *base_d, size_t base_l,
                         const char *ours_d, size_t ours_l,
                         const char *theirs_d, size_t theirs_l,
                         MdBuf *out, MergeResult *stats) {
    ParseMode mode = ast_detect_mode(path);
    AstTree bt = { 0 }, ot = { 0 }, tt = { 0 };
    bool ok = false;
    if (!ast_parse(&bt, base_d ? base_d : "", base_l, mode) ||
        !ast_parse(&ot, ours_d ? ours_d : "", ours_l, mode) ||
        !ast_parse(&tt, theirs_d ? theirs_d : "", theirs_l, mode)) {
        goto cleanup;
    }
    ok = run_merge3(&bt, &ot, &tt, out, stats);
cleanup:
    ast_free(&tt);
    ast_free(&ot);
    ast_free(&bt);
    return ok;
}

static int find_f(const FileInput *files, uint32_t cnt, const char *name) {
    for (uint32_t i = 0; i < cnt; i++) {
        if (strcmp(files[i].name, name) == 0) return (int)i;
    }
    return -1;
}

/* pending line splice on a side file */
typedef struct {
    uint32_t start;
    uint32_t len;
    char    *text;
    size_t   text_len;
} LineRepl;

typedef struct {
    LineRepl *items;
    uint32_t  cnt;
    uint32_t  cap;
    uint32_t  xconf;
} ReplList;

static void rl_free(ReplList *rl) {
    for (uint32_t i = 0; i < rl->cnt; i++) {
        free(rl->items[i].text);
    }
    free(rl->items);
    rl->items = NULL;
    rl->cnt = 0;
    rl->cap = 0;
    rl->xconf = 0;
}

static bool rl_push(ReplList *rl, uint32_t start, uint32_t len,
                           const char *text, size_t text_len) {
    if (rl->cnt >= rl->cap) {
        uint32_t ncap = rl->cap ? rl->cap << 1 : 8u;
        LineRepl *p = realloc(rl->items, (size_t)ncap * sizeof(*p));
        if (!p) return false;
        rl->items = p;
        rl->cap = ncap;
    }
    char *copy = NULL;
    if (text_len > 0) {
        copy = malloc(text_len);
        if (!copy) return false;
        memcpy(copy, text, text_len);
    }
    rl->items[rl->cnt++] = (LineRepl){ start, len, copy, text_len };
    return true;
}

static int cmp_repl(const void *a, const void *b) {
    const LineRepl *ra = (const LineRepl *)a;
    const LineRepl *rb = (const LineRepl *)b;
    if (ra->start < rb->start) return -1;
    if (ra->start > rb->start) return 1;
    if (ra->len < rb->len) return -1;
    if (ra->len > rb->len) return 1;
    return 0;
}

#if 0
/* old naive splice broke when two repls touched the same file unsorted */
static bool apply_repls_naive(const AstTree *t, const ReplList *rl, MdBuf *buf) {
    uint32_t cur = 0;
    for (uint32_t i = 0; i < rl->cnt; ++i) {
        grab_lns(t, cur, rl->items[i].start, buf);
        b_add(buf, rl->items[i].text, rl->items[i].text_len);
        cur = rl->items[i].start + rl->items[i].len;
    }
    return grab_lns(t, cur, t->line_cnt, buf);
}
#endif

static bool do_repls(const FileInput *f, ReplList *rl,
                        char **outp, size_t *outl) {
    if (!rl->cnt) {
        *outp = NULL;
        *outl = 0;
        return true;
    }
    if (rl->cnt > 1u)
        qsort(rl->items, rl->cnt, sizeof(LineRepl), cmp_repl);
    AstTree t = { 0 };
    MdBuf buf = { 0 };
    bool ok = false;
    if (!ast_parse(&t, f->data, f->len, ast_detect_mode(f->name)))
        goto cleanup;
    uint32_t cur = 0;
    for (uint32_t i = 0; i < rl->cnt; ++i) {
        const LineRepl *r = rl->items + i;
        uint32_t s = MIN(r->start, t.line_cnt);
        uint32_t e = MIN(s + r->len, t.line_cnt);
        if (s < cur) continue; /* already covered by earlier repl */
        if (!grab_lns(&t, cur, s, &buf)) goto cleanup;
        if (!b_add(&buf, r->text, r->text_len)) goto cleanup;
        cur = e;
    }
    if (!grab_lns(&t, cur, t.line_cnt, &buf)) goto cleanup;
    *outl = buf.len;
    *outp = b_takez(&buf);
    ok = (*outp != NULL);
cleanup:
    free(buf.data);
    ast_free(&t);
    return ok;
}

typedef struct {
    uint32_t b0, b1;
    uint32_t n0, n1;
} OtherEdit;

typedef struct {
    OtherEdit *items;
    uint32_t   cnt;
    uint32_t   cap;
} OtherEditVec;

static bool oe_push(OtherEditVec *v, uint32_t b0, uint32_t b1, uint32_t n0, uint32_t n1) {
    if (v->cnt >= v->cap) {
        uint32_t ncap = v->cap ? v->cap << 1 : 16u;
        OtherEdit *p = realloc(v->items, (size_t)ncap * sizeof(*p));
        if (!p) return false;
        v->items = p;
        v->cap = ncap;
    }
    v->items[v->cnt++] = (OtherEdit){ b0, b1, n0, n1 };
    return true;
}

static int cmp_oe(const void *a, const void *b) {
    const OtherEdit *ea = (const OtherEdit *)a;
    const OtherEdit *eb = (const OtherEdit *)b;
    if (ea->b0 < eb->b0) return -1;
    if (ea->b0 > eb->b0) return 1;
    if (ea->b1 < eb->b1) return -1;
    if (ea->b1 > eb->b1) return 1;
    if (ea->n0 < eb->n0) return -1;
    if (ea->n0 > eb->n0) return 1;
    return 0;
}

static uint32_t ins_bpos(const DiffResult *diff, uint32_t idx) {
    if (idx > 0 && diff->ops[idx - 1u].kind == DIFF_KEEP) {
        return diff->ops[idx - 1u].old_start + diff->ops[idx - 1u].old_len;
    }
    if (idx + 1u < diff->op_cnt && diff->ops[idx + 1u].kind == DIFF_KEEP) {
        return diff->ops[idx + 1u].old_start;
    }
    for (int i = (int)idx - 1; i >= 0; i--) {
        if (diff->ops[i].kind == DIFF_KEEP || diff->ops[i].kind == DIFF_MOVE) {
            return diff->ops[i].old_start + diff->ops[i].old_len;
        }
    }
    for (uint32_t i = idx + 1u; i < diff->op_cnt; i++) {
        if (diff->ops[i].kind == DIFF_KEEP || diff->ops[i].kind == DIFF_MOVE) {
            return diff->ops[i].old_start;
        }
    }
    return 0;
}

static uint32_t del_npos(const DiffResult *diff, uint32_t idx) {
    if (idx > 0 && (diff->ops[idx - 1u].kind == DIFF_KEEP || diff->ops[idx - 1u].kind == DIFF_MOVE)) {
        return diff->ops[idx - 1u].new_start + diff->ops[idx - 1u].new_len;
    }
    if (idx + 1u < diff->op_cnt &&
        (diff->ops[idx + 1u].kind == DIFF_KEEP || diff->ops[idx + 1u].kind == DIFF_MOVE)) {
        return diff->ops[idx + 1u].new_start;
    }
    for (int i = (int)idx - 1; i >= 0; i--) {
        if (diff->ops[i].kind == DIFF_KEEP || diff->ops[i].kind == DIFF_MOVE ||
            diff->ops[i].kind == DIFF_INSERT) {
            return diff->ops[i].new_start + diff->ops[i].new_len;
        }
    }
    for (uint32_t i = idx + 1u; i < diff->op_cnt; i++) {
        if (diff->ops[i].kind == DIFF_KEEP || diff->ops[i].kind == DIFF_MOVE ||
            diff->ops[i].kind == DIFF_INSERT) {
            return diff->ops[i].new_start;
        }
    }
    return 0;
}

static bool grab_oedits(const DiffResult *diff, OtherEditVec *out) {
    for (uint32_t i = 0; i < diff->op_cnt; i++) {
        const DiffOp *op = &diff->ops[i];
        switch (op->kind) {
        case DIFF_KEEP:
        case DIFF_MOVE:
            for (uint32_t k = 0; k < op->inner_cnt; k++) {
                const InnerEdit *ed = &diff->inners[op->inner_start + k];
                uint32_t b0 = op->old_start + ed->old_off;
                uint32_t b1 = b0 + ed->old_len;
                uint32_t n0 = op->new_start + ed->new_off;
                uint32_t n1 = n0 + ed->new_len;
                if (!oe_push(out, b0, b1, n0, n1)) return false;
            }
            break;
        case DIFF_DELETE: {
            if (i + 1u < diff->op_cnt && diff->ops[i + 1u].kind == DIFF_INSERT) {
                const DiffOp *ins = &diff->ops[i + 1u];
                if (!oe_push(out, op->old_start, op->old_start + op->old_len,
                              ins->new_start, ins->new_start + ins->new_len)) {
                    return false;
                }
                i++;
            } else {
                uint32_t npos = del_npos(diff, i);
                if (!oe_push(out, op->old_start, op->old_start + op->old_len, npos, npos)) {
                    return false;
                }
            }
            break;
        }
        case DIFF_INSERT: {
            if (i + 1u < diff->op_cnt && diff->ops[i + 1u].kind == DIFF_DELETE) {
                const DiffOp *del = &diff->ops[i + 1u];
                if (!oe_push(out, del->old_start, del->old_start + del->old_len,
                              op->new_start, op->new_start + op->new_len)) {
                    return false;
                }
                i++;
            } else {
                uint32_t bpos = ins_bpos(diff, i);
                if (!oe_push(out, bpos, bpos, op->new_start, op->new_start + op->new_len)) {
                    return false;
                }
            }
            break;
        }
        }
    }
    if (out->cnt > 1u) {
        qsort(out->items, out->cnt, sizeof(OtherEdit), cmp_oe);
    }
    return true;
}

#define is_junk_ln(s, n) is_junk_line((s), (n))

static bool chk_cfm(const CrossFileMove *m,
                              const FileInput *base_files,
                              const FileInput *target_files) {
    if (m->old_len < MD_MIN_MOVE_LINES || m->matched_lines < MD_MIN_MATCHED_LINES) {
        return false;
    }
    if (m->inner_cnt * 4u > m->old_len) {
        return false;
    }
    if (strcmp(base_files[m->old_file].name, target_files[m->new_file].name) == 0) {
        return false;
    }
    return true;
}

/* drop headers/imports and copies still left in src */
static bool real_cfm(const CrossFileMove *m,
                             const FileInput *base_files,
                             const FileInput *mfiles,
                             uint32_t mcnt) {
    if (!chk_cfm(m, base_files, mfiles)) return false;

    const FileInput *bf = &base_files[m->old_file];
    AstTree bt = { 0 };
    if (!ast_parse(&bt, bf->data, bf->len, ast_detect_mode(bf->name))) return false;

    uint32_t ol = MIN(m->old_line, bt.line_cnt);
    uint32_t ohi = MIN(ol + m->old_len, bt.line_cnt);
    uint32_t nb = 0, scnt = 0;
    uint32_t fsub = UINT32_MAX;
    for (uint32_t l = ol; l < ohi; l++) {
        const LineRec *lr = &bt.lines[l];
        if (lr->trim_len == 0) continue;
        nb++;
        if (!is_junk_ln(bt.src + lr->byte_off, lr->byte_len)) {
            if (fsub == UINT32_MAX) fsub = l;
            scnt++;
        }
    }

    if (scnt < 4u || scnt * 5u < nb * 2u) {
        ast_free(&bt);
        return false;
    }

    /* if src still exists in mover check copy vs move */
    int src_idx = find_f(mfiles, mcnt, bf->name);
    if (src_idx >= 0) {
        const FileInput *mf = &mfiles[src_idx];
        AstTree mt = { 0 };
        if (ast_parse(&mt, mf->data, mf->len, ast_detect_mode(mf->name))) {
            const LineRec *flr = &bt.lines[fsub];
            uint32_t rel = fsub - ol;
            uint32_t best = 0;
            for (uint32_t ml = 0; ml < mt.line_cnt; ml++) {
                const LineRec *mlr = &mt.lines[ml];
                if (mlr->norm_hash != flr->norm_hash || mlr->trim_len != flr->trim_len) continue;
                uint32_t start = (ml >= rel) ? (ml - rel) : 0;
                uint32_t hits = 0;
                for (uint32_t k = 0; k < (ohi - ol) && start + k < mt.line_cnt; k++) {
                    const LineRec *bl = &bt.lines[ol + k];
                    const LineRec *sl = &mt.lines[start + k];
                    if (bl->trim_len == 0 || is_junk_ln(bt.src + bl->byte_off, bl->byte_len)) continue;
                    if (bl->norm_hash == sl->norm_hash && bl->trim_len == sl->trim_len) hits++;
                }
                if (hits > best) best = hits;
                if (best * 5u >= scnt * 4u) break;
            }
            ast_free(&mt);
            if (best * 5u >= scnt * 4u) {
                ast_free(&bt);
                return false;
            }
        }
    }

    ast_free(&bt);
    return true;
}

typedef struct {
    uint32_t base_file;
    uint32_t ol, olen;
    char    *otgt;
    char    *dtgt;
    char    *cftxt;
    size_t   cflen;
} DualMove;

static void dm_free(DualMove *dm) {
    free(dm->otgt);
    free(dm->dtgt);
    free(dm->cftxt);
    memset(dm, 0, sizeof(*dm));
}

static bool mk_dual_conf(const FileInput *base_files,
                                     const FileInput *ours_files,
                                     const FileInput *theirs_files,
                                     const CrossFileMove *mo,
                                     const CrossFileMove *mt,
                                     DualMove *out) {
    memset(out, 0, sizeof(*out));
    out->base_file = mo->old_file;
    out->ol = mo->old_line;
    out->olen = mo->old_len;
    out->otgt = dup_s(ours_files[mo->new_file].name);
    out->dtgt = dup_s(theirs_files[mt->new_file].name);
    if (!out->otgt || !out->dtgt) {
        dm_free(out);
        return false;
    }

    AstTree ot = { 0 }, tt = { 0 };
    MdBuf ob = { 0 }, tb = { 0 }, cb = { 0 };
    bool ok = false;
    const FileInput *of = &ours_files[mo->new_file];
    const FileInput *tf = &theirs_files[mt->new_file];
    if (!ast_parse(&ot, of->data, of->len, ast_detect_mode(of->name)) ||
        !ast_parse(&tt, tf->data, tf->len, ast_detect_mode(tf->name))) {
        goto cleanup;
    }
    if (!grab_lns(&ot, mo->new_line, mo->new_line + mo->new_len, &ob) ||
        !grab_lns(&tt, mt->new_line, mt->new_line + mt->new_len, &tb)) {
        goto cleanup;
    }

    const char *bname = base_files[mo->old_file].name;
    (void)bname;
    if (!b_add(&cb, "<<<<<<< ours (moved to ", 23u) ||
        !b_add(&cb, out->otgt, strlen(out->otgt)) ||
        !b_add(&cb, ")\n", 2u) ||
        !b_add(&cb, ob.data, ob.len)) {
        goto cleanup;
    }
    if (ob.len > 0 && ob.data[ob.len - 1u] != '\n') {
        if (!b_add(&cb, "\n", 1u)) goto cleanup;
    }
    if (!b_add(&cb, "=======\n", 8u) ||
        !b_add(&cb, tb.data, tb.len)) {
        goto cleanup;
    }
    if (tb.len > 0 && tb.data[tb.len - 1u] != '\n') {
        if (!b_add(&cb, "\n", 1u)) goto cleanup;
    }
    if (!b_add(&cb, ">>>>>>> theirs (moved to ", 25u) ||
        !b_add(&cb, out->dtgt, strlen(out->dtgt)) ||
        !b_add(&cb, ")\n", 2u)) {
        goto cleanup;
    }

    out->cflen = cb.len;
    out->cftxt = b_takez(&cb);
    ok = (out->cftxt != NULL);

cleanup:
    free(cb.data);
    free(tb.data);
    free(ob.data);
    ast_free(&tt);
    ast_free(&ot);
    if (!ok) dm_free(out);
    return ok;
}

static bool carry_mv(bool is_ours,
                             const CrossFileMove *mv,
                             const FileInput *base_files,
                             const FileInput *mfiles,
                             const FileInput *ofiles,
                             uint32_t ocnt,
                             ReplList *mrepl,
                             ReplList *orepl,
                             bool *carried_p) {
    *carried_p = false;
    uint32_t bf = mv->old_file;
    int other_idx = find_f(ofiles, ocnt, base_files[bf].name);
    if (other_idx < 0)
        return true; /* other deleted whole src file */
    const FileInput *base_f = &base_files[bf];
    const FileInput *mover_f = &mfiles[mv->new_file];
    const FileInput *other_f = &ofiles[other_idx];

    if (beq(base_f->data, base_f->len, other_f->data, other_f->len))
        return true; /* untouched */

    ParseMode mode = ast_detect_mode(base_f->name);
    AstTree base_t = { 0 }, other_t = { 0 }, mover_t = { 0 };
    DiffResult diff = { 0 };
    OtherEditVec edits = { 0 };
    MdBuf bblk = { 0 }, oblk = { 0 }, mraw = { 0 }, mblk = { 0 };
    MdBuf mgraw = { 0 }, mgind = { 0 };
    bool ok = false;

    if (!ast_parse(&base_t, base_f->data, base_f->len, mode) ||
        !ast_parse(&other_t, other_f->data, other_f->len, mode) ||
        !ast_parse(&mover_t, mover_f->data, mover_f->len, ast_detect_mode(mover_f->name))) {
        goto cleanup;
    }
    if (!ast_diff(&base_t, &other_t, &diff) || !grab_oedits(&diff, &edits)) {
        goto cleanup;
    }

    uint32_t ol = mv->old_line;
    uint32_t ohi = mv->old_line + mv->old_len;
    if (ohi > base_t.line_cnt) ohi = base_t.line_cnt;
    uint32_t nl = mv->new_line;
    uint32_t nhi = mv->new_line + mv->new_len;
    if (nhi > mover_t.line_cnt) nhi = mover_t.line_cnt;
    if (ol >= ohi || nl >= nhi) {
        ok = true;
        goto cleanup;
    }

    bool got_hit = false;
    bool strad = false;
    for (uint32_t i = 0; i < edits.cnt; ++i) {
        const OtherEdit *e = edits.items + i;
        if (e->b0 < e->b1) {
            if (ovlp(e->b0, e->b1, ol, ohi)) {
                if (e->b0 < ol || e->b1 > ohi) strad = true;
                got_hit = true;
            }
        } else if (e->b0 > ol && e->b0 < ohi) {
            got_hit = true;
        }
    }
    if (!got_hit || strad) {
        ok = true;
        goto cleanup;
    }

    // fprintf(stderr, "carry_move_edits: %s [%u,%u) -> %s [%u,%u)\n", base_f->name, ol, ohi, mover_f->name, nl, nhi);
    /* build base and other slices covering [ol..ohi) */
    if (!grab_lns(&base_t, ol, ohi, &bblk)) goto cleanup;
    uint32_t pos = ol;
    for (uint32_t i = 0; i < edits.cnt; ++i) {
        const OtherEdit *e = edits.items + i;
        bool hit = (e->b0 < e->b1) ? ovlp(e->b0, e->b1, ol, ohi)
                                   : (e->b0 > ol && e->b0 < ohi);
        if (!hit) continue;
        uint32_t eb0 = e->b0 < ol ? ol : e->b0;
        if (eb0 > pos) {
            if (!grab_lns(&base_t, pos, eb0, &oblk)) goto cleanup;
            pos = eb0;
        }
        if (!grab_lns(&other_t, e->n0, e->n1, &oblk)) goto cleanup;
        if (e->b1 > pos) pos = MIN(e->b1, ohi);
    }
    if (pos < ohi) {
        if (!grab_lns(&base_t, pos, ohi, &oblk)) goto cleanup;
    }

    /* grab mover block and strip indent shift before merge3 */
    int16_t dind = chk_dind(&base_t, ol, ohi - ol,
                                               &mover_t, nl, nhi - nl,
                                               mv->delta_indent);
    if (!grab_lns(&mover_t, nl, nhi, &mraw) ||
        !reind_txt(mraw.data, mraw.len, (int16_t)(-dind),
                       false, &mblk)) {
        goto cleanup;
    }

    /* 1:1 ident rename map if moved blk got renamed */
    RenameMap rm = { 0 };
    char *brw = NULL, *orw = NULL;
    size_t brwl = 0, orwl = 0;
    const char *b_in = bblk.data, *o_in = oblk.data;
    size_t b_in_l = bblk.len, o_in_l = oblk.len;
    if (rename_extract_map(&base_t, ol, ohi, &mover_t, nl, nhi, &rm) &&
        !rm.ambiguous && rm.cnt > 0) {
        if (rename_rewrite_text(bblk.data ? bblk.data : "", bblk.len,
                                &rm, &brw, &brwl) &&
            rename_rewrite_text(oblk.data ? oblk.data : "", oblk.len,
                                &rm, &orw, &orwl)) {
            b_in = brw; b_in_l = brwl;
            o_in = orw; o_in_l = orwl;
        }
    }

    MergeResult st = { 0 };
    if (is_ours) {
        if (!m3_bytes(base_f->name,
                          b_in, b_in_l,
                          mblk.data, mblk.len,
                          o_in, o_in_l,
                          &mgraw, &st)) {
            free(orw); free(brw); rename_map_free(&rm);
            goto cleanup;
        }
    } else {
        if (!m3_bytes(base_f->name,
                          b_in, b_in_l,
                          o_in, o_in_l,
                          mblk.data, mblk.len,
                          &mgraw, &st)) {
            free(orw); free(brw); rename_map_free(&rm);
            goto cleanup;
        }
    }
    free(orw);
    free(brw);
    rename_map_free(&rm);

    if (!reind_txt(mgraw.data, mgraw.len, dind,
                       true, &mgind)) {
        goto cleanup;
    }

    if (!rl_push(&mrepl[mv->new_file], nl, nhi - nl,
                        mgind.data, mgind.len)) {
        goto cleanup;
    }
    mrepl[mv->new_file].xconf += st.conflicts;

    /* put base lines back so cleanup wont fake-conflict */
    for (uint32_t i = 0; i < edits.cnt; ++i) {
        const OtherEdit *e = edits.items + i;
        bool hit = (e->b0 < e->b1) ? ovlp(e->b0, e->b1, ol, ohi)
                                   : (e->b0 > ol && e->b0 < ohi);
        if (!hit) continue;
        MdBuf orig = { 0 };
        bool o_ok = grab_lns(&base_t, e->b0, e->b1, &orig) &&
                    rl_push(&orepl[other_idx], e->n0, e->n1 - e->n0,
                                   orig.data, orig.len);
        free(orig.data);
        if (!o_ok) goto cleanup;
    }

    *carried_p = true;
    ok = true;

cleanup:
    free(mgind.data);
    free(mgraw.data);
    free(mblk.data);
    free(mraw.data);
    free(oblk.data);
    free(bblk.data);
    free(edits.items);
    diff_result_free(&diff);
    ast_free(&mover_t);
    ast_free(&other_t);
    ast_free(&base_t);
    return ok;
}

static bool add_mf(MultiMergeResult *r, const char *path,
                             char *content, size_t len,
                             uint32_t conflicts, bool deleted) {
    if (r->file_cnt >= r->file_cap) {
        uint32_t ncap = r->file_cap ? r->file_cap << 1 : 16u;
        MergedFile *p = realloc(r->files, (size_t)ncap * sizeof(*p));
        if (!p) return false;
        r->files = p;
        r->file_cap = ncap;
    }
    char *pc = dup_s(path);
    if (!pc) return false;
    r->files[r->file_cnt++] = (MergedFile){ pc, content, len, conflicts, deleted };
    r->total_conflicts += conflicts;
    return true;
}

static bool add_path(char ***paths, uint32_t *cnt, uint32_t *cap, const char *p) {
    for (uint32_t i = 0; i < *cnt; i++) {
        if (strcmp((*paths)[i], p) == 0) return true;
    }
    if (*cnt >= *cap) {
        uint32_t ncap = *cap ? *cap << 1 : 16u;
        char **np = realloc(*paths, (size_t)ncap * sizeof(*np));
        if (!np) return false;
        *paths = np;
        *cap = ncap;
    }
    char *cp = dup_s(p);
    if (!cp) return false;
    (*paths)[(*cnt)++] = cp;
    return true;
}

static int cmp_s(const void *a, const void *b) {
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcmp(sa, sb);
}

static bool put_mod_del(const char *ours_d, size_t ours_l, bool ours_del,
                             const char *theirs_d, size_t theirs_l, bool theirs_del,
                             MdBuf *out) {
    const char *hdr = ours_del ? "<<<<<<< OURS (deleted)\n" : "<<<<<<< OURS\n";
    const char *ftr = theirs_del ? ">>>>>>> THEIRS (deleted)\n" : ">>>>>>> THEIRS\n";
    if (!b_add(out, hdr, strlen(hdr))) return false;
    if (!ours_del && ours_l > 0) {
        if (!b_add(out, ours_d, ours_l)) return false;
        if (ours_d[ours_l - 1u] != '\n' && !b_add(out, "\n", 1u)) return false;
    }
    if (!b_add(out, "=======\n", 8u)) return false;
    if (!theirs_del && theirs_l > 0) {
        if (!b_add(out, theirs_d, theirs_l)) return false;
        if (theirs_d[theirs_l - 1u] != '\n' && !b_add(out, "\n", 1u)) return false;
    }
    return b_add(out, ftr, strlen(ftr));
}

/* alpha-hash fallback for 1->N splits/renames across files */
static bool try_rn_span(bool is_ours,
                                  const FileInput *base_f, const AstTree *base_t,
                                  uint32_t b_lo, uint32_t b_hi,
                                  const FileInput *mfiles, const AstTree *mover_trees,
                                  uint32_t mcnt, uint32_t excl,
                                  const AstTree *other_t, uint32_t other_idx,
                                  const OtherEditVec *edits,
                                  ReplList *mrepl, ReplList *orepl,
                                  bool *carried_p) {
    RenameSeg *segs = NULL;
    uint32_t seg_cnt = 0;
    if (!rename_find_blocks(base_t, b_lo, b_hi, mover_trees,
                            mcnt, excl, &segs, &seg_cnt)) {
        return false;
    }

    bool ok = true;
    for (uint32_t s = 0; s < seg_cnt && ok; s++) {
        const RenameSeg *seg = &segs[s];
        if (strcmp(base_f->name, mfiles[seg->dst_file].name) == 0) continue;

        bool hit_any = false;
        for (uint32_t i = 0; i < edits->cnt; i++) {
            const OtherEdit *e = &edits->items[i];
            if (e->b0 == e->b1) {
                if (e->b0 > seg->base_lo && e->b0 < seg->base_hi) hit_any = true;
            } else if (ovlp(e->b0, e->b1, seg->base_lo, seg->base_hi)) {
                hit_any = true;
            }
        }
        if (!hit_any) continue;

        /* bail if rename map is ambiguous */
        RenameMap rm = { 0 };
        if (!rename_extract_map(base_t, seg->base_lo, seg->base_hi,
                                &mover_trees[seg->dst_file], seg->dst_lo, seg->dst_hi,
                                &rm)) {
            ok = false;
            break;
        }
        if (rm.ambiguous) {
            rename_map_free(&rm);
            continue;
        }

        MdBuf bblk = { 0 }, oblk = { 0 }, mraw = { 0 }, mblk = { 0 };
        MdBuf mgraw = { 0 }, mgind = { 0 };
        char *brw = NULL, *orw = NULL;
        size_t brwl = 0, orwl = 0;
        bool seg_ok = grab_lns(base_t, seg->base_lo, seg->base_hi, &bblk);
        bool got_o = false;

        if (seg_ok) {
            uint32_t cur_b = seg->base_lo;
            for (uint32_t i = 0; i < edits->cnt && seg_ok; i++) {
                const OtherEdit *e = &edits->items[i];
                bool inside = (e->b0 == e->b1)
                                  ? (e->b0 > seg->base_lo && e->b0 < seg->base_hi)
                                  : ovlp(e->b0, e->b1, seg->base_lo, seg->base_hi);
                if (!inside) continue;
                uint32_t eb0 = (e->b0 < seg->base_lo) ? seg->base_lo : e->b0;
                uint32_t eb1 = (e->b1 > seg->base_hi) ? seg->base_hi : e->b1;
                if (eb0 > cur_b) {
                    seg_ok = grab_lns(base_t, cur_b, eb0, &oblk);
                }
                if (seg_ok) {
                    seg_ok = grab_lns(other_t, e->n0, e->n1, &oblk);
                    cur_b = eb1;
                    got_o = true;
                }
            }
            if (seg_ok && cur_b < seg->base_hi) {
                seg_ok = grab_lns(base_t, cur_b, seg->base_hi, &oblk);
            }
        }

        if (seg_ok && got_o) {
            seg_ok = grab_lns(&mover_trees[seg->dst_file], seg->dst_lo, seg->dst_hi, &mraw) &&
                     reind_txt(mraw.data, mraw.len, (int16_t)(-seg->delta_indent),
                                   false, &mblk) &&
                     rename_rewrite_text(bblk.data ? bblk.data : "", bblk.len,
                                         &rm, &brw, &brwl) &&
                     rename_rewrite_text(oblk.data ? oblk.data : "", oblk.len,
                                         &rm, &orw, &orwl);
        }

        if (seg_ok && got_o) {
            MergeResult st = { 0 };
            if (is_ours) {
                seg_ok = m3_bytes(base_f->name, brw, brwl,
                                      mblk.data, mblk.len,
                                      orw, orwl, &mgraw, &st);
            } else {
                seg_ok = m3_bytes(base_f->name, brw, brwl,
                                      orw, orwl,
                                      mblk.data, mblk.len, &mgraw, &st);
            }
            if (seg_ok && st.conflicts == 0) {
                seg_ok = reind_txt(mgraw.data, mgraw.len, seg->delta_indent,
                                       true, &mgind) &&
                         rl_push(&mrepl[seg->dst_file], seg->dst_lo,
                                        seg->dst_hi - seg->dst_lo,
                                        mgind.data, mgind.len);
                for (uint32_t i = 0; i < edits->cnt && seg_ok; i++) {
                    const OtherEdit *e = &edits->items[i];
                    bool inside = (e->b0 == e->b1)
                                      ? (e->b0 > seg->base_lo && e->b0 < seg->base_hi)
                                      : ovlp(e->b0, e->b1, seg->base_lo, seg->base_hi);
                    if (!inside) continue;
                    MdBuf orig = { 0 };
                    seg_ok = grab_lns(base_t, e->b0, e->b1, &orig) &&
                             rl_push(&orepl[other_idx], e->n0, e->n1 - e->n0,
                                            orig.data, orig.len);
                    free(orig.data);
                }
                if (seg_ok) *carried_p = true;
            }
        }

        free(orw);
        free(brw);
        free(mgind.data);
        free(mgraw.data);
        free(mblk.data);
        free(mraw.data);
        free(oblk.data);
        free(bblk.data);
        rename_map_free(&rm);
        if (!seg_ok) ok = false;
    }

    free(segs);
    return ok;
}

static bool carry_rn_side(bool is_ours,
                                    const FileInput *base_files, uint32_t base_cnt,
                                    const FileInput *mfiles, uint32_t mcnt,
                                    const FileInput *ofiles, uint32_t ocnt,
                                    ReplList *mrepl, ReplList *orepl,
                                    uint32_t *ncarried) {
    if (base_cnt == 0 || mcnt == 0 || ocnt == 0) return true;
    AstTree *mover_trees = calloc(mcnt, sizeof(*mover_trees));
    if (!mover_trees) return false;
    bool ok = true;
    for (uint32_t f = 0; f < mcnt; f++) {
        if (!ast_parse(&mover_trees[f], mfiles[f].data, mfiles[f].len,
                       ast_detect_mode(mfiles[f].name))) {
            ok = false;
            break;
        }
    }

    for (uint32_t bf = 0; bf < base_cnt && ok; bf++) {
        const FileInput *base_f = &base_files[bf];
        int other_idx = find_f(ofiles, ocnt, base_f->name);
        if (other_idx < 0) continue;
        if (orepl[other_idx].cnt > 0) continue;
        const FileInput *other_f = &ofiles[other_idx];
        if (beq(base_f->data, base_f->len, other_f->data, other_f->len)) continue;

        int mover_src = find_f(mfiles, mcnt, base_f->name);
        if (mover_src >= 0 && beq(base_f->data, base_f->len,
                                       mfiles[mover_src].data, mfiles[mover_src].len)) {
            continue;
        }

        AstTree base_t = { 0 }, other_t = { 0 };
        DiffResult do_diff = { 0 }, dm_diff = { 0 };
        OtherEditVec edits = { 0 };
        ParseMode mode = ast_detect_mode(base_f->name);
        if (!ast_parse(&base_t, base_f->data, base_f->len, mode) ||
            !ast_parse(&other_t, other_f->data, other_f->len, mode) ||
            !ast_diff(&base_t, &other_t, &do_diff) ||
            !grab_oedits(&do_diff, &edits)) {
            ok = false;
        } else if (edits.cnt > 0) {
            if (mover_src < 0) {
                bool carried = false;
                ok = try_rn_span(is_ours, base_f, &base_t, 0, base_t.line_cnt,
                                           mfiles, mover_trees, mcnt, UINT32_MAX,
                                           &other_t, (uint32_t)other_idx, &edits,
                                           mrepl, orepl, &carried);
                if (carried) (*ncarried)++;
            } else if (ast_diff(&base_t, &mover_trees[mover_src], &dm_diff)) {
                for (uint32_t k = 0; k < dm_diff.op_cnt && ok; k++) {
                    const DiffOp *op = &dm_diff.ops[k];
                    if (op->kind != DIFF_DELETE || op->old_len < 5u) continue;
                    bool carried = false;
                    ok = try_rn_span(is_ours, base_f, &base_t,
                                               op->old_start, op->old_start + op->old_len,
                                               mfiles, mover_trees, mcnt,
                                               (uint32_t)mover_src,
                                               &other_t, (uint32_t)other_idx, &edits,
                                               mrepl, orepl, &carried);
                    if (carried) (*ncarried)++;
                }
            }
        }
        free(edits.items);
        diff_result_free(&dm_diff);
        diff_result_free(&do_diff);
        ast_free(&other_t);
        ast_free(&base_t);
    }

    for (uint32_t f = 0; f < mcnt; f++) ast_free(&mover_trees[f]);
    free(mover_trees);
    return ok;
}

bool ast_merge_multifile(const FileInput *base_files, uint32_t base_cnt,
                         const FileInput *ours_files, uint32_t ours_cnt,
                         const FileInput *theirs_files, uint32_t theirs_cnt,
                         MultiMergeResult *out) {
    if (!out || (base_cnt > 0 && !base_files) ||
        (ours_cnt > 0 && !ours_files) || (theirs_cnt > 0 && !theirs_files)) {
        return false;
    }
    memset(out, 0, sizeof(*out));

    CrossFileMove *omv = NULL, *tmv = NULL;
    uint32_t omcnt = 0, tmcnt = 0;
    uint8_t *oconf = NULL, *tconf = NULL;
    DualMove *duals = NULL;
    uint32_t dcnt = 0, dcap = 0;
    ReplList *orepls = NULL, *trepls = NULL;
    char **omod = NULL, **tmod = NULL;
    size_t *omodl = NULL, *tmodl = NULL;
    char **upaths = NULL;
    uint32_t pcnt = 0, pcap = 0;
    bool ok = false;

    if (ours_cnt > 0) {
        orepls = calloc(ours_cnt, sizeof(*orepls));
        omod = calloc(ours_cnt, sizeof(*omod));
        omodl = calloc(ours_cnt, sizeof(*omodl));
        if (!orepls || !omod || !omodl) goto cleanup;
    }
    if (theirs_cnt > 0) {
        trepls = calloc(theirs_cnt, sizeof(*trepls));
        tmod = calloc(theirs_cnt, sizeof(*tmod));
        tmodl = calloc(theirs_cnt, sizeof(*tmodl));
        if (!trepls || !tmod || !tmodl) goto cleanup;
    }

    if (base_cnt > 0 && ours_cnt > 0) {
        if (!ast_diff_multifile(base_files, base_cnt, ours_files, ours_cnt,
                                &omv, &omcnt)) {
            goto cleanup;
        }
    }
    if (base_cnt > 0 && theirs_cnt > 0) {
        if (!ast_diff_multifile(base_files, base_cnt, theirs_files, theirs_cnt,
                                &tmv, &tmcnt)) {
            goto cleanup;
        }
    }

    if (omcnt > 0) {
        oconf = calloc(omcnt, 1u);
        if (!oconf) goto cleanup;
    }
    if (tmcnt > 0) {
        tconf = calloc(tmcnt, 1u);
        if (!tconf) goto cleanup;
    }

    /* dual cross file moves */
    for (uint32_t i = 0; i < omcnt; ++i) {
        if (!real_cfm(&omv[i], base_files, ours_files, ours_cnt)) continue;
        for (uint32_t j = 0; j < tmcnt; ++j) {
            if (!real_cfm(&tmv[j], base_files, theirs_files, theirs_cnt)) continue;
            if (omv[i].old_file != tmv[j].old_file) continue;
            uint32_t a0 = omv[i].old_line, a1 = a0 + omv[i].old_len;
            uint32_t b0 = tmv[j].old_line, b1 = b0 + tmv[j].old_len;
            if (!ovlp(a0, a1, b0, b1)) continue;
            if (strcmp(ours_files[omv[i].new_file].name,
                       theirs_files[tmv[j].new_file].name) != 0) {
                oconf[i] = 1u;
                tconf[j] = 1u;
                // fprintf(stderr, "dual cfm conflict: %s -> %s vs %s\n", base_files[o_moves[i].old_file].name, ours_files[o_moves[i].new_file].name, theirs_files[t_moves[j].new_file].name);
                if (dcnt >= dcap) {
                    uint32_t ncap = dcap ? dcap << 1 : 8u;
                    DualMove *p = realloc(duals, (size_t)ncap * sizeof(*p));
                    if (!p) goto cleanup;
                    duals = p;
                    dcap = ncap;
                }
                if (!mk_dual_conf(base_files, ours_files, theirs_files,
                                              &omv[i], &tmv[j], &duals[dcnt])) {
                    goto cleanup;
                }
                dcnt++;
                out->dual_move_conflicts++;
            }
        }
    }

    /* ours moved theirs edited */
    for (uint32_t i = 0; i < omcnt; ++i) {
        if (oconf[i]) continue;
        if (!real_cfm(&omv[i], base_files, ours_files, ours_cnt)) continue;
        bool carried = false;
        if (!carry_mv(true, &omv[i], base_files, ours_files, theirs_files,
                              theirs_cnt, orepls, trepls, &carried)) {
            goto cleanup;
        }
        if (carried) out->cross_file_merges++;
    }

    /* theirs moved ours edited */
    for (uint32_t j = 0; j < tmcnt; ++j) {
        if (tconf[j]) continue;
        if (!real_cfm(&tmv[j], base_files, theirs_files, theirs_cnt)) continue;
        bool carried = false;
        if (!carry_mv(false, &tmv[j], base_files, theirs_files, ours_files,
                              ours_cnt, trepls, orepls, &carried)) {
            goto cleanup;
        }
        if (carried) out->cross_file_merges++;
    }

    /* 1->N split/rename carry pass */
    if (!carry_rn_side(true, base_files, base_cnt,
                                 ours_files, ours_cnt, theirs_files, theirs_cnt,
                                 orepls, trepls, &out->cross_file_merges) ||
        !carry_rn_side(false, base_files, base_cnt,
                                 theirs_files, theirs_cnt, ours_files, ours_cnt,
                                 trepls, orepls, &out->cross_file_merges)) {
        goto cleanup;
    }

    /* flush splices and cleanups */
    for (uint32_t i = 0; i < ours_cnt; i++) {
        if (!do_repls(&ours_files[i], &orepls[i], &omod[i], &omodl[i])) {
            goto cleanup;
        }
    }
    for (uint32_t i = 0; i < theirs_cnt; i++) {
        if (!do_repls(&theirs_files[i], &trepls[i], &tmod[i], &tmodl[i])) {
            goto cleanup;
        }
    }

    /* sorted union of rel paths */
    for (uint32_t i = 0; i < base_cnt; i++) {
        if (!add_path(&upaths, &pcnt, &pcap, base_files[i].name)) goto cleanup;
    }
    for (uint32_t i = 0; i < ours_cnt; i++) {
        if (!add_path(&upaths, &pcnt, &pcap, ours_files[i].name)) goto cleanup;
    }
    for (uint32_t i = 0; i < theirs_cnt; i++) {
        if (!add_path(&upaths, &pcnt, &pcap, theirs_files[i].name)) goto cleanup;
    }
    if (pcnt > 1u) {
        qsort(upaths, pcnt, sizeof(char *), cmp_s);
    }

    for (uint32_t p = 0; p < pcnt; p++) {
        const char *path = upaths[p];
        int bi = find_f(base_files, base_cnt, path);
        int oi = find_f(ours_files, ours_cnt, path);
        int ti = find_f(theirs_files, theirs_cnt, path);

        const char *bd = (bi >= 0) ? base_files[bi].data : NULL;
        size_t bl = (bi >= 0) ? base_files[bi].len : 0;
        const char *od = NULL, *td = NULL;
        size_t ol = 0, tl = 0;
        uint32_t extra_c = 0;
        if (oi >= 0) {
            od = omod[oi] ? omod[oi] : ours_files[oi].data;
            ol = omod[oi] ? omodl[oi] : ours_files[oi].len;
            extra_c += orepls[oi].xconf;
        }
        if (ti >= 0) {
            td = tmod[ti] ? tmod[ti] : theirs_files[ti].data;
            tl = tmod[ti] ? tmodl[ti] : theirs_files[ti].len;
            extra_c += trepls[ti].xconf;
        }

        MdBuf merged = { 0 };
        uint32_t conflicts = extra_c;
        bool deleted = false;

        if (bi < 0 && oi >= 0 && ti < 0) {
            if (!b_add(&merged, od, ol)) {
                free(merged.data);
                goto cleanup;
            }
        } else if (bi < 0 && oi < 0 && ti >= 0) {
            if (!b_add(&merged, td, tl)) {
                free(merged.data);
                goto cleanup;
            }
        } else if (bi < 0 && oi >= 0 && ti >= 0) {
            if (beq(od, ol, td, tl)) {
                if (!b_add(&merged, od, ol)) {
                    free(merged.data);
                    goto cleanup;
                }
            } else {
                MergeResult st = { 0 };
                if (!m3_bytes(path, "", 0, od, ol, td, tl, &merged, &st)) {
                    free(merged.data);
                    goto cleanup;
                }
                conflicts += st.conflicts;
            }
        } else if (bi >= 0 && oi < 0 && ti < 0) {
            deleted = true;
        } else if (bi >= 0 && oi >= 0 && ti < 0) {
            if (beq(od, ol, bd, bl)) {
                deleted = true;
            } else {
                if (!put_mod_del(od, ol, false, NULL, 0, true, &merged)) {
                    free(merged.data);
                    goto cleanup;
                }
                conflicts += 1u;
            }
        } else if (bi >= 0 && oi < 0 && ti >= 0) {
            if (beq(td, tl, bd, bl)) {
                deleted = true;
            } else {
                if (!put_mod_del(NULL, 0, true, td, tl, false, &merged)) {
                    free(merged.data);
                    goto cleanup;
                }
                conflicts += 1u;
            }
        } else {
            /* in all three */
            if (beq(od, ol, td, tl) || beq(td, tl, bd, bl)) {
                if (!b_add(&merged, od, ol)) {
                    free(merged.data);
                    goto cleanup;
                }
            } else if (beq(od, ol, bd, bl)) {
                if (!b_add(&merged, td, tl)) {
                    free(merged.data);
                    goto cleanup;
                }
            } else {
                MergeResult st = { 0 };
                if (!m3_bytes(path, bd, bl, od, ol, td, tl, &merged, &st)) {
                    free(merged.data);
                    goto cleanup;
                }
                conflicts += st.conflicts;
            }
        }

        /* append dual-move conflicts from base file */
        if (bi >= 0) {
            for (uint32_t d = 0; d < dcnt; d++) {
                if (duals[d].base_file != (uint32_t)bi) continue;
                if (merged.len > 0 && merged.data[merged.len - 1u] != '\n') {
                    if (!b_add(&merged, "\n", 1u)) {
                        free(merged.data);
                        goto cleanup;
                    }
                }
                if (!b_add(&merged, duals[d].cftxt, duals[d].cflen)) {
                    free(merged.data);
                    goto cleanup;
                }
                deleted = false;
                conflicts += 1u;
            }
        }

        char *content = NULL;
        size_t clen = 0;
        if (!deleted) {
            clen = merged.len;
            content = b_takez(&merged);
            if (!content) {
                free(merged.data);
                goto cleanup;
            }
        } else {
            free(merged.data);
        }

        if (!add_mf(out, path, content, clen, conflicts, deleted)) {
            free(content);
            goto cleanup;
        }
    }

    ok = true;

cleanup:
    for (uint32_t i = 0; i < pcnt; i++) free(upaths[i]);
    free(upaths);
    for (uint32_t i = 0; i < theirs_cnt; i++) {
        free(tmod[i]);
        rl_free(&trepls[i]);
    }
    free(tmodl);
    free(tmod);
    free(trepls);
    for (uint32_t i = 0; i < ours_cnt; i++) {
        free(omod[i]);
        rl_free(&orepls[i]);
    }
    free(omodl);
    free(omod);
    free(orepls);
    for (uint32_t i = 0; i < dcnt; i++) dm_free(&duals[i]);
    free(duals);
    free(tconf);
    free(oconf);
    free(tmv);
    free(omv);
    if (!ok) multi_merge_free(out);
    return ok;
}

void multi_merge_free(MultiMergeResult *r) {
    if (!r) return;
    for (uint32_t i = 0; i < r->file_cnt; i++) {
        free(r->files[i].path);
        free(r->files[i].content);
    }
    free(r->files);
    memset(r, 0, sizeof(*r));
}
