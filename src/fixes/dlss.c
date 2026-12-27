// DLSS or FSR in place of the game's TAA: TAA, scene size, sampler LOD bias and AA toggle patches (natives in dlss.c).
#include "../dlss.h"
#include "../fix.h"
#include "../asm.h"
#include "../objlayout.h"
#include <stdio.h>
#include <string.h>

WtDlssLayout wt_dlss_layout;

static const WtTarget targets[] = {
    {"gfx.$GraphicsControl.setAntialiasing", 0x7e6bcac65a351ecbull, "()->void"},
    {"gfx.$GraphicsControl.initMode", 0xa52ef96751622a49ull, "(GameMode)->void"},
    {"hrt.prefab.rfx.TemporalFiltering.start", 0x37de4768c9282823ull, "(hrt.prefab.rfx.TemporalFiltering,h3d.scene.Renderer)->void"},
    {"hrt.prefab.rfx.TemporalFiltering.end", 0x185e10e96687dfb6ull, "(hrt.prefab.rfx.TemporalFiltering,h3d.scene.Renderer,h3d.impl.Step)->void"},
    {"h3d.scene.RenderContext.start", 0}, // it and the next 3: a call at their entry
    {"h3d.mat.Pass.addShader", 0},
    {"h3d.mat.Pass.addSelfShader", 0},
    {"h3d.mat.Pass.addShaderAtIndex", 0},
    {"h3d.mat.Pass.setColorMaski", 0x1011fbc7101b4137ull},
    {"hl.BaseType.check", 0},
    {"h3d.mat.Pass.setColorMask", 0xca79f81f253ed5f2ull}, // patched, relied on whole: it overwrites every target's mask
    {"h3d.scene.Renderer.process", 0xe76859aed6a4ca5cull, "(h3d.scene.Renderer,hl.types.ArrayObj)->void"},
    {"h3d.impl.DirectXDriver.uploadBuffers", 0x17b2ffc1121ba3d4ull, "(h3d.impl.DirectXDriver,h3d.shader.Buffers,h3d.impl.PipelineState,h3d.impl._DirectXDriver.ShaderContext,h3d.shader.ShaderBuffers,i32)->void"},
    {"h3d.scene.pbr.Renderer.setRenderResolution", 0x2491d6868ba8ac4dull, "(h3d.scene.pbr.Renderer,i32,i32)->void"}, // it and initGlobals: called
    {"h3d.impl.TextureCache.allocTarget", 0},
    {"h3d.scene.pbr.Renderer.initGlobals", 0x29192296bf7df26dull, "(h3d.scene.pbr.Renderer)->void"},
    {"h3d.mat.Texture.set_filter", 0},
    {"h3d.scene.Renderer.setTarget", 0},
    {"hrt.prefab.rfx.TemporalFiltering.begin", 0x803d8359ee043ecfull, "(hrt.prefab.rfx.TemporalFiltering,h3d.scene.Renderer,h3d.impl.Step)->void"}, // not patched: they set the jitter and matrix end hands DLSS
    {"hrt.prefab.rfx.TemporalFiltering.setJitterOffsets", 0xc5c6e690403c0060ull},
    {"hrt.prefab.rfx.FrustumJitter.update", 0xaa8313f02cd39523ull, "(hrt.prefab.rfx.FrustumJitter)->void"}, // not patched: its switch knows start's pattern name
};
enum {
    T_SETAA, T_INITMODE, T_TF_START, T_TF_END, T_CTX_START, T_ADD, T_ADD_SELF, T_ADD_AT, T_MASKI, T_CHECK, T_MASK,
    T_PROCESS, T_UPLOAD, T_SET_RES, T_ALLOC, T_GLOBALS, T_FILTER, T_SET_TARGET, T_TF_BEGIN, T_SET_JITTER,
    T_JITTER_UPDATE, T_COUNT
};

// These displace vertices but not their previous position, so their velocity is wrong: their passes stop writing
// target 5 and the native uses camera motion there. A 0 mask nibble means target 0's and setColorMaski can only add
// bits, so target 5 keeps alpha only (RG16F has none). Masking a static pass is harmless, so doubtful ones are in.
static const char *const displacing[] = {
    "hrt.shader.$Terrain",          "prefab.terrain.$BakedTerrain",
    "prefab.terrain.$TerrainBlend", "prefab.$TerrainPathShader",
    "prefab.$GrassWindShader",      "prefab.$GrassCharacterMovementShader",
    "shaders.$CampGrass",           "prefab.$TreeWindShader",
    "prefab.$PreciseWindShader",    "prefab.$WindPolygonShader",
    "hrt.shader.$MeshWave",         "shaders.$GravityRope",
    "prefab.$FurShader",            "prefab.$FurStep",
    "shaders.$MonsterDeformShader", "shaders.$VertexDisplacement",
    "prefab.$OceanShader",          "prefab.$OceanDepthShader",
    "shaders.$GerstnerWave",        "shaders.$OceanTrail",
    "prefab.$BattleSnowShader",     "prefab.$LookAtVertexShader",
    "hrt.prefab.l3d.$BillboardShader",
    "hrt.shader.$BaseEmitter",      "h3d.shader.$GpuParticle",
    "hrt.prefab.fx.gpuemitter.$ParticleShader", "prefab.$MeteoParticle",
    "hrt.shader.$BaseTrails",
};
#define NDISPLACING (int)(sizeof displacing / sizeof displacing[0])
#define VELOCITY_TARGET 5

static int class_global(HlCode *c, const char *name, int *type) {
    *type = hl_find_type(c, HOBJ, name);
    for (int g = 0; *type >= 0 && g < c->nglobals; g++)
        if (c->globals[g] == *type) return g;
    return -1;
}

// (pass, s) -> s, called first by addShader and siblings; dlss_seen/learn cache the verdict (1 displacing, 2 not).
static int mask_helper(HlCode *c, HlEdit *e, int type, int check, int mask, int f_seen, int f_learn) {
    int tpass = c->types[type].args[0], tshader = c->types[type].args[1];
    int tbool = hl_find_type(c, HBOOL, NULL), tdyn = hl_find_type(c, HDYN, NULL), ti32 = hl_find_type(c, HI32, NULL);
    int tvoid = hl_find_type(c, HVOID, NULL);
    enum { RPASS, RSHADER, RHIT, RDYN, RFALSE, RTARGET, RVOID, RTRUE, RVERDICT, RCONST, RCLASS };
    int regs[RCLASS + NDISPLACING] = {tpass, tshader, tbool, tdyn, tbool, ti32, tvoid, tbool, ti32, ti32};
    int globals[NDISPLACING];
    for (int k = 0; k < NDISPLACING; k++) {
        globals[k] = class_global(c, displacing[k], &regs[RCLASS + k]);
        if (globals[k] < 0) {
            wt_log("  no class %s", displacing[k]);
            return -1;
        }
    }
    int yes = hl_edit_int(e, 1), no = hl_edit_int(e, 2);
    enum { L_RET, L_MASK, L_YES };
    Asm a;
    asm_begin(&a, 24 + 3 * NDISPLACING);
    jump(&a, wt_op(OJNull, 2, RSHADER, 0), L_RET);
    op(&a, wt_op(OMov, 2, RDYN, RSHADER));
    op(&a, wt_op(OCall1, 3, RVERDICT, f_seen, RDYN));
    op(&a, wt_op(OInt, 2, RCONST, yes));
    jump(&a, wt_op(OJEq, 3, RVERDICT, RCONST, 0), L_MASK);
    op(&a, wt_op(OInt, 2, RCONST, no));
    jump(&a, wt_op(OJEq, 3, RVERDICT, RCONST, 0), L_RET);
    for (int k = 0; k < NDISPLACING; k++) {
        op(&a, wt_op(OGetGlobal, 2, RCLASS + k, globals[k]));
        op(&a, wt_op(OCall2, 4, RHIT, check, RCLASS + k, RDYN));
        jump(&a, wt_op(OJTrue, 2, RHIT, 0), L_YES);
    }
    op(&a, wt_op(OInt, 2, RCONST, no));
    op(&a, wt_op(OCall2, 4, RHIT, f_learn, RDYN, RCONST));
    jump(&a, wt_op(OJAlways, 1, 0), L_RET);
    mark(&a, L_YES);
    op(&a, wt_op(OInt, 2, RCONST, yes));
    op(&a, wt_op(OCall2, 4, RHIT, f_learn, RDYN, RCONST));
    mark(&a, L_MASK);
    op(&a, wt_op(OBool, 2, RFALSE, 0));
    op(&a, wt_op(OBool, 2, RTRUE, 1));
    op(&a, wt_op(OInt, 2, RTARGET, hl_edit_int(e, VELOCITY_TARGET)));
    op(&a, wt_op(OCallN, 9, RVOID, mask, 6, RPASS, RFALSE, RFALSE, RFALSE, RTRUE, RTARGET));
    mark(&a, L_RET);
    op(&a, wt_op(ORet, 1, RSHADER));
    resolve(&a);
    HlFun *f = hl_fun_new(type, RCLASS + NDISPLACING, regs, a.ops, a.n, 0, 0);
    free(a.ops);
    int findex = f ? hl_edit_add(e, f) : -1;
    hl_fun_free(f);
    return findex;
}

