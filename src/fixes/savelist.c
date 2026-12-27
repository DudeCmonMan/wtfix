// The save list reads, de-obfuscates, inflates and hashes every save whole only to show its header. It reads the
// header chunks only and skips the integrity check, so a damaged save shows in the list and fails when loaded.
#include "../fix.h"
#include <string.h>

static const WtTarget targets[] = {
    {"ui.win.$LoadGame.~loadGames.0", 0x58b42d4475bd93b7ull, "(,String,hl.types.ArrayObj,bool,(virtual<corrupted,file,header,localFile>)->bool)->void"}, // the list's per-file loop
    {"mpman.$Storage.read", 0x0a382507acc8d6a8ull, "(String,mpman.Location)->haxe.io.Bytes"},
    {"sys.io.$File.getBytes", 0xfb45cddce182f8d3ull, "(String)->haxe.io.Bytes"},
    {"st.$GameState.readSave", 0x9f7ae55a03cecad6ull, "(virtual<data,header,sign>)->virtual<corrupted,data,header>"},
    {"ui.win.$LoadGame.getReasonLoad", 0, "(String,virtual<corrupted,data,header>)->ui.win.NoLoadReason"}, // the list calls it
};

static const WtPat file_read[] = {{OCall2, "std@file_contents"}};
// Two only: the game folder and the user data path.
static const WtPat two_reads[] = {{OCall1, "sys.io.$File.getBytes"}, {OCall1, "sys.io.$File.getBytes", NULL, 1}};
// A file is read and parsed, and again to report a failure other than "Not a save".
static const WtPat list_reads[] = {
    {OCall2, "mpman.$Storage.read", "B__"},
    {ONullCheck, NULL, "B"},
    {OInt, "0", "Z"},
    {OInt, "3", "N"},
    {ONull, NULL, "E"},
    {OCall4, "haxe.io.Bytes.getString", "_BZNE"},
    {OCall1, "st.$GameState.readSave", "RF", 1},
    {OCall2, "mpman.$Storage.read", "C__", 1},
    {OCall1, "st.$GameState.readSave", "SG", 1},
};
enum { LIST_READ, LIST_DELETED = 5, LIST_PARSE, LIST_READ_AGAIN, LIST_PARSE_AGAIN, LIST_LINES };
// Where compressed and uncompressed saves meet, then the result: header H, data D (as E), corrupted C.
static const WtPat save_result[] = {
    {ONullCheck, NULL, "H"},
    {OField, "compressed", "XH"},
    {OJNull, NULL, "X"},
    {OCall2, "haxe.zip.$Uncompress.run", "_D_", 1},
    {ONew, "virtual<corrupted,data,header>", "R", 1},
    {OSetField, "header", "RH"},
    {OSetField, "data", "RE"},
    {OSetField, "corrupted", "RC"},
    {ORet, NULL, "R"},
};

// All it does between the two, which the list goes without: inflating the data, checking it and reporting a bad save.
static const char *const checks[] = {
    "compressed", "haxe.zip.$Uncompress.run", "st.$GameState.makeSignature", "haxe.io.Bytes.compare", "header", "data",
    "$Main.logSendSave", "st.GameState.hasTag", "$Main.get_isBeta", "$String.__add__", "$Main.getLogParams",
    "$Main.getSave", "shiro.online.$Log.logError", NULL};

// A chunk, its length N read before it.
static const WtPat chunk[] = {
    {OCall1, "haxe.io.Input.readInt32", "N_"},
    {OCall2, "haxe.io.Input.read", "B_N"},
    {OCall2, "hl.types.ArrayObj.push", "__B"},
};

// Whether the data is taken off the chunks, cast and moved right before the paths meet: nothing looks at it on the way.
static int just_read(HlCode *c, const HlFun *f, int meet, int data) {
    const HlOp *o = &f->ops[meet - 3];
    return meet >= 3 && wt_expect(c, f, meet - 3, OCall1, "hl.types.ArrayObj.shift") && o[1].op == OSafeCast &&
           o[1].a[1] == o[0].a[0] && o[2].op == OMov && o[2].a[1] == o[1].a[0] && o[2].a[0] == data &&
           !wt_jumps_to(f, meet - 2, NULL, 0) && !wt_jumps_to(f, meet - 1, NULL, 0);
}

static int names(HlCode *c, const HlFun *f, int at, int op, const char *name) {
    char buf[512];
    return f->ops[at].op == op && !strcmp(hl_op_name(c, f->regs, &f->ops[at], buf, sizeof buf), name);
}

// Whether the list uses the headers alone: the bytes only go to readSave, and nothing takes a save's data but the report.
static int headers_alone(HlCode *c, const HlFun *f, const WtFound *m) {
    int bytes = WT_REG(*m, 'B'), again = WT_REG(*m, 'C'), file = WT_REG(*m, 'F'), file_again = WT_REG(*m, 'G');
    int save = WT_REG(*m, 'R'), reported = WT_REG(*m, 'S');
    for (int k = 0; k < f->nops; k++) {
        const HlOp *o = &f->ops[k];
        if (o->op == ONullCheck) continue;
        if (((wt_reads(o, bytes) || wt_reads(o, again)) && k != m->at[LIST_DELETED] && !names(c, f, k, ODynSet, "data")) ||
            ((wt_reads(o, file) || wt_reads(o, file_again)) && !names(c, f, k, OCall1, "st.$GameState.readSave") &&
             !names(c, f, k, OCall1, "$Main.logSendSave"))) {
            wt_log("  the list uses a file's bytes at op %d", k);
            return 0;
        }
        if ((wt_reads(o, save) || wt_reads(o, reported)) && !names(c, f, k, OField, "header") &&
            !names(c, f, k, OField, "corrupted") && !names(c, f, k, OCall2, "ui.win.$LoadGame.getReasonLoad") &&
            !(names(c, f, k, OField, "data") && wt_holds(f, m->at[LIST_PARSE_AGAIN], k, reported))) {
            wt_log("  the list uses more of a save than its header at op %d", k);
            return 0;
        }
    }
    return 1;
}

