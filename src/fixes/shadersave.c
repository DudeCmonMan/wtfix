// After a new shader the game writes its whole list of them again on the main thread: now a thread does it, with the
// game's own code, on copies of the lists, as the game adds to them and the save sorts them. The thread is libhl's own: the
// game's Thread.create keeps an event loop for each one it ever made.
#include <string.h>
#include "../fix.h"

enum { T_DIRTY, T_SAVE, T_WRITE, T_COPY, T_COUNT };
static const WtTarget targets[T_COUNT] = {
    {"hxsl.CacheFile2.set_isDirty", 0x9f56172a417c0a66ull, "(hxsl.CacheFile2,bool)->bool"},
    {"hxsl.CacheFile2.saveIfModified", 0xafd561532212482cull, "(hxsl.CacheFile2)->void"}, // copied
    {"hxsl.CacheFile2._save", 0x7a216000e5ee1b08ull}, // copied, run whole on the thread. op 285: the file r3, its bytes r56
    {"hl.types.ArrayObj.copy", 0},                    // called as is
};

static const WtPat timer[] = {
    {OInstanceClosure, "hxsl.CacheFile2.saveIfModified", "C_"}, // what the timer calls
    {OCall2, "haxe.$Timer.delay", "_C_", 1},
};
static const WtPat saves[] = {{OCall1, "hxsl.CacheFile2._save"}};

// _save, its file written whole or not at all.
static int written(HlCode *c, HlEdit *e, const int *fn) {
    enum { R_VOID = 2, R_PATH = 3, R_BYTES = 56, FILE_ = 285 };
    int tbytes = hl_find_type(c, HBYTES, NULL), ti32 = hl_find_type(c, HI32, NULL), type = -1;
    for (int i = 0; i < c->ntypes && type < 0; i++)
        if (c->types[i].kind == HFUN && !strcmp(hl_type_name(c, i), "(bytes,bytes,i32)->void")) type = i;
    HlFun *f = type < 0 ? NULL : hl_fun_decode(c, fn[T_WRITE]);
    int made = -1;
    if (f && wt_expect(c, f, FILE_, OCall2, "sys.io.$File.saveBytes")) {
        int path = f->nregs, bytes = path + 1, size = path + 2;
        f->regs[path] = f->regs[bytes] = tbytes, f->regs[size] = ti32, f->nregs += 3;
        const HlOp fields[] = {
            wt_op(OField, 3, path, R_PATH, hl_type_field(c, f->regs[R_PATH], "bytes")),
            wt_op(OField, 3, bytes, R_BYTES, hl_type_field(c, f->regs[R_BYTES], "b")),
            wt_op(OField, 3, size, R_BYTES, hl_type_field(c, f->regs[R_BYTES], "length")),
        };
        f->ops[FILE_] = wt_op(OCall3, 5, R_VOID, hl_edit_native(e, "wtfix", "shaders_write", type), path, bytes, size);
        hl_fun_insert(f, FILE_, fields, 3);
        made = hl_edit_add(e, f);
    }
    hl_fun_free(f);
    return made;
}

static int apply(HlCode *c, HlEdit *e, const int *fn) {
    if (!wt_signature(c, fn[T_COPY], "(hl.types.ArrayObj)->hl.types.ArrayObj")) return -1;
    int create = hl_find_native(c, "std", "thread_create");
    if (create < 0) return wt_log("  no std@thread_create"), -1;
    const HlType *start = &c->types[c->natives[create].type];
    int write = written(c, e, fn);
    if (write < 0) return -1;

    enum { THIS, COPY, LIST, FILE_, JOB, THREAD, VOID, NREGS };
    int tthis = c->functions[fn[T_SAVE]].regs[0], outfile = hl_type_field(c, tthis, "outFile");
    const int regs[NREGS] = {
        [THIS] = tthis, [COPY] = tthis, [LIST] = hl_find_type(c, HOBJ, "hl.types.ArrayObj"), [FILE_] = hl_field_type(c, tthis, outfile),
        [JOB] = start->args[0], [THREAD] = start->ret, [VOID] = hl_find_type(c, HVOID, NULL),
    };
    static const char *const lists[] = {"linkers", "batchers", "runtimesDefault", "runtimesBatch", "runtimesCompute"};
    enum { NLISTS = sizeof lists / sizeof lists[0] };
    HlOp ops[NLISTS * 3 + 6];
    int n = 0;
    ops[n++] = wt_op(ONew, 1, COPY);
    for (int i = 0; i < NLISTS; i++) {
        int field = hl_type_field(c, tthis, lists[i]);
        if (field < 0 || hl_field_type(c, tthis, field) != regs[LIST]) return wt_log("  no list %s", lists[i]), -1;
        ops[n++] = wt_op(OField, 3, LIST, THIS, field);
        ops[n++] = wt_op(OCall1, 3, LIST, wt_findex(c, fn[T_COPY]), LIST);
        ops[n++] = wt_op(OSetField, 3, COPY, field, LIST);
    }
    ops[n++] = wt_op(OField, 3, FILE_, THIS, outfile);
    ops[n++] = wt_op(OSetField, 3, COPY, outfile, FILE_);
    ops[n++] = wt_op(OInstanceClosure, 3, JOB, write, COPY);
    ops[n++] = wt_op(OCall1, 3, THREAD, c->natives[create].findex, JOB);
    ops[n++] = wt_op(ORet, 1, VOID);

    HlFun *save = hl_fun_decode(c, fn[T_SAVE]), *dirty = hl_fun_decode(c, fn[T_DIRTY]);
    WtFound s, d;
    int failed = !save || !dirty || wt_match(c, save, saves, 1, &s, "the save") ||
                 wt_match(c, dirty, timer, 2, &d, "what the timer calls");
    if (!failed) {
        HlFun *behind = hl_fun_new(c->functions[fn[T_WRITE]].type, NREGS, regs, ops, n, save->files[0], save->lines[0]);
        save->ops[s.at[0]].a[1] = hl_edit_add(e, behind);
        dirty->ops[d.at[0]].a[1] = hl_edit_add(e, save);
        failed = save->ops[s.at[0]].a[1] < 0 || dirty->ops[d.at[0]].a[1] < 0 || hl_edit_replace(e, fn[T_DIRTY], dirty);
        hl_fun_free(behind);
    }
    hl_fun_free(save), hl_fun_free(dirty);
    return failed ? -1 : 0;
}

const WtFix fix_shadersave = {"shadersave", "the list of shaders is saved by a thread of its own", targets, T_COUNT, apply};
