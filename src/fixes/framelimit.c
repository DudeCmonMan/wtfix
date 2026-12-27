// The cap is waited out before the window's events are read, so the next frame starts from fresh input.
#include "../fix.h"

static const WtTarget targets[] = {
    {"hxd.$System.mainLoop", 0xc976e13cbbde2c3aull, "()->void"},
};

// Its frame: the events read, later the frame presented.
static const WtPat frame[] = {
    {OCall1, "dx.$Loop.processEvents"},
    {OCallMethod, "present", NULL, 1},
};

static int apply(HlCode *c, HlEdit *e, const int *fn) {
    int tvoid = hl_find_type(c, HVOID, NULL);
    HlFun *f = hl_fun_decode(c, fn[0]);
    WtFound m;
    if (wt_match(c, f, frame, 2, &m, "the frame")) return hl_fun_free(f), -1;
    int rvoid = f->nregs;
    f->regs[f->nregs++] = tvoid;
    HlOp wait = wt_op(OCall0, 2, rvoid, hl_edit_native(e, "wtfix", "frame_limit", wt_fun_type(c, 0, -1, -1, tvoid)));
    hl_fun_insert(f, 0, &wait, 1);
    int result = hl_edit_replace(e, fn[0], f) ? -1 : 0;
    hl_fun_free(f);
    return result;
}

const WtFix fix_framelimit = {"framelimit", "a frame rate cap ([perf] fps_limiter), waited out before each frame reads input",
                              targets, 1, apply};