// setColorMask: "this.colorMask = r5" (op 19) keeps target 5's alpha bit from before.
static int keep_mask(HlCode *c, HlEdit *e, int function) {
    HlFun *f = hl_fun_decode(c, function);
    if (!f || f->nops != 21 || f->ops[19].op != OSetThis || f->ops[19].a[1] != 5) {
        wt_log("  Pass.setColorMask: op 19 is not \"this.colorMask = r5\"");
        hl_fun_free(f);
        return -1;
    }
    int ti32 = hl_find_type(c, HI32, NULL), rold = f->nregs, rbit = f->nregs + 1;
    f->regs[f->nregs++] = ti32;
    f->regs[f->nregs++] = ti32;
    HlOp keep[] = {
        wt_op(OGetThis, 2, rold, f->ops[19].a[0]),
        wt_op(OInt, 2, rbit, hl_edit_int(e, 8 << (4 * VELOCITY_TARGET))),
        wt_op(OAnd, 3, rold, rold, rbit),
        wt_op(OOr, 3, 5, 5, rold),
    };
    hl_fun_insert(f, 19, keep, 4);
    int r = hl_edit_replace(e, function, f);
    hl_fun_free(f);
    return r;
}

static int masked(HlCode *c, HlEdit *e, int function, int helper) {
    HlFun *f = hl_fun_decode(c, function);
    if (!f) return -1;
    HlOp call = wt_op(OCall2, 4, 1, helper, 0, 1);
    hl_fun_insert(f, 0, &call, 1);
    int r = hl_edit_replace(e, function, f);
    hl_fun_free(f);
    return r;
}

int wt_dlss_layout_build(HlCode *c) {
    static const char *const names[16] = {"_11", "_12", "_13", "_14", "_21", "_22", "_23", "_24",
                                          "_31", "_32", "_33", "_34", "_41", "_42", "_43", "_44"};
    int t = hl_find_type(c, HOBJ, "h3d.MatrixImpl"), tf64 = hl_find_type(c, HF64, NULL);
    for (int i = 0; i < 16; i++) {
        int fid = t >= 0 ? hl_type_field(c, t, names[i]) : -1;
        int at = fid >= 0 && hl_field_type(c, t, fid) == tf64 ? wt_field_offset(c, t, fid) : -1;
        if (at < 0) return -1;
        wt_dlss_layout.matrix[i] = at;
    }
    return 0;
}

static int add_reg(HlFun *f, int type) {
    f->regs[f->nregs] = type;
    return f->nregs++;
}

static int field_of(HlCode *c, int type, const char *name, int *ftype) {
    int fid = type >= 0 ? hl_type_field(c, type, name) : -1;
    *ftype = fid >= 0 ? hl_field_type(c, type, fid) : -1;
    if (fid < 0) wt_log("  %s has no field %s", type >= 0 ? hl_type_name(c, type) : "?", name);
    return fid;
}

typedef struct {
    int f_on, f_set, f_num, f_taa, f_changed, f_taa_effect, f_sharpen_effect, f_bloom_effect;
    int f_frame, f_render_size, f_bias_key, f_upscaled, f_upscale;
    int g_bias;
    int set_res, alloc, globals, filter, set_target, check;
    int t_alloc, t_set_target;
} Natives;

// Each toggle of setAntialiasing and initMode (`call` its op, `toggle` its name) takes its bool through a native.
static int effects(HlCode *c, HlEdit *e, int function, const Natives *n, int call, const char *toggle) {
    HlFun *f = hl_fun_decode(c, function);
    if (!f) return -1;
    static const char *const classes[3] = {"hrt.prefab.rfx.TemporalBloom", "hrt.prefab.rfx.TemporalFiltering",
                                           "hrt.prefab.rfx.Sharpen"};
    const int natives[3] = {n->f_bloom_effect, n->f_taa_effect, n->f_sharpen_effect}, tbool = hl_find_type(c, HBOOL, NULL);
    for (int k = 0; k < 3; k++) {
        const WtPat p[] = {{OGetGlobal, classes[k], "E"}, {call, toggle, call == OCall2 ? "_EO" : "__EO", 1}};
        char what[256];
        snprintf(what, sizeof what, "%s: the %s toggle", toggle, classes[k]);
        WtFound m;
        int failed = wt_match(c, f, p, 2, &m, what);
        if (!failed && f->regs[WT_REG(m, 'O')] != tbool) failed = 1, wt_log("  %s: not of a bool", what);
        if (failed) {
            hl_fun_free(f);
            return -1;
        }
        // The option's "on" branch jumps to the toggle: the native must be on both paths.
        int on = f->nregs;
        f->regs[f->nregs++] = tbool;
        HlOp swap = wt_op(OCall1, 3, on, natives[k], WT_REG(m, 'O'));
        if (hl_fun_insert_entry(f, m.at[1], &swap, 1)) {
            wt_log("  %s: a loop jumps back to it", what);
            hl_fun_free(f);
            return -1;
        }
        f->ops[m.at[1] + 1].a[call == OCall2 ? 3 : 4] = on;
    }
    int r = hl_edit_replace(e, function, f);
    hl_fun_free(f);
    return r;
}

// TemporalFiltering.start: line 2 stores the velocity switch, line 6 the pattern, line 7 on updates the jitter.
static const WtPat velocity_jitter[] = {
    {OGetThis, "velocity", "V"},
    {OSetField, "computeVelocity", "_V"},
    {OGetThis, "frustumJitter", "J"},
    {ONullCheck, NULL, "J"},
    {OGetThis, "jitterPattern", "P"},
    {OSetField, "curPattern", "JP"},
    {OGetThis, "frustumJitter", "K"},
    {ONullCheck, NULL, "K"},
    {OCall1, "hrt.prefab.rfx.FrustumJitter.update", "_K"},
};

// The game has the pattern's name as raw characters only; nothing else writes patternScale (1.0), so off restores it.
static int start(HlCode *c, HlEdit *e, int function, const Natives *n) {
    static const char pattern[] = "Halton_2_3_x256";
    HlFun *f = hl_fun_decode(c, function);
    WtFound m;
    if (!f || wt_match(c, f, velocity_jitter, 9, &m, "TemporalFiltering.start: the velocity switch and jitter")) {
        hl_fun_free(f);
        return -1;
    }
    int rv = WT_REG(m, 'V'), rjitter = WT_REG(m, 'J'), rpattern = WT_REG(m, 'P');
    int velocity = m.at[1], set_pattern = m.at[5], update = m.at[6];
    int alloc = hl_find_function(c, "$String.__alloc__"), tf64 = hl_find_type(c, HF64, NULL), tscale = -1;
    int tbool = hl_find_type(c, HBOOL, NULL), f_scale = field_of(c, f->regs[rjitter], "patternScale", &tscale);
    if (alloc < 0 || !wt_signature(c, alloc, "(bytes,i32)->String") || f_scale < 0 || tscale != tf64 ||
        f->regs[rv] != tbool || f->regs[rpattern] != hl_find_type(c, HOBJ, "String")) {
        wt_log("  TemporalFiltering.start: no String allocation, or the velocity, pattern or patternScale have other "
               "types");
        hl_fun_free(f);
        return -1;
    }
    int ti32 = hl_find_type(c, HI32, NULL), tbytes = hl_find_type(c, HBYTES, NULL);
    int ron = add_reg(f, tbool), rscale = add_reg(f, tf64), rbytes = add_reg(f, tbytes), rlen = add_reg(f, ti32);
    int rvelocity = add_reg(f, tbool), rname = add_reg(f, f->regs[rpattern]);
    f->ops[velocity].a[2] = rvelocity;
    f->ops[set_pattern].a[2] = rname;
    int g_pattern = hl_edit_global(e, f->regs[rpattern]);
    // Inserted last part first: a target written as `update` or `set_pattern` names the op now there.
    HlOp set_scale = wt_op(OSetField, 3, rjitter, f_scale, rscale);
    hl_fun_insert(f, update, &set_scale, 1);
    // ron is set by the first part (at the velocity's store), which runs before these.
    HlOp scale[] = {
        wt_op(OFloat, 2, rscale, hl_edit_float(e, 1.0)),
        wt_op(OJFalse, 2, ron, update),
        wt_op(OFloat, 2, rscale, hl_edit_float(e, 2.0)),
    };
    hl_fun_insert(f, update, scale, 3);
    HlOp halton[] = {
        wt_op(OMov, 2, rname, rpattern),
        wt_op(OJFalse, 2, ron, set_pattern),
        wt_op(OGetGlobal, 2, rname, g_pattern),
        wt_op(OJNotNull, 2, rname, set_pattern),
        wt_op(OString, 2, rbytes, hl_edit_string(e, pattern)),
        wt_op(OInt, 2, rlen, hl_edit_int(e, (int)strlen(pattern))),
        wt_op(OCall2, 4, rname, wt_findex(c, alloc), rbytes, rlen),
        wt_op(OSetGlobal, 2, g_pattern, rname),
    };
    hl_fun_insert(f, set_pattern, halton, sizeof halton / sizeof halton[0]);
    HlOp on[] = {
        wt_op(OMov, 2, rvelocity, rv),
        wt_op(OCall0, 2, ron, n->f_on),
        wt_op(OJFalse, 2, ron, velocity),
        wt_op(OBool, 2, rvelocity, 1),
    };
    hl_fun_insert(f, velocity, on, 4);
    int r = hl_edit_replace(e, function, f);
    hl_fun_free(f);
    return r;
}

