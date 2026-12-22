#include "merge.h"
#include "patch.h"
#include "rename.h"

#include <stdlib.h>
#include <string.h>

#define MERGE_MIN_MOVE_LINES 8

typedef struct {
    char  *data;
    size_t len;
    size_t cap;
} Buf;

static bool b_add(Buf *b, const char *s, size_t n) {
    if (b->len + n > b->cap) {
        size_t cap = b->cap ? b->cap << 1 : 256;
        while (cap < b->len + n) cap <<= 1;
        char *p = realloc(b->data, cap);
        if (!p) return false;
        b->data = p;
        b->cap = cap;
    }
    if (n) memcpy(b->data + b->len, s, n);
    b->len += n;
    return true;
}

static bool b_reind_raw(Buf *b, const char *raw, size_t raw_l,
                                      bool blk_ln, int16_t dind) {
    if (dind == 0 || blk_ln) {
        return b_add(b, raw, raw_l);
    }
    if (dind > 0) {
        size_t add = (size_t)dind;
        if (b->len+add+raw_l > b->cap) {
            size_t new_cap = b->cap ? b->cap << 1 : 256u;
            while (new_cap < b->len+add+raw_l) new_cap <<= 1;
            char *p = realloc(b->data, new_cap);
            if (!p) return false;
            b->data = p;
            b->cap = new_cap;
        }
        memset(b->data + b->len, ' ', add);
        b->len += add;
        if (raw_l > 0) {
            memcpy(b->data + b->len, raw, raw_l);
            b->len += raw_l;
        }
        return true;
    }
    int32_t strip = -(int32_t)dind;
    size_t skip = 0;
    int32_t cols = 0;
    while (skip < raw_l && cols < strip) {
        char c = raw[skip];
        if (c == ' ') {
            cols += 1;
            skip += 1u;
        } else if (c == '\t') {
            if (cols + 4 > strip) break;
            cols += 4;
            skip += 1u;
        } else {
            break;
        }
    }
    return b_add(b, raw + skip, raw_l - skip);
}

static bool b_reind_txt(Buf *b, const char *text, size_t tlen,
                                       int16_t dind) {
    if (dind == 0 || tlen == 0) {
        return b_add(b, text, tlen);
    }
    size_t pos = 0;
    while (pos < tlen) {
        size_t start = pos;
        while (pos < tlen && text[pos] != '\n') pos++;
        if (pos < tlen && text[pos] == '\n') pos++;
        size_t llen = pos - start;
        bool blank = true;
        for (size_t i = 0; i < llen; i++) {
            char c = text[start + i];
            if (c != ' ' && c != '\t' && c != '\r' && c != '\n') {
                blank = false;
                break;
            }
        }
        if (!b_reind_raw(b, text + start, llen, blank, dind)) {
            return false;
        }
    }
    return true;
}

static bool b_line(Buf *b, const AstTree *base_t, uint32_t lid,
                                 int16_t dind) {
    const LineRec *lr = &base_t->lines[lid];
    return b_reind_raw(b, base_t->src + lr->byte_off, lr->byte_len,
                                     lr->trim_len == 0u, dind);
}



typedef struct {
    uint32_t b_start;
    uint32_t b_len;
    char    *text;
    size_t   text_len;
    uint8_t  fmv;
} BaseEdit;

typedef struct {
    BaseEdit *data;
    uint32_t  cnt;
    uint32_t  cap;
} EditVec;

static void ev_free(EditVec *v) {
    for (uint32_t i = 0; i < v->cnt; i++) {
        free(v->data[i].text);
    }
    free(v->data);
    v->data = NULL;
    v->cnt = 0;
    v->cap = 0;
}

static bool ev_push(EditVec *v, uint32_t b_start, uint32_t b_len,
                          const char *text, size_t tlen, uint8_t fmv) {
    if (v->cnt >= v->cap) {
        uint32_t new_cap = v->cap ? v->cap << 1 : 32u;
        BaseEdit *p = realloc(v->data, (size_t)new_cap * sizeof(*p));
        if (!p) return false;
        v->data = p;
        v->cap = new_cap;
    }
    char *copy = NULL;
    if (tlen > 0) {
        copy = malloc(tlen);
        if (!copy) {
            return false;
        }
        memcpy(copy, text, tlen);
    }
    v->data[v->cnt++] = (BaseEdit){ b_start, b_len, copy, tlen, fmv };
    return true;
}

static int cmp_ed(const void *a, const void *b) {
    const BaseEdit *ea = (const BaseEdit *)a;
    const BaseEdit *eb = (const BaseEdit *)b;
    if (ea->b_start < eb->b_start) return -1;
    if (ea->b_start > eb->b_start) return 1;
    if (ea->b_len < eb->b_len) return -1;
    if (ea->b_len > eb->b_len) return 1;
    return 0;
}

static uint32_t ins_bpos(const MovePatch *p, uint32_t idx) {
    /* stick to adjacent keep so inserts dont jump a move */
    if (idx > 0 && p->ops[idx - 1].kind == PATCH_KEEP) {
        return p->ops[idx - 1].old_start + p->ops[idx - 1].old_len;
    }
    if (idx + 1 < p->op_cnt && p->ops[idx + 1].kind == PATCH_KEEP) {
        return p->ops[idx + 1].old_start;
    }
    for (int i = (int)idx - 1; i >= 0; i--) {
        if (p->ops[i].kind == PATCH_KEEP) {
            return p->ops[i].old_start + p->ops[i].old_len;
        }
    }
    for (uint32_t i = idx + 1; i < p->op_cnt; i++) {
        if (p->ops[i].kind == PATCH_KEEP) {
            return p->ops[i].old_start;
        }
    }
    return 0;
}

static bool is_big_mv(const PatchOp *op) {
    /* skip tiny/noisy moves, bad dind causes fake conflicts */
    if (op->kind != PATCH_MOVE) return false;
    if (op->old_len < MERGE_MIN_MOVE_LINES) return false;
    return op->inner_cnt * 4 <= op->old_len;
}

static bool grab_edits(const AstTree *base_t, const MovePatch *p, EditVec *out) {
    for (uint32_t i = 0; i < p->op_cnt; i++) {
        const PatchOp *op = &p->ops[i];
        if (op->kind == PATCH_DELETE) {
            if (!ev_push(out, op->old_start, op->old_len, NULL, 0, 0)) {
                return false;
            }
        } else if (op->kind == PATCH_INSERT) {
            uint32_t bpos = ins_bpos(p, i);
            if (!ev_push(out, bpos, 0u, op->insert_text, op->insert_len, 0)) {
                return false;
            }
        } else if (op->kind == PATCH_MOVE && !is_big_mv(op)) {
            /* lower noisy/tiny moves to del+ins */
            if (!ev_push(out, op->old_start, op->old_len, NULL, 0, 0)) {
                return false;
            }
            Buf tmp = { 0 };
            uint32_t o_cur = 0;
            for (uint32_t k = 0; k < op->inner_cnt; k++) {
                const PatchInnerEdit *ed = &p->inners[op->inner_start + k];
                while (o_cur < ed->old_off) {
                    if (!b_line(&tmp, base_t, op->old_start + o_cur, op->delta_indent)) {
                        free(tmp.data);
                        return false;
                    }
                    o_cur++;
                }
                if (!b_add(&tmp, ed->new_text, ed->new_text_len)) {
                    free(tmp.data);
                    return false;
                }
                o_cur = ed->old_off + ed->old_len;
            }
            while (o_cur < op->old_len) {
                if (!b_line(&tmp, base_t, op->old_start + o_cur, op->delta_indent)) {
                    free(tmp.data);
                    return false;
                }
                o_cur++;
            }
            uint32_t bpos = ins_bpos(p, i);
            bool ok = ev_push(out, bpos, 0u, tmp.data, tmp.len, 0);
            free(tmp.data);
            if (!ok) {
                return false;
            }
        } else {
            uint8_t fm = (op->kind == PATCH_MOVE) ? 1u : 0u;
            for (uint32_t k = 0; k < op->inner_cnt; k++) {
                const PatchInnerEdit *ed = &p->inners[op->inner_start + k];
                if (!ev_push(out, op->old_start + ed->old_off, ed->old_len,
                                   ed->new_text, ed->new_text_len, fm)) {
                    return false;
                }
            }
        }
    }
    if (out->cnt > 1u) {
        qsort(out->data, out->cnt, sizeof(BaseEdit), cmp_ed);
    }
    return true;
}



