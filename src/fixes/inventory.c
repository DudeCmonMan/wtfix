// Every window that opens or closes shows or hides the inventory panel, which first takes the panel's filter off and so builds
// all its slots anew: shown, they are then built again; hidden, nobody sees them. The filter now goes without that.
#include "../fix.h"

enum { T_SHOW, T_FILTER, T_RESET, T_COUNT };
static const WtTarget targets[T_COUNT] = {
    {"ui.comp.gameUIComp.GameInventory.showInventory", 0xf17bfb8d9770c3c5ull}, // op 93: the filter; op 106: built, when shown
    {"ui.comp.Inventory.applyFilter", 0xfb41cf33817ab344ull}, // copied, not patched: the filter menu's
    {"ui.comp.Inventory.resetUIPos", 0x44320ceadf58286dull},  // copied, not patched: the sort menu's too
};

static int copy(HlCode *c, HlEdit *e, int target, int at, const char *calls, HlOp instead) {
    HlFun *f = hl_fun_decode(c, target);
    int made = -1;
    if (f && wt_expect(c, f, at, OCall1, calls)) f->ops[at] = instead, made = hl_edit_add(e, f);
    hl_fun_free(f);
    return made;
}

static int apply(HlCode *c, HlEdit *e, const int *fn) {
    int reset = copy(c, e, fn[T_RESET], 40, "ui.comp.Inventory.forceUpdate", wt_op(ONop, 0));
    if (reset < 0) return -1;
    int filter = copy(c, e, fn[T_FILTER], 3, "ui.comp.Inventory.resetUIPos", wt_op(OCall1, 3, 2, reset, 0));
    HlFun *f = filter < 0 ? NULL : hl_fun_decode(c, fn[T_SHOW]);
    if (!f || !wt_expect(c, f, 93, OCall2, "ui.comp.Inventory.applyFilter") || !wt_expect(c, f, 106, OCall1, "ui.comp.Inventory.forceUpdate"))
        return hl_fun_free(f), -1;
    f->ops[93].a[1] = filter;
    int failed = hl_edit_replace(e, fn[T_SHOW], f);
    hl_fun_free(f);
    return failed;
}

const WtFix fix_inventory = {"inventory", "the inventory panel is built once when shown, not when hidden", targets, T_COUNT, apply};