static int pass_texture(HlOp *ops, int n, int rtex, int slot_int, const int *r, int f_t, int f_res, int f_set, int fail) {
    ops[n++] = wt_op(OJNull, 2, rtex, fail);
    ops[n++] = wt_op(OField, 3, r[0], rtex, f_t);
    ops[n++] = wt_op(OJNull, 2, r[0], fail);
    ops[n++] = wt_op(OField, 3, r[1], r[0], f_res);
    ops[n++] = wt_op(OJNull, 2, r[1], fail);
    ops[n++] = wt_op(OToDyn, 2, r[2], r[1]);
    ops[n++] = wt_op(OInt, 2, r[3], slot_int);
    ops[n++] = wt_op(OCall2, 4, r[4], f_set, r[3], r[2]);
    return n;
}

typedef struct {
    int f_t, f_res, f_textures, f_depth, f_velocity, f_hdr, f_ldr, f_depthbuf, f_format, f_filter;
    int f_inv, f_prev, f_cam, f_cv, f_jx, f_jy, f_fov, f_near, f_far, f_engine, f_width, f_height, f_cache, f_tonemap,
        f_shader, f_hdrtex, f_pass, f_pass_shader;
    int tvirt, tres, ttextures, tmat, tcam, tengine, tcache, tfx, tscreen, ttonemap, tfmt, tfilter, tref, tflags;
    int tstring, tstep, tlayers, tpass, tpass_screen, tshader, tpbr;
} EndLayout;

static int end_layout(HlCode *c, const HlFun *f, const Natives *n, int ttex, int tctx, int tstep, EndLayout *l) {
    int tx, tf64, tbool, tmat2, ti32;
    const HlType *at = &c->types[n->t_alloc];
    if (at->nargs != 8) return -1;
    l->tshader = hl_find_type(c, HOBJ, "hrt.prefab.rfx.TemporalFilteringShader");
    l->tpbr = hl_find_type(c, HOBJ, "h3d.scene.pbr.Renderer");
    l->tstep = tstep;
    l->f_t = field_of(c, ttex, "t", &l->tvirt), l->f_res = l->f_t >= 0 ? field_of(c, l->tvirt, "res", &l->tres) : -1;
    l->f_depthbuf = field_of(c, ttex, "depthBuffer", &tx), l->f_format = field_of(c, ttex, "format", &l->tfmt);
    l->f_filter = field_of(c, ttex, "filter", &l->tfilter);
    l->f_textures = field_of(c, l->tpbr, "textures", &l->ttextures);
    l->f_depth = l->f_textures >= 0 ? field_of(c, l->ttextures, "depth", &tx) : -1;
    l->f_velocity = l->f_textures >= 0 ? field_of(c, l->ttextures, "velocity", &tx) : -1;
    l->f_hdr = l->f_textures >= 0 ? field_of(c, l->ttextures, "hdr", &tx) : -1;
    l->f_ldr = l->f_textures >= 0 ? field_of(c, l->ttextures, "ldr", &tx) : -1;
    l->f_tonemap = field_of(c, l->tpbr, "tonemap", &l->tfx);
    l->f_shader = l->f_tonemap >= 0 ? field_of(c, l->tfx, "shader", &l->tscreen) : -1;
    l->ttonemap = hl_find_type(c, HOBJ, "h3d.shader.pbr.ToneMapping");
    l->f_hdrtex = field_of(c, l->ttonemap, "hdrTexture__", &tx);
    l->f_pass = field_of(c, f->regs[0], "pass", &l->tpass);
    l->f_pass_shader = l->f_pass >= 0 ? field_of(c, l->tpass, "shader", &l->tpass_screen) : -1;
    l->f_inv = field_of(c, l->tshader, "cameraInverseViewProj__", &l->tmat);
    l->f_prev = field_of(c, l->tshader, "prevCamMat__", &tmat2);
    l->f_cam = field_of(c, tctx, "camera", &l->tcam), l->f_cv = field_of(c, tctx, "computeVelocity", &tbool);
    l->f_engine = field_of(c, tctx, "engine", &l->tengine), l->f_cache = field_of(c, tctx, "textures", &l->tcache);
    l->f_width = l->f_engine >= 0 ? field_of(c, l->tengine, "width", &ti32) : -1;
    l->f_height = l->f_engine >= 0 ? field_of(c, l->tengine, "height", &tx) : -1;
    l->f_jx = l->f_cam >= 0 ? field_of(c, l->tcam, "jitterOffsetX", &tf64) : -1;
    l->f_jy = l->f_cam >= 0 ? field_of(c, l->tcam, "jitterOffsetY", &tx) : -1;
    int tfov, tnear, tfar;
    l->f_fov = l->f_cam >= 0 ? field_of(c, l->tcam, "fovY", &tfov) : -1;
    l->f_near = l->f_cam >= 0 ? field_of(c, l->tcam, "zNear", &tnear) : -1;
    l->f_far = l->f_cam >= 0 ? field_of(c, l->tcam, "zFar", &tfar) : -1;
    l->tref = at->args[4], l->tflags = at->args[6], l->tstring = at->args[1], l->tlayers = at->args[7];
    int fields[] = {l->f_t,     l->f_res,  l->f_depthbuf, l->f_format, l->f_filter, l->f_textures, l->f_depth,
                    l->f_velocity, l->f_hdr, l->f_ldr,   l->f_tonemap, l->f_shader, l->f_hdrtex,   l->f_pass,
                    l->f_pass_shader, l->f_inv, l->f_prev, l->f_cam, l->f_cv,  l->f_engine,   l->f_cache,
                    l->f_width, l->f_height, l->f_jx,    l->f_jy,     l->f_fov,    l->f_near,     l->f_far};
    for (unsigned i = 0; i < sizeof fields / sizeof fields[0]; i++)
        if (fields[i] < 0) return -1;
    return c->types[l->tres].kind == HABSTRACT && l->tmat == tmat2 && tf64 == hl_find_type(c, HF64, NULL) &&
                   tfov == tf64 && tnear == tf64 && tfar == tf64 && tbool == hl_find_type(c, HBOOL, NULL) &&
                   ti32 == hl_find_type(c, HI32, NULL) && at->args[0] == l->tcache && at->args[2] == ti32 &&
                   at->args[3] == ti32 && at->args[5] == l->tfmt && c->types[l->tlayers].kind == HREF && at->ret == ttex
               ? 0
               : -1;
}

// TemporalFiltering.end's test for the pre-tonemap TAA: "step == B && renderMode == "BeforeTonemapping"".
static const WtPat before_tonemap[] = {
    {OGetGlobal, NULL, "B"},
    {OJNotEq, NULL, "SB"},
    {OGetThis, "renderMode", "M"},
    {OGetGlobal, "\"BeforeTonemapping\"", "N"},
    {OJNotEq, NULL, "MN"},
};