typedef struct {
    uint32_t op_idx;
    uint32_t o_start;
    uint32_t o_end;      /* excl */
    uint32_t dst_pos;    /* base line dst */
    int16_t  delta_indent;
    uint8_t  side;       /* 0 ours 1 theirs */
    uint8_t  conf;
    uint8_t  skip;       /* dup identical move already taken by ours */
} MoveInfo;

static bool ovlp(uint32_t a0, uint32_t a1, uint32_t b0, uint32_t b1) {
    return (a0 < b1) && (b0 < a1);
}

static bool chk_straddle(const EditVec *ev, uint32_t o_lo, uint32_t o_hi) {
    for (uint32_t i = 0; i < ev->cnt; i++) {
        uint32_t e0 = ev->data[i].b_start;
        uint32_t e1 = e0 + ev->data[i].b_len;
        if (ev->data[i].b_len == 0u) continue;
        if ((e0 < o_lo && e1 > o_lo) || (e0 < o_hi && e1 > o_hi)) {
            return true;
        }
    }
    return false;
}

static bool chk_maj_del(const MovePatch *other_p, uint32_t o_lo, uint32_t o_hi) {
    uint32_t len = o_hi - o_lo;
    if (len == 0u) return false;
    uint32_t del = 0u;
    for (uint32_t i = 0; i < other_p->op_cnt; i++) {
        const PatchOp *op = &other_p->ops[i];
        if (op->kind != PATCH_DELETE) continue;
        uint32_t a0 = op->old_start;
        uint32_t a1 = op->old_start + op->old_len;
        uint32_t lo = (a0 > o_lo) ? a0 : o_lo;
        uint32_t hi = (a1 < o_hi) ? a1 : o_hi;
        if (hi > lo) {
            del += (hi - lo);
        }
    }
    return del * 2u >= len;
}

static void grab_moves(const MovePatch *p, uint8_t side,
                          MoveInfo **arr, uint32_t *cnt) {
    for (uint32_t i = 0; i < p->op_cnt; i++) {
        const PatchOp *op = &p->ops[i];
        if (!is_big_mv(op)) continue;
        uint32_t dst = ins_bpos(p, i);
        MoveInfo mi;
        mi.op_idx = i;
        mi.o_start = op->old_start;
        mi.o_end = op->old_start + op->old_len;
        mi.dst_pos = dst;
        mi.delta_indent = op->delta_indent;
        mi.side = side;
        mi.conf = 0;
        mi.skip = 0;
        (*arr)[(*cnt)++] = mi;
    }
}



static bool replay_cl(const AstTree *base_t, uint32_t c_lo, uint32_t c_hi,
                                const EditVec *ev, uint32_t e_begin, uint32_t e_end,
                                uint8_t mv, uint8_t mside, uint8_t tside,
                                int16_t aind, Buf *out) {
    uint32_t pos = c_lo;
    for (uint32_t i = e_begin; i < e_end; i++) {
        const BaseEdit *ed = &ev->data[i];
        uint32_t target = ed->b_start;
        if (target < c_lo) target = c_lo;
        if (target > c_hi) target = c_hi;
        while (pos < target) {
            if (!b_line(out, base_t, pos, aind)) {
                return false;
            }
            pos++;
        }
        int16_t ind = (mv && mside != tside) ? aind : 0;
        if (!b_reind_txt(out, ed->text, ed->text_len, ind)) {
            return false;
        }
        uint32_t ed_end = ed->b_start + ed->b_len;
        if (ed_end > pos) {
            pos = (ed_end < c_hi) ? ed_end : c_hi;
        }
    }
    while (pos < c_hi) {
        if (!b_line(out, base_t, pos, aind)) {
            return false;
        }
        pos++;
    }
    return true;
}

static bool put_conf(Buf *out, const Buf *ours_b, const Buf *theirs_b) {
    static const char h1[] = "<<<<<<< OURS\n";
    static const char h2[] = "=======\n";
    static const char h3[] = ">>>>>>> THEIRS\n";
    if (!b_add(out, h1, sizeof(h1) - 1u)) return false;
    if (!b_add(out, ours_b->data, ours_b->len)) return false;
    if (ours_b->len > 0 && ours_b->data[ours_b->len - 1u] != '\n') {
        if (!b_add(out, "\n", 1u)) return false;
    }
    if (!b_add(out, h2, sizeof(h2) - 1u)) return false;
    if (!b_add(out, theirs_b->data, theirs_b->len)) return false;
    if (theirs_b->len > 0 && theirs_b->data[theirs_b->len - 1u] != '\n') {
        if (!b_add(out, "\n", 1u)) return false;
    }
    if (!b_add(out, h3, sizeof(h3) - 1u)) return false;
    return true;
}

/* line-level zoom when a cluster conflicts */

typedef struct {
    const char *ptr;
    size_t      len;
    uint64_t    hash;
} LineSlice;

typedef struct {
    LineSlice *data;
    uint32_t   cnt;
} SliceVec;

static bool split_lns(const Buf *b, SliceVec *out) {
    out->data = NULL;
    out->cnt = 0;
    if (b->len == 0) {
        return true;
    }
    uint32_t cnt = 0;
    for (size_t i = 0; i < b->len; i++) {
        if (b->data[i] == '\n') cnt++;
    }
    if (b->data[b->len - 1u] != '\n') cnt++;

    LineSlice *arr = malloc((size_t)cnt * sizeof(*arr));
    if (!arr) return false;

    uint32_t idx = 0;
    size_t pos = 0;
    while (pos < b->len) {
        size_t start = pos;
        while (pos < b->len && b->data[pos] != '\n') pos++;
        if (pos < b->len && b->data[pos] == '\n') pos++;
        size_t len = pos - start;
        arr[idx].ptr = b->data + start;
        arr[idx].len = len;
        arr[idx].hash = ast_hash_bytes(arr[idx].ptr, len);
        idx++;
    }
    out->data = arr;
    out->cnt = idx;
    return true;
}

static bool lcs_map(const SliceVec *base, const SliceVec *side, uint32_t *out_map) {
    uint32_t bn = base->cnt;
    uint32_t sn = side->cnt;
    for (uint32_t i = 0; i < bn; i++) {
        out_map[i] = UINT32_MAX;
    }
    if (bn == 0 || sn == 0) {
        return true;
    }

    size_t stride = (size_t)sn + 1u;
    uint32_t *dp = calloc(((size_t)bn + 1) * stride, sizeof(*dp));
    if (!dp) return false;

    for (int i = (int)bn - 1; i >= 0; i--) {
        uint64_t bh = base->data[i].hash;
        size_t bl = base->data[i].len;
        const char *bp = base->data[i].ptr;
        uint32_t *row = dp + (size_t)i * stride;
        uint32_t *next_row = dp + (size_t)(i + 1) * stride;
        for (int j = (int)sn - 1; j >= 0; j--) {
            if (bh == side->data[j].hash && bl == side->data[j].len &&
                (bl == 0 || memcmp(bp, side->data[j].ptr, bl) == 0)) {
                row[j] = next_row[j + 1] + 1u;
            } else {
                uint32_t d = next_row[j];
                uint32_t r = row[j + 1];
                row[j] = (d >= r) ? d : r;
            }
        }
    }

    uint32_t i = 0, j = 0;
    while (i < bn && j < sn) {
        if (base->data[i].hash == side->data[j].hash &&
            base->data[i].len == side->data[j].len &&
            (base->data[i].len == 0 ||
             memcmp(base->data[i].ptr, side->data[j].ptr, base->data[i].len) == 0)) {
            out_map[i] = j;
            i++;
            j++;
        } else if (dp[(size_t)(i + 1u) * stride + j] >= dp[(size_t)i * stride + (j + 1u)]) {
            i++;
        } else {
            j++;
        }
    }

    free(dp);
    return true;
}

static bool b_slice(const SliceVec *sv, uint32_t lo, uint32_t hi, Buf *out) {
    out->data = NULL;
    out->len = 0;
    out->cap = 0;
    if (lo >= hi) {
        return true;
    }
    const char *start = sv->data[lo].ptr;
    const char *end = sv->data[hi - 1u].ptr + sv->data[hi - 1u].len;
    return b_add(out, start, (size_t)(end - start));
}

static bool b_eq(const Buf *a, const Buf *b) {
    if (a->len != b->len) return false;
    return a->len == 0 || memcmp(a->data, b->data, a->len) == 0;
}

