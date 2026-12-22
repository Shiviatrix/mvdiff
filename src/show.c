#include "show.h"

#include <stdlib.h>
#include <string.h>

#define CTX_N 2

typedef struct {
    bool mv;
    bool ed;
    bool ed_only;
    bool big_only;
    bool reind_only;
} Flt;

static const char *c_red(bool c)   { return c ? "\x1b[31m" : ""; }
static const char *c_grn(bool c)   { return c ? "\x1b[32m" : ""; }
static const char *c_cyn(bool c)   { return c ? "\x1b[36m" : ""; }
static const char *c_bold(bool c)  { return c ? "\x1b[1m"  : ""; }
static const char *c_reset(bool c) { return c ? "\x1b[0m"  : ""; }

static void put_ln(const AstTree *t, uint32_t lid, FILE *out) {
    const LineRec *lr = &t->lines[lid];
    const char *s = t->src + lr->byte_off;
    size_t n = lr->byte_len;
    while (n > 0 && (s[n-1] == '\n' || s[n-1] == '\r')) --n;
    if (n) fwrite(s, 1, n, out);
    fputc('\n', out);
}

static bool prompt_ch(const char *msg, char *chp) {
    char buf[64];
    fprintf(stderr, "%s", msg);
    fflush(stderr);
    if (!fgets(buf, sizeof(buf), stdin)) return false;
    for (size_t i = 0; buf[i]; i++) {
        char c = buf[i];
        if (c == ' ' || c == '\t') continue;
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        *chp = c;
        return true;
    }
    *chp = '\0';
    return true;
}

// quick 20-questions filter for noisy diffs
static void ask_flt(const DiffResult *dr, Flt *f) {
    bool hm = false, hem = false, hpm = false;
    bool hbm = false, hsm = false, hri = false;
    bool he = false;

    for (uint32_t i = 0; i < dr->op_cnt; i++) {
        const DiffOp *op = &dr->ops[i];
        switch (op->kind) {
        case DIFF_MOVE:
            hm = true;
            if (op->inner_cnt) hem = true;
            else hpm = true;
            if (op->old_len >= 20) hbm = true;
            else hsm = true;
            if (op->delta_indent) hri = true;
            break;
        case DIFF_KEEP:
            if (op->inner_cnt) he = true;
            break;
        case DIFF_DELETE:
        case DIFF_INSERT:
            he = true;
            break;
        }
    }

    char ch = 0;
    if (hm && he) {
        if (prompt_ch("? show [m]oves / [e]dits / [a]ll: ", &ch)) {
            if (ch == 'm') f->ed = false;
            else if (ch == 'e') f->mv = false;
        }
    }
    if (f->mv && hem && hpm) {
        if (prompt_ch("? only moves with inner edits [y/n]: ", &ch) && ch == 'y')
            f->ed_only = true;
    }
    if (f->mv && hbm && hsm) {
        if (prompt_ch("? only big moves >=20 lines [y/n]: ", &ch) && ch == 'y')
            f->big_only = true;
    }
    if (f->mv && hri && !f->ed_only) {
        if (prompt_ch("? only reindented moves [y/n]: ", &ch) && ch == 'y')
            f->reind_only = true;
    }
}

static bool chk_flt(const DiffOp *op, const Flt *f) {
    switch (op->kind) {
    case DIFF_MOVE:
        if (!f->mv) return false;
        if (f->ed_only && !op->inner_cnt) return false;
        if (f->big_only && op->old_len < 20) return false;
        if (f->reind_only && !op->delta_indent) return false;
        return true;
    case DIFF_KEEP:
        return f->ed && op->inner_cnt > 0;
    case DIFF_DELETE:
    case DIFF_INSERT:
        return f->ed;
    }
    return false;
}