// Its TAA: history test, blend, next history marked filled (256), previous matrix, jitter reset.
static const WtPat taa[] = {
    {OField, "ctx", "CR"},
    {OCall1, "h3d.Engine.getCurrentTarget", "T_", 1},
    {ONullCheck, NULL, "H", 1},
    {OField, "flags", "_H"},
    {OInt, "256", "_"},
    {OAnd, NULL, "___"},
    {OCallN, "hrt.prefab.rfx.TemporalFiltering.resolve", "__RTH__", 1},
    {OGetGlobal, NULL, "D"},
    {OCall3, "h3d.scene.Renderer.setTarget", "_RTD"},
    {ONullCheck, NULL, "X", 1},
    {OField, "flags", "FX"},
    {OInt, "256", "G"},
    {OOr, NULL, "OFG"},
    {OSetField, "flags", "XO"},
    {OField, "prevCamMat__", "P_", 1},
    {ONullCheck, NULL, "P"},
    {OGetThis, "curMatNoJitter", "Q"},
    {OCall2, "h3d.MatrixImpl.load", "_PQ"},
    {OField, "camera", "JC", 1},
    {ONullCheck, NULL, "J"},
    {OFloat, "0", "Z"},
    {OSetField, "jitterOffsetX", "JZ"},
    {OField, "camera", "KC"},
    {ONullCheck, NULL, "K"},
    {OFloat, "0", "Y"},
    {OSetField, "jitterOffsetY", "KY"},
    {OCall1, "h3d.impl.Driver.endEvent", "__", 1},
};
enum { TAA_HISTORY = 2, TAA_BIND = 7, TAA_MARK = 9, TAA_FLAGS = 10, TAA_FILLED = 13, TAA_END_EVENT = 26, TAA_LINES };

static int never_written(const HlFun *f, int r) {
    for (int k = 0; k < f->nops; k++)
        if (hl_op_writes(&f->ops[k]) == r) return 0;
    return 1;
}

// No jump, return or throw from op `from` up to `to`: they all run, in order.
static int straight(const HlFun *f, int from, int to) {
    for (int k = from; k < to; k++)
        if (hl_is_jump(f->ops[k].op) || f->ops[k].op == ORet || f->ops[k].op == OThrow || f->ops[k].op == ORethrow) return 0;
    return 1;
}

static int always_runs(const HlFun *f, int at) {
    for (int k = 0; k < f->nops; k++)
        if (f->ops[k].op == ORet && !wt_holds(f, at, k, -1)) return 0;
    return 1;
}

static int stores(HlCode *c, const HlFun *f, const char *field) {
    int count = 0;
    char name[512];
    for (int k = 0; k < f->nops; k++)
        count += f->ops[k].op == OSetField && !strcmp(hl_op_name(c, f->regs, &f->ops[k], name, sizeof name), field);
    return count;
}

// setRenderResolution(W, H): the engine's own depth at the engine's size, else one of the size given.
static const WtPat scene_size[] = {
    {OGetThis, "ctx", "C"},
    {ONullCheck, NULL, "C"},
    {OCall3, "h3d.scene.RenderContext.setRenderResolution", "_CWH"},
    {OField, "engine", "E_", 1},
    {ONullCheck, NULL, "E"},
    {OField, "width", "XE"},
    {OJNotEq, NULL, "WX"},
    {OField, "engine", "F_", 1},
    {ONullCheck, NULL, "F"},
    {OField, "height", "YF"},
    {OJNotEq, NULL, "HY"},
    {OField, "textures", "T_", 1},
    {ONullCheck, NULL, "T"},
    {OCall0, "h3d.mat.$Texture.getDefaultDepth", "D"},
    {OSetField, "defaultDepthBuffer", "TD"},
    {OJAlways},
    {OCall0, "h3d.mat.$Texture.getDefaultDepth", "O", 1},
    {ONullCheck, NULL, "O"},
    {OField, "format", "PO"},
    {OField, "renderResolutionWidth", "U_", 1},
    {OToSFloat, NULL, "AU"},
    {OFloat, "1", "B"},
    {OMul, NULL, "MAB"},
    {OCall1, "std@math_round", "IM"},
    {OField, "renderResolutionHeight", "V_", 1},
    {OToSFloat, NULL, "GV"},
    {OFloat, "1", "K"},
    {OMul, NULL, "LGK"},
    {OCall1, "std@math_round", "JL"},
    {OCallN, "h3d.impl.TextureCache.allocTarget", "N__IJ_P__", 1},
    {OSetField, "defaultDepthBuffer", "_N", 1},
};
enum { SIZE_SET = 2, SIZE_WIDTH = 6, SIZE_HEIGHT = 10, SIZE_FULL = 15, SIZE_SMALL = 30, SIZE_LINES };

static int sizes_scene(HlCode *c, const HlFun *f) {
    WtFound m;
    if (wt_match(c, f, scene_size, SIZE_LINES, &m, "setRenderResolution's size and depth")) return 0;
    int other = f->ops[m.at[SIZE_WIDTH]].a[2];
    if (WT_REG(m, 'W') != 1 || WT_REG(m, 'H') != 2 || !never_written(f, 1) || !never_written(f, 2) ||
        !always_runs(f, m.at[SIZE_SET]) || f->ops[m.at[SIZE_HEIGHT]].a[2] != other || other != m.at[SIZE_FULL] + 1 ||
        !straight(f, m.at[SIZE_SET], m.at[SIZE_WIDTH]) ||
        !straight(f, m.at[SIZE_WIDTH] + 1, m.at[SIZE_HEIGHT]) || !straight(f, m.at[SIZE_HEIGHT] + 1, m.at[SIZE_FULL]) ||
        !straight(f, other, m.at[SIZE_SMALL]) || stores(c, f, "defaultDepthBuffer") != 2) {
        wt_log("  setRenderResolution does not always leave a scene at the size it is given, with a depth of that size");
        return 0;
    }
    return 1;
}

// initGlobals gives the shaders the frame's textures: end calls it again once they are the upscaled ones.
#define TEXTURE_GLOBAL(name, field) { \
    {OField, "globals", "G_"}, {ONullCheck, NULL, "G"}, {OGetGlobal, "\"" name "\"", "N"}, {OGetThis, "textures", "X"}, \
    {ONullCheck, NULL, "X"}, {OField, field, "TX"}, {OCall3, "hxsl.Globals.set", "_GNT"}}
static const WtPat hdr_global[] = TEXTURE_GLOBAL("hdrMap", "hdr"), ldr_global[] = TEXTURE_GLOBAL("ldrMap", "ldr");
static const WtPat depth_global[] = {
    {OCall1, "h3d.scene.pbr.Renderer.getPbrDepth", "T_"},
    {OSetField, "texture", "VT"},
    {OGetGlobal, "\"depthMap\"", "N", 1},
    {OCall3, "hxsl.Globals.set", "__NV"},
};

static int sets_globals(HlCode *c, const HlFun *f) {
    WtFound hdr, ldr, depth;
    if (wt_match(c, f, hdr_global, 7, &hdr, "initGlobals' hdrMap") || wt_match(c, f, ldr_global, 7, &ldr, "initGlobals' ldrMap") ||
        wt_match(c, f, depth_global, 4, &depth, "initGlobals' depthMap"))
        return 0;
    if (!always_runs(f, hdr.at[6]) || !always_runs(f, ldr.at[6]) || !always_runs(f, depth.at[3])) {
        wt_log("  initGlobals does not always set hdrMap, ldrMap and depthMap");
        return 0;
    }
    // A second run in the frame must find nothing the first one kept.
    for (int k = 0; k < f->nops; k++) {
        int op = f->ops[k].op;
        char name[512];
        hl_op_name(c, f->regs, &f->ops[k], name, sizeof name);
        if (op == OSetThis || op == OSetGlobal || (op == OSetField && strcmp(name, "texture") && strcmp(name, "channel"))) {
            wt_log("  initGlobals, run twice in a frame, stores %s at op %d", name, k);
            return 0;
        }
    }
    return 1;
}

// TemporalFiltering.begin: the matrices and jitter that the upscaler and the velocity buffer rely on.
static const WtPat jitter_set[] = {
    {OGetThis, "pass", "P"},
    {OField, "shader", "SP", 1},
    {OUnsafeCast, "hrt.prefab.rfx.TemporalFilteringShader", "WS"},
    {OCall2, "hrt.prefab.rfx.TemporalFiltering.setJitterOffsets", "__C", 1},
    {OField, "cameraJitterOffsets_id", "IC", 1},
    {OCall2, "haxe.ds.IntMap.get", "D_I"},
    {OSafeCast, "h3d.Vector4Impl", "JD"},
    {OGetThis, "curMatNoJitter", "Q", 1},
    {ONullCheck, NULL, "Q"},
    {OField, "camera", "KC"},
    {ONullCheck, NULL, "K"},
    {OField, "m", "MK"},
    {OCall2, "h3d.MatrixImpl.load", "_QM"},
    {OField, "camera", "LC"},
    {ONullCheck, NULL, "L"},
    {ONullCheck, NULL, "J"},
    {OField, "x", "XJ"},
    {OSetField, "jitterOffsetX", "LX"},
    {OField, "camera", "NC"},
    {ONullCheck, NULL, "N"},
    {OField, "y", "YJ"},
    {OSetField, "jitterOffsetY", "NY"},
    {OField, "camera", "UC"},
    {ONullCheck, NULL, "U"},
    {OCall1, "h3d.Camera.update", "_U"},
    {OField, "cameraInverseViewProj__", "VW", 1},
    {ONullCheck, NULL, "V"},
    {OGetThis, "curMatNoJitter", "T"},
    {OCall2, "h3d.MatrixImpl.initInverse", "_VT"},
};
static const WtPat last_matrix[] = {
    {OField, "cameraPreviousViewProj_id", "I_"},
    {OCall2, "haxe.ds.IntMap.get", "D_I"},
    {OSafeCast, "h3d.MatrixImpl", "MD"},
    {ONullCheck, NULL, "M"},
    {OGetThis, "prevMatJittered", "P"},
    {OCall2, "h3d.MatrixImpl.load", "_MP"},
};
enum { JITTER_LINES = sizeof jitter_set / sizeof jitter_set[0] };

