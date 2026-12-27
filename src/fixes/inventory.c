// Every window that opens or closes shows or hides the inventory panel, which first takes the panel's filter off and so builds
// all its slots anew: shown, they are then built again; hidden, nobody sees them. The filter now goes without that.
#include "../fix.h"

enum { T_SHOW, T_FILTER, T_RESET, T_COUNT };
static const WtTarget targets[T_COUNT] = {
    {"ui.comp.gameUIComp.GameInventory.showInventory", 0xf17bfb8d9770c3c5ull, "(ui.comp.gameUIComp.GameInventory,bool)->bool"},
    {"ui.comp.Inventory.applyFilter", 0xfb41cf33817ab344ull, "(ui.comp.Inventory,(st.Item)->bool)->void"}, // copied, not patched: the filter menu's
    {"ui.comp.Inventory.resetUIPos", 0x44320ceadf58286dull, "(ui.comp.Inventory)->void"},  // copied, not patched: the sort menu's too
};

static const WtPat shown[] = {
    {OGetThis, "inventory", "P"}, // the panel shown or hidden: S
    {ONullCheck, NULL, "P"},
    {OCall2, "ui.comp.LayerElement.set_visible", "_PS"},
    {OCall2, "ui.comp.Inventory.applyFilter", "_I_", 1}, // its filter taken off
    {OJFalse, NULL, "S"},
    {OCall1, "ui.comp.Inventory.forceUpdate", "_I", 1}, // built, when shown
};

// The function again, its one call to `calls` made to `instead`, or taken out (-1).
static int copy(HlCode *c, HlEdit *e, int target, const char *calls, int instead) {
    HlFun *f = hl_fun_decode(c, target);
    const WtPat call[] = {{OCall1, calls}};
    WtFound m;
    int made = -1;
    if (f && !wt_match(c, f, call, 1, &m, calls)) {
        if (instead < 0) f->ops[m.at[0]] = wt_op(ONop, 0);
        else f->ops[m.at[0]].a[1] = instead;
        made = hl_edit_add(e, f);
    }
    hl_fun_free(f);
    return made;
}

static int apply(HlCode *c, HlEdit *e, const int *fn) {
    int reset = copy(c, e, fn[T_RESET], "ui.comp.Inventory.forceUpdate", -1);
    if (reset < 0) return -1;
    int filter = copy(c, e, fn[T_FILTER], "ui.comp.Inventory.resetUIPos", reset);
    HlFun *f = filter < 0 ? NULL : hl_fun_decode(c, fn[T_SHOW]);
    WtFound m;
    if (!f || wt_match(c, f, shown, 6, &m, "the filter taken off")) return hl_fun_free(f), -1;
    for (int k = m.at[4] + 1; k < m.at[5]; k++) { // the slots are built there alone now
        HlOp *o = &f->ops[k];
        int leaves = o->op == ORet || o->op == OThrow || o->op == ORethrow;
        for (int t = 0; hl_is_jump(o->op) && t < (o->op == OSwitch ? o->a[1] : 1); t++)
            leaves |= *hl_jump_target(o, t) <= k || *hl_jump_target(o, t) > m.at[5];
        if (leaves) {
            wt_log("  showInventory: op %d may leave before the shown panel is built", k);
            return hl_fun_free(f), -1;
        }
    }
    f->ops[m.at[3]].a[1] = filter;
    int failed = hl_edit_replace(e, fn[T_SHOW], f);
    hl_fun_free(f);
    return failed;
}

const WtFix fix_inventory = {"inventory", "the inventory panel is built once when shown, not when hidden", targets, T_COUNT, apply};