static int reason_from_header(HlCode *c, int function) {
    HlFun *f = hl_fun_decode(c, function);
    int ok = f != NULL;
    for (int k = 0; ok && k < f->nops; k++)
        ok = !wt_reads(&f->ops[k], 1) || f->ops[k].op == ONullCheck || names(c, f, k, OField, "header");
    hl_fun_free(f);
    if (!ok) wt_log("  getReasonLoad uses more of a save than its header");
    return ok;
}

static int fail(HlFun *a, HlFun *b, HlFun *c, HlFun *d) {
    hl_fun_free(a), hl_fun_free(b), hl_fun_free(c), hl_fun_free(d);
    return -1;
}

static int apply(HlCode *c, HlEdit *e, const int *fn) {
    HlFun *list = hl_fun_decode(c, fn[0]), *read = hl_fun_decode(c, fn[1]), *bytes = hl_fun_decode(c, fn[2]),
          *save = hl_fun_decode(c, fn[3]);
    if (!list || !read || !bytes || !save) return fail(list, read, bytes, save);

    // getBytes, reading the header chunks only (wtfix@file_head has file_contents' type and contract).
    WtFound m;
    int contents = hl_find_native(c, "std", "file_contents");
    if (contents < 0 || wt_match(c, bytes, file_read, 1, &m, "getBytes' read")) return fail(list, read, bytes, save);
    bytes->ops[m.at[0]].a[1] = hl_edit_native(e, "wtfix", "file_head", c->natives[contents].type);
    int head_bytes = hl_edit_add(e, bytes);

    // Storage.read through it.
    if (wt_match(c, read, two_reads, 2, &m, "Storage.read's reads")) return fail(list, read, bytes, save);
    read->ops[m.at[0]].a[1] = read->ops[m.at[1]].a[1] = head_bytes;
    int head_read = hl_edit_add(e, read);

    // readSave returns the header once the data is empty; nothing may have looked at the data before.
    WtFound s;
    if (wt_match(c, save, save_result, 9, &s, "readSave's result")) return fail(list, read, bytes, save);
    int data = WT_REG(s, 'D'), corrupted = WT_REG(s, 'C'), ti32 = hl_find_type(c, HI32, NULL);
    int length = hl_type_field(c, save->regs[data], "length"), zero = hl_find_int(c, 0);
    if (wt_match(c, save, chunk, 3, &m, "readSave's chunks")) return fail(list, read, bytes, save);
    if (!just_read(c, save, s.at[0], data) || !wt_unread(save, m.at[2] + 1, WT_REG(m, 'N'))) {
        wt_log("  readSave may look at the data, which the list leaves empty, before op %d", s.at[0]);
        return fail(list, read, bytes, save);
    }
    for (int k = s.at[0]; k < s.at[4]; k++)
        if (save->ops[k].op == ORet) {
            wt_log("  readSave may return at op %d, which the list goes past", k);
            return fail(list, read, bytes, save);
        }
    if (!wt_holds(save, s.at[0], s.at[3], data) || WT_REG(s, 'E') != data || length < 0 || zero < 0 ||
        c->types[save->regs[corrupted]].kind != HBOOL) {
        wt_log("  readSave's data or result is not as expected");
        return fail(list, read, bytes, save);
    }
    if (!wt_skips_only(c, save, s.at[0], s.at[4], checks, "readSave's checks")) return fail(list, read, bytes, save);
    int rlength = save->nregs, rzero = save->nregs + 1;
    save->regs[save->nregs++] = ti32;
    save->regs[save->nregs++] = ti32;
    int meet = s.at[0], made = s.at[4];
    HlOp early[] = {
        wt_op(OJNull, 2, data, meet),
        wt_op(OField, 3, rlength, data, length),
        wt_op(OInt, 2, rzero, zero),
        wt_op(OJNotEq, 3, rlength, rzero, meet),
        wt_op(OBool, 2, corrupted, 0),
        wt_op(OJAlways, 1, made),
    };
    // An uncompressed save jumps to where they meet: the check runs on that path too.
    if (hl_fun_insert_entry(save, meet, early, 6)) return fail(list, read, bytes, save);
    int head_save = hl_edit_add(e, save);

    // Both reads and parses use the header-only copies, which reject the same files again.
    if (head_bytes < 0 || head_read < 0 || head_save < 0 || wt_match(c, list, list_reads, LIST_LINES, &m, "the list's reads") ||
        !headers_alone(c, list, &m) || !reason_from_header(c, fn[4]))
        return fail(list, read, bytes, save);
    list->ops[m.at[LIST_READ]].a[1] = list->ops[m.at[LIST_READ_AGAIN]].a[1] = head_read;
    list->ops[m.at[LIST_PARSE]].a[1] = list->ops[m.at[LIST_PARSE_AGAIN]].a[1] = head_save;
    int r = hl_edit_replace(e, fn[0], list);
    fail(list, read, bytes, save);
    return r;
}

const WtFix fix_savelist = {"savelist", "save list reads headers only", targets, 5, apply};