static int sets_jitter(HlCode *c, const HlFun *f) {
    WtFound m, last;
    if (wt_match(c, f, jitter_set, JITTER_LINES, &m, "TemporalFiltering.begin's jitter and matrix") ||
        wt_match(c, f, last_matrix, 6, &last, "TemporalFiltering.begin's last matrix"))
        return 0;
    if (last.at[0] < m.at[JITTER_LINES - 1] || !straight(f, m.at[0], last.at[5]) || stores(c, f, "jitterOffsetX") != 1 ||
        stores(c, f, "jitterOffsetY") != 1) {
        wt_log("  TemporalFiltering.begin may skip part of the jitter and matrices, or set the jitter again");
        return 0;
    }
    return 1;
}

// FrustumJitter.update: start's pattern name gives its points A, scaled by patternScale.
static const WtPat halton_points[] = {
    {OGetThis, "curPattern", "P"},
    {OJNull, NULL, "P", 1},
    {OField, "length", "NP"},
    {OInt, "15", "E"},
    {OJNotEq, NULL, "NE"},
    {OField, "bytes", "BP"},
    {OString, "Halton_2_3_x256", "H"},
    {OCall3, "std@string_compare", "RBHN"},
    {OInt, "0", "Z"},
    {OJEq, NULL, "RZ"},
    {OGetThis, "points_Halton_2_3_x256", "A", 1},
    {OJNotNull, NULL, "G", 1},
    {OGetThis, "curSample", "C", 1},
    {OGetThis, "patternScale", "S"},
    {OField, "bytes", "DG", 1},
    {OGetMem, NULL, "_D_", 1},
    {OMul, NULL, "YS_", 1},
    {OGetThis, "patternScale", "T", 1},
    {OField, "bytes", "FG", 1},
    {OGetMem, NULL, "_F_", 1},
    {OMul, NULL, "XT_", 1},
    {OSetField, "x", "CX", 1},
    {OSetField, "y", "CY", 1},
};
static const WtPat sample_kept[] = {
    {OGetThis, "prevSample", "P"},
    {OGetThis, "curSample", "C"},
    {ONullCheck, NULL, "P"},
    {ONullCheck, NULL, "C"},
    {OField, "x", "XC"},
    {OSetField, "x", "PX"},
    {OField, "y", "YC"},
    {OSetField, "y", "PY"},
};
enum { POINTS_NAMED = 9, POINTS_TAKEN, POINTS_USED, POINTS_LINES = sizeof halton_points / sizeof halton_points[0] };

static int knows_halton(HlCode *c, const HlFun *f) {
    WtFound m, kept;
    if (wt_match(c, f, halton_points, POINTS_LINES, &m, "FrustumJitter.update's Halton pattern") ||
        wt_match(c, f, sample_kept, 8, &kept, "FrustumJitter.update's last sample"))
        return 0;
    int taken = m.at[POINTS_TAKEN], used = m.at[POINTS_USED];
    const HlOp *next = &f->ops[taken + 1];
    if (f->ops[m.at[POINTS_NAMED]].a[2] != taken || WT_REG(m, 'A') != WT_REG(m, 'G') ||
        (taken + 1 != used && (next->op != OJAlways || next->a[0] != used))) {
        wt_log("  FrustumJitter.update does not take its Halton points for the pattern of that name");
        return 0;
    }
    if (!wt_holds(f, kept.at[7], used, -1)) {
        wt_log("  FrustumJitter.update does not always keep the last sample before the next");
        return 0;
    }
    return 1;
}

static int relied_on(HlCode *c, const int *fn) {
    static const struct {
        int target;
        int (*right)(HlCode *c, const HlFun *f);
    } checks[] = {{T_SET_RES, sizes_scene}, {T_GLOBALS, sets_globals}, {T_TF_BEGIN, sets_jitter}, {T_JITTER_UPDATE, knows_halton}};
    for (unsigned i = 0; i < sizeof checks / sizeof checks[0]; i++) {
        HlFun *f = hl_fun_decode(c, fn[checks[i].target]);
        int right = f && checks[i].right(c, f);
        hl_fun_free(f);
        if (!right) return 0;
    }
    return 1;
}

