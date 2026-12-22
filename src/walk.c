#define _POSIX_C_SOURCE 200809L

#include "walk.h"

#include "ast.h"
#include "diff.h"
#include "merge.h"
#include "util.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define MAX_CROSS_CANDS 64u
#define MIN_WALK_HITS   4u
#define MAX_WALK_HOPS   512u

#define is_sp(c) is_ws(c)
#define junk_ln(s, n) is_junk_line((s), (n))
#define git_exec(argv, ob, ol) spawn_cap_raw((argv), (ob), (ol), true)
#define skip_kw(s, n) is_code_kw((s), (n))

static bool cat_lines(const AstTree *t, uint32_t lo, uint32_t hi, sbuf_t *out) {
    if (lo >= hi || lo >= t->line_cnt) return true;
    if (hi > t->line_cnt) hi = t->line_cnt;
    uint32_t s = t->lines[lo].byte_off;
    uint32_t e = t->lines[hi - 1u].byte_off + t->lines[hi - 1u].byte_len;
    return sb_cat(out, t->src + s, (size_t)(e - s));
}

// shift non-blank lines by delta cols (tabs treated as 4 spaces)
static bool shift_ind(const char *src, size_t len, int32_t delta, sbuf_t *out) {
    if (!src || len == 0 || delta == 0) return sb_cat(out, src ? src : "", len);
    size_t i = 0;
    while (i < len) {
        size_t ls = i;
        while (i < len && src[i] != '\n') i++;
        size_t le = (i < len) ? i + 1u : i;
        size_t b = ls;
        int32_t cols = 0;
        while (b < le && (src[b] == ' ' || src[b] == '\t')) {
            cols += (src[b] == '\t') ? 4 : 1;
            b++;
        }
        bool blank = (b >= le || src[b] == '\n' || src[b] == '\r');
        if (blank) {
            if (!sb_cat(out, src + ls, le - ls)) return false;
        } else {
            int32_t tgt = cols + delta;
            if (tgt < 0) tgt = 0;
            for (int32_t k = 0; k < tgt; k++) {
                if (!sb_cat(out, " ", 1u)) return false;
            }
            if (!sb_cat(out, src + b, le - b)) return false;
        }
        i = le;
    }
    return true;
}

static int git_lines(char *const argv[], svec_t *out) {
    memset(out, 0, sizeof(*out));
    char *raw = NULL;
    size_t sz = 0;
    int rc = git_exec(argv, &raw, &sz);
    if (rc != 0) {
        free(raw);
        return rc;
    }
    size_t i = 0;
    while (i < sz) {
        size_t s = i;
        while (i < sz && raw[i] != '\n' && raw[i] != '\r') i++;
        if (i > s) {
            if (!sv_add(out, raw + s, i - s)) {
                free(raw);
                sv_free(out);
                return -1;
            }
        }
        while (i < sz && (raw[i] == '\n' || raw[i] == '\r')) i++;
    }
    free(raw);
    return 0;
}

static bool git_one(char *const argv[], char *out, size_t out_sz) {
    char *raw = NULL;
    size_t sz = 0;
    int rc = git_exec(argv, &raw, &sz);
    if (rc != 0 || !raw) {
        free(raw);
        return false;
    }
    while (sz > 0 && (raw[sz - 1u] == '\n' || raw[sz - 1u] == '\r')) sz--;
    if (sz == 0 || sz >= out_sz) {
        free(raw);
        return false;
    }
    memcpy(out, raw, sz);
    out[sz] = '\0';
    free(raw);
    return true;
}

static bool git_oid(const char *ref, char oid[64]) {
    char *argv[] = { "git", "rev-parse", "--verify", "--quiet", (char *)ref, NULL };
    return git_one(argv, oid, 64);
}

static bool git_par(const char *oid, char par[64]) {
    char tmp[80];
    snprintf(tmp, sizeof(tmp), "%s^", oid);
    return git_oid(tmp, par);
}

static bool git_mb(const char *a, const char *b, char mb[64]) {
    char *argv[] = { "git", "merge-base", (char *)a, (char *)b, NULL };
    return git_one(argv, mb, 64);
}

static void git_subj(const char *oid, char out[128]) {
    out[0] = '\0';
    char *argv[] = { "git", "show", "-s", "--format=%s", (char *)oid, NULL };
    char *raw = NULL;
    size_t sz = 0;
    if (git_exec(argv, &raw, &sz) == 0 && raw) {
        while (sz > 0 && (raw[sz - 1u] == '\n' || raw[sz - 1u] == '\r')) sz--;
        if (sz >= 128) sz = 127;
        memcpy(out, raw, sz);
        out[sz] = '\0';
    }
    free(raw);
}

static bool git_blob(const char *oid, const char *path, char **out, size_t *out_len) {
    char spec[600];
    int n = snprintf(spec, sizeof(spec), "%s:%s", oid, path);
    if (n < 0 || (size_t)n >= sizeof(spec)) return false;
    char *argv[] = { "git", "show", spec, NULL };
    int rc = git_exec(argv, out, out_len);
    if (rc != 0) {
        free(*out);
        *out = NULL;
        *out_len = 0;
        return false;
    }
    return true;
}

static const char *basename_p(const char *p) {
    const char *s = strrchr(p, '/');
    return s ? s + 1 : p;
}

static bool git_dirty(const char *old_oid, const char *new_oid, svec_t *out) {
    char *argv[] = {
        "git", "diff-tree", "--no-commit-id", "--name-only", "-r",
        (char *)old_oid, (char *)new_oid, NULL
    };
    return git_lines(argv, out) == 0;
}

// ask git -M first so big file moves keep the obvious target at slot 0
static bool git_ren_dst(const char *old_oid, const char *new_oid,
                        const char *src_path, char out[512]) {
    out[0] = '\0';
    char *argv[] = {
        "git", "diff-tree", "--no-commit-id", "--name-status", "-r", "-M",
        (char *)old_oid, (char *)new_oid, NULL
    };
    svec_t lns = { 0 };
    if (git_lines(argv, &lns) != 0) {
        sv_free(&lns);
        return false;
    }
    bool ok = false;
    for (uint32_t i = 0; i < lns.cnt; i++) {
        const char *l = lns.v[i];
        if (l[0] != 'R') continue;
        const char *t1 = strchr(l, '\t');
        if (!t1) continue;
        const char *op = t1 + 1;
        const char *t2 = strchr(op, '\t');
        if (!t2) continue;
        size_t ol = (size_t)(t2 - op);
        const char *np = t2 + 1;
        if (strlen(src_path) == ol && memcmp(src_path, op, ol) == 0) {
            snprintf(out, 512, "%s", np);
            ok = true;
            break;
        }
    }
    sv_free(&lns);
    return ok;
}

static bool git_has_w(const char *oid, const char *sym) {
    char *argv[] = { "git", "grep", "-q", "-w", "-F", "--", (char *)sym, (char *)oid, NULL };
    char *raw = NULL;
    size_t sz = 0;
    int rc = git_exec(argv, &raw, &sz);
    free(raw);
    return rc == 0;
}

// batch up to 32 literal word lookups per git grep so large hunks dont spawn tons of procs
static bool git_grep_batch(const char *oid, char *const *syms, uint32_t cnt, bool *found) {
    for (uint32_t i = 0; i < cnt; i++) found[i] = false;
    uint32_t off = 0;
    while (off < cnt) {
        uint32_t n = cnt - off;
        if (n > 32u) n = 32u;
        char *argv[16 + 64];
        int ac = 0;
        argv[ac++] = "git";
        argv[ac++] = "grep";
        argv[ac++] = "-o";
        argv[ac++] = "-h";
        argv[ac++] = "-w";
        argv[ac++] = "-F";
        for (uint32_t i = 0; i < n; i++) {
            argv[ac++] = "-e";
            argv[ac++] = syms[off + i];
        }
        argv[ac++] = (char *)oid;
        argv[ac++] = "--";
        argv[ac] = NULL;

        char *raw = NULL;
        size_t sz = 0;
        int rc = git_exec(argv, &raw, &sz);
        if (rc == 0 && raw) {
            size_t p = 0;
            while (p < sz) {
                size_t s = p;
                while (p < sz && raw[p] != '\n' && raw[p] != '\r') p++;
                size_t ml = p - s;
                if (ml > 0) {
                    for (uint32_t i = 0; i < n; i++) {
                        if (!found[off + i] &&
                            strlen(syms[off + i]) == ml &&
                            memcmp(syms[off + i], raw + s, ml) == 0) {
                            found[off + i] = true;
                            break;
                        }
                    }
                }
                while (p < sz && (raw[p] == '\n' || raw[p] == '\r')) p++;
            }
        }
        free(raw);
        if (rc != 0 && rc != 1) return false;
        off += n;
    }
    return true;
}

static bool git_born(const char *sym, const char *mb_oid, const char *onto_oid,
                     const char *par_oid, char out[64]) {
    out[0] = '\0';
    char rng[160];
    if (mb_oid && mb_oid[0] && strcmp(mb_oid, par_oid) != 0) {
        snprintf(rng, sizeof(rng), "%s..%s", mb_oid, par_oid);
        char *argv1[] = {
            "git", "log", "--first-parent", "-n", "1", "-S", (char *)sym,
            "--format=%H", rng, NULL
        };
        svec_t ls = { 0 };
        if (git_lines(argv1, &ls) == 0 && ls.cnt > 0) {
            snprintf(out, 64, "%s", ls.v[0]);
            sv_free(&ls);
            return true;
        }
        sv_free(&ls);
    }
    if (onto_oid && onto_oid[0] && strcmp(onto_oid, par_oid) != 0) {
        snprintf(rng, sizeof(rng), "%s..%s", onto_oid, par_oid);
        char *argv2[] = {
            "git", "log", "-n", "1", "-S", (char *)sym,
            "--format=%H", rng, NULL
        };
        svec_t ls = { 0 };
        if (git_lines(argv2, &ls) == 0 && ls.cnt > 0) {
            snprintf(out, 64, "%s", ls.v[0]);
            sv_free(&ls);
            return true;
        }
        sv_free(&ls);
    }
    return false;
}

static const char *ev_str(WalkEventKind k) {
    switch (k) {
    case WALK_START:      return "start";
    case WALK_KEEP:       return "keep";
    case WALK_MOVE:       return "move";
    case WALK_CROSS_FILE: return "cross-file";
    case WALK_RENAME:     return "rename";
    case WALK_REINDENT:   return "reindent";
    case WALK_SPLIT:      return "split";
    case WALK_BROKEN:     return "broken";
    }
    return "hop";
}

void walk_result_free(WalkResult *wr) {
    if (!wr) return;
    rename_map_free(&wr->composed_rm);
    free(wr->hops);
    memset(wr, 0, sizeof(*wr));
}

static bool add_hop(WalkResult *wr, const char *commit, const char *subj,
                    const char *path, uint32_t lo, uint32_t hi,
                    int16_t dind, uint32_t rcnt,
                    WalkEventKind kind, const char *detail) {
    if (wr->hop_cnt >= wr->hop_cap) {
        uint32_t ncap = wr->hop_cap ? wr->hop_cap << 1 : 16u;
        WalkHop *p = realloc(wr->hops, (size_t)ncap * sizeof(*p));
        if (!p) return false;
        wr->hops = p;
        wr->hop_cap = ncap;
    }
    WalkHop *h = &wr->hops[wr->hop_cnt++];
    memset(h, 0, sizeof(*h));
    snprintf(h->commit, sizeof(h->commit), "%s", commit ? commit : "");
    snprintf(h->subject, sizeof(h->subject), "%s", subj ? subj : "");
    snprintf(h->path, sizeof(h->path), "%s", path ? path : "");
    h->lo = lo;
    h->hi = hi;
    h->delta_indent = dind;
    h->rename_cnt = rcnt;
    h->kind = kind;
    snprintf(h->detail, sizeof(h->detail), "%s", detail ? detail : "");
    return true;
}

static bool rm_add(RenameMap *rm, const char *old_id, const char *new_id, uint32_t cnt) {
    if (rm->cnt >= rm->cap) {
        uint32_t ncap = rm->cap ? rm->cap << 1 : 8u;
        RenamePair *p = realloc(rm->items, (size_t)ncap * sizeof(*p));
        if (!p) return false;
        rm->items = p;
        rm->cap = ncap;
    }
    char *oc = strdup(old_id);
    char *nc = strdup(new_id);
    if (!oc || !nc) { free(oc); free(nc); return false; }
    rm->items[rm->cnt++] = (RenamePair){ oc, nc, cnt };
    return true;
}

