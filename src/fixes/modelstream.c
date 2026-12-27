// A model is read whole on the main thread at its first draw, a hitch each on a hard disk: now it is drawn once a thread
// has read it. Only in the game's 3D scene: static shadow maps and portraits are drawn apart from it, once, and kept.
// Every model made is read ahead too, behind all that: most are known for seconds before they come into view.
#include <string.h>
#include "../fix.h"

enum { T_RENDER, T_ALLOC, T_MADE, T_FRAME, T_FADE, T_LOADED, T_DOWNCAST, T_COUNT_OF, T_COUNT };
static const WtTarget targets[T_COUNT] = {
    {"h3d.prim.HMDModel.render", 0xa68741c0897cf36eull, "(h3d.prim.HMDModel,h3d.Engine)->void"},
    {"h3d.prim.HMDModel.alloc", 0x9c4304f11343c370ull},  // not patched: what it reads, each lod's vertexes then its indexes
    {"h3d.prim.$HMDModel.__constructor__", 0x45d7fe8637356e51ull, "(h3d.prim.HMDModel,hxd.fmt.hmd.Model,i32,hxd.fmt.hmd.Library,hl.types.ArrayObj)->void"},
    {"GameMode.renderScenes", 0x9e8394ec4c2a7857ull, "(GameMode,h3d.Engine)->void"},
    {"Game.fadeTo", 0},                                  // a call goes first, here and below
    {"Game.stopLoadingScreen", 0},
    {"hl.BaseType.downcast", 0}, // called as is
    {"hxd.fmt.hmd.Geometry.get_indexCount", 0},
};