static int end(HlCode *c, HlEdit *e, int function, const Natives *n) {
    HlFun *f = hl_fun_decode(c, function);
    WtFound test, body;
    if (!f || wt_match(c, f, before_tonemap, 5, &test, "TemporalFiltering.end: the pre-tonemap test") ||
        wt_match(c, f, taa, TAA_LINES, &body, "TemporalFiltering.end: the TAA")) {
        hl_fun_free(f);
        return -1;
    }
    int renderer = WT_REG(body, 'R'), step = WT_REG(test, 'S'), ctx = WT_REG(body, 'C'), frame = WT_REG(body, 'T');
    int next = WT_REG(body, 'X'), binding = WT_REG(body, 'D'), flags = f->ops[body.at[TAA_FLAGS]].a[2];
    int history = body.at[TAA_HISTORY], done = body.at[TAA_FILLED] + 1, ret = body.at[TAA_END_EVENT] + 1;
    // What the patch reads must still hold there, and what its jump leaves out must not be read after.
    const int skips[2] = {test.at[1], test.at[4]};
    int ok = f->ops[ret].op == ORet && never_written(f, renderer) && never_written(f, step) &&
             !wt_jumps_to(f, ret, skips, 2) && !wt_jumps_to(f, history, NULL, 0) && wt_can_skip(c, f, history, done) &&
             wt_holds(f, body.at[0], ret, ctx) && wt_holds(f, history, body.at[TAA_MARK], next) &&
             f->regs[renderer] == c->types[n->t_set_target].args[0] &&
             f->regs[binding] == c->types[n->t_set_target].args[2] &&
             !strcmp(hl_type_name(c, f->regs[frame]), "h3d.mat.Texture") && f->regs[next] == f->regs[frame] &&
             !strcmp(hl_type_name(c, f->regs[ctx]), "h3d.scene.RenderContext");
    EndLayout l;
    int tclass = -1, g_pbr = ok ? class_global(c, "h3d.scene.pbr.$Renderer", &tclass) : -1;
    if (!ok || g_pbr < 0 || end_layout(c, f, n, f->regs[frame], f->regs[ctx], f->regs[WT_REG(test, 'B')], &l)) {
        wt_log("  TemporalFiltering.end: not the return after endEvent, its registers change on the way, or the "
               "textures, shader and camera fields are not as expected");
        hl_fun_free(f);
        return -1;
    }
    int g_before = f->ops[test.at[0]].a[1], g_bind = f->ops[body.at[TAA_BIND]].a[1];
    int g_hdr = wt_string_global(c, "hdrOutput"), g_ldr = wt_string_global(c, "ldrOutput");
    int g_depth = wt_string_global(c, "depth");
    if (g_hdr < 0 || g_ldr < 0 || g_depth < 0) {
        wt_log("  no hdrOutput, ldrOutput or depth string");
        hl_fun_free(f);
        return -1;
    }
    int ttex = f->regs[frame];
    int tdyn = hl_find_type(c, HDYN, NULL), ti32 = hl_find_type(c, HI32, NULL), tvoid = hl_find_type(c, HVOID, NULL);
    int tbool = hl_find_type(c, HBOOL, NULL), tf64 = hl_find_type(c, HF64, NULL);
    int r[5] = {add_reg(f, l.tvirt), add_reg(f, l.tres), add_reg(f, tdyn), add_reg(f, ti32), add_reg(f, tvoid)};
    int ron = add_reg(f, tbool), rtextures = add_reg(f, l.ttextures), rtex = add_reg(f, ttex), rmat = add_reg(f, l.tmat);
    int rcam = add_reg(f, l.tcam), rnum = add_reg(f, tf64), rstep = add_reg(f, l.tstep), reng = add_reg(f, l.tengine);
    int rw = add_reg(f, ti32), rh = add_reg(f, ti32), rcache = add_reg(f, l.tcache), rtrue = add_reg(f, tbool);
    int rref = add_reg(f, l.tref), rflags = add_reg(f, l.tflags), rfmt = add_reg(f, l.tfmt);
    int rfilter = add_reg(f, l.tfilter), rname = add_reg(f, l.tstring), rhdr = add_reg(f, ttex), rldr = add_reg(f, ttex);
    int rdepth = add_reg(f, ttex), rfx = add_reg(f, l.tfx), rscreen = add_reg(f, l.tscreen);
    int rtonemap = add_reg(f, l.ttonemap), rlayers = add_reg(f, l.tlayers), rbind = add_reg(f, f->regs[binding]);
    int rpbr = add_reg(f, l.tpbr), rclass = add_reg(f, tclass), rpass = add_reg(f, l.tpass);
    int rpscreen = add_reg(f, l.tpass_screen), rshader = add_reg(f, l.tshader), rhist = add_reg(f, ti32);
    int slot[DLSS_SLOTS], num[DLSS_NUMBERS];
    for (int i = 0; i < DLSS_SLOTS; i++) slot[i] = hl_edit_int(e, i);
    for (int i = 0; i < DLSS_NUMBERS; i++) num[i] = hl_edit_int(e, i);

    // After an upscaled evaluate the rest of the frame runs at output size; inserted first, so `ret` is still the return.
    HlOp s[128];
    int k = 0;
    s[k++] = wt_op(OCall0, 2, ron, n->f_upscaled);
    s[k++] = wt_op(OJFalse, 2, ron, ret);
    s[k++] = wt_op(OField, 3, reng, ctx, l.f_engine);
    s[k++] = wt_op(OJNull, 2, reng, ret);
    s[k++] = wt_op(OField, 3, rw, reng, l.f_width);
    s[k++] = wt_op(OField, 3, rh, reng, l.f_height);
    s[k++] = wt_op(OCall3, 5, r[4], n->set_res, rpbr, rw, rh);
    s[k++] = wt_op(OField, 3, rcache, ctx, l.f_cache);
    s[k++] = wt_op(OJNull, 2, rcache, ret);
    s[k++] = wt_op(OField, 3, rtextures, rpbr, l.f_textures);
    s[k++] = wt_op(OJNull, 2, rtextures, ret);
    s[k++] = wt_op(OBool, 2, rtrue, 1);
    s[k++] = wt_op(ORef, 2, rref, rtrue);
    s[k++] = wt_op(ONull, 1, rflags);
    s[k++] = wt_op(ONull, 1, rlayers);
    // depth=true: the new targets take the default depth buffer.
    const int olds[3] = {l.f_hdr, l.f_ldr, l.f_depth}, names[3] = {g_hdr, g_ldr, g_depth}, news[3] = {rhdr, rldr, rdepth};
    for (int t = 0; t < 3; t++) {
        s[k++] = wt_op(OField, 3, rtex, rtextures, olds[t]);
        s[k++] = wt_op(OJNull, 2, rtex, ret);
        s[k++] = wt_op(OField, 3, rfmt, rtex, l.f_format);
        if (t == 2) s[k++] = wt_op(OField, 3, rfilter, rtex, l.f_filter);
        s[k++] = wt_op(OGetGlobal, 2, rname, names[t]);
        s[k++] = wt_op(OCallN, 11, news[t], n->alloc, 8, rcache, rname, rw, rh, rref, rfmt, rflags, rlayers);
    }
    s[k++] = wt_op(OCall2, 4, rfilter, n->filter, rdepth, rfilter);
    k = pass_texture(s, k, rhdr, slot[DLSS_UP_COLOR], r, l.f_t, l.f_res, n->f_set, ret);
    k = pass_texture(s, k, rdepth, slot[DLSS_UP_DEPTH], r, l.f_t, l.f_res, n->f_set, ret);
    s[k++] = wt_op(OField, 3, rtex, rhdr, l.f_depthbuf);
    k = pass_texture(s, k, rtex, slot[DLSS_UP_DS], r, l.f_t, l.f_res, n->f_set, ret);
    s[k++] = wt_op(OCall0, 2, ron, n->f_upscale);
    s[k++] = wt_op(OJFalse, 2, ron, ret);
    for (int t = 0; t < 3; t++) s[k++] = wt_op(OSetField, 3, rtextures, olds[t], news[t]);
    s[k++] = wt_op(OCall1, 3, r[4], n->globals, rpbr);
    s[k++] = wt_op(OGetGlobal, 2, rbind, g_bind);
    s[k++] = wt_op(OCall3, 5, r[4], n->set_target, renderer, rhdr, rbind);
    s[k++] = wt_op(OField, 3, rfx, rpbr, l.f_tonemap);
    s[k++] = wt_op(OJNull, 2, rfx, ret);
    s[k++] = wt_op(OField, 3, rscreen, rfx, l.f_shader);
    s[k++] = wt_op(OJNull, 2, rscreen, ret);
    s[k++] = wt_op(OUnsafeCast, 2, rtonemap, rscreen);
    s[k++] = wt_op(OSetField, 3, rtonemap, l.f_hdrtex, rhdr);
    hl_fun_insert(f, ret, s, k);

    // Inserted before the velocity part: `history` is the game's TAA (fallback), `done` its bookkeeping after the blend.
    HlOp a[128];
    int ka = 0;
    ka = pass_texture(a, ka, frame, slot[DLSS_COLOR], r, l.f_t, l.f_res, n->f_set, history);
    a[ka++] = wt_op(OField, 3, rtex, frame, l.f_depthbuf);
    ka = pass_texture(a, ka, rtex, slot[DLSS_SCENE_DS], r, l.f_t, l.f_res, n->f_set, history);
    a[ka++] = wt_op(OMov, 2, r[2], rpbr);
    a[ka++] = wt_op(OInt, 2, r[3], slot[DLSS_RENDERER]);
    a[ka++] = wt_op(OCall2, 4, r[4], n->f_set, r[3], r[2]);
    a[ka++] = wt_op(OField, 3, rtextures, rpbr, l.f_textures);
    a[ka++] = wt_op(OJNull, 2, rtextures, history);
    a[ka++] = wt_op(OField, 3, rtex, rtextures, l.f_depth);
    ka = pass_texture(a, ka, rtex, slot[DLSS_DEPTH], r, l.f_t, l.f_res, n->f_set, history);
    a[ka++] = wt_op(OGetThis, 2, rpass, l.f_pass);
    a[ka++] = wt_op(OJNull, 2, rpass, history);
    a[ka++] = wt_op(OField, 3, rpscreen, rpass, l.f_pass_shader);
    a[ka++] = wt_op(OJNull, 2, rpscreen, history);
    a[ka++] = wt_op(OUnsafeCast, 2, rshader, rpscreen);
    const int mats[2] = {l.f_inv, l.f_prev}, mat_slots[2] = {slot[DLSS_CUR_INV_VP], slot[DLSS_PREV_VP]};
    for (int m = 0; m < 2; m++) {
        a[ka++] = wt_op(OField, 3, rmat, rshader, mats[m]);
        a[ka++] = wt_op(OJNull, 2, rmat, history);
        a[ka++] = wt_op(OMov, 2, r[2], rmat);
        a[ka++] = wt_op(OInt, 2, r[3], mat_slots[m]);
        a[ka++] = wt_op(OCall2, 4, r[4], n->f_set, r[3], r[2]);
    }
    a[ka++] = wt_op(OField, 3, rcam, ctx, l.f_cam);
    a[ka++] = wt_op(OJNull, 2, rcam, history);
    const int cam_fields[DLSS_NUMBERS] = {l.f_jx, l.f_jy, l.f_fov, l.f_near, l.f_far};
    for (int m = 0; m < DLSS_NUMBERS; m++) {
        a[ka++] = wt_op(OField, 3, rnum, rcam, cam_fields[m]);
        a[ka++] = wt_op(OInt, 2, r[3], num[m]);
        a[ka++] = wt_op(OCall2, 4, r[4], n->f_num, r[3], rnum);
    }
    a[ka++] = wt_op(OCall0, 2, ron, n->f_taa);
    a[ka++] = wt_op(OJFalse, 2, ron, history);
    // Later passes (output size after an upscale) sample without the scene's LOD bias.
    a[ka++] = wt_op(OInt, 2, r[3], hl_edit_int(e, 0));
    a[ka++] = wt_op(OSetGlobal, 2, n->g_bias, r[3]);
    // The next history texture unfilled: the game's TAA, back on, starts from the frame, not a frame before DLSS.
    a[ka++] = wt_op(OField, 3, rhist, next, flags);
    a[ka++] = wt_op(OInt, 2, r[3], hl_edit_int(e, ~256));
    a[ka++] = wt_op(OAnd, 3, rhist, rhist, r[3]);
    a[ka++] = wt_op(OSetField, 3, next, flags, rhist);
    a[ka++] = wt_op(OJAlways, 1, done);
    hl_fun_insert(f, history, a, ka);

    // Before it, the velocity buffer while the frame has one, else none; in this part `history` is the main part.
    HlOp v[24];
    int kv = 0;
    v[kv++] = wt_op(ONull, 1, r[2]);
    v[kv++] = wt_op(OInt, 2, r[3], slot[DLSS_VELOCITY]);
    v[kv++] = wt_op(OCall2, 4, r[4], n->f_set, r[3], r[2]);
    v[kv++] = wt_op(OField, 3, ron, ctx, l.f_cv);
    v[kv++] = wt_op(OJFalse, 2, ron, history);
    v[kv++] = wt_op(OField, 3, rtextures, rpbr, l.f_textures);
    v[kv++] = wt_op(OJNull, 2, rtextures, history);
    v[kv++] = wt_op(OField, 3, rtex, rtextures, l.f_velocity);
    kv = pass_texture(v, kv, rtex, slot[DLSS_VELOCITY], r, l.f_t, l.f_res, n->f_set, history);
    hl_fun_insert(f, history, v, kv);

    int fallback = history + kv + ka;
    HlOp p[] = {
        wt_op(OCall0, 2, ron, n->f_on),
        wt_op(OJFalse, 2, ron, fallback),
        wt_op(OGetGlobal, 2, rstep, g_before),
        wt_op(OJNotEq, 3, step, rstep, fallback),
        wt_op(OGetGlobal, 2, rclass, g_pbr),
        wt_op(OMov, 2, r[2], renderer),
        wt_op(OCall2, 4, ron, n->check, rclass, r[2]),
        wt_op(OJFalse, 2, ron, fallback),
        wt_op(OUnsafeCast, 2, rpbr, renderer),
    };
    hl_fun_insert(f, history, p, sizeof p / sizeof p[0]);
    int result = hl_edit_replace(e, function, f);
    hl_fun_free(f);
    return result;
}