static void show_blk(const AstTree *ot, const AstTree *nt,
                     const DiffResult *dr, const DiffOp *op,
                     bool col, FILE *out) {
    if (op->kind == DIFF_MOVE) {
        fprintf(out, "%s@@ -%u,%u +%u,%u @@%s move (%u line%s",
                c_cyn(col), op->old_start + 1, op->old_len,
                op->new_start + 1, op->new_len, c_reset(col),
                op->old_len, op->old_len == 1 ? "" : "s");
        if (op->delta_indent != 0)
            fprintf(out, ", %+d indent", (int)op->delta_indent);
        if (op->inner_cnt > 0)
            fprintf(out, ", %u edit%s", op->inner_cnt, op->inner_cnt == 1 ? "" : "s");
        fprintf(out, ")\n");
    } else {
        fprintf(out, "%s@@ -%u,%u +%u,%u @@%s\n",
                c_cyn(col), op->old_start + 1, op->old_len,
                op->new_start + 1, op->new_len, c_reset(col));
    }

    if (!op->inner_cnt) {
        uint32_t sn = (op->old_len < 2) ? op->old_len : 2;
        for (uint32_t k = 0; k < sn; k++) {
            fputc(' ', out);
            put_ln(nt, op->new_start + k, out);
        }
        if (op->old_len > sn)
            fprintf(out, " ... (%u identical moved lines)\n", op->old_len - sn);
        return;
    }

    uint32_t pe = 0;
    for (uint32_t e = 0; e < op->inner_cnt; e++) {
        const InnerEdit *ed = &dr->inners[op->inner_start + e];
        uint32_t lo = (ed->old_off > CTX_N) ? (ed->old_off - CTX_N) : 0;
        if (lo < pe) lo = pe;
        if (lo > pe)
            fprintf(out, " ... (%u unchanged lines)\n", lo - pe);

        for (uint32_t k = lo; k < ed->old_off; k++) {
            fputc(' ', out);
            put_ln(ot, op->old_start + k, out);
        }

        for (uint32_t k = 0; k < ed->old_len; k++) {
            uint32_t lid = op->old_start + ed->old_off + k;
            fprintf(out, "%s-", c_red(col));
            put_ln(ot, lid, out);
            fprintf(out, "%s", c_reset(col));
        }

        for (uint32_t k = 0; k < ed->new_len; ++k) {
            uint32_t lid = op->new_start + ed->new_off + k;
            fprintf(out, "%s+", c_grn(col));
            put_ln(nt, lid, out);
            fprintf(out, "%s", c_reset(col));
        }

        uint32_t alo = ed->old_off + ed->old_len;
        uint32_t nxt = (e + 1 < op->inner_cnt)
                           ? dr->inners[op->inner_start + e + 1].old_off
                           : op->old_len;
        uint32_t ahi = alo + CTX_N;
        if (ahi > nxt) ahi = nxt;
        for (uint32_t k = alo; k < ahi; k++) {
            fputc(' ', out);
            put_ln(ot, op->old_start + k, out);
        }
        pe = ahi;
    }

    if (pe < op->old_len)
        fprintf(out, " ... (%u unchanged lines)\n", op->old_len - pe);
}

static void show_top(const AstTree *t, const DiffOp *op,
                     bool col, FILE *out) {
    bool del = (op->kind == DIFF_DELETE);
    uint32_t st = del ? op->old_start : op->new_start;
    uint32_t len = del ? op->old_len : op->new_len;
    const char *ec = del ? c_red(col) : c_grn(col);

    if (del) {
        fprintf(out, "%s@@ -%u,%u +%u,0 @@%s\n",
                c_cyn(col), op->old_start + 1, op->old_len,
                op->new_start + (op->new_len ? 1 : 0), c_reset(col));
    } else {
        fprintf(out, "%s@@ -%u,0 +%u,%u @@%s\n",
                c_cyn(col), op->old_start + (op->old_len ? 1 : 0),
                op->new_start + 1, op->new_len, c_reset(col));
    }

    uint32_t sn = (len < 12) ? len : 12;
    for (uint32_t k = 0; k < sn; k++) {
        fprintf(out, "%s%c", ec, del ? '-' : '+');
        put_ln(t, st + k, out);
        fprintf(out, "%s", c_reset(col));
    }
    if (len > sn)
        fprintf(out, " ... (%u more lines)\n", len - sn);
}

bool mvdiff_show(const AstTree *old_t, const AstTree *new_t,
                 const DiffResult *diff,
                 const char *old_name, const char *new_name,
                 bool use_color, bool interactive, FILE *out) {
    if (!old_t || !new_t || !diff || !out) return false;
    if (!old_name) old_name = "old";
    if (!new_name) new_name = "new";

    uint32_t nm = 0;
    for (uint32_t i = 0; i < diff->op_cnt; i++)
        if (diff->ops[i].kind == DIFF_MOVE) nm++;

    fprintf(out, "%sdiff --mvdiff %s %s%s\n",
            c_bold(use_color), old_name, new_name, c_reset(use_color));
    fprintf(out, "%s--- %s\n+++ %s%s\n",
            c_bold(use_color), old_name, new_name, c_reset(use_color));

    Flt flt = { true, true, false, false, false };
    if (interactive) ask_flt(diff, &flt);

    uint32_t shown = 0;
    for (uint32_t i = 0; i < diff->op_cnt; ++i) {
        const DiffOp *op = &diff->ops[i];
        if (!chk_flt(op, &flt)) continue;
        ++shown;
        switch (op->kind) {
        case DIFF_MOVE:
        case DIFF_KEEP:
            show_blk(old_t, new_t, diff, op, use_color, out);
            break;
        case DIFF_DELETE:
        case DIFF_INSERT:
            show_top(op->kind == DIFF_DELETE ? old_t : new_t, op, use_color, out);
            break;
        }
    }

    if (!shown) {
        if (diff->inserted_lines == 0 && diff->deleted_lines == 0 && nm == 0)
            fprintf(out, "files are identical (ignoring leading whitespace)\n");
        else
            fprintf(out, "no changes matched filter\n");
    }

    fprintf(out, " %u move%s (%u lines), %u insertion%s(%s+%s), %u deletion%s(%s-%s)\n",
            nm, nm == 1 ? "" : "s", diff->moved_lines,
            diff->inserted_lines, diff->inserted_lines == 1 ? "" : "s",
            c_grn(use_color), c_reset(use_color),
            diff->deleted_lines, diff->deleted_lines == 1 ? "" : "s",
            c_red(use_color), c_reset(use_color));

    return true;
}
