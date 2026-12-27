// Helpers for writing fixes, kept apart from the runner (patch.c).
#include "fix.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void (*wt_log_sink)(const char *line);
int (*wt_native_ready)(const char *feature);
double (*wt_number)(const char *section, const char *key, double fallback);

void wt_log(const char *format, ...) {
    char line[1024];
    va_list args;
    va_start(args, format);
    vsnprintf(line, sizeof line, format, args);
    va_end(args);
    if (wt_log_sink) wt_log_sink(line);
}

HlOp wt_op(int op, int n, ...) {
    HlOp o;
    memset(&o, 0, sizeof o);
    o.op = op;
    o.n = n;
    va_list args;
    va_start(args, n);
    for (int i = 0; i < n; i++) o.a[i] = va_arg(args, int);
    va_end(args);
    return o;
}

int wt_findex(HlCode *c, int function) { return c->functions[function].findex; }

int wt_string_global(HlCode *c, const char *s) {
    int tstring = hl_find_type(c, HOBJ, "String");
    for (int g = 0; g < c->nglobals; g++) {
        int i = c->global_string[g];
        if (i >= 0 && c->globals[g] == tstring && c->strings[i].len == (int)strlen(s) &&
            !memcmp(c->strings[i].s, s, c->strings[i].len))
            return g;
    }
    return -1;
}

int wt_fun_type(HlCode *c, int nargs, int arg0, int arg1, int ret) {
    for (int i = 0; i < c->ntypes; i++) {
        const HlType *t = &c->types[i];
        if (t->kind == HFUN && t->nargs == nargs && t->ret == ret && (nargs < 1 || t->args[0] == arg0) &&
            (nargs < 2 || t->args[1] == arg1))
            return i;
    }
    return -1;
}

int wt_signature(HlCode *c, int function, const char *expected) {
    const char *got = hl_type_name(c, c->functions[function].type);
    if (strcmp(got, expected)) {
        char name[256];
        hl_function_name(c, c->functions[function].findex, 0, name, sizeof name);
        wt_log("  %s is %s, expected %s", name, got, expected);
        return 0;
    }
    return 1;
}

typedef struct {
    HlCode *c;
    const HlFun *f;
    const WtPat *p;
    int n, fits, deepest;
    WtFound fit[2];
    int partial[WT_PAT_LINES];
} Search;

static int line_fits(Search *s, int k, int at, int *reg) {
    const WtPat *line = &s->p[k];
    const HlOp *o = &s->f->ops[at];
    if (o->op != line->op) return 0;
    char name[512];
    if (line->name && strcmp(hl_op_name(s->c, s->f->regs, o, name, sizeof name), line->name)) return 0;
    if (!line->regs) return 1;
    int regs[HL_OP_MAX], n = hl_op_regs(o, regs);
    if ((int)strlen(line->regs) != n) return 0;
    for (int i = 0; i < n; i++) {
        char letter = line->regs[i];
        if (letter == '_') continue;
        if (letter < 'A' || letter > 'Z') return 0;
        int *r = &reg[letter - 'A'];
        if (*r < 0) *r = regs[i];
        else if (*r != regs[i]) return 0;
    }
    return 1;
}

static void search(Search *s, int k, int from, const int *reg, int *at) {
    if (k == s->n) {
        memcpy(s->fit[s->fits].at, at, sizeof s->fit[0].at);
        memcpy(s->fit[s->fits].reg, reg, sizeof s->fit[0].reg);
        s->fits++;
        return;
    }
    int last = k == 0 || s->p[k].later ? s->f->nops - 1 : from;
    for (int i = from; i <= last && i < s->f->nops && s->fits < 2; i++) {
        int bound[26];
        memcpy(bound, reg, sizeof bound);
        if (!line_fits(s, k, i, bound)) continue;
        at[k] = i;
        if (k + 1 > s->deepest) s->deepest = k + 1, memcpy(s->partial, at, sizeof s->partial);
        search(s, k + 1, i + 1, bound, at);
    }
}

#define WT_MAX_NEXT (HL_OP_MAX + 256)

// The handler of every try op k is in: where it goes if it throws.
static int handlers(const HlFun *f, int k, int *to) {
    int n = 0;
    for (int t = 0; t < k; t++)
        if (f->ops[t].op == OTrap && f->ops[t].a[1] > k) to[n++] = f->ops[t].a[1];
    return n;
}

