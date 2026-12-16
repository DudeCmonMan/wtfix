// Thousands of small pak reads cost a hard disk a seek each: those of 64 KB or less are answered from filecache.c.
#include "../fix.h"
#include "../filecache.h"

enum { T_READ, T_WHOLE, T_LOAD, T_ALLOC, T_FADE, T_LOADED, T_COUNT };
static const WtTarget targets[T_COUNT] = {
    {"hxd.fmt.pak._FileSystem.PakEntry.readBytes", 0x93fc4ad277003d64ull}, // (this, out, outPos, pos, len), returns r7
    {"hxd.fmt.pak._FileSystem.PakEntry.getBytes", 0x2922d68c6e4662d2ull},  // the whole file, returns r7 at op 23
    {"hxd.fmt.pak.FileSystem.loadPak", 0xb77907f751d7e042ull},             // numbers the pak files.length
    {"haxe.io.$Bytes.alloc", 0},                                           // called as is
    {"Game.fadeOut", 0},                                                   // a call goes first, nothing else is relied on
    {"ui.win.LoadingScreen.onRemove", 0},                                  // the same
};

enum { R_OUT = 1, R_OUTPOS, R_POS, R_LEN, R_TOTAL = 7, RETURN = 47 };

// Answers getBytes with a new Bytes, as the game's read makes; on a miss the read goes on and is learned at its end.
static int whole_file(HlCode *c, HlEdit *e, int target, int alloc, int at, int get, int put, int tbytes) {
    HlFun *f = hl_fun_decode(c, target);
    if (!f) return -1;
    enum { R_RESULT = 7, RETURN_WHOLE = 23 };
    int tentry = f->regs[0], tout = f->regs[R_RESULT], file = hl_type_field(c, tentry, "file");
    int tfile = hl_field_type(c, tentry, file), ti32 = hl_find_type(c, HI32, NULL), tvoid = hl_find_type(c, HVOID, NULL);
    int b = hl_type_field(c, tout, "b"), length = hl_type_field(c, tout, "length");
    enum { FILE_, AT, PAK, SIZE, LIMIT, OUT, DATA, N, ZERO, VOID, NREGS };
    const int types[NREGS] = {[FILE_] = tfile, [AT] = hl_find_type(c, HF64, NULL), [PAK] = ti32, [SIZE] = ti32,
                              [LIMIT] = ti32, [OUT] = tout, [DATA] = tbytes, [N] = ti32, [ZERO] = ti32, [VOID] = tvoid};
    int r = f->nregs;
    for (int i = 0; i < NREGS; i++) f->regs[f->nregs++] = types[i];
    const HlOp learn[] = {
        wt_op(OField, 3, r + DATA, R_RESULT, b),
        wt_op(OField, 3, r + SIZE, R_RESULT, length),
        wt_op(OInt, 2, r + ZERO, hl_edit_int(e, 0)),
        wt_op(OCall3, 5, r + N, put, r + DATA, r + ZERO, r + SIZE),
    };
    const HlOp answer[] = {
        wt_op(OField, 3, r + FILE_, 0, file),
        wt_op(ONullCheck, 1, r + FILE_),
        wt_op(OField, 3, r + AT, r + FILE_, hl_type_field(c, tfile, "dataPosition")),
        wt_op(OField, 3, r + PAK, 0, hl_type_field(c, tentry, "pakFile")),
        wt_op(OCall2, 4, r + VOID, at, r + PAK, r + AT),
        wt_op(OField, 3, r + SIZE, r + FILE_, hl_type_field(c, tfile, "dataSize")),
        wt_op(OInt, 2, r + LIMIT, hl_edit_int(e, WT_CACHE_LIMIT)),
        wt_op(OJSLt, 3, r + LIMIT, r + SIZE, 0), // op 0 as it was: the read
        wt_op(OCall1, 3, r + OUT, alloc, r + SIZE),
        wt_op(OField, 3, r + DATA, r + OUT, b),
        wt_op(OInt, 2, r + ZERO, hl_edit_int(e, 0)),
        wt_op(OCall3, 5, r + N, get, r + DATA, r + ZERO, r + SIZE),
        wt_op(OInt, 2, r + ZERO, hl_edit_int(e, 0)),
        wt_op(OJSLt, 3, r + N, r + ZERO, 0),
        wt_op(ORet, 1, r + OUT),
    };
    int failed = hl_fun_insert_entry(f, RETURN_WHOLE, learn, sizeof learn / sizeof learn[0]);
    if (!failed) hl_fun_insert(f, 0, answer, sizeof answer / sizeof answer[0]);
    failed = failed || hl_edit_replace(e, target, f);
    hl_fun_free(f);
    return failed ? -1 : 0;
}

static int type3(HlCode *c, int a, int b, int d, int ret) {
    for (int i = 0; i < c->ntypes; i++) {
        const HlType *t = &c->types[i];
        if (t->kind == HFUN && t->nargs == 3 && t->ret == ret && t->args[0] == a && t->args[1] == b && t->args[2] == d)
            return i;
    }
    return -1;
}

