// Thousands of small pak reads cost a hard disk a seek each: those of 64 KB or less are answered from filecache.c.
#include "../fix.h"
#include "../filecache.h"

enum { T_READ, T_WHOLE, T_LOAD, T_SEEK, T_ALLOC, T_FADE, T_LOADED, T_COUNT };
static const WtTarget targets[T_COUNT] = {
    {"hxd.fmt.pak._FileSystem.PakEntry.readBytes", 0x93fc4ad277003d64ull, "(hxd.fmt.pak._FileSystem.PakEntry,haxe.io.Bytes,i32,i32,i32)->i32"},
    {"hxd.fmt.pak._FileSystem.PakEntry.getBytes", 0x2922d68c6e4662d2ull, "(hxd.fmt.pak._FileSystem.PakEntry)->haxe.io.Bytes"},
    {"hxd.fmt.pak.FileSystem.loadPak", 0xb77907f751d7e042ull, "(hxd.fmt.pak.FileSystem,String)->void"},
    {"hxd.fmt.pak._FileSystem.PakEntry.setPos", 0x022e37eea1319fc4ull}, // getBytes reads where it seeks
    {"haxe.io.$Bytes.alloc", 0},          // called as is
    {"Game.fadeOut", 0},                  // a call goes first, nothing else is relied on
    {"ui.win.LoadingScreen.onRemove", 0}, // the same
};

enum { R_OUT = 1, R_OUTPOS, R_POS, R_LEN }; // readBytes (this, out, outPos, pos, len)

static const WtPat read_part[] = {
    {OField, "dataPosition", "D_"}, // the place read: the file's data position plus pos
    {OToSFloat, NULL, "FP"},
    {OAdd, NULL, "ADF"},
    {OCall3, "hxd.fmt.pak.$FileSeek.seek", "_IA_", 1},
    {OCall4, "sys.io.FileInput.readBytes", "_IBOL", 1}, // into out at outPos, len bytes at most
    {ORet, NULL, "T", 1},                               // the one return: how much was read
};
static const char *const part_does[] = { // all left out when the bytes are kept; the totals are only counts
    "hxd.fmt.pak.FileSystem.getFile", "hxd.fmt.pak.$FileSeek.seek", "sys.io.FileInput.readBytes", "totalReadBytes",
    "totalReadCount", NULL};
static const WtPat read_whole[] = {
    {OField, "dataSize", "S_"}, // the whole file, returned as read
    {OCall2, "haxe.io.Input.read", "R_S"},
    {ORet, NULL, "R"},
};
static const char *const whole_does[] = {
    "hxd.fmt.pak._FileSystem.PakEntry.setPos", "hxd.fmt.pak.FileSystem.getFile", "haxe.io.Input.read", "totalReadBytes",
    "totalReadCount", NULL};
static const WtPat numbered[] = { // the pak's number: how many came before it, as the game opens it by
    {OGetThis, "files", "F"},
    {ONullCheck, NULL, "F"},
    {OField, "length", "NF"},
    {OSetField, "path", "_A", 1},
    {OCall2, "hl.types.ArrayObj.push", NULL, 1},
    {OCall2, "hxd.fmt.pak.FileSystem.getFile", "__N", 1}, // it opens path A
};

static int written(const HlFun *f, int reg) {
    for (int k = 0; k < f->nops; k++)
        if (hl_op_writes(&f->ops[k]) == reg) return 1;
    return 0;
}