// compose bijections: next = hop o cur
bool walk_compose_renames(RenameMap *cur, const RenameMap *hop) {
    if (!cur || !hop) return false;
    if (cur->ambiguous || hop->ambiguous) {
        cur->ambiguous = true;
        return true;
    }
    if (hop->cnt == 0) return true;

    bool *used = calloc(hop->cnt, sizeof(*used));
    if (!used) return false;
    RenameMap nxt = { 0 };
    bool ok = true;

    for (uint32_t i = 0; i < cur->cnt && ok; i++) {
        const char *o = cur->items[i].old_id;
        const char *n = cur->items[i].new_id;
        const char *m = NULL;
        uint32_t cnt = cur->items[i].count;
        for (uint32_t j = 0; j < hop->cnt; j++) {
            if (strcmp(hop->items[j].old_id, n) == 0) {
                m = hop->items[j].new_id;
                cnt += hop->items[j].count;
                used[j] = true;
                break;
            }
        }
        const char *fn = m ? m : n;
        if (strcmp(o, fn) != 0) {
            for (uint32_t k = 0; k < nxt.cnt; k++) {
                if (strcmp(nxt.items[k].old_id, o) == 0 ||
                    strcmp(nxt.items[k].new_id, fn) == 0) {
                    nxt.ambiguous = true;
                    break;
                }
            }
            if (!nxt.ambiguous) ok = rm_add(&nxt, o, fn, cnt);
        }
    }

    for (uint32_t j = 0; j < hop->cnt && ok && !nxt.ambiguous; j++) {
        if (used[j]) continue;
        const char *ho = hop->items[j].old_id;
        const char *hn = hop->items[j].new_id;
        if (strcmp(ho, hn) == 0) continue;
        for (uint32_t k = 0; k < nxt.cnt; k++) {
            if (strcmp(nxt.items[k].old_id, ho) == 0 ||
                strcmp(nxt.items[k].new_id, hn) == 0) {
                nxt.ambiguous = true;
                break;
            }
        }
        if (!nxt.ambiguous) ok = rm_add(&nxt, ho, hn, hop->items[j].count);
    }

    free(used);
    if (!ok) {
        rename_map_free(&nxt);
        return false;
    }
    if (nxt.ambiguous) {
        rename_map_free(&nxt);
        cur->ambiguous = true;
        return true;
    }
    rename_map_free(cur);
    *cur = nxt;
    return true;
}

static uint32_t real_cnt(const AstTree *t, uint32_t lo, uint32_t hi) {
    uint32_t c = 0;
    if (hi > t->line_cnt) hi = t->line_cnt;
    for (uint32_t i = lo; i < hi; i++) {
        if (!junk_ln(t->src + t->lines[i].byte_off, t->lines[i].byte_len)) c++;
    }
    return c;
}

// project [lo, hi) through a single KEEP or MOVE op and its inner edits
static void map_op(const DiffOp *op, const InnerEdit *inners,
                   uint32_t lo, uint32_t hi,
                   uint32_t *out_dlo, uint32_t *out_dhi,
                   uint32_t *out_m) {
    uint32_t o0 = (lo < op->old_start) ? op->old_start : lo;
    uint32_t o1 = (hi > op->old_start + op->old_len) ? (op->old_start + op->old_len) : hi;
    uint32_t co = op->old_start;
    uint32_t cn = op->new_start;
    bool got = false;
    uint32_t dlo = op->new_start, dhi = op->new_start;
    uint32_t m = 0;

    for (uint32_t e = 0; e <= op->inner_cnt; e++) {
        uint32_t se = (e < op->inner_cnt) ? (op->old_start + inners[op->inner_start + e].old_off)
                                          : (op->old_start + op->old_len);
        if (se > co) {
            uint32_t sl = se - co;
            uint32_t v0 = (o0 > co) ? o0 : co;
            uint32_t v1 = (o1 < se) ? o1 : se;
            if (v0 < v1) {
                uint32_t nl0 = cn + (v0 - co);
                uint32_t nl1 = cn + (v1 - co);
                if (!got) { dlo = nl0; got = true; }
                dhi = nl1;
                m += (v1 - v0);
            }
            co += sl;
            cn += sl;
        }
        if (e < op->inner_cnt) {
            const InnerEdit *ed = &inners[op->inner_start + e];
            uint32_t eo0 = op->old_start + ed->old_off;
            uint32_t eo1 = eo0 + ed->old_len;
            uint32_t en0 = op->new_start + ed->new_off;
            uint32_t en1 = en0 + ed->new_len;
            if (eo0 < o1 && eo1 > o0) {
                if (!got) { dlo = en0; got = true; }
                if (en1 > dhi) dhi = en1;
            } else if (eo0 == eo1 && eo0 > o0 && eo0 < o1) {
                if (!got) { dlo = en0; got = true; }
                if (en1 > dhi) dhi = en1;
            }
            co = eo1;
            cn = en1;
        }
    }
    *out_dlo = got ? dlo : op->new_start;
    *out_dhi = got ? dhi : op->new_start;
    *out_m = m;
}

static int16_t ind_diff(const AstTree *st, uint32_t slo, uint32_t shi,
                        const AstTree *dt, uint32_t dlo, uint32_t dhi) {
    uint32_t si = slo, di = dlo;
    while (si < shi && si < st->line_cnt &&
           junk_ln(st->src + st->lines[si].byte_off, st->lines[si].byte_len)) si++;
    while (di < dhi && di < dt->line_cnt &&
           junk_ln(dt->src + dt->lines[di].byte_off, dt->lines[di].byte_len)) di++;
    if (si < st->line_cnt && di < dt->line_cnt) {
        return (int16_t)((int32_t)dt->lines[di].indent - (int32_t)st->lines[si].indent);
    }
    return 0;
}

typedef struct {
    char          dst_path[512];
    uint32_t      dst_lo;
    uint32_t      dst_hi;
    uint32_t      trim_lo;
    uint32_t      trim_hi;
    int16_t       dind;
    WalkEventKind kind;
    RenameMap     rm;
    bool          matched;
    bool          ambig;
    char          reason[128];
} hop_res;

static bool pick_seg(const RenameSeg *segs, uint32_t nsegs,
                     uint32_t *out_idx, bool *out_ambig) {
    *out_ambig = false;
    if (nsegs == 0) return false;
    uint32_t best = 0;
    uint32_t bh = segs[0].matched;
    uint32_t sh = 0;
    for (uint32_t i = 1; i < nsegs; i++) {
        if (segs[i].matched > bh) {
            if (segs[i].dst_file != segs[best].dst_file ||
                segs[i].dst_lo != segs[best].dst_lo) {
                sh = bh;
            }
            best = i;
            bh = segs[i].matched;
        } else if ((segs[i].dst_file != segs[best].dst_file ||
                    segs[i].dst_lo != segs[best].dst_lo) &&
                   segs[i].matched > sh) {
            sh = segs[i].matched;
        }
    }
    if (bh < MIN_WALK_HITS) return false;
    if (sh >= MIN_WALK_HITS && bh < sh + 2u) {
        *out_ambig = true;
        return false;
    }
    *out_idx = best;
    return true;
}

