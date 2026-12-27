// A fix names its targets by VM function name; a missing one, or a changed one without a type, turns the fix off.
#pragma once
#include "hlcode.h"
#include <wchar.h>

// Targets and pattern lines leave out the fields they don't use, which are zero.
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"

typedef struct {
    const char *name;
    uint64_t shape; // 0: the fix relies only on the function's name and type, not its code
    // Given by a fix that finds its ops by pattern: the type must match, and another shape is only logged.
    const char *type;
} WtTarget;

typedef struct {
    const char *name;
    const char *summary;
    const WtTarget *targets;
    int ntargets;
    // fn[i] is targets[i]'s function index; nonzero (reason logged) rolls the edit back.
    int (*apply)(HlCode *c, HlEdit *e, const int *fn);
} WtFix;

extern const WtFix *const wt_fixes[];
extern const int wt_nfixes;
// Fixes that each patch the result so far in a pass of their own, as they change functions other fixes change.
extern const WtFix *const wt_late_fixes[];
extern const int wt_nlate_fixes;

// Steps a build may add around patching; this repository adds none.
typedef struct {
    const WtFix *const *fixes;
    int nfixes;
    const WtFix *const *late;
    int nlate;
    void (*boot)(void);
    void (*patched)(const unsigned char *code, size_t size);
    void (*panel)(void);
} WtExtend;
extern WtExtend wt_extend;

void wt_log(const char *format, ...);
extern void (*wt_log_sink)(const char *line);
extern int (*wt_native_ready)(const char *feature); // feature: e.g. "gc"

// wtfix.ini [const]: values the consts fix writes over data.cdb's constant sheet once the game loads it.
typedef struct {
    char name[64];
    double value;
} WtConst;
#define WT_MAX_CONSTS 64
extern WtConst wt_consts[WT_MAX_CONSTS];
extern int wt_nconsts;
int wt_read_consts(const wchar_t *ini_path);
// Allows an inline ; comment; the fallback when missing or not a number.
double wt_ini_number(const wchar_t *ini_path, const char *section, const char *key, double fallback);
// Unset, every number is its fallback.
extern double (*wt_number)(const char *section, const char *key, double fallback);

typedef int (*WtEnabled)(const char *fix);
// *out is malloc'd, or NULL when nothing changed or the result failed to read back.
int wt_patch(const unsigned char *in, size_t size, WtEnabled enabled, unsigned char **out, size_t *out_size);
// The wtfix folder in the game folder: wtfix.ini, logs\, dll\.
const wchar_t *wt_root(void);
// 1 for the game's OpenGL build, which wtfix refuses to start (DirectX 11 only).
int wt_boot_opengl(const unsigned char *boot, size_t size);

HlOp wt_op(int op, int n, ...);
int wt_expect(HlCode *c, const HlFun *f, int at, int op, const char *callee); // the op, and its callee if given

// An op, what it names (NULL: any), its registers (NULL: any; '_' any one, a letter the same one on every line).
typedef struct {
    int op;
    const char *name;
    const char *regs;
    int later; // 0: the very next op, which no jump lands on; 1: any op further on
} WtPat;
#define WT_PAT_LINES 32
typedef struct {
    int at[WT_PAT_LINES]; // each line's op
    int reg[26];          // each letter's register, -1 if unused
} WtFound;
#define WT_REG(found, letter) ((found).reg[(letter) - 'A'])
// The one place p fits, each letter holding one value on every path; 0, or -1 with the reason logged.
int wt_match(HlCode *c, const HlFun *f, const WtPat *p, int n, WtFound *found, const char *what);
// Whether every path into `to` comes through `from`, with nothing else writing reg on the way (-1: no register).
int wt_holds(const HlFun *f, int from, int to, int reg);
int wt_reads(const HlOp *op, int reg); // whether the op reads reg
// Whether every path from op `at` writes reg before it reads it.
int wt_unread(const HlFun *f, int at, int reg);
// Whether a jump from op `from` to op `to` leaves out no write that something from `to` on reads before writing it.
int wt_can_skip(HlCode *c, const HlFun *f, int from, int to);
// Whether ops from..to-1 call and store only what `known` lists (NULL last), and never throw or trap.
int wt_skips_only(HlCode *c, const HlFun *f, int from, int to, const char *const *known, const char *what);
// How many jumps land on op `at`, leaving out those of the n ops in `except`.
int wt_jumps_to(const HlFun *f, int at, const int *except, int n);
int wt_findex(HlCode *c, int function);
// OString yields raw characters, not a String: pass names as the global holding the literal.
int wt_string_global(HlCode *c, const char *s);
int wt_fun_type(HlCode *c, int nargs, int arg0, int arg1, int ret); // nargs <= 2
// Checks the printed type ("(battle.Unit)->bool"); logs a mismatch.
int wt_signature(HlCode *c, int function, const char *expected);