static bool put_gap(const SliceVec *base, uint32_t b0, uint32_t b1,
                          const SliceVec *ours, uint32_t o0, uint32_t o1,
                          const SliceVec *theirs, uint32_t t0, uint32_t t1,
                          Buf *out, MergeResult *stats) {
    Buf bb = { 0 }, ob = { 0 }, tb = { 0 };
    bool ok = b_slice(base, b0, b1, &bb) &&
              b_slice(ours, o0, o1, &ob) &&
              b_slice(theirs, t0, t1, &tb);
    if (!ok) {
        free(bb.data);
        free(ob.data);
        free(tb.data);
        return false;
    }

    bool osame = b_eq(&ob, &bb);
    bool tsame = b_eq(&tb, &bb);

    if (osame && tsame) {
        ok = b_add(out, bb.data, bb.len);
    } else if (osame) {
        ok = b_add(out, tb.data, tb.len);
        stats->auto_merged_edits++;
    } else if (tsame) {
        ok = b_add(out, ob.data, ob.len);
        stats->auto_merged_edits++;
    } else if (b_eq(&ob, &tb)) {
        ok = b_add(out, ob.data, ob.len);
    } else {
        ok = put_conf(out, &ob, &tb);
        stats->conflicts++;
    }

    free(bb.data);
    free(ob.data);
    free(tb.data);
    return ok;
}

static bool zoom_m3(const Buf *base_b, const Buf *ours_b, const Buf *theirs_b,
                              Buf *out, MergeResult *stats) {
    SliceVec bs = { 0 }, os = { 0 }, ts = { 0 };
    if (!split_lns(base_b, &bs) ||
        !split_lns(ours_b, &os) ||
        !split_lns(theirs_b, &ts)) {
        free(bs.data);
        free(os.data);
        free(ts.data);
        return false;
    }

    /* trim shared prefix/suffix on insert collision */
    if (!bs.cnt) {
        uint32_t pre = 0, suf = 0;
        while (pre < os.cnt && pre < ts.cnt &&
               os.data[pre].hash == ts.data[pre].hash &&
               os.data[pre].len == ts.data[pre].len &&
               (!os.data[pre].len || memcmp(os.data[pre].ptr, ts.data[pre].ptr, os.data[pre].len) == 0)) {
            pre++;
        }
        while (suf < os.cnt - pre && suf < ts.cnt - pre &&
               os.data[os.cnt - 1 - suf].hash == ts.data[ts.cnt - 1 - suf].hash &&
               os.data[os.cnt - 1 - suf].len == ts.data[ts.cnt - 1 - suf].len &&
               (!os.data[os.cnt - 1 - suf].len ||
                memcmp(os.data[os.cnt - 1 - suf].ptr, ts.data[ts.cnt - 1 - suf].ptr,
                       os.data[os.cnt - 1 - suf].len) == 0)) {
            suf++;
        }

        bool ok = true;
        Buf pref_b = { 0 }, omid = { 0 }, tmid = { 0 }, suf_b = { 0 };
        ok = b_slice(&os, 0, pre, &pref_b) &&
             b_slice(&os, pre, os.cnt - suf, &omid) &&
             b_slice(&ts, pre, ts.cnt - suf, &tmid) &&
             b_slice(&os, os.cnt - suf, os.cnt, &suf_b);
        if (ok) ok = b_add(out, pref_b.data, pref_b.len);
        if (ok) {
            if (b_eq(&omid, &tmid)) {
                ok = b_add(out, omid.data, omid.len);
            } else {
                ok = put_conf(out, &omid, &tmid);
                stats->conflicts++;
            }
        }
        if (ok) ok = b_add(out, suf_b.data, suf_b.len);
        free(suf_b.data);
        free(tmid.data);
        free(omid.data);
        free(pref_b.data);
        free(bs.data);
        free(os.data);
        free(ts.data);
        return ok;
    }

    /* 3-way exact trim so shared braces stay outside markers */
    uint32_t pre3 = 0, suf3 = 0;
    while (pre3 < bs.cnt && pre3 < os.cnt && pre3 < ts.cnt &&
           bs.data[pre3].hash == os.data[pre3].hash &&
           bs.data[pre3].hash == ts.data[pre3].hash &&
           bs.data[pre3].len == os.data[pre3].len &&
           bs.data[pre3].len == ts.data[pre3].len &&
           (!bs.data[pre3].len ||
            (memcmp(bs.data[pre3].ptr, os.data[pre3].ptr, bs.data[pre3].len) == 0 &&
             memcmp(bs.data[pre3].ptr, ts.data[pre3].ptr, bs.data[pre3].len) == 0))) {
        pre3++;
    }
    while (suf3 < bs.cnt - pre3 && suf3 < os.cnt - pre3 && suf3 < ts.cnt - pre3 &&
           bs.data[bs.cnt - 1 - suf3].hash == os.data[os.cnt - 1 - suf3].hash &&
           bs.data[bs.cnt - 1 - suf3].hash == ts.data[ts.cnt - 1 - suf3].hash &&
           bs.data[bs.cnt - 1 - suf3].len == os.data[os.cnt - 1 - suf3].len &&
           bs.data[bs.cnt - 1 - suf3].len == ts.data[ts.cnt - 1 - suf3].len &&
           (!bs.data[bs.cnt - 1 - suf3].len ||
            (memcmp(bs.data[bs.cnt - 1 - suf3].ptr, os.data[os.cnt - 1 - suf3].ptr,
                    bs.data[bs.cnt - 1 - suf3].len) == 0 &&
             memcmp(bs.data[bs.cnt - 1 - suf3].ptr, ts.data[ts.cnt - 1 - suf3].ptr,
                    bs.data[bs.cnt - 1 - suf3].len) == 0))) {
        suf3++;
    }

    if (pre3 > 0 || suf3 > 0) {
        Buf pre_b = { 0 }, suf_b = { 0 }, bm = { 0 }, om = { 0 }, tm = { 0 };
        bool ok = b_slice(&bs, 0, pre3, &pre_b) &&
                  b_slice(&bs, pre3, bs.cnt - suf3, &bm) &&
                  b_slice(&os, pre3, os.cnt - suf3, &om) &&
                  b_slice(&ts, pre3, ts.cnt - suf3, &tm) &&
                  b_slice(&bs, bs.cnt - suf3, bs.cnt, &suf_b);
        if (ok) ok = b_add(out, pre_b.data, pre_b.len);
        if (ok) {
            if (b_eq(&om, &bm)) {
                ok = b_add(out, tm.data, tm.len);
                if (!b_eq(&tm, &bm)) stats->auto_merged_edits++;
            } else if (b_eq(&tm, &bm)) {
                ok = b_add(out, om.data, om.len);
                stats->auto_merged_edits++;
            } else if (b_eq(&om, &tm)) {
                ok = b_add(out, om.data, om.len);
            } else {
                ok = zoom_m3(&bm, &om, &tm, out, stats);
            }
        }
        if (ok) ok = b_add(out, suf_b.data, suf_b.len);
        free(suf_b.data);
        free(tm.data);
        free(om.data);
        free(bm.data);
        free(pre_b.data);
        free(bs.data);
        free(os.data);
        free(ts.data);
        return ok;
    }

    /* bail on huge dp */
    if ((uint64_t)bs.cnt * (uint64_t)os.cnt > 4000000ULL ||
        (uint64_t)bs.cnt * (uint64_t)ts.cnt > 4000000ULL) {
        // fprintf(stderr, "merge3 zoom bail: b=%u o=%u t=%u\n", bs.cnt, os.cnt, ts.cnt);
        free(bs.data);
        free(os.data);
        free(ts.data);
        bool ok = put_conf(out, ours_b, theirs_b);
        stats->conflicts++;
        return ok;
    }

    uint32_t *o_map = malloc((size_t)bs.cnt * sizeof(*o_map));
    uint32_t *t_map = malloc((size_t)bs.cnt * sizeof(*t_map));
    bool ok = false;
    if (!o_map || !t_map) {
        goto zoom_cleanup;
    }
    if (!lcs_map(&bs, &os, o_map) || !lcs_map(&bs, &ts, t_map)) {
        goto zoom_cleanup;
    }

    uint32_t b_cur = 0, o_cur = 0, t_cur = 0;
    for (uint32_t b = 0; b < bs.cnt; b++) {
        if (o_map[b] == UINT32_MAX || t_map[b] == UINT32_MAX) {
            continue;
        }
        if (!put_gap(&bs, b_cur, b, &os, o_cur, o_map[b],
                           &ts, t_cur, t_map[b], out, stats)) {
            goto zoom_cleanup;
        }
        if (!b_add(out, bs.data[b].ptr, bs.data[b].len)) {
            goto zoom_cleanup;
        }
        b_cur = b + 1u;
        o_cur = o_map[b] + 1u;
        t_cur = t_map[b] + 1u;
    }

    if (!put_gap(&bs, b_cur, bs.cnt, &os, o_cur, os.cnt,
                       &ts, t_cur, ts.cnt, out, stats)) {
        goto zoom_cleanup;
    }

    ok = true;

zoom_cleanup:
    free(t_map);
    free(o_map);
    free(ts.data);
    free(os.data);
    free(bs.data);
    return ok;
}