static bool do_hop(const char *src_oid, const char *dst_oid,
                   const char *src_path, uint32_t lo, uint32_t hi,
                   hop_res *ho) {
    memset(ho, 0, sizeof(*ho));
    snprintf(ho->dst_path, sizeof(ho->dst_path), "%s", src_path);
    ho->dst_lo = lo;
    ho->dst_hi = hi;

    char *sbuf = NULL;
    size_t slen = 0;
    if (!git_blob(src_oid, src_path, &sbuf, &slen)) {
        snprintf(ho->reason, sizeof(ho->reason), "cannot read %s at %.8s", src_path, src_oid);
        return true;
    }
    if (is_bin(sbuf, slen)) {
        free(sbuf);
        snprintf(ho->reason, sizeof(ho->reason), "binary file %s", src_path);
        return true;
    }

    char *dbuf = NULL;
    size_t dlen = 0;
    bool dexists = git_blob(dst_oid, src_path, &dbuf, &dlen);
    if (dexists && !is_bin(dbuf, dlen) &&
        dlen == slen && (slen == 0 || memcmp(sbuf, dbuf, slen) == 0)) {
        free(dbuf);
        free(sbuf);
        ho->matched = true;
        ho->kind = WALK_KEEP;
        return true;
    }

    ParseMode mode = ast_detect_mode(src_path);
    AstTree st = { 0 };
    if (!ast_parse(&st, sbuf, slen, mode)) {
        free(dbuf);
        free(sbuf);
        return false;
    }
    if (hi > st.line_cnt) hi = st.line_cnt;
    uint32_t need = real_cnt(&st, lo, hi);

    // try same file first, way cheaper than pulling other blobs
    if (dexists && !is_bin(dbuf, dlen)) {
        AstTree dt = { 0 };
        DiffResult dr = { 0 };
        if (ast_parse(&dt, dbuf, dlen, mode) && ast_diff(&st, &dt, &dr)) {
            uint32_t bop = UINT32_MAX;
            uint32_t bm = 0, bdlo = 0, bdhi = 0;
            uint32_t bolo = 0, bohi = 0;
            for (uint32_t i = 0; i < dr.op_cnt; i++) {
                const DiffOp *op = &dr.ops[i];
                if (op->kind != DIFF_KEEP && op->kind != DIFF_MOVE) continue;
                if (op->old_start >= hi || op->old_start + op->old_len <= lo) continue;
                uint32_t o0 = (lo > op->old_start) ? lo : op->old_start;
                uint32_t o1 = (hi < op->old_start + op->old_len) ? hi : (op->old_start + op->old_len);
                uint32_t dlo = 0, dhi = 0, m = 0;
                map_op(op, dr.inners, lo, hi, &dlo, &dhi, &m);
                if (m > bm) {
                    bm = m;
                    bop = i;
                    bdlo = dlo;
                    bdhi = dhi;
                    bolo = o0;
                    bohi = o1;
                }
            }
            uint32_t msub = (bop != UINT32_MAX) ? real_cnt(&st, bolo, bohi) : 0;
            if (bop != UINT32_MAX && msub > 0 && bm * 2u >= need) {
                const DiffOp *op = &dr.ops[bop];
                ho->dst_lo = bdlo;
                ho->dst_hi = bdhi;
                ho->trim_lo = bolo - lo;
                ho->trim_hi = hi - bohi;
                ho->dind = ind_diff(&st, bolo, bohi, &dt, bdlo, bdhi);
                ho->matched = true;
                if (op->kind == DIFF_MOVE) ho->kind = WALK_MOVE;
                else if (ho->dind != 0) ho->kind = WALK_REINDENT;
                else ho->kind = WALK_KEEP;

                // check if inner edits are just renames
                rename_extract_map(&st, bolo, bohi, &dt, bdlo, bdhi, &ho->rm);
                if (ho->rm.ambiguous) {
                    ho->matched = false;
                    ho->ambig = true;
                    snprintf(ho->reason, sizeof(ho->reason), "ambiguous rename in %s", src_path);
                } else if (ho->rm.cnt > 0 && ho->kind == WALK_KEEP) {
                    ho->kind = WALK_RENAME;
                }
            } else {
                // fallback to alpha-hash in same file (heavy rename/reformat)
                RenameSeg *segs = NULL;
                uint32_t nsegs = 0;
                if (rename_find_blocks(&st, lo, hi, &dt, 1u, UINT32_MAX, &segs, &nsegs)) {
                    uint32_t pick = 0;
                    bool amb = false;
                    if (pick_seg(segs, nsegs, &pick, &amb)) {
                        const RenameSeg *sg = &segs[pick];
                        if (rename_extract_map(&st, sg->base_lo, sg->base_hi,
                                               &dt, sg->dst_lo, sg->dst_hi, &ho->rm) &&
                            !ho->rm.ambiguous) {
                            ho->dst_lo = sg->dst_lo;
                            ho->dst_hi = sg->dst_hi;
                            ho->trim_lo = sg->base_lo - lo;
                            ho->trim_hi = hi - sg->base_hi;
                            ho->dind = sg->delta_indent;
                            ho->matched = true;
                            if (nsegs > 1u) ho->kind = WALK_SPLIT;
                            else if (ho->rm.cnt > 0) ho->kind = WALK_RENAME;
                            else if (sg->delta_indent != 0) ho->kind = WALK_REINDENT;
                            else ho->kind = WALK_MOVE;
                        } else if (ho->rm.ambiguous) {
                            ho->ambig = true;
                            snprintf(ho->reason, sizeof(ho->reason), "ambiguous rename in %s", src_path);
                        }
                    } else if (amb) {
                        ho->ambig = true;
                        snprintf(ho->reason, sizeof(ho->reason), "ambiguous split match in %s", src_path);
                    }
                    free(segs);
                }
            }
        }
        diff_result_free(&dr);
        ast_free(&dt);
    }
    free(dbuf);

    // didnt stick in same file, scan other files touched by this commit
    if (!ho->matched && !ho->ambig) {
        svec_t chg = { 0 };
        if (git_dirty(src_oid, dst_oid, &chg) && chg.cnt > 0) {
            // order: -M rename target, same basename, same mode, everything else
            svec_t cands = { 0 };
            char ren[512];
            if (git_ren_dst(src_oid, dst_oid, src_path, ren) &&
                strcmp(ren, src_path) != 0 && !sv_has(&cands, ren)) {
                sv_add(&cands, ren, strlen(ren));
            }
            const char *sbase = basename_p(src_path);
            for (int pass = 0; pass < 3 && cands.cnt < MAX_CROSS_CANDS; pass++) {
                for (uint32_t i = 0; i < chg.cnt && cands.cnt < MAX_CROSS_CANDS; i++) {
                    const char *cp = chg.v[i];
                    if (strcmp(cp, src_path) == 0 || sv_has(&cands, cp)) continue;
                    bool sb = (strcmp(basename_p(cp), sbase) == 0);
                    bool sm = (ast_detect_mode(cp) == mode);
                    if ((pass == 0 && sb) ||
                        (pass == 1 && !sb && sm) ||
                        (pass == 2 && !sb && !sm)) {
                        sv_add(&cands, cp, strlen(cp));
                    }
                }
            }
            if (cands.cnt > 0) {
                char **cbufs = calloc(cands.cnt, sizeof(*cbufs));
                AstTree *ct = calloc(cands.cnt, sizeof(*ct));
                char **cn = calloc(cands.cnt, sizeof(*cn));
                uint32_t nc = 0;
                if (cbufs && ct && cn) {
                    for (uint32_t i = 0; i < cands.cnt; i++) {
                        char *b = NULL;
                        size_t bl = 0;
                        if (!git_blob(dst_oid, cands.v[i], &b, &bl)) continue;
                        if (is_bin(b, bl)) { free(b); continue; }
                        if (!ast_parse(&ct[nc], b, bl, ast_detect_mode(cands.v[i]))) {
                            free(b);
                            continue;
                        }
                        cbufs[nc] = b;
                        cn[nc] = cands.v[i];
                        nc++;
                    }
                    if (nc > 0) {
                        RenameSeg *segs = NULL;
                        uint32_t nsegs = 0;
                        if (rename_find_blocks(&st, lo, hi, ct, nc,
                                               UINT32_MAX, &segs, &nsegs)) {
                            uint32_t pick = 0;
                            bool amb = false;
                            if (pick_seg(segs, nsegs, &pick, &amb)) {
                                const RenameSeg *sg = &segs[pick];
                                rename_map_free(&ho->rm);
                                if (rename_extract_map(&st, sg->base_lo, sg->base_hi,
                                                       &ct[sg->dst_file], sg->dst_lo, sg->dst_hi,
                                                       &ho->rm) && !ho->rm.ambiguous) {
                                    snprintf(ho->dst_path, sizeof(ho->dst_path), "%s", cn[sg->dst_file]);
                                    ho->dst_lo = sg->dst_lo;
                                    ho->dst_hi = sg->dst_hi;
                                    ho->trim_lo = sg->base_lo - lo;
                                    ho->trim_hi = hi - sg->base_hi;
                                    ho->dind = sg->delta_indent;
                                    ho->matched = true;
                                    ho->kind = (nsegs > 1u) ? WALK_SPLIT : WALK_CROSS_FILE;
                                } else if (ho->rm.ambiguous) {
                                    ho->ambig = true;
                                    snprintf(ho->reason, sizeof(ho->reason),
                                             "ambiguous rename moving %s -> %s",
                                             src_path, cn[sg->dst_file]);
                                }
                            } else if (amb) {
                                ho->ambig = true;
                                snprintf(ho->reason, sizeof(ho->reason),
                                         "ambiguous cross-file match for %s", src_path);
                            }
                            free(segs);
                        }
                    }
                }
                for (uint32_t i = 0; i < nc; i++) {
                    ast_free(&ct[i]);
                    free(cbufs[i]);
                }
                free(cn);
                free(ct);
                free(cbufs);
            }
            sv_free(&cands);
        }
        sv_free(&chg);
    }

    if (!ho->matched && !ho->reason[0]) {
        snprintf(ho->reason, sizeof(ho->reason),
                 dexists ? "block rewritten or deleted in %s" : "file removed: %s",
                 src_path);
    }

    ast_free(&st);
    free(sbuf);
    return true;
}

static bool walk_leg(WalkResult *wr, bool back,
                     char cur_oid[64], const char *lim_oid,
                     char cur_path[512], uint32_t *io_lo, uint32_t *io_hi,
                     uint32_t *io_hops) {
    while (*io_hops < MAX_WALK_HOPS) {
        if (lim_oid && lim_oid[0] && strcmp(cur_oid, lim_oid) == 0) break;

        char rng[160];
        svec_t commits = { 0 };
        if (back) {
            if (lim_oid && lim_oid[0]) {
                snprintf(rng, sizeof(rng), "%s..%s", lim_oid, cur_oid);
                char *argv[] = { "git", "rev-list", "--first-parent", rng, "--", cur_path, NULL };
                if (git_lines(argv, &commits) != 0) {
                    sv_free(&commits);
                    return false;
                }
            } else {
                char *argv[] = { "git", "rev-list", "--first-parent", cur_oid, "--", cur_path, NULL };
                if (git_lines(argv, &commits) != 0) {
                    sv_free(&commits);
                    return false;
                }
            }
        } else {
            snprintf(rng, sizeof(rng), "%s..%s", cur_oid, lim_oid);
            char *argv[] = { "git", "rev-list", "--first-parent", "--reverse", rng, "--", cur_path, NULL };
            if (git_lines(argv, &commits) != 0) {
                sv_free(&commits);
                return false;
            }
        }

        if (commits.cnt == 0) {
            sv_free(&commits);
            break;
        }

        bool moved = false;
        for (uint32_t i = 0; i < commits.cnt && *io_hops < MAX_WALK_HOPS; i++) {
            const char *c = commits.v[i];
            char soid[64], doid[64];
            if (back) {
                snprintf(soid, sizeof(soid), "%s", c);
                if (!git_par(c, doid)) {
                    // root commit
                    sv_free(&commits);
                    return true;
                }
            } else {
                if (!git_par(c, soid)) {
                    sv_free(&commits);
                    return true;
                }
                snprintf(doid, sizeof(doid), "%s", c);
            }

            hop_res ho = { 0 };
            if (!do_hop(soid, doid, cur_path, *io_lo, *io_hi, &ho)) {
                rename_map_free(&ho.rm);
                sv_free(&commits);
                return false;
            }
            (*io_hops)++;

            char subj[128];
            git_subj(c, subj);

            if (!ho.matched || ho.ambig) {
                wr->broken = true;
                snprintf(wr->broken_commit, sizeof(wr->broken_commit), "%s", c);
                snprintf(wr->broken_reason, sizeof(wr->broken_reason), "%s",
                         ho.reason[0] ? ho.reason : "lineage lost");
                add_hop(wr, c, subj, cur_path, *io_lo, *io_hi, 0, 0, WALK_BROKEN, wr->broken_reason);
                rename_map_free(&ho.rm);
                sv_free(&commits);
                return true;
            }

            if (!walk_compose_renames(&wr->composed_rm, &ho.rm) || wr->composed_rm.ambiguous) {
                wr->broken = true;
                snprintf(wr->broken_commit, sizeof(wr->broken_commit), "%s", c);
                snprintf(wr->broken_reason, sizeof(wr->broken_reason), "conflicting composed rename");
                add_hop(wr, c, subj, cur_path, *io_lo, *io_hi, 0, 0, WALK_BROKEN, wr->broken_reason);
                rename_map_free(&ho.rm);
                sv_free(&commits);
                return true;
            }

            bool xfile = (strcmp(ho.dst_path, cur_path) != 0);
            wr->total_indent += ho.dind;
            wr->src_trim_lo += ho.trim_lo;
            wr->src_trim_hi += ho.trim_hi;
            *io_lo = ho.dst_lo;
            *io_hi = ho.dst_hi;

            char det[128] = "";
            if (xfile) {
                snprintf(det, sizeof(det), "%s -> %s", cur_path, ho.dst_path);
                snprintf(cur_path, 512, "%s", ho.dst_path);
            }
            snprintf(cur_oid, 64, "%s", doid);

            add_hop(wr, c, subj, cur_path, *io_lo, *io_hi,
                    ho.dind, ho.rm.cnt, ho.kind, det);
            rename_map_free(&ho.rm);

            if (xfile) {
                moved = true;
                break;
            }
        }

        sv_free(&commits);
        if (!moved) {
            if (lim_oid && lim_oid[0]) snprintf(cur_oid, 64, "%s", lim_oid);
            break;
        }
    }
    return true;
}

bool walk_trace_block(const char *start_ref, const char *end_ref,
                      const char *path, uint32_t lo, uint32_t hi,
                      WalkResult *out) {
    memset(out, 0, sizeof(*out));
    if (!start_ref || !path || lo >= hi) return false;

    char soid[64] = "", eoid[64] = "", mb[64] = "";
    if (!git_oid(start_ref, soid)) {
        fprintf(stderr, "mvdiff: cannot resolve ref '%s'\n", start_ref);
        return false;
    }
    bool have_end = (end_ref && end_ref[0]);
    if (have_end) {
        if (!git_oid(end_ref, eoid)) {
            fprintf(stderr, "mvdiff: cannot resolve ref '%s'\n", end_ref);
            return false;
        }
        if (!git_mb(soid, eoid, mb)) {
            fprintf(stderr, "mvdiff: no merge-base between '%s' and '%s'\n", start_ref, end_ref);
            return false;
        }
    }

    char cur_oid[64];
    char cur_path[512];
    snprintf(cur_oid, sizeof(cur_oid), "%s", soid);
    snprintf(cur_path, sizeof(cur_path), "%s", path);
    uint32_t clo = lo, chi = hi, hops = 0;

    char ssubj[128];
    git_subj(soid, ssubj);
    add_hop(out, soid, ssubj, cur_path, clo, chi, 0, 0, WALK_START, "");

    if (have_end) {
        if (strcmp(soid, mb) != 0) {
            if (!walk_leg(out, true, cur_oid, mb, cur_path, &clo, &chi, &hops)) {
                walk_result_free(out);
                return false;
            }
        }
        if (!out->broken && strcmp(mb, eoid) != 0) {
            snprintf(cur_oid, sizeof(cur_oid), "%s", mb);
            if (!walk_leg(out, false, cur_oid, eoid, cur_path, &clo, &chi, &hops)) {
                walk_result_free(out);
                return false;
            }
        }
    } else {
        if (!walk_leg(out, true, cur_oid, NULL, cur_path, &clo, &chi, &hops)) {
            walk_result_free(out);
            return false;
        }
    }

    snprintf(out->dst_path, sizeof(out->dst_path), "%s", cur_path);
    out->dst_lo = clo;
    out->dst_hi = chi;
    out->ok = !out->broken;
    return true;
}

static bool parse_spec(const char *spec, char path[512], uint32_t *out_lo, uint32_t *out_hi) {
    const char *col = strrchr(spec, ':');
    if (!col || col == spec) return false;
    size_t pl = (size_t)(col - spec);
    if (pl >= 512) return false;
    char *ep = NULL;
    unsigned long a = strtoul(col + 1, &ep, 10);
    if (!ep || *ep != '-' || a == 0) return false;
    unsigned long b = strtoul(ep + 1, &ep, 10);
    if (!ep || *ep != '\0' || b < a) return false;
    memcpy(path, spec, pl);
    path[pl] = '\0';
    *out_lo = (uint32_t)(a - 1ul);
    *out_hi = (uint32_t)b;
    return true;
}

