// Every unit made reads its model's geometry again to build the same mouse shape: a model that has one keeps it.
// The engine's own shapes in the same field, polygonCollider or one without a source on its polygons, are still replaced.
// On the map nobody uses that shape, nor the size read for a follower's culling sphere, then set to 1: neither is made there.
#include "../fix.h"

enum { T_COMPUTE, T_GET, T_RAW, T_DATA, T_LOCAL, T_CULLING, T_FOLLOWER, T_DOWNCAST, T_SPHERE, T_COUNT };
static const WtTarget targets[T_COUNT] = {
    {"ent.UnitView.computeSkinPrimitiveCollider", 0xd5deec995a7386bbull, "(ent.UnitView)->void"},
    {"h3d.prim.HMDModel.getCollider", 0x7e5d7ef423342796ull},             // not patched: what else fills the field
    {"h3d.prim.HMDModel.getRawPolygonCollider", 0x42b6e6345692e3e5ull}, // not patched: it keeps polygonCollider
    {"h3d.prim.ColliderData.getColliderFromData", 0x0890f3d4e633a121ull}, // not patched: its polygons have no source
    {"ent.UnitView.getLocalCollider", 0x5cb43f7ebebe2566ull, "(ent.UnitView)->h3d.col.Collider"},
    {"ent.Entity.initCullingCollider", 0xe866824d711616fbull, "(ent.Entity)->void"}, // not patched, copied
    {"ent.Follower.initCullingCollider", 0x8daa65860afadfafull, "(ent.Follower)->void"},
    {"hl.BaseType.downcast", 0}, // called as is, with the one below
    {"h3d.col.$Sphere.__constructor__", 0},
};

static const WtPat built[] = {
    {OJNotNull, NULL, "M"}, // the model: the build starts where this jumps
    {ORet},
    {OSetField, "collider", "M_", 1},
    {ORet}, // the store is the last thing it does
};
static const char *const builds[] = { // all it does, left out where the model keeps its shape or nothing uses it
    "hl.BaseType.downcast", "h3d.col.$PolygonBuffer.__constructor__", "h3d.prim.HMDModel.get_data",
    "hxd.$BufferFormat.get_POS3D", "hxd.fmt.hmd.Library.getBuffers", "h3d.col.PolygonBuffer.setData", "std@math_sqrt",
    "h3d.col.$Sphere.__constructor__", "h3d.col.$OptimizedCollider.__constructor__", "entry", "geometryName", "source",
    "collider", NULL};
static const WtPat unused[] = {
    {OCall1, "ent.UnitView.computeSkinPrimitiveCollider"},
    {OCall1, "h3d.scene.Object.getLocalCollider", "R_"}, // returned instead of the shape
    {ORet, NULL, "R"},
};
static const WtPat sized[] = {
    {OCallThis, "createColliderSphere", "S"}, // which reads the geometry
    {OSetField, "x", "S_", 1},                // centred here, so an unsized one lands in the same place
    {OSetField, "y", "S_", 1},
    {OSetField, "z", "S_", 1},
    {OSetThis, "sphereCollider", "S", 1}, // the one Follower resizes
    {OCall2, "h3d.scene.Object.set_cullingCollider", "__S", 1},
};
static const WtPat clamped[] = { // the one use of its size: another when it is too large
    {OField, "r", "R_"},
    {OInt},
    {OToSFloat},
    {OJNotLt, NULL, "_R"},
    {OFloat, NULL, "N"},
    {OSetField, "r", "_N"},
};
static const char *const places[] = {"x", "y", "z", "r", "sphereCollider", "h3d.scene.Object.set_cullingCollider", "flags",
                                     NULL};
static const WtPat resized[] = {
    {OCall1, "ent.Entity.initCullingCollider"},
    {OGetThis, "sphereCollider", "P"},
    {OJNull, NULL, "P"},
    {OGetThis, "sphereCollider", "S"},
    {ONullCheck, NULL, "S"},
    {OFloat, "1", "R"},
    {OSetField, "r", "SR"}, // whatever size Entity's gave it
};

