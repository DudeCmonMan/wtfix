// Every unit made reads its model's geometry again to build the same mouse shape: a model that has one keeps it.
// The engine's own shapes in the same field, polygonCollider or one without a source on its polygons, are still replaced.
#include "../fix.h"

enum { T_COMPUTE, T_GET, T_RAW, T_DATA, T_DOWNCAST, T_COUNT };
static const WtTarget targets[T_COUNT] = {
    {"ent.UnitView.computeSkinPrimitiveCollider", 0xd5deec995a7386bbull},
    {"h3d.prim.HMDModel.getCollider", 0x7e5d7ef423342796ull},             // not patched: the field's other writer
    {"h3d.prim.HMDModel.getRawPolygonCollider", 0x42b6e6345692e3e5ull}, // not patched: it keeps polygonCollider
    {"h3d.prim.ColliderData.getColliderFromData", 0x0890f3d4e633a121ull}, // not patched: its polygons have no source
    {"hl.BaseType.downcast", 0}, // called as is
};

enum { R_MODEL = 5, BUILD = 14 }; // the function's model, not null from op 14 on

static int apply(HlCode *c, HlEdit *e, const int *fn) {
    if (!wt_signature(c, fn[T_DOWNCAST], "(hl.BaseType,dynamic)->dynamic")) return -1;
    int tmodel = hl_find_type(c, HOBJ, "h3d.prim.HMDModel"), tshape = hl_find_type(c, HOBJ, "h3d.col.OptimizedCollider");
    int tpolygons = hl_find_type(c, HOBJ, "h3d.col.PolygonBuffer"), tdyn = hl_find_type(c, HDYN, NULL);
    int collider = hl_type_field(c, tmodel, "collider"), polygon = hl_type_field(c, tmodel, "polygonCollider");
    int inner = hl_type_field(c, tshape, "b"), inside = hl_type_field(c, tshape, "checkInside");
    int source = hl_type_field(c, tpolygons, "source");
    int gshape = c->types[tshape].global - 1, gpolygons = c->types[tpolygons].global - 1; // their classes
    int cast = wt_findex(c, fn[T_DOWNCAST]);
    HlFun *f = hl_fun_decode(c, fn[T_COMPUTE]);
    if (!f) return -1;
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
        wt_op(OField, 3, r + HAS, R_MODEL, collider),
        wt_op(OField, 3, r + POLYGON, R_MODEL, polygon),
        wt_op(OJEq, 3, r + HAS, r + POLYGON, BUILD), // both null too
        wt_op(OGetGlobal, 2, r + CLASS, gshape),
        wt_op(OCall2, 4, r + CAST, cast, r + CLASS, r + HAS),
        wt_op(OJNull, 2, r + CAST, BUILD),
        wt_op(OUnsafeCast, 2, r + SHAPE, r + CAST),
        wt_op(OField, 3, r + INNER, r + SHAPE, inner),
        wt_op(OGetGlobal, 2, r + CLASS2, gpolygons),
        wt_op(OCall2, 4, r + CAST, cast, r + CLASS2, r + INNER),
        wt_op(OJNull, 2, r + CAST, BUILD),
        wt_op(OUnsafeCast, 2, r + POLYGONS, r + CAST),
        wt_op(OField, 3, r + SOURCE, r + POLYGONS, source),
        wt_op(OJNull, 2, r + SOURCE, BUILD),
        wt_op(OBool, 2, r + OFF, 0), // a new shape has it off; the gore camera can leave it on
        wt_op(OSetField, 3, r + SHAPE, inside, r + OFF),
        wt_op(ORet, 1, r + VOID),
    };
    int failed = hl_fun_insert_entry(f, BUILD, keep, sizeof keep / sizeof keep[0]) || hl_edit_replace(e, fn[T_COMPUTE], f);
    hl_fun_free(f);
    return failed ? -1 : 0;
}

const WtFix fix_unitshape = {"unitshape", "the shape the mouse picks a unit by is built once per model", targets, T_COUNT,
                             apply};