static int apply(HlCode *c, HlEdit *e, const int *fn) {
    int tvoid = hl_find_type(c, HVOID, NULL), ti32 = hl_find_type(c, HI32, NULL), tf64 = hl_find_type(c, HF64, NULL);
    int tbytes = hl_find_type(c, HBYTES, NULL);
    if (!wt_signature(c, fn[T_ALLOC], "(i32)->haxe.io.Bytes")) return -1;
    int t_at = wt_fun_type(c, 2, ti32, tf64, tvoid), t_copy = type3(c, tbytes, ti32, ti32, ti32);
    int t_named = wt_fun_type(c, 2, ti32, tbytes, tvoid);
    if (t_at < 0 || t_copy < 0 || t_named < 0) return wt_log("  a native's type is not in this build"), -1;
    int at = hl_edit_native(e, "wtfix", "cache_at", t_at), get = hl_edit_native(e, "wtfix", "cache_get", t_copy);
    int put = hl_edit_native(e, "wtfix", "cache_put", t_copy), named = hl_edit_native(e, "wtfix", "pak_named", t_named);

    HlFun *f = hl_fun_decode(c, fn[T_READ]);
    if (!f) return -1;
    int tentry = f->regs[0], tout = f->regs[R_OUT], file = hl_type_field(c, tentry, "file");
    int tfile = hl_field_type(c, tentry, file);
    enum { FILE_, LEFT, AT, POS, PAK, DATA, OUTPOS, N, ZERO, KEPT, VOID, NREGS };
    const int types[NREGS] = {[FILE_] = tfile, [LEFT] = ti32, [AT] = tf64, [POS] = tf64, [PAK] = ti32, [DATA] = tbytes,
                              [OUTPOS] = ti32, [N] = ti32, [ZERO] = ti32, [KEPT] = ti32, [VOID] = tvoid};
    int r = f->nregs;
    for (int i = 0; i < NREGS; i++) f->regs[f->nregs++] = types[i];
    const HlOp learn[] = {wt_op(OCall3, 5, r + KEPT, put, r + DATA, r + OUTPOS, R_TOTAL)};
    const HlOp to_end[] = { // no further than the file's end, as the game does below: the next file follows it
        wt_op(OField, 3, r + FILE_, 0, file),
        wt_op(ONullCheck, 1, r + FILE_),
        wt_op(OField, 3, r + LEFT, r + FILE_, hl_type_field(c, tfile, "dataSize")),
        wt_op(OSub, 3, r + LEFT, r + LEFT, R_POS),
        wt_op(OJSGte, 3, r + LEFT, R_LEN, 0),
        wt_op(OMov, 2, R_LEN, r + LEFT),
    };
    const HlOp answer[] = {
        wt_op(OField, 3, r + AT, r + FILE_, hl_type_field(c, tfile, "dataPosition")),
        wt_op(OToSFloat, 2, r + POS, R_POS),
        wt_op(OAdd, 3, r + AT, r + AT, r + POS),
        wt_op(OField, 3, r + PAK, 0, hl_type_field(c, tentry, "pakFile")),
        wt_op(OCall2, 4, r + VOID, at, r + PAK, r + AT),
        wt_op(ONullCheck, 1, R_OUT),
        wt_op(OField, 3, r + DATA, R_OUT, hl_type_field(c, tout, "b")),
        wt_op(OMov, 2, r + OUTPOS, R_OUTPOS), // the loop moves it
        wt_op(OCall3, 5, r + N, get, r + DATA, r + OUTPOS, R_LEN),
        wt_op(OInt, 2, r + ZERO, hl_edit_int(e, 0)),
        wt_op(OJSLt, 3, r + N, r + ZERO, 0), // op 0 as it was: the read
        wt_op(ORet, 1, r + N),
    };
    int failed = hl_fun_insert_entry(f, RETURN, learn, 1);
    if (!failed) hl_fun_insert(f, 0, answer, sizeof answer / sizeof answer[0]);
    if (!failed) hl_fun_insert(f, 0, to_end, sizeof to_end / sizeof to_end[0]);
    failed = failed || hl_edit_replace(e, fn[T_READ], f);
    hl_fun_free(f);
    if (failed || whole_file(c, e, fn[T_WHOLE], wt_findex(c, fn[T_ALLOC]), at, get, put, tbytes)) return -1;
    if (!(f = hl_fun_decode(c, fn[T_LOAD]))) return -1;

    int files = hl_type_field(c, f->regs[0], "files"), tfiles = hl_field_type(c, f->regs[0], files);
    int rfiles = f->nregs, rnumber = rfiles + 1, rpath = rfiles + 2, rvoid = rfiles + 3;
    f->regs[rfiles] = tfiles, f->regs[rnumber] = ti32, f->regs[rpath] = tbytes, f->regs[rvoid] = tvoid;
    f->nregs += 4;
    int covered = hl_edit_native(e, "wtfix", "screen_covered", wt_fun_type(c, 0, -1, -1, tvoid));
    const HlOp name[] = {
        wt_op(OField, 3, rfiles, 0, files),
        wt_op(ONullCheck, 1, rfiles),
        wt_op(OField, 3, rnumber, rfiles, hl_type_field(c, tfiles, "length")),
        wt_op(ONullCheck, 1, 1),
        wt_op(OField, 3, rpath, 1, hl_type_field(c, f->regs[1], "bytes")),
        wt_op(OCall2, 4, rvoid, named, rnumber, rpath),
    };
    hl_fun_insert(f, 0, name, sizeof name / sizeof name[0]);
    failed = hl_edit_replace(e, fn[T_LOAD], f);
    hl_fun_free(f);
    for (int k = T_FADE; k <= T_LOADED && !failed; k++) {
        if (!(f = hl_fun_decode(c, fn[k]))) return -1;
        f->regs[f->nregs++] = tvoid;
        HlOp call = wt_op(OCall0, 2, f->nregs - 1, covered);
        hl_fun_insert(f, 0, &call, 1);
        failed = hl_edit_replace(e, fn[k], f);
        hl_fun_free(f);
    }
    return failed ? -1 : 0;
}

const WtFix fix_filecache = {"filecache", "small files and headers kept between runs", targets, T_COUNT, apply};