// Whether an unsized sphere, its radius set by the follower after, ends up as the game's would.
static int size_unused(HlCode *c, const HlFun *f, const WtFound *m) {
    WtFound k;
    for (int i = 1; i < 5; i++)
        if (!wt_holds(f, m->at[i], m->at[i + 1], -1))
            return wt_log("  the culling sphere: op %d does not always run before op %d", m->at[i], m->at[i + 1]), 0;
    if (wt_match(c, f, clamped, 6, &k, "the culling sphere's largest size")) return 0;
    int after = k.at[5] + 1;
    if (*hl_jump_target(&f->ops[k.at[3]], 0) != after || !wt_unread(f, after, WT_REG(k, 'R')))
        return wt_log("  the culling sphere's size is used for more than its limit"), 0;
    for (int i = 0; i < f->nops; i++) {
        const HlOp *o = &f->ops[i];
        int looked = o->op == OField ? o->a[1] : o->op == OJNull || o->op == OJNotNull ? o->a[0] : -1; // ours is never null
        if (looked >= 0 && f->regs[looked] == f->regs[WT_REG(*m, 'S')] && i != k.at[0])
            return wt_log("  the culling sphere is read at op %d", i), 0;
    }
    return wt_skips_only(c, f, m->at[0] + 1, f->nops, places, "the culling sphere"); // a call could read it
}

static int unread(HlCode *c, HlEdit *e, const int *fn) {
    if (!wt_signature(c, fn[T_SPHERE], "(h3d.col.Sphere,ref<f64>,ref<f64>,ref<f64>,ref<f64>)->void")) return -1;
    HlFun *f = hl_fun_decode(c, fn[T_LOCAL]);
    WtFound m;
    if (!f || wt_match(c, f, unused, 3, &m, "the shape built for nothing")) return hl_fun_free(f), -1;
    f->ops[m.at[0]] = wt_op(ONop, 0);
    int failed = hl_edit_replace(e, fn[T_LOCAL], f);
    hl_fun_free(f);
    if (failed || !(f = hl_fun_decode(c, fn[T_CULLING]))) return -1;
    if (wt_match(c, f, sized, 6, &m, "the culling sphere")) return hl_fun_free(f), -1;
    int make = m.at[0], sphere = WT_REG(m, 'S');
    if (f->regs[sphere] != c->functions[fn[T_SPHERE]].regs[0]) {
        wt_log("  the culling sphere is not an h3d.col.Sphere");
        return hl_fun_free(f), -1;
    }
    if (!size_unused(c, f, &m)) return hl_fun_free(f), -1;
    int none = f->nregs++, rvoid = f->nregs++;
    f->regs[none] = c->functions[fn[T_SPHERE]].regs[1];
    f->regs[rvoid] = hl_find_type(c, HVOID, NULL);
    f->ops[make] = wt_op(ONew, 1, sphere);
    const HlOp unsized[] = {wt_op(ONull, 1, none), wt_op(OCallN, 8, rvoid, wt_findex(c, fn[T_SPHERE]), 5, sphere, none, none, none, none)};
    hl_fun_insert(f, make + 1, unsized, sizeof unsized / sizeof unsized[0]);
    int culling = hl_edit_add(e, f);
    hl_fun_free(f);
    if (culling < 0 || !(f = hl_fun_decode(c, fn[T_FOLLOWER]))) return -1;
    if (wt_match(c, f, resized, 7, &m, "the follower's radius")) return hl_fun_free(f), -1;
    f->ops[m.at[0]].a[1] = culling;
    failed = hl_edit_replace(e, fn[T_FOLLOWER], f);
    hl_fun_free(f);
    return failed;
}

