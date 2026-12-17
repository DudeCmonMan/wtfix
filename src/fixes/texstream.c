// The game streams only the world map's ground; with [perf] stream_textures every texture that can does, not read whole
// on the main thread when first drawn; in the 3D scene one without mips has the game's placeholder until it is read. What is
// drawn once and kept must not stay blurred: screen effects and copies load theirs whole, and portraits and
// shadowcache's static map are drawn again. A terrain is built once its surfaces' textures are in, but a
// battle reads its heights at once: a texture already streaming is read whole first.
#include "../fix.h"

enum { T_BASE, T_READ, T_ASKED, T_ARRIVED, T_FRAME, T_PORTRAIT, T_REDRAWS, T_REDRAW_LATER, T_CANCELLED, T_STREAMS, T_SURFACES, T_FIND, T_IMAGE, T_LOAD_NOW, T_COPY, T_SCREEN, T_LOAD, T_DONE, T_COMPLETED, T_DECODE, T_FREED, T_BYTES, T_COUNT };
static const WtTarget targets[T_COUNT] = {
    {"hxd.res.TextureStream.loadBaseMips", 0x17e854628601761full}, // op 7: not a forced full load; op 30: the small mips only
    {"sys.io.FileInput.readBytes", 0x56e766516a52d47dull},          // op 17: r5 = file_read(r9, r11, r2, r3); may return less than r3
    {"hxd.res.TextureStream.read", 0},                             // a call goes first, nothing else is relied on
    {"hxd.res.TextureStream.applyCompleted", 0},                   // the same
    {"hxd.res.$TextureStream.updateStreaming", 0},                 // the same; once a frame
    {"gfx.PortraitGen.generate", 0x54dfc5da6bef733aull},           // returns r1, the portrait, at op 262
    {"gfx.$PortraitGen.update", 0xbd4b3cc6c9fa3d92ull},            // op 25: draws one of the list; op 44: the loop
    {"gfx.$PortraitGen.portraitToRealloc", 0x973a7a22234d0d87ull}, // called as is
    {"hxd.res.TextureStream.cancelRead", 0},                       // a call goes first
    {"hxd.res.$TextureStream.updateStreams", 0x4dd6e406b56035d8ull}, // op 25: r8, the list's stream r3 of r6; op 71: drops it
    {"hrt.prefab.terrain.Terrain.loadSurfaces", 0x6583f1b61d9d2880ull}, // op 61: r13, r17, r18 loaded by r7's paths, waitLoad next
    {"hxd.res.Loader.load", 0},                                    // called as is, with the two below
    {"hxd.res.Any.toImage", 0},
    {"hxd.res.Image.loadSync", 0},
    {"h3d.pass.$Copy.run", 0},                                     // calls go first and before each return, here and below
    {"h3d.pass.ScreenFx.render", 0},
    {"hxd.res.TextureStream.load", 0x10486f635229e40full}, // op 6: no mips and not forced; op 22: the placeholder
    {"hxd.res.TextureStream.~startRead.0", 0xb756dbb213de1473ull}, // op 48: r2, the stream, has r7 bytes in r4
    {"hxd.res.$TextureStream.processCompleted", 0x8c494ced0f7b4dd1ull}, // op 16: the stream at r1 of r2 is next; op 40: the end
    {"hxd.res.$Image.decodePNG", 0xe78a234dd0b82bd9ull}, // op 54: r1 x r2 of r9 bytes, fmt's format r6; op 76: r11 as Pixels
    {"hxd.res.$TextureStream.freeBuffer", 0}, // a call goes first
    {"haxe.io.$Bytes.__constructor__", 0},    // called as is
};

enum { ASK = 7, SMALL_MIPS = 30, FILE_READ = 17, R_LEN = 3 };

static int placeholders(HlCode *c, HlEdit *e, int target, int later, int tbool) {
    enum { WHOLE = 6, PLACEHOLDER = 22 };
    HlFun *f = hl_fun_decode(c, target);
    if (!f) return -1;
    int rlater = f->nregs++;
    f->regs[rlater] = tbool;
    const HlOp ask[] = {wt_op(OCall0, 2, rlater, later), wt_op(OJTrue, 2, rlater, PLACEHOLDER)};
    hl_fun_insert(f, WHOLE, ask, 2);
    int failed = hl_edit_replace(e, target, f);
    hl_fun_free(f);
    return failed;
}

