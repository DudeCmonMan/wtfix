// Spline.copy is this.load(other.save()); load takes a point object as is, so during copy the base save hands over
// the points themselves, not dynamic copies. other.save() stays virtual, so subclasses that save more still do.
#include "../fix.h"

static const WtTarget targets[] = {
    {"hrt.prefab.l3d.Spline.copy", 0xa693139073774133ull, "(hrt.prefab.l3d.Spline,hrt.prefab.Prefab)->void"},
    {"hrt.prefab.l3d.Spline.save", 0xafb4437fce471d58ull, "(hrt.prefab.l3d.Spline)->dynamic"},
    {"hrt.prefab.l3d.Spline.load", 0x083314c1ed1f24e4ull},                // gives each point to SplinePoint.load
    {"hrt.prefab.l3d.SplinePoint.load", 0x30a085833911acc8ull},           // copies a SplinePoint it is given
    {"hrt.prefab.l3d.$SplinePoint.__constructor__", 0x6da8cdae3c9625beull}, // allocates the vectors load copies into
};

static int fun_type(HlCode *c, int nargs, int arg, int ret) {
    for (int i = 0; i < c->ntypes; i++) {
        const HlType *t = &c->types[i];
        if (t->kind == HFUN && t->nargs == nargs && t->ret == ret && (!nargs || t->args[0] == arg)) return i;
    }
    return -1;
}

// Every op from Prefab.copy to the return: the other spline's save goes to this one's load and nowhere else.
static const WtPat round_trip[] = {
    {OCall2, "hrt.prefab.Prefab.copy"},
    {OSafeCast, "hrt.prefab.l3d.Spline", "O_"},
    {ONullCheck, NULL, "O"},
    {OCall1, "hrt.prefab.l3d.Spline.save", "DO"},
    {OCall2, "hrt.prefab.l3d.Spline.load", "V_D"},
    {ORet, NULL, "V"},
};
// A point's save R = SplinePoint.save(P), pushed onto the array saved as `field`, which load reads back.
static int find_save(HlCode *c, const HlFun *f, const char *field, WtFound *m) {
    const WtPat save[] = {
        {OCall2, "hl.types.$ArrayDyn.alloc", "A__"},
        {OCall1, "hrt.prefab.l3d.SplinePoint.save", "RP", 1},
        {OCall2, "hl.types.ArrayDyn.push", "_AR"},
        {OSetField, field, "_A", 1},
    };
    if (wt_match(c, f, save, 4, m, field) || c->types[f->regs[WT_REG(*m, 'R')]].kind != HDYN) return -1;
    if (!wt_unread(f, m->at[2] + 1, WT_REG(*m, 'R'))) // a write to it would reach the live point
        return wt_log("  %s: the saved point is read after its push", field), -1;
    return 0;
}

// Before a point's save: if copying, R = the point itself.
static void point_or_save(HlFun *f, const WtFound *m, int copying, int flag) {
    int at = m->at[1];
    HlOp ops[] = {
        wt_op(OCall0, 2, flag, copying),
        wt_op(OJFalse, 2, flag, at),     // not copying: the save as built
        wt_op(OUnsafeCast, 2, WT_REG(*m, 'R'), WT_REG(*m, 'P')),
        wt_op(OJAlways, 1, at + 1),      // past the save
    };
    hl_fun_insert(f, at, ops, 4);
}

static int apply(HlCode *c, HlEdit *e, const int *fn) {
    int tbool = hl_find_type(c, HBOOL, NULL), tvoid = hl_find_type(c, HVOID, NULL), tdyn = hl_find_type(c, HDYN, NULL);
    int set_type = fun_type(c, 1, tbool, tvoid), ask_type = fun_type(c, 0, -1, tbool);
    HlFun *copy = hl_fun_decode(c, fn[0]), *save = hl_fun_decode(c, fn[1]);
    WtFound m, pts, smp;
    int ok = copy && save && set_type >= 0 && ask_type >= 0 && tdyn >= 0 &&
             !wt_match(c, copy, round_trip, 6, &m, "the copy") &&
             !find_save(c, save, "points", &pts) && !find_save(c, save, "localSamples", &smp);
    if (!ok) {
        hl_fun_free(copy), hl_fun_free(save);
        return -1;
    }
    int mode = hl_edit_native(e, "wtfix", "spline_copy_mode", set_type);
    int copying = hl_edit_native(e, "wtfix", "spline_copying", ask_type);

    int flag = save->nregs;
    save->regs[save->nregs++] = tbool;
    int samples_later = smp.at[1] > pts.at[1]; // the later first, so the other is still where it was
    point_or_save(save, samples_later ? &smp : &pts, copying, flag);
    point_or_save(save, samples_later ? &pts : &smp, copying, flag);

    // copy: Prefab.copy; cast; null check; mode(true); try { d = other.save() } catch { mode(false); rethrow };
    // mode(false); this.load(d); return.
    int rb = copy->nregs, re = copy->nregs + 1, rvoid = WT_REG(m, 'V'), saved = m.at[3], load = m.at[4];
    copy->regs[copy->nregs++] = tbool;
    copy->regs[copy->nregs++] = tdyn;
    HlOp after[] = {wt_op(OEndTrap, 1, 1), wt_op(OBool, 2, rb, 0), wt_op(OCall1, 3, rvoid, mode, rb)};
    hl_fun_insert(copy, load, after, 3);
    int handler = copy->nops;
    HlOp failed[] = {wt_op(OBool, 2, rb, 0), wt_op(OCall1, 3, rvoid, mode, rb), wt_op(ORethrow, 1, re)};
    hl_fun_insert(copy, handler, failed, 3);
    HlOp before[] = {wt_op(OBool, 2, rb, 1), wt_op(OCall1, 3, rvoid, mode, rb), wt_op(OTrap, 2, re, handler)};
    hl_fun_insert(copy, saved, before, 3);

    int r = hl_edit_replace(e, fn[1], save) || hl_edit_replace(e, fn[0], copy) ? -1 : 0;
    hl_fun_free(copy), hl_fun_free(save);
    return r;
}

const WtFix fix_splinecopy = {"splinecopy", "spline copies skip the save/load round trip", targets, 5, apply};
