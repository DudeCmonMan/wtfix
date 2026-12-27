// The game streams only the world map's ground; with [perf] stream_textures every texture that can does, not read whole
// on the main thread when first drawn; in the 3D scene one without mips has the game's placeholder until it is read. What is
// drawn once and kept must not stay blurred: screen effects and copies load theirs whole, and portraits and
// shadowcache's static map are drawn again. A terrain is built once its surfaces' textures are in, but a
// battle reads its heights at once: a texture already streaming is read whole first.
#include "../fix.h"

enum { T_BASE, T_READ, T_ASKED, T_ARRIVED, T_FRAME, T_PORTRAIT, T_REDRAWS, T_REDRAW_LATER, T_CANCELLED, T_STREAMS, T_SURFACES, T_FIND, T_IMAGE, T_LOAD_NOW, T_COPY, T_SCREEN, T_LOAD, T_DONE, T_COMPLETED, T_DECODE, T_FREED, T_BYTES, T_COUNT };
static const WtTarget targets[T_COUNT] = {
    {"hxd.res.TextureStream.loadBaseMips", 0x17e854628601761full, "(hxd.res.TextureStream,bool)->void"},
    {"sys.io.FileInput.readBytes", 0x56e766516a52d47dull, "(sys.io.FileInput,haxe.io.Bytes,i32,i32)->i32"},
    {"hxd.res.TextureStream.read", 0},                             // a call goes first, nothing else is relied on
    {"hxd.res.TextureStream.applyCompleted", 0},                   // the same
    {"hxd.res.$TextureStream.updateStreaming", 0},                 // the same; once a frame
    {"gfx.PortraitGen.generate", 0x54dfc5da6bef733aull, "(gfx.PortraitGen,h3d.mat.Texture)->h3d.mat.Texture"},
    {"gfx.$PortraitGen.update", 0xbd4b3cc6c9fa3d92ull, "()->void"},
    {"gfx.$PortraitGen.portraitToRealloc", 0x973a7a22234d0d87ull}, // called as is
    {"hxd.res.TextureStream.cancelRead", 0},                       // a call goes first
    {"hxd.res.$TextureStream.updateStreams", 0x4dd6e406b56035d8ull, "(i32)->void"},
    {"hrt.prefab.terrain.Terrain.loadSurfaces", 0x6583f1b61d9d2880ull, "(hrt.prefab.terrain.Terrain,()->void)->void"},
    {"hxd.res.Loader.load", 0},                                    // called as is, with the two below
    {"hxd.res.Any.toImage", 0},
    {"hxd.res.Image.loadSync", 0},
    {"h3d.pass.$Copy.run", 0},                                     // calls go first and before each return, here and below
    {"h3d.pass.ScreenFx.render", 0},
    {"hxd.res.TextureStream.load", 0x10486f635229e40full, "(hxd.res.TextureStream,bool)->void"},
    {"hxd.res.TextureStream.~startRead.0", 0xb756dbb213de1473ull, "(,i32)->void"},
    {"hxd.res.$TextureStream.processCompleted", 0x8c494ced0f7b4dd1ull, "()->void"},
    {"hxd.res.$Image.decodePNG", 0xe78a234dd0b82bd9ull, "(haxe.io.Bytes,i32,i32,hxd.PixelFormat)->hxd.Pixels"},
    {"hxd.res.$TextureStream.freeBuffer", 0}, // a call goes first
    {"haxe.io.$Bytes.__constructor__", 0},    // called as is
};

// A load not forced (F, checked to be the force argument) chooses between loading whole and where enableAsyncLoading leads.
static const WtPat async_choice[] = {
    {OJTrue, NULL, "F"},
    {OGetGlobal, "hxd.res.Image", "_"},
    {OField, "ASYNC_LOADING", "A_"},
    {OJFalse, NULL, "A"},
    {OGetThis, "image", "I"},
    {ONullCheck, NULL, "I"},
    {OField, "enableAsyncLoading", "EI"},
    {OJTrue, NULL, "E"},
};

// Where f starts to choose, and its async way: in loadBaseMips the small mips only, in load the placeholder.
static int async_way(HlCode *c, HlFun *f, const char *what, int *at, int *to) {
    WtFound m;
    if (wt_match(c, f, async_choice, 8, &m, what)) return -1;
    if (WT_REG(m, 'F') != 1) return wt_log("  %s: not on the force argument", what), -1;
    *at = m.at[1], *to = *hl_jump_target(&f->ops[m.at[7]], 0);
    if (!wt_can_skip(c, f, *at, *to)) return wt_log("  %s: its async way reads what the choice writes", what), -1;
    return 0;
}