// PNGs are decoded on a thread (unpack.c): told of when they are read and when their bytes are given back. What was read is still
// uploaded in its order: one not decoded yet ends the turn.
static int unpacked(HlCode *c, HlEdit *e, const int *fn, int tvoid, int tbool, int ti32) {
    if (!wt_signature(c, fn[T_FREED], "(haxe.io.Bytes)->void") || !wt_signature(c, fn[T_BYTES], "(haxe.io.Bytes,bytes,i32)->void")) return -1;
    int tbytes = hl_find_type(c, HBYTES, NULL), t_read = wt_fun_type(c, 2, tbytes, ti32, tvoid), t_ready = wt_fun_type(c, 1, tbytes, -1, tbool);
    int t_format = wt_fun_type(c, 1, ti32, -1, tvoid), t_take = wt_fun_type(c, 2, tbytes, ti32, tbytes), t_gone = wt_fun_type(c, 1, tbytes, -1, tvoid);
    if (t_read < 0 || t_ready < 0 || t_format < 0 || t_take < 0 || t_gone < 0) return wt_log("  a native's type is not in this build"), -1;
    int b = hl_type_field(c, hl_find_type(c, HOBJ, "haxe.io.Bytes"), "b");

    enum { R_STREAM = 2, R_BYTES = 4, R_SIZE = 7, READ = 48 };
    HlFun *f = hl_fun_decode(c, fn[T_DONE]);
    if (!f) return -1;
    int image = hl_type_field(c, f->regs[R_STREAM], "image"), timage = hl_field_type(c, f->regs[R_STREAM], image);
    int format = hl_type_field(c, timage, "texFormat");
    int rimage = f->nregs, rformat = rimage + 1, rindex = rimage + 2, rptr = rimage + 3, rvoid = rimage + 4;
    f->regs[rimage] = timage, f->regs[rformat] = hl_field_type(c, timage, format), f->regs[rindex] = ti32, f->regs[rptr] = tbytes, f->regs[rvoid] = tvoid;
    f->nregs += 5;
    const HlOp tell[] = {
        wt_op(OField, 3, rimage, R_STREAM, image),
        wt_op(ONullCheck, 1, rimage),
        wt_op(OField, 3, rformat, rimage, format),
        wt_op(ONullCheck, 1, rformat),
        wt_op(OEnumIndex, 2, rindex, rformat),
        wt_op(OCall1, 3, rvoid, hl_edit_native(e, "wtfix", "image_format", t_format), rindex),
        wt_op(OField, 3, rptr, R_BYTES, b),
        wt_op(OCall2, 4, rvoid, hl_edit_native(e, "wtfix", "image_read", t_read), rptr, R_SIZE),
    };
    hl_fun_insert(f, READ, tell, sizeof tell / sizeof tell[0]);
    int failed = hl_edit_replace(e, fn[T_DONE], f);
    hl_fun_free(f);
    if (failed || !(f = hl_fun_decode(c, fn[T_COMPLETED]))) return -1;

    enum { R_AT = 1, R_LIST = 2, R_ANY = 5, R_NEXT = 7, R_ARRAY = 8, NEXT = 16, END = 40 };
    int done = hl_type_field(c, f->regs[R_NEXT], "completedBytes"), rbytes = f->nregs, rready = rbytes + 2;
    rptr = rbytes + 1;
    f->regs[rbytes] = hl_field_type(c, f->regs[R_NEXT], done), f->regs[rptr] = tbytes, f->regs[rready] = tbool, f->nregs += 3;
    const HlOp wait[] = {
        wt_op(OField, 3, R_ARRAY, R_LIST, hl_type_field(c, f->regs[R_LIST], "array")),
        wt_op(OGetArray, 3, R_ANY, R_ARRAY, R_AT),
        wt_op(OUnsafeCast, 2, R_NEXT, R_ANY),
        wt_op(ONullCheck, 1, R_NEXT),
        wt_op(OField, 3, rbytes, R_NEXT, done),
        wt_op(ONullCheck, 1, rbytes),
        wt_op(OField, 3, rptr, rbytes, b),
        wt_op(OCall1, 3, rready, hl_edit_native(e, "wtfix", "image_ready", t_ready), rptr),
        wt_op(OJFalse, 2, rready, END),
    };
    hl_fun_insert(f, NEXT, wait, sizeof wait / sizeof wait[0]);
    failed = hl_edit_replace(e, fn[T_COMPLETED], f);
    hl_fun_free(f);
    if (failed || !(f = hl_fun_decode(c, fn[T_FREED]))) return -1;

    rptr = f->nregs, rvoid = rptr + 1;
    f->regs[rptr] = tbytes, f->regs[rvoid] = tvoid, f->nregs += 2;
    const HlOp gone[] = {
        wt_op(ONullCheck, 1, 0),
        wt_op(OField, 3, rptr, 0, b),
        wt_op(OCall1, 3, rvoid, hl_edit_native(e, "wtfix", "image_gone", t_gone), rptr),
    };
    hl_fun_insert(f, 0, gone, sizeof gone / sizeof gone[0]);
    failed = hl_edit_replace(e, fn[T_FREED], f);
    hl_fun_free(f);
    if (failed || !(f = hl_fun_decode(c, fn[T_DECODE]))) return -1;

    enum { R_FORMAT = 6, R_PIXEL = 9, R_TOTAL = 10, R_OUT = 11, ALLOC = 54, PIXELS = 76 };
    int rtaken = f->nregs;
    rptr = rtaken + 1, rvoid = rtaken + 2;
    f->regs[rtaken] = f->regs[rptr] = tbytes, f->regs[rvoid] = tvoid, f->nregs += 3;
    const HlOp take[] = {
        wt_op(ONullCheck, 1, 0),
        wt_op(OField, 3, rptr, 0, b),
        wt_op(OCall2, 4, rtaken, hl_edit_native(e, "wtfix", "image_take", t_take), rptr, R_FORMAT),
        wt_op(OJNull, 2, rtaken, ALLOC),
        wt_op(OMul, 3, R_TOTAL, 1, 2),
        wt_op(OMul, 3, R_TOTAL, R_TOTAL, R_PIXEL),
        wt_op(ONew, 1, R_OUT),
        wt_op(OCall3, 5, rvoid, wt_findex(c, fn[T_BYTES]), R_OUT, rtaken, R_TOTAL),
        wt_op(OJAlways, 1, PIXELS),
    };
    failed = hl_fun_insert_entry(f, ALLOC, take, sizeof take / sizeof take[0]) || hl_edit_replace(e, fn[T_DECODE], f);
    hl_fun_free(f);
    return failed;
}

