#include "patch.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

static uint64_t sm64(uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

static uint64_t mix64(uint64_t a, uint64_t b) {
    return sm64(a ^ (b + 0x9e3779b97f4a7c15ULL + (a << 6) + (a >> 2)));
}

static uint64_t hash_rng(const AstTree *t, uint32_t start, uint32_t len) {
    uint64_t h = 0x243f6a8885a308d3ULL;
    for (uint32_t i = 0; i < len; ++i)
        h = mix64(h, t->lines[start+i].norm_hash);
    return h;
}

static uint64_t raw_fhash(const AstTree *t) {
    if (!t || !t->src || !t->src_len) return ast_hash_bytes("", 0);
    return ast_hash_bytes(t->src, t->src_len);
}

static bool push_op(MovePatch *p, PatchOp op) {
    if (p->op_cnt >= p->op_cap) {
        uint32_t cap = p->op_cap ? p->op_cap << 1 : 32;
        PatchOp *arr = realloc(p->ops, (size_t)cap * sizeof(*arr));
        if (!arr) return false;
        p->ops = arr;
        p->op_cap = cap;
    }
    p->ops[p->op_cnt++] = op;
    return true;
}

static bool push_in(MovePatch *p, PatchInnerEdit ed) {
    if (p->inner_cnt >= p->inner_cap) {
        uint32_t cap = p->inner_cap ? p->inner_cap << 1 : 32;
        PatchInnerEdit *arr = realloc(p->inners, (size_t)cap * sizeof(*arr));
        if (!arr) return false;
        p->inners = arr;
        p->inner_cap = cap;
    }
    p->inners[p->inner_cnt++] = ed;
    return true;
}

static bool reind_raw(const char *raw, size_t rlen, bool blank,
                           int16_t dind, char **obuf, size_t *olen) {
    if (!dind || blank) {
        char *b = malloc(rlen ? rlen : 1);
        if (!b) return false;
        if (rlen) memcpy(b, raw, rlen);
        *obuf = b;
        *olen = rlen;
        return true;
    }

    if (dind > 0) {
        size_t add = (size_t)dind;
        size_t total = add + rlen;
        char *b = malloc(total ? total : 1);
        if (!b) return false;
        memset(b, ' ', add);
        if (rlen) memcpy(b + add, raw, rlen);
        *obuf = b;
        *olen = total;
        return true;
    }

    int32_t strip = -(int32_t)dind, cols = 0;
    size_t skip = 0;
    while (skip < rlen && cols < strip) {
        char c = raw[skip];
        if (c == ' ') {
            cols++;
            skip++;
        } else if (c == '\t') {
            if (cols + 4 > strip) break;
            cols += 4;
            skip++;
        } else {
            break;
        }
    }
    size_t rem = rlen - skip;
    char *b = malloc(rem ? rem : 1);
    if (!b) return false;
    if (rem) memcpy(b, raw + skip, rem);
    *obuf = b;
    *olen = rem;
    return true;
}

static bool reind_line(const AstTree *t, uint32_t lid, int16_t dind,
                            char **obuf, size_t *olen) {
    const LineRec *lr = &t->lines[lid];
    return reind_raw(t->src + lr->byte_off, lr->byte_len,
                          lr->trim_len == 0, dind, obuf, olen);
}

static bool put_reind_ln(const AstTree *t, uint32_t lid, int16_t dind, FILE *out) {
    char *buf = NULL;
    size_t len = 0;
    if (!reind_line(t, lid, dind, &buf, &len)) return false;
    bool ok = !len || fwrite(buf, 1, len, out) == len;
    free(buf);
    return ok;
}

static char *grab_lines(const AstTree *t, uint32_t start, uint32_t len, size_t *nbytes) {
    size_t total = 0;
    for (uint32_t i = 0; i < len; i++) total += t->lines[start + i].byte_len;
    char *buf = malloc(total ? total : 1);
    if (!buf) return NULL;
    size_t off = 0;
    for (uint32_t i = 0; i < len; i++) {
        const LineRec *lr = &t->lines[start + i];
        if (lr->byte_len) {
            memcpy(buf + off, t->src + lr->byte_off, lr->byte_len);
            off += lr->byte_len;
        }
    }
    *nbytes = total;
    return buf;
}

/* keep/move/ins by new_start, del last */
static int cmp_op(const void *a, const void *b) {
    const PatchOp *oa = a, *ob = b;
    int da = (oa->kind == PATCH_DELETE) ? 1 : 0;
    int db = (ob->kind == PATCH_DELETE) ? 1 : 0;
    if (da != db) return da - db;
    if (da == 1) {
        if (oa->old_start < ob->old_start) return -1;
        if (oa->old_start > ob->old_start) return 1;
        return 0;
    }
    if (oa->new_start < ob->new_start) return -1;
    if (oa->new_start > ob->new_start) return 1;
    return 0;
}

static int cmp_op_old(const void *a, const void *b) {
    const PatchOp *oa = *(const PatchOp *const *)a;
    const PatchOp *ob = *(const PatchOp *const *)b;
    if (oa->old_start < ob->old_start) return -1;
    if (oa->old_start > ob->old_start) return 1;
    return 0;
}

static int cmp_in_ed(const void *a, const void *b) {
    const PatchInnerEdit *ea = a, *eb = b;
    if (ea->old_off < eb->old_off) return -1;
    if (ea->old_off > eb->old_off) return 1;
    if (ea->new_off < eb->new_off) return -1;
    if (ea->new_off > eb->new_off) return 1;
    return 0;
}

bool patch_build(const AstTree *old_t, const AstTree *new_t,
                 const DiffResult *diff, MovePatch *out) {
    if (!old_t || !new_t || !diff || !out) return false;
    memset(out, 0, sizeof(*out));
    out->old_line_cnt = old_t->line_cnt;
    out->old_file_hash = raw_fhash(old_t);
    out->new_line_cnt = new_t->line_cnt;
    out->new_file_hash = raw_fhash(new_t);

    for (uint32_t i = 0; i < diff->op_cnt; i++) {
        const DiffOp *dop = &diff->ops[i];
        PatchOp op;
        memset(&op, 0, sizeof(op));
        op.kind = (PatchOpKind)dop->kind;
        op.old_start = dop->old_start;
        op.old_len = dop->old_len;
        op.new_start = dop->new_start;
        op.new_len = dop->new_len;
        op.delta_indent = dop->delta_indent;

        if (op.kind == PATCH_DELETE) {
            op.block_norm_hash = hash_rng(old_t, op.old_start, op.old_len);
            op.dst_prev_hash = (op.old_start > 0) ? old_t->lines[op.old_start - 1].norm_hash : 0;
            op.dst_next_hash = (op.old_start + op.old_len < old_t->line_cnt)
                                   ? old_t->lines[op.old_start + op.old_len].norm_hash : 0;
            op.delete_text = grab_lines(old_t, op.old_start, op.old_len, &op.delete_len);
            if (!op.delete_text || !push_op(out, op)) {
                free(op.delete_text);
                patch_free(out);
                return false;
            }
            continue;
        }

        if (op.kind == PATCH_INSERT) {
            op.dst_prev_hash = (op.new_start > 0) ? new_t->lines[op.new_start - 1].norm_hash : 0;
            op.dst_next_hash = (op.new_start + op.new_len < new_t->line_cnt)
                                   ? new_t->lines[op.new_start + op.new_len].norm_hash : 0;
            op.insert_text = grab_lines(new_t, op.new_start, op.new_len, &op.insert_len);
            if (!op.insert_text || !push_op(out, op)) {
                free(op.insert_text);
                patch_free(out);
                return false;
            }
            continue;
        }

        /* keep or move */
        op.block_norm_hash = hash_rng(old_t, op.old_start, op.old_len);
        for (uint32_t q = 0; q < 4; q++) {
            uint32_t q_lo = (uint32_t)(((uint64_t)q * op.old_len) / 4);
            uint32_t q_hi = (uint32_t)(((uint64_t)(q + 1) * op.old_len) / 4);
            uint32_t q_len = q_hi - q_lo;
            op.sub_lens[q] = q_len;
            if (q_len) {
                op.sub_first_line[q] = old_t->lines[op.old_start + q_lo].norm_hash;
                op.sub_hashes[q] = hash_rng(old_t, op.old_start + q_lo, q_len);
            }
        }
        op.dst_prev_hash = (op.new_start > 0) ? new_t->lines[op.new_start - 1].norm_hash : 0;
        op.dst_next_hash = (op.new_start + op.new_len < new_t->line_cnt)
                               ? new_t->lines[op.new_start + op.new_len].norm_hash : 0;
        op.inner_start = out->inner_cnt;

        /* inner edits + 1-line fixup if reindent isnt lossless */
        uint32_t o_cur = 0, n_cur = 0;
        for (uint32_t e = 0; e <= dop->inner_cnt; e++) {
            uint32_t e_end = (e < dop->inner_cnt)
                                     ? diff->inners[dop->inner_start + e].old_off
                                     : op.old_len;
            uint32_t glen = e_end - o_cur;

            for (uint32_t k = 0; k < glen; k++) {
                uint32_t olid = op.old_start + o_cur + k;
                uint32_t nlid = op.new_start + n_cur + k;
                const LineRec *olr = &old_t->lines[olid];
                const LineRec *nlr = &new_t->lines[nlid];

                char *sim = NULL, *rsim = NULL;
                size_t s_len = 0, rs_len = 0;
                if (!reind_line(old_t, olid, op.delta_indent, &sim, &s_len) ||
                    !reind_line(new_t, nlid, (int16_t)-op.delta_indent, &rsim, &rs_len)) {
                    free(sim);
                    free(rsim);
                    patch_free(out);
                    return false;
                }
                bool fok = (s_len == nlr->byte_len) &&
                              (!s_len || memcmp(sim, new_t->src + nlr->byte_off, s_len) == 0);
                bool rok = (rs_len == olr->byte_len) &&
                              (!rs_len || memcmp(rsim, old_t->src + olr->byte_off, rs_len) == 0);
                free(sim);
                free(rsim);

                if (!fok || !rok) {
                    PatchInnerEdit fix;
                    memset(&fix, 0, sizeof(fix));
                    fix.old_off = o_cur + k;
                    fix.old_len = 1;
                    fix.new_off = n_cur + k;
                    fix.new_len = 1;
                    fix.old_text = grab_lines(old_t, olid, 1, &fix.old_text_len);
                    fix.new_text = grab_lines(new_t, nlid, 1, &fix.new_text_len);
                    if (!fix.old_text || !fix.new_text || !push_in(out, fix)) {
                        free(fix.old_text);
                        free(fix.new_text);
                        patch_free(out);
                        return false;
                    }
                    op.inner_cnt++;
                }
            }

            if (e < dop->inner_cnt) {
                const InnerEdit *ied = &diff->inners[dop->inner_start + e];
                PatchInnerEdit ped;
                memset(&ped, 0, sizeof(ped));
                ped.old_off = ied->old_off;
                ped.old_len = ied->old_len;
                ped.new_off = ied->new_off;
                ped.new_len = ied->new_len;
                ped.old_text = grab_lines(old_t, op.old_start + ied->old_off,
                                               ied->old_len, &ped.old_text_len);
                ped.new_text = grab_lines(new_t, op.new_start + ied->new_off,
                                               ied->new_len, &ped.new_text_len);
                if (!ped.old_text || !ped.new_text || !push_in(out, ped)) {
                    free(ped.old_text);
                    free(ped.new_text);
                    patch_free(out);
                    return false;
                }
                op.inner_cnt++;
                o_cur = ied->old_off + ied->old_len;
                n_cur = ied->new_off + ied->new_len;
            }
        }

        if (op.inner_cnt > 1) {
            qsort(&out->inners[op.inner_start], op.inner_cnt,
                  sizeof(PatchInnerEdit), cmp_in_ed);
        }

        if (!push_op(out, op)) {
            patch_free(out);
            return false;
        }
    }

    if (out->op_cnt > 1) {
        qsort(out->ops, out->op_cnt, sizeof(PatchOp), cmp_op);
    }
    return true;
}

void patch_free(MovePatch *p) {
    if (!p) return;
    for (uint32_t i = 0; i < p->op_cnt; i++) {
        free(p->ops[i].delete_text);
        free(p->ops[i].insert_text);
    }
    for (uint32_t i = 0; i < p->inner_cnt; i++) {
        free(p->inners[i].old_text);
        free(p->inners[i].new_text);
    }
    free(p->ops);
    free(p->inners);
    memset(p, 0, sizeof(*p));
}

/* v2 wire fmt (reversible) */
bool patch_serialize(const MovePatch *p, FILE *out) {
    if (!p || !out) return false;
    if (fprintf(out, "# MVDIFF 2\nOLD %u %016" PRIx64 " NEW %u %016" PRIx64 " OPS %u\n",
                p->old_line_cnt, p->old_file_hash,
                p->new_line_cnt, p->new_file_hash, p->op_cnt) < 0) {
        return false;
    }

    for (uint32_t i = 0; i < p->op_cnt; i++) {
        const PatchOp *op = &p->ops[i];
        int rc = 0;

        switch (op->kind) {
        case PATCH_KEEP:
            rc = fprintf(out, "K %u %u %u %u %d %u\n",
                         op->old_start, op->old_len, op->new_start, op->new_len,
                         (int)op->delta_indent, op->inner_cnt);
            break;
        case PATCH_DELETE:
            rc = fprintf(out, "D %u %u %016" PRIx64 " %016" PRIx64 " %zu\n",
                         op->old_start, op->old_len,
                         op->dst_prev_hash, op->dst_next_hash, op->delete_len);
            break;
        case PATCH_INSERT:
            rc = fprintf(out, "I %u %u %016" PRIx64 " %016" PRIx64 " %zu\n",
                         op->new_start, op->new_len,
                         op->dst_prev_hash, op->dst_next_hash, op->insert_len);
            break;
        case PATCH_MOVE:
            /* quarter hashes only needed for drifted move apply */
            rc = fprintf(out,
                         "M %u %u %u %u %d "
                         "%016" PRIx64 " %016" PRIx64 " %016" PRIx64 " "
                         "%016" PRIx64 " %016" PRIx64 " %016" PRIx64 " %016" PRIx64 " "
                         "%u %u %u %u "
                         "%016" PRIx64 " %016" PRIx64 " %016" PRIx64 " %016" PRIx64 " "
                         "%u\n",
                         op->old_start, op->old_len, op->new_start, op->new_len,
                         (int)op->delta_indent,
                         op->block_norm_hash, op->dst_prev_hash, op->dst_next_hash,
                         op->sub_hashes[0], op->sub_hashes[1], op->sub_hashes[2], op->sub_hashes[3],
                         op->sub_lens[0], op->sub_lens[1], op->sub_lens[2], op->sub_lens[3],
                         op->sub_first_line[0], op->sub_first_line[1],
                         op->sub_first_line[2], op->sub_first_line[3],
                         op->inner_cnt);
            break;
        }
        if (rc < 0) return false;

        if (op->kind == PATCH_DELETE) {
            if (fprintf(out, "-%zu\n", op->delete_len) < 0) return false;
            if (op->delete_len && fwrite(op->delete_text, 1, op->delete_len, out) != op->delete_len)
                return false;
            if (fputc('\n', out) == EOF) return false;
        } else if (op->kind == PATCH_INSERT) {
            if (fprintf(out, "+%zu\n", op->insert_len) < 0) return false;
            if (op->insert_len && fwrite(op->insert_text, 1, op->insert_len, out) != op->insert_len)
                return false;
            if (fputc('\n', out) == EOF) return false;
        }

        for (uint32_t k = 0; k < op->inner_cnt; k++) {
            const PatchInnerEdit *ed = &p->inners[op->inner_start + k];
            if (fprintf(out, "E %u %u %u %u %zu %zu\n",
                        ed->old_off, ed->old_len, ed->new_off, ed->new_len,
                        ed->old_text_len, ed->new_text_len) < 0) {
                return false;
            }
            if (ed->old_text_len && fwrite(ed->old_text, 1, ed->old_text_len, out) != ed->old_text_len)
                return false;
            if (fputc('\n', out) == EOF) return false;
            if (ed->new_text_len && fwrite(ed->new_text, 1, ed->new_text_len, out) != ed->new_text_len)
                return false;
            if (fputc('\n', out) == EOF) return false;
        }
    }
    return true;
}

static bool grab_line(const char *buf, size_t len, size_t *pos, char *dst, size_t dcap) {
    if (*pos >= len) return false;
    size_t start = *pos, end = start;
    while (end < len && buf[end] != '\n') end++;
    size_t n = end - start;
    if (n + 1 > dcap) return false;
    memcpy(dst, buf + start, n);
    dst[n] = '\0';
    *pos = (end < len) ? end + 1 : end;
    return true;
}

static bool grab_blob(const char *buf, size_t len, size_t *pos,
                             size_t plen, char **outp) {
    if (*pos + plen + 1 > len) return false;
    char *p = malloc(plen ? plen : 1);
    if (!p) return false;
    if (plen) memcpy(p, buf + *pos, plen);
    *pos += plen;
    if (buf[*pos] != '\n') {
        free(p);
        return false;
    }
    (*pos)++;
    *outp = p;
    return true;
}

bool patch_parse(const char *buf, size_t len, MovePatch *out) {
    if (!buf || !out) return false;
    memset(out, 0, sizeof(*out));

    size_t pos = 0;
    char line[1024];

    if (!grab_line(buf, len, &pos, line, sizeof(line))) return false;
    if (strcmp(line, "# MVDIFF 2") != 0) return false;

    uint32_t nops = 0;
    if (!grab_line(buf, len, &pos, line, sizeof(line))) return false;
    if (sscanf(line, "OLD %u %" SCNx64 " NEW %u %" SCNx64 " OPS %u",
               &out->old_line_cnt, &out->old_file_hash,
               &out->new_line_cnt, &out->new_file_hash, &nops) != 5) {
        return false;
    }

    for (uint32_t i = 0; i < nops; i++) {
        if (!grab_line(buf, len, &pos, line, sizeof(line))) goto fail;

        uint32_t icnt = 0;
        size_t del_len = 0, ins_len = 0;
        PatchOp op;
        memset(&op, 0, sizeof(op));

        if (line[0] == 'K' && line[1] == ' ') {
            int d_ind = 0;
            if (sscanf(line + 2, "%u %u %u %u %d %u",
                       &op.old_start, &op.old_len, &op.new_start, &op.new_len,
                       &d_ind, &icnt) != 6) goto fail;
            op.kind = PATCH_KEEP;
            op.delta_indent = (int16_t)d_ind;
        } else if (line[0] == 'D' && line[1] == ' ') {
            if (sscanf(line + 2, "%u %u %" SCNx64 " %" SCNx64 " %zu",
                       &op.old_start, &op.old_len,
                       &op.dst_prev_hash, &op.dst_next_hash, &del_len) != 5) goto fail;
            op.kind = PATCH_DELETE;
        } else if (line[0] == 'I' && line[1] == ' ') {
            if (sscanf(line + 2, "%u %u %" SCNx64 " %" SCNx64 " %zu",
                       &op.new_start, &op.new_len,
                       &op.dst_prev_hash, &op.dst_next_hash, &ins_len) != 5) goto fail;
            op.kind = PATCH_INSERT;
        } else if (line[0] == 'M' && line[1] == ' ') {
            int d_ind = 0;
            int nmatch = sscanf(
                line + 2,
                "%u %u %u %u %d "
                "%" SCNx64 " %" SCNx64 " %" SCNx64 " "
                "%" SCNx64 " %" SCNx64 " %" SCNx64 " %" SCNx64 " "
                "%u %u %u %u "
                "%" SCNx64 " %" SCNx64 " %" SCNx64 " %" SCNx64 " "
                "%u",
                &op.old_start, &op.old_len, &op.new_start, &op.new_len,
                &d_ind,
                &op.block_norm_hash, &op.dst_prev_hash, &op.dst_next_hash,
                &op.sub_hashes[0], &op.sub_hashes[1], &op.sub_hashes[2], &op.sub_hashes[3],
                &op.sub_lens[0], &op.sub_lens[1], &op.sub_lens[2], &op.sub_lens[3],
                &op.sub_first_line[0], &op.sub_first_line[1],
                &op.sub_first_line[2], &op.sub_first_line[3],
                &icnt);
            if (nmatch != 21) goto fail;
            op.kind = PATCH_MOVE;
            op.delta_indent = (int16_t)d_ind;
        } else {
            goto fail;
        }

        op.inner_start = out->inner_cnt;
        op.inner_cnt = icnt;

        if (op.kind == PATCH_DELETE) {
            size_t plen = 0;
            if (!grab_line(buf, len, &pos, line, sizeof(line)) ||
                sscanf(line, "-%zu", &plen) != 1 || plen != del_len ||
                !grab_blob(buf, len, &pos, plen, &op.delete_text)) {
                goto fail;
            }
            op.delete_len = plen;
        } else if (op.kind == PATCH_INSERT) {
            size_t plen = 0;
            if (!grab_line(buf, len, &pos, line, sizeof(line)) ||
                sscanf(line, "+%zu", &plen) != 1 || plen != ins_len ||
                !grab_blob(buf, len, &pos, plen, &op.insert_text)) {
                goto fail;
            }
            op.insert_len = plen;
        }

        for (uint32_t k = 0; k < icnt; k++) {
            PatchInnerEdit ed;
            memset(&ed, 0, sizeof(ed));
            if (!grab_line(buf, len, &pos, line, sizeof(line)) ||
                sscanf(line, "E %u %u %u %u %zu %zu",
                       &ed.old_off, &ed.old_len, &ed.new_off, &ed.new_len,
                       &ed.old_text_len, &ed.new_text_len) != 6 ||
                !grab_blob(buf, len, &pos, ed.old_text_len, &ed.old_text) ||
                !grab_blob(buf, len, &pos, ed.new_text_len, &ed.new_text) ||
                !push_in(out, ed)) {
                free(ed.old_text);
                free(ed.new_text);
                free(op.delete_text);
                free(op.insert_text);
                goto fail;
            }
        }

        if (!push_op(out, op)) {
            free(op.delete_text);
            free(op.insert_text);
            goto fail;
        }
    }
    return true;

fail:
    patch_free(out);
    return false;
}

static bool emit_blk(const AstTree *src_t, uint32_t s0, uint32_t slen,
                                  int16_t dind,
                                  const PatchInnerEdit *inners, uint32_t inner_cnt,
                                  FILE *out) {
    uint32_t cur = 0;
    for (uint32_t e = 0; e < inner_cnt; e++) {
        const PatchInnerEdit *ed = &inners[e];
        if (ed->old_off > slen || ed->old_off + ed->old_len > slen) return false;
        while (cur < ed->old_off) {
            if (!put_reind_ln(src_t, s0 + cur, dind, out)) return false;
            cur++;
        }
        if (ed->new_text_len && fwrite(ed->new_text, 1, ed->new_text_len, out) != ed->new_text_len)
            return false;
        cur = ed->old_off + ed->old_len;
    }
    while (cur < slen) {
        if (!put_reind_ln(src_t, s0 + cur, dind, out)) return false;
        cur++;
    }
    return true;
}

static bool emit_blk_rev(const AstTree *new_t, uint32_t new_start, uint32_t new_len,
                               int16_t dind,
                               const PatchInnerEdit *inners, uint32_t inner_cnt,
                               FILE *out) {
    int16_t rind = (int16_t)-dind;
    uint32_t cur = 0;
    for (uint32_t e = 0; e < inner_cnt; e++) {
        const PatchInnerEdit *ed = &inners[e];
        if (ed->new_off > new_len || ed->new_off + ed->new_len > new_len) return false;
        while (cur < ed->new_off) {
            if (!put_reind_ln(new_t, new_start + cur, rind, out)) return false;
            cur++;
        }
        if (ed->old_text_len && fwrite(ed->old_text, 1, ed->old_text_len, out) != ed->old_text_len)
            return false;
        cur = ed->new_off + ed->new_len;
    }
    while (cur < new_len) {
        if (!put_reind_ln(new_t, new_start + cur, rind, out)) return false;
        cur++;
    }
    return true;
}

bool patch_apply_exact(const AstTree *old_t, const MovePatch *p, FILE *out) {
    if (!old_t || !p || !out) return false;
    if (old_t->line_cnt != p->old_line_cnt || raw_fhash(old_t) != p->old_file_hash)
        return false;

    for (uint32_t i = 0; i < p->op_cnt; i++) {
        const PatchOp *op = &p->ops[i];
        switch (op->kind) {
        case PATCH_DELETE:
            continue;
        case PATCH_INSERT:
            if (op->insert_len && fwrite(op->insert_text, 1, op->insert_len, out) != op->insert_len)
                return false;
            continue;
        case PATCH_KEEP:
        case PATCH_MOVE: {
            if (op->old_start + op->old_len > old_t->line_cnt) return false;
            const PatchInnerEdit *inners = op->inner_cnt ? &p->inners[op->inner_start] : NULL;
            if (!emit_blk(old_t, op->old_start, op->old_len,
                                       op->delta_indent, inners, op->inner_cnt, out))
                return false;
            break;
        }
        }
    }
    return true;
}

bool patch_apply_reverse(const AstTree *new_t, const MovePatch *p, FILE *out) {
    if (!new_t || !p || !out) return false;
    if (new_t->line_cnt != p->new_line_cnt || raw_fhash(new_t) != p->new_file_hash)
        return false;

    const PatchOp **order = p->op_cnt ? malloc((size_t)p->op_cnt * sizeof(*order)) : NULL;
    if (p->op_cnt && !order) return false;

    uint32_t cnt = 0;
    for (uint32_t i = 0; i < p->op_cnt; i++) {
        if (p->ops[i].kind != PATCH_INSERT) order[cnt++] = &p->ops[i];
    }
    if (cnt > 1) qsort(order, cnt, sizeof(*order), cmp_op_old);

    bool ok = true;
    for (uint32_t i = 0; i < cnt && ok; i++) {
        const PatchOp *op = order[i];
        if (op->kind == PATCH_DELETE) {
            if (op->delete_len && fwrite(op->delete_text, 1, op->delete_len, out) != op->delete_len)
                ok = false;
        } else {
            if (op->new_start + op->new_len > new_t->line_cnt) {
                ok = false;
                break;
            }
            const PatchInnerEdit *inners = op->inner_cnt ? &p->inners[op->inner_start] : NULL;
            ok = emit_blk_rev(new_t, op->new_start, op->new_len,
                                    op->delta_indent, inners, op->inner_cnt, out);
        }
    }

    free(order);
    return ok;
}