// h3d.scene.Renderer.process: "if (ctx.computingStatic) ... else this.render()" (line 2: the test; 3: render).
static const WtPat statics[] = {
    {OField, "computingStatic", "SC"},
    {OJFalse, NULL, "S"},
    {OCallThis, "render", "_", 1},
};

// The scene DLSS runs for gets its size and LOD bias before render; a scene still at that size after it goes back.
static int process(HlCode *c, HlEdit *e, int function, const Natives *n) {
    HlFun *f = hl_fun_decode(c, function);
    int tctx, tengine, tx, ti32 = hl_find_type(c, HI32, NULL), tpbr = hl_find_type(c, HOBJ, "h3d.scene.pbr.Renderer");
    WtFound m;
    if (!f || wt_match(c, f, statics, 3, &m, "Renderer.process: computing statics or render")) {
        hl_fun_free(f);
        return -1;
    }
    int test = m.at[1], after = m.at[2] + 1, computing = WT_REG(m, 'S');
    int f_ctx = tpbr >= 0 ? field_of(c, f->regs[0], "ctx", &tctx) : -1;
    int f_engine = f_ctx >= 0 ? field_of(c, tctx, "engine", &tengine) : -1;
    int f_res_w = f_ctx >= 0 ? field_of(c, tctx, "renderResolutionWidth", &tx) : -1;
    int f_res_h = f_ctx >= 0 ? field_of(c, tctx, "renderResolutionHeight", &tx) : -1;
    int f_width = f_engine >= 0 ? field_of(c, tengine, "width", &tx) : -1;
    int f_height = f_engine >= 0 ? field_of(c, tengine, "height", &tx) : -1;
    // computingStatic's test jumps to render, and resetTarget follows it.
    if (f_height < 0 || f_width < 0 || f_res_w < 0 || f_res_h < 0 || tx != ti32 || f->regs[WT_REG(m, 'C')] != tctx ||
        *hl_jump_target(&f->ops[test], 0) != m.at[2] ||
        !wt_expect(c, f, after, OCall1, "h3d.scene.Renderer.resetTarget")) {
        wt_log("  Renderer.process: not \"if (ctx.computingStatic) ... else render(); resetTarget()\"");
        hl_fun_free(f);
        return -1;
    }
    int tbool = hl_find_type(c, HBOOL, NULL), tdyn = hl_find_type(c, HDYN, NULL);
    int tvoid = hl_find_type(c, HVOID, NULL);
    int rctx = add_reg(f, tctx), reng = add_reg(f, tengine), rw = add_reg(f, ti32), rh = add_reg(f, ti32);
    int rsixteen = add_reg(f, ti32), rpacked = add_reg(f, ti32), rdyn = add_reg(f, tdyn), rok = add_reg(f, tbool);
    int rmask = add_reg(f, ti32), rpbr = add_reg(f, tpbr), rvoid = add_reg(f, tvoid);
    int rres = add_reg(f, ti32);
    // A frame DLSS skipped keeps its size and small default depth: the scene's next full-size frame would throw.
    HlOp back[] = {
        wt_op(OUnsafeCast, 2, rpbr, 0),
        wt_op(OCall3, 5, rvoid, n->set_res, rpbr, rw, rh),
    };
    int nback = sizeof back / sizeof back[0];
    hl_fun_insert(f, after, back, nback);
    HlOp clear[] = {
        wt_op(OInt, 2, rmask, hl_edit_int(e, 0)),
        wt_op(OSetGlobal, 2, n->g_bias, rmask),
        wt_op(OField, 3, rctx, 0, f_ctx),
        wt_op(OField, 3, reng, rctx, f_engine),
        wt_op(OField, 3, rw, reng, f_width),
        wt_op(OField, 3, rh, reng, f_height),
        wt_op(OField, 3, rres, rctx, f_res_w),
        wt_op(OJNotEq, 3, rres, rw, after),
        wt_op(OField, 3, rres, rctx, f_res_h),
        wt_op(OJEq, 3, rres, rh, after + nback),
    };
    hl_fun_insert(f, after, clear, sizeof clear / sizeof clear[0]);
    HlOp size[] = {
        wt_op(OJTrue, 2, computing, test),
        wt_op(OField, 3, rctx, 0, f_ctx),
        wt_op(OJNull, 2, rctx, test),
        wt_op(OField, 3, reng, rctx, f_engine),
        wt_op(OJNull, 2, reng, test),
        wt_op(OField, 3, rw, reng, f_width),
        wt_op(OField, 3, rh, reng, f_height),
        wt_op(OInt, 2, rsixteen, hl_edit_int(e, 16)),
        wt_op(OShl, 3, rpacked, rw, rsixteen),
        wt_op(OOr, 3, rpacked, rpacked, rh),
        wt_op(OMov, 2, rdyn, 0),
        wt_op(OCall2, 4, rok, n->f_frame, rdyn, rpacked),
        wt_op(OJFalse, 2, rok, test),
        wt_op(OCall1, 3, rpacked, n->f_render_size, rdyn),
        wt_op(OUShr, 3, rw, rpacked, rsixteen),
        wt_op(OInt, 2, rmask, hl_edit_int(e, 0xffff)),
        wt_op(OAnd, 3, rh, rpacked, rmask),
        wt_op(OUnsafeCast, 2, rpbr, 0),
        wt_op(OCall3, 5, rvoid, n->set_res, rpbr, rw, rh),
        wt_op(OCall1, 3, rpacked, n->f_bias_key, rdyn),
        wt_op(OSetGlobal, 2, n->g_bias, rpacked),
    };
    hl_fun_insert(f, test, size, sizeof size / sizeof size[0]);
    int r = hl_edit_replace(e, function, f);
    hl_fun_free(f);
    return r;
}

// DirectXDriver.uploadBuffers: the sampler key Q, texture bits without 17-20, and a new sampler's LOD bias.
static const WtPat sampler[] = {
    {OField, "bits", "KT"},
    {OInt, "-1966081", "M"},
    {OAnd, NULL, "QKM"},
    {OJEq, NULL, "Q_", 1},
    {OCall2, "haxe.ds.IntMap.get", "__Q", 1},
    {OCall1, "h3d.mat.Texture.get_lodBias", "BT", 1},
    {OToSFloat, NULL, "FB"},
    {OSetField, "mipLodBias", "_F"},
    {OCall3, "haxe.ds.IntMap.set", "__Q_", 1},
    {OSetMem, NULL, "__Q", 1},
};

