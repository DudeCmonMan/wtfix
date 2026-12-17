// Once a frame from the game's own GC policy (lib.GC.update): start a search, or collect when one is done.
#include "../fix.h"

static const WtTarget targets[] = {{"lib.$GC.update", 0}}; // a call goes first

static int apply(HlCode *c, HlEdit *e, const int *fn) {
    if (!wt_native_ready || !wt_native_ready("gcmark")) {
        wt_log("  libhl.dll's collector is not connected (see the gcmark: line above)");
        return -1;
    }
    int tvoid = hl_find_type(c, HVOID, NULL), type = wt_fun_type(c, 0, -1, -1, tvoid);
    HlFun *f = type < 0 ? NULL : hl_fun_decode(c, fn[0]);
    if (!f) return -1;
    int rvoid = f->nregs++;
    f->regs[rvoid] = tvoid;
    const HlOp frame = wt_op(OCall0, 2, rvoid, hl_edit_native(e, "wtfix", "gc_mark_frame", type));
    hl_fun_insert(f, 0, &frame, 1);
    int failed = hl_edit_replace(e, fn[0], f);
    hl_fun_free(f);
    return failed;
}

const WtFix fix_gcmark = {"gcmark", "garbage collections search for what is in use beside the game", targets, 1, apply};