// Before op `at` of a method of the model's: the pak and the range of its geometry to a native, then to op `end` if it says no
// (-1: on in any case).
static int asks(HlCode *c, HlEdit *e, const int *fn, int target, int at, const char *native, int end) {
    int tvoid = hl_find_type(c, HVOID, NULL), tbool = hl_find_type(c, HBOOL, NULL), ti32 = hl_find_type(c, HI32, NULL), tf64 = hl_find_type(c, HF64, NULL);
    int tmodel = hl_find_type(c, HOBJ, "h3d.prim.HMDModel"), tentry = hl_find_type(c, HOBJ, "hxd.fmt.pak._FileSystem.PakEntry");
    int tbytes = hl_find_type(c, HBYTES, NULL);
    int t_pak = wt_fun_type(c, 2, ti32, tbytes, tvoid), t_ready = wt_fun_type(c, 2, tf64, tf64, tbool);
    if (t_pak < 0 || t_ready < 0) return wt_log("  a native's type is not in this build"), -1;
    int named = hl_edit_native(e, "wtfix", "model_pak", t_pak), ready = hl_edit_native(e, "wtfix", native, t_ready);
    HlFun *f = hl_fun_decode(c, fn[target]);
    if (!f) return -1;
#define FIELD(var, type, name) int var = hl_type_field(c, type, name), var##_type = hl_field_type(c, type, var)
    FIELD(lib, tmodel, "lib");
    FIELD(resource, lib_type, "resource");
    FIELD(entry, resource_type, "entry");
    FIELD(file, tentry, "file");
    FIELD(fs, tentry, "fs");
    FIELD(paks, fs_type, "files");
    FIELD(array, paks_type, "array");
    FIELD(lods, tmodel, "lods");
    int tlod = hl_find_type(c, HOBJ, "hxd.fmt.hmd.Geometry"), gentry = c->types[tentry].global - 1, tpath = hl_find_type(c, HOBJ, "String");
    int tpak = -1;
    for (int i = 0; i < c->ntypes; i++)
        if (c->types[i].kind == HVIRTUAL && !strcmp(hl_type_name(c, i), "virtual<inputs,path>")) tpak = i;
    if (tpak < 0) return hl_fun_free(f), -1;
    enum { LIB, RESOURCE, ENTRY, CLASS, CAST, PAK_ENTRY, FS, PAKS_, ARRAY, ANY, PAK, PATH, BYTES, FILE_, NUMBER, AT, START, FROM, LODS, LAST,
           ONE, ZERO, LOD, TO, COUNT, VERTEXES, SHORT, WIDTH, SIZE, READY, VOID, NREGS };
    const int types[NREGS] = {
        [LIB] = lib_type, [RESOURCE] = resource_type, [ENTRY] = entry_type, [CLASS] = c->globals[gentry], [CAST] = hl_find_type(c, HDYN, NULL),
        [PAK_ENTRY] = tentry, [FS] = fs_type, [PAKS_] = paks_type, [ARRAY] = array_type, [ANY] = hl_find_type(c, HDYN, NULL), [PAK] = tpak,
        [PATH] = tpath, [BYTES] = tbytes, [FILE_] = file_type, [NUMBER] = ti32, [AT] = tf64, [START] = ti32, [FROM] = tf64, [LODS] = lods_type,
        [LAST] = ti32, [ONE] = ti32, [ZERO] = ti32, [LOD] = tlod, [TO] = ti32, [COUNT] = ti32, [VERTEXES] = ti32, [SHORT] = ti32, [WIDTH] = ti32,
        [SIZE] = tf64, [READY] = tbool, [VOID] = tvoid,
    };
    int r = f->nregs;
    for (int i = 0; i < NREGS; i++) f->regs[f->nregs++] = types[i];
    const HlOp rest[] = {
        wt_op(OMul, 3, r + COUNT, r + COUNT, r + WIDTH),
        wt_op(OAdd, 3, r + TO, r + TO, r + COUNT),
        wt_op(OSub, 3, r + TO, r + TO, r + START),
        wt_op(OToSFloat, 2, r + SIZE, r + TO),
        wt_op(OCall2, 4, r + READY, ready, r + AT, r + SIZE),
        wt_op(OJTrue, 2, r + READY, at),
        wt_op(OJAlways, 1, end),
    };
    int nrest = sizeof rest / sizeof rest[0] - (end < 0 ? 2 : 0);
    const HlOp ask[] = {
        wt_op(OField, 3, r + LIB, 0, lib),
        wt_op(ONullCheck, 1, r + LIB),
        wt_op(OField, 3, r + RESOURCE, r + LIB, resource),
        wt_op(ONullCheck, 1, r + RESOURCE),
        wt_op(OField, 3, r + ENTRY, r + RESOURCE, entry),
        wt_op(OGetGlobal, 2, r + CLASS, gentry),
        wt_op(OCall2, 4, r + CAST, wt_findex(c, fn[T_DOWNCAST]), r + CLASS, r + ENTRY),
        wt_op(OJNull, 2, r + CAST, at + nrest), // not a pak's
        wt_op(OUnsafeCast, 2, r + PAK_ENTRY, r + CAST),
        wt_op(OField, 3, r + NUMBER, r + PAK_ENTRY, hl_type_field(c, tentry, "pakFile")),
        wt_op(OField, 3, r + FS, r + PAK_ENTRY, fs),
        wt_op(ONullCheck, 1, r + FS),
        wt_op(OField, 3, r + PAKS_, r + FS, paks),
        wt_op(ONullCheck, 1, r + PAKS_),
        wt_op(OField, 3, r + ARRAY, r + PAKS_, array),
        wt_op(OGetArray, 3, r + ANY, r + ARRAY, r + NUMBER),
        wt_op(OToVirtual, 2, r + PAK, r + ANY),
        wt_op(ONullCheck, 1, r + PAK),
        wt_op(OField, 3, r + PATH, r + PAK, hl_type_field(c, tpak, "path")),
        wt_op(ONullCheck, 1, r + PATH),
        wt_op(OField, 3, r + BYTES, r + PATH, hl_type_field(c, tpath, "bytes")),
        wt_op(OCall2, 4, r + VOID, named, r + NUMBER, r + BYTES),
        wt_op(OField, 3, r + FILE_, r + PAK_ENTRY, file),
        wt_op(ONullCheck, 1, r + FILE_),
        wt_op(OField, 3, r + AT, r + FILE_, hl_type_field(c, file_type, "dataPosition")),
        wt_op(OField, 3, r + START, 0, hl_type_field(c, tmodel, "dataPosition")),
        wt_op(OToSFloat, 2, r + FROM, r + START),
        wt_op(OAdd, 3, r + AT, r + AT, r + FROM),
        wt_op(OField, 3, r + LODS, 0, lods),
        wt_op(OField, 3, r + ARRAY, r + LODS, array),
        wt_op(OInt, 2, r + ZERO, hl_edit_int(e, 0)),
        wt_op(OGetArray, 3, r + ANY, r + ARRAY, r + ZERO),
        wt_op(OUnsafeCast, 2, r + LOD, r + ANY),
        wt_op(ONullCheck, 1, r + LOD),
        wt_op(OField, 3, r + START, r + LOD, hl_type_field(c, tlod, "vertexPosition")),
        wt_op(OToSFloat, 2, r + FROM, r + START),
        wt_op(OAdd, 3, r + AT, r + AT, r + FROM),
        wt_op(OField, 3, r + LAST, r + LODS, hl_type_field(c, lods_type, "length")),
        wt_op(OInt, 2, r + ONE, hl_edit_int(e, 1)),
        wt_op(OSub, 3, r + LAST, r + LAST, r + ONE),
        wt_op(OGetArray, 3, r + ANY, r + ARRAY, r + LAST),
        wt_op(OUnsafeCast, 2, r + LOD, r + ANY),
        wt_op(ONullCheck, 1, r + LOD),
        wt_op(OField, 3, r + TO, r + LOD, hl_type_field(c, tlod, "indexPosition")),
        wt_op(OCall1, 3, r + COUNT, wt_findex(c, fn[T_COUNT_OF]), r + LOD),
        wt_op(OField, 3, r + VERTEXES, r + LOD, hl_type_field(c, tlod, "vertexCount")),
        wt_op(OInt, 2, r + SHORT, hl_edit_int(e, 65536)),
        wt_op(OInt, 2, r + WIDTH, hl_edit_int(e, 4)),
        wt_op(OJSLt, 3, r + SHORT, r + VERTEXES, at), // the rest of it, below
        wt_op(OInt, 2, r + WIDTH, hl_edit_int(e, 2)),
    };
    int failed = hl_fun_insert_entry(f, at, rest, nrest) || hl_fun_insert_entry(f, at, ask, sizeof ask / sizeof ask[0]) || hl_edit_replace(e, fn[target], f);
    hl_fun_free(f);
    return failed;
}