static bool m_range(const AstTree *base_t, uint32_t r_lo, uint32_t r_hi,
                        const EditVec *ours_e, const EditVec *theirs_e,
                        uint8_t mv, uint8_t mside, int16_t aind,
                        const uint8_t *skp,
                        Buf *out, MergeResult *stats, uint8_t *saw_o) {
    uint32_t oi = 0, ti = 0;
    while (oi < ours_e->cnt &&
           (ours_e->data[oi].b_start + ours_e->data[oi].b_len < r_lo ||
            (ours_e->data[oi].b_len > 0 && ours_e->data[oi].b_start + ours_e->data[oi].b_len == r_lo))) {
        oi++;
    }
    while (ti < theirs_e->cnt &&
           (theirs_e->data[ti].b_start + theirs_e->data[ti].b_len < r_lo ||
            (theirs_e->data[ti].b_len > 0 && theirs_e->data[ti].b_start + theirs_e->data[ti].b_len == r_lo))) {
        ti++;
    }

    uint32_t pos = r_lo;
    while (pos <= r_hi) {
        /* ignore edits on detached lines */
        if (!mv && skp) {
            while (oi < ours_e->cnt && ours_e->data[oi].b_start == pos &&
                   pos < r_hi && skp[pos]) {
                oi++;
            }
            while (ti < theirs_e->cnt && theirs_e->data[ti].b_start == pos &&
                   pos < r_hi && skp[pos]) {
                ti++;
            }
        }

        bool o_here = (oi < ours_e->cnt && ours_e->data[oi].b_start == pos &&
                       (pos < r_hi || ours_e->data[oi].b_len == 0u));
        bool t_here = (ti < theirs_e->cnt && theirs_e->data[ti].b_start == pos &&
                       (pos < r_hi || theirs_e->data[ti].b_len == 0u));

        if (pos == r_hi && (mv || r_hi < base_t->line_cnt)) {
            /* inserts at r_hi belong to next seg */
            break;
        }

        if (!o_here && !t_here) {
            if (pos == r_hi) {
                break;
            }
            if (!mv && skp && skp[pos]) {
                pos++;
                continue;
            }
            if (!b_line(out, base_t, pos, aind)) {
                return false;
            }
            pos++;
            continue;
        }

        /* strict overlap only so neighbors dont fake-conflict */
        uint32_t o_beg = oi, t_beg = ti;
        uint32_t c_lo = pos;
        uint32_t c_hi = pos;
        bool grew = true;
        while (grew) {
            grew = false;
            while (oi < ours_e->cnt) {
                uint32_t e0 = ours_e->data[oi].b_start;
                uint32_t el = ours_e->data[oi].b_len;
                bool inb = (e0 < r_hi) || (e0 == r_hi && el == 0u && !mv);
                bool ovl = (c_hi == c_lo) ? (e0 == c_lo) : (e0 < c_hi);
                if (!inb || !ovl) break;
                uint32_t ee = e0 + el;
                if (ee > r_hi) ee = r_hi;
                if (ee > c_hi) {
                    c_hi = ee;
                    grew = true;
                }
                oi++;
            }
            while (ti < theirs_e->cnt) {
                uint32_t e0 = theirs_e->data[ti].b_start;
                uint32_t el = theirs_e->data[ti].b_len;
                bool inb = (e0 < r_hi) || (e0 == r_hi && el == 0u && !mv);
                bool ovl = (c_hi == c_lo) ? (e0 == c_lo) : (e0 < c_hi);
                if (!inb || !ovl) break;
                uint32_t ee = e0 + el;
                if (ee > r_hi) ee = r_hi;
                if (ee > c_hi) {
                    c_hi = ee;
                    grew = true;
                }
                ti++;
            }
        }

        if (mv) {
            if (mside == 0u && ti > t_beg) *saw_o = 1u;
            if (mside == 1u && oi > o_beg) *saw_o = 1u;
        }

        if (oi > o_beg && ti == t_beg) {
            if (!replay_cl(base_t, c_lo, c_hi, ours_e, o_beg, oi,
                                     mv, mside, 0u, aind, out)) {
                return false;
            }
            if (!mv) stats->auto_merged_edits++;
        } else if (ti > t_beg && oi == o_beg) {
            if (!replay_cl(base_t, c_lo, c_hi, theirs_e, t_beg, ti,
                                     mv, mside, 1u, aind, out)) {
                return false;
            }
            if (!mv) stats->auto_merged_edits++;
        } else {
            Buf ob = { 0 }, tb = { 0 };
            bool ok = replay_cl(base_t, c_lo, c_hi, ours_e, o_beg, oi,
                                          mv, mside, 0u, aind, &ob) &&
                      replay_cl(base_t, c_lo, c_hi, theirs_e, t_beg, ti,
                                          mv, mside, 1u, aind, &tb);
            if (!ok) {
                free(ob.data);
                free(tb.data);
                return false;
            }
            if (ob.len == tb.len && (ob.len == 0 || memcmp(ob.data, tb.data, ob.len) == 0)) {
                ok = b_add(out, ob.data, ob.len);
            } else {
                /* zoom into line level */
                Buf bb = { 0 };
                ok = true;
                for (uint32_t bl = c_lo; bl < c_hi && ok; bl++) {
                    ok = b_line(&bb, base_t, bl, aind);
                }
                if (ok) {
                    ok = zoom_m3(&bb, &ob, &tb, out, stats);
                }
                free(bb.data);
            }
            free(ob.data);
            free(tb.data);
            if (!ok) return false;
        }

        if (c_hi > pos) {
            pos = c_hi;
        } else {
            /* insert done, emit base line */
            if (pos < r_hi) {
                if (!(!mv && skp && skp[pos])) {
                    if (!b_line(out, base_t, pos, aind)) {
                        return false;
                    }
                }
            }
            pos++;
        }
    }

    return true;
}

static bool put_conf_mv(const AstTree *base_t, const MoveInfo *mi,
                                  const EditVec *ours_e, const EditVec *theirs_e,
                                  Buf *out, MergeResult *stats) {
    Buf ob = { 0 }, tb = { 0 };
    uint8_t dummy = 0;
    MergeResult lst = { 0 };
    int16_t o_ind = (mi->side == 0u) ? mi->delta_indent : 0;
    int16_t t_ind = (mi->side == 1u) ? mi->delta_indent : 0;
    EditVec empty_e = { 0 };

    bool ok = m_range(base_t, mi->o_start, mi->o_end,
                          ours_e, &empty_e, 1u, 0u, o_ind, NULL, &ob, &lst, &dummy) &&
              m_range(base_t, mi->o_start, mi->o_end,
                          &empty_e, theirs_e, 1u, 1u, t_ind, NULL, &tb, &lst, &dummy);
    if (ok) {
        ok = put_conf(out, &ob, &tb);
        stats->conflicts++;
    }
    free(ob.data);
    free(tb.data);
    return ok;
}



static bool ln_eq(const AstTree *a, uint32_t ia, const AstTree *b, uint32_t ib) {
    const LineRec *la = &a->lines[ia], *lb = &b->lines[ib];
    if (la->exact_hash != lb->exact_hash || la->byte_len != lb->byte_len) return false;
    return !la->byte_len || memcmp(a->src + la->byte_off, b->src + lb->byte_off, la->byte_len) == 0;
}

typedef struct {
    uint64_t hash;
    uint32_t len;
    uint32_t b_idx;
    uint32_t s_idx;
    uint32_t b_cnt;
    uint32_t s_cnt;
    uint8_t  used;
} MonoSlot;

typedef struct {
    uint32_t b_idx;
    uint32_t s_idx;
} MonoPair;

static uint32_t ms_find(const MonoSlot *ht, uint32_t mask,
                               const AstTree *t, uint32_t idx) {
    const LineRec *lr = &t->lines[idx];
    uint32_t slot = (uint32_t)lr->exact_hash & mask;
    while (ht[slot].used) {
        if (ht[slot].hash == lr->exact_hash && ht[slot].len == lr->byte_len) {
            return slot;
        }
        slot = (slot + 1u) & mask;
    }
    return slot;
}