static void dump_hops(FILE *out, const WalkResult *wr, bool col) {
    for (uint32_t i = 0; i < wr->hop_cnt; i++) {
        const WalkHop *h = &wr->hops[i];
        if (col) fprintf(out, "\x1b[33m%.8s\x1b[0m", h->commit);
        else fprintf(out, "%.8s", h->commit);
        fprintf(out, "  %-10s  %s:%u-%u",
                ev_str(h->kind), h->path, h->lo + 1u, h->hi);
        if (h->delta_indent != 0) fprintf(out, "  %+d indent", (int)h->delta_indent);
        if (h->rename_cnt > 0) fprintf(out, "  %u rename%s", h->rename_cnt, h->rename_cnt == 1 ? "" : "s");
        if (h->detail[0]) fprintf(out, "  [%s]", h->detail);
        if (h->subject[0]) fprintf(out, "  %s", h->subject);
        fputc('\n', out);
    }
}

int cmd_trace(int argc, char **argv) {
    const char *spec = NULL, *range = NULL;
    bool no_pager = false;
    ColorMode cm = COLOR_AUTO;

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            printf("usage: mvdiff trace <file>:<start>-<end> [<from-ref>..<to-ref>] [--color[=auto|always|never] | --no-color] [--no-pager]\n");
            return 0;
        } else if (strcmp(argv[i], "--no-pager") == 0 || strcmp(argv[i], "-P") == 0) {
            no_pager = true;
        } else if (parse_color_arg(argv[i], &cm)) {
            continue;
        } else if (!spec) {
            spec = argv[i];
        } else if (!range) {
            range = argv[i];
        } else {
            fprintf(stderr, "usage: mvdiff trace <file>:<start>-<end> [<from-ref>..<to-ref>] [--color[=auto|always|never] | --no-color] [--no-pager]\n");
            return 2;
        }
    }
    if (!spec) {
        fprintf(stderr, "usage: mvdiff trace <file>:<start>-<end> [<from-ref>..<to-ref>] [--color[=auto|always|never] | --no-color] [--no-pager]\n");
        return 2;
    }

    char path[512];
    uint32_t lo = 0, hi = 0;
    if (!parse_spec(spec, path, &lo, &hi)) {
        fprintf(stderr, "fatal: invalid range '%s' (expected path:start-end)\n", spec);
        return 2;
    }

    char from_ref[128] = "HEAD";
    char to_ref[128] = "";
    if (range) {
        const char *dots = strstr(range, "..");
        if (!dots || dots == range || dots[2] == '\0') {
            fprintf(stderr, "fatal: invalid revision range '%s' (expected from..to)\n", range);
            return 2;
        }
        size_t fl = (size_t)(dots - range);
        if (fl >= sizeof(from_ref) || strlen(dots + 2) >= sizeof(to_ref)) return 2;
        memcpy(from_ref, range, fl);
        from_ref[fl] = '\0';
        snprintf(to_ref, sizeof(to_ref), "%s", dots + 2);
    }

    WalkResult wr = { 0 };
    if (!walk_trace_block(from_ref, to_ref[0] ? to_ref : NULL, path, lo, hi, &wr)) {
        return 2;
    }
    bool tty = isatty(STDOUT_FILENO) != 0;
    bool col = want_color(cm, tty);
    pager_t pg;
    pager_open(&pg, no_pager);
    dump_hops(pg.fp, &wr, col);
    pager_close(&pg);

    int rc = wr.broken ? 1 : 0;
    if (wr.broken) {
        fprintf(stderr, "error: could not follow code past %.8s: %s\n",
                wr.broken_commit, wr.broken_reason);
    }
    walk_result_free(&wr);
    return rc;
}

typedef struct {
    uint32_t b0, b1;
    uint32_t n0, n1;
} bped_t;

typedef struct {
    char     dst_path[512];
    uint32_t dst_lo;
    uint32_t dst_hi;
    char    *text;
    size_t   len;
} splice_t;

static int cmp_sp(const void *a, const void *b) {
    const splice_t *sa = a, *sb = b;
    int c = strcmp(sa->dst_path, sb->dst_path);
    if (c != 0) return c;
    if (sa->dst_lo > sb->dst_lo) return -1;
    if (sa->dst_lo < sb->dst_lo) return 1;
    return 0;
}

static bool push_ed(bped_t **arr, uint32_t *cnt, uint32_t *cap, bped_t e) {
    if (*cnt >= *cap) {
        uint32_t nc = *cap ? *cap << 1 : 32u;
        bped_t *p = realloc(*arr, (size_t)nc * sizeof(*p));
        if (!p) return false;
        *arr = p;
        *cap = nc;
    }
    (*arr)[(*cnt)++] = e;
    return true;
}

// parse exact sequential hunks from git diff -U0 (avoids ast_diff ordering quirks)
static bool grab_u0_edits(const char *poid, const char *foid, const char *path,
                          bped_t **out, uint32_t *out_cnt, uint32_t *out_cap) {
    *out = NULL;
    *out_cnt = 0;
    *out_cap = 0;
    char *argv[] = {
        "git", "diff", "--unified=0", "--no-color", "--no-ext-diff",
        (char *)poid, (char *)foid, "--", (char *)path, NULL
    };
    svec_t lns = { 0 };
    if (git_lines(argv, &lns) != 0) {
        sv_free(&lns);
        return false;
    }
    bool ok = true;
    for (uint32_t i = 0; i < lns.cnt && ok; i++) {
        const char *l = lns.v[i];
        if (strncmp(l, "@@ -", 4) != 0) continue;
        char *ep = NULL;
        unsigned long os = strtoul(l + 4, &ep, 10);
        unsigned long on = 1ul;
        if (ep && *ep == ',') on = strtoul(ep + 1, &ep, 10);
        if (!ep || strncmp(ep, " +", 2) != 0) continue;
        unsigned long ns = strtoul(ep + 2, &ep, 10);
        unsigned long nn = 1ul;
        if (ep && *ep == ',') nn = strtoul(ep + 1, &ep, 10);
        if (!ep) continue;

        uint32_t b0 = (on == 0ul) ? (uint32_t)os : (os > 0ul ? (uint32_t)(os - 1ul) : 0u);
        uint32_t b1 = b0 + (uint32_t)on;
        uint32_t n0 = (nn == 0ul) ? (uint32_t)ns : (ns > 0ul ? (uint32_t)(ns - 1ul) : 0u);
        uint32_t n1 = n0 + (uint32_t)nn;
        ok = push_ed(out, out_cnt, out_cap, (bped_t){ b0, b1, n0, n1 });
    }
    sv_free(&lns);
    return ok;
}

static bool mk_fixblk(const AstTree *bt, const AstTree *ft,
                      const bped_t *eds, uint32_t ned,
                      uint32_t lo, uint32_t hi, sbuf_t *out) {
    uint32_t cur = lo;
    for (uint32_t i = 0; i < ned; i++) {
        const bped_t *e = &eds[i];
        bool in = (e->b0 == e->b1) ? (e->b0 >= lo && e->b0 <= hi)
                                    : (e->b0 < hi && e->b1 > lo);
        if (!in) continue;
        uint32_t eb0 = (e->b0 < lo) ? lo : e->b0;
        uint32_t eb1 = (e->b1 > hi) ? hi : e->b1;
        if (eb0 > cur && !cat_lines(bt, cur, eb0, out)) return false;
        if (!cat_lines(ft, e->n0, e->n1, out)) return false;
        cur = eb1;
    }
    if (cur < hi && !cat_lines(bt, cur, hi, out)) return false;
    return true;
}

static void grow_ctx(const AstTree *bt, uint32_t b0, uint32_t b1,
                     uint32_t *out_lo, uint32_t *out_hi) {
    uint32_t lo = (b0 > 6u) ? (b0 - 6u) : 0u;
    uint32_t hi = (b1 + 6u <= bt->line_cnt) ? (b1 + 6u) : bt->line_cnt;
    // snap to enclosing block if its not huge
    uint32_t bspan = UINT32_MAX;
    for (uint32_t i = 1; i < bt->node_cnt; i++) {
        const AstNode *nd = &bt->nodes[i];
        if (nd->kind != NODE_BLOCK || nd->parent == NODE_NONE) continue;
        if (nd->u.block.open_line == LINE_NONE || nd->u.block.close_line == LINE_NONE) continue;
        uint32_t nl = nd->u.block.open_line;
        uint32_t nh = nd->u.block.close_line + 1u;
        if (nl <= b0 && b1 <= nh) {
            uint32_t sp = nh - nl;
            if (sp >= 8u && sp <= 80u && sp < bspan) {
                bspan = sp;
                lo = nl;
                hi = nh;
            }
        }
    }
    *out_lo = lo;
    *out_hi = hi;
}