// The bias bits in the key cache biased samplers apart; a new sampler's mipLodBias gets (1 - code) / 4 added.
static int lod_bias(HlCode *c, HlEdit *e, int function, const Natives *n) {
    HlFun *f = hl_fun_decode(c, function);
    int ti32 = hl_find_type(c, HI32, NULL), tf64 = hl_find_type(c, HF64, NULL);
    WtFound m;
    if (!f || wt_match(c, f, sampler, 10, &m, "DirectXDriver.uploadBuffers: the sampler key and LOD bias")) {
        hl_fun_free(f);
        return -1;
    }
    int key = WT_REG(m, 'Q'), lod = WT_REG(m, 'B'), convert = m.at[6];
    // The bias is read from the key where the LOD bias is converted.
    if (f->regs[lod] != tf64 || !wt_holds(f, m.at[2], convert, key)) {
        wt_log("  DirectXDriver.uploadBuffers: the LOD bias is not an f64, or the key changes before it");
        hl_fun_free(f);
        return -1;
    }
    int rcode = add_reg(f, ti32), rconst = add_reg(f, ti32), rbias = add_reg(f, tf64), rquarter = add_reg(f, tf64);
    int rlod = add_reg(f, tf64);
    HlOp bias[] = {
        wt_op(OMov, 2, rlod, lod),
        wt_op(OInt, 2, rconst, hl_edit_int(e, 17)),
        wt_op(OUShr, 3, rcode, key, rconst),
        wt_op(OInt, 2, rconst, hl_edit_int(e, 15)),
        wt_op(OAnd, 3, rcode, rcode, rconst),
        wt_op(OInt, 2, rconst, hl_edit_int(e, 0)),
        wt_op(OJEq, 3, rcode, rconst, convert),
        wt_op(OInt, 2, rconst, hl_edit_int(e, 1)),
        wt_op(OSub, 3, rcode, rconst, rcode),
        wt_op(OToSFloat, 2, rbias, rcode),
        wt_op(OFloat, 2, rquarter, hl_edit_float(e, 0.25)),
        wt_op(OMul, 3, rbias, rbias, rquarter),
        wt_op(OAdd, 3, rlod, rlod, rbias),
    };
    hl_fun_insert(f, convert, bias, sizeof bias / sizeof bias[0]);
    f->ops[convert + sizeof bias / sizeof bias[0]].a[1] = rlod; // the sampler's bias, the texture's left as it is
    HlOp mix[] = {
        wt_op(OGetGlobal, 2, rcode, n->g_bias),
        wt_op(OOr, 3, key, key, rcode),
    };
    hl_fun_insert(f, m.at[2] + 1, mix, 2);
    int r = hl_edit_replace(e, function, f);
    hl_fun_free(f);
    return r;
}

// When a DLSS switch changed, setAntialiasing again, in a trap.
static int live(HlCode *c, HlEdit *e, int function, int setaa, const Natives *n) {
    HlFun *f = hl_fun_decode(c, function);
    if (!f) return -1;
    int rchanged = add_reg(f, hl_find_type(c, HBOOL, NULL)), rexc = add_reg(f, hl_find_type(c, HDYN, NULL));
    int rvoid = add_reg(f, hl_find_type(c, HVOID, NULL));
    HlOp pop = wt_op(OEndTrap, 1, 1);
    hl_fun_insert(f, 0, &pop, 1);
    HlOp apply[] = {
        wt_op(OCall0, 2, rchanged, n->f_changed),
        wt_op(OJFalse, 2, rchanged, 1),
        wt_op(OTrap, 2, rexc, 1),
        wt_op(OCall0, 2, rvoid, setaa),
    };
    hl_fun_insert(f, 0, apply, 4);
    int r = hl_edit_replace(e, function, f);
    hl_fun_free(f);
    return r;
}

static int apply(HlCode *c, HlEdit *e, const int *fn) {
    int tbool = hl_find_type(c, HBOOL, NULL), ti32 = hl_find_type(c, HI32, NULL), tf64 = hl_find_type(c, HF64, NULL);
    int tdyn = hl_find_type(c, HDYN, NULL), tvoid = hl_find_type(c, HVOID, NULL);
    int t_flag = wt_fun_type(c, 0, -1, -1, tbool), t_set = wt_fun_type(c, 2, ti32, tdyn, tvoid);
    int t_num = wt_fun_type(c, 2, ti32, tf64, tvoid), t_effect = wt_fun_type(c, 1, tbool, -1, tbool);
    int t_seen = wt_fun_type(c, 1, tdyn, -1, ti32), t_learn = wt_fun_type(c, 2, tdyn, ti32, tbool);
    if (t_flag < 0 || t_set < 0 || t_num < 0 || t_effect < 0 || t_seen < 0 || t_learn < 0 || wt_dlss_layout_build(c)) {
        wt_log("  no function types for the natives, or h3d.MatrixImpl is not laid out as expected");
        return -1;
    }
    if (!relied_on(c, fn)) return -1;
    const HlType *filter = &c->types[c->functions[fn[T_FILTER]].type];
    const HlType *target = &c->types[c->functions[fn[T_SET_TARGET]].type];
    int ttex = hl_find_type(c, HOBJ, "h3d.mat.Texture");
    if (filter->nargs != 2 || filter->args[0] != ttex || filter->ret != filter->args[1] || target->nargs != 3 ||
        target->args[1] != ttex) {
        wt_log("  Texture.set_filter or Renderer.setTarget have other types");
        return -1;
    }
    Natives n = {
        hl_edit_native(e, "wtfix", "dlss_on", t_flag),
        hl_edit_native(e, "wtfix", "dlss_set", t_set),
        hl_edit_native(e, "wtfix", "dlss_num", t_num),
        hl_edit_native(e, "wtfix", "dlss_taa", t_flag),
        hl_edit_native(e, "wtfix", "dlss_changed", t_flag),
        hl_edit_native(e, "wtfix", "dlss_taa_effect", t_effect),
        hl_edit_native(e, "wtfix", "dlss_sharpen_effect", t_effect),
        hl_edit_native(e, "wtfix", "dlss_bloom_effect", t_effect),
        hl_edit_native(e, "wtfix", "dlss_frame", t_learn),
        hl_edit_native(e, "wtfix", "dlss_render_size", t_seen),
        hl_edit_native(e, "wtfix", "dlss_bias_key", t_seen),
        hl_edit_native(e, "wtfix", "dlss_upscaled", t_flag),
        hl_edit_native(e, "wtfix", "dlss_upscale", t_flag),
        hl_edit_global(e, ti32),
        wt_findex(c, fn[T_SET_RES]),
        wt_findex(c, fn[T_ALLOC]),
        wt_findex(c, fn[T_GLOBALS]),
        wt_findex(c, fn[T_FILTER]),
        wt_findex(c, fn[T_SET_TARGET]),
        wt_findex(c, fn[T_CHECK]),
        c->functions[fn[T_ALLOC]].type,
        c->functions[fn[T_SET_TARGET]].type,
    };
    if (effects(c, e, fn[T_SETAA], &n, OCall2, "gfx.$GraphicsControl.toggleEffect") ||
        effects(c, e, fn[T_INITMODE], &n, OCall3, "gfx.$GraphicsControl.toggleEffectMode") ||
        start(c, e, fn[T_TF_START], &n) || end(c, e, fn[T_TF_END], &n) ||
        live(c, e, fn[T_CTX_START], wt_findex(c, fn[T_SETAA]), &n) || process(c, e, fn[T_PROCESS], &n) ||
        lod_bias(c, e, fn[T_UPLOAD], &n))
        return -1;
    int add_type = c->functions[fn[T_ADD]].type;
    if (!wt_signature(c, fn[T_ADD], "(h3d.mat.Pass,hxsl.Shader)->hxsl.Shader") ||
        c->functions[fn[T_ADD_SELF]].type != add_type || c->types[c->functions[fn[T_ADD_AT]].type].nargs != 3 ||
        c->types[c->functions[fn[T_ADD_AT]].type].args[1] != c->types[add_type].args[1]) {
        wt_log("  Pass.addShader, addSelfShader and addShaderAtIndex do not take (pass, shader)");
        return -1;
    }
    int helper = mask_helper(c, e, add_type, wt_findex(c, fn[T_CHECK]), wt_findex(c, fn[T_MASKI]),
                             hl_edit_native(e, "wtfix", "dlss_seen", t_seen), hl_edit_native(e, "wtfix", "dlss_learn", t_learn));
    if (helper < 0 || masked(c, e, fn[T_ADD], helper) || masked(c, e, fn[T_ADD_SELF], helper) ||
        masked(c, e, fn[T_ADD_AT], helper) || keep_mask(c, e, fn[T_MASK]))
        return -1;
    return 0;
}

const WtFix fix_dlss = {"dlss",
                        "NVIDIA DLSS or AMD FSR 3.1 (anti-aliasing or upscaling) in place of the game's TAA, "
                        "with motion vectors (live)",
                        targets, T_COUNT, apply};