static bool ms_lcs(const AstTree *base_t, uint32_t b0, uint32_t b1,
                           const AstTree *side_t, uint32_t s0, uint32_t s1,
                           uint32_t *out_map) {
    uint32_t bn = b1 - b0, sn = s1 - s0;
    size_t stride = (size_t)sn + 1u;
    uint32_t *dp = calloc((size_t)(bn + 1u) * stride, sizeof(*dp));
    if (!dp) return false;
    for (uint32_t i = bn; i-- > 0;) {
        for (uint32_t j = sn; j-- > 0;) {
            if (ln_eq(base_t, b0 + i, side_t, s0 + j)) {
                dp[(size_t)i * stride + j] = dp[(size_t)(i + 1u) * stride + (j + 1u)] + 1u;
            } else {
                uint32_t d1 = dp[(size_t)(i + 1u) * stride + j];
                uint32_t d2 = dp[(size_t)i * stride + (j + 1u)];
                dp[(size_t)i * stride + j] = (d1 >= d2) ? d1 : d2;
            }
        }
    }
    uint32_t i = 0, j = 0;
    while (i < bn && j < sn) {
        if (ln_eq(base_t, b0 + i, side_t, s0 + j)) {
            out_map[b0 + i] = s0 + j;
            i++;
            j++;
        } else if (dp[(size_t)(i + 1u) * stride + j] >= dp[(size_t)i * stride + (j + 1u)]) {
            i++;
        } else {
            j++;
        }
    }
    free(dp);
    return true;
}

/* histogram/patience aligner so no-move merges match git */
static bool mono_align(const AstTree *base_t, uint32_t b0, uint32_t b1,
                                  const AstTree *side_t, uint32_t s0, uint32_t s1,
                                  uint32_t *out_map, int depth) {
    while (b0 < b1 && s0 < s1 && ln_eq(base_t, b0, side_t, s0)) {
        out_map[b0++] = s0++;
    }
    while (b0 < b1 && s0 < s1 && ln_eq(base_t, b1 - 1u, side_t, s1 - 1u)) {
        out_map[--b1] = --s1;
    }
    if (b0 >= b1 || s0 >= s1 || depth >= 64) return true;

    uint32_t bn = b1 - b0, sn = s1 - s0;
    uint32_t hcap = 16u;
    while (hcap < (bn + sn) * 2u) hcap <<= 1;
    uint32_t mask = hcap - 1u;

    MonoSlot *ht = calloc(hcap, sizeof(*ht));
    if (!ht) return false;

    /* count hits, verify raw bytes on hash eq */
    for (uint32_t i = b0; i < b1; i++) {
        uint32_t slot = ms_find(ht, mask, base_t, i);
        while (ht[slot].used && !ln_eq(base_t, ht[slot].b_idx, base_t, i)) {
            slot = (slot + 1u) & mask;
        }
        if (!ht[slot].used) {
            ht[slot].hash = base_t->lines[i].exact_hash;
            ht[slot].len = base_t->lines[i].byte_len;
            ht[slot].b_idx = i;
            ht[slot].s_idx = UINT32_MAX;
            ht[slot].b_cnt = 1u;
            ht[slot].s_cnt = 0u;
            ht[slot].used = 1u;
        } else {
            ht[slot].b_cnt++;
        }
    }
    for (uint32_t j = s0; j < s1; j++) {
        uint32_t slot = ms_find(ht, mask, side_t, j);
        while (ht[slot].used && !ln_eq(base_t, ht[slot].b_idx, side_t, j)) {
            slot = (slot + 1u) & mask;
        }
        if (ht[slot].used) {
            if (ht[slot].s_cnt == 0u) ht[slot].s_idx = j;
            ht[slot].s_cnt++;
        }
    }

    /* pass 1: uniq lines -> patience lis */
    uint32_t u_cnt = 0;
    for (uint32_t i = b0; i < b1; i++) {
        uint32_t slot = ms_find(ht, mask, base_t, i);
        while (ht[slot].used && !ln_eq(base_t, ht[slot].b_idx, base_t, i)) {
            slot = (slot + 1u) & mask;
        }
        if (ht[slot].used && ht[slot].b_cnt == 1u && ht[slot].s_cnt == 1u) u_cnt++;
    }

    if (u_cnt > 0u) {
        MonoPair *pairs = malloc((size_t)u_cnt * sizeof(*pairs));
        uint32_t *tails = malloc((size_t)u_cnt * sizeof(*tails));
        uint32_t *prev = malloc((size_t)u_cnt * sizeof(*prev));
        if (!pairs || !tails || !prev) {
            free(prev); free(tails); free(pairs); free(ht);
            return false;
        }
        uint32_t pc = 0;
        for (uint32_t i = b0; i < b1; i++) {
            uint32_t slot = ms_find(ht, mask, base_t, i);
            while (ht[slot].used && !ln_eq(base_t, ht[slot].b_idx, base_t, i)) {
                slot = (slot + 1u) & mask;
            }
            if (ht[slot].used && ht[slot].b_cnt == 1u && ht[slot].s_cnt == 1u) {
                pairs[pc++] = (MonoPair){ i, ht[slot].s_idx };
            }
        }
        free(ht);

        uint32_t lis_len = 0;
        for (uint32_t k = 0; k < pc; k++) {
            uint32_t lo = 0, hi = lis_len;
            while (lo < hi) {
                uint32_t mid = lo + (hi - lo) / 2u;
                if (pairs[tails[mid]].s_idx < pairs[k].s_idx) lo = mid + 1u;
                else hi = mid;
            }
            prev[k] = (lo > 0u) ? tails[lo - 1u] : UINT32_MAX;
            tails[lo] = k;
            if (lo == lis_len) lis_len++;
        }

        MonoPair *anc = malloc((size_t)lis_len * sizeof(*anc));
        if (!anc) {
            free(prev); free(tails); free(pairs);
            return false;
        }
        uint32_t cur = tails[lis_len - 1u];
        for (uint32_t r = lis_len; r-- > 0;) {
            anc[r] = pairs[cur];
            cur = prev[cur];
        }
        free(prev); free(tails); free(pairs);

        uint32_t pb = b0, ps = s0;
        bool ok = true;
        for (uint32_t r = 0; r < lis_len && ok; r++) {
            ok = mono_align(base_t, pb, anc[r].b_idx,
                                       side_t, ps, anc[r].s_idx, out_map, depth + 1);
            out_map[anc[r].b_idx] = anc[r].s_idx;
            pb = anc[r].b_idx + 1u;
            ps = anc[r].s_idx + 1u;
        }
        if (ok) {
            ok = mono_align(base_t, pb, b1, side_t, ps, s1, out_map, depth + 1);
        }
        free(anc);
        return ok;
    }

    /* pass 2: low-freq run (git histogram style) */
    uint32_t best_b = 0, best_s = 0, best_len = 0, best_freq = UINT32_MAX;
    uint32_t *s_pos = NULL;
    uint32_t s_pos_cap = 0;
    for (uint32_t i = b0; i < b1; i++) {
        uint32_t slot = ms_find(ht, mask, base_t, i);
        while (ht[slot].used && !ln_eq(base_t, ht[slot].b_idx, base_t, i)) {
            slot = (slot + 1u) & mask;
        }
        if (!ht[slot].used || ht[slot].s_cnt == 0u) continue;
        uint32_t freq = ht[slot].b_cnt + ht[slot].s_cnt;
        if (freq > 32u) continue;
        if (best_len > 0u && freq > best_freq && ht[slot].s_cnt > 1u) continue;

        /* scan matching occurrences in side_t */
        uint32_t sc = 0;
        if (ht[slot].s_cnt > s_pos_cap) {
            uint32_t *np = realloc(s_pos, (size_t)ht[slot].s_cnt * sizeof(*np));
            if (!np) { free(s_pos); free(ht); return false; }
            s_pos = np;
            s_pos_cap = ht[slot].s_cnt;
        }
        for (uint32_t j = ht[slot].s_idx; j < s1 && sc < ht[slot].s_cnt; j++) {
            if (ln_eq(base_t, i, side_t, j)) s_pos[sc++] = j;
        }
        for (uint32_t m = 0; m < sc; m++) {
            uint32_t bb = i, ss = s_pos[m];
            while (bb > b0 && ss > s0 && ln_eq(base_t, bb - 1u, side_t, ss - 1u)) {
                bb--; ss--;
            }
            uint32_t be = i + 1u, se = s_pos[m] + 1u;
            while (be < b1 && se < s1 && ln_eq(base_t, be, side_t, se)) {
                be++; se++;
            }
            uint32_t rlen = be - bb;
            if (rlen > best_len || (rlen == best_len && freq < best_freq)) {
                best_b = bb;
                best_s = ss;
                best_len = rlen;
                best_freq = freq;
            }
        }
    }
    free(s_pos);
    free(ht);

    if (best_len > 0u) {
        for (uint32_t k = 0; k < best_len; k++) {
            out_map[best_b + k] = best_s + k;
        }
        return mono_align(base_t, b0, best_b, side_t, s0, best_s, out_map, depth + 1) &&
               mono_align(base_t, best_b + best_len, b1,
                                     side_t, best_s + best_len, s1, out_map, depth + 1);
    }

    if ((uint64_t)bn * (uint64_t)sn <= 250000ULL) {
        return ms_lcs(base_t, b0, b1, side_t, s0, s1, out_map);
    }
    return true;
}