static const WtPat with_mips[] = {
    {OGetThis, "mipStreaming", "S"},
    {OJFalse, NULL, "S"},                                 // without mips: to the async choice (checked)
    {OCall2, "hxd.res.TextureStream.loadBaseMips", NULL}, // with them, loadBaseMips chooses
};

static int placeholders(HlCode *c, HlEdit *e, int target, int later, int tbool) {
    HlFun *f = hl_fun_decode(c, target);
    WtFound m;
    int choice, placeholder;
    if (!f || wt_match(c, f, with_mips, 3, &m, "the load's mips") || async_way(c, f, "the load's async choice", &choice, &placeholder))
        return hl_fun_free(f), -1;
    if (*hl_jump_target(&f->ops[m.at[1]], 0) != choice - 1) return wt_log("  a load without mips does not choose"), hl_fun_free(f), -1;
    int rlater = f->nregs++;
    f->regs[rlater] = tbool;
    const HlOp ask[] = {wt_op(OCall0, 2, rlater, later), wt_op(OJTrue, 2, rlater, placeholder)};
    hl_fun_insert(f, choice, ask, 2);
    int failed = hl_edit_replace(e, target, f);
    hl_fun_free(f);
    return failed;
}

// All N bytes asked for read (the jump checked to lead on), the stream S has them in B, then is queued as completed.
static const WtPat read_done[] = {
    {OJEq, NULL, "_N"},
    {OEnumField, NULL, "S_", 1},
    {ONullCheck, NULL, "S"},
    {OEnumField, NULL, "B_"},
    {OSetField, "completedBytes", "SB"},
    {OGetGlobal, "hxd.res.TextureStream", "_"},
    {OField, "completed", "__"},
};
// While completed streams remain, the next is at P of L; past the end the turn is over. The game reads it into A, V, S.
static const WtPat next_done[] = {
    {OField, "completedPos", "P_"},
    {OGetGlobal, "hxd.res.TextureStream", "_"},
    {OField, "completed", "L_"},
    {ONullCheck, NULL, "L"},
    {OField, "length", "NL"},
    {OJSGte, NULL, "PN"},
    {OGetGlobal, "hxd.res.TextureStream", "_"},
    {OField, "array", "A_", 1},
    {OGetArray, NULL, "VA_"},
    {OUnsafeCast, "hxd.res.TextureStream", "SV"},
};
// W x H pixels of P bytes, T in all, in O, decoded in fmt's format F, made Pixels X of format Q and returned.
static const WtPat png[] = {
    {OMul, NULL, "SWH"},
    {OMul, NULL, "TSP"},
    {OCall1, "haxe.io.$Bytes.alloc", "OT"},
    {OMul, NULL, "RW_", 1},
    {OInt, "0", "V"},
    {OCallN, "fmt@png_decode", "____WHRFV"}, // rows one after another, no flags, as unpack.c decodes
    {ONew, "hxd.Pixels", "X", 1},
    {ONull, NULL, "Z"},
    {OCallN, "hxd.$Pixels.__constructor__", "_XWHOQZ"},
    {ORet, NULL, "X"},
};
// What an image already decoded leaves out.
static const char *const png_decoding[] = {"haxe.io.$Bytes.alloc", "haxe.io.$BytesDataImpl.__constructor__", "fmt@png_decode", NULL};

