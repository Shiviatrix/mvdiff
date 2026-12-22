#include "ast.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

// fnv1a + splitmix64

static uint64_t splitmix64(uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

static uint64_t mix64(uint64_t a, uint64_t b) {
    return splitmix64(a ^ (b + 0x9e3779b97f4a7c15ULL + (a << 6) + (a >> 2)));
}

uint64_t ast_hash_bytes(const char *data, size_t len) {
    uint64_t h = 0xcbf29ce484222325ULL;
    for (size_t i = 0; i < len; i++) {
        h ^= (uint64_t)(unsigned char)data[i];
        h *= 0x100000001b3ULL;
    }
    return splitmix64(h);
}

// dont hold AstNode* across mk_node realloc moves the arena

static NodeId mk_node(AstTree *t, uint8_t kind) {
    if (t->node_cnt >= t->node_cap) {
        uint32_t cap = t->node_cap ? t->node_cap << 1 : 64;
        AstNode *p = realloc(t->nodes, (size_t)cap * sizeof(*p));
        if (!p) return NODE_NONE;
        t->nodes = p;
        t->node_cap = cap;
    }
    NodeId id = t->node_cnt++;
    memset(&t->nodes[id], 0, sizeof(AstNode));
    t->nodes[id].kind = kind;
    return id;
}

static NodeId mk_blk(AstTree *t, LineId ol, uint16_t depth, uint16_t ind) {
    NodeId id = mk_node(t, NODE_BLOCK);
    if (id == NODE_NONE) return NODE_NONE;
    AstNode *n = &t->nodes[id];
    n->depth = depth;
    n->u.block.body_root = NODE_NONE;
    n->u.block.open_line = ol;
    n->u.block.close_line = LINE_NONE;
    n->u.block.base_indent = ind;
    n->u.block.lazy_indent = 0;
    return id;
}

static bool add_line(AstTree *t, const LineRec *rec) {
    if (t->line_cnt >= t->line_cap) {
        uint32_t cap = t->line_cap ? t->line_cap << 1 : 64;
        LineRec *p = realloc(t->lines, (size_t)cap * sizeof(*p));
        if (!p) return false;
        t->lines = p;
        t->line_cap = cap;
    }
    t->lines[t->line_cnt++] = *rec;
    return true;
}

static bool chop_lines(AstTree *t) {
    size_t pos = 0;
    while (pos < t->src_len) {
        size_t st = pos;
        while (pos < t->src_len && t->src[pos] != '\n') pos++;
        if (pos < t->src_len && t->src[pos] == '\n') pos++;

        size_t ln = pos - st;
        if (st > UINT32_MAX || ln > UINT32_MAX) return false;

        // leading ws cols + trim off
        size_t ws = 0;
        uint32_t ind = 0;
        while (ws < ln && (t->src[st + ws] == ' ' || t->src[st + ws] == '\t')) {
            ind += (t->src[st + ws] == '\t') ? 4u : 1u;
            ws++;
        }
        if (ind > UINT16_MAX) ind = UINT16_MAX;
        uint16_t toff = (ws > UINT16_MAX) ? UINT16_MAX : (uint16_t)ws;

        // strip trailing crlf for norm_hash
        size_t end = ln;
        while (end > toff && (t->src[st + end - 1] == '\n' || t->src[st + end - 1] == '\r'))
            end--;
        uint32_t tlen = (uint32_t)(end - toff);

        LineRec rec;
        rec.byte_off = (uint32_t)st;
        rec.byte_len = (uint32_t)ln;
        rec.indent = (uint16_t)ind;
        rec.trim_off = toff;
        rec.trim_len = tlen;
        rec.exact_hash = ast_hash_bytes(t->src + st, ln);
        rec.norm_hash = ast_hash_bytes(t->src + st + toff, tlen);

        if (!add_line(t, &rec)) return false;
    }
    return true;
}

static bool is_blank(const AstTree *t, LineId lid) {
    const LineRec *lr = &t->lines[lid];
    size_t i = lr->byte_off + lr->trim_off;
    size_t end = i + lr->trim_len;
    while (i < end) {
        char c = t->src[i];
        if (c != ' ' && c != '\t') return false;
        i++;
    }
    return true;
}

// btree append w/ upward splits

static uint32_t item_nlines(const AstTree *t, LeafItem it) {
    return (it.kind == ITEM_LINE) ? 1u : t->nodes[it.id].total_lines;
}

static void sync_int(AstTree *t, NodeId id) {
    AstNode *n = &t->nodes[id];
    uint32_t lines = 0, bytes = 0;
    for (uint8_t i = 0; i < n->count; i++) {
        NodeId cid = n->u.internal.children[i];
        uint32_t cl = t->nodes[cid].total_lines;
        n->u.internal.child_lines[i] = cl;
        lines += cl;
        bytes += t->nodes[cid].total_bytes;
    }
    n->total_lines = lines;
    n->total_bytes = bytes;
}

static void sync_leaf(AstTree *t, NodeId id) {
    AstNode *n = &t->nodes[id];
    uint32_t lines = 0, bytes = 0;
    for (uint8_t i = 0; i < n->count; i++) {
        LeafItem it = n->u.leaf.items[i];
        if (it.kind == ITEM_LINE) {
            lines += 1u;
            bytes += t->lines[it.id].byte_len;
        } else {
            lines += t->nodes[it.id].total_lines;
            bytes += t->nodes[it.id].total_bytes;
        }
    }
    n->total_lines = lines;
    n->total_bytes = bytes;
}

static bool bt_push_up(AstTree *t, NodeId blk, NodeId cur, NodeId nr_sib) {
    // push right sib up parent chain
    while (cur != NODE_NONE) {
        NodeId par = t->nodes[cur].parent;
        if (par == blk || par == NODE_NONE) {
            uint16_t h = (uint16_t)(t->nodes[cur].depth + 1u);
            NodeId nr = mk_node(t, NODE_INTERNAL);
            if (nr == NODE_NONE) return false;
            t->nodes[nr].depth = h;
            t->nodes[nr].parent = blk;
            t->nodes[nr].count = 2;
            t->nodes[nr].u.internal.children[0] = cur;
            t->nodes[nr].u.internal.children[1] = nr_sib;
            t->nodes[cur].parent = nr;
            t->nodes[nr_sib].parent = nr;
            sync_int(t, nr);
            t->nodes[blk].u.block.body_root = nr;
            return true;
        }

        if (t->nodes[par].count < BTREE_MAX) {
            uint8_t idx = t->nodes[par].count++;
            t->nodes[par].u.internal.children[idx] = nr_sib;
            t->nodes[nr_sib].parent = par;
            sync_int(t, par);
            NodeId up = t->nodes[par].parent;
            while (up != blk && up != NODE_NONE) {
                sync_int(t, up);
                up = t->nodes[up].parent;
            }
            return true;
        }

        // full: split 16/16 and tack nr_sib on right
        NodeId ri = mk_node(t, NODE_INTERNAL);
        if (ri == NODE_NONE) return false;
        t->nodes[ri].depth = t->nodes[par].depth;
        t->nodes[ri].parent = t->nodes[par].parent;

        for (uint8_t i = 0; i < BTREE_ORDER; i++) {
            NodeId cid = t->nodes[par].u.internal.children[BTREE_ORDER + i];
            t->nodes[ri].u.internal.children[i] = cid;
            t->nodes[cid].parent = ri;
        }
        t->nodes[par].count = BTREE_ORDER;
        t->nodes[ri].u.internal.children[BTREE_ORDER] = nr_sib;
        t->nodes[nr_sib].parent = ri;
        t->nodes[ri].count = BTREE_ORDER + 1;

        sync_int(t, par);
        sync_int(t, ri);

        cur = par;
        nr_sib = ri;
    }
    return true;
}

static bool bt_append(AstTree *t, NodeId blk, LeafItem it) {
    if (it.kind == ITEM_BLOCK)
        t->nodes[it.id].parent = blk;

    NodeId cur = t->nodes[blk].u.block.body_root;
    if (cur == NODE_NONE) {
        NodeId lf = mk_node(t, NODE_LEAF);
        if (lf == NODE_NONE) return false;
        t->nodes[lf].depth = 0;
        t->nodes[lf].parent = blk;
        t->nodes[lf].count = 1;
        t->nodes[lf].u.leaf.items[0] = it;
        t->nodes[lf].u.leaf.prev_leaf = NODE_NONE;
        t->nodes[lf].u.leaf.next_leaf = NODE_NONE;
        sync_leaf(t, lf);
        t->nodes[blk].u.block.body_root = lf;
        t->nodes[blk].total_lines += item_nlines(t, it);
        return true;
    }

    // walk to rightmost leaf
    while (t->nodes[cur].kind == NODE_INTERNAL) {
        uint8_t last = (uint8_t)(t->nodes[cur].count - 1u);
        cur = t->nodes[cur].u.internal.children[last];
    }

    if (t->nodes[cur].count < BTREE_MAX) {
        uint8_t idx = t->nodes[cur].count++;
        t->nodes[cur].u.leaf.items[idx] = it;
        sync_leaf(t, cur);
        NodeId up = t->nodes[cur].parent;
        while (up != blk && up != NODE_NONE) {
            sync_int(t, up);
            up = t->nodes[up].parent;
        }
        return true;
    }

    // leaf full split 16/16 keep prev/next chain intact
    NodeId rl = mk_node(t, NODE_LEAF);
    if (rl == NODE_NONE) return false;
    NodeId nxt = t->nodes[cur].u.leaf.next_leaf;
    t->nodes[rl].depth = 0;
    t->nodes[rl].parent = t->nodes[cur].parent;
    t->nodes[rl].u.leaf.prev_leaf = cur;
    t->nodes[rl].u.leaf.next_leaf = nxt;
    t->nodes[cur].u.leaf.next_leaf = rl;
    if (nxt != NODE_NONE)
        t->nodes[nxt].u.leaf.prev_leaf = rl;
    for (uint8_t i = 0; i < BTREE_ORDER; i++)
        t->nodes[rl].u.leaf.items[i] = t->nodes[cur].u.leaf.items[BTREE_ORDER + i];
    t->nodes[cur].count = BTREE_ORDER;
    t->nodes[rl].u.leaf.items[BTREE_ORDER] = it;
    t->nodes[rl].count = BTREE_ORDER + 1;

    sync_leaf(t, cur);
    sync_leaf(t, rl);

    return bt_push_up(t, blk, cur, rl);
}

// open block stack

typedef struct {
    NodeId   bid;
    uint16_t ind;
    uint32_t toff;
    uint16_t tlen;
} BlkFr;

typedef struct {
    BlkFr   *v;
    uint32_t n;
    uint32_t cap;
} BlkStk;

static bool stk_push(BlkStk *s, BlkFr f) {
    if (s->n >= s->cap) {
        uint32_t cap = s->cap ? s->cap << 1 : 32;
        BlkFr *p = realloc(s->v, (size_t)cap * sizeof(*p));
        if (!p) return false;
        s->v = p;
        s->cap = cap;
    }
    s->v[s->n++] = f;
    return true;
}

// skip braces inside strings/comments

typedef enum {
    LX_NORM = 0,
    LX_DQ   = 1,
    LX_SQ   = 2,
    LX_CMT  = 3,
    LX_RR   = 4,
    LX_TICK = 5
} LxSt;

typedef struct {
    LxSt     st;
    uint16_t rh;
} LxCtx;

static bool id_alnum(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
}

// rust raw string r#"..."# br#"..."# cr#"..."#
static bool chk_raw_open(const char *s, uint32_t len, uint32_t i,
                         uint16_t *nh, uint32_t *after) {
    if (s[i] != 'r') return false;
    uint32_t st = i;
    if (i > 0 && (s[i - 1] == 'b' || s[i - 1] == 'c')) st = i - 1;
    if (st > 0 && id_alnum(s[st - 1])) return false;
    uint32_t j = i + 1, h = 0;
    while (j < len && s[j] == '#' && h < 256) {
        j++;
        h++;
    }
    if (j >= len || s[j] != '"') return false;
    *nh = (uint16_t)h;
    *after = j; // loop bumps past '"'
    return true;
}

static bool has_sq_end(const char *s, uint32_t len, uint32_t from) {
    bool esc = false;
    for (uint32_t k = from; k < len; k++) {
        char c = s[k];
        if (esc) esc = false;
        else if (c == '\\') esc = true;
        else if (c == '\'') return true;
    }
    return false;
}

static void scan_braces(const char *s, uint32_t len, LxCtx *ctx,
                        int *ncl, int *nop) {
    int d = 0, md = 0;
    bool esc = false;
    LxSt st = ctx->st;
    uint16_t rh = ctx->rh;

    for (uint32_t i = 0; i < len; i++) {
        char c = s[i];
        char nxt = (i + 1 < len) ? s[i + 1] : '\0';

        switch (st) {
        case LX_CMT:
            if (c == '*' && nxt == '/') {
                st = LX_NORM;
                i++;
            }
            break;
        case LX_DQ:
            if (esc) esc = false;
            else if (c == '\\') esc = true;
            else if (c == '"') st = LX_NORM;
            break;
        case LX_SQ:
            if (esc) esc = false;
            else if (c == '\\') esc = true;
            else if (c == '\'') st = LX_NORM;
            break;
        case LX_TICK:
            // go/js backtick raw str no backslash esc
            if (c == '`') st = LX_NORM;
            break;
        case LX_RR:
            if (c == '"') {
                uint32_t h = 0;
                while (h < rh && i + 1 + h < len && s[i + 1 + h] == '#') h++;
                if (h == rh) {
                    i += rh;
                    st = LX_NORM;
                    rh = 0;
                }
            }
            break;
        case LX_NORM: {
            uint16_t nh = 0;
            uint32_t after = 0;
            if (c == '/' && nxt == '/') goto done;
            if (c == '/' && nxt == '*') {
                st = LX_CMT;
                i++;
            } else if (chk_raw_open(s, len, i, &nh, &after)) {
                st = LX_RR;
                rh = nh;
                i = after;
            } else if (c == '`') {
                st = LX_TICK;
            } else if (c == '"') {
                st = LX_DQ;
                esc = false;
            } else if (c == '\'') {
                // skip rust lifetimes &'a <'static> and require same line close
                if ((i == 0 || (s[i - 1] != '&' && s[i - 1] != '<')) &&
                    has_sq_end(s, len, i + 1)) {
                    st = LX_SQ;
                    esc = false;
                }
            } else if (c == '{') {
                d++;
            } else if (c == '}') {
                if (--d < md) md = d;
            }
            break;
        }
        }
    }

done:
    ctx->st = st;
    ctx->rh = rh;
    *ncl = -md;
    *nop = d - md;
}

static bool pop_blk(AstTree *t, BlkStk *stk, LineId cl) {
    BlkFr f = stk->v[--stk->n];
    t->nodes[f.bid].u.block.close_line = cl;
    NodeId par = stk->v[stk->n - 1u].bid;
    return bt_append(t, par, (LeafItem){ ITEM_BLOCK, f.bid });
}

static bool do_braces(AstTree *t, BlkStk *stk) {
    LxCtx lx = { LX_NORM, 0 };

    for (LineId lid = 0; lid < t->line_cnt; lid++) {
        const LineRec *lr = &t->lines[lid];
        int ncl = 0, nop = 0;
        scan_braces(t->src + lr->byte_off, lr->byte_len, &lx, &ncl, &nop);

        // never pop root
        if (ncl > (int)(stk->n - 1u))
            ncl = (int)(stk->n - 1u);

        if (!ncl && !nop) {
            if (!bt_append(t, stk->v[stk->n - 1u].bid, (LeafItem){ ITEM_LINE, lid }))
                return false;
            continue;
        }

        bool used = false;
        for (int c = 0; c < ncl; c++) {
            LineId cl = used ? LINE_NONE : lid;
            used = true;
            if (!pop_blk(t, stk, cl)) return false;
        }

        for (int o = 0; o < nop; o++) {
            LineId ol = used ? LINE_NONE : lid;
            used = true;
            uint16_t dp = (stk->n > UINT16_MAX) ? UINT16_MAX : (uint16_t)stk->n;
            NodeId blk = mk_blk(t, ol, dp, lr->indent);
            if (blk == NODE_NONE) return false;
            if (!stk_push(stk, (BlkFr){ blk, lr->indent, 0, 0 })) return false;
        }
    }

    // close leftovers at eof
    while (stk->n > 1u) {
        if (!pop_blk(t, stk, LINE_NONE)) return false;
    }
    return true;
}

static bool do_indent(AstTree *t, BlkStk *stk) {
    for (LineId lid = 0; lid < t->line_cnt; lid++) {
        if (is_blank(t, lid)) {
            if (!bt_append(t, stk->v[stk->n - 1u].bid, (LeafItem){ ITEM_LINE, lid }))
                return false;
            continue;
        }

        uint16_t ind = t->lines[lid].indent;
        uint16_t top = stk->v[stk->n - 1u].ind;

        if (ind > top) {
            uint16_t dp = (stk->n > UINT16_MAX) ? UINT16_MAX : (uint16_t)stk->n;
            NodeId blk = mk_blk(t, LINE_NONE, dp, ind);
            if (blk == NODE_NONE) return false;
            if (!stk_push(stk, (BlkFr){ blk, ind, 0, 0 })) return false;
        } else {
            while (stk->n > 1u && stk->v[stk->n - 1u].ind > ind) {
                if (!pop_blk(t, stk, LINE_NONE)) return false;
            }
        }

        if (!bt_append(t, stk->v[stk->n - 1u].bid, (LeafItem){ ITEM_LINE, lid }))
            return false;
    }

    while (stk->n > 1u) {
        if (!pop_blk(t, stk, LINE_NONE)) return false;
    }
    return true;
}

static unsigned char lo_ch(char c) {
    return (c >= 'A' && c <= 'Z') ? (unsigned char)(c - 'A' + 'a') : (unsigned char)c;
}

static bool ieq_n(const char *a, size_t an, const char *b, size_t bn) {
    if (an != bn) return false;
    for (size_t i = 0; i < an; ++i)
        if (lo_ch(a[i]) != lo_ch(b[i])) return false;
    return true;
}

static bool ieq(const char *a, const char *lit) {
    return ieq_n(a, strlen(a), lit, strlen(lit));
}

ParseMode ast_detect_mode(const char *path) {
    if (!path) return PARSE_BRACES;
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    const char *ext = strrchr(base, '.');
    if (!ext || ext[1] == '\0') return PARSE_BRACES;

    static const char *const ind_exts[] = {
        ".py", ".pyi", ".yml", ".yaml", ".coffee", ".nim", ".haml"
    };

    for (const char *const *p = ind_exts; p < ind_exts + ARRAY_SIZE(ind_exts); ++p)
        if (ieq(ext, *p)) return PARSE_INDENT;

    return PARSE_BRACES;
}

void ast_recompute_hashes(AstTree *t, NodeId node_id) {
    if (!t || node_id == NODE_NONE) return;

    AstNode *n = &t->nodes[node_id];
    uint32_t lines = 0, bytes = 0;
    uint64_t ex, nm;

    switch (n->kind) {
    case NODE_LEAF:
        ex = 0x1111111111111111ULL;
        nm = 0x2222222222222222ULL;
        for (uint8_t i = 0; i < n->count; i++) {
            LeafItem it = n->u.leaf.items[i];
            if (it.kind == ITEM_LINE) {
                const LineRec *lr = &t->lines[it.id];
                lines++;
                bytes += lr->byte_len;
                ex = mix64(ex, lr->exact_hash);
                nm = mix64(nm, lr->norm_hash);
            } else {
                ast_recompute_hashes(t, it.id);
                const AstNode *blk = &t->nodes[it.id];
                lines += blk->total_lines;
                bytes += blk->total_bytes;
                ex = mix64(ex, blk->exact_hash);
                nm = mix64(nm, blk->norm_hash);
            }
        }
        break;
    case NODE_INTERNAL:
        ex = 0x3333333333333333ULL;
        nm = 0x4444444444444444ULL;
        for (uint8_t i = 0; i < n->count; i++) {
            NodeId cid = n->u.internal.children[i];
            ast_recompute_hashes(t, cid);
            const AstNode *ch = &t->nodes[cid];
            n->u.internal.child_lines[i] = ch->total_lines;
            lines += ch->total_lines;
            bytes += ch->total_bytes;
            ex = mix64(ex, ch->exact_hash);
            nm = mix64(nm, ch->norm_hash);
        }
        break;
    case NODE_BLOCK:
    default:
        ex = 0x5555555555555555ULL;
        nm = 0x6666666666666666ULL;
        if (n->u.block.open_line != LINE_NONE) {
            const LineRec *lr = &t->lines[n->u.block.open_line];
            lines++;
            bytes += lr->byte_len;
            ex = mix64(ex, lr->exact_hash);
            nm = mix64(nm, lr->norm_hash);
        }
        if (n->u.block.body_root != NODE_NONE) {
            ast_recompute_hashes(t, n->u.block.body_root);
            const AstNode *bn = &t->nodes[n->u.block.body_root];
            lines += bn->total_lines;
            bytes += bn->total_bytes;
            ex = mix64(ex, bn->exact_hash);
            nm = mix64(nm, bn->norm_hash);
        }
        if (n->u.block.close_line != LINE_NONE) {
            const LineRec *lr = &t->lines[n->u.block.close_line];
            lines++;
            bytes += lr->byte_len;
            ex = mix64(ex, lr->exact_hash);
            nm = mix64(nm, lr->norm_hash);
        }
        break;
    }

    n->total_lines = lines;
    n->total_bytes = bytes;
    n->exact_hash = ex;
    n->norm_hash = nm;
}

bool ast_parse(AstTree *t, const char *buf, size_t len, ParseMode mode) {
    if (!t || (!buf && len > 0)) return false;
    memset(t, 0, sizeof(*t));

    if (len > 0) {
        char *cp = malloc(len + 1);
        if (!cp) return false;
        memcpy(cp, buf, len);
        cp[len] = '\0';
        t->src = cp;
        t->src_len = len;
    }

    // slot 0 reserved as NODE_NONE
    if (mk_node(t, 0) != NODE_NONE) {
        ast_free(t);
        return false;
    }

    t->root_block = mk_blk(t, LINE_NONE, 0, 0);
    if (t->root_block == NODE_NONE || !chop_lines(t)) {
        ast_free(t);
        return false;
    }

    BlkStk stk = { NULL, 0, 0 };
    if (!stk_push(&stk, (BlkFr){ t->root_block, 0, 0, 0 })) {
        ast_free(t);
        return false;
    }

    bool ok;
    switch (mode) {
    case PARSE_BRACES: ok = do_braces(t, &stk); break;
    case PARSE_INDENT: ok = do_indent(t, &stk); break;
    default:           ok = do_braces(t, &stk); break;
    }
    free(stk.v);
    if (!ok) {
        ast_free(t);
        return false;
    }

    ast_recompute_hashes(t, t->root_block);
    return true;
}

void ast_free(AstTree *t) {
    if (!t) return;
    free((void *)t->src);
    free(t->lines);
    free(t->nodes);
    memset(t, 0, sizeof(*t));
}

static LineId bt_find_line(const AstTree *t, NodeId id, uint32_t idx) {
    while (id != NODE_NONE) {
        const AstNode *n = &t->nodes[id];
        switch (n->kind) {
        case NODE_INTERNAL: {
            bool hit = false;
            for (uint8_t i = 0; i < n->count; i++) {
                uint32_t cl = n->u.internal.child_lines[i];
                if (idx < cl) {
                    id = n->u.internal.children[i];
                    hit = true;
                    break;
                }
                idx -= cl;
            }
            if (!hit) return LINE_NONE;
            break;
        }
        case NODE_LEAF:
            for (uint8_t i = 0; i < n->count; i++) {
                LeafItem it = n->u.leaf.items[i];
                uint32_t sp = (it.kind == ITEM_LINE) ? 1 : t->nodes[it.id].total_lines;
                if (idx < sp)
                    return (it.kind == ITEM_LINE) ? it.id : ast_find_line(t, it.id, idx);
                idx -= sp;
            }
            return LINE_NONE;
        default:
            return ast_find_line(t, id, idx);
        }
    }
    return LINE_NONE;
}

NodeId ast_first_leaf(const AstTree *t, NodeId block_id) {
    if (!t || block_id == NODE_NONE || block_id >= t->node_cnt) return NODE_NONE;
    const AstNode *n = &t->nodes[block_id];
    NodeId cur = (n->kind == NODE_BLOCK) ? n->u.block.body_root : block_id;
    while (cur != NODE_NONE && t->nodes[cur].kind == NODE_INTERNAL) {
        if (!t->nodes[cur].count) return NODE_NONE;
        cur = t->nodes[cur].u.internal.children[0];
    }
    return (cur != NODE_NONE && t->nodes[cur].kind == NODE_LEAF) ? cur : NODE_NONE;
}

LineId ast_find_line(const AstTree *t, NodeId block_id, uint32_t line_idx) {
    if (!t || block_id == NODE_NONE || block_id >= t->node_cnt)
        return LINE_NONE;
    const AstNode *b = &t->nodes[block_id];
    if (b->kind != NODE_BLOCK)
        return bt_find_line(t, block_id, line_idx);

    if (line_idx >= b->total_lines) return LINE_NONE;

    if (b->u.block.open_line != LINE_NONE) {
        if (!line_idx) return b->u.block.open_line;
        line_idx -= 1u;
    }

    if (b->u.block.body_root != NODE_NONE) {
        uint32_t bl = t->nodes[b->u.block.body_root].total_lines;
        if (line_idx < bl) return bt_find_line(t, b->u.block.body_root, line_idx);
        line_idx -= bl;
    }

    if (b->u.block.close_line != LINE_NONE && !line_idx)
        return b->u.block.close_line;

    return LINE_NONE;
}

static bool put_line(const AstTree *t, LineId lid, FILE *out) {
    if (lid == LINE_NONE) return true;
    const LineRec *lr = &t->lines[lid];
    if (!lr->byte_len) return true;
    return fwrite(t->src + lr->byte_off, 1, lr->byte_len, out) == lr->byte_len;
}

static bool put_node(const AstTree *t, NodeId id, FILE *out) {
    if (id == NODE_NONE) return true;
    const AstNode *n = &t->nodes[id];
    switch (n->kind) {
    case NODE_BLOCK:
        return put_line(t, n->u.block.open_line, out) &&
               put_node(t, n->u.block.body_root, out) &&
               put_line(t, n->u.block.close_line, out);
    case NODE_INTERNAL:
        for (uint8_t i = 0; i < n->count; i++)
            if (!put_node(t, n->u.internal.children[i], out)) return false;
        return true;
    case NODE_LEAF:
        for (uint8_t i = 0; i < n->count; i++) {
            LeafItem it = n->u.leaf.items[i];
            bool ok = (it.kind == ITEM_LINE) ? put_line(t, it.id, out)
                                             : put_node(t, it.id, out);
            if (!ok) return false;
        }
        return true;
    default:
        return false;
    }
}

bool ast_emit(const AstTree *t, FILE *out) {
    if (!t || !out) return false;
    return put_node(t, t->root_block, out);
}

static void pad_ind(FILE *out, int lvl) {
    for (int i = 0; i < lvl; i++) fputs("  ", out);
}

static void dbg_node(const AstTree *t, NodeId id, int lvl, FILE *out) {
    if (id == NODE_NONE) return;
    const AstNode *n = &t->nodes[id];
    pad_ind(out, lvl);
    if (n->kind == NODE_BLOCK) {
        fprintf(out, "BLOCK#%u depth=%u lines=%u bytes=%u indent=%u norm=%016" PRIx64
                     " open=%s close=%s\n",
                id, n->depth, n->total_lines, n->total_bytes, n->u.block.base_indent,
                n->norm_hash,
                n->u.block.open_line == LINE_NONE ? "-" : "Y",
                n->u.block.close_line == LINE_NONE ? "-" : "Y");
        dbg_node(t, n->u.block.body_root, lvl + 1, out);
    } else if (n->kind == NODE_INTERNAL) {
        fprintf(out, "INTERNAL#%u h=%u count=%u lines=%u norm=%016" PRIx64 "\n",
                id, n->depth, n->count, n->total_lines, n->norm_hash);
        for (uint8_t i = 0; i < n->count; i++)
            dbg_node(t, n->u.internal.children[i], lvl + 1, out);
    } else if (n->kind == NODE_LEAF) {
        fprintf(out, "LEAF#%u count=%u lines=%u norm=%016" PRIx64 "\n",
                id, n->count, n->total_lines, n->norm_hash);
        for (uint8_t i = 0; i < n->count; i++) {
            LeafItem it = n->u.leaf.items[i];
            if (it.kind == ITEM_BLOCK) {
                dbg_node(t, it.id, lvl + 1, out);
            } else {
                pad_ind(out, lvl + 1);
                fprintf(out, "LINE#%u (len=%u, ind=%u, norm=%016" PRIx64 ")\n",
                        it.id, t->lines[it.id].byte_len, t->lines[it.id].indent,
                        t->lines[it.id].norm_hash);
            }
        }
    }
}

void ast_dump(const AstTree *t, FILE *out) {
    if (!t || !out) return;
    dbg_node(t, t->root_block, 0, out);
}