/* slide unmatched runs down so trim agrees on both sides */
static void canon_map(const AstTree *base_t, const AstTree *side_t,
                                  uint32_t *map) {
    uint32_t bn = base_t->line_cnt, sn = side_t->line_cnt;
    bool moved = true;
    int passes = 0;
    while (moved && passes++ < 8) {
        moved = false;
        /* slide unmatched side runs down */
        uint32_t s_prev = 0;
        for (uint32_t b = 0; b < bn; b++) {
            if (map[b] == UINT32_MAX) continue;
            uint32_t s = map[b];
            while (s > s_prev && ln_eq(base_t, b, side_t, s_prev)) {
                map[b] = s_prev;
                s = s_prev;
                moved = true;
                break;
            }
            s_prev = s + 1u;
        }
        /* slide unmatched base runs down */
        uint32_t b_prev = 0;
        for (uint32_t b = 0; b < bn; b++) {
            if (map[b] == UINT32_MAX) continue;
            if (b > b_prev && ln_eq(base_t, b_prev, side_t, map[b])) {
                map[b_prev] = map[b];
                map[b] = UINT32_MAX;
                b_prev = b_prev + 1u;
                moved = true;
            } else {
                b_prev = b + 1u;
            }
        }
        (void)sn;
    }
}

/* monotonic fallback when moves dont interact */
static bool m3_mono(const AstTree *base_t, const AstTree *ours_t,
                             const AstTree *theirs_t, Buf *out, MergeResult *stats) {
    uint32_t bn = base_t->line_cnt, on = ours_t->line_cnt, tn = theirs_t->line_cnt;
    uint32_t *o_map = bn ? malloc((size_t)bn * sizeof(*o_map)) : NULL;
    uint32_t *t_map = bn ? malloc((size_t)bn * sizeof(*t_map)) : NULL;
    if (bn && (!o_map || !t_map)) {
        free(t_map);
        free(o_map);
        return false;
    }
    for (uint32_t i = 0; i < bn; ++i) {
        o_map[i] = UINT32_MAX;
        t_map[i] = UINT32_MAX;
    }

    bool ok = mono_align(base_t, 0, bn, ours_t, 0, on, o_map, 0) &&
              mono_align(base_t, 0, bn, theirs_t, 0, tn, t_map, 0);
    if (!ok) goto mono_done;

    canon_map(base_t, ours_t, o_map);
    canon_map(base_t, theirs_t, t_map);

    uint32_t b_cur = 0, o_cur = 0, t_cur = 0;
    for (uint32_t b = 0; b <= bn; b++) {
        bool is_anc = (b < bn && o_map[b] != UINT32_MAX && t_map[b] != UINT32_MAX &&
                       o_map[b] >= o_cur && t_map[b] >= t_cur);
        if (b < bn && !is_anc) continue;

        uint32_t o_end = (b == bn) ? on : o_map[b];
        uint32_t t_end = (b == bn) ? tn : t_map[b];

        if (b > b_cur || o_end > o_cur || t_end > t_cur) {
            Buf bb = { 0 }, ob = { 0 }, tb = { 0 };
            for (uint32_t i = b_cur; i < b && ok; i++) ok = b_line(&bb, base_t, i, 0);
            for (uint32_t i = o_cur; i < o_end && ok; i++) ok = b_line(&ob, ours_t, i, 0);
            for (uint32_t i = t_cur; i < t_end && ok; i++) ok = b_line(&tb, theirs_t, i, 0);
            if (ok) {
                if (b_eq(&ob, &bb)) {
                    ok = b_add(out, tb.data, tb.len);
                    if (!b_eq(&tb, &bb)) stats->auto_merged_edits++;
                } else if (b_eq(&tb, &bb)) {
                    ok = b_add(out, ob.data, ob.len);
                    stats->auto_merged_edits++;
                } else if (b_eq(&ob, &tb)) {
                    ok = b_add(out, ob.data, ob.len);
                } else {
                    ok = zoom_m3(&bb, &ob, &tb, out, stats);
                }
            }
            free(tb.data);
            free(ob.data);
            free(bb.data);
            if (!ok) goto mono_done;
        }

        if (b < bn) {
            ok = b_line(out, base_t, b, 0);
            if (!ok) goto mono_done;
            b_cur = b + 1;
            o_cur = o_end + 1;
            t_cur = t_end + 1;
        }
    }

mono_done:
    free(t_map);
    free(o_map);
    return ok;
}

static bool b_tree_lns(const AstTree *t, uint32_t lo, uint32_t hi, Buf *out) {
    for (uint32_t l = lo; l < hi && l < t->line_cnt; l++) {
        if (!b_line(out, t, l, 0)) return false;
    }
    return true;
}

static bool b_reind_lns(const char *src, size_t len, int16_t delta, Buf *out) {
    size_t i = 0;
    while (i < len) {
        size_t j = i;
        while (j < len && src[j] != '\n') j++;
        if (j < len) j++;
        const char *ln = src + i;
        size_t lnl = j - i;
        bool blank = true;
        for (size_t k = 0; k < lnl; k++) {
            if (ln[k] != ' ' && ln[k] != '\t' && ln[k] != '\r' && ln[k] != '\n') {
                blank = false;
                break;
            }
        }
        if (delta == 0 || blank) {
            if (!b_add(out, ln, lnl)) return false;
        } else if (delta > 0) {
            for (int k = 0; k < delta; k++) {
                if (!b_add(out, " ", 1)) return false;
            }
            if (!b_add(out, ln, lnl)) return false;
        } else {
            int rem = -delta;
            size_t off = 0;
            while (off < lnl && rem > 0) {
                if (ln[off] == ' ') { off++; rem--; }
                else if (ln[off] == '\t') { off++; rem = (rem > 4) ? rem - 4 : 0; }
                else break;
            }
            if (!b_add(out, ln + off, lnl - off)) return false;
        }
        i = j;
    }
    return true;
}

static bool m_bytes_mono(const char *bd, size_t bl, const char *od, size_t ol,
                             const char *td, size_t tl, Buf *out, MergeResult *stats) {
    AstTree bt = { 0 }, ot = { 0 }, tt = { 0 };
    bool ok = ast_parse(&bt, bd ? bd : "", bl, PARSE_BRACES) &&
              ast_parse(&ot, od ? od : "", ol, PARSE_BRACES) &&
              ast_parse(&tt, td ? td : "", tl, PARSE_BRACES) &&
              m3_mono(&bt, &ot, &tt, out, stats);
    ast_free(&tt);
    ast_free(&ot);
    ast_free(&bt);
    return ok;
}

/* 1-file split+rename retry (only take if fewer conflicts) */
typedef struct {
    uint32_t b0, b1;
    uint32_t n0, n1;
} VfEdit;