// PNGs are decoded on a thread (unpack.c): told of when they are read and when their bytes are given back. What was read is still
// uploaded in its order: one not decoded yet ends the turn.
static int unpacked(HlCode *c, HlEdit *e, const int *fn, int tvoid, int tbool, int ti32) {
    if (!wt_signature(c, fn[T_FREED], "(haxe.io.Bytes)->void") || !wt_signature(c, fn[T_BYTES], "(haxe.io.Bytes,bytes,i32)->void"))
        return -1;
    int tbytes = hl_find_type(c, HBYTES, NULL), t_read = wt_fun_type(c, 2, tbytes, ti32, tvoid), t_ready = wt_fun_type(c, 1, tbytes, -1, tbool);
    int t_format = wt_fun_type(c, 1, ti32, -1, tvoid), t_take = wt_fun_type(c, 2, tbytes, ti32, tbytes), t_gone = wt_fun_type(c, 1, tbytes, -1, tvoid);
    if (t_read < 0 || t_ready < 0 || t_format < 0 || t_take < 0 || t_gone < 0) return wt_log("  a native's type is not in this build"), -1;
    int b = hl_type_field(c, hl_find_type(c, HOBJ, "haxe.io.Bytes"), "b");

    HlFun *f = hl_fun_decode(c, fn[T_DONE]);
    WtFound m;
    if (!f || wt_match(c, f, read_done, 7, &m, "the read done")) return hl_fun_free(f), -1;
    if (*hl_jump_target(&f->ops[m.at[0]], 0) != m.at[1] || !wt_holds(f, m.at[0], m.at[5], WT_REG(m, 'N')))
        return wt_log("  the read done is not the whole read"), hl_fun_free(f), -1;
    int stream = WT_REG(m, 'S');
    int image = hl_type_field(c, f->regs[stream], "image"), timage = hl_field_type(c, f->regs[stream], image);
    int format = hl_type_field(c, timage, "texFormat");
    int rimage = f->nregs, rformat = rimage + 1, rindex = rimage + 2, rptr = rimage + 3, rvoid = rimage + 4;
    f->regs[rimage] = timage, f->regs[rformat] = hl_field_type(c, timage, format), f->regs[rindex] = ti32, f->regs[rptr] = tbytes, f->regs[rvoid] = tvoid;
    f->nregs += 5;
    const HlOp tell[] = {
        wt_op(OField, 3, rimage, stream, image),
        wt_op(ONullCheck, 1, rimage),
        wt_op(OField, 3, rformat, rimage, format),
        wt_op(ONullCheck, 1, rformat),
        wt_op(OEnumIndex, 2, rindex, rformat),
        wt_op(OCall1, 3, rvoid, hl_edit_native(e, "wtfix", "image_format", t_format), rindex),
        wt_op(OField, 3, rptr, WT_REG(m, 'B'), b),
        wt_op(OCall2, 4, rvoid, hl_edit_native(e, "wtfix", "image_read", t_read), rptr, WT_REG(m, 'N')),
    };
    hl_fun_insert(f, m.at[5], tell, sizeof tell / sizeof tell[0]);
    int failed = hl_edit_replace(e, fn[T_DONE], f);
    hl_fun_free(f);
    if (failed) return -1;

    f = hl_fun_decode(c, fn[T_COMPLETED]);
    if (!f || wt_match(c, f, next_done, 10, &m, "the next completed")) return hl_fun_free(f), -1;
    int pos = WT_REG(m, 'P'), list = WT_REG(m, 'L'), tnext = f->regs[WT_REG(m, 'S')];
    int done = hl_type_field(c, tnext, "completedBytes"), rbytes = f->nregs, rready = rbytes + 2;
    int array = rbytes + 3, any = rbytes + 4, next = rbytes + 5;
    rptr = rbytes + 1;
    f->regs[rbytes] = hl_field_type(c, tnext, done), f->regs[rptr] = tbytes, f->regs[rready] = tbool;
    f->regs[array] = f->regs[WT_REG(m, 'A')], f->regs[any] = f->regs[WT_REG(m, 'V')], f->regs[next] = tnext, f->nregs += 6;
    const HlOp wait[] = {
        wt_op(OField, 3, array, list, hl_type_field(c, f->regs[list], "array")),
        wt_op(OGetArray, 3, any, array, pos),
        wt_op(OUnsafeCast, 2, next, any),
        wt_op(ONullCheck, 1, next),
        wt_op(OField, 3, rbytes, next, done),
        wt_op(ONullCheck, 1, rbytes),
        wt_op(OField, 3, rptr, rbytes, b),
        wt_op(OCall1, 3, rready, hl_edit_native(e, "wtfix", "image_ready", t_ready), rptr),
        wt_op(OJFalse, 2, rready, *hl_jump_target(&f->ops[m.at[5]], 0)),
    };
    hl_fun_insert(f, m.at[6], wait, sizeof wait / sizeof wait[0]);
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
    if (failed) return -1;

    f = hl_fun_decode(c, fn[T_DECODE]);
    if (!f || wt_match(c, f, png, 10, &m, "the PNG's decoding")) return hl_fun_free(f), -1;
    int sized = m.at[0], pixels = m.at[6], out = WT_REG(m, 'O');
    if (!wt_holds(f, sized, pixels, WT_REG(m, 'F')) || !wt_holds(f, sized, pixels, WT_REG(m, 'Q')))
        return wt_log("  the PNG's formats change after its size"), hl_fun_free(f), -1;
    if (!wt_skips_only(c, f, sized, pixels, png_decoding, "the PNG's decoding")) return hl_fun_free(f), -1;
    int rtaken = f->nregs, rtotal = rtaken + 3;
    rptr = rtaken + 1, rvoid = rtaken + 2;
    f->regs[rtaken] = f->regs[rptr] = tbytes, f->regs[rvoid] = tvoid, f->regs[rtotal] = ti32, f->nregs += 4;
    const HlOp take[] = {
        wt_op(ONullCheck, 1, 0),
        wt_op(OField, 3, rptr, 0, b),
        wt_op(OCall2, 4, rtaken, hl_edit_native(e, "wtfix", "image_take", t_take), rptr, WT_REG(m, 'F')),
        wt_op(OJNull, 2, rtaken, sized),
        wt_op(OMul, 3, rtotal, WT_REG(m, 'W'), WT_REG(m, 'H')),
        wt_op(OMul, 3, rtotal, rtotal, WT_REG(m, 'P')), // the game's T may be P's register
        wt_op(ONew, 1, out),
        wt_op(OCall3, 5, rvoid, wt_findex(c, fn[T_BYTES]), out, rtaken, rtotal),
        wt_op(OJAlways, 1, pixels),
    };
    failed = hl_fun_insert_entry(f, sized, take, sizeof take / sizeof take[0]) || hl_edit_replace(e, fn[T_DECODE], f);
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

// The read itself, L bytes asked for into B, N read; N is returned as it is, so callers loop on fewer than asked.
static const WtPat file_read[] = {
    {OField, "bytes", "B_"},
    {OCall4, "std@file_read", "N_B_L"},
    {OInt, "0", "_"},
    {OJSLt, NULL, "_N"},
    {ORet, NULL, "N", 1},
};

// The streaming thread's reads wait for the main thread's and come in pieces: every reader of a FileInput loops on.
static int turns(HlCode *c, HlEdit *e, int target, int turn, int over, int tvoid) {
    HlFun *f = hl_fun_decode(c, target);
    WtFound m;
    if (!f || wt_match(c, f, file_read, 5, &m, "the file read")) return hl_fun_free(f), -1;
    int read = m.at[1], len = WT_REG(m, 'L'), rvoid = f->nregs, rlen = rvoid + 1;
    if (!wt_unread(f, read + 1, len)) return wt_log("  the file read: the length asked for is read after it"), hl_fun_free(f), -1;
    f->regs[rvoid] = tvoid, f->regs[rlen] = f->regs[len], f->nregs += 2;
    const HlOp after = wt_op(OCall0, 2, rvoid, over), before = wt_op(OCall1, 3, rlen, turn, len);
    hl_fun_insert(f, read + 1, &after, 1);
    hl_fun_insert(f, read, &before, 1);
    f->ops[read + 1].a[5] = rlen;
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

static const WtPat portrait_made[] = {{ORet, NULL, "P"}}; // its one return, of the portrait
static const WtPat redraws[] = {
    {OField, "toRealloc", "L_"},
    {OField, "texture", "T_", 1},
    {OCall2, "gfx.PortraitGen.generate", "__T"},    // draws one of the list
    {OCall2, "hl.types.ArrayObj.remove", "_L_", 1}, // takes it off
    {OJAlways},                                     // on to the next
};
// All that update does, which a turn put off or ended early leaves out.
static const char *const redrawing[] = {"gfx.$PortraitGen.__constructor__", "gfx.PortraitGen.generate", "hl.types.ArrayObj.push",
                                        "hl.types.ArrayObj.remove", NULL};

static int portraits(HlCode *c, HlEdit *e, const int *fn, int t_void, int t_bool, int t_step, int tvoid, int tbool, int ti32) {
    int begin = hl_edit_native(e, "wtfix", "portrait_begin", t_void), again = hl_edit_native(e, "wtfix", "portrait_again", t_bool);
    int due = hl_edit_native(e, "wtfix", "portraits_due", t_bool), one = hl_edit_native(e, "wtfix", "portrait_one", t_bool);
    int redraw = hl_edit_native(e, "wtfix", "portrait_redraw", t_step), stays = hl_edit_native(e, "wtfix", "portrait_stays", t_bool);

    HlFun *f = hl_fun_decode(c, fn[T_PORTRAIT]);
    WtFound m;
    if (!f || wt_match(c, f, portrait_made, 1, &m, "the portrait's return")) return hl_fun_free(f), -1;
    int ret = m.at[0];
    int unit = hl_type_field(c, f->regs[0], "unit"), ragain = f->nregs, runit = ragain + 1, rvoid = ragain + 2;
    if (unit < 0 || hl_field_type(c, f->regs[0], unit) != c->types[c->functions[fn[T_REDRAW_LATER]].type].args[1])
        return wt_log("  PortraitGen has no unit for portraitToRealloc"), hl_fun_free(f), -1;
    f->regs[ragain] = tbool, f->regs[runit] = hl_field_type(c, f->regs[0], unit), f->regs[rvoid] = tvoid, f->nregs += 3;
    const HlOp later[] = {
        wt_op(OCall0, 2, ragain, again),
        wt_op(OJFalse, 2, ragain, ret),
        wt_op(OField, 3, runit, 0, unit),
        wt_op(OCall2, 4, rvoid, wt_findex(c, fn[T_REDRAW_LATER]), WT_REG(m, 'P'), runit),
    };
    const HlOp first = wt_op(OCall0, 2, rvoid, begin);
    int failed = hl_fun_insert_entry(f, ret, later, 4);
    hl_fun_insert(f, 0, &first, 1);
    failed = failed || hl_edit_replace(e, fn[T_PORTRAIT], f);
    hl_fun_free(f);
    if (failed) return -1;

    f = hl_fun_decode(c, fn[T_REDRAWS]);
    if (!f || wt_match(c, f, redraws, 5, &m, "the redraws") || !wt_skips_only(c, f, 0, f->nops, redrawing, "the redraws"))
        return hl_fun_free(f), -1;
    int draw = m.at[2], loop = m.at[4];
    int rask = f->nregs, ron = rask + 1;
    rvoid = rask + 2;
    f->regs[rask] = tbool, f->regs[ron] = ti32, f->regs[rvoid] = tvoid, f->nregs += 3;
    const HlOp stop[] = {wt_op(OCall0, 2, rask, one), wt_op(OJFalse, 2, rask, loop), wt_op(ORet, 1, rvoid)};
    const HlOp off[] = {wt_op(OInt, 2, ron, hl_edit_int(e, 0)),  wt_op(OCall1, 3, rvoid, redraw, ron), wt_op(OCall0, 2, rask, stays),
                        wt_op(OJFalse, 2, rask, draw + 1),       wt_op(ORet, 1, rvoid)}; // still on the list
    const HlOp on[] = {wt_op(OInt, 2, ron, hl_edit_int(e, 1)), wt_op(OCall1, 3, rvoid, redraw, ron)};
    const HlOp wait[] = {wt_op(OCall0, 2, rask, due), wt_op(OJTrue, 2, rask, 0), wt_op(ORet, 1, rvoid)};
    hl_fun_insert(f, loop, stop, 3);
    hl_fun_insert(f, draw + 1, off, 5);
    hl_fun_insert(f, draw, on, 2);
    hl_fun_insert(f, 0, wait, 3);
    failed = hl_edit_replace(e, fn[T_REDRAWS], f);
    hl_fun_free(f);
    return failed;
}

// The stream at I of the list (N long) is taken into S, used from the next op on; the game drops one by splicing it out.
static const WtPat slot[] = {
    {OGetGlobal, "hxd.res.TextureStream", "G"},
    {OField, "streams", "LG"},
    {ONullCheck, NULL, "L"},
    {OField, "length", "NL"},
    {OJULt, NULL, "IN"},
    {OField, "array", "AL", 1},
    {OGetArray, NULL, "VAI"},
    {OUnsafeCast, "hxd.res.TextureStream", "SV"},
    {OGetGlobal, "hxd.res.TextureStream", "H", 1},
    {OField, "streams", "MH"},
    {ONullCheck, NULL, "M"},
    {OInt, "1", "K"},
    {OCall3, "hl.types.ArrayObj.splice", "_MIK"},
};

// An empty slot in the game's list of streams would throw before every frame, for good: dropped as a finished stream is.
static int empty_slots(HlCode *c, HlEdit *e, int target, int tvoid, int ti32) {
    HlFun *f = hl_fun_decode(c, target);
    int type = wt_fun_type(c, 2, ti32, ti32, tvoid);
    WtFound m;
    if (!f || type < 0 || wt_match(c, f, slot, 13, &m, "the list's slot")) return hl_fun_free(f), -1;
    int taken = m.at[7] + 1, rvoid = f->nregs++;
    // Dropped, the slot goes straight to the splice: nothing from there may read what was skipped, or the empty stream.
    if (!wt_can_skip(c, f, taken, m.at[8]) || !wt_unread(f, m.at[8], WT_REG(m, 'S')))
        return wt_log("  the list's slot: the code after the splice reads the stream"), hl_fun_free(f), -1;
    f->regs[rvoid] = tvoid;
    const HlOp drop[] = {wt_op(OJNotNull, 2, WT_REG(m, 'S'), taken),
                         wt_op(OCall2, 4, rvoid, hl_edit_native(e, "wtfix", "stream_lost", type), WT_REG(m, 'I'), WT_REG(m, 'N')),
                         wt_op(OJAlways, 1, m.at[8])};
    int failed = hl_fun_insert_entry(f, taken, drop, 3) || hl_edit_replace(e, target, f);
    hl_fun_free(f);
    return failed;
}

// The props P's three textures, loaded by its paths, then waited for: the first wait, where one still loading is read now.
static const WtPat textures[] = {
    {OField, "albedo", "UP"},
    {ONull, NULL, "_"},
    {OCallMethod, "loadTexture", "A_U_"},
    {OGetThis, "shared", "_"},
    {ONullCheck, NULL, "_"},
    {OField, "normal", "VP"},
    {ONull, NULL, "_"},
    {OCallMethod, "loadTexture", "N_V_"},
    {OGetThis, "shared", "_"},
    {ONullCheck, NULL, "_"},
    {OField, "pbr", "WP"},
    {ONull, NULL, "_"},
    {OCallMethod, "loadTexture", "R_W_"},
    {OInstanceClosure, "hrt.prefab.terrain.Terrain.~loadSurfaces.0", "C_", 1},
    {ONullCheck, NULL, "A"},
    {OCall2, "h3d.mat.Texture.waitLoad", "_AC"},
    {ONullCheck, NULL, "N"},
    {OCall2, "h3d.mat.Texture.waitLoad", "_NC"},
    {ONullCheck, NULL, "R"},
    {OCall2, "h3d.mat.Texture.waitLoad", "_RC"},
};

static int surfaces(HlCode *c, HlEdit *e, const int *fn) {
    if (!wt_signature(c, fn[T_FIND], "(hxd.res.Loader,String)->hxd.res.Any") || !wt_signature(c, fn[T_IMAGE], "(hxd.res.Any)->hxd.res.Image") ||
        !wt_signature(c, fn[T_LOAD_NOW], "(hxd.res.Image,ref<i32>)->h3d.mat.Texture"))
        return -1;
    HlFun *f = hl_fun_decode(c, fn[T_SURFACES]);
    WtFound m;
    if (!f || wt_match(c, f, textures, 20, &m, "the surfaces' textures")) return hl_fun_free(f), -1;
    int props = WT_REG(m, 'P'), wait = m.at[14];
    if (!wt_holds(f, m.at[10], wait, props)) return wt_log("  the surfaces' props change before the wait"), hl_fun_free(f), -1;
    enum { LOADING = 512 };
    const struct { int reg; const char *path; } loaded[] = {{WT_REG(m, 'R'), "pbr"}, {WT_REG(m, 'N'), "normal"}, {WT_REG(m, 'A'), "albedo"}};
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
            wt_op(OJEq, 3, r + FLAGS, r + MASK, wait),
            wt_op(OGetGlobal, 2, r + CLASS, holder),
            wt_op(OField, 3, r + LOADER, r + CLASS, hl_type_field(c, tclass, "currentInstance")),
            wt_op(OField, 3, r + PATH, props, hl_type_field(c, f->regs[props], loaded[i].path)),
            wt_op(OCall2, 4, r + ANY, wt_findex(c, fn[T_FIND]), r + LOADER, r + PATH),
            wt_op(OCall1, 3, r + IMAGE, wt_findex(c, fn[T_IMAGE]), r + ANY),
            wt_op(ONull, 1, r + MIP),
            wt_op(OCall2, 4, r + TEXTURE, wt_findex(c, fn[T_LOAD_NOW]), r + IMAGE, r + MIP),
        };
        hl_fun_insert(f, wait, now, sizeof now / sizeof now[0]);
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
    int choice, small_mips;
    if (!f || async_way(c, f, "the mips' async choice", &choice, &small_mips)) return hl_fun_free(f), -1;
    int rasync = f->nregs++;
    f->regs[rasync] = tbool;
    const HlOp ask[] = {wt_op(OCall0, 2, rasync, async), wt_op(OJTrue, 2, rasync, small_mips)};
    hl_fun_insert(f, choice, ask, 2);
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
