#include "diff.h"

#include <stdlib.h>
#include <string.h>

#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))

#define MIN_SEED_LINES 2
#define MIN_MOVE_LINES 4
#define MAX_GAP_LINES  16
#define MAX_DUP_PROBES 16
#define NODE_IDX_NONE  UINT32_MAX

static uint64_t sm64(uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

static uint64_t mix64(uint64_t a, uint64_t b) {
    return sm64(a ^ (b + 0x9e3779b97f4a7c15ULL + (a << 6) + (a >> 2)));
}

static bool add_op(DiffResult *res, DiffOp op) {
    if (res->op_cnt >= res->op_cap) {
        uint32_t cap = res->op_cap ? res->op_cap << 1 : 64;
        DiffOp *p = realloc(res->ops, (size_t)cap * sizeof(*p));
        if (!p) return false;
        res->ops = p;
        res->op_cap = cap;
    }
    res->ops[res->op_cnt++] = op;
    return true;
}

static bool add_in(DiffResult *res, InnerEdit ed) {
    if (res->inner_cnt >= res->inner_cap) {
        uint32_t cap = res->inner_cap ? res->inner_cap << 1 : 64;
        InnerEdit *p = realloc(res->inners, (size_t)cap * sizeof(*p));
        if (!p) return false;
        res->inners = p;
        res->inner_cap = cap;
    }
    res->inners[res->inner_cnt++] = ed;
    return true;
}

typedef struct {
    uint32_t *bit;
    uint32_t  n;
} SumBit;

static bool sbit_init(SumBit *b, uint32_t n) {
    b->n = n;
    b->bit = calloc((size_t)n + 1, sizeof(*b->bit));
    return b->bit != NULL;
}

static void sbit_free(SumBit *b) {
    free(b->bit);
    b->bit = NULL;
    b->n = 0;
}

static void sbit_add(SumBit *b, uint32_t idx, uint32_t delta) {
    for (uint32_t i = idx + 1u; i <= b->n; i += i & (~i + 1u)) {
        b->bit[i] += delta;
    }
}

static uint32_t sbit_pfx(const SumBit *b, uint32_t count) {
    uint32_t s = 0;
    for (uint32_t i = count; i > 0u; i -= i & (~i + 1u)) {
        s += b->bit[i];
    }
    return s;
}

static uint32_t sbit_rng(const SumBit *b, uint32_t lo, uint32_t hi) {
    if (lo >= hi) {
        return 0;
    }
    return sbit_pfx(b, hi) - sbit_pfx(b, lo);
}

/* max fenwick for weighted lis */

typedef struct {
    uint64_t weight;
    uint32_t idx;
} LisVal;

typedef struct {
    LisVal  *bit;
    uint32_t n;
} MaxBit;

static bool mbit_init(MaxBit *b, uint32_t n) {
    b->n = n;
    b->bit = malloc(((size_t)n + 1) * sizeof(*b->bit));
    if (!b->bit) return false;
    for (uint32_t i = 0; i <= n; i++) {
        b->bit[i].weight = 0;
        b->bit[i].idx = NODE_IDX_NONE;
    }
    return true;
}

static void mbit_free(MaxBit *b) {
    free(b->bit);
    b->bit = NULL;
    b->n = 0;
}

static void mbit_upd(MaxBit *b, uint32_t idx, LisVal val) {
    for (uint32_t i = idx + 1u; i <= b->n; i += i & (~i + 1u)) {
        if (val.weight > b->bit[i].weight) {
            b->bit[i] = val;
        }
    }
}

static LisVal mbit_qry(const MaxBit *b, uint32_t count) {
    LisVal best = { 0, NODE_IDX_NONE };
    for (uint32_t i = count; i > 0u; i -= i & (~i + 1u)) {
        if (b->bit[i].weight > best.weight) {
            best = b->bit[i];
        }
    }
    return best;
}

/* cartesian tree over equal norm_hash runs */

typedef struct {
    uint32_t lo;         /* inclusive start */
    uint32_t hi;         /* exclusive end */
    uint32_t run_lo;     /* this run start */
    uint32_t run_hi;     /* this run end */
    uint32_t left;       /* child or NODE_IDX_NONE */
    uint32_t right;      /* child or NODE_IDX_NONE */
    uint64_t prio;       /* heap prio shift invariant */
    uint64_t run_hash;   /* hash of run norm and len */
    uint64_t range_hash; /* bottom up subtree hash */
} CartNode;

typedef struct {
    CartNode *nodes;
    uint32_t  cnt;
    uint32_t  root;
} CartTree;

static void ct_free(CartTree *ct) {
    free(ct->nodes);
    ct->nodes = NULL;
    ct->cnt = 0;
    ct->root = NODE_IDX_NONE;
}

static bool ct_build(const AstTree *t, CartTree *ct) {
    memset(ct, 0, sizeof(*ct));
    ct->root = NODE_IDX_NONE;
    if (t->line_cnt == 0) {
        return true;
    }

    /* count runs of same norm_hash */
    uint32_t rcnt = 0;
    uint32_t i = 0;
    while (i < t->line_cnt) {
        uint64_t h = t->lines[i].norm_hash;
        uint32_t j = i + 1u;
        while (j < t->line_cnt && t->lines[j].norm_hash == h) {
            j++;
        }
        rcnt++;
        i = j;
    }

    CartNode *nodes = malloc((size_t)rcnt * sizeof(*nodes));
    uint32_t *stk = malloc((size_t)rcnt * sizeof(*stk));
    if (!nodes || !stk) {
        free(nodes);
        free(stk);
        return false;
    }

    /* fill run nodes */
    uint32_t r = 0;
    i = 0;
    while (i < t->line_cnt) {
        uint64_t h = t->lines[i].norm_hash;
        uint32_t j = i + 1u;
        while (j < t->line_cnt && t->lines[j].norm_hash == h) {
            j++;
        }
        uint32_t rlen = j - i;
        uint64_t rh = mix64(h, (uint64_t)rlen);
        CartNode *cn = &nodes[r];
        cn->lo = i;
        cn->hi = j;
        cn->run_lo = i;
        cn->run_hi = j;
        cn->left = NODE_IDX_NONE;
        cn->right = NODE_IDX_NONE;
        cn->run_hash = rh;
        cn->prio = sm64(rh);
        cn->range_hash = rh;
        r++;
        i = j;
    }

    /* monotonic stack cartesian build */
    uint32_t sp = 0;
    for (uint32_t k = 0; k < rcnt; k++) {
        uint32_t last = NODE_IDX_NONE;
        while (sp > 0u && nodes[stk[sp - 1u]].prio < nodes[k].prio) {
            last = stk[--sp];
        }
        nodes[k].left = last;
        if (sp > 0u) {
            nodes[stk[sp - 1u]].right = k;
        }
        stk[sp++] = k;
    }
    uint32_t root = stk[0];

    /* iterative postorder for lo hi range_hash */
    uint8_t *vis = calloc((size_t)rcnt, sizeof(*vis));
    if (!vis) {
        free(nodes);
        free(stk);
        return false;
    }

    sp = 0;
    stk[sp++] = root;
    while (sp > 0u) {
        uint32_t u = stk[sp - 1u];
        if (!vis[u]) {
            vis[u] = 1;
            if (nodes[u].right != NODE_IDX_NONE) {
                stk[sp++] = nodes[u].right;
            }
            if (nodes[u].left != NODE_IDX_NONE) {
                stk[sp++] = nodes[u].left;
            }
        } else {
            sp--;
            uint32_t lc = nodes[u].left;
            uint32_t rc = nodes[u].right;
            uint64_t lh = 0x13579bdf2468ace0ULL;
            uint64_t rh = 0xfedcba9876543210ULL;
            if (lc != NODE_IDX_NONE) {
                nodes[u].lo = nodes[lc].lo;
                lh = nodes[lc].range_hash;
            }
            if (rc != NODE_IDX_NONE) {
                nodes[u].hi = nodes[rc].hi;
                rh = nodes[rc].range_hash;
            }
            nodes[u].range_hash = mix64(lh, mix64(nodes[u].run_hash, rh));
        }
    }

    free(vis);
    free(stk);
    ct->nodes = nodes;
    ct->cnt = rcnt;
    ct->root = root;
    return true;
}

/* open-addr index for old subtrees + pivot runs */

typedef struct {
    uint64_t hash;
    uint32_t span;
    uint32_t head; /* chain head or NODE_IDX_NONE */
} HtBucket;

typedef struct {
    HtBucket *buckets;
    uint32_t  mask;
    uint32_t *nxt; /* len old_ct cnt */
} SubtreeIndex;

static void idx_free(SubtreeIndex *idx) {
    free(idx->buckets);
    free(idx->nxt);
    idx->buckets = NULL;
    idx->nxt = NULL;
    idx->mask = 0;
}

static bool idx_build(const CartTree *ct, SubtreeIndex *idx) {
    memset(idx, 0, sizeof(*idx));
    if (ct->cnt == 0) {
        return true;
    }

    /* 4x cap pow2 for subtrees plus pivot runs */
    uint32_t cap = 64u;
    while (cap < ct->cnt * 4u) cap <<= 1;
    HtBucket *buckets = malloc((size_t)cap * sizeof(*buckets));
    /* first half full subtree second half pivot run only */
    uint32_t *nxt = malloc((size_t)ct->cnt * 2 * sizeof(*nxt));
    if (!buckets || !nxt) {
        free(buckets);
        free(nxt);
        return false;
    }
    for (uint32_t i = 0; i < cap; i++) {
        buckets[i].head = NODE_IDX_NONE;
    }
    for (uint32_t i = 0; i < ct->cnt * 2u; i++) {
        nxt[i] = NODE_IDX_NONE;
    }

    uint32_t mask = cap - 1u;
    for (uint32_t u = 0; u < ct->cnt; u++) {
        /* full subtree */
        uint32_t span = ct->nodes[u].hi - ct->nodes[u].lo;
        if (span >= MIN_SEED_LINES) {
            uint64_t h = ct->nodes[u].range_hash;
            uint32_t slot = (uint32_t)(mix64(h, (uint64_t)span) & mask);
            for (;;) {
                if (buckets[slot].head == NODE_IDX_NONE) {
                    buckets[slot].hash = h;
                    buckets[slot].span = span;
                    buckets[slot].head = u;
                    break;
                }
                if (buckets[slot].hash == h && buckets[slot].span == span) {
                    nxt[u] = buckets[slot].head;
                    buckets[slot].head = u;
                    break;
                }
                slot = (slot + 1u) & mask;
            }
        }

        /* pivot run so big runs still match after subtree edit */
        uint32_t rspan = ct->nodes[u].run_hi - ct->nodes[u].run_lo;
        if (rspan >= MIN_SEED_LINES && rspan != span) {
            uint32_t entry = ct->cnt + u;
            uint64_t rh = mix64(ct->nodes[u].run_hash, 0x517cc1b727220a95ULL);
            uint32_t slot = (uint32_t)(mix64(rh, (uint64_t)rspan) & mask);
            for (;;) {
                if (buckets[slot].head == NODE_IDX_NONE) {
                    buckets[slot].hash = rh;
                    buckets[slot].span = rspan;
                    buckets[slot].head = entry;
                    break;
                }
                if (buckets[slot].hash == rh && buckets[slot].span == rspan) {
                    nxt[entry] = buckets[slot].head;
                    buckets[slot].head = entry;
                    break;
                }
                slot = (slot + 1u) & mask;
            }
        }
    }

    idx->buckets = buckets;
    idx->mask = mask;
    idx->nxt = nxt;
    return true;
}

static uint32_t idx_get(const SubtreeIndex *idx, uint64_t hash, uint32_t span) {
    if (!idx->buckets) {
        return NODE_IDX_NONE;
    }
    uint32_t slot = (uint32_t)(mix64(hash, (uint64_t)span) & idx->mask);
    for (;;) {
        if (idx->buckets[slot].head == NODE_IDX_NONE) {
            return NODE_IDX_NONE;
        }
        if (idx->buckets[slot].hash == hash && idx->buckets[slot].span == span) {
            return idx->buckets[slot].head;
        }
        slot = (slot + 1u) & idx->mask;
    }
}



typedef struct {
    uint32_t o_lo, o_hi;
    uint32_t n_lo, n_hi;
} MatchSpan;

typedef struct {
    MatchSpan *data;
    uint32_t   cnt;
    uint32_t   cap;
} SpanVec;

static bool add_span(SpanVec *v, MatchSpan s) {
    if (v->cnt >= v->cap) {
        uint32_t cap = v->cap ? v->cap << 1 : 64;
        MatchSpan *p = realloc(v->data, (size_t)cap * sizeof(*p));
        if (!p) return false;
        v->data = p;
        v->cap = cap;
    }
    v->data[v->cnt++] = s;
    return true;
}

static bool chk_norm_eq(const AstTree *old_t, uint32_t o_lo,
                             const AstTree *new_t, uint32_t n_lo,
                             uint32_t len) {
    for (uint32_t k = 0; k < len; k++) {
        if (old_t->lines[o_lo + k].norm_hash != new_t->lines[n_lo + k].norm_hash) {
            return false;
        }
    }
    return true;
}

static bool is_ws_ln(const AstTree *t, uint32_t lid) {
    return t->lines[lid].trim_len == 0;
}

static int16_t calc_dind(const AstTree *old_t, uint32_t o_start, uint32_t o_len,
                                    const AstTree *new_t, uint32_t n_start, uint32_t n_len) {
    uint32_t o_idx = o_start;
    uint32_t n_idx = n_start;
    for (uint32_t k = 0; k < o_len; k++) {
        if (!is_ws_ln(old_t, o_start + k)) {
            o_idx = o_start + k;
            break;
        }
    }
    for (uint32_t k = 0; k < n_len; k++) {
        if (!is_ws_ln(new_t, n_start + k)) {
            n_idx = n_start + k;
            break;
        }
    }
    int32_t d = (int32_t)new_t->lines[n_idx].indent - (int32_t)old_t->lines[o_idx].indent;
    if (d > INT16_MAX) {
        return INT16_MAX;
    }
    if (d < INT16_MIN) {
        return INT16_MIN;
    }
    return (int16_t)d;
}

typedef struct {
    uint32_t o_start, o_len;
    uint32_t n_start, n_len;
    uint32_t matched_lines;
    uint32_t inner_start;
    uint32_t inner_cnt;
    uint8_t  is_keep;
} BlockMatch;

typedef struct {
    BlockMatch *data;
    uint32_t    cnt;
    uint32_t    cap;
} BlockVec;

static bool add_blk(BlockVec *v, BlockMatch bm) {
    if (v->cnt >= v->cap) {
        uint32_t new_cap = v->cap ? v->cap << 1 : 64u;
        BlockMatch *p = realloc(v->data, (size_t)new_cap * sizeof(*p));
        if (!p) return false;
        v->data = p;
        v->cap = new_cap;
    }
    v->data[v->cnt++] = bm;
    return true;
}

/* gap cleanup: 8x8 lcs then patience */

typedef struct {
    uint64_t hash;
    uint32_t old_pos;
    uint32_t old_cnt;
    uint32_t new_pos;
    uint32_t new_cnt;
} PatBucket;

typedef struct {
    uint32_t o_pos;
    uint32_t n_pos;
} AnchorPair;

static bool gap_tiny(const AstTree *old_t, const AstTree *new_t,
                            uint32_t o_lo, uint32_t o_hi,
                            uint32_t n_lo, uint32_t n_hi,
                            uint8_t *oused, uint8_t *nused,
                            SumBit *obit, SpanVec *ospans) {
    uint32_t o_ids[8], n_ids[8];
    uint32_t oc = 0, nc = 0;

    for (uint32_t o = o_lo; o < o_hi; o++) {
        if (!oused[o]) {
            o_ids[oc++] = o;
        }
    }
    for (uint32_t n = n_lo; n < n_hi; n++) {
        if (!nused[n]) {
            n_ids[nc++] = n;
        }
    }
    if (oc == 0u || nc == 0u) {
        return true;
    }

    uint8_t dp[9][9];
    memset(dp, 0, sizeof(dp));
    for (int i = (int)oc - 1; i >= 0; i--) {
        uint64_t oh = old_t->lines[o_ids[i]].norm_hash;
        for (int j = (int)nc - 1; j >= 0; j--) {
            if (oh == new_t->lines[n_ids[j]].norm_hash) {
                dp[i][j] = (uint8_t)(dp[i + 1][j + 1] + 1u);
            } else {
                dp[i][j] = (dp[i + 1][j] >= dp[i][j + 1]) ? dp[i + 1][j] : dp[i][j + 1];
            }
        }
    }

    uint32_t i = 0, j = 0;
    bool in_run = false;
    MatchSpan cur = { 0, 0, 0, 0 };

    while (i < oc && j < nc) {
        if (old_t->lines[o_ids[i]].norm_hash == new_t->lines[n_ids[j]].norm_hash) {
            uint32_t oid = o_ids[i];
            uint32_t nid = n_ids[j];
            oused[oid] = 1;
            nused[nid] = 1;
            sbit_add(obit, oid, 1u);
            if (in_run && oid == cur.o_hi && nid == cur.n_hi) {
                cur.o_hi++;
                cur.n_hi++;
            } else {
                if (in_run && !add_span(ospans, cur)) {
                    return false;
                }
                cur.o_lo = oid;
                cur.o_hi = oid + 1u;
                cur.n_lo = nid;
                cur.n_hi = nid + 1u;
                in_run = true;
            }
            i++;
            j++;
        } else if (dp[i + 1][j] >= dp[i][j + 1]) {
            i++;
        } else {
            j++;
        }
    }

    if (in_run && !add_span(ospans, cur)) {
        return false;
    }
    return true;
}

static bool fill_gap(const AstTree *old_t, const AstTree *new_t,
                       uint32_t o_lo, uint32_t o_hi,
                       uint32_t n_lo, uint32_t n_hi,
                       uint8_t *oused, uint8_t *nused,
                       SumBit *obit, SpanVec *ospans) {
    if (o_lo >= o_hi || n_lo >= n_hi) {
        return true;
    }

    uint32_t o_gap = o_hi - o_lo;
    uint32_t n_gap = n_hi - n_lo;

    /* tiny gap skip alloc */
    if (o_gap <= 8u && n_gap <= 8u) {
        // fprintf(stderr, "refine_gap_tiny: o=%u n=%u\n", o_gap, n_gap);
        return gap_tiny(old_t, new_t, o_lo, o_hi, n_lo, n_hi,
                               oused, nused, obit, ospans);
    }

    /* skip huge old jump for tiny new gap */
    if (o_gap > 2u * n_gap + 64u || n_gap > 2u * o_gap + 64u) {
        return true;
    }

    /* count free old lines before alloc */
    uint32_t o_free = 0;
    for (uint32_t o = o_lo; o < o_hi; o++) {
        if (!oused[o]) {
            o_free++;
        }
    }
    if (o_free == 0u) {
        return true;
    }

    uint32_t cap = 64u;
    while (cap < o_free << 1) cap <<= 1;
    uint32_t mask = cap - 1u;
    PatBucket *ht = calloc((size_t)cap, sizeof(*ht));
    if (!ht) {
        return false;
    }

    bool ok = false;
    AnchorPair *anchors = NULL;
    uint32_t *tails = NULL;
    uint32_t *tail_idx = NULL;
    uint32_t *prev = NULL;
    uint32_t *sel = NULL;

    /* put free old lines in table */
    for (uint32_t o = o_lo; o < o_hi; o++) {
        if (oused[o]) {
            continue;
        }
        uint64_t h = old_t->lines[o].norm_hash;
        uint32_t slot = (uint32_t)(sm64(h) & mask);
        for (;;) {
            if (ht[slot].old_cnt == 0u) {
                ht[slot].hash = h;
                ht[slot].old_pos = o;
                ht[slot].old_cnt = 1u;
                break;
            }
            if (ht[slot].hash == h) {
                ht[slot].old_cnt++;
                break;
            }
            slot = (slot + 1u) & mask;
        }
    }

    /* count new lines hitting uniq old lines */
    uint32_t ucap = 0;
    for (uint32_t n = n_lo; n < n_hi; n++) {
        if (nused[n]) {
            continue;
        }
        uint64_t h = new_t->lines[n].norm_hash;
        uint32_t slot = (uint32_t)(sm64(h) & mask);
        for (;;) {
            if (ht[slot].old_cnt == 0u) {
                break;
            }
            if (ht[slot].hash == h) {
                if (ht[slot].old_cnt == 1u) {
                    ht[slot].new_cnt++;
                    if (ht[slot].new_cnt == 1u) {
                        ht[slot].new_pos = n;
                        ucap++;
                    }
                }
                break;
            }
            slot = (slot + 1u) & mask;
        }
    }

    if (ucap == 0u) {
        ok = true;
        goto gap_cleanup;
    }

    /* grab unique anchors in new order */
    anchors = malloc((size_t)ucap * sizeof(*anchors));
    if (!anchors) {
        goto gap_cleanup;
    }
    uint32_t acnt = 0;
    for (uint32_t n = n_lo; n < n_hi; n++) {
        if (nused[n]) {
            continue;
        }
        uint64_t h = new_t->lines[n].norm_hash;
        uint32_t slot = (uint32_t)(sm64(h) & mask);
        for (;;) {
            if (ht[slot].old_cnt == 0u) {
                break;
            }
            if (ht[slot].hash == h) {
                if (ht[slot].old_cnt == 1u && ht[slot].new_cnt == 1u) {
                    anchors[acnt++] = (AnchorPair){ ht[slot].old_pos, n };
                }
                break;
            }
            slot = (slot + 1u) & mask;
        }
    }

    if (acnt == 0u) {
        ok = true;
        goto gap_cleanup;
    }

    /* patience lis on old pos */
    tails = malloc((size_t)acnt * sizeof(*tails));
    tail_idx = malloc((size_t)acnt * sizeof(*tail_idx));
    prev = malloc((size_t)acnt * sizeof(*prev));
    sel = malloc((size_t)acnt * sizeof(*sel));
    if (!tails || !tail_idx || !prev || !sel) {
        goto gap_cleanup;
    }

    uint32_t llen = 0;
    for (uint32_t i = 0; i < acnt; i++) {
        uint32_t val = anchors[i].o_pos;
        uint32_t lo = 0, hi = llen;
        while (lo < hi) {
            uint32_t mid = lo + (hi - lo) / 2u;
            if (tails[mid] < val) {
                lo = mid + 1u;
            } else {
                hi = mid;
            }
        }
        tails[lo] = val;
        tail_idx[lo] = i;
        prev[i] = (lo > 0u) ? tail_idx[lo - 1u] : NODE_IDX_NONE;
        if (lo == llen) {
            llen++;
        }
    }

    uint32_t scnt = 0;
    for (uint32_t cur_i = tail_idx[llen - 1u]; cur_i != NODE_IDX_NONE; cur_i = prev[cur_i]) {
        sel[scnt++] = cur_i;
    }
    /* flip sel so new order goes up */
    for (uint32_t a = 0, b = scnt - 1u; a < b; a++, b--) {
        uint32_t tmp = sel[a];
        sel[a] = sel[b];
        sel[b] = tmp;
    }

    /* grow anchor without crossing neighbors */
    uint32_t ofl = o_lo;
    uint32_t nfl = n_lo;
    for (uint32_t s = 0; s < scnt; s++) {
        AnchorPair ap = anchors[sel[s]];
        uint32_t ocl = (s + 1u < scnt) ? anchors[sel[s + 1u]].o_pos : o_hi;
        uint32_t ncl = (s + 1u < scnt) ? anchors[sel[s + 1u]].n_pos : n_hi;

        if (oused[ap.o_pos] || nused[ap.n_pos]) {
            continue;
        }
        uint32_t so_lo = ap.o_pos, so_hi = ap.o_pos + 1u;
        uint32_t sn_lo = ap.n_pos, sn_hi = ap.n_pos + 1u;

        oused[so_lo] = 1;
        nused[sn_lo] = 1;
        sbit_add(obit, so_lo, 1u);

        while (so_lo > ofl && sn_lo > nfl &&
               !oused[so_lo - 1u] && !nused[sn_lo - 1u] &&
               old_t->lines[so_lo - 1u].norm_hash == new_t->lines[sn_lo - 1u].norm_hash) {
            so_lo--;
            sn_lo--;
            oused[so_lo] = 1;
            nused[sn_lo] = 1;
            sbit_add(obit, so_lo, 1u);
        }
        while (so_hi < ocl && sn_hi < ncl &&
               !oused[so_hi] && !nused[sn_hi] &&
               old_t->lines[so_hi].norm_hash == new_t->lines[sn_hi].norm_hash) {
            oused[so_hi] = 1;
            nused[sn_hi] = 1;
            sbit_add(obit, so_hi, 1u);
            so_hi++;
            sn_hi++;
        }

        MatchSpan ms = { so_lo, so_hi, sn_lo, sn_hi };
        if (!add_span(ospans, ms)) {
            goto gap_cleanup;
        }
        ofl = so_hi;
        nfl = sn_hi;
    }

    ok = true;

gap_cleanup:
    free(sel);
    free(prev);
    free(tail_idx);
    free(tails);
    free(anchors);
    free(ht);
    return ok;
}

/* qsort ctx for old_start compression */
static const BlockMatch *g_blks = NULL;

static int cmp_blk_o(const void *a, const void *b) {
    uint32_t ia = *(const uint32_t *)a;
    uint32_t ib = *(const uint32_t *)b;
    uint32_t oa = g_blks[ia].o_start;
    uint32_t ob = g_blks[ib].o_start;
    if (oa < ob) return -1;
    if (oa > ob) return 1;
    return 0;
}



typedef struct {
    uint32_t start;
    uint32_t len;
    uint64_t norm_hash;
} AstBlkSpan;

typedef struct {
    AstBlkSpan *data;
    uint32_t    cnt;
    uint32_t    cap;
} AstBlkVec;

static bool add_ablk(AstBlkVec *v, AstBlkSpan s) {
    if (v->cnt >= v->cap) {
        uint32_t cap = v->cap ? v->cap << 1 : 64;
        AstBlkSpan *p = realloc(v->data, (size_t)cap * sizeof(*p));
        if (!p) return false;
        v->data = p;
        v->cap = cap;
    }
    v->data[v->cnt++] = s;
    return true;
}

/* preorder collect block spans from btree */
static bool grab_ast_blks(const AstTree *t, AstBlkVec *out) {
    if (!t || t->root_block == NODE_NONE || t->node_cnt <= 1) return true;
    typedef struct {
        NodeId   id;
        uint32_t line_off;
    } BFrame;
    uint32_t scap = t->node_cnt + 16;
    BFrame *stk = malloc((size_t)scap * sizeof(*stk));
    if (!stk) return false;

    uint32_t sp = 0;
    stk[sp++] = (BFrame){ t->root_block, 0 };
    bool ok = true;

    while (sp > 0) {
        BFrame fr = stk[--sp];
        const AstNode *n = &t->nodes[fr.id];
        switch (n->kind) {
        case NODE_BLOCK: {
            if (fr.id != t->root_block && n->total_lines >= MIN_MOVE_LINES) {
                if (!add_ablk(out, (AstBlkSpan){ fr.line_off, n->total_lines, n->norm_hash })) {
                    ok = false;
                    goto done;
                }
            }
            if (n->u.block.body_root != NODE_NONE) {
                uint32_t off = fr.line_off + (n->u.block.open_line != LINE_NONE ? 1 : 0);
                stk[sp++] = (BFrame){ n->u.block.body_root, off };
            }
            break;
        }
        case NODE_INTERNAL: {
            uint32_t off = fr.line_off;
            uint32_t base = sp;
            for (uint8_t i = 0; i < n->count; i++) {
                stk[sp++] = (BFrame){ n->u.internal.children[i], off };
                off += n->u.internal.child_lines[i];
            }
            /* reverse pushed slice so left child pops first */
            if (sp > base) {
                for (uint32_t a = base, b = sp - 1; a < b; a++, b--) {
                    BFrame tmp = stk[a];
                    stk[a] = stk[b];
                    stk[b] = tmp;
                }
            }
            break;
        }
        case NODE_LEAF: {
            uint32_t off = fr.line_off;
            uint32_t base = sp;
            for (uint8_t i = 0; i < n->count; i++) {
                LeafItem it = n->u.leaf.items[i];
                if (it.kind == ITEM_BLOCK) {
                    stk[sp++] = (BFrame){ it.id, off };
                    off += t->nodes[it.id].total_lines;
                } else {
                    off += 1;
                }
            }
            if (sp > base) {
                for (uint32_t a = base, b = sp - 1; a < b; a++, b--) {
                    BFrame tmp = stk[a];
                    stk[a] = stk[b];
                    stk[b] = tmp;
                }
            }
            break;
        }
        default:
            break;
        }
    }

done:
    free(stk);
    return ok;
}

static int cmp_span_n(const void *a, const void *b) {
    const MatchSpan *sa = a;
    const MatchSpan *sb = b;
    if (sa->n_lo < sb->n_lo) return -1;
    if (sa->n_lo > sb->n_lo) return 1;
    return 0;
}

static bool s0_match_blks(const AstTree *old_t, const AstTree *new_t,
                                    uint8_t *oused, uint8_t *nused,
                                    SumBit *obit, SumBit *nbit,
                                    SpanVec *spans) {
    AstBlkVec ob = { 0 }, nb = { 0 };
    HtBucket *ht = NULL;
    uint32_t *next = NULL;
    bool ok = false;

    if (!grab_ast_blks(old_t, &ob) || !grab_ast_blks(new_t, &nb)) goto done;
    if (!ob.cnt || !nb.cnt) {
        ok = true;
        goto done;
    }

    uint32_t cap = 64;
    while (cap < ob.cnt * 2) cap <<= 1;
    uint32_t mask = cap - 1;
    ht = malloc((size_t)cap * sizeof(*ht));
    next = malloc((size_t)ob.cnt * sizeof(*next));
    if (!ht || !next) goto done;
    for (uint32_t i = 0; i < cap; i++) ht[i].head = NODE_IDX_NONE;
    for (uint32_t i = 0; i < ob.cnt; i++) next[i] = NODE_IDX_NONE;

    for (uint32_t i = 0; i < ob.cnt; i++) {
        uint64_t h = ob.data[i].norm_hash;
        uint32_t len = ob.data[i].len;
        uint32_t slot = (uint32_t)(mix64(h, len) & mask);
        for (;;) {
            if (ht[slot].head == NODE_IDX_NONE) {
                ht[slot] = (HtBucket){ h, len, i };
                break;
            }
            if (ht[slot].hash == h && ht[slot].span == len) {
                next[i] = ht[slot].head;
                ht[slot].head = i;
                break;
            }
            slot = (slot + 1) & mask;
        }
    }

    uint32_t prev_o = 0;
    for (uint32_t i = 0; i < nb.cnt; i++) {
        AstBlkSpan bs = nb.data[i];
        if (sbit_rng(nbit, bs.start, bs.start + bs.len) != 0) continue;

        uint32_t slot = (uint32_t)(mix64(bs.norm_hash, bs.len) & mask);
        uint32_t cand = NODE_IDX_NONE;
        for (;;) {
            if (ht[slot].head == NODE_IDX_NONE) break;
            if (ht[slot].hash == bs.norm_hash && ht[slot].span == bs.len) {
                cand = ht[slot].head;
                break;
            }
            slot = (slot + 1) & mask;
        }

        uint32_t best = NODE_IDX_NONE;
        uint32_t bdist = UINT32_MAX;
        uint32_t probes = 0;
        while (cand != NODE_IDX_NONE && probes < MAX_DUP_PROBES) {
            probes++;
            AstBlkSpan os = ob.data[cand];
            if (sbit_rng(obit, os.start, os.start + os.len) == 0) {
                uint32_t dist = (os.start >= prev_o) ? (os.start - prev_o) : (prev_o - os.start);
                if (dist < bdist) {
                    bdist = dist;
                    best = cand;
                    if (!dist) break;
                }
            }
            cand = next[cand];
        }

        if (best != NODE_IDX_NONE) {
            AstBlkSpan os = ob.data[best];
            if (chk_norm_eq(old_t, os.start, new_t, bs.start, bs.len)) {
                for (uint32_t k = 0; k < bs.len; k++) {
                    oused[os.start + k] = 1;
                    nused[bs.start + k] = 1;
                    sbit_add(obit, os.start + k, 1);
                    sbit_add(nbit, bs.start + k, 1);
                }
                if (!add_span(spans, (MatchSpan){ os.start, os.start + os.len,
                                                   bs.start, bs.start + bs.len }))
                    goto done;
                prev_o = os.start + os.len;
            }
        }
    }

    ok = true;

done:
    free(next);
    free(ht);
    free(nb.data);
    free(ob.data);
    return ok;
}

bool ast_diff(const AstTree *old_t, const AstTree *new_t, DiffResult *out) {
    if (!old_t || !new_t || !out) {
        return false;
    }
    memset(out, 0, sizeof(*out));

    uint32_t o_cnt = old_t->line_cnt;
    uint32_t n_cnt = new_t->line_cnt;

    /* empty fast path */
    if (o_cnt == 0 && n_cnt == 0) {
        return true;
    }
    if (o_cnt == 0) {
        DiffOp op = { DIFF_INSERT, 0, 0, 0, n_cnt, 0, 0, 0, 0 };
        out->inserted_lines = n_cnt;
        return add_op(out, op);
    }
    if (n_cnt == 0) {
        DiffOp op = { DIFF_DELETE, 0, o_cnt, 0, 0, 0, 0, 0, 0 };
        out->deleted_lines = o_cnt;
        return add_op(out, op);
    }

    /* identical norm hashes fast path */
    if (o_cnt == n_cnt &&
        old_t->nodes[old_t->root_block].norm_hash == new_t->nodes[new_t->root_block].norm_hash &&
        chk_norm_eq(old_t, 0, new_t, 0, o_cnt)) {
        int16_t di = calc_dind(old_t, 0, o_cnt, new_t, 0, n_cnt);
        DiffOp op = { DIFF_KEEP, 0, o_cnt, 0, n_cnt, di, o_cnt, 0, 0 };
        out->kept_lines = o_cnt;
        return add_op(out, op);
    }

    CartTree oct = { 0 }, nct = { 0 };
    SubtreeIndex idx = { 0 };
    SumBit obit = { 0 }, nbit = { 0 };
    uint8_t *oused = NULL;
    uint8_t *nused = NULL;
    SpanVec spans = { 0 };
    BlockVec blocks = { 0 };
    uint32_t *order = NULL;
    uint32_t *rank = NULL;
    uint32_t *prv = NULL;
    MaxBit mbit = { 0 };
    bool ok = false;

    if (!sbit_init(&obit, o_cnt) || !sbit_init(&nbit, n_cnt)) {
        goto cleanup;
    }

    oused = calloc(o_cnt, 1);
    nused = calloc(n_cnt, 1);
    if (!oused || !nused) {
        goto cleanup;
    }

    /* stage 0: exact block merkle match off ast */
    if (!s0_match_blks(old_t, new_t, oused, nused, &obit, &nbit, &spans)) {
        goto cleanup;
    }

    if (!ct_build(old_t, &oct) || !ct_build(new_t, &nct)) {
        goto cleanup;
    }
    if (!idx_build(&oct, &idx)) {
        goto cleanup;
    }
    // fprintf(stderr, "cart split: old=%u new=%u stage0=%u\n", old_ct.cnt, new_ct.cnt, spans.cnt);
#if 0
    /* old linear scan fallback way too slow past 10k lines */
    scan_spans_linear(old_t, new_t, oused, nused, &spans);
#endif

    /* top-down split new cartesian tree, ascending new_lo */
    typedef struct {
        uint32_t node;
        uint8_t  ronly;
    } SplitFrame;

    SplitFrame *sstk = malloc((size_t)nct.cnt * 2 * sizeof(*sstk));
    if (!sstk) {
        goto cleanup;
    }

    uint32_t sp = 0;
    uint32_t prev_o = 0;
    sstk[sp++] = (SplitFrame){ nct.root, 0 };

    while (sp > 0u) {
        SplitFrame fr = sstk[--sp];
        uint32_t nu = fr.node;
        const CartNode *nn = &nct.nodes[nu];
        uint32_t n_lo = fr.ronly ? nn->run_lo : nn->lo;
        uint32_t n_hi = fr.ronly ? nn->run_hi : nn->hi;
        uint32_t span = n_hi - n_lo;

        uint32_t ncov = sbit_rng(&nbit, n_lo, n_hi);
        if (ncov == span) {
            continue;
        }

        uint32_t best_e = NODE_IDX_NONE;
        if (ncov == 0 && span >= MIN_SEED_LINES) {
            uint64_t qhash = fr.ronly
                                 ? mix64(nn->run_hash, 0x517cc1b727220a95ULL)
                                 : nn->range_hash;
            uint32_t cand = idx_get(&idx, qhash, span);
            uint32_t bdist = UINT32_MAX;
            uint32_t probes = 0;
            while (cand != NODE_IDX_NONE && probes < MAX_DUP_PROBES) {
                probes++;
                bool c_run = (cand >= oct.cnt);
                const CartNode *on = &oct.nodes[c_run ? (cand - oct.cnt) : cand];
                uint32_t c_lo = c_run ? on->run_lo : on->lo;
                uint32_t c_hi = c_run ? on->run_hi : on->hi;
                if (sbit_rng(&obit, c_lo, c_hi) == 0u) {
                    if (old_t->lines[c_lo].norm_hash == new_t->lines[n_lo].norm_hash &&
                        old_t->lines[c_hi - 1u].norm_hash == new_t->lines[n_hi - 1u].norm_hash) {
                        uint32_t dist = (c_lo >= prev_o)
                                            ? (c_lo - prev_o)
                                            : (prev_o - c_lo);
                        if (dist < bdist) {
                            bdist = dist;
                            best_e = cand;
                            if (dist == 0u) {
                                break;
                            }
                        }
                    }
                }
                cand = idx.nxt[cand];
            }

            if (best_e != NODE_IDX_NONE) {
                bool b_run = (best_e >= oct.cnt);
                const CartNode *on = &oct.nodes[b_run ? (best_e - oct.cnt) : best_e];
                uint32_t o_lo = b_run ? on->run_lo : on->lo;
                uint32_t o_hi = b_run ? on->run_hi : on->hi;
                if (chk_norm_eq(old_t, o_lo, new_t, n_lo, span)) {
                    for (uint32_t k = 0; k < span; k++) {
                        oused[o_lo + k] = 1;
                        nused[n_lo + k] = 1;
                        sbit_add(&obit, o_lo + k, 1u);
                        sbit_add(&nbit, n_lo + k, 1u);
                    }
                    MatchSpan ms = { o_lo, o_hi, n_lo, n_hi };
                    if (!add_span(&spans, ms)) {
                        free(sstk);
                        goto cleanup;
                    }
                    prev_o = o_hi;
                    continue;
                }
            }
        }

        if (fr.ronly) {
            continue;
        }

        /* missed subtree: right, pivot run, left */
        if (nn->right != NODE_IDX_NONE) {
            sstk[sp++] = (SplitFrame){ nn->right, 0 };
        }
        uint32_t rspan = nn->run_hi - nn->run_lo;
        if (rspan >= MIN_SEED_LINES && rspan != span) {
            sstk[sp++] = (SplitFrame){ nu, 1 };
        }
        if (nn->left != NODE_IDX_NONE) {
            sstk[sp++] = (SplitFrame){ nn->left, 0 };
        }
    }
    free(sstk);

    if (spans.cnt > 1) {
        qsort(spans.data, spans.cnt, sizeof(*spans.data), cmp_span_n);
    }

    /* extend match ends greedily */
    for (uint32_t i = 0; i < spans.cnt; i++) {
        MatchSpan *ms = &spans.data[i];
        while (ms->o_lo > 0u && ms->n_lo > 0u &&
               !oused[ms->o_lo - 1u] && !nused[ms->n_lo - 1u] &&
               old_t->lines[ms->o_lo - 1u].norm_hash == new_t->lines[ms->n_lo - 1u].norm_hash) {
            ms->o_lo--;
            ms->n_lo--;
            oused[ms->o_lo] = 1;
            nused[ms->n_lo] = 1;
            sbit_add(&obit, ms->o_lo, 1u);
        }
        while (ms->o_hi < o_cnt && ms->n_hi < n_cnt &&
               !oused[ms->o_hi] && !nused[ms->n_hi] &&
               old_t->lines[ms->o_hi].norm_hash == new_t->lines[ms->n_hi].norm_hash) {
            oused[ms->o_hi] = 1;
            nused[ms->n_hi] = 1;
            sbit_add(&obit, ms->o_hi, 1u);
            ms->o_hi++;
            ms->n_hi++;
        }
    }

    /* fill leftover gaps */
    SpanVec refined = { 0 };
    if (spans.cnt == 0u) {
        if (!fill_gap(old_t, new_t, 0, o_cnt, 0, n_cnt,
                        oused, nused, &obit, &refined)) {
            free(refined.data);
            goto cleanup;
        }
    } else {
        if (!fill_gap(old_t, new_t, 0, spans.data[0].o_lo, 0, spans.data[0].n_lo,
                        oused, nused, &obit, &refined) ||
            !add_span(&refined, spans.data[0])) {
            free(refined.data);
            goto cleanup;
        }
        for (uint32_t i = 1; i < spans.cnt; i++) {
            const MatchSpan *pm = &spans.data[i - 1u];
            const MatchSpan *cm = &spans.data[i];
            if (cm->o_lo > pm->o_hi && cm->n_lo > pm->n_hi) {
                if (!fill_gap(old_t, new_t, pm->o_hi, cm->o_lo,
                                pm->n_hi, cm->n_lo,
                                oused, nused, &obit, &refined)) {
                    free(refined.data);
                    goto cleanup;
                }
            }
            if (!add_span(&refined, *cm)) {
                free(refined.data);
                goto cleanup;
            }
        }
        const MatchSpan *lm = &spans.data[spans.cnt - 1u];
        if (!fill_gap(old_t, new_t, lm->o_hi, o_cnt, lm->n_hi, n_cnt,
                        oused, nused, &obit, &refined)) {
            free(refined.data);
            goto cleanup;
        }
    }
    free(spans.data);
    spans = refined;

    /* unwind and stitch spans across small gaps */
    if (spans.cnt > 0u) {
        BlockMatch cur = {
            spans.data[0].o_lo,
            spans.data[0].o_hi - spans.data[0].o_lo,
            spans.data[0].n_lo,
            spans.data[0].n_hi - spans.data[0].n_lo,
            spans.data[0].o_hi - spans.data[0].o_lo,
            out->inner_cnt,
            0,
            0
        };

        for (uint32_t i = 1; i < spans.cnt; i++) {
            const MatchSpan *ms = &spans.data[i];
            uint32_t cur_o_hi = cur.o_start + cur.o_len;
            uint32_t cur_n_hi = cur.n_start + cur.n_len;

            bool join = false;
            if (ms->o_lo >= cur_o_hi && ms->n_lo >= cur_n_hi) {
                uint32_t o_gap = ms->o_lo - cur_o_hi;
                uint32_t n_gap = ms->n_lo - cur_n_hi;
                if (o_gap <= MAX_GAP_LINES && n_gap <= MAX_GAP_LINES) {
                    if (o_gap == 0u || sbit_rng(&obit, cur_o_hi, ms->o_lo) == 0u) {
                        join = true;
                    }
                }
            }

            if (join) {
                uint32_t o_gap = ms->o_lo - cur_o_hi;
                uint32_t n_gap = ms->n_lo - cur_n_hi;
                if (o_gap > 0u || n_gap > 0u) {
                    InnerEdit ed = {
                        cur_o_hi - cur.o_start,
                        o_gap,
                        cur_n_hi - cur.n_start,
                        n_gap
                    };
                    if (!add_in(out, ed)) {
                        goto cleanup;
                    }
                    cur.inner_cnt++;
                }
                cur.o_len = ms->o_hi - cur.o_start;
                cur.n_len = ms->n_hi - cur.n_start;
                cur.matched_lines += ms->o_hi - ms->o_lo;
            } else {
                if (!add_blk(&blocks, cur)) {
                    goto cleanup;
                }
                cur.o_start = ms->o_lo;
                cur.o_len = ms->o_hi - ms->o_lo;
                cur.n_start = ms->n_lo;
                cur.n_len = ms->n_hi - ms->n_lo;
                cur.matched_lines = ms->o_hi - ms->o_lo;
                cur.inner_start = out->inner_cnt;
                cur.inner_cnt = 0;
                cur.is_keep = 0;
            }
        }
        if (!add_blk(&blocks, cur)) {
            goto cleanup;
        }
    }

    /* weighted lis -> keep vs move */
    uint32_t M = blocks.cnt;
    if (M > 0u) {
        order = malloc((size_t)M * sizeof(*order));
        rank = malloc((size_t)M * sizeof(*rank));
        prv = malloc((size_t)M * sizeof(*prv));
        if (!order || !rank || !prv || !mbit_init(&mbit, M)) {
            goto cleanup;
        }

        for (uint32_t i = 0; i < M; i++) {
            order[i] = i;
        }
        g_blks = blocks.data;
        qsort(order, M, sizeof(uint32_t), cmp_blk_o);
        for (uint32_t r = 0; r < M; r++) {
            rank[order[r]] = r;
        }

        uint64_t btot = 0;
        uint32_t bend = NODE_IDX_NONE;
        for (uint32_t i = 0; i < M; i++) {
            LisVal prev = mbit_qry(&mbit, rank[i]);
            uint64_t w = prev.weight + (uint64_t)blocks.data[i].matched_lines;
            prv[i] = prev.idx;
            LisVal cur_val = { w, i };
            mbit_upd(&mbit, rank[i], cur_val);
            if (w > btot) {
                btot = w;
                bend = i;
            }
        }

        for (uint32_t cur_i = bend; cur_i != NODE_IDX_NONE; cur_i = prv[cur_i]) {
            blocks.data[cur_i].is_keep = 1;
        }
    }

    /* emit keep/move, mark covered */
    memset(oused, 0, (size_t)o_cnt);
    memset(nused, 0, (size_t)n_cnt);

    for (uint32_t i = 0; i < M; i++) {
        const BlockMatch *bm = &blocks.data[i];
        if (!bm->is_keep && bm->matched_lines < MIN_MOVE_LINES) {
            continue; /* too small just del and ins */
        }

        DiffOpKind kind = bm->is_keep ? DIFF_KEEP : DIFF_MOVE;
        int16_t di = calc_dind(old_t, bm->o_start, bm->o_len,
                                          new_t, bm->n_start, bm->n_len);
        DiffOp op = {
            kind,
            bm->o_start, bm->o_len,
            bm->n_start, bm->n_len,
            di,
            bm->matched_lines,
            bm->inner_start, bm->inner_cnt
        };
        if (!add_op(out, op)) {
            goto cleanup;
        }

        if (kind == DIFF_KEEP) {
            out->kept_lines += bm->matched_lines;
        } else {
            out->moved_lines += bm->matched_lines;
        }
        for (uint32_t k = 0; k < bm->inner_cnt; k++) {
            const InnerEdit *ed = &out->inners[bm->inner_start + k];
            out->deleted_lines += ed->old_len;
            out->inserted_lines += ed->new_len;
        }

        memset(oused + bm->o_start, 1, (size_t)bm->o_len);
        memset(nused + bm->n_start, 1, (size_t)bm->n_len);
    }

    /* leftover old -> del */
    for (uint32_t i = 0; i < o_cnt; ) {
        if (oused[i]) { ++i; continue; }
        uint32_t j = i+1u;
        while (j < o_cnt && !oused[j]) ++j;
        DiffOp op = { DIFF_DELETE, i, j-i, 0, 0, 0, 0, 0, 0 };
        if (!add_op(out, op)) goto cleanup;
        out->deleted_lines += (j-i);
        i = j;
    }

    /* leftover new -> ins */
    for (uint32_t i = 0; i < n_cnt; ) {
        if (nused[i]) { ++i; continue; }
        uint32_t j = i+1u;
        while (j < n_cnt && !nused[j]) ++j;
        DiffOp op = { DIFF_INSERT, 0, 0, i, j-i, 0, 0, 0, 0 };
        if (!add_op(out, op)) goto cleanup;
        out->inserted_lines += (j-i);
        i = j;
    }

    ok = true;

cleanup:
    if (!ok) {
        diff_result_free(out);
    }
    mbit_free(&mbit);
    free(prv);
    free(rank);
    free(order);
    free(blocks.data);
    free(spans.data);
    free(nused);
    free(oused);
    sbit_free(&nbit);
    sbit_free(&obit);
    idx_free(&idx);
    ct_free(&nct);
    ct_free(&oct);
    return ok;
}

void diff_result_free(DiffResult *res) {
    if (!res) {
        return;
    }
    free(res->ops);
    free(res->inners);
    memset(res, 0, sizeof(*res));
}

void diff_result_dump(const DiffResult *res, FILE *out) {
    if (!res || !out) {
        return;
    }
    fprintf(out, "DiffResult: ops=%u kept=%u moved=%u deleted=%u inserted=%u\n",
            res->op_cnt, res->kept_lines, res->moved_lines,
            res->deleted_lines, res->inserted_lines);
    for (uint32_t i = 0; i < res->op_cnt; i++) {
        const DiffOp *op = &res->ops[i];
        const char *name =
            op->kind == DIFF_KEEP   ? "KEEP" :
            op->kind == DIFF_MOVE   ? "MOVE" :
            op->kind == DIFF_DELETE ? "DELETE" : "INSERT";
        fprintf(out, "  [%u] %-6s old=[%u,+%u) new=[%u,+%u) matched=%u d_ind=%+d inners=%u\n",
                i, name, op->old_start, op->old_len, op->new_start, op->new_len,
                op->matched_lines, (int)op->delta_indent, op->inner_cnt);
        for (uint32_t k = 0; k < op->inner_cnt; k++) {
            const InnerEdit *ed = &res->inners[op->inner_start + k];
            fprintf(out, "      edit old_off=%u(+%u) -> new_off=%u(+%u)\n",
                    ed->old_off, ed->old_len, ed->new_off, ed->new_len);
        }
    }
}