static uint32_t grab_vfed(const DiffResult *dr, VfEdit *out, uint32_t cap) {
    uint32_t cnt = 0;
    for (uint32_t i = 0; i < dr->op_cnt && cnt < cap; i++) {
        const DiffOp *op = &dr->ops[i];
        if (op->kind == DIFF_KEEP) {
            for (uint32_t e = 0; e < op->inner_cnt && cnt < cap; e++) {
                const InnerEdit *ed = &dr->inners[op->inner_start + e];
                out[cnt++] = (VfEdit){
                    op->old_start + ed->old_off,
                    op->old_start + ed->old_off + ed->old_len,
                    op->new_start + ed->new_off,
                    op->new_start + ed->new_off + ed->new_len
                };
            }
        } else if (op->kind == DIFF_DELETE) {
            if (i + 1u < dr->op_cnt && dr->ops[i + 1u].kind == DIFF_INSERT) {
                const DiffOp *ins = &dr->ops[i + 1u];
                out[cnt++] = (VfEdit){
                    op->old_start, op->old_start + op->old_len,
                    ins->new_start, ins->new_start + ins->new_len
                };
                i++;
            } else {
                uint32_t npos = (i > 0) ? (dr->ops[i - 1u].new_start + dr->ops[i - 1u].new_len) : 0;
                out[cnt++] = (VfEdit){ op->old_start, op->old_start + op->old_len, npos, npos };
            }
        } else if (op->kind == DIFF_INSERT) {
            if (i + 1u < dr->op_cnt && dr->ops[i + 1u].kind == DIFF_DELETE) {
                const DiffOp *del = &dr->ops[i + 1u];
                out[cnt++] = (VfEdit){
                    del->old_start, del->old_start + del->old_len,
                    op->new_start, op->new_start + op->new_len
                };
                i++;
            } else {
                uint32_t bpos = (i > 0) ? (dr->ops[i - 1u].old_start + dr->ops[i - 1u].old_len) : 0;
                out[cnt++] = (VfEdit){ bpos, bpos, op->new_start, op->new_start + op->new_len };
            }
        }
    }
    return cnt;
}

static bool try_rn_1f(const AstTree *base_t, const AstTree *ours_t,
                                    const AstTree *theirs_t, Buf *io_out, MergeResult *io_stats) {
    for (int side = 0; side < 2; side++) {
        bool is_ours = (side == 0);
        const AstTree *mover_t = is_ours ? ours_t : theirs_t;
        const AstTree *other_t = is_ours ? theirs_t : ours_t;

        DiffResult do_r = { 0 };
        if (!ast_diff(base_t, other_t, &do_r)) return true;
        VfEdit edits[64];
        uint32_t ecnt = grab_vfed(&do_r, edits, 64);

        RenameSeg *segs = NULL;
        uint32_t scnt = 0;
        if (ecnt == 0 ||
            !rename_find_blocks(base_t, 0, base_t->line_cnt, mover_t, 1u,
                                UINT32_MAX, &segs, &scnt) || scnt == 0) {
            free(segs);
            diff_result_free(&do_r);
            continue;
        }

        RenameMap *rms = calloc(scnt, sizeof(*rms));
        if (!rms) {
            free(segs);
            diff_result_free(&do_r);
            continue;
        }
        bool ambig = false;
        bool ok = true;
        for (uint32_t s = 0; s < scnt; s++) {
            if (!rename_extract_map(base_t, segs[s].base_lo, segs[s].base_hi,
                                    mover_t, segs[s].dst_lo, segs[s].dst_hi, &rms[s])) {
                ok = false;
                break;
            }
            if (rms[s].ambiguous) ambig = true;
        }
        /* bail if halves disagree on a rename */
        for (uint32_t s = 0; s < scnt && ok && !ambig; s++) {
            for (uint32_t t = s + 1u; t < scnt; t++) {
                if (!rename_maps_consistent(&rms[s], &rms[t])) {
                    ambig = true;
                    break;
                }
            }
        }

        Buf nmv = { 0 }, noth = { 0 };
        uint32_t m_cur = 0;
        bool did_any = false;
        uint32_t cb0[16], cb1[16];
        uint32_t ccnt = 0;

        for (uint32_t s = 0; s < scnt && ok && !ambig && ccnt < 16; s++) {
            const RenameSeg *seg = &segs[s];
            const RenameMap *rm = &rms[s];
            if (rm->cnt == 0) continue;

            Buf bblk = { 0 }, oblk = { 0 }, mraw = { 0 }, mblk = { 0 };
            Buf mgraw = { 0 }, mgind = { 0 };
            char *brw = NULL, *orw = NULL;
            size_t brwl = 0, orwl = 0;
            bool hit = false;
            uint32_t cur_b = seg->base_lo;

            for (uint32_t ei = 0; ei < ecnt; ei++) {
                const VfEdit *e = &edits[ei];
                bool inside = (e->b0 == e->b1) ? (e->b0 > seg->base_lo && e->b0 < seg->base_hi)
                                               : ovlp(e->b0, e->b1, seg->base_lo, seg->base_hi);
                if (!inside) continue;
                uint32_t eb0 = (e->b0 < seg->base_lo) ? seg->base_lo : e->b0;
                uint32_t eb1 = (e->b1 > seg->base_hi) ? seg->base_hi : e->b1;
                if (eb0 > cur_b) b_tree_lns(base_t, cur_b, eb0, &oblk);
                b_tree_lns(other_t, e->n0, e->n1, &oblk);
                cur_b = eb1;
                hit = true;
            }
            if (hit) {
                if (cur_b < seg->base_hi) b_tree_lns(base_t, cur_b, seg->base_hi, &oblk);
                b_tree_lns(base_t, seg->base_lo, seg->base_hi, &bblk);
                b_tree_lns(mover_t, seg->dst_lo, seg->dst_hi, &mraw);
                b_reind_lns(mraw.data, mraw.len, (int16_t)(-seg->delta_indent), &mblk);
                rename_rewrite_text(bblk.data ? bblk.data : "", bblk.len,
                                    rm, &brw, &brwl);
                rename_rewrite_text(oblk.data ? oblk.data : "", oblk.len,
                                    rm, &orw, &orwl);
                MergeResult st = { 0 };
                bool mok = is_ours
                    ? m_bytes_mono(brw, brwl, mblk.data, mblk.len,
                                       orw, orwl, &mgraw, &st)
                    : m_bytes_mono(brw, brwl, orw, orwl,
                                       mblk.data, mblk.len, &mgraw, &st);
                if (mok && st.conflicts == 0 && seg->dst_lo >= m_cur) {
                    b_reind_lns(mgraw.data, mgraw.len, seg->delta_indent, &mgind);
                    b_tree_lns(mover_t, m_cur, seg->dst_lo, &nmv);
                    b_add(&nmv, mgind.data, mgind.len);
                    m_cur = seg->dst_hi;
                    cb0[ccnt] = seg->base_lo;
                    cb1[ccnt] = seg->base_hi;
                    ccnt++;
                    did_any = true;
                }
            }
            free(orw); free(brw);
            free(mgind.data); free(mgraw.data);
            free(mblk.data); free(mraw.data);
            free(oblk.data); free(bblk.data);
        }
        for (uint32_t s = 0; s < scnt; s++) rename_map_free(&rms[s]);
        free(rms);

        if (ok && did_any) {
            b_tree_lns(mover_t, m_cur, mover_t->line_cnt, &nmv);
            /* rebuild noth w/ base lines for carried edits */
            uint32_t o_cur = 0;
            for (uint32_t ei = 0; ei < ecnt; ei++) {
                const VfEdit *e = &edits[ei];
                bool hit_c = false;
                for (uint32_t c = 0; c < ccnt; c++) {
                    bool in = (e->b0 == e->b1) ? (e->b0 > cb0[c] && e->b0 < cb1[c])
                                               : ovlp(e->b0, e->b1, cb0[c], cb1[c]);
                    if (in) { hit_c = true; break; }
                }
                if (hit_c) {
                    if (e->n0 > o_cur) b_tree_lns(other_t, o_cur, e->n0, &noth);
                    b_tree_lns(base_t, e->b0, e->b1, &noth);
                    o_cur = e->n1;
                }
            }
            b_tree_lns(other_t, o_cur, other_t->line_cnt, &noth);

            Buf cbuf = { 0 };
            MergeResult cst = { 0 };
            bool cmok = is_ours
                ? m_bytes_mono(base_t->src, base_t->src_len,
                                   nmv.data, nmv.len,
                                   noth.data, noth.len,
                                   &cbuf, &cst)
                : m_bytes_mono(base_t->src, base_t->src_len,
                                   noth.data, noth.len,
                                   nmv.data, nmv.len,
                                   &cbuf, &cst);
            if (cmok && cst.conflicts < io_stats->conflicts) {
                free(io_out->data);
                *io_out = cbuf;
                cbuf.data = NULL;
                cst.auto_merged_moves = io_stats->auto_merged_moves + ccnt;
                *io_stats = cst;
            }
            free(cbuf.data);
        }
        free(noth.data);
        free(nmv.data);
        free(segs);
        diff_result_free(&do_r);
        if (io_stats->conflicts == 0) break;
    }
    return true;
}