// The native is handed `this` when tdyn is its type, else nothing.
static int call_first(HlCode *c, HlEdit *e, int target, int native, int tvoid, int tdyn) {
    HlFun *f = hl_fun_decode(c, target);
    if (!f) return -1;
    int rvoid = f->nregs, rthis = rvoid + 1;
    f->regs[rvoid] = tvoid, f->regs[rthis] = tdyn < 0 ? tvoid : tdyn, f->nregs += 2;
    const HlOp call[] = {wt_op(OMov, 2, rthis, 0), wt_op(OCall1, 3, rvoid, native, rthis)}, bare = wt_op(OCall0, 2, rvoid, native);
    hl_fun_insert(f, 0, tdyn < 0 ? &bare : call, tdyn < 0 ? 1 : 2);
    int failed = hl_edit_replace(e, target, f);
    hl_fun_free(f);
    return failed;
}

// The streaming thread's reads wait for the main thread's and come in pieces: every reader of a FileInput loops on.
static int turns(HlCode *c, HlEdit *e, int target, int turn, int over, int tvoid) {
    HlFun *f = hl_fun_decode(c, target);
    if (!f) return -1;
    f->regs[f->nregs++] = tvoid;
    const HlOp after = wt_op(OCall0, 2, f->nregs - 1, over), before = wt_op(OCall1, 3, R_LEN, turn, R_LEN);
    hl_fun_insert(f, FILE_READ + 1, &after, 1);
    hl_fun_insert(f, FILE_READ, &before, 1);
    int failed = hl_edit_replace(e, target, f);
    hl_fun_free(f);
    return failed;
}