static bool write_tmp_blob(char path[64], const char *buf, size_t len) {
    strcpy(path, "/tmp/mvdiff_m3_XXXXXX");
    int fd = mkstemp(path);
    if (fd < 0) { path[0] = '\0'; return false; }
    size_t off = 0;
    bool ok = true;
    while (off < len) {
        ssize_t nw = write(fd, buf + off, len - off);
        if (nw < 0) {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        off += (size_t)nw;
    }
    if (close(fd) != 0) ok = false;
    if (!ok) { unlink(path); path[0] = '\0'; }
    return ok;
}

// strict monotonic 3-way merge on an already-aligned hunk window (no intra-hunk line moves)
static bool m3_tmp(const char *bd, size_t bl,
                   const char *od, size_t ol,
                   const char *td, size_t tl,
                   sbuf_t *out, MergeResult *st) {
    memset(st, 0, sizeof(*st));
    char pb[64] = "", po[64] = "", pt[64] = "";
    if (!write_tmp_blob(pb, bd ? bd : "", bl) ||
        !write_tmp_blob(po, od ? od : "", ol) ||
        !write_tmp_blob(pt, td ? td : "", tl)) {
        if (pt[0]) unlink(pt);
        if (po[0]) unlink(po);
        if (pb[0]) unlink(pb);
        return false;
    }
    char *argv[] = { "git", "merge-file", "-p", "-q", po, pb, pt, NULL };
    char *raw = NULL;
    size_t sz = 0;
    int rc = git_exec(argv, &raw, &sz);
    unlink(pt);
    unlink(po);
    unlink(pb);

    bool ok = (rc >= 0 && rc <= 127);
    if (ok) {
        st->conflicts = (uint32_t)rc;
        if (sz > 0) ok = sb_cat(out, raw, sz);
    }
    free(raw);
    return ok;
}

static bool ids0(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

static bool idc0(char c) {
    return ids0(c) || (c >= '0' && c <= '9');
}

static bool grab_ids(const char *src, size_t len, ParseMode mode, svec_t *out) {
    memset(out, 0, sizeof(*out));
    size_t i = 0;
    bool lc = false, bc = false, esc = false, rraw = false;
    char q = 0;
    uint16_t nh = 0;

    while (i < len) {
        char c = src[i];
        char nx = (i + 1 < len) ? src[i + 1] : '\0';
        if (lc) { if (c == '\n') lc = false; i++; continue; }
        if (bc) { if (c == '*' && nx == '/') { bc = false; i += 2; } else i++; continue; }
        if (rraw) {
            if (c == '"') {
                uint16_t h = 0;
                while (h < nh && i + 1 + h < len && src[i + 1 + h] == '#') h++;
                if (h == nh) { i += (size_t)nh + 1u; rraw = false; nh = 0; continue; }
            }
            i++;
            continue;
        }
        if (q) {
            if (esc) esc = false;
            else if (q != '`' && c == '\\') esc = true;
            else if (c == q) q = 0;
            i++;
            continue;
        }
        if (c == '/' && nx == '/') { lc = true; i += 2; continue; }
        if (c == '/' && nx == '*') { bc = true; i += 2; continue; }
        if (c == '#' && mode == PARSE_INDENT) { lc = true; i++; continue; }
        if (c == 'r' && (i == 0 || !idc0(src[i - 1]))) {
            size_t j = i + 1;
            uint16_t h = 0;
            while (j < len && src[j] == '#' && h < 256) { j++; h++; }
            if (j < len && src[j] == '"') { i = j + 1; rraw = true; nh = h; continue; }
        }
        if (c == '"' || c == '\'' || c == '`') { q = c; esc = false; i++; continue; }
        if (ids0(c)) {
            size_t j = i + 1;
            while (j < len && idc0(src[j])) j++;
            size_t tl = j - i;
            if (tl >= 3 && !skip_kw(src + i, tl)) {
                char tmp[256];
                if (tl < sizeof(tmp)) {
                    memcpy(tmp, src + i, tl);
                    tmp[tl] = '\0';
                    if (!sv_has(out, tmp) && !sv_add(out, tmp, tl)) {
                        sv_free(out);
                        return false;
                    }
                }
            }
            i = j;
            continue;
        }
        i++;
    }
    return true;
}

static bool has_word(const char *s, size_t n, const char *w) {
    size_t wl = strlen(w);
    if (wl == 0 || n < wl) return false;
    for (size_t i = 0; i + wl <= n; i++) {
        if (memcmp(s + i, w, wl) == 0) {
            bool l = (i == 0 || !idc0(s[i - 1]));
            bool r = (i + wl == n || !idc0(s[i + wl]));
            if (l && r) return true;
        }
    }
    return false;
}

// see if sym was renamed in birth_oid from something onto already has
static bool find_var(const char *birth_oid, const char *onto_oid,
                     const char *sym, char out_old[256]) {
    out_old[0] = '\0';
    char bp[64];
    if (!git_par(birth_oid, bp)) return false;

    svec_t bf = { 0 };
    if (!git_dirty(bp, birth_oid, &bf)) return false;
    uint32_t lim = bf.cnt < 16u ? bf.cnt : 16u;
    bool ok = false;

    for (uint32_t i = 0; i < lim && !ok; i++) {
        const char *f = bf.v[i];
        char *nb = NULL, *pb = NULL;
        size_t nl = 0, pl = 0;
        if (!git_blob(birth_oid, f, &nb, &nl) ||
            !git_blob(bp, f, &pb, &pl) ||
            is_bin(nb, nl) || is_bin(pb, pl)) {
            free(nb); free(pb);
            continue;
        }
        if (!has_word(nb, nl, sym)) {
            free(nb); free(pb);
            continue;
        }
        ParseMode mode = ast_detect_mode(f);
        AstTree nt = { 0 }, pt = { 0 };
        if (ast_parse(&nt, nb, nl, mode) && ast_parse(&pt, pb, pl, mode)) {
            for (uint32_t l = 0; l < nt.line_cnt && !ok; l++) {
                const LineRec *lr = &nt.lines[l];
                if (!has_word(nt.src + lr->byte_off, lr->byte_len, sym)) continue;
                uint32_t lo = (l > 5u) ? (l - 5u) : 0u;
                uint32_t hi = (l + 6u <= nt.line_cnt) ? (l + 6u) : nt.line_cnt;
                RenameSeg *segs = NULL;
                uint32_t sc = 0;
                if (rename_find_blocks(&nt, lo, hi, &pt, 1u, UINT32_MAX, &segs, &sc)) {
                    for (uint32_t s = 0; s < sc && !ok; s++) {
                        RenameMap rm = { 0 };
                        if (rename_extract_map(&nt, segs[s].base_lo, segs[s].base_hi,
                                               &pt, segs[s].dst_lo, segs[s].dst_hi, &rm) &&
                            !rm.ambiguous) {
                            for (uint32_t k = 0; k < rm.cnt; k++) {
                                if (strcmp(rm.items[k].old_id, sym) == 0 &&
                                    strlen(rm.items[k].new_id) < 256 &&
                                    git_has_w(onto_oid, rm.items[k].new_id)) {
                                    snprintf(out_old, 256, "%s", rm.items[k].new_id);
                                    ok = true;
                                    break;
                                }
                            }
                        }
                        rename_map_free(&rm);
                    }
                    free(segs);
                }
            }
        }
        ast_free(&pt);
        ast_free(&nt);
        free(pb);
        free(nb);
    }
    sv_free(&bf);
    return ok;
}

static char ask_choice(const char *prompt) {
    fprintf(stderr, "%s", prompt);
    fflush(stderr);
    char buf[64];
    if (!fgets(buf, sizeof(buf), stdin)) return 'q';
    for (size_t i = 0; buf[i]; i++) {
        if (!is_ws(buf[i])) return (char)tolower((unsigned char)buf[i]);
    }
    return '\n';
}

// flag symbols used by the fix that exist in FIX^ but not in onto
static bool chk_ghosts(const char *par_oid, const char *onto_oid, const char *mb_oid,
                       ParseMode mode, const char *brw, size_t brw_l,
                       const char *frw, size_t frw_l, bool inter,
                       RenameMap *out_vars, bool *out_miss) {
    memset(out_vars, 0, sizeof(*out_vars));
    *out_miss = false;

    svec_t bids = { 0 }, fids = { 0 };
    if (!grab_ids(brw, brw_l, mode, &bids) ||
        !grab_ids(frw, frw_l, mode, &fids)) {
        sv_free(&bids);
        sv_free(&fids);
        return false;
    }

    // collect candidate new symbols once and batch-check both commits
    char **cand = NULL;
    uint32_t ccnt = 0;
    if (fids.cnt > 0) {
        cand = malloc((size_t)fids.cnt * sizeof(*cand));
        if (!cand) {
            sv_free(&bids);
            sv_free(&fids);
            return false;
        }
        for (uint32_t i = 0; i < fids.cnt; i++) {
            if (!sv_has(&bids, fids.v[i])) cand[ccnt++] = fids.v[i];
        }
    }

    if (ccnt > 0) {
        bool *in_par = calloc(ccnt, sizeof(*in_par));
        bool *in_onto = calloc(ccnt, sizeof(*in_onto));
        if (!in_par || !in_onto) {
            free(in_onto);
            free(in_par);
            free(cand);
            sv_free(&bids);
            sv_free(&fids);
            return false;
        }
        git_grep_batch(par_oid, cand, ccnt, in_par);
        // only bother grepping onto for syms that actually existed in FIX^
        char **need = malloc((size_t)ccnt * sizeof(*need));
        uint32_t *nmap = malloc((size_t)ccnt * sizeof(*nmap));
        uint32_t ncnt = 0;
        if (need && nmap) {
            for (uint32_t i = 0; i < ccnt; i++) {
                if (in_par[i]) {
                    need[ncnt] = cand[i];
                    nmap[ncnt] = i;
                    ncnt++;
                }
            }
            if (ncnt > 0) {
                bool *tmp_o = calloc(ncnt, sizeof(*tmp_o));
                if (tmp_o) {
                    git_grep_batch(onto_oid, need, ncnt, tmp_o);
                    for (uint32_t k = 0; k < ncnt; k++) in_onto[nmap[k]] = tmp_o[k];
                    free(tmp_o);
                }
            }
        }
        free(nmap);
        free(need);

        uint32_t born_n = 0;
        for (uint32_t i = 0; i < ccnt; i++) {
            const char *sym = cand[i];
            // not in FIX^ -> probably just a new local added by the fix
            if (!in_par[i] || in_onto[i]) continue;

            if (born_n >= 1u && *out_miss) {
                fprintf(stderr, "error: missing '%s' on target\n", sym);
                continue;
            }
            born_n++;
            char birth[64] = "";
            bool have = git_born(sym, mb_oid, onto_oid, par_oid, birth);
            char old_sym[256] = "";
            if (have && find_var(birth, onto_oid, sym, old_sym)) {
                bool use_var = true;
                if (inter) {
                    fprintf(stderr, "mvdiff: '%s' was renamed from '%s' in %.8s\n",
                            sym, old_sym, birth);
                    for (;;) {
                        char ch = ask_choice("  [1] rewrite to old name  [2] keep new name  [q] abort: ");
                        if (ch == '1') { use_var = true; break; }
                        if (ch == '2') { use_var = false; break; }
                        if (ch == 'q') { *out_miss = true; use_var = false; break; }
                    }
                    if (*out_miss) break;
                }
                if (use_var) {
                    if (!rm_add(out_vars, sym, old_sym, 1u)) {
                        free(in_onto); free(in_par); free(cand);
                        sv_free(&bids); sv_free(&fids);
                        return false;
                    }
                    fprintf(stderr, "Auto-translated '%s' -> '%s' (renamed in %.8s)\n",
                            sym, old_sym, birth);
                }
                continue;
            }
            if (have) {
                char subj[128] = "";
                git_subj(birth, subj);
                fprintf(stderr, "error: missing '%s' on target (added in %.8s %s)\n",
                        sym, birth, subj);
                if (!inter)
                    fprintf(stderr, "hint: cherry-pick %.8s first, or re-run with -i\n", birth);
            } else {
                fprintf(stderr, "error: missing '%s' on target\n", sym);
            }
            if (inter) {
                bool allow = false;
                for (;;) {
                    char ch = ask_choice(have
                        ? "  [1] show commit  [2] apply anyway  [q] abort: "
                        : "  [2] apply anyway  [q] abort: ");
                    if (ch == '1' && have) {
                        char *sraw = NULL; size_t ssz = 0;
                        char *sargv[] = { "git", "show", "--stat", birth, NULL };
                        if (spawn_cap_raw(sargv, &sraw, &ssz, true) == 0 && sraw)
                            fwrite(sraw, 1, ssz, stderr);
                        free(sraw);
                    } else if (ch == '2') {
                        allow = true;
                        break;
                    } else if (ch == 'q') {
                        break;
                    }
                }
                if (!allow) { *out_miss = true; break; }
                continue;
            }
            *out_miss = true;
        }
        free(in_onto);
        free(in_par);
    }
    free(cand);

    sv_free(&bids);
    sv_free(&fids);
    return true;
}

static int64_t cnt_lines(const char *s, size_t n) {
    if (!s || n == 0) return 0;
    int64_t c = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '\n') c++;
    }
    if (s[n - 1u] != '\n') c++;
    return c;
}

static bool find_trim_ln_from(const char *hay, size_t hlen, size_t from,
                              const char *ndl, size_t nlen, size_t *out_end) {
    size_t i = from;
    while (i < hlen) {
        size_t ls = i;
        while (i < hlen && hay[i] != '\n') i++;
        size_t le = i;
        if (i < hlen && hay[i] == '\n') i++;
        while (ls < le && is_sp(hay[ls])) ls++;
        while (le > ls && is_sp(hay[le - 1u])) le--;
        if (le - ls == nlen && memcmp(hay + ls, ndl, nlen) == 0) {
            *out_end = i;
            return true;
        }
    }
    return false;
}

static bool has_trim_ln(const char *hay, size_t hlen, const char *ndl, size_t nlen) {
    size_t tmp = 0;
    return find_trim_ln_from(hay, hlen, 0, ndl, nlen, &tmp);
}

static void struct_bal(const char *s, size_t n, int64_t *out_br, int64_t *out_cm) {
    int64_t br = 0, cm = 0;
    bool in_l = false, in_b = false, esc = false;
    char q = 0;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        char nx = (i + 1u < n) ? s[i + 1u] : '\0';
        if (in_l) { if (c == '\n') in_l = false; continue; }
        if (in_b) {
            if (c == '*' && nx == '/') { in_b = false; cm--; i++; }
            continue;
        }
        if (q) {
            if (esc) esc = false;
            else if (q != '`' && c == '\\') esc = true;
            else if (c == q) q = 0;
            continue;
        }
        if (c == '/' && nx == '/') { in_l = true; i++; continue; }
        if (c == '/' && nx == '*') { in_b = true; cm++; i++; continue; }
        if (c == '"' || c == '\'' || c == '`') { q = c; esc = false; continue; }
        if (c == '{') br++;
        else if (c == '}') br--;
    }
    *out_br = br;
    *out_cm = cm;
}