static int apply(HlCode *c, HlEdit *e, const int *fn) {
    if (!wt_signature(c, fn[T_DOWNCAST], "(hl.BaseType,dynamic)->dynamic") || unread(c, e, fn)) return -1;
    int tmodel = hl_find_type(c, HOBJ, "h3d.prim.HMDModel"), tshape = hl_find_type(c, HOBJ, "h3d.col.OptimizedCollider");
    int tpolygons = hl_find_type(c, HOBJ, "h3d.col.PolygonBuffer"), tdyn = hl_find_type(c, HDYN, NULL);
    int collider = hl_type_field(c, tmodel, "collider"), polygon = hl_type_field(c, tmodel, "polygonCollider");
    int inner = hl_type_field(c, tshape, "b"), inside = hl_type_field(c, tshape, "checkInside");
    int source = hl_type_field(c, tpolygons, "source");
    int gshape = c->types[tshape].global - 1, gpolygons = c->types[tpolygons].global - 1; // their classes
    int cast = wt_findex(c, fn[T_DOWNCAST]);
    HlFun *f = hl_fun_decode(c, fn[T_COMPUTE]);
    WtFound m;
    if (!f || wt_match(c, f, built, 4, &m, "the shape built")) return hl_fun_free(f), -1;
    int model = WT_REG(m, 'M'), build = *hl_jump_target(&f->ops[m.at[0]], 0);
    if (f->regs[model] != tmodel) {
        wt_log("  the shape is not built for an h3d.prim.HMDModel");
        return hl_fun_free(f), -1;
    }
    if (!wt_skips_only(c, f, 0, f->nops, builds, "the shape built")) return hl_fun_free(f), -1;
    enum { HAS, POLYGON, CLASS, CAST, SHAPE, INNER, CLASS2, POLYGONS, SOURCE, OFF, VOID, NREGS };
    const int types[NREGS] = {
        [HAS] = hl_field_type(c, tmodel, collider), [POLYGON] = hl_field_type(c, tmodel, polygon),
        [CLASS] = c->globals[gshape], [CAST] = tdyn, [SHAPE] = tshape, [INNER] = hl_field_type(c, tshape, inner),
        [CLASS2] = c->globals[gpolygons], [POLYGONS] = tpolygons, [SOURCE] = hl_field_type(c, tpolygons, source),
        [OFF] = hl_find_type(c, HBOOL, NULL), [VOID] = hl_find_type(c, HVOID, NULL),
    };
    int r = f->nregs;
    for (int i = 0; i < NREGS; i++) f->regs[f->nregs++] = types[i];
    const HlOp keep[] = {
        wt_op(OField, 3, r + HAS, model, collider),
        wt_op(OField, 3, r + POLYGON, model, polygon),
        wt_op(OJEq, 3, r + HAS, r + POLYGON, build), // both null too
        wt_op(OGetGlobal, 2, r + CLASS, gshape),
        wt_op(OCall2, 4, r + CAST, cast, r + CLASS, r + HAS),
        wt_op(OJNull, 2, r + CAST, build),
        wt_op(OUnsafeCast, 2, r + SHAPE, r + CAST),
        wt_op(OField, 3, r + INNER, r + SHAPE, inner),
        wt_op(OGetGlobal, 2, r + CLASS2, gpolygons),
        wt_op(OCall2, 4, r + CAST, cast, r + CLASS2, r + INNER),
        wt_op(OJNull, 2, r + CAST, build),
        wt_op(OUnsafeCast, 2, r + POLYGONS, r + CAST),
        wt_op(OField, 3, r + SOURCE, r + POLYGONS, source),
        wt_op(OJNull, 2, r + SOURCE, build),
        wt_op(OBool, 2, r + OFF, 0), // a new shape has it off; the gore camera can leave it on
        wt_op(OSetField, 3, r + SHAPE, inside, r + OFF),
        wt_op(ORet, 1, r + VOID),
    };
    int failed = hl_fun_insert_entry(f, build, keep, sizeof keep / sizeof keep[0]) || hl_edit_replace(e, fn[T_COMPUTE], f);
    hl_fun_free(f);
    return failed ? -1 : 0;
}

const WtFix fix_unitshape = {"unitshape", "units read their model's geometry where it is used, once per model", targets, T_COUNT,
                             apply};