// Textures first loaded while `target` runs are read whole.
static int whole_inside(HlCode *c, HlEdit *e, int target, int whole, int ti32, int tvoid) {
    HlFun *f = hl_fun_decode(c, target);
    if (!f) return -1;
    int rstep = f->nregs, rvoid = rstep + 1, failed = 0;
    f->regs[rstep] = ti32, f->regs[rvoid] = tvoid, f->nregs += 2;
    const HlOp begin[] = {wt_op(OInt, 2, rstep, hl_edit_int(e, 1)), wt_op(OCall1, 3, rvoid, whole, rstep)};
    const HlOp end[] = {wt_op(OInt, 2, rstep, hl_edit_int(e, -1)), wt_op(OCall1, 3, rvoid, whole, rstep)};
    for (int i = f->nops - 1; i >= 0 && !failed; i--)
        if (f->ops[i].op == ORet) failed = hl_fun_insert_entry(f, i, end, 2);
    if (!failed) hl_fun_insert(f, 0, begin, 2);
    failed = failed || hl_edit_replace(e, target, f);
    hl_fun_free(f);
    return failed;
}

static int portraits(HlCode *c, HlEdit *e, const int *fn, int t_void, int t_bool, int t_step, int tvoid, int tbool, int ti32) {
    int begin = hl_edit_native(e, "wtfix", "portrait_begin", t_void), again = hl_edit_native(e, "wtfix", "portrait_again", t_bool);
    int due = hl_edit_native(e, "wtfix", "portraits_due", t_bool), one = hl_edit_native(e, "wtfix", "portrait_one", t_bool);
    int redraw = hl_edit_native(e, "wtfix", "portrait_redraw", t_step), stays = hl_edit_native(e, "wtfix", "portrait_stays", t_bool);
    enum { R_PORTRAIT = 1, RETURN = 262, DRAW = 25, LOOP = 44 };

    HlFun *f = hl_fun_decode(c, fn[T_PORTRAIT]);
    if (!f) return -1;
    int unit = hl_type_field(c, f->regs[0], "unit"), ragain = f->nregs, runit = ragain + 1, rvoid = ragain + 2;
    f->regs[ragain] = tbool, f->regs[runit] = hl_field_type(c, f->regs[0], unit), f->regs[rvoid] = tvoid, f->nregs += 3;
    const HlOp later[] = {
        wt_op(OCall0, 2, ragain, again),
        wt_op(OJFalse, 2, ragain, RETURN),
        wt_op(OField, 3, runit, 0, unit),
        wt_op(OCall2, 4, rvoid, wt_findex(c, fn[T_REDRAW_LATER]), R_PORTRAIT, runit),
    };
    const HlOp first = wt_op(OCall0, 2, rvoid, begin);
    hl_fun_insert(f, RETURN, later, 4);
    hl_fun_insert(f, 0, &first, 1);
    int failed = hl_edit_replace(e, fn[T_PORTRAIT], f);
    hl_fun_free(f);
    if (failed || !(f = hl_fun_decode(c, fn[T_REDRAWS]))) return -1;

    int rask = f->nregs, ron = rask + 1;
    rvoid = rask + 2;
    f->regs[rask] = tbool, f->regs[ron] = ti32, f->regs[rvoid] = tvoid, f->nregs += 3;
    const HlOp stop[] = {wt_op(OCall0, 2, rask, one), wt_op(OJFalse, 2, rask, LOOP), wt_op(ORet, 1, rvoid)};
    const HlOp off[] = {wt_op(OInt, 2, ron, hl_edit_int(e, 0)),  wt_op(OCall1, 3, rvoid, redraw, ron), wt_op(OCall0, 2, rask, stays),
                        wt_op(OJFalse, 2, rask, DRAW + 1),       wt_op(ORet, 1, rvoid)}; // still on the list
    const HlOp on[] = {wt_op(OInt, 2, ron, hl_edit_int(e, 1)), wt_op(OCall1, 3, rvoid, redraw, ron)};
    const HlOp wait[] = {wt_op(OCall0, 2, rask, due), wt_op(OJTrue, 2, rask, 0), wt_op(ORet, 1, rvoid)};
    hl_fun_insert(f, LOOP, stop, 3);
    hl_fun_insert(f, DRAW + 1, off, 5);
    hl_fun_insert(f, DRAW, on, 2);
    hl_fun_insert(f, 0, wait, 3);
    failed = hl_edit_replace(e, fn[T_REDRAWS], f);
    hl_fun_free(f);
    return failed;
}