static bool py_is_opener(const char *s, size_t n) {
    static const char *const pfxs[] = {
        "if ", "elif ", "else:", "for ", "while ", "def ", "async def ",
        "class ", "try:", "except", "finally:", "with ", "async with ",
        "match ", "case "
    };
    size_t i = 0;
    while (i < n && (s[i] == ' ' || s[i] == '\t')) i++;
    if (i >= n || s[i] == '#') return false;
    // strip trailing # comment outside quotes
    size_t end = i;
    char q = 0;
    bool esc = false;
    for (size_t k = i; k < n; k++) {
        char c = s[k];
        if (q) {
            if (esc) esc = false;
            else if (c == '\\') esc = true;
            else if (c == q) q = 0;
        } else {
            if (c == '"' || c == '\'') { q = c; esc = false; }
            else if (c == '#') break;
        }
        end = k + 1u;
    }
    while (end > i && is_sp(s[end - 1u])) end--;
    if (end <= i || s[end - 1u] != ':') return false;
    size_t tl = end - i;
    for (size_t p = 0; p < sizeof(pfxs) / sizeof(pfxs[0]); p++) {
        size_t pl = strlen(pfxs[p]);
        if (tl >= pl && memcmp(s + i, pfxs[p], pl) == 0) return true;
    }
    return false;
}

static bool py_line_info(const char *s, size_t n, int32_t *out_ind, bool *out_blank) {
    int32_t ind = 0;
    size_t i = 0;
    while (i < n && (s[i] == ' ' || s[i] == '\t')) {
        ind += (s[i] == '\t') ? 4 : 1;
        i++;
    }
    while (i < n && (s[i] == '\r' || s[i] == '\n')) i++;
    *out_ind = ind;
    *out_blank = (i >= n || s[i] == '#');
    return true;
}

static bool chk_py_indent(const char *mtxt, size_t mlen, const AstTree *dt, uint32_t dhi) {
    size_t p = 0;
    while (p < mlen) {
        size_t ls = p;
        while (p < mlen && mtxt[p] != '\n') p++;
        size_t le = p;
        if (p < mlen && mtxt[p] == '\n') p++;
        if (!py_is_opener(mtxt + ls, le - ls)) continue;

        int32_t oi = 0;
        bool obl = false;
        py_line_info(mtxt + ls, le - ls, &oi, &obl);

        bool got = false;
        int32_t ni = 0;
        size_t q = p;
        while (q < mlen) {
            size_t ns = q;
            while (q < mlen && mtxt[q] != '\n') q++;
            size_t ne = q;
            if (q < mlen && mtxt[q] == '\n') q++;
            bool nbl = false;
            py_line_info(mtxt + ns, ne - ns, &ni, &nbl);
            if (!nbl) { got = true; break; }
        }
        if (!got) {
            for (uint32_t l = dhi; l < dt->line_cnt; l++) {
                const LineRec *lr = &dt->lines[l];
                bool nbl = false;
                py_line_info(dt->src + lr->byte_off, lr->byte_len, &ni, &nbl);
                if (!nbl) { got = true; break; }
            }
        }
        if (!got || ni <= oi) return false;
    }
    return true;
}

typedef struct {
    char      *file;
    char      *base_buf;
    char      *fix_buf;
    ParseMode  mode;
    AstTree    bt;
    AstTree    ft;
    DiffResult dr;
    bped_t    *eds;
    uint32_t   ned;
    uint32_t   ecap;
} bpfile_t;

static bool line_rw_trim(const AstTree *t, uint32_t ln, const RenameMap *rm,
                         char **out_buf, size_t *out_s, size_t *out_n) {
    const LineRec *lr = &t->lines[ln];
    char *rw = NULL;
    size_t rwl = 0;
    if (!rename_rewrite_text(t->src + lr->byte_off, lr->byte_len, rm, &rw, &rwl)) {
        return false;
    }
    size_t s = 0, e = rwl;
    while (s < e && is_sp(rw[s])) s++;
    while (e > s && is_sp(rw[e - 1u])) e--;
    *out_buf = rw;
    *out_s = s;
    *out_n = e - s;
    return true;
}

static void encl_blk(const AstTree *t, uint32_t lo, uint32_t hi,
                     uint32_t *out_lo, uint32_t *out_hi) {
    uint32_t el = (lo > 60u) ? (lo - 60u) : 0u;
    uint32_t eh = (hi + 60u <= t->line_cnt) ? (hi + 60u) : t->line_cnt;
    uint32_t best = UINT32_MAX;
    for (uint32_t i = 1; i < t->node_cnt; i++) {
        const AstNode *nd = &t->nodes[i];
        if (nd->kind != NODE_BLOCK || nd->parent == NODE_NONE) continue;
        if (nd->u.block.open_line == LINE_NONE || nd->u.block.close_line == LINE_NONE) continue;
        uint32_t nl = nd->u.block.open_line;
        uint32_t nh = nd->u.block.close_line + 1u;
        if (nl <= lo && hi <= nh && (nh - nl) < best) {
            best = nh - nl;
            el = nl;
            eh = nh;
        }
    }
    *out_lo = el;
    *out_hi = eh;
}

static bool has_label_in(const AstTree *t, uint32_t lo, uint32_t hi, const char *lbl) {
    size_t ll = strlen(lbl);
    if (ll == 0 || hi > t->line_cnt) hi = t->line_cnt;
    for (uint32_t l = lo; l < hi; l++) {
        const LineRec *lr = &t->lines[l];
        const char *p = t->src + lr->byte_off;
        size_t n = lr->byte_len, i = 0;
        while (i < n && is_ws(p[i])) i++;
        if (i + ll < n && memcmp(p + i, lbl, ll) == 0 && p[i + ll] == ':') {
            bool not_scope = (i + ll + 1u >= n || p[i + ll + 1u] != ':');
            if (not_scope) return true;
        }
    }
    return false;
}

static bool chk_goto_labels(const bpfile_t *bf, uint32_t mlo, uint32_t mhi,
                            const AstTree *dt, uint32_t dlo, uint32_t dhi) {
    uint32_t elo = 0, ehi = 0;
    encl_blk(dt, dlo, dhi, &elo, &ehi);
    for (uint32_t k = 0; k < bf->ned; k++) {
        const bped_t *e = &bf->eds[k];
        if (e->n1 <= e->n0) continue;
        bool in = (e->b0 == e->b1) ? (e->b0 >= mlo && e->b0 <= mhi)
                                    : (e->b0 < mhi && e->b1 > mlo);
        if (!in) continue;
        for (uint32_t l = e->n0; l < e->n1 && l < bf->ft.line_cnt; l++) {
            const LineRec *lr = &bf->ft.lines[l];
            const char *p = bf->ft.src + lr->byte_off;
            size_t n = lr->byte_len, i = 0;
            char q = 0;
            bool esc = false;
            while (i < n) {
                if (q) {
                    if (esc) esc = false;
                    else if (p[i] == '\\') esc = true;
                    else if (p[i] == q) q = 0;
                    i++; continue;
                }
                if (i + 1u < n && p[i] == '/' && p[i + 1u] == '/') break;
                if (p[i] == '"' || p[i] == '\'') { q = p[i++]; esc = false; continue; }
                if (i + 5u < n && memcmp(p + i, "goto", 4) == 0 &&
                    (i == 0 || !idc0(p[i - 1u])) && (p[i + 4] == ' ' || p[i + 4] == '\t')) {
                    size_t j = i + 4;
                    while (j < n && (p[j] == ' ' || p[j] == '\t')) j++;
                    size_t s = j;
                    while (j < n && idc0(p[j])) j++;
                    if (j > s && j - s < 128u) {
                        char lbl[128];
                        memcpy(lbl, p + s, j - s);
                        lbl[j - s] = '\0';
                        if (!has_label_in(dt, elo, ehi, lbl)) {
                            fprintf(stderr, "error: goto label '%s' not found in target\n", lbl);
                            return false;
                        }
                    }
                    i = j;
                    continue;
                }
                i++;
            }
        }
    }
    return true;
}

static bool chk_split_scope(const bpfile_t *bf, uint32_t mlo, uint32_t mhi,
                            const RenameMap *rm, const AstTree *dt,
                            const char *dst_path, uint32_t dlo, uint32_t dhi,
                            const char *brw, size_t brw_l,
                            const char *fin, size_t fin_l) {
    if (strcmp(dst_path, bf->file) == 0 && rm->cnt == 0) return true;
    uint32_t elo = 0, ehi = 0;
    encl_blk(dt, dlo, dhi, &elo, &ehi);
    sbuf_t enc = { 0 };
    if (!cat_lines(dt, elo, ehi, &enc)) return false;

    svec_t bids = { 0 }, fids = { 0 };
    bool ok = grab_ids(brw, brw_l, bf->mode, &bids) &&
              grab_ids(fin, fin_l, bf->mode, &fids);
    if (ok) {
        for (uint32_t i = 0; i < fids.cnt; i++) {
            const char *sym = fids.v[i];
            if (sv_has(&bids, sym)) continue;
            if (enc.p && has_word(enc.p, enc.n, sym)) continue;
            bool in_other_half = false;
            for (uint32_t l = 0; l < bf->bt.line_cnt; l++) {
                if (l >= mlo && l < mhi) continue;
                const LineRec *lr = &bf->bt.lines[l];
                if (has_word(bf->bt.src + lr->byte_off, lr->byte_len, sym)) {
                    in_other_half = true;
                    break;
                }
            }
            if (in_other_half) {
                fprintf(stderr, "error: '%s' is not in scope in %s\n",
                        sym, dst_path);
                ok = false;
                break;
            }
        }
    }
    sv_free(&fids);
    sv_free(&bids);
    free(enc.p);
    return ok;
}