bool ast_merge3(const AstTree *base_t, const AstTree *ours_t,
                const AstTree *theirs_t, FILE *out, MergeResult *stats) {
    if (!base_t || !ours_t || !theirs_t || !out || !stats) {
        return false;
    }
    memset(stats, 0, sizeof(*stats));

    DiffResult d_ours = { 0 }, d_theirs = { 0 };
    MovePatch p_ours = { 0 }, p_theirs = { 0 };
    EditVec e_ours = { 0 }, e_theirs = { 0 };
    MoveInfo *moves = NULL;
    uint32_t mcnt = 0;
    uint8_t *detached = NULL;
    Buf obuf = { 0 };
    bool ok = false;

    if (!ast_diff(base_t, ours_t, &d_ours) || !ast_diff(base_t, theirs_t, &d_theirs)) {
        goto cleanup;
    }
    if (!patch_build(base_t, ours_t, &d_ours, &p_ours) ||
        !patch_build(base_t, theirs_t, &d_theirs, &p_theirs)) {
        goto cleanup;
    }
    if (!grab_edits(base_t, &p_ours, &e_ours) || !grab_edits(base_t, &p_theirs, &e_theirs)) {
        goto cleanup;
    }

    uint32_t mcap = p_ours.op_cnt + p_theirs.op_cnt;
    if (mcap > 0u) {
        moves = malloc((size_t)mcap * sizeof(*moves));
        if (!moves) goto cleanup;
        grab_moves(&p_ours, 0u, &moves, &mcnt);
        grab_moves(&p_theirs, 1u, &moves, &mcnt);
    }

    /* only run move merge if moves conflict or got edited inside */
    bool use_mv = false;
    for (uint32_t i = 0; i < mcnt && !use_mv; i++) {
        for (uint32_t j = i + 1u; j < mcnt; j++) {
            if (moves[i].side == moves[j].side) continue;
            const MoveInfo *a = &moves[i], *b = &moves[j];
            if (ovlp(a->o_start, a->o_end, b->o_start, b->o_end)) {
                bool same = (a->o_start == b->o_start && a->o_end == b->o_end &&
                             a->dst_pos == b->dst_pos && a->delta_indent == b->delta_indent);
                if (!same) {
                    use_mv = true;
                    break;
                }
            }
            if (a->dst_pos >= b->o_start && a->dst_pos < b->o_end &&
                b->dst_pos >= a->o_start && b->dst_pos < a->o_end) {
                use_mv = true;
                break;
            }
        }
    }
    for (uint32_t i = 0; i < mcnt && !use_mv; i++) {
        uint32_t m0 = moves[i].o_start, m1 = moves[i].o_end;
        bool dup = false;
        for (uint32_t j = 0; j < mcnt; j++) {
            if (moves[i].side == moves[j].side) continue;
            if (m0 == moves[j].o_start && m1 == moves[j].o_end &&
                moves[i].dst_pos == moves[j].dst_pos &&
                moves[i].delta_indent == moves[j].delta_indent) {
                dup = true;
                break;
            }
        }
        if (dup) continue;
        uint32_t nonblank = 0;
        for (uint32_t l = m0; l < m1 && l < base_t->line_cnt; l++) {
            if (base_t->lines[l].trim_len > 0) nonblank++;
        }
        if (nonblank < 4u) continue;
        const EditVec *other_e = (moves[i].side == 0u) ? &e_theirs : &e_ours;
        for (uint32_t k = 0; k < other_e->cnt; k++) {
            uint32_t e0 = other_e->data[k].b_start;
            uint32_t e1 = e0 + other_e->data[k].b_len;
            bool hit_src = (other_e->data[k].b_len == 0u)
                               ? (e0 > m0 && e0 < m1)
                               : ovlp(e0, e1, m0, m1);
            if (hit_src) {
                use_mv = true;
                break;
            }
        }
    }
    if (!use_mv) {
        // fprintf(stderr, "merge3: monotonic fallback (moves=%u)\n", move_cnt);
#if 0
        /* old path always lowered moves which scrambled unrelated inserts */
        goto do_move_merge;
#endif
        ok = m3_mono(base_t, ours_t, theirs_t, &obuf, stats);
        if (ok && stats->conflicts > 0) {
            try_rn_1f(base_t, ours_t, theirs_t, &obuf, stats);
        }
        ok = ok && (obuf.len == 0 || fwrite(obuf.data, 1, obuf.len, out) == obuf.len);
        goto cleanup;
    }

    /* dual moves, cycles, straddles, move vs del */
    for (uint32_t i = 0; i < mcnt; i++) {
        for (uint32_t j = i + 1u; j < mcnt; j++) {
            if (moves[i].side == moves[j].side) continue;
            MoveInfo *a = &moves[i];
            MoveInfo *b = &moves[j];

            if (ovlp(a->o_start, a->o_end, b->o_start, b->o_end)) {
                if (a->o_start == b->o_start && a->o_end == b->o_end &&
                    a->dst_pos == b->dst_pos && a->delta_indent == b->delta_indent) {
                    /* same move both sides keep one */
                    b->skip = 1u;
                } else {
                    a->conf = 1u;
                    b->conf = 1u;
                }
            }

            /* cycle x into y and y into x */
            if (a->dst_pos >= b->o_start && a->dst_pos < b->o_end &&
                b->dst_pos >= a->o_start && b->dst_pos < a->o_end) {
                a->conf = 1u;
                b->conf = 1u;
            }
        }
    }

    for (uint32_t i = 0; i < mcnt; i++) {
        if (moves[i].skip || moves[i].conf) continue;
        const EditVec *other_e = (moves[i].side == 0u) ? &e_theirs : &e_ours;
        const MovePatch *other_p = (moves[i].side == 0u) ? &p_theirs : &p_ours;
        if (chk_straddle(other_e, moves[i].o_start, moves[i].o_end) ||
            chk_maj_del(other_p, moves[i].o_start, moves[i].o_end)) {
            moves[i].conf = 1u;
        }
    }

    uint32_t n = base_t->line_cnt;
    detached = n ? calloc(n, 1) : NULL;
    if (n > 0 && !detached) goto cleanup;

    for (uint32_t i = 0; i < mcnt; i++) {
        if (moves[i].skip) continue;
        if (moves[i].o_end <= n) {
            memset(detached + moves[i].o_start, 1, (size_t)(moves[i].o_end - moves[i].o_start));
        }
    }

    /* merge unmoved lines, splice moves at dst_pos */
    uint32_t sg0 = 0;
    for (uint32_t pos = 0; pos <= n; pos++) {
        bool has_mv = false;
        for (uint32_t m = 0; m < mcnt; m++) {
            if (!moves[m].skip && moves[m].dst_pos == pos) {
                has_mv = true;
                break;
            }
        }
        if (!has_mv && pos < n) {
            continue;
        }

        /* merge base gap */
        if (pos > sg0 || (pos == 0u && n == 0u)) {
            uint8_t dummy = 0;
            if (!m_range(base_t, sg0, pos, &e_ours, &e_theirs,
                             0u, 0u, 0, detached, &obuf, stats, &dummy)) {
                goto cleanup;
            }
        }

        /* splice moves targeting pos */
        for (uint32_t m = 0; m < mcnt; m++) {
            if (moves[m].skip || moves[m].dst_pos != pos) continue;
            if (moves[m].conf) {
                if (!put_conf_mv(base_t, &moves[m], &e_ours, &e_theirs,
                                           &obuf, stats)) {
                    goto cleanup;
                }
            } else {
                uint8_t saw_other = 0;
                if (!m_range(base_t, moves[m].o_start, moves[m].o_end,
                                 &e_ours, &e_theirs,
                                 1u, moves[m].side, moves[m].delta_indent,
                                 NULL, &obuf, stats, &saw_other)) {
                    goto cleanup;
                }
                if (saw_other) {
                    stats->auto_merged_moves++;
                }
            }
        }

        sg0 = pos;
    }

    if (stats->conflicts > 0) {
        try_rn_1f(base_t, ours_t, theirs_t, &obuf, stats);
    }

    ok = (obuf.len == 0) || (fwrite(obuf.data, 1, obuf.len, out) == obuf.len);

cleanup:
    free(obuf.data);
    free(detached);
    free(moves);
    ev_free(&e_theirs);
    ev_free(&e_ours);
    patch_free(&p_theirs);
    patch_free(&p_ours);
    diff_result_free(&d_theirs);
    diff_result_free(&d_ours);
    return ok;
}