// Where control goes after op k: on, its jumps (a Switch's cases; past them it goes on), and its handlers.
static int successors(const HlFun *f, int k, int *to) {
    HlOp *o = (HlOp *)&f->ops[k];
    int n = 0;
    if (k + 1 < f->nops && o->op != OJAlways && o->op != ORet && o->op != OThrow && o->op != ORethrow) to[n++] = k + 1;
    if (o->op == OSwitch)
        for (int i = 0; i < o->a[1]; i++) to[n++] = *hl_jump_target(o, i);
    else if (hl_is_jump(o->op))
        to[n++] = *hl_jump_target(o, 0);
    return n + handlers(f, k, to + n);
}

static int **predecessors(const HlFun *f, int **count_out) {
    int *count = (int *)calloc(f->nops, sizeof(int)), **preds = (int **)calloc(f->nops, sizeof(int *)), to[WT_MAX_NEXT];
    for (int pass = 0; pass < 2; pass++) {
        for (int k = 0; k < f->nops; k++)
            for (int i = 0, n = successors(f, k, to); i < n; i++) {
                if (pass) preds[to[i]][count[to[i]]++] = k;
                else count[to[i]]++;
            }
        for (int k = 0; !pass && k < f->nops; k++) preds[k] = (int *)malloc((count[k] + 1) * sizeof(int)), count[k] = 0;
    }
    *count_out = count;
    return preds;
}

int wt_reads(const HlOp *o, int r) {
    int regs[HL_OP_MAX], n = hl_op_regs(o, regs);
    for (int i = 0; i < n; i++) // the register an op writes comes first, and Incr and Decr read it too
        if (regs[i] == r && (i || hl_op_writes(o) != r || o->op == OIncr || o->op == ODecr)) return 1;
    return 0;
}

int wt_unread(const HlFun *f, int at, int r) {
    for (int k = 0; k < f->nops; k++)
        if (f->ops[k].op == ORef && f->ops[k].a[1] == r) return 0; // read through the reference anywhere
    char *seen = (char *)calloc(f->nops, 1);
    int *stack = (int *)malloc(f->nops * sizeof(int)), n = 0, ok = 1, to[WT_MAX_NEXT];
    stack[n++] = at, seen[at] = 1;
    while (n && ok) {
        int k = stack[--n];
        if (wt_reads(&f->ops[k], r)) ok = 0;
        else // an op that writes r may throw before it does
            for (int i = 0, m = hl_op_writes(&f->ops[k]) == r ? handlers(f, k, to) : successors(f, k, to); i < m; i++)
                if (!seen[to[i]]) seen[to[i]] = 1, stack[n++] = to[i];
    }
    free(seen), free(stack);
    return ok;
}

int wt_can_skip(HlCode *c, const HlFun *f, int from, int to) {
    for (int k = from; k < to; k++) {
        int r = hl_op_writes(&f->ops[k]);
        if (r >= 0 && c->types[f->regs[r]].kind != HVOID && !wt_unread(f, to, r)) return 0; // a void holds nothing
    }
    return 1;
}

static int acts(int op) {
    switch (op) {
    case OCall0: case OCall1: case OCall2: case OCall3: case OCall4: case OCallN: case OCallMethod: case OCallThis:
    case OCallClosure: case OSetField: case OSetThis: case OSetGlobal: case ODynSet: case OSetI8: case OSetI16:
    case OSetMem: case OSetArray: case OSetref: case OSetEnumField: case OThrow: case ORethrow:
    case OTrap: case OEndTrap: // a jump past one of the two leaves the VM's handlers unpaired
        return 1;
    default:
        return 0;
    }
}

int wt_skips_only(HlCode *c, const HlFun *f, int from, int to, const char *const *known, const char *what) {
    for (int k = from; k < to; k++) {
        if (!acts(f->ops[k].op)) continue;
        char name[512];
        hl_op_name(c, f->regs, &f->ops[k], name, sizeof name);
        const char *const *s = known;
        while (*s && strcmp(*s, name)) s++;
        if (*s) continue;
        wt_log("  %s: op %d does what the fix does not know (%s)", what, k, name[0] ? name : "no name");
        return 0;
    }
    return 1;
}

int wt_jumps_to(const HlFun *f, int at, const int *except, int n) {
    int count = 0;
    for (int k = 0; k < f->nops; k++) {
        HlOp *o = (HlOp *)&f->ops[k];
        int skip = !hl_is_jump(o->op);
        for (int i = 0; i < n; i++) skip |= except[i] == k;
        for (int t = 0; !skip && t < (o->op == OSwitch ? o->a[1] : 1); t++) count += *hl_jump_target(o, t) == at;
    }
    return count;
}