// post-merge integrity barrier: refuse silent no-ops, misplaced hunks, dropped lines, broken braces/python indent
static bool chk_hunk_ok(const bpfile_t *bf, uint32_t mlo, uint32_t mhi,
                        const RenameMap *rm, const RenameMap *vrm,
                        const AstTree *dt,
                        const char *dst_path, uint32_t dlo, uint32_t dhi,
                        const sbuf_t *bblk, const sbuf_t *fblk,
                        const sbuf_t *draw, const sbuf_t *du,
                        const sbuf_t *mraw, const sbuf_t *mind,
                        const char *brw, size_t brw_l,
                        const char *fin, size_t fin_l) {
    // A: every non-blank replaced base line (after rename) must actually exist in dst_unind
    for (uint32_t k = 0; k < bf->ned; k++) {
        const bped_t *e = &bf->eds[k];
        if (e->b1 <= e->b0) continue;
        if (e->b0 >= mhi || e->b1 <= mlo) continue;
        uint32_t eb0 = (e->b0 < mlo) ? mlo : e->b0;
        uint32_t eb1 = (e->b1 > mhi) ? mhi : e->b1;
        sbuf_t ob = { 0 };
        char *orw = NULL;
        size_t orw_l = 0;
        bool ok = cat_lines(&bf->bt, eb0, eb1, &ob) &&
                  rename_rewrite_text(ob.p ? ob.p : "", ob.n, rm, &orw, &orw_l);
        if (ok) {
            size_t i = 0;
            while (i < orw_l) {
                size_t ls = i;
                while (i < orw_l && orw[i] != '\n') i++;
                size_t le = i;
                if (i < orw_l && orw[i] == '\n') i++;
                while (ls < le && is_sp(orw[ls])) ls++;
                while (le > ls && is_sp(orw[le - 1u])) le--;
                if (le > ls && !has_trim_ln(du->p ? du->p : "", du->n, orw + ls, le - ls)) {
                    fprintf(stderr, "error: target missing replaced lines in %s\n", dst_path);
                    ok = false;
                    break;
                }
            }
        }
        free(orw);
        free(ob.p);
        if (!ok) return false;
    }

    // F1: monotonic context fidelity (>= 75% of base_rw non-blank lines present in order in du)
    {
        size_t pos = 0, tot = 0, hits = 0, i = 0;
        while (i < brw_l) {
            size_t ls = i;
            while (i < brw_l && brw[i] != '\n') i++;
            size_t le = i;
            if (i < brw_l && brw[i] == '\n') i++;
            while (ls < le && is_sp(brw[ls])) ls++;
            while (le > ls && is_sp(brw[le - 1u])) le--;
            if (le <= ls) continue;
            tot++;
            size_t nxt = 0;
            if (find_trim_ln_from(du->p ? du->p : "", du->n, pos, brw + ls, le - ls, &nxt)) {
                hits++;
                pos = nxt;
            }
        }
        if (tot > 0 && hits * 4u < tot * 3u) {
            fprintf(stderr, "error: surrounding code changed too much in %s:%u-%u\n",
                    dst_path, dlo + 1u, dhi);
            return false;
        }
    }

    // F2: nearest non-blank before/after anchor lines around every edit must appear in order in du
    for (uint32_t k = 0; k < bf->ned; k++) {
        const bped_t *e = &bf->eds[k];
        bool in = (e->b0 == e->b1) ? (e->b0 >= mlo && e->b0 <= mhi)
                                    : (e->b0 < mhi && e->b1 > mlo);
        if (!in) continue;
        bool has_b = false, has_a = false;
        uint32_t bln = 0, aln = 0;
        for (uint32_t l = e->b0; l > mlo;) {
            l--;
            const LineRec *lr = &bf->bt.lines[l];
            size_t s = 0, len = lr->byte_len;
            const char *p = bf->bt.src + lr->byte_off;
            while (s < len && is_sp(p[s])) s++;
            if (s < len) { bln = l; has_b = true; break; }
        }
        for (uint32_t l = e->b1; l < mhi && l < bf->bt.line_cnt; l++) {
            const LineRec *lr = &bf->bt.lines[l];
            size_t s = 0, len = lr->byte_len;
            const char *p = bf->bt.src + lr->byte_off;
            while (s < len && is_sp(p[s])) s++;
            if (s < len) { aln = l; has_a = true; break; }
        }
        size_t pos_after_b = 0;
        if (has_b) {
            char *bb = NULL; size_t bs = 0, bn = 0;
            bool ok = line_rw_trim(&bf->bt, bln, rm, &bb, &bs, &bn) &&
                      (bn == 0 || find_trim_ln_from(du->p ? du->p : "", du->n, 0, bb + bs, bn, &pos_after_b));
            free(bb);
            if (!ok) {
                fprintf(stderr, "error: surrounding code changed too much in %s:%u-%u\n",
                        dst_path, dlo + 1u, dhi);
                return false;
            }
        }
        if (has_a) {
            char *ab = NULL; size_t as = 0, an = 0, pos_a = 0;
            bool ok = line_rw_trim(&bf->bt, aln, rm, &ab, &as, &an) &&
                      (an == 0 || find_trim_ln_from(du->p ? du->p : "", du->n, pos_after_b, ab + as, an, &pos_a));
            free(ab);
            if (!ok) {
                fprintf(stderr, "error: surrounding code changed too much in %s:%u-%u\n",
                        dst_path, dlo + 1u, dhi);
                return false;
            }
        }
    }

    // G: every non-blank added line from fix must actually appear in merged_raw
    for (uint32_t k = 0; k < bf->ned; k++) {
        const bped_t *e = &bf->eds[k];
        if (e->n1 <= e->n0) continue;
        bool in = (e->b0 == e->b1) ? (e->b0 >= mlo && e->b0 <= mhi)
                                    : (e->b0 < mhi && e->b1 > mlo);
        if (!in) continue;
        sbuf_t fb = { 0 };
        char *rw1 = NULL, *rw2 = NULL;
        size_t l1 = 0, l2 = 0;
        bool ok = cat_lines(&bf->ft, e->n0, e->n1, &fb) &&
                  rename_rewrite_text(fb.p ? fb.p : "", fb.n, rm, &rw1, &l1);
        const char *chk = rw1;
        size_t chkl = l1;
        if (ok && vrm && vrm->cnt > 0) {
            ok = rename_rewrite_text(rw1, l1, vrm, &rw2, &l2);
            chk = rw2;
            chkl = l2;
        }
        if (ok) {
            size_t i = 0;
            while (i < chkl) {
                size_t ls = i;
                while (i < chkl && chk[i] != '\n') i++;
                size_t le = i;
                if (i < chkl && chk[i] == '\n') i++;
                while (ls < le && is_sp(chk[ls])) ls++;
                while (le > ls && is_sp(chk[le - 1u])) le--;
                if (le > ls && !has_trim_ln(mraw->p ? mraw->p : "", mraw->n, chk + ls, le - ls)) {
                    fprintf(stderr, "error: merged hunk dropped fix lines in %s:%u-%u\n",
                            dst_path, dlo + 1u, dhi);
                    ok = false;
                    break;
                }
            }
        }
        free(rw2);
        free(rw1);
        free(fb.p);
        if (!ok) return false;
    }

    // B: non-empty fix must not silently vanish into a no-op
    bool f_changed = (bblk->n != fblk->n) ||
                     (bblk->n > 0 && memcmp(bblk->p, fblk->p, bblk->n) != 0);
    bool m_same = (mind->n == draw->n) &&
                  (mind->n == 0 || memcmp(mind->p, draw->p, mind->n) == 0);
    if (f_changed && m_same) {
        fprintf(stderr, "error: fix made no change on the target (%s:%u-%u)\n",
                dst_path, dlo + 1u, dhi);
        return false;
    }

    // C: exact net line delta must match the fix commit
    int64_t fix_d = cnt_lines(fin, fin_l) - cnt_lines(brw, brw_l);
    int64_t app_d = cnt_lines(mraw->p, mraw->n) - cnt_lines(du->p, du->n);
    if (app_d != fix_d) {
        fprintf(stderr, "error: merged line count did not match the fix (%s:%u-%u)\n",
                dst_path, dlo + 1u, dhi);
        return false;
    }

    // D: brace and block-comment balance delta for brace languages
    if (bf->mode == PARSE_BRACES) {
        int64_t bb = 0, bc = 0, fb = 0, fc = 0, db = 0, dc = 0, mb = 0, mc = 0;
        struct_bal(brw, brw_l, &bb, &bc);
        struct_bal(fin, fin_l, &fb, &fc);
        struct_bal(du->p ? du->p : "", du->n, &db, &dc);
        struct_bal(mraw->p ? mraw->p : "", mraw->n, &mb, &mc);
        if ((fb - bb) != (mb - db) || (fc - bc) != (mc - dc)) {
            fprintf(stderr, "error: merged code would unbalance braces or comments (%s:%u-%u)\n",
                    dst_path, dlo + 1u, dhi);
            return false;
        }
    }

    // E: python block openers must be followed by a strictly indented line
    if (bf->mode == PARSE_INDENT && !chk_py_indent(mind->p ? mind->p : "", mind->n, dt, dhi)) {
        fprintf(stderr, "error: python block indentation broken in %s:%u-%u\n",
                dst_path, dlo + 1u, dhi);
        return false;
    }

    // F3: goto labels and split local-variable scope
    if (bf->mode == PARSE_BRACES && !chk_goto_labels(bf, mlo, mhi, dt, dlo, dhi)) {
        return false;
    }
    if (!chk_split_scope(bf, mlo, mhi, rm, dt, dst_path, dlo, dhi, brw, brw_l, fin, fin_l)) {
        return false;
    }

    return true;
}

typedef struct {
    uint32_t  fidx;
    uint32_t  mlo;
    uint32_t  mhi;
    char      dst_path[512];
    uint32_t  dst_lo;
    uint32_t  dst_hi;
    int32_t   ind;
    RenameMap rm;
} wgrp_t;

static int cmp_grp(const void *a, const void *b) {
    const wgrp_t *ga = a, *gb = b;
    int c = strcmp(ga->dst_path, gb->dst_path);
    if (c != 0) return c;
    if (ga->dst_lo < gb->dst_lo) return -1;
    if (ga->dst_lo > gb->dst_lo) return 1;
    if (ga->dst_hi < gb->dst_hi) return -1;
    if (ga->dst_hi > gb->dst_hi) return 1;
    return 0;
}

static bool rm_merge(RenameMap *dst, const RenameMap *src) {
    for (uint32_t i = 0; i < src->cnt; i++) {
        bool has = false;
        for (uint32_t j = 0; j < dst->cnt; j++) {
            if (strcmp(dst->items[j].old_id, src->items[i].old_id) == 0) {
                has = true;
                break;
            }
        }
        if (!has && !rm_add(dst, src->items[i].old_id,
                            src->items[i].new_id, src->items[i].count)) {
            return false;
        }
    }
    return true;
}

static bool is_excl(const char *path, const char *const *excl, uint32_t n) {
    const char *base = basename_p(path);
    for (uint32_t i = 0; i < n; i++) {
        if (strcmp(path, excl[i]) == 0 || strcmp(base, excl[i]) == 0) return true;
    }
    return false;
}

