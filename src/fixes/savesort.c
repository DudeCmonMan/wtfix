// Load Game lists saves newest first but puts each campaign's autosave in front unsorted; the combined list is sorted
// again with the game's comparator (stable, so equal times keep their order). Continue sorts its own copy.
#include "../fix.h"

static const WtTarget targets[] = {
    {"ui.win.$LoadGame.loadGames", 0x05fbe4b0f7195c94ull, "(ui.win.LoadGameMode)->hl.types.ArrayObj"},
};

static const WtPat sort[] = {
    {OStaticClosure, "ui.win.$LoadGame.~loadGames.3", "C"},
    {OInstanceClosure, "ui.win.$LoadGame.~loadGames.4", "BC"},
    {OCall2, "hl.types.ArrayObj.sort", "V_B"},
};
static const WtPat join[] = {{OCall2, "hl.types.ArrayObj.concat", "J__"}}; // the autosaves put in front

static int apply(HlCode *c, HlEdit *e, const int *fn) {
    HlFun *f = hl_fun_decode(c, fn[0]);
    WtFound s, j;
    if (!f || wt_match(c, f, sort, 3, &s, "the sort") || wt_match(c, f, join, 1, &j, "the join")) {
        hl_fun_free(f);
        return -1;
    }
    if (!wt_holds(f, s.at[2], j.at[0], -1)) return hl_fun_free(f), wt_log("  the saves are not always sorted before the join"), -1;
    // In registers of their own: the game may keep something else in the first sort's by now.
    int closure = f->nregs++, comparator = f->nregs++;
    f->regs[closure] = f->regs[WT_REG(s, 'C')];
    f->regs[comparator] = f->regs[WT_REG(s, 'B')];
    HlOp again[] = {
        wt_op(OStaticClosure, 2, closure, f->ops[s.at[0]].a[1]),
        wt_op(OInstanceClosure, 3, comparator, f->ops[s.at[1]].a[1], closure),
        wt_op(OCall2, 4, WT_REG(s, 'V'), f->ops[s.at[2]].a[1], WT_REG(j, 'J'), comparator),
    };
    hl_fun_insert(f, j.at[0] + 1, again, 3);
    int r = hl_edit_replace(e, fn[0], f);
    hl_fun_free(f);
    return r;
}

const WtFix fix_savesort = {"savesort", "Load Game: autosaves sorted with the other saves, newest first", targets, 1, apply};