// An empty slot in the game's list of streams would throw before every frame, for good: dropped as a finished stream is.
static int empty_slots(HlCode *c, HlEdit *e, int target, int tvoid, int ti32) {
    HlFun *f = hl_fun_decode(c, target);
    int type = wt_fun_type(c, 2, ti32, ti32, tvoid);
    if (!f || type < 0) return hl_fun_free(f), -1;
    enum { R_AT = 3, R_LENGTH = 6, R_STREAM = 8, TAKEN = 25, DROP = 71 };
    int rvoid = f->nregs++;
    f->regs[rvoid] = tvoid;
    const HlOp drop[] = {wt_op(OJNotNull, 2, R_STREAM, TAKEN),
                         wt_op(OCall2, 4, rvoid, hl_edit_native(e, "wtfix", "stream_lost", type), R_AT, R_LENGTH),
                         wt_op(OJAlways, 1, DROP)};
    int failed = hl_fun_insert_entry(f, TAKEN, drop, 3) || hl_edit_replace(e, target, f);
    hl_fun_free(f);
    return failed;
}

static int surfaces(HlCode *c, HlEdit *e, const int *fn) {
    if (!wt_signature(c, fn[T_FIND], "(hxd.res.Loader,String)->hxd.res.Any") || !wt_signature(c, fn[T_IMAGE], "(hxd.res.Any)->hxd.res.Image") ||
        !wt_signature(c, fn[T_LOAD_NOW], "(hxd.res.Image,ref<i32>)->h3d.mat.Texture"))
        return -1;
    HlFun *f = hl_fun_decode(c, fn[T_SURFACES]);
    if (!f) return -1;
    enum { R_PROPS = 7, WAIT = 61, LOADING = 512 };
    static const struct { int reg; const char *path; } loaded[] = {{18, "pbr"}, {17, "normal"}, {13, "albedo"}};
    const HlType *load = &c->types[c->functions[fn[T_LOAD_NOW]].type], *find = &c->types[c->functions[fn[T_FIND]].type];
    int tclass = hl_find_type(c, HOBJ, "hxd.res.$Loader"), holder = -1;
    for (int i = 0; i < c->nglobals; i++)
        if (c->globals[i] == tclass) holder = i;
    if (tclass < 0 || holder < 0) return hl_fun_free(f), -1;
    enum { FLAGS, MASK, CLASS, LOADER, PATH, ANY, IMAGE, MIP, TEXTURE, NREGS };
    const int types[NREGS] = {[FLAGS] = hl_find_type(c, HI32, NULL), [MASK] = hl_find_type(c, HI32, NULL), [CLASS] = tclass, [LOADER] = find->args[0],
                              [PATH] = find->args[1], [ANY] = find->ret, [IMAGE] = load->args[0], [MIP] = load->args[1], [TEXTURE] = load->ret};
    int r = f->nregs;
    for (int i = 0; i < NREGS; i++) f->regs[f->nregs++] = types[i];
    for (int i = 0; i < 3; i++) {
        const HlOp now[] = {
            wt_op(ONullCheck, 1, loaded[i].reg),
            wt_op(OField, 3, r + FLAGS, loaded[i].reg, hl_type_field(c, f->regs[loaded[i].reg], "flags")),
            wt_op(OInt, 2, r + MASK, hl_edit_int(e, LOADING)),
            wt_op(OAnd, 3, r + FLAGS, r + FLAGS, r + MASK),
            wt_op(OInt, 2, r + MASK, hl_edit_int(e, 0)),
            wt_op(OJEq, 3, r + FLAGS, r + MASK, WAIT),
            wt_op(OGetGlobal, 2, r + CLASS, holder),
            wt_op(OField, 3, r + LOADER, r + CLASS, hl_type_field(c, tclass, "currentInstance")),
            wt_op(OField, 3, r + PATH, R_PROPS, hl_type_field(c, f->regs[R_PROPS], loaded[i].path)),
            wt_op(OCall2, 4, r + ANY, wt_findex(c, fn[T_FIND]), r + LOADER, r + PATH),
            wt_op(OCall1, 3, r + IMAGE, wt_findex(c, fn[T_IMAGE]), r + ANY),
            wt_op(ONull, 1, r + MIP),
            wt_op(OCall2, 4, r + TEXTURE, wt_findex(c, fn[T_LOAD_NOW]), r + IMAGE, r + MIP),
        };
        hl_fun_insert(f, WAIT, now, sizeof now / sizeof now[0]);
    }
    int failed = hl_edit_replace(e, fn[T_SURFACES], f);
    hl_fun_free(f);
    return failed;
}