// Answers getBytes with a new Bytes, as the game's read makes; on a miss the read goes on and is learned at its end.
static int whole_file(HlCode *c, HlEdit *e, int target, int alloc, int at, int get, int put, int tbytes) {
    HlFun *f = hl_fun_decode(c, target);
    WtFound m;
    if (!f || wt_match(c, f, read_whole, 3, &m, "the whole file") || !wt_skips_only(c, f, 0, f->nops, whole_does, "the whole file"))
        return hl_fun_free(f), -1;
    int result = WT_REG(m, 'R');
    int tentry = f->regs[0], tout = f->regs[result], file = hl_type_field(c, tentry, "file");
    int tfile = hl_field_type(c, tentry, file), ti32 = hl_find_type(c, HI32, NULL), tvoid = hl_find_type(c, HVOID, NULL);
    int b = hl_type_field(c, tout, "b"), length = hl_type_field(c, tout, "length");
    enum { FILE_, AT, PAK, SIZE, LIMIT, OUT, DATA, N, ZERO, VOID, NREGS };
    const int types[NREGS] = {[FILE_] = tfile, [AT] = hl_find_type(c, HF64, NULL), [PAK] = ti32, [SIZE] = ti32,
                              [LIMIT] = ti32, [OUT] = tout, [DATA] = tbytes, [N] = ti32, [ZERO] = ti32, [VOID] = tvoid};
    int r = f->nregs;
    for (int i = 0; i < NREGS; i++) f->regs[f->nregs++] = types[i];
    const HlOp learn[] = {
        wt_op(OField, 3, r + DATA, result, b),
        wt_op(OField, 3, r + SIZE, result, length),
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
    int failed = hl_fun_insert_entry(f, m.at[2], learn, sizeof learn / sizeof learn[0]);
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
    WtFound m;
    if (!f || wt_match(c, f, read_part, 6, &m, "the read") || !wt_skips_only(c, f, 0, f->nops, part_does, "the read"))
        return hl_fun_free(f), -1;
    if (WT_REG(m, 'P') != R_POS || WT_REG(m, 'B') != R_OUT || WT_REG(m, 'O') != R_OUTPOS || WT_REG(m, 'L') != R_LEN ||
        written(f, R_POS) || written(f, R_OUT))
        return hl_fun_free(f), wt_log("  readBytes does not seek and read by its arguments pos, out, outPos and len"), -1;
    int tentry = f->regs[0], tout = f->regs[R_OUT], file = hl_type_field(c, tentry, "file");
    int tfile = hl_field_type(c, tentry, file);
    enum { FILE_, LEFT, AT, POS, PAK, DATA, OUTPOS, N, ZERO, KEPT, VOID, NREGS };
    const int types[NREGS] = {[FILE_] = tfile, [LEFT] = ti32, [AT] = tf64, [POS] = tf64, [PAK] = ti32, [DATA] = tbytes,
                              [OUTPOS] = ti32, [N] = ti32, [ZERO] = ti32, [KEPT] = ti32, [VOID] = tvoid};
    int r = f->nregs;
    for (int i = 0; i < NREGS; i++) f->regs[f->nregs++] = types[i];
    const HlOp learn[] = {wt_op(OCall3, 5, r + KEPT, put, r + DATA, r + OUTPOS, WT_REG(m, 'T'))};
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
    int failed = hl_fun_insert_entry(f, m.at[5], learn, 1);
    if (!failed) hl_fun_insert(f, 0, answer, sizeof answer / sizeof answer[0]);
    if (!failed) hl_fun_insert(f, 0, to_end, sizeof to_end / sizeof to_end[0]);
    failed = failed || hl_edit_replace(e, fn[T_READ], f);
    hl_fun_free(f);
    if (failed || whole_file(c, e, fn[T_WHOLE], wt_findex(c, fn[T_ALLOC]), at, get, put, tbytes)) return -1;
    if (!(f = hl_fun_decode(c, fn[T_LOAD])) || wt_match(c, f, numbered, 6, &m, "the pak's number")) return hl_fun_free(f), -1;

    int path = WT_REG(m, 'A'), rpath = f->nregs++, rvoid = f->nregs++;
    f->regs[rpath] = tbytes, f->regs[rvoid] = tvoid;
    int covered = hl_edit_native(e, "wtfix", "screen_covered", wt_fun_type(c, 0, -1, -1, tvoid));
    const HlOp name[] = {
        wt_op(ONullCheck, 1, path),
        wt_op(OField, 3, rpath, path, hl_type_field(c, f->regs[path], "bytes")),
        wt_op(OCall2, 4, rvoid, named, WT_REG(m, 'N'), rpath),
    };
    hl_fun_insert(f, m.at[3] + 1, name, sizeof name / sizeof name[0]);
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