int cmd_backport(int argc, char **argv) {
    const char *fix_ref = NULL;
    const char *onto_ref = "HEAD";
    const char *excl[16];
    uint32_t nexcl = 0;
    bool dry = false;
    bool inter = false;

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            printf("usage: mvdiff backport <fix-commit> [--onto <target-ref>] [--exclude <path>] [-i] [--dry-run]\n");
            return 0;
        } else if (strcmp(argv[i], "--onto") == 0 && i + 1 < argc) onto_ref = argv[++i];
        else if (strcmp(argv[i], "--exclude") == 0 && i + 1 < argc) {
            if (nexcl < 16u) excl[nexcl++] = argv[++i];
            else ++i;
        }
        else if (strcmp(argv[i], "-i") == 0) inter = true;
        else if (strcmp(argv[i], "--dry-run") == 0) dry = true;
        else if (!fix_ref) fix_ref = argv[i];
        else {
            fprintf(stderr, "usage: mvdiff backport <fix-commit> [--onto <target-ref>] [--exclude <path>] [-i] [--dry-run]\n");
            return 2;
        }
    }
    if (!fix_ref) {
        fprintf(stderr, "usage: mvdiff backport <fix-commit> [--onto <target-ref>] [--exclude <path>] [-i] [--dry-run]\n");
        return 2;
    }

    char foid[64], poid[64], ooid[64], moid[64] = "";
    if (!git_oid(fix_ref, foid)) {
        fprintf(stderr, "fatal: ambiguous argument '%s': unknown revision\n", fix_ref);
        return 2;
    }
    if (!git_par(foid, poid)) {
        fprintf(stderr, "fatal: commit '%s' has no parent\n", fix_ref);
        return 2;
    }
    if (!git_oid(onto_ref, ooid)) {
        fprintf(stderr, "fatal: ambiguous argument '%s': unknown revision\n", onto_ref);
        return 2;
    }
    git_mb(poid, ooid, moid);

    svec_t files = { 0 };
    if (!git_dirty(poid, foid, &files) || files.cnt == 0) {
        fprintf(stderr, "fatal: no changed files in '%s'\n", fix_ref);
        sv_free(&files);
        return 2;
    }

    bpfile_t *bfs = calloc(files.cnt, sizeof(*bfs));
    uint32_t nbf = 0;
    wgrp_t *grps = NULL;
    uint32_t ngrp = 0, gcap = 0;
    splice_t *sps = NULL;
    uint32_t nsp = 0, scap = 0;
    uint32_t nproc = 0;
    int rc = 0;

    if (!bfs) {
        sv_free(&files);
        return 2;
    }

    for (uint32_t fi = 0; fi < files.cnt && rc == 0; fi++) {
        const char *f = files.v[fi];
        if (is_excl(f, excl, nexcl)) continue;
        nproc++;

        bpfile_t *bf = &bfs[nbf++];
        bf->file = files.v[fi];
        size_t bl = 0, fl = 0;
        if (!git_blob(poid, f, &bf->base_buf, &bl) ||
            !git_blob(foid, f, &bf->fix_buf, &fl) ||
            is_bin(bf->base_buf, bl) || is_bin(bf->fix_buf, fl)) {
            fprintf(stderr, "error: cannot handle added, deleted, or binary file %s\n", f);
            rc = 1;
            break;
        }

        bf->mode = ast_detect_mode(f);
        if (!ast_parse(&bf->bt, bf->base_buf, bl, bf->mode) ||
            !ast_parse(&bf->ft, bf->fix_buf, fl, bf->mode) ||
            !ast_diff(&bf->bt, &bf->ft, &bf->dr)) {
            rc = 2;
            break;
        }

        // punt if the fix itself shuffles blocks around
        for (uint32_t i = 0; i < bf->dr.op_cnt; i++) {
            if (bf->dr.ops[i].kind == DIFF_MOVE) {
                fprintf(stderr, "error: fix commit moves code blocks inside %s (unsupported)\n", f);
                rc = 1;
                break;
            }
        }
        if (rc != 0) break;

        if (!grab_u0_edits(poid, foid, f, &bf->eds, &bf->ned, &bf->ecap)) {
            rc = 2;
            break;
        }
        if (bf->ned == 0) continue;

        uint32_t ei = 0;
        while (ei < bf->ned && rc == 0) {
            uint32_t b0 = bf->eds[ei].b0, b1 = bf->eds[ei].b1;
            uint32_t clo = 0, chi = 0;
            grow_ctx(&bf->bt, b0, b1, &clo, &chi);
            ei++;
            while (ei < bf->ned && bf->eds[ei].b0 <= chi) {
                if (bf->eds[ei].b1 > b1) b1 = bf->eds[ei].b1;
                grow_ctx(&bf->bt, b0, b1, &clo, &chi);
                ei++;
            }

            WalkResult wr = { 0 };
            if (!walk_trace_block(poid, ooid, f, clo, chi, &wr)) {
                rc = 2;
                break;
            }
            dump_hops(stdout, &wr, false);
            if (wr.broken) {
                fprintf(stderr, "error: could not follow code past %.8s: %s\n",
                        wr.broken_commit, wr.broken_reason);
                walk_result_free(&wr);
                rc = 1;
                break;
            }

            uint32_t mlo = clo + wr.src_trim_lo;
            uint32_t mhi = (wr.src_trim_hi < chi) ? (chi - wr.src_trim_hi) : mlo;
            if (mlo > b0 || mhi < b1 || mlo >= mhi) {
                fprintf(stderr, "error: edited lines lost during walk for %s:%u-%u\n",
                        f, b0 + 1u, b1);
                walk_result_free(&wr);
                rc = 1;
                break;
            }

            if (ngrp >= gcap) {
                uint32_t ncap = gcap ? gcap << 1 : 8u;
                wgrp_t *p = realloc(grps, (size_t)ncap * sizeof(*p));
                if (!p) { walk_result_free(&wr); rc = 2; break; }
                grps = p;
                gcap = ncap;
            }
            wgrp_t *g = &grps[ngrp++];
            memset(g, 0, sizeof(*g));
            g->fidx = nbf - 1u;
            g->mlo = mlo;
            g->mhi = mhi;
            snprintf(g->dst_path, sizeof(g->dst_path), "%s", wr.dst_path);
            g->dst_lo = wr.dst_lo;
            g->dst_hi = wr.dst_hi;
            g->ind = wr.total_indent;
            g->rm = wr.composed_rm;
            memset(&wr.composed_rm, 0, sizeof(wr.composed_rm));
            walk_result_free(&wr);
        }
    }

    // merge overlapping dst hunks only when src file, indent and renames match
    if (rc == 0 && ngrp > 1u) {
        qsort(grps, ngrp, sizeof(*grps), cmp_grp);
        uint32_t w = 0;
        for (uint32_t i = 1; i < ngrp; i++) {
            wgrp_t *prev = &grps[w];
            wgrp_t *cur = &grps[i];
            if (strcmp(prev->dst_path, cur->dst_path) == 0 &&
                cur->dst_lo < prev->dst_hi &&
                prev->fidx == cur->fidx &&
                prev->ind == cur->ind &&
                rename_maps_consistent(&prev->rm, &cur->rm)) {
                if (cur->mlo < prev->mlo) prev->mlo = cur->mlo;
                if (cur->mhi > prev->mhi) prev->mhi = cur->mhi;
                if (cur->dst_lo < prev->dst_lo) prev->dst_lo = cur->dst_lo;
                if (cur->dst_hi > prev->dst_hi) prev->dst_hi = cur->dst_hi;
                if (!rm_merge(&prev->rm, &cur->rm)) { rc = 2; break; }
                rename_map_free(&cur->rm);
            } else {
                grps[++w] = *cur;
            }
        }
        ngrp = w + 1u;
    }

    // verify 100% of parsed edits landed inside a walked group
    for (uint32_t fi = 0; fi < nbf && rc == 0; fi++) {
        const bpfile_t *bf = &bfs[fi];
        for (uint32_t k = 0; k < bf->ned; k++) {
            const bped_t *e = &bf->eds[k];
            bool cov = false;
            for (uint32_t gi = 0; gi < ngrp; gi++) {
                if (grps[gi].fidx == fi && grps[gi].mlo <= e->b0 && e->b1 <= grps[gi].mhi) {
                    cov = true;
                    break;
                }
            }
            if (!cov) {
                fprintf(stderr, "error: part of the fix could not be matched in %s:%u-%u\n",
                        bf->file, e->b0 + 1u, e->b1);
                rc = 1;
                break;
            }
        }
    }

    for (uint32_t gi = 0; gi < ngrp && rc == 0; gi++) {
        wgrp_t *g = &grps[gi];
        bpfile_t *bf = &bfs[g->fidx];

        char *dfull = NULL;
        size_t dfl = 0;
        if (!git_blob(ooid, g->dst_path, &dfull, &dfl)) {
            fprintf(stderr, "fatal: cannot read %s at %.8s\n", g->dst_path, ooid);
            rc = 1;
            break;
        }
        AstTree dt = { 0 };
        if (!ast_parse(&dt, dfull, dfl, ast_detect_mode(g->dst_path))) {
            free(dfull);
            rc = 2;
            break;
        }

        sbuf_t bblk = { 0 }, fblk = { 0 }, draw = { 0 }, du = { 0 };
        sbuf_t mraw = { 0 }, mind = { 0 };
        char *brw = NULL, *frw = NULL, *fvar = NULL;
        size_t brw_l = 0, frw_l = 0, fvar_l = 0;
        RenameMap vrm = { 0 };
        bool miss = false;
        MergeResult st = { 0 };

        bool ok = cat_lines(&bf->bt, g->mlo, g->mhi, &bblk) &&
                  mk_fixblk(&bf->bt, &bf->ft, bf->eds, bf->ned, g->mlo, g->mhi, &fblk) &&
                  cat_lines(&dt, g->dst_lo, g->dst_hi, &draw) &&
                  shift_ind(draw.p, draw.n, -g->ind, &du) &&
                  rename_rewrite_text(bblk.p ? bblk.p : "", bblk.n,
                                      &g->rm, &brw, &brw_l) &&
                  rename_rewrite_text(fblk.p ? fblk.p : "", fblk.n,
                                      &g->rm, &frw, &frw_l) &&
                  chk_ghosts(poid, ooid, moid, bf->mode,
                             brw, brw_l, frw, frw_l, inter,
                             &vrm, &miss);

        if (ok && miss) {
            rc = 1;
        } else if (ok) {
            const char *fin = frw;
            size_t fin_l = frw_l;
            if (vrm.cnt > 0) {
                ok = rename_rewrite_text(frw, frw_l, &vrm, &fvar, &fvar_l);
                fin = fvar;
                fin_l = fvar_l;
            }
            if (ok) {
                ok = m3_tmp(brw, brw_l,
                            du.p ? du.p : "", du.n,
                            fin, fin_l, &mraw, &st) &&
                     shift_ind(mraw.p, mraw.n, g->ind, &mind);
            }
            if (!ok) {
                rc = 2;
            } else if (st.conflicts > 0) {
                fprintf(stderr, "CONFLICT (content): %u conflict%s merging into %s:%u-%u\n",
                        st.conflicts, st.conflicts == 1 ? "" : "s",
                        g->dst_path, g->dst_lo + 1u, g->dst_hi);
                rc = 1;
            } else if (!chk_hunk_ok(bf, g->mlo, g->mhi, &g->rm, &vrm, &dt,
                                    g->dst_path, g->dst_lo, g->dst_hi,
                                    &bblk, &fblk, &draw, &du, &mraw, &mind,
                                    brw, brw_l, fin, fin_l)) {
                rc = 1;
            } else {
                if (nsp >= scap) {
                    uint32_t ncap = scap ? scap << 1 : 8u;
                    splice_t *p = realloc(sps, (size_t)ncap * sizeof(*p));
                    if (!p) { rc = 2; }
                    else { sps = p; scap = ncap; }
                }
                if (rc == 0) {
                    splice_t *sp = &sps[nsp++];
                    memset(sp, 0, sizeof(*sp));
                    snprintf(sp->dst_path, sizeof(sp->dst_path), "%s", g->dst_path);
                    sp->dst_lo = g->dst_lo;
                    sp->dst_hi = g->dst_hi;
                    sp->text = mind.p;
                    sp->len = mind.n;
                    mind.p = NULL;
                }
            }
        } else {
            rc = 2;
        }

        rename_map_free(&vrm);
        free(fvar);
        free(mind.p);
        free(mraw.p);
        free(frw);
        free(brw);
        free(du.p);
        free(draw.p);
        free(fblk.p);
        free(bblk.p);
        ast_free(&dt);
        free(dfull);
    }

    if (rc == 0 && nproc == 0) {
        fprintf(stderr, "fatal: all changed files excluded\n");
        rc = 2;
    }

    if (rc == 0 && nsp > 0) {
        qsort(sps, nsp, sizeof(*sps), cmp_sp);
        // check overlaps even on --dry-run
        uint32_t vi = 0;
        while (vi < nsp && rc == 0) {
            const char *path = sps[vi].dst_path;
            uint32_t vj = vi + 1u;
            while (vj < nsp && strcmp(sps[vj].dst_path, path) == 0) vj++;
            uint32_t cur = 0;
            for (uint32_t k = vj; k-- > vi;) {
                const splice_t *sp = &sps[k];
                if (sp->dst_lo < cur) {
                    fprintf(stderr, "error: overlapping hunks in %s\n", path);
                    rc = 1;
                    break;
                }
                cur = sp->dst_hi;
            }
            vi = vj;
        }
    }

    uint32_t shown_n = nsp;
    if (rc == 0 && nsp > 0 && !dry) {
        uint32_t i = 0;
        uint32_t applied = 0;
        while (i < nsp && rc == 0) {
            const char *path = sps[i].dst_path;
            uint32_t j = i + 1u;
            while (j < nsp && strcmp(sps[j].dst_path, path) == 0) j++;

            if (inter) {
                fprintf(stderr, "\n--- %s (%u hunk%s) ---\n", path, j - i, (j - i) == 1 ? "" : "s");
                for (uint32_t k = j; k-- > i;) {
                    const splice_t *sp = &sps[k];
                    fprintf(stderr, "@@ lines %u-%u @@\n", sp->dst_lo + 1u, sp->dst_hi);
                    if (sp->len) fwrite(sp->text, 1, sp->len, stderr);
                }
                char ch = ask_choice("  [a]pply  [s]kip  [q]uit: ");
                if (ch == 's') { i = j; continue; }
                if (ch == 'q') { rc = 1; break; }
            }

            char *full = NULL;
            size_t fl = 0;
            if (!git_blob(ooid, path, &full, &fl)) {
                rc = 2;
                break;
            }
            AstTree dt = { 0 };
            if (!ast_parse(&dt, full, fl, ast_detect_mode(path))) {
                free(full);
                rc = 2;
                break;
            }
            sbuf_t out = { 0 };
            uint32_t cur = 0;
            bool ok = true;
            for (uint32_t k = j; k-- > i && ok;) {
                const splice_t *sp = &sps[k];
                ok = cat_lines(&dt, cur, sp->dst_lo, &out) &&
                     sb_cat(&out, sp->text ? sp->text : "", sp->len);
                cur = sp->dst_hi;
            }
            if (ok) ok = cat_lines(&dt, cur, dt.line_cnt, &out);
            if (ok && !dump_file(path, out.p ? out.p : "", out.n)) {
                fprintf(stderr, "fatal: cannot write '%s'\n", path);
                rc = 2;
            } else if (ok) {
                applied += (j - i);
            }
            free(out.p);
            ast_free(&dt);
            free(full);
            i = j;
        }
        shown_n = applied;
    }

    if (rc == 0) {
        if (dry)
            fprintf(stderr, "Dry run: %u hunk%s would apply cleanly onto %.8s\n",
                    shown_n, shown_n == 1 ? "" : "s", ooid);
        else
            fprintf(stderr, "Backported %u hunk%s onto %.8s\n",
                    shown_n, shown_n == 1 ? "" : "s", ooid);
    }

    for (uint32_t i = 0; i < ngrp; i++) rename_map_free(&grps[i].rm);
    free(grps);
    for (uint32_t i = 0; i < nbf; i++) {
        free(bfs[i].eds);
        diff_result_free(&bfs[i].dr);
        ast_free(&bfs[i].ft);
        ast_free(&bfs[i].bt);
        free(bfs[i].fix_buf);
        free(bfs[i].base_buf);
    }
    free(bfs);
    for (uint32_t i = 0; i < nsp; i++) free(sps[i].text);
    free(sps);
    sv_free(&files);
    return rc;
}
