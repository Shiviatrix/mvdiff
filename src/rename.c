#define _POSIX_C_SOURCE 200809L

#include "rename.h"
#include "util.h"

#include <stdlib.h>
#include <string.h>

#define ARRAY_SIZE(a)  (sizeof(a) / sizeof((a)[0]))
#define MAX_BUCKET_LEN 16u
#define MAX_SKIP_LINES 3u
#define MIN_BLOCK_HITS 4u

static uint64_t h_bytes(uint64_t h, const void *buf, size_t n) {
    const unsigned char *p = buf;
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static uint64_t fmix64(uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

static bool id_s(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

static bool id_c(char c) {
    return id_s(c) || (c >= '0' && c <= '9');
}

#define chk_kw(s, n) is_code_kw((s), (n))
#define junk_line(s, n) is_junk_line((s), (n))
#define ws(c) is_ws(c)

static size_t eat_str(const char *s, size_t n, size_t i) {
    char q = s[i];
    size_t j = i + 1;
    bool esc = false;
    while (j < n) {
        if (esc) esc = false;
        else if (q != '`' && s[j] == '\\') esc = true;
        else if (s[j] == q) { j++; break; }
        j++;
    }
    return j;
}

// alpha-rename idents to positional slots 0,1,2... keeping kws/literals raw
uint64_t rename_alpha_hash(const char *s, size_t n) {
    uint64_t h = 14695981039346656037ULL;
    const char *sp[32];
    uint32_t sl[32];
    uint32_t ns = 0;

    size_t i = 0;
    while (i < n && ws(s[i])) i++;
    while (n > i && ws(s[n - 1])) n--;

    while (i < n) {
        if (ws(s[i])) { i++; continue; }
        if (i + 1 < n && s[i] == '/' && s[i + 1] == '/') break;
        if (i + 1 < n && s[i] == '/' && s[i + 1] == '*') {
            size_t j = i + 2;
            while (j + 1 < n && !(s[j] == '*' && s[j + 1] == '/')) j++;
            i = (j + 1 < n) ? j + 2 : n;
            continue;
        }
        if (s[i] == '"' || s[i] == '\'' || s[i] == '`') {
            size_t j = eat_str(s, n, i);
            unsigned char tag = 'S';
            h = h_bytes(h, &tag, 1);
            h = h_bytes(h, s + i, j - i);
            i = j;
            continue;
        }
        if (id_s(s[i])) {
            size_t j = i + 1;
            while (j < n && id_c(s[j])) j++;
            size_t tl = j - i;
            if (chk_kw(s + i, tl)) {
                unsigned char tag = 'K';
                h = h_bytes(h, &tag, 1);
                h = h_bytes(h, s + i, tl);
            } else {
                uint32_t idx = UINT32_MAX;
                for (uint32_t k = 0; k < ns; k++) {
                    if (sl[k] == tl && memcmp(sp[k], s + i, tl) == 0) {
                        idx = k;
                        break;
                    }
                }
                if (idx == UINT32_MAX) {
                    idx = ns;
                    if (ns < ARRAY_SIZE(sp)) {
                        sp[ns] = s + i;
                        sl[ns] = (uint32_t)tl;
                    }
                    ns++;
                }
                unsigned char tag = 'I';
                h = h_bytes(h, &tag, 1);
                h = h_bytes(h, &idx, sizeof(idx));
            }
            i = j;
            continue;
        }
        if (s[i] >= '0' && s[i] <= '9') {
            size_t j = i + 1;
            while (j < n && (id_c(s[j]) || s[j] == '.')) j++;
            unsigned char tag = 'N';
            h = h_bytes(h, &tag, 1);
            h = h_bytes(h, s + i, j - i);
            i = j;
            continue;
        }
        unsigned char tag = 'O';
        h = h_bytes(h, &tag, 1);
        h = h_bytes(h, s + i, 1);
        i++;
    }
    return fmix64(h);
}

typedef struct {
    uint32_t file;
    uint32_t line;
    uint32_t next;
} occ_t;

typedef struct {
    uint64_t ah;
    uint32_t head;
    uint32_t cnt;
    uint8_t  used;
} slot_t;

static bool ln_junk(const AstTree *t, uint32_t idx) {
    const LineRec *lr = &t->lines[idx];
    return junk_line(t->src + lr->byte_off, lr->byte_len);
}

static uint64_t ln_ah(const AstTree *t, uint32_t idx) {
    const LineRec *lr = &t->lines[idx];
    return rename_alpha_hash(t->src + lr->byte_off, lr->byte_len);
}

static uint32_t nxt_real(const AstTree *t, uint32_t pos, uint32_t lim) {
    while (pos < lim && ln_junk(t, pos)) pos++;
    return pos;
}

// greedy forward extend from (b0, d0), allow up to MAX_SKIP_LINES gap on each side
static void grow_blk(const AstTree *bt, const uint64_t *bah,
                     uint32_t b0, uint32_t bhi,
                     const AstTree *dt, uint32_t d0,
                     uint32_t *out_bhi, uint32_t *out_dhi,
                     uint32_t *out_hits, uint32_t *out_ex) {
    uint32_t lb = b0, ld = d0;
    uint32_t hits = 1u;
    uint32_t ex = (bt->lines[b0].norm_hash == dt->lines[d0].norm_hash) ? 1u : 0u;
    uint32_t cb = b0 + 1u;
    uint32_t cd = d0 + 1u;

    while (cb < bhi && cd < dt->line_cnt) {
        uint32_t bb = UINT32_MAX, bd = UINT32_MAX;
        uint32_t bc = UINT32_MAX;

        uint32_t nb = nxt_real(bt, cb, bhi);
        for (uint32_t sb = 0; sb <= MAX_SKIP_LINES && nb < bhi; sb++) {
            uint64_t h = bah[nb];
            uint32_t nd = nxt_real(dt, cd, dt->line_cnt);
            for (uint32_t sd = 0; sd <= MAX_SKIP_LINES && nd < dt->line_cnt; sd++) {
                uint32_t cost = sb + sd;
                if (cost < bc && ln_ah(dt, nd) == h) {
                    bc = cost;
                    bb = nb;
                    bd = nd;
                    if (cost == 0) break;
                }
                nd = nxt_real(dt, nd + 1u, dt->line_cnt);
            }
            if (bc == 0) break;
            nb = nxt_real(bt, nb + 1u, bhi);
        }

        if (bb == UINT32_MAX) break;
        hits++;
        if (bt->lines[bb].norm_hash == dt->lines[bd].norm_hash) ex++;
        lb = bb;
        ld = bd;
        cb = bb + 1u;
        cd = bd + 1u;
    }

    *out_bhi = lb + 1u;
    *out_dhi = ld + 1u;
    *out_hits = hits;
    *out_ex = ex;
}

bool rename_find_blocks(const AstTree *base_t, uint32_t b_lo, uint32_t b_hi,
                        const AstTree *dst_trees, uint32_t dst_cnt,
                        uint32_t exclude_file,
                        RenameSeg **out_segs, uint32_t *out_cnt) {
    *out_segs = NULL;
    *out_cnt = 0;
    if (!base_t || b_lo >= b_hi || !dst_trees || dst_cnt == 0) return true;
    if (b_hi > base_t->line_cnt) b_hi = base_t->line_cnt;

    uint32_t tot = 0;
    for (uint32_t f = 0; f < dst_cnt; f++) {
        if (f == exclude_file) continue;
        tot += dst_trees[f].line_cnt;
    }
    if (tot == 0) return true;

    uint32_t hcap = 64u;
    while (hcap < tot * 2u) hcap <<= 1;
    uint32_t mask = hcap - 1u;
    slot_t *ht = calloc(hcap, sizeof(*ht));
    occ_t *occs = malloc((size_t)(tot + 1u) * sizeof(*occs));
    uint64_t *bah = calloc(b_hi, sizeof(*bah));
    uint32_t cap = 8u;
    RenameSeg *segs = malloc((size_t)cap * sizeof(*segs));
    if (!ht || !occs || !bah || !segs) {
        free(segs); free(bah); free(occs); free(ht);
        return false;
    }

    uint32_t nocc = 1u; // 0 is sentinel
    for (uint32_t f = 0; f < dst_cnt; f++) {
        if (f == exclude_file) continue;
        const AstTree *dt = &dst_trees[f];
        for (uint32_t l = 0; l < dt->line_cnt; l++) {
            if (ln_junk(dt, l)) continue;
            uint64_t ah = ln_ah(dt, l);
            uint32_t idx = (uint32_t)ah & mask;
            while (ht[idx].used && ht[idx].ah != ah) idx = (idx + 1u) & mask;
            if (!ht[idx].used) {
                ht[idx].ah = ah;
                ht[idx].head = 0u;
                ht[idx].cnt = 0u;
                ht[idx].used = 1u;
            }
            occs[nocc].file = f;
            occs[nocc].line = l;
            occs[nocc].next = ht[idx].head;
            ht[idx].head = nocc++;
            ht[idx].cnt++;
        }
    }

    for (uint32_t b = b_lo; b < b_hi; b++) {
        if (!ln_junk(base_t, b)) bah[b] = ln_ah(base_t, b);
    }

    uint32_t cnt = 0;
    uint32_t b = b_lo;
    while (b < b_hi) {
        if (ln_junk(base_t, b)) { b++; continue; }
        uint64_t ah = bah[b];
        uint32_t idx = (uint32_t)ah & mask;
        while (ht[idx].used && ht[idx].ah != ah) idx = (idx + 1u) & mask;
        // ignore hot lines like "return 0;" or seeding gets quadratic
        if (!ht[idx].used || ht[idx].cnt > MAX_BUCKET_LEN) { b++; continue; }

        uint32_t bf = 0, bd0 = 0, bbhi = 0, bdhi = 0;
        uint32_t bhits = 0, bex = 0, shits = 0, sex = 0;
        for (uint32_t oi = ht[idx].head; oi != 0; oi = occs[oi].next) {
            uint32_t nbhi, ndhi, hits, ex;
            grow_blk(base_t, bah, b, b_hi, &dst_trees[occs[oi].file],
                     occs[oi].line, &nbhi, &ndhi, &hits, &ex);
            if (hits > bhits || (hits == bhits && ex > bex)) {
                if (bhits > 0 && (occs[oi].file != bf || occs[oi].line != bd0)) {
                    shits = bhits;
                    sex = bex;
                }
                bhits = hits;
                bex = ex;
                bf = occs[oi].file;
                bd0 = occs[oi].line;
                bbhi = nbhi;
                bdhi = ndhi;
            } else if ((occs[oi].file != bf || occs[oi].line != bd0) &&
                       (hits > shits || (hits == shits && ex > sex))) {
                shits = hits;
                sex = ex;
            }
        }

        // require clear gap over runner-up so identical sibling loops dont get guessed
        bool clear = (shits < MIN_BLOCK_HITS) ||
                     (bhits >= shits + 2u) ||
                     (bex == bhits && bex > sex);
        if (bhits >= MIN_BLOCK_HITS && clear) {
            // fprintf(stderr, "seg b=%u..%u f=%u d=%u..%u hits=%u\n", b, bbhi, bf, bd0, bdhi, bhits);
            if (cnt >= cap) {
                cap <<= 1;
                RenameSeg *tmp = realloc(segs, (size_t)cap * sizeof(*tmp));
                if (!tmp) {
                    free(segs); free(bah); free(occs); free(ht);
                    return false;
                }
                segs = tmp;
            }
            int16_t dind = (int16_t)((int32_t)dst_trees[bf].lines[bd0].indent -
                                     (int32_t)base_t->lines[b].indent);
            segs[cnt++] = (RenameSeg){
                b, bbhi, bf, bd0, bdhi, dind, bhits
            };
            b = bbhi;
        } else {
            b++;
        }
    }

    *out_segs = segs;
    *out_cnt = cnt;
    free(bah); free(occs); free(ht);
    return true;
}

typedef struct {
    const char *p;
    uint32_t    n;
    uint8_t     kind; // 1 = ident, 0 = everything else
} tok_t;

typedef struct {
    tok_t   *items;
    uint32_t cnt;
    uint32_t cap;
} tvec_t;

static bool tvec_add(tvec_t *tv, const char *p, uint32_t n, uint8_t kind) {
    if (tv->cnt >= tv->cap) {
        uint32_t ncap = tv->cap ? tv->cap << 1 : 32u;
        tok_t *tmp = realloc(tv->items, (size_t)ncap * sizeof(*tmp));
        if (!tmp) return false;
        tv->items = tmp;
        tv->cap = ncap;
    }
    tv->items[tv->cnt++] = (tok_t){ p, n, kind };
    return true;
}

static bool lex_ln(const char *s, size_t n, tvec_t *tv) {
    tv->cnt = 0;
    size_t i = 0;
    while (i < n) {
        if (ws(s[i])) { i++; continue; }
        if (i + 1 < n && s[i] == '/' && s[i + 1] == '/') break;
        if (i + 1 < n && s[i] == '/' && s[i + 1] == '*') {
            size_t j = i + 2;
            while (j + 1 < n && !(s[j] == '*' && s[j + 1] == '/')) j++;
            i = (j + 1 < n) ? j + 2 : n;
            continue;
        }
        if (s[i] == '"' || s[i] == '\'' || s[i] == '`') {
            size_t j = eat_str(s, n, i);
            if (!tvec_add(tv, s + i, (uint32_t)(j - i), 0)) return false;
            i = j;
            continue;
        }
        if (id_s(s[i])) {
            size_t j = i + 1;
            while (j < n && id_c(s[j])) j++;
            uint8_t k = chk_kw(s + i, j - i) ? 0u : 1u;
            if (!tvec_add(tv, s + i, (uint32_t)(j - i), k)) return false;
            i = j;
            continue;
        }
        if (s[i] >= '0' && s[i] <= '9') {
            size_t j = i + 1;
            while (j < n && (id_c(s[j]) || s[j] == '.')) j++;
            if (!tvec_add(tv, s + i, (uint32_t)(j - i), 0)) return false;
            i = j;
            continue;
        }
        if (!tvec_add(tv, s + i, 1u, 0)) return false;
        i++;
    }
    return true;
}

bool rename_maps_consistent(const RenameMap *a, const RenameMap *b) {
    if (!a || !b || a->ambiguous || b->ambiguous) return false;
    for (uint32_t i = 0; i < a->cnt; i++) {
        for (uint32_t j = 0; j < b->cnt; j++) {
            bool so = (strcmp(a->items[i].old_id, b->items[j].old_id) == 0);
            bool sn = (strcmp(a->items[i].new_id, b->items[j].new_id) == 0);
            if (so != sn) return false;
        }
    }
    return true;
}

void rename_map_free(RenameMap *rm) {
    if (!rm) return;
    for (uint32_t i = 0; i < rm->cnt; i++) {
        free(rm->items[i].old_id);
        free(rm->items[i].new_id);
    }
    free(rm->items);
    memset(rm, 0, sizeof(*rm));
}

static bool rm_put(RenameMap *rm, const char *op, uint32_t ol,
                   const char *np, uint32_t nl) {
    if (ol == nl && memcmp(op, np, ol) == 0) return true;
    for (uint32_t i = 0; i < rm->cnt; i++) {
        bool so = (strlen(rm->items[i].old_id) == ol && memcmp(rm->items[i].old_id, op, ol) == 0);
        bool sn = (strlen(rm->items[i].new_id) == nl && memcmp(rm->items[i].new_id, np, nl) == 0);
        if (so && sn) {
            rm->items[i].count++;
            return true;
        }
        if (so || sn) {
            rm->ambiguous = true;
            return true;
        }
    }
    if (rm->cnt >= rm->cap) {
        uint32_t ncap = rm->cap ? rm->cap << 1 : 8u;
        RenamePair *p = realloc(rm->items, (size_t)ncap * sizeof(*p));
        if (!p) return false;
        rm->items = p;
        rm->cap = ncap;
    }
    char *oc = malloc(ol + 1u);
    char *nc = malloc(nl + 1u);
    if (!oc || !nc) { free(oc); free(nc); return false; }
    memcpy(oc, op, ol); oc[ol] = '\0';
    memcpy(nc, np, nl); nc[nl] = '\0';
    rm->items[rm->cnt++] = (RenamePair){ oc, nc, 1u };
    return true;
}

typedef struct {
    char   **items;
    uint32_t cnt;
    uint32_t cap;
} idset_t;

static void ids_free(idset_t *s) {
    for (uint32_t i = 0; i < s->cnt; i++) free(s->items[i]);
    free(s->items);
    memset(s, 0, sizeof(*s));
}

static bool ids_put(idset_t *s, const char *p, uint32_t n) {
    for (uint32_t i = 0; i < s->cnt; i++) {
        if (strlen(s->items[i]) == n && memcmp(s->items[i], p, n) == 0) return true;
    }
    if (s->cnt >= s->cap) {
        uint32_t ncap = s->cap ? s->cap << 1 : 16u;
        char **tmp = realloc(s->items, (size_t)ncap * sizeof(*tmp));
        if (!tmp) return false;
        s->items = tmp;
        s->cap = ncap;
    }
    char *c = malloc(n + 1u);
    if (!c) return false;
    memcpy(c, p, n); c[n] = '\0';
    s->items[s->cnt++] = c;
    return true;
}

bool rename_extract_map(const AstTree *base_t, uint32_t b_lo, uint32_t b_hi,
                        const AstTree *dst_t, uint32_t d_lo, uint32_t d_hi,
                        RenameMap *out) {
    memset(out, 0, sizeof(*out));
    tvec_t tb = { 0 }, td = { 0 };
    idset_t keep = { 0 };
    bool ok = true;

    uint32_t di = d_lo;
    for (uint32_t bi = b_lo; bi < b_hi && bi < base_t->line_cnt && ok; bi++) {
        if (ln_junk(base_t, bi)) continue;
        uint64_t bah = ln_ah(base_t, bi);

        uint32_t m = UINT32_MAX;
        for (uint32_t dj = di; dj < d_hi && dj < dst_t->line_cnt && dj < di + 6u; dj++) {
            if (ln_junk(dst_t, dj)) continue;
            if (ln_ah(dst_t, dj) == bah) { m = dj; break; }
        }
        if (m == UINT32_MAX) continue;
        di = m + 1u;

        const LineRec *bl = &base_t->lines[bi];
        const LineRec *dl = &dst_t->lines[m];
        if (!lex_ln(base_t->src + bl->byte_off, bl->byte_len, &tb) ||
            !lex_ln(dst_t->src + dl->byte_off, dl->byte_len, &td)) {
            ok = false;
            break;
        }
        if (tb.cnt != td.cnt) continue;
        bool same = true;
        for (uint32_t k = 0; k < tb.cnt; k++) {
            if (tb.items[k].kind != td.items[k].kind) { same = false; break; }
            if (tb.items[k].kind == 0 &&
                (tb.items[k].n != td.items[k].n ||
                 memcmp(tb.items[k].p, td.items[k].p, tb.items[k].n) != 0)) {
                same = false;
                break;
            }
        }
        if (!same) continue;
        for (uint32_t k = 0; k < tb.cnt && ok; k++) {
            if (tb.items[k].kind != 1u) continue;
            if (tb.items[k].n == td.items[k].n &&
                memcmp(tb.items[k].p, td.items[k].p, tb.items[k].n) == 0) {
                ok = ids_put(&keep, tb.items[k].p, tb.items[k].n);
            } else {
                ok = rm_put(out, tb.items[k].p, tb.items[k].n,
                            td.items[k].p, td.items[k].n);
            }
        }
    }

    // bail if target collides with an ident we kept untouched
    if (ok && !out->ambiguous) {
        for (uint32_t i = 0; i < out->cnt; i++) {
            for (uint32_t j = 0; j < keep.cnt; j++) {
                if (strcmp(out->items[i].new_id, keep.items[j]) == 0) {
                    out->ambiguous = true;
                    break;
                }
            }
            if (out->ambiguous) break;
        }
    }

    ids_free(&keep);
    free(td.items);
    free(tb.items);
    if (!ok) rename_map_free(out);
    return ok;
}

static bool buf_cat(char **buf, size_t *len, size_t *cap, const char *s, size_t n) {
    if (n == 0) return true;
    if (*len + n + 1u > *cap) {
        size_t ncap = *cap ? *cap << 1 : 256u;
        while (ncap < *len + n + 1u) ncap <<= 1;
        char *p = realloc(*buf, ncap);
        if (!p) return false;
        *buf = p;
        *cap = ncap;
    }
    memcpy(*buf + *len, s, n);
    *len += n;
    (*buf)[*len] = '\0';
    return true;
}

// rewrite idents only outside comments/strings (incl rust r#"..."#)
bool rename_rewrite_text(const char *src, size_t len, const RenameMap *rm,
                         char **out_buf, size_t *out_len) {
    *out_buf = NULL;
    *out_len = 0;
    if (!rm || rm->cnt == 0 || rm->ambiguous) {
        char *c = malloc(len + 1u);
        if (!c) return false;
        if (len) memcpy(c, src, len);
        c[len] = '\0';
        *out_buf = c;
        *out_len = len;
        return true;
    }

    char *buf = NULL;
    size_t sz = 0, cap = 0, i = 0;
    bool lc = false, bc = false, esc = false, rraw = false;
    char q = 0;
    uint16_t nh = 0;

    while (i < len) {
        char c = src[i];
        char nx = (i + 1 < len) ? src[i + 1] : '\0';

        if (lc) {
            if (!buf_cat(&buf, &sz, &cap, &c, 1)) goto fail;
            if (c == '\n') lc = false;
            i++;
            continue;
        }
        if (bc) {
            if (c == '*' && nx == '/') {
                if (!buf_cat(&buf, &sz, &cap, "*/", 2)) goto fail;
                bc = false;
                i += 2;
            } else {
                if (!buf_cat(&buf, &sz, &cap, &c, 1)) goto fail;
                i++;
            }
            continue;
        }
        if (rraw) {
            if (c == '"') {
                uint16_t h = 0;
                while (h < nh && i + 1 + h < len && src[i + 1 + h] == '#') h++;
                if (h == nh) {
                    if (!buf_cat(&buf, &sz, &cap, src + i, (size_t)nh + 1u)) goto fail;
                    i += (size_t)nh + 1u;
                    rraw = false;
                    nh = 0;
                    continue;
                }
            }
            if (!buf_cat(&buf, &sz, &cap, &c, 1)) goto fail;
            i++;
            continue;
        }
        if (q) {
            if (!buf_cat(&buf, &sz, &cap, &c, 1)) goto fail;
            if (esc) esc = false;
            else if (q != '`' && c == '\\') esc = true;
            else if (c == q) q = 0;
            i++;
            continue;
        }

        if (c == '/' && nx == '/') {
            if (!buf_cat(&buf, &sz, &cap, "//", 2)) goto fail;
            lc = true; i += 2; continue;
        }
        if (c == '/' && nx == '*') {
            if (!buf_cat(&buf, &sz, &cap, "/*", 2)) goto fail;
            bc = true; i += 2; continue;
        }
        if (c == 'r' && (i == 0 || !id_c(src[i - 1]))) {
            size_t j = i + 1;
            uint16_t h = 0;
            while (j < len && src[j] == '#' && h < 256) { j++; h++; }
            if (j < len && src[j] == '"') {
                if (!buf_cat(&buf, &sz, &cap, src + i, (j - i) + 1u)) goto fail;
                i = j + 1u; rraw = true; nh = h; continue;
            }
        }
        if (c == '"' || c == '\'' || c == '`') {
            if (!buf_cat(&buf, &sz, &cap, &c, 1)) goto fail;
            q = c; esc = false; i++; continue;
        }
        if (id_s(c)) {
            size_t j = i + 1;
            while (j < len && id_c(src[j])) j++;
            size_t tl = j - i;
            const char *rep = NULL;
            for (uint32_t k = 0; k < rm->cnt; k++) {
                if (strlen(rm->items[k].old_id) == tl &&
                    memcmp(rm->items[k].old_id, src + i, tl) == 0) {
                    rep = rm->items[k].new_id;
                    break;
                }
            }
            const char *os = rep ? rep : src + i;
            size_t on = rep ? strlen(rep) : tl;
            if (!buf_cat(&buf, &sz, &cap, os, on)) goto fail;
            i = j;
            continue;
        }
        if (!buf_cat(&buf, &sz, &cap, &c, 1)) goto fail;
        i++;
    }

    if (!buf) {
        buf = malloc(1u);
        if (!buf) return false;
        buf[0] = '\0';
    }
    *out_buf = buf;
    *out_len = sz;
    return true;

fail:
    free(buf);
    return false;
}