// A model's buffers are made at its first draw, where it asks; a draw ends resetting the material, skipped to while it waits.
static const WtPat draw[] = {
    {OCall2, "h3d.prim.HMDModel.alloc", NULL},
    {OInt, "-1", "M", 1},
    {OSetThis, "curMaterial", "M"},
    {ORet},
};
// The constructor's return, once where the geometry is (lods, dataPosition, lib) is set: every model is read ahead from there.
static const WtPat made[] = {
    {OSetThis, "lods", NULL},
    {OSetThis, "dataPosition", NULL, 1},
    {OSetThis, "lib", NULL, 1},
    {ORet, NULL, NULL, 1},
};
// The 3D scene is drawn, then the interface: models wait for a thread only in the first.
static const WtPat scenes[] = {
    {OGetThis, "s3d", "S"},
    {ONullCheck, NULL, "S"},
    {OCall2, "h3d.scene.Scene.render", "_S_"},
    {OGetThis, "s2d", "_"},
};

// With every_path, each line's op is on every path into the last line's.
static int find(HlCode *c, int function, const WtPat *p, int n, WtFound *m, const char *what, int every_path) {
    HlFun *f = hl_fun_decode(c, function);
    int failed = !f || wt_match(c, f, p, n, m, what);
    for (int k = 0; !failed && every_path && k < n - 1; k++)
        if (!wt_holds(f, m->at[k], m->at[n - 1], -1)) failed = 1, wt_log("  %s: a path to its end does not set all of it", what);
    hl_fun_free(f);
    return failed;
}

static int apply(HlCode *c, HlEdit *e, const int *fn) {
    if (!wt_signature(c, fn[T_DOWNCAST], "(hl.BaseType,dynamic)->dynamic") || !wt_signature(c, fn[T_COUNT_OF], "(hxd.fmt.hmd.Geometry)->i32")) return -1;
    int tvoid = hl_find_type(c, HVOID, NULL), ti32 = hl_find_type(c, HI32, NULL), tf64 = hl_find_type(c, HF64, NULL);
    int t_frame = wt_fun_type(c, 1, ti32, -1, tvoid), t_lifts = wt_fun_type(c, 1, tf64, -1, tvoid);
    if (t_frame < 0 || t_lifts < 0) return wt_log("  a native's type is not in this build"), -1;
    int frame = hl_edit_native(e, "wtfix", "models_frame", t_frame), lifts = hl_edit_native(e, "wtfix", "screen_lifts", t_lifts);
    WtFound d, m;
    if (find(c, fn[T_RENDER], draw, 4, &d, "the draw", 0) || find(c, fn[T_MADE], made, 4, &m, "the model made", 1) ||
        asks(c, e, fn, T_RENDER, d.at[0], "model_ready", d.at[1]) || asks(c, e, fn, T_MADE, m.at[3], "model_made", -1))
        return -1;

    HlFun *f = hl_fun_decode(c, fn[T_FRAME]);
    if (!f || wt_match(c, f, scenes, 4, &m, "the scenes")) return hl_fun_free(f), -1;
    int scene = m.at[2];
    int rstep = f->nregs, rvoid = rstep + 1;
    f->regs[rstep] = ti32, f->regs[rvoid] = tvoid, f->nregs += 2;
    const HlOp begins[] = {wt_op(OInt, 2, rstep, hl_edit_int(e, 1)), wt_op(OCall1, 3, rvoid, frame, rstep)};
    const HlOp ends[] = {wt_op(OInt, 2, rstep, hl_edit_int(e, 0)), wt_op(OCall1, 3, rvoid, frame, rstep)};
    hl_fun_insert(f, scene + 1, ends, 2);
    hl_fun_insert(f, scene, begins, 2);
    int failed = hl_edit_replace(e, fn[T_FRAME], f);
    hl_fun_free(f);

    for (int k = T_FADE; k <= T_LOADED && !failed; k++) {
        if (!(f = hl_fun_decode(c, fn[k]))) return -1;
        int rto = k == T_FADE ? 1 : f->nregs++;
        rvoid = f->nregs++;
        if (k == T_FADE && f->regs[rto] != tf64) return hl_fun_free(f), -1;
        f->regs[rto] = tf64, f->regs[rvoid] = tvoid;
        const HlOp lift[] = {wt_op(OFloat, 2, rto, hl_edit_float(e, 0)), wt_op(OCall1, 3, rvoid, lifts, rto)};
        hl_fun_insert(f, 0, k == T_FADE ? &lift[1] : lift, k == T_FADE ? 1 : 2);
        failed = hl_edit_replace(e, fn[k], f);
        hl_fun_free(f);
    }
    return failed ? -1 : 0;
}

const WtFix fix_modelstream = {"modelstream", "models are drawn once a thread has read them (live)", targets, T_COUNT, apply};