// Whether every path into op `to` comes through op `from`, with nothing else writing r on the way.
static int holds(const HlFun *f, int **preds, const int *npreds, int from, int to, int r) {
    for (int k = 0; k < f->nops; k++) // written through a reference, or by an exception from anywhere in a try
        if ((f->ops[k].op == ORef && f->ops[k].a[1] == r) || (f->ops[k].op == OTrap && f->ops[k].a[0] == r)) return 0;
    char *seen = (char *)calloc(f->nops, 1);
    int *stack = (int *)malloc(f->nops * sizeof(int)), n = 0, ok = 1;
    for (int i = 0; i < npreds[to]; i++)
        if (!seen[preds[to][i]]) seen[preds[to][i]] = 1, stack[n++] = preds[to][i];
    while (n && ok) {
        int k = stack[--n];
        if (k == from) continue;
        if (k == 0 || (r >= 0 && hl_op_writes(&f->ops[k]) == r)) ok = 0; // the function's start, or another value
        for (int i = 0; ok && i < npreds[k]; i++)
            if (!seen[preds[k][i]]) seen[preds[k][i]] = 1, stack[n++] = preds[k][i];
    }
    free(seen), free(stack);
    return ok;
}

static void free_preds(const HlFun *f, int **preds, int *npreds) {
    for (int k = 0; preds && k < f->nops; k++) free(preds[k]);
    free(preds), free(npreds);
}

int wt_holds(const HlFun *f, int from, int to, int reg) {
    int *npreds, **preds = predecessors(f, &npreds), r = holds(f, preds, npreds, from, to, reg);
    free_preds(f, preds, npreds);
    return r;
}

int wt_match(HlCode *c, const HlFun *f, const WtPat *p, int n, WtFound *found, const char *what) {
    if (n > WT_PAT_LINES) return wt_log("  %s: more than %d lines", what, WT_PAT_LINES), -1;
    Search s = {c, f, p, n, 0, 0, {{{0}}}, {0}};
    int reg[26], at[WT_PAT_LINES];
    for (int i = 0; i < 26; i++) reg[i] = -1;
    search(&s, 0, 0, reg, at);
    if (!s.fits) {
        if (!s.deepest) wt_log("  %s: not found", what);
        else wt_log("  %s: lines 1-%d fit at ops %d-%d, line %d does not", what, s.deepest, s.partial[0],
                    s.partial[s.deepest - 1], s.deepest + 1);
        return -1;
    }
    if (s.fits > 1) {
        int k = 0;
        while (s.fit[0].at[k] == s.fit[1].at[k]) k++;
        wt_log("  %s: fits more than once (line %d at op %d or %d)", what, k + 1, s.fit[0].at[k], s.fit[1].at[k]);
        return -1;
    }
    *found = s.fit[0];
    for (int k = 1; k < n; k++)
        if (!p[k].later && wt_jumps_to(f, found->at[k], NULL, 0)) {
            wt_log("  %s: a jump lands on op %d, inside the pattern", what, found->at[k]);
            return -1;
        }
    int **preds = NULL, *npreds = NULL, ok = 1;
    for (int letter = 0; letter < 26 && ok; letter++) {
        int first = -1;
        for (int k = 0; k < n && ok; k++) {
            if (!p[k].regs || !strchr(p[k].regs, 'A' + letter)) continue;
            if (first < 0) {
                first = k;
                continue;
            }
            if (!preds) preds = predecessors(f, &npreds);
            if (!holds(f, preds, npreds, found->at[first], found->at[k], found->reg[letter])) {
                wt_log("  %s: %c at op %d may not be what it was at op %d", what, 'A' + letter, found->at[k], found->at[first]);
                ok = 0;
            }
        }
    }
    free_preds(f, preds, npreds);
    return ok ? 0 : -1;
}

int wt_expect(HlCode *c, const HlFun *f, int at, int op, const char *callee) {
    if (at >= f->nops || f->ops[at].op != op) {
        wt_log("  op %d is not the expected %d", at, op);
        return 0;
    }
    if (callee) {
        char name[512];
        hl_function_name(c, f->ops[at].a[1], 0, name, sizeof name);
        if (strcmp(name, callee)) {
            wt_log("  op %d calls %s, expected %s", at, name, callee);
            return 0;
        }
    }
    return 1;
}