static int apply(HlCode *c, HlEdit *e, const int *fn) {
    int tvoid = hl_find_type(c, HVOID, NULL), ti32 = hl_find_type(c, HI32, NULL), tbool = hl_find_type(c, HBOOL, NULL);
    int t_async = wt_fun_type(c, 0, -1, -1, tbool), t_void = wt_fun_type(c, 0, -1, -1, tvoid);
    int t_step = wt_fun_type(c, 1, ti32, -1, tvoid), t_turn = wt_fun_type(c, 1, ti32, -1, ti32);
    int tdyn = hl_find_type(c, HDYN, NULL), t_stream = wt_fun_type(c, 1, tdyn, -1, tvoid);
    if (t_async < 0 || t_void < 0 || t_step < 0 || t_turn < 0 || t_stream < 0) return wt_log("  a native's type is not in this build"), -1;
    int async = hl_edit_native(e, "wtfix", "tex_async", t_async), arrived = hl_edit_native(e, "wtfix", "tex_arrived", t_stream);
    int asked = hl_edit_native(e, "wtfix", "tex_reading", t_stream), cancelled = hl_edit_native(e, "wtfix", "tex_cancelled", t_stream);
    int frame = hl_edit_native(e, "wtfix", "tex_frame", t_void), whole = hl_edit_native(e, "wtfix", "tex_whole", t_step);
    int turn = hl_edit_native(e, "wtfix", "read_turn", t_turn), over = hl_edit_native(e, "wtfix", "read_over", t_void);

    HlFun *f = hl_fun_decode(c, fn[T_BASE]);
    if (!f) return -1;
    int rasync = f->nregs++;
    f->regs[rasync] = tbool;
    const HlOp ask[] = {wt_op(OCall0, 2, rasync, async), wt_op(OJTrue, 2, rasync, SMALL_MIPS)};
    hl_fun_insert(f, ASK, ask, 2);
    int failed = hl_edit_replace(e, fn[T_BASE], f);
    hl_fun_free(f);
    failed = failed || turns(c, e, fn[T_READ], turn, over, tvoid) || call_first(c, e, fn[T_ASKED], asked, tvoid, tdyn) ||
             call_first(c, e, fn[T_ARRIVED], arrived, tvoid, tdyn) || call_first(c, e, fn[T_FRAME], frame, tvoid, -1) ||
             call_first(c, e, fn[T_CANCELLED], cancelled, tvoid, tdyn) || surfaces(c, e, fn) ||
             empty_slots(c, e, fn[T_STREAMS], tvoid, ti32) ||
             placeholders(c, e, fn[T_LOAD], hl_edit_native(e, "wtfix", "tex_later", t_async), tbool) ||
             unpacked(c, e, fn, tvoid, tbool, ti32) || portraits(c, e, fn, t_void, t_async, t_step, tvoid, tbool, ti32);
    for (int k = T_COPY; k <= T_SCREEN && !failed; k++) failed = whole_inside(c, e, fn[k], whole, ti32, tvoid);
    return failed ? -1 : 0;
}

const WtFix fix_texstream = {"texstream", "textures stream in instead of stopping the game (live)", targets, T_COUNT, apply};
