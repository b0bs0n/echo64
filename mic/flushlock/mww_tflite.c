/* mww_tflite.c - Minimal, self-contained C11 FlatBuffers parser + INT8 streaming
 * TFLite interpreter for microWakeWord v2 models (alexa, hey_jarvis, okay_nabu, etc.).
 *
 * Zero external libraries (no C++, no TFLite runtime).
 * Architecture:
 *   - MWWModel holds the immutable parsed FlatBuffer graph + raw weights (~56 KB).
 *   - MWWInstance holds per-beam activation scratch + streaming VAR_HANDLE state (~6 KB),
 *     so all 9 beams share ONE parsed MWWModel cleanly.
 *
 * Supported TFLite BuiltinOperators:
 *   2   CONCATENATION
 *   3   CONV_2D (per-channel & per-tensor INT8, SAME/VALID, stride, dilation, NONE/RELU/RELU6)
 *   4   DEPTHWISE_CONV_2D (per-channel & per-tensor INT8, depth_multiplier, SAME/VALID, act)
 *   9   FULLY_CONNECTED (INT8, NONE/RELU/RELU6)
 *   14  LOGISTIC (INT8/UINT8 sigmoid)
 *   22  RESHAPE
 *   45  STRIDED_SLICE (4D, begin/end/shrink_axis masks)
 *   114 QUANTIZE (INT8 <-> UINT8 / requantize)
 *   129 CALL_ONCE (init subgraph execution)
 *   142 VAR_HANDLE
 *   143 READ_VARIABLE
 *   144 ASSIGN_VARIABLE
 */

#ifndef ECHO_MWW_TFLITE_C
#define ECHO_MWW_TFLITE_C

#include "common.h"

#if (defined(__ARM_NEON) || defined(__ARM_NEON__)) && !defined(FL_FORCE_SCALAR)
#include <arm_neon.h>
#define MWW_HAVE_NEON 1
#else
#define MWW_HAVE_NEON 0
#endif

/* Bit-exact INT8 dot product: sum_{i=0..len-1} ((int32)a[i] - a_zp) * (int32)b[i]
 * Algebraically split as sum(a[i]*b[i]) - a_zp * sum(b[i]) so NEON runs 16 MACs/iter
 * via vmull_s8 + vpadal_s16 with zero int16/int32 overflow. */
static inline int32_t tfl_dot_s8_zp0(const int8_t *a, const int8_t *b, int len, int32_t a_zp) {
#if MWW_HAVE_NEON
    int i = 0;
    int32x4_t acc = vdupq_n_s32(0);
    int32x4_t bsum = vdupq_n_s32(0);
    for (; i + 16 <= len; i += 16) {
        int8x16_t va = vld1q_s8(a + i);
        int8x16_t vb = vld1q_s8(b + i);
        int8x8_t va_lo = vget_low_s8(va), va_hi = vget_high_s8(va);
        int8x8_t vb_lo = vget_low_s8(vb), vb_hi = vget_high_s8(vb);
        acc = vpadalq_s16(acc, vmull_s8(va_lo, vb_lo));
        acc = vpadalq_s16(acc, vmull_s8(va_hi, vb_hi));
        bsum = vpadalq_s16(bsum, vpaddlq_s8(vb));
    }
    int32x2_t acc2 = vadd_s32(vget_low_s32(acc), vget_high_s32(acc));
    int32x2_t bs2  = vadd_s32(vget_low_s32(bsum), vget_high_s32(bsum));
    int32_t dot = vget_lane_s32(acc2, 0) + vget_lane_s32(acc2, 1);
    int32_t wsum = vget_lane_s32(bs2, 0) + vget_lane_s32(bs2, 1);
    int32_t res = dot - a_zp * wsum;
    for (; i < len; i++) {
        res += ((int32_t)a[i] - a_zp) * (int32_t)b[i];
    }
    return res;
#else
    int32_t res = 0;
    for (int i = 0; i < len; i++) {
        res += ((int32_t)a[i] - a_zp) * (int32_t)b[i];
    }
    return res;
#endif
}

/* 4-output-channel tiled INT8 raw dot product (NO wsum in loop — precomputed into eff_bias!).
 * Loads input `a` ONCE per 16 bytes and accumulates 4 output channels simultaneously. */
static inline void tfl_dot4_s8_raw(
    const int8_t *a,
    const int8_t *b0, const int8_t *b1, const int8_t *b2, const int8_t *b3,
    int len,
    int32_t out[4]
) {
#if MWW_HAVE_NEON
    int i = 0;
    int32x4_t acc0 = vdupq_n_s32(0);
    int32x4_t acc1 = vdupq_n_s32(0);
    int32x4_t acc2 = vdupq_n_s32(0);
    int32x4_t acc3 = vdupq_n_s32(0);
    for (; i + 16 <= len; i += 16) {
        int8x16_t va = vld1q_s8(a + i);
        int8x16_t vb0 = vld1q_s8(b0 + i);
        int8x16_t vb1 = vld1q_s8(b1 + i);
        int8x16_t vb2 = vld1q_s8(b2 + i);
        int8x16_t vb3 = vld1q_s8(b3 + i);
#if defined(__ARM_FEATURE_DOTPROD)
        acc0 = vdotq_s32(acc0, va, vb0);
        acc1 = vdotq_s32(acc1, va, vb1);
        acc2 = vdotq_s32(acc2, va, vb2);
        acc3 = vdotq_s32(acc3, va, vb3);
#else
        int8x8_t va_lo = vget_low_s8(va), va_hi = vget_high_s8(va);
        /* Fuse low+high halves in int16x8_t (max 2*128*127 = 32512 <= 32767 -> zero overflow!) */
        acc0 = vpadalq_s16(acc0, vmlal_s8(vmull_s8(va_lo, vget_low_s8(vb0)), va_hi, vget_high_s8(vb0)));
        acc1 = vpadalq_s16(acc1, vmlal_s8(vmull_s8(va_lo, vget_low_s8(vb1)), va_hi, vget_high_s8(vb1)));
        acc2 = vpadalq_s16(acc2, vmlal_s8(vmull_s8(va_lo, vget_low_s8(vb2)), va_hi, vget_high_s8(vb2)));
        acc3 = vpadalq_s16(acc3, vmlal_s8(vmull_s8(va_lo, vget_low_s8(vb3)), va_hi, vget_high_s8(vb3)));
#endif
    }
    int32x2_t s0 = vadd_s32(vget_low_s32(acc0), vget_high_s32(acc0));
    int32x2_t s1 = vadd_s32(vget_low_s32(acc1), vget_high_s32(acc1));
    int32x2_t s2 = vadd_s32(vget_low_s32(acc2), vget_high_s32(acc2));
    int32x2_t s3 = vadd_s32(vget_low_s32(acc3), vget_high_s32(acc3));
#if defined(__ARM_FEATURE_DOTPROD)
    if (i + 8 <= len) {
        int8x8_t va = vld1_s8(a + i);
        s0 = vdot_s32(s0, va, vld1_s8(b0 + i));
        s1 = vdot_s32(s1, va, vld1_s8(b1 + i));
        s2 = vdot_s32(s2, va, vld1_s8(b2 + i));
        s3 = vdot_s32(s3, va, vld1_s8(b3 + i));
        i += 8;
    }
#endif
    int32_t r0 = vget_lane_s32(s0, 0) + vget_lane_s32(s0, 1);
    int32_t r1 = vget_lane_s32(s1, 0) + vget_lane_s32(s1, 1);
    int32_t r2 = vget_lane_s32(s2, 0) + vget_lane_s32(s2, 1);
    int32_t r3 = vget_lane_s32(s3, 0) + vget_lane_s32(s3, 1);
    for (; i < len; i++) {
        int32_t ai = (int32_t)a[i];
        r0 += ai * (int32_t)b0[i];
        r1 += ai * (int32_t)b1[i];
        r2 += ai * (int32_t)b2[i];
        r3 += ai * (int32_t)b3[i];
    }
    out[0] = r0; out[1] = r1; out[2] = r2; out[3] = r3;
#else
    int32_t r0 = 0, r1 = 0, r2 = 0, r3 = 0;
    for (int i = 0; i < len; i++) {
        int32_t ai = (int32_t)a[i];
        r0 += ai * (int32_t)b0[i];
        r1 += ai * (int32_t)b1[i];
        r2 += ai * (int32_t)b2[i];
        r3 += ai * (int32_t)b3[i];
    }
    out[0] = r0; out[1] = r1; out[2] = r2; out[3] = r3;
#endif
}

#define MWW_MAX_TENSORS     128
#define MWW_MAX_OPS         128
#define MWW_MAX_SUBGRAPHS   4
#define MWW_MAX_OPCODES     64
#define MWW_MAX_VARS        16
#define MWW_MAX_OP_IO       8
#define MWW_MAX_DIMS        4
#define MWW_MAX_Q_CH        256

/* TFLite TensorType enum */
enum {
    TFL_FLOAT32  = 0,
    TFL_FLOAT16  = 1,
    TFL_INT32    = 2,
    TFL_UINT8    = 3,
    TFL_INT64    = 4,
    TFL_STRING   = 5,
    TFL_BOOL     = 6,
    TFL_INT16    = 7,
    TFL_INT8     = 9,
    TFL_RESOURCE = 13
};

/* TFLite ActivationFunctionType enum */
enum {
    TFL_ACT_NONE  = 0,
    TFL_ACT_RELU  = 1,
    TFL_ACT_RELU1 = 2,
    TFL_ACT_RELU6 = 3
};

/* TFLite Padding enum */
enum {
    TFL_PAD_SAME  = 0,
    TFL_PAD_VALID = 1
};

/* BuiltinOperator codes */
enum {
    TFL_OP_CONCAT          = 2,
    TFL_OP_CONV_2D         = 3,
    TFL_OP_DEPTHWISE_CONV  = 4,
    TFL_OP_FULLY_CONNECTED = 9,
    TFL_OP_LOGISTIC        = 14,
    TFL_OP_RESHAPE         = 22,
    TFL_OP_STRIDED_SLICE   = 45,
    TFL_OP_SPLIT_V         = 102,
    TFL_OP_QUANTIZE        = 114,
    TFL_OP_CALL_ONCE       = 129,
    TFL_OP_VAR_HANDLE      = 142,
    TFL_OP_READ_VARIABLE   = 143,
    TFL_OP_ASSIGN_VARIABLE = 144
};

/* Bounds-checked FlatBuffers readers over an untrusted (buf, len) pair. Every access is
 * validated overflow-safely; an out-of-range access returns 0 and sets the sticky `bad`
 * flag, which makes the parser reject the model. */
typedef struct {
    const uint8_t *buf;
    size_t len;
    int bad;
} FBuf;

static inline int fb_in(FBuf *f, uint64_t off, uint64_t size) {
    if (off <= (uint64_t)f->len && size <= (uint64_t)f->len - off) return 1;
    f->bad = 1;
    return 0;
}

static inline uint8_t fb_u8(FBuf *f, uint64_t o) {
    return fb_in(f, o, 1u) ? f->buf[o] : 0u;
}

static inline uint16_t fb_u16(FBuf *f, uint64_t o) {
    if (!fb_in(f, o, 2u)) return 0u;
    return (uint16_t)f->buf[o] | ((uint16_t)f->buf[o + 1u] << 8);
}

static inline uint32_t fb_u32(FBuf *f, uint64_t o) {
    if (!fb_in(f, o, 4u)) return 0u;
    const uint8_t *p = f->buf + o;
    return (uint32_t)p[0]
         | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}

static inline int32_t fb_i32(FBuf *f, uint64_t o) {
    return (int32_t)fb_u32(f, o);
}

static inline int64_t fb_i64(FBuf *f, uint64_t o) {
    if (!fb_in(f, o, 8u)) return 0;
    uint64_t lo = fb_u32(f, o);
    uint64_t hi = fb_u32(f, o + 4u);
    return (int64_t)(lo | (hi << 32));
}

static inline float fb_f32(FBuf *f, uint64_t o) {
    uint32_t u = fb_u32(f, o);
    float x;
    memcpy(&x, &u, sizeof(x));
    return x;
}

/* Follow the uoffset stored at o; the target (table, vector, or string) must be 4-aligned
 * and leave room for its 4-byte header. */
static inline uint32_t fb_deref(FBuf *f, uint64_t o) {
    uint64_t t = o + (uint64_t)fb_u32(f, o);
    if (f->bad || (t & 3u) || !fb_in(f, t, 4u)) {
        f->bad = 1;
        return 0u;
    }
    return (uint32_t)t;
}

/* Absolute offset of field `fid` (0 = absent). The signed vtable offset, the vtable, the
 * inline table, and the field's `size` bytes must all lie inside the buffer. */
static uint32_t fb_field_off(FBuf *f, uint32_t tbl, uint32_t fid, uint32_t size) {
    if ((tbl & 3u) || !fb_in(f, tbl, 4u)) {
        f->bad = 1;
        return 0u;
    }
    int64_t vt = (int64_t)tbl - (int64_t)fb_i32(f, tbl);
    if (vt < 0 || (vt & 1) || !fb_in(f, (uint64_t)vt, 4u)) {
        f->bad = 1;
        return 0u;
    }
    uint32_t vlen = fb_u16(f, (uint64_t)vt);
    uint32_t tlen = fb_u16(f, (uint64_t)vt + 2u);
    if (vlen < 4u || (vlen & 1u) || tlen < 4u ||
        !fb_in(f, (uint64_t)vt, vlen) || !fb_in(f, tbl, tlen)) {
        f->bad = 1;
        return 0u;
    }
    uint32_t off = 4u + 2u * fid;
    if (off + 2u > vlen) return 0u;
    uint32_t fo = fb_u16(f, (uint64_t)vt + off);
    if (!fo) return 0u;
    if (fo + size > tlen) {
        f->bad = 1;
        return 0u;
    }
    return tbl + fo;
}

/* idx must be below the vector length returned by fb_vec (its data is already in-bounds). */
static inline uint32_t fb_tbl_at(FBuf *f, uint32_t vec_ptr, uint32_t idx) {
    return fb_deref(f, (uint64_t)vec_ptr + 4u * (uint64_t)idx);
}

static inline int fb_u8_opt(FBuf *f, uint32_t tbl, uint32_t fid, int def) {
    uint32_t p = fb_field_off(f, tbl, fid, 1u);
    return p ? (int)fb_u8(f, p) : def;
}

static inline int32_t fb_i32_opt(FBuf *f, uint32_t tbl, uint32_t fid, int32_t def) {
    uint32_t p = fb_field_off(f, tbl, fid, 4u);
    return p ? fb_i32(f, p) : def;
}

/* Vector field: length and data offset; all len * elem_size data bytes are verified. */
static void fb_vec(FBuf *f, uint32_t tbl, uint32_t fid, uint32_t elem_size,
                   uint32_t *out_ptr, uint32_t *out_len) {
    *out_ptr = 0u;
    *out_len = 0u;
    uint32_t p = fb_field_off(f, tbl, fid, 4u);
    if (!p) return;
    uint32_t v = fb_deref(f, p);
    if (f->bad) return;
    uint32_t n = fb_u32(f, v);
    if (!fb_in(f, (uint64_t)v + 4u, (uint64_t)n * elem_size)) return;
    *out_len = n;
    *out_ptr = v + 4u;
}

static void fb_str(FBuf *f, uint32_t tbl, uint32_t fid, char *dst, size_t dst_sz) {
    dst[0] = '\0';
    uint32_t p = fb_field_off(f, tbl, fid, 4u);
    if (!p) return;
    uint32_t s = fb_deref(f, p);
    uint32_t n = fb_u32(f, s);
    if (f->bad || !fb_in(f, (uint64_t)s + 4u, n)) return;
    if (n >= dst_sz) n = (uint32_t)(dst_sz - 1u);
    memcpy(dst, f->buf + s + 4u, n);
    dst[n] = '\0';
}

typedef struct {
    int type;
    int ndim;
    int dims[MWW_MAX_DIMS];
    int numel;
    int elem_size;
    int is_const;
    const uint8_t *const_data;
    uint32_t const_bytes;

    /* n_scales (<= MWW_MAX_Q_CH) entries in MWWModel.q_pool, or one zero entry if unquantized */
    int n_scales;
    const float *scales;
    const int32_t *zero_points;
    int quant_dim;
    uint32_t q_sp, q_zp, q_zn;  /* FlatBuffer scale/zero-point vectors until the pool is filled */

    /* Offset into MWWInstance arena (for non-const, non-resource tensors) */
    size_t arena_offset;
} TFLTensorDesc;

typedef struct {
    int opcode;
    int n_in;
    int n_out;
    int ins[MWW_MAX_OP_IO];
    int outs[MWW_MAX_OP_IO];

    /* Parsed builtin options */
    int pad;
    int stride_h, stride_w;
    int dilation_h, dilation_w;
    int depth_mult;
    int act;
    int axis;
    int begin_mask, end_mask, shrink_axis_mask;
    int init_subgraph_idx;
    int var_id;
    int resolved_var_id;

    /* Precomputed per-output-channel Conv2D bias (bias[oc] - in_zp * sum(w[oc])) and requant
     * scale, out_c entries each in MWWModel.q_pool (NULL unless tfl_eff_channels() > 0) */
    int has_fast_conv;
    int32_t *eff_bias;
    float *eff_scale;
} TFLOpDesc;

typedef struct {
    int n_tensors;
    TFLTensorDesc tensors[MWW_MAX_TENSORS];
    int n_ops;
    TFLOpDesc ops[MWW_MAX_OPS];
    int input_tensor;
    int output_tensor;
    size_t arena_bytes;
} TFLSubgraph;

typedef struct {
    int valid;
    uint8_t *owned_buf;   /* non-NULL if loaded from file */
    void *q_pool;         /* tensor scales/zero points + op eff tables, sized exactly at parse */
    const uint8_t *data;
    size_t size;

    int n_opcodes;
    int opcodes[MWW_MAX_OPCODES];

    int n_subgraphs;
    TFLSubgraph subgraphs[MWW_MAX_SUBGRAPHS];

    int n_vars;
    char var_names[MWW_MAX_VARS][96];
    size_t var_bytes[MWW_MAX_VARS];
    size_t var_offsets[MWW_MAX_VARS];
    size_t total_var_bytes;

    /* Convenience model metadata (from subgraph 0 input/output) */
    int input_stride;     /* shape[1], typically 3 */
    int input_features;   /* shape[2], typically 40 */
    float input_scale;
    int32_t input_zp;
    int input_type;
    float output_scale;
    int32_t output_zp;
    int output_type;

    /* Verified streaming flush-probe constant-prefix shortcut (bit-exact for zero input) */
    int flush_opt_ready;
    int flush_c1_start_op; /* first op of stage-1 prefix (10) */
    int flush_c1_end_op;   /* last op of stage-1 prefix (14, CONV2D) */
    int flush_c1_tensor;   /* output tensor of op 14 */
    int flush_c1_bytes;
    int flush_c2_end_op;   /* last op of stage-2 prefix (20, CONV2D) */
    int flush_c2_tensor;   /* output tensor of op 20 */
    int flush_c2_bytes;
    int flush_c2_min_k;    /* first flush step k where stage-2 output is constant (6) */
} MWWModel;

static int mww_model_find_or_add_var(MWWModel *m, const char *name) {
    for (int i = 0; i < m->n_vars; i++) {
        if (strcmp(m->var_names[i], name) == 0) return i;
    }
    if (m->n_vars >= MWW_MAX_VARS) return -1;
    int id = m->n_vars++;
    snprintf(m->var_names[id], sizeof(m->var_names[id]), "%s", name);
    m->var_bytes[id] = 0;
    return id;
}

static int tfl_elem_size(int type) {
    switch (type) {
        case TFL_INT8:
        case TFL_UINT8:
        case TFL_BOOL:    return 1;
        case TFL_INT16:
        case TFL_FLOAT16: return 2;
        case TFL_FLOAT32:
        case TFL_INT32:   return 4;
        case TFL_INT64:   return 8;
        default:          return 0;
    }
}

#define MWW_MAX_NUMEL      (1 << 24)
#define MWW_MAX_CONV_DIM   65536
#define MWW_MAX_STRIDE     64
#define MWW_MAX_ZP         32767

/* Readable bytes behind a tensor: its const data, or its arena slot (0 if unallocated). */
static int64_t tfl_tensor_bytes(const TFLTensorDesc *td) {
    if (td->is_const) return (int64_t)td->const_bytes;
    if (td->type == TFL_RESOURCE || td->numel <= 0 || td->elem_size <= 0) return 0;
    return (int64_t)td->numel * td->elem_size;
}

static int tfl_is_q8(const TFLTensorDesc *t) {
    return t->type == TFL_INT8 || t->type == TFL_UINT8;
}

static int tfl_scale_ok(float s) {
    return isfinite(s) && s > 0.0f;
}

/* Weight zero point / scale of output channel oc (per-channel or per-tensor). */
static inline int32_t tfl_w_zp(const TFLTensorDesc *tw, int oc) {
    return tw->n_scales > 1 ? tw->zero_points[oc] : tw->zero_points[0];
}

static inline float tfl_w_sc(const TFLTensorDesc *tw, int oc) {
    return tw->n_scales > 1 ? tw->scales[oc] : tw->scales[0];
}

/* Largest |q - zp| over the quantized range ([-128, 127] for int8, [0, 255] for uint8). */
static int64_t tfl_q_span(int type, int32_t zp) {
    int64_t lo = (type == TFL_UINT8) ? 0 : -128;
    int64_t hi = (type == TFL_UINT8) ? 255 : 127;
    int64_t a = (int64_t)zp - lo;
    int64_t b = hi - (int64_t)zp;
    if (a < 0) a = -a;
    if (b < 0) b = -b;
    return a > b ? a : b;
}

/* Kernels accumulate in int32: bias + taps * |x - x_zp| * |w - w_zp| (and the NEON
 * zero-point split, at most twice that) must fit, or the model is rejected. */
static int tfl_acc_fits(const TFLTensorDesc *tin, const TFLTensorDesc *tw, const TFLTensorDesc *tb,
                        int out_c, int64_t taps) {
    int per_ch = (tw->n_scales > 1);
    if (tw->n_scales < 1 || (per_ch && tw->n_scales != out_c)) return 0;
    if (tin->n_scales < 1 || !tfl_scale_ok(tin->scales[0])) return 0;
    int64_t wmax = 0;
    for (int oc = 0; oc < (per_ch ? out_c : 1); oc++) {
        if (!isfinite(tw->scales[oc])) return 0;
        int64_t s = tfl_q_span(tw->type, tw->zero_points[oc]);
        if (s > wmax) wmax = s;
    }
    int64_t bmax = 0;
    if (tb) {
        if (!tb->is_const || tb->type != TFL_INT32 || tfl_tensor_bytes(tb) < 4 * (int64_t)out_c ||
            ((uintptr_t)tb->const_data & 3u) != 0) {
            return 0;
        }
        const int32_t *bp = (const int32_t *)tb->const_data;
        for (int oc = 0; oc < out_c; oc++) {
            int64_t v = bp[oc] < 0 ? -(int64_t)bp[oc] : (int64_t)bp[oc];
            if (v > bmax) bmax = v;
        }
    }
    return bmax + 2 * taps * tfl_q_span(tin->type, tin->zero_points[0]) * wmax <= INT32_MAX;
}

/* Check that every tensor an op's kernel touches exists and is large enough for the
 * exact index ranges that kernel uses. Runs before any parse-time use of the op. */
static int tfl_validate_op(const MWWModel *m, const TFLSubgraph *sg, const TFLOpDesc *od) {
#define T(i) (&sg->tensors[(i)])
    for (int k = 0; k < od->n_out; k++) {
        if (od->outs[k] >= 0 && T(od->outs[k])->is_const) return -1;
    }
    switch (od->opcode) {
        case TFL_OP_CONV_2D:
        case TFL_OP_DEPTHWISE_CONV: {
            if (od->n_in < 2 || od->n_out < 1 || od->ins[0] < 0 || od->ins[1] < 0 || od->outs[0] < 0) return -1;
            const TFLTensorDesc *tin = T(od->ins[0]), *tw = T(od->ins[1]), *tout = T(od->outs[0]);
            const TFLTensorDesc *tb = (od->n_in >= 3 && od->ins[2] >= 0) ? T(od->ins[2]) : NULL;
            if (tin->ndim != 4 || tw->ndim != 4 || tout->ndim != 4) return -1;
            if (!tfl_is_q8(tin) || !tfl_is_q8(tout) || tw->type != TFL_INT8) return -1;
            for (int d = 0; d < 4; d++) {
                if (tin->dims[d] < 1 || tin->dims[d] > MWW_MAX_CONV_DIM ||
                    tw->dims[d] < 1 || tw->dims[d] > MWW_MAX_CONV_DIM ||
                    tout->dims[d] < 1 || tout->dims[d] > MWW_MAX_CONV_DIM) return -1;
            }
            if (od->stride_h < 1 || od->stride_h > MWW_MAX_STRIDE ||
                od->stride_w < 1 || od->stride_w > MWW_MAX_STRIDE ||
                od->dilation_h < 1 || od->dilation_h > MWW_MAX_STRIDE ||
                od->dilation_w < 1 || od->dilation_w > MWW_MAX_STRIDE) return -1;
            int dw = (od->opcode == TFL_OP_DEPTHWISE_CONV);
            int in_c = tin->dims[3], kh = tw->dims[1], kw = tw->dims[2];
            int out_c = dw ? tw->dims[3] : tw->dims[0];
            if (out_c > MWW_MAX_Q_CH || tout->dims[0] != tin->dims[0] || tout->dims[3] != out_c) return -1;
            int64_t w_need, taps;
            if (dw) {
                if (od->depth_mult < 1 || od->depth_mult > MWW_MAX_Q_CH ||
                    (int64_t)in_c * od->depth_mult != out_c) return -1;
                w_need = (int64_t)kh * kw * out_c;
                taps = (int64_t)kh * kw;
            } else {
                if (tw->dims[3] != in_c) return -1;
                w_need = (int64_t)out_c * kh * kw * in_c;
                taps = (int64_t)kh * kw * in_c;
            }
            if (tfl_tensor_bytes(tw) < w_need) return -1;
            if (tout->n_scales < 1 || !tfl_scale_ok(tout->scales[0])) return -1;
            return tfl_acc_fits(tin, tw, tb, out_c, taps) ? 0 : -1;
        }
        case TFL_OP_FULLY_CONNECTED: {
            if (od->n_in < 2 || od->n_out < 1 || od->ins[0] < 0 || od->ins[1] < 0 || od->outs[0] < 0) return -1;
            const TFLTensorDesc *tin = T(od->ins[0]), *tw = T(od->ins[1]), *tout = T(od->outs[0]);
            const TFLTensorDesc *tb = (od->n_in >= 3 && od->ins[2] >= 0) ? T(od->ins[2]) : NULL;
            if (tw->ndim != 2 || tw->type != TFL_INT8 || !tfl_is_q8(tin) || !tfl_is_q8(tout)) return -1;
            int out_c = tw->dims[0], in_c = tw->dims[1];
            if (out_c < 1 || out_c > MWW_MAX_Q_CH || in_c < 1) return -1;
            int64_t batch = tin->numel / in_c;
            if (tfl_tensor_bytes(tw) < (int64_t)out_c * in_c ||
                tfl_tensor_bytes(tin) < batch * in_c ||
                tfl_tensor_bytes(tout) < batch * out_c) return -1;
            if (tout->n_scales < 1 || !tfl_scale_ok(tout->scales[0])) return -1;
            return tfl_acc_fits(tin, tw, tb, out_c, in_c) ? 0 : -1;
        }
        case TFL_OP_LOGISTIC:
        case TFL_OP_QUANTIZE: {
            if (od->n_in < 1 || od->n_out < 1 || od->ins[0] < 0 || od->outs[0] < 0) return -1;
            const TFLTensorDesc *tin = T(od->ins[0]), *tout = T(od->outs[0]);
            if (!tfl_is_q8(tin) || !tfl_is_q8(tout)) return -1;
            if (tin->n_scales < 1 || !tfl_scale_ok(tin->scales[0])) return -1;
            if (tout->n_scales < 1 || !tfl_scale_ok(tout->scales[0])) return -1;
            return (tfl_tensor_bytes(tin) >= tin->numel && tfl_tensor_bytes(tout) >= tin->numel) ? 0 : -1;
        }
        case TFL_OP_RESHAPE: {
            if (od->n_in < 1 || od->n_out < 1 || od->ins[0] < 0 || od->outs[0] < 0) return -1;
            const TFLTensorDesc *tin = T(od->ins[0]), *tout = T(od->outs[0]);
            int64_t need = (int64_t)tin->numel * tin->elem_size;
            return (tfl_tensor_bytes(tin) >= need && tfl_tensor_bytes(tout) >= need) ? 0 : -1;
        }
        case TFL_OP_CONCAT: {
            if (od->n_in < 1 || od->n_out < 1 || od->outs[0] < 0) return -1;
            const TFLTensorDesc *tout = T(od->outs[0]);
            int axis = od->axis;
            if (axis < 0) axis += tout->ndim;
            if (tout->ndim < 1 || axis < 0 || axis >= tout->ndim) return -1;
            int64_t sum = 0;
            for (int i = 0; i < od->n_in; i++) {
                if (od->ins[i] < 0) return -1;
                const TFLTensorDesc *tin = T(od->ins[i]);
                if (tin->ndim != tout->ndim || tin->elem_size != tout->elem_size) return -1;
                for (int d = 0; d < tout->ndim; d++) {
                    if (d != axis && tin->dims[d] != tout->dims[d]) return -1;
                }
                sum += tin->dims[axis];
            }
            return sum == tout->dims[axis] ? 0 : -1;
        }
        case TFL_OP_SPLIT_V: {
            if (od->n_in < 3 || od->n_out < 1 || od->ins[0] < 0 || od->ins[1] < 0 || od->ins[2] < 0) return -1;
            const TFLTensorDesc *tin = T(od->ins[0]);
            if (tin->ndim < 1 || tfl_tensor_bytes(T(od->ins[1])) < 4 * (int64_t)od->n_out ||
                tfl_tensor_bytes(T(od->ins[2])) < 4) return -1;
            for (int i = 0; i < od->n_out; i++) {
                if (od->outs[i] < 0 || T(od->outs[i])->elem_size != tin->elem_size) return -1;
            }
            return 0;
        }
        case TFL_OP_STRIDED_SLICE: {
            if (od->n_in < 4 || od->n_out < 1 || od->outs[0] < 0) return -1;
            for (int i = 0; i < 4; i++) {
                if (od->ins[i] < 0) return -1;
            }
            const TFLTensorDesc *tin = T(od->ins[0]), *tout = T(od->outs[0]);
            if (tin->ndim < 1 || tout->elem_size != tin->elem_size) return -1;
            for (int i = 1; i < 4; i++) {
                const TFLTensorDesc *tp = T(od->ins[i]);
                if (tp->type != TFL_INT32 || tfl_tensor_bytes(tp) < 4 * (int64_t)tin->ndim) return -1;
                if (tp->is_const && ((uintptr_t)tp->const_data & 3u) != 0) return -1;
            }
            return 0;
        }
        case TFL_OP_READ_VARIABLE:
            return (od->n_in >= 1 && od->n_out >= 1 && od->ins[0] >= 0 && od->outs[0] >= 0) ? 0 : -1;
        case TFL_OP_ASSIGN_VARIABLE:
            return (od->n_in >= 2 && od->ins[0] >= 0 && od->ins[1] >= 0) ? 0 : -1;
        case TFL_OP_VAR_HANDLE:
            return (od->n_out >= 1 && od->outs[0] >= 0) ? 0 : -1;
        case TFL_OP_CALL_ONCE:
            return (od->init_subgraph_idx >= 0 && od->init_subgraph_idx < m->n_subgraphs) ? 0 : -1;
        default:
            return -1;
    }
#undef T
}

/* Output channels that get precomputed fast-conv tables (0 = none). */
static int tfl_eff_channels(const TFLSubgraph *sg, const TFLOpDesc *od) {
    if (od->n_in < 2 || od->n_out < 1 || od->ins[1] < 0) return 0;
    const TFLTensorDesc *tw = &sg->tensors[od->ins[1]];
    if (!tw->is_const || tw->type != TFL_INT8) return 0;
    int c = 0;
    if (od->opcode == TFL_OP_CONV_2D) c = tw->dims[0];
    else if (od->opcode == TFL_OP_DEPTHWISE_CONV && od->depth_mult == 1) c = tw->dims[3];
    return (c >= 1 && c <= MWW_MAX_Q_CH) ? c : 0;
}

/* Allocate q_pool with exactly the parsed scale/zero-point counts (each <= MWW_MAX_Q_CH, at
 * most MWW_MAX_SUBGRAPHS * MWW_MAX_TENSORS tensors, so no size_t overflow) plus the fast-conv
 * tables, then copy the quantization vectors out of the FlatBuffer. */
static int mww_model_fill_quant(MWWModel *m, FBuf *f) {
    static const float no_scale[1];
    static const int32_t no_zp[1];
    size_t q_total = 0, e_total = 0;
    for (int s = 0; s < m->n_subgraphs; s++) {
        const TFLSubgraph *sg = &m->subgraphs[s];
        for (int i = 0; i < sg->n_tensors; i++) q_total += (size_t)sg->tensors[i].n_scales;
        for (int o = 0; o < sg->n_ops; o++) e_total += (size_t)tfl_eff_channels(sg, &sg->ops[o]);
    }
    if (q_total + e_total > 0) {
        m->q_pool = calloc(2u * (q_total + e_total), sizeof(uint32_t));
        if (!m->q_pool) return -1;
    }
    float *sc = (float *)m->q_pool;
    int32_t *zp = sc ? (int32_t *)(void *)(sc + q_total) : NULL;
    float *esc = zp ? (float *)(void *)(zp + q_total) : NULL;
    int32_t *ebias = esc ? (int32_t *)(void *)(esc + e_total) : NULL;
    for (int s = 0; s < m->n_subgraphs; s++) {
        TFLSubgraph *sg = &m->subgraphs[s];
        for (int i = 0; i < sg->n_tensors; i++) {
            TFLTensorDesc *td = &sg->tensors[i];
            if (td->n_scales == 0) {
                td->scales = no_scale;
                td->zero_points = no_zp;
                continue;
            }
            for (uint32_t k = 0; k < (uint32_t)td->n_scales; k++) {
                sc[k] = fb_f32(f, td->q_sp + 4u * k);
                int64_t z = (k < td->q_zn) ? fb_i64(f, td->q_zp + 8u * k) : 0;
                if (z < -MWW_MAX_ZP - 1 || z > MWW_MAX_ZP) return -1;
                zp[k] = (int32_t)z;
            }
            td->scales = sc;
            td->zero_points = zp;
            sc += td->n_scales;
            zp += td->n_scales;
        }
        for (int o = 0; o < sg->n_ops; o++) {
            int c = tfl_eff_channels(sg, &sg->ops[o]);
            if (c == 0) continue;
            sg->ops[o].eff_scale = esc;
            sg->ops[o].eff_bias = ebias;
            esc += c;
            ebias += c;
        }
    }
    return f->bad ? -1 : 0;
}

/* Fast-conv requant scales (io * w_scale per channel); 0 if any weight zero point is non-zero. */
static int tfl_eff_scales(TFLOpDesc *od, const TFLTensorDesc *tin, const TFLTensorDesc *tw,
                          const TFLTensorDesc *tout, int out_c) {
    for (int oc = 0; oc < out_c; oc++) {
        if (tfl_w_zp(tw, oc) != 0) return 0;
    }
    float io = tin->scales[0] / tout->scales[0];
    for (int oc = 0; oc < out_c; oc++) od->eff_scale[oc] = io * tfl_w_sc(tw, oc);
    return 1;
}

static int mww_model_parse(MWWModel *m, const uint8_t *data, size_t size) {
    if (!data || size < 16 || size > 0x7FFFFFFFu || memcmp(data + 4, "TFL3", 4) != 0) {
        fprintf(stderr, "mww_tflite: invalid TFLite FlatBuffer magic\n");
        return -1;
    }
    m->data = data;
    m->size = size;
    FBuf fbuf = { data, size, 0 };
    FBuf *f = &fbuf;

    uint32_t root = fb_deref(f, 0);
    if (f->bad) {
        fprintf(stderr, "mww_tflite: truncated FlatBuffer root\n");
        return -1;
    }

    /* Operator codes */
    uint32_t oc_ptr = 0, n_oc = 0;
    fb_vec(f, root, 1, 4u, &oc_ptr, &n_oc);
    if (n_oc > MWW_MAX_OPCODES) {
        fprintf(stderr, "mww_tflite: too many opcodes (%u)\n", n_oc);
        return -1;
    }
    m->n_opcodes = (int)n_oc;
    for (uint32_t i = 0; i < n_oc; i++) {
        uint32_t oc = fb_tbl_at(f, oc_ptr, i);
        int dep = fb_u8_opt(f, oc, 0, 0);
        int ext = (int)fb_i32_opt(f, oc, 3, 0);
        m->opcodes[i] = ext ? ext : dep;
    }

    /* Buffers table */
    uint32_t bufs_ptr = 0, n_bufs = 0;
    fb_vec(f, root, 4, 4u, &bufs_ptr, &n_bufs);

    /* Subgraphs */
    uint32_t sgs_ptr = 0, n_sgs = 0;
    fb_vec(f, root, 2, 4u, &sgs_ptr, &n_sgs);
    if (f->bad) goto malformed;
    if (n_sgs == 0 || n_sgs > MWW_MAX_SUBGRAPHS) {
        fprintf(stderr, "mww_tflite: unsupported subgraph count (%u)\n", n_sgs);
        return -1;
    }
    m->n_subgraphs = (int)n_sgs;

    for (uint32_t s = 0; s < n_sgs; s++) {
        TFLSubgraph *sg = &m->subgraphs[s];
        uint32_t sg_tbl = fb_tbl_at(f, sgs_ptr, s);

        /* Tensors */
        uint32_t ts_ptr = 0, n_ts = 0;
        fb_vec(f, sg_tbl, 0, 4u, &ts_ptr, &n_ts);
        if (n_ts > MWW_MAX_TENSORS) {
            fprintf(stderr, "mww_tflite: too many tensors (%u)\n", n_ts);
            return -1;
        }
        sg->n_tensors = (int)n_ts;
        size_t arena = 0;

        for (uint32_t i = 0; i < n_ts; i++) {
            TFLTensorDesc *td = &sg->tensors[i];
            uint32_t t_tbl = fb_tbl_at(f, ts_ptr, i);

            uint32_t sh_ptr = 0, sh_len = 0;
            fb_vec(f, t_tbl, 0, 4u, &sh_ptr, &sh_len);
            if (sh_len > MWW_MAX_DIMS) {
                fprintf(stderr, "mww_tflite: tensor rank %u unsupported\n", sh_len);
                return -1;
            }
            td->ndim = (int)sh_len;
            int64_t numel = (td->ndim > 0) ? 1 : 0;
            for (int d = 0; d < td->ndim; d++) {
                td->dims[d] = fb_i32(f, sh_ptr + 4u * (uint32_t)d);
                if (td->dims[d] < 0) goto malformed;
                numel *= td->dims[d];
                if (numel > MWW_MAX_NUMEL) goto malformed;
            }
            td->numel = (int)numel;

            uint32_t f_tp = fb_field_off(f, t_tbl, 1, 1u);
            td->type = f_tp ? (int)fb_u8(f, f_tp) : TFL_FLOAT32;
            td->elem_size = tfl_elem_size(td->type);

            uint32_t f_buf = fb_field_off(f, t_tbl, 2, 4u);
            uint32_t bi = f_buf ? fb_u32(f, f_buf) : 0u;
            if (bi < n_bufs) {
                uint32_t b_tbl = fb_tbl_at(f, bufs_ptr, bi);
                uint32_t bp = 0, bn = 0;
                fb_vec(f, b_tbl, 0, 1u, &bp, &bn);
                if (bn > 0) {
                    td->is_const = 1;
                    td->const_data = data + bp;
                    td->const_bytes = bn;
                    /* Weights/biases are read in place: require full size and natural alignment. */
                    uintptr_t align = td->elem_size >= 4 ? 4u : (uintptr_t)(td->elem_size > 0 ? td->elem_size : 1);
                    if ((int64_t)bn < numel * td->elem_size || ((uintptr_t)td->const_data & (align - 1u)) != 0) {
                        fprintf(stderr, "mww_tflite: tensor %u buffer too small or misaligned\n", i);
                        return -1;
                    }
                }
            }

            /* Quantization parameters (values are copied by mww_model_fill_quant) */
            uint32_t f_qp = fb_field_off(f, t_tbl, 4, 4u);
            if (f_qp) {
                uint32_t q_tbl = fb_deref(f, f_qp);
                uint32_t sn = 0;
                fb_vec(f, q_tbl, 2, 4u, &td->q_sp, &sn);
                fb_vec(f, q_tbl, 3, 8u, &td->q_zp, &td->q_zn);
                uint32_t f_qd = fb_field_off(f, q_tbl, 5, 4u);
                td->quant_dim = f_qd ? fb_i32(f, f_qd) : 0;
                if (sn > MWW_MAX_Q_CH) {
                    fprintf(stderr, "mww_tflite: too many quant channels (%u)\n", sn);
                    return -1;
                }
                td->n_scales = (int)sn;
            }

            /* Arena allocation for non-const activation tensors */
            if (!td->is_const && td->type != TFL_RESOURCE && td->numel > 0 && td->elem_size > 0) {
                arena = (arena + 15u) & ~(size_t)15u;
                td->arena_offset = arena;
                arena += (size_t)td->numel * (size_t)td->elem_size;
                if (arena > 1024u * 1024u) {
                    fprintf(stderr, "mww_tflite: arena too large (%zu)\n", arena);
                    return -1;
                }
            }
            if (f->bad) goto malformed;
        }
        sg->arena_bytes = (arena + 15u) & ~(size_t)15u;

        /* Subgraph inputs/outputs */
        uint32_t ins_ptr = 0, n_ins = 0;
        fb_vec(f, sg_tbl, 1, 4u, &ins_ptr, &n_ins);
        sg->input_tensor = (n_ins > 0) ? fb_i32(f, ins_ptr) : -1;

        uint32_t outs_ptr = 0, n_outs = 0;
        fb_vec(f, sg_tbl, 2, 4u, &outs_ptr, &n_outs);
        sg->output_tensor = (n_outs > 0) ? fb_i32(f, outs_ptr) : -1;
        if (sg->input_tensor < -1 || sg->input_tensor >= sg->n_tensors ||
            sg->output_tensor < -1 || sg->output_tensor >= sg->n_tensors) goto malformed;

        /* Operators */
        uint32_t ops_ptr = 0, n_ops = 0;
        fb_vec(f, sg_tbl, 3, 4u, &ops_ptr, &n_ops);
        if (n_ops > MWW_MAX_OPS) {
            fprintf(stderr, "mww_tflite: too many ops (%u)\n", n_ops);
            return -1;
        }
        sg->n_ops = (int)n_ops;

        for (uint32_t o = 0; o < n_ops; o++) {
            TFLOpDesc *od = &sg->ops[o];
            uint32_t op_tbl = fb_tbl_at(f, ops_ptr, o);
            uint32_t f_oci = fb_field_off(f, op_tbl, 0, 4u);
            uint32_t oci = f_oci ? fb_u32(f, f_oci) : 0u;
            od->opcode = (oci < n_oc) ? m->opcodes[oci] : -1;

            /* Every tensor index must be -1 (optional) or name a tensor of this subgraph. */
            uint32_t ip = 0, in_n = 0;
            fb_vec(f, op_tbl, 1, 4u, &ip, &in_n);
            uint32_t op_p = 0, out_n = 0;
            fb_vec(f, op_tbl, 2, 4u, &op_p, &out_n);
            if (in_n > MWW_MAX_OP_IO || out_n > MWW_MAX_OP_IO) {
                fprintf(stderr, "mww_tflite: op %u has too many inputs/outputs\n", o);
                return -1;
            }
            od->n_in = (int)in_n;
            od->n_out = (int)out_n;
            for (int k = 0; k < od->n_in; k++) {
                od->ins[k] = fb_i32(f, ip + 4u * (uint32_t)k);
                if (od->ins[k] < -1 || od->ins[k] >= sg->n_tensors) goto malformed;
            }
            for (int k = 0; k < od->n_out; k++) {
                od->outs[k] = fb_i32(f, op_p + 4u * (uint32_t)k);
                if (od->outs[k] < -1 || od->outs[k] >= sg->n_tensors) goto malformed;
            }

            od->stride_h = 1; od->stride_w = 1;
            od->dilation_h = 1; od->dilation_w = 1;
            od->depth_mult = 1;
            od->var_id = -1;

            uint32_t f_bo = fb_field_off(f, op_tbl, 4, 4u);
            if (f_bo) {
                uint32_t bo = fb_deref(f, f_bo);
                if (f->bad) goto malformed;
                switch (od->opcode) {
                    case TFL_OP_CONV_2D:
                        od->pad        = fb_u8_opt(f, bo, 0, 0);
                        od->stride_w   = fb_i32_opt(f, bo, 1, 1);
                        od->stride_h   = fb_i32_opt(f, bo, 2, 1);
                        od->act        = fb_u8_opt(f, bo, 3, 0);
                        od->dilation_w = fb_i32_opt(f, bo, 4, 1);
                        od->dilation_h = fb_i32_opt(f, bo, 5, 1);
                        break;
                    case TFL_OP_DEPTHWISE_CONV:
                        od->pad        = fb_u8_opt(f, bo, 0, 0);
                        od->stride_w   = fb_i32_opt(f, bo, 1, 1);
                        od->stride_h   = fb_i32_opt(f, bo, 2, 1);
                        od->depth_mult = fb_i32_opt(f, bo, 3, 1);
                        od->act        = fb_u8_opt(f, bo, 4, 0);
                        od->dilation_w = fb_i32_opt(f, bo, 5, 1);
                        od->dilation_h = fb_i32_opt(f, bo, 6, 1);
                        break;
                    case TFL_OP_CONCAT:
                        od->axis = fb_i32_opt(f, bo, 0, 0);
                        od->act  = fb_u8_opt(f, bo, 1, 0);
                        break;
                    case TFL_OP_STRIDED_SLICE:
                        od->begin_mask       = fb_i32_opt(f, bo, 0, 0);
                        od->end_mask         = fb_i32_opt(f, bo, 1, 0);
                        od->shrink_axis_mask = fb_i32_opt(f, bo, 4, 0);
                        break;
                    case TFL_OP_FULLY_CONNECTED:
                        od->act = fb_u8_opt(f, bo, 0, 0);
                        break;
                    case TFL_OP_CALL_ONCE:
                        od->init_subgraph_idx = fb_i32_opt(f, bo, 0, 0);
                        break;
                    case TFL_OP_VAR_HANDLE: {
                        char c_name[48], s_name[48], full[96];
                        fb_str(f, bo, 0, c_name, sizeof(c_name));
                        fb_str(f, bo, 1, s_name, sizeof(s_name));
                        snprintf(full, sizeof(full), "%s/%s", c_name, s_name);
                        od->var_id = mww_model_find_or_add_var(m, full);
                        break;
                    }
                    default:
                        break;
                }
            }
            if (f->bad) goto malformed;
        }
    }
    if (f->bad || mww_model_fill_quant(m, f) != 0) goto malformed;
    for (int s = 0; s < m->n_subgraphs; s++) {
        const TFLSubgraph *sg = &m->subgraphs[s];
        for (int o = 0; o < sg->n_ops; o++) {
            if (tfl_validate_op(m, sg, &sg->ops[o]) != 0) {
                fprintf(stderr, "mww_tflite: unsupported or inconsistent op %d (opcode %d)\n", o, sg->ops[o].opcode);
                return -1;
            }
        }
    }

    /* Determine variable buffer sizes + pre-resolve var_ids & precompute Conv2D/DWConv eff tables */
    for (int s = 0; s < m->n_subgraphs; s++) {
        TFLSubgraph *sg = &m->subgraphs[s];
        int res_to_var[MWW_MAX_TENSORS];
        for (int i = 0; i < MWW_MAX_TENSORS; i++) res_to_var[i] = -1;
        for (int o = 0; o < sg->n_ops; o++) {
            TFLOpDesc *od = &sg->ops[o];
            od->resolved_var_id = -1;
            if (od->opcode == TFL_OP_VAR_HANDLE && od->n_out >= 1) {
                int ri = od->outs[0];
                if (ri < 0 || ri >= sg->n_tensors || ri >= MWW_MAX_TENSORS) goto malformed;
                res_to_var[ri] = od->var_id;
            } else if (od->opcode == TFL_OP_ASSIGN_VARIABLE && od->n_in >= 2) {
                int vid = res_to_var[od->ins[0]];
                od->resolved_var_id = vid;
                if (vid >= 0) {
                    const TFLTensorDesc *val = &sg->tensors[od->ins[1]];
                    size_t nb = (size_t)val->numel * (size_t)val->elem_size;
                    if (nb > m->var_bytes[vid]) m->var_bytes[vid] = nb;
                }
            } else if (od->opcode == TFL_OP_READ_VARIABLE && od->n_in >= 1 && od->n_out >= 1) {
                int vid = res_to_var[od->ins[0]];
                od->resolved_var_id = vid;
                if (vid >= 0) {
                    const TFLTensorDesc *out = &sg->tensors[od->outs[0]];
                    size_t nb = (size_t)out->numel * (size_t)out->elem_size;
                    if (nb > m->var_bytes[vid]) m->var_bytes[vid] = nb;
                }
            } else if (tfl_eff_channels(sg, od) > 0) {
                int out_c = tfl_eff_channels(sg, od);
                const TFLTensorDesc *tin = &sg->tensors[od->ins[0]];
                const TFLTensorDesc *tw  = &sg->tensors[od->ins[1]];
                const TFLTensorDesc *tout = &sg->tensors[od->outs[0]];
                if (!tfl_eff_scales(od, tin, tw, tout, out_c)) continue;
                if (od->opcode == TFL_OP_DEPTHWISE_CONV) {
                    od->has_fast_conv = 1;
                    continue;
                }
                const TFLTensorDesc *tb = (od->n_in >= 3 && od->ins[2] >= 0) ? &sg->tensors[od->ins[2]] : NULL;
                const int8_t *wp = (const int8_t *)tw->const_data;
                const int32_t *bp = (tb && tb->is_const) ? (const int32_t *)tb->const_data : NULL;
                int dot_len = tw->dims[1] * tw->dims[2] * tw->dims[3];
                int no_m128 = 1;
                for (int oc = 0; oc < out_c; oc++) {
                    int32_t wsum = 0;
                    const int8_t *wrow = wp + oc * dot_len;
                    for (int k = 0; k < dot_len; k++) {
                        if (wrow[k] == -128) no_m128 = 0;
                        wsum += (int32_t)wrow[k];
                    }
                    od->eff_bias[oc] = (bp ? bp[oc] : 0) - tin->zero_points[0] * wsum;
                }
                od->has_fast_conv = no_m128;
            }
        }
    }

    size_t v_off = 0;
    for (int v = 0; v < m->n_vars; v++) {
        v_off = (v_off + 15u) & ~(size_t)15u;
        m->var_offsets[v] = v_off;
        v_off += m->var_bytes[v];
    }
    m->total_var_bytes = (v_off + 15u) & ~(size_t)15u;
    if (m->total_var_bytes > 256u * 1024u) {
        fprintf(stderr, "mww_tflite: var state too large (%zu)\n", m->total_var_bytes);
        return -1;
    }

    /* Extract SG0 input/output metadata */
    const TFLSubgraph *sg0 = &m->subgraphs[0];
    if (sg0->input_tensor < 0 || sg0->output_tensor < 0) {
        fprintf(stderr, "mww_tflite: missing input/output tensor\n");
        return -1;
    }
    const TFLTensorDesc *tin = &sg0->tensors[sg0->input_tensor];
    const TFLTensorDesc *tout = &sg0->tensors[sg0->output_tensor];
    m->input_stride = (tin->ndim >= 2) ? tin->dims[1] : 3;
    m->input_features = (tin->ndim >= 3) ? tin->dims[2] : 40;
    m->input_scale = (tin->n_scales > 0) ? tin->scales[0] : 0.10196078568696976f;
    m->input_zp = (tin->n_scales > 0) ? tin->zero_points[0] : -128;
    m->input_type = tin->type;
    m->output_scale = (tout->n_scales > 0) ? tout->scales[0] : (1.0f / 256.0f);
    m->output_zp = (tout->n_scales > 0) ? tout->zero_points[0] : 0;
    m->output_type = tout->type;
    if (m->input_features != MWW_CHANNELS || m->input_stride < 1 || m->input_stride > 8 ||
        tin->numel != m->input_stride * MWW_CHANNELS || tout->numel != 1 || tin->is_const ||
        (m->input_type != TFL_INT8 && m->input_type != TFL_UINT8) ||
        (m->output_type != TFL_INT8 && m->output_type != TFL_UINT8)) {
        fprintf(stderr, "mww_tflite: incompatible IO shape/type (stride=%d feat=%d out=%d)\n",
                m->input_stride, m->input_features, tout->numel);
        return -1;
    }

    /* Detect standard microWakeWord streaming prefix (ops 10..20) for bit-exact flush-probe caching.
     * Stage 1 (ops 10..14): READ_VAR(v0) -> CONCAT(v0,in) -> SLICE -> ASSIGN(v0) -> CONV2D(t1)
     *   Constant on zero-input flush steps k >= 2 when v0.dims[1] <= input_stride.
     * Stage 2 (ops 15..20): READ_VAR(v1) -> CONCAT(v1,t1) -> SLICE -> ASSIGN(v1) -> DWCONV -> CONV2D(t2)
     *   Constant on zero-input flush steps k >= 2 + v1.dims[1] (typically k >= 6). */
    m->flush_opt_ready = 0;
    if (sg0->n_ops >= 21 &&
        sg0->ops[10].opcode == TFL_OP_READ_VARIABLE &&
        sg0->ops[11].opcode == TFL_OP_CONCAT &&
        sg0->ops[12].opcode == TFL_OP_STRIDED_SLICE &&
        sg0->ops[13].opcode == TFL_OP_ASSIGN_VARIABLE &&
        sg0->ops[14].opcode == TFL_OP_CONV_2D &&
        sg0->ops[15].opcode == TFL_OP_READ_VARIABLE &&
        sg0->ops[16].opcode == TFL_OP_CONCAT &&
        sg0->ops[17].opcode == TFL_OP_STRIDED_SLICE &&
        sg0->ops[18].opcode == TFL_OP_ASSIGN_VARIABLE &&
        sg0->ops[19].opcode == TFL_OP_DEPTHWISE_CONV &&
        sg0->ops[20].opcode == TFL_OP_CONV_2D) {
        const TFLTensorDesc *v0_t = &sg0->tensors[sg0->ops[10].outs[0]];
        const TFLTensorDesc *c1_t = &sg0->tensors[sg0->ops[14].outs[0]];
        const TFLTensorDesc *v1_t = &sg0->tensors[sg0->ops[15].outs[0]];
        const TFLTensorDesc *c2_t = &sg0->tensors[sg0->ops[20].outs[0]];
        int c1_bytes = c1_t->numel * c1_t->elem_size;
        int c2_bytes = c2_t->numel * c2_t->elem_size;
        int v0_id = sg0->ops[10].resolved_var_id;
        int v1_id = sg0->ops[15].resolved_var_id;
        if (v0_id >= 0 && v0_id == sg0->ops[13].resolved_var_id &&
            v1_id >= 0 && v1_id == sg0->ops[18].resolved_var_id &&
            v0_t->ndim >= 2 && v0_t->dims[1] <= m->input_stride &&
            v1_t->ndim >= 2 && v1_t->dims[1] >= 1 &&
            c1_bytes > 0 && c1_bytes <= 64 &&
            c2_bytes > 0 && c2_bytes <= 128) {
            /* Verify no later op (>14) reads intermediate tensors of 10..13 or v0,
             * and no later op (>20) reads intermediate tensors of 15..19 or v1. */
            int ok = 1;
            for (int o = 15; o < sg0->n_ops && ok; o++) {
                const TFLOpDesc *op = &sg0->ops[o];
                if (op->resolved_var_id == v0_id) ok = 0;
                for (int i = 0; i < op->n_in; i++) {
                    int ti = op->ins[i];
                    if (ti == sg0->ops[10].outs[0] || ti == sg0->ops[11].outs[0] || ti == sg0->ops[12].outs[0]) ok = 0;
                }
            }
            for (int o = 21; o < sg0->n_ops && ok; o++) {
                const TFLOpDesc *op = &sg0->ops[o];
                if (op->resolved_var_id == v1_id) ok = 0;
                for (int i = 0; i < op->n_in; i++) {
                    int ti = op->ins[i];
                    if (ti == sg0->ops[14].outs[0] || ti == sg0->ops[15].outs[0] ||
                        ti == sg0->ops[16].outs[0] || ti == sg0->ops[17].outs[0] ||
                        ti == sg0->ops[19].outs[0]) ok = 0;
                }
            }
            if (ok) {
                m->flush_opt_ready = 1;
                m->flush_c1_start_op = 10;
                m->flush_c1_end_op = 14;
                m->flush_c1_tensor = sg0->ops[14].outs[0];
                m->flush_c1_bytes = c1_bytes;
                m->flush_c2_end_op = 20;
                m->flush_c2_tensor = sg0->ops[20].outs[0];
                m->flush_c2_bytes = c2_bytes;
                m->flush_c2_min_k = 2 + v1_t->dims[1]; /* 2 + 4 = 6 for alexa.tflite */
            }
        }
    }

    m->valid = 1;
    return 0;

malformed:
    fprintf(stderr, "mww_tflite: malformed FlatBuffer\n");
    return -1;
}

static void mww_model_free(MWWModel *m) {
    free(m->owned_buf);
    m->owned_buf = NULL;
    free(m->q_pool);
    m->q_pool = NULL;
    m->valid = 0;
}

/* Parse a heap-allocated .tflite buffer and take ownership of owned_buf (freed on error or mww_model_free). */
static int mww_model_load_owned_buffer(MWWModel *m, uint8_t *owned_buf, size_t len) {
    memset(m, 0, sizeof(*m));
    if (!owned_buf || len < 64u) {
        free(owned_buf);
        return -1;
    }
    m->owned_buf = owned_buf;
    if (mww_model_parse(m, owned_buf, len) != 0) {
        mww_model_free(m);
        return -1;
    }
    return 0;
}

/* Per-beam streaming interpreter instance (inline static storage avoids heap mallocs!) */
#define MWW_INLINE_ARENA_BYTES 16384u
#define MWW_INLINE_VAR_BYTES    4096u

typedef struct {
    const MWWModel *model;
    uint8_t *arena;        /* points to inline_arena unless model exceeds 16 KB */
    uint8_t *var_mem;      /* points to inline_vars unless model exceeds 4 KB */
    bool arena_heap;
    bool var_heap;
    int initialized_once;
    int flush_c1_valid;
    int flush_c2_valid;
    uint8_t flush_c1[64];
    uint8_t flush_c2[128];
    uint8_t inline_arena[MWW_INLINE_ARENA_BYTES];
    uint8_t inline_vars[MWW_INLINE_VAR_BYTES];
} MWWInstance;

static inline uint8_t *tfl_tensor_ptr(MWWInstance *inst, const TFLTensorDesc *td) {
    if (td->is_const) return (uint8_t *)td->const_data;
    return inst->arena + td->arena_offset;
}

static inline int32_t tfl_clamp_i32(int32_t v, int32_t lo, int32_t hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

/* Round to nearest; saturates at +-2^30 and maps NaN to 0 so a hostile scale cannot push
 * q + zero_point past int32 (identical to lrintf for every in-range value). */
static inline int32_t tfl_round_f32(float x) {
    if (!(x == x)) return 0;
    if (x > 1073741824.0f) x = 1073741824.0f;
    else if (x < -1073741824.0f) x = -1073741824.0f;
    return (int32_t)lrintf(x);
}

static inline void tfl_act_bounds(int act, int type, float out_scale, int32_t out_zp,
                                  int32_t *lo_out, int32_t *hi_out) {
    int32_t lo = (type == TFL_UINT8) ? 0 : -128;
    int32_t hi = (type == TFL_UINT8) ? 255 : 127;
    if (act == TFL_ACT_RELU) {
        if (out_zp > lo) lo = out_zp;
    } else if (act == TFL_ACT_RELU6) {
        if (out_zp > lo) lo = out_zp;
        int32_t six = out_zp + tfl_round_f32(6.0f / out_scale);
        if (six < hi) hi = six;
    } else if (act == TFL_ACT_RELU1) {
        int32_t m1 = out_zp + tfl_round_f32(-1.0f / out_scale);
        int32_t p1 = out_zp + tfl_round_f32(1.0f / out_scale);
        if (m1 > lo) lo = m1;
        if (p1 < hi) hi = p1;
    }
    *lo_out = lo;
    *hi_out = hi;
}

/* 4-channel NEON requantize + clamp -> 4 contiguous int8 outputs */
static inline void tfl_requant4_s8(const int32_t acc4[4], const float sc4[4], int32_t out_zp,
                                   int32_t act_lo, int32_t act_hi, int8_t dst[4]) {
#if MWW_HAVE_NEON && (defined(__aarch64__) || defined(__ARM_FEATURE_DIRECTED_ROUNDING))
    float32x4_t vf = vmulq_f32(vcvtq_f32_s32(vld1q_s32(acc4)), vld1q_f32(sc4));
    int32x4_t vq = vaddq_s32(vcvtnq_s32_f32(vf), vdupq_n_s32(out_zp));
    vq = vmaxq_s32(vq, vdupq_n_s32(act_lo));
    vq = vminq_s32(vq, vdupq_n_s32(act_hi));
    int16x4_t v16 = vmovn_s32(vq);
    int8x8_t v8 = vmovn_s16(vcombine_s16(v16, v16));
    uint32_t packed = vget_lane_u32(vreinterpret_u32_s8(v8), 0);
    memcpy(dst, &packed, 4);
#else
    for (int u = 0; u < 4; u++) {
        int32_t q = tfl_round_f32((float)acc4[u] * sc4[u]) + out_zp;
        dst[u] = (int8_t)tfl_clamp_i32(q, act_lo, act_hi);
    }
#endif
}

/* TFLite SAME padding (top/left share) for a strided, dilated kernel. */
static void tfl_same_pad(const TFLOpDesc *od, int kh, int kw, int in_h, int in_w, int out_h, int out_w,
                         int *pad_h, int *pad_w) {
    *pad_h = *pad_w = 0;
    if (od->pad != TFL_PAD_SAME) return;
    int need_h = (out_h - 1) * od->stride_h + (kh - 1) * od->dilation_h + 1 - in_h;
    int need_w = (out_w - 1) * od->stride_w + (kw - 1) * od->dilation_w + 1 - in_w;
    *pad_h = (need_h > 0) ? (need_h / 2) : 0;
    *pad_w = (need_w > 0) ? (need_w / 2) : 0;
}

/* Input/output quantization and activation clamp shared by the conv and FC kernels. */
typedef struct {
    int32_t in_zp, out_zp;
    float in_sc, out_sc;
    int32_t act_lo, act_hi;
} TFLQuantIO;

static TFLQuantIO tfl_quant_io(const TFLTensorDesc *tin, const TFLTensorDesc *tout, int act) {
    TFLQuantIO q;
    q.in_zp = tin->zero_points[0];
    q.in_sc = tin->scales[0];
    q.out_zp = tout->zero_points[0];
    q.out_sc = tout->scales[0];
    tfl_act_bounds(act, tout->type, q.out_sc, q.out_zp, &q.act_lo, &q.act_hi);
    return q;
}

static int mww_run_subgraph_ex(MWWInstance *inst, int sg_idx, int flush_step);

static void tfl_op_concat(MWWInstance *inst, const TFLSubgraph *sg, const TFLOpDesc *od) {
    const TFLTensorDesc *tout = &sg->tensors[od->outs[0]];
    uint8_t *out_p = tfl_tensor_ptr(inst, tout);
    int axis = od->axis;
    if (axis < 0) axis += tout->ndim;

    int outer = 1;
    for (int d = 0; d < axis; d++) outer *= tout->dims[d];
    int inner = tout->elem_size;
    for (int d = axis + 1; d < tout->ndim; d++) inner *= tout->dims[d];
    int out_axis_bytes = tout->dims[axis] * inner;

    int dst_axis_off = 0;
    for (int i = 0; i < od->n_in; i++) {
        const TFLTensorDesc *tin = &sg->tensors[od->ins[i]];
        const uint8_t *in_p = tfl_tensor_ptr(inst, tin);
        int in_axis_bytes = tin->dims[axis] * inner;
        for (int o = 0; o < outer; o++) {
            memcpy(out_p + (size_t)o * (size_t)out_axis_bytes + (size_t)dst_axis_off,
                   in_p + (size_t)o * (size_t)in_axis_bytes,
                   (size_t)in_axis_bytes);
        }
        dst_axis_off += in_axis_bytes;
    }
}

static void tfl_op_split_v(MWWInstance *inst, const TFLSubgraph *sg, const TFLOpDesc *od) {
    if (od->n_in < 3 || od->n_out < 1) return;
    const TFLTensorDesc *tin = &sg->tensors[od->ins[0]];
    const TFLTensorDesc *tsplits = &sg->tensors[od->ins[1]];
    const TFLTensorDesc *taxis = &sg->tensors[od->ins[2]];
    const uint8_t *in_p = tfl_tensor_ptr(inst, tin);
    const uint8_t *sp_p = tfl_tensor_ptr(inst, tsplits);
    const uint8_t *ax_p = tfl_tensor_ptr(inst, taxis);

    int32_t axis = 0;
    memcpy(&axis, ax_p, sizeof(axis));
    if (axis < 0) axis += tin->ndim;
    if (axis < 0 || axis >= tin->ndim) return;

    int outer = 1;
    for (int d = 0; d < axis; d++) outer *= tin->dims[d];
    int inner = tin->elem_size;
    for (int d = axis + 1; d < tin->ndim; d++) inner *= tin->dims[d];
    int in_axis_bytes = tin->dims[axis] * inner;

    int splits[MWW_MAX_OP_IO];
    int infer_idx = -1;
    int64_t known_sum = 0;
    for (int i = 0; i < od->n_out; i++) {
        int32_t sv = 0;
        memcpy(&sv, sp_p + (size_t)i * 4u, sizeof(sv));
        splits[i] = (int)sv;
        if (splits[i] == -1) infer_idx = i;
        else known_sum += splits[i];
    }
    if (infer_idx >= 0) {
        int64_t rest = (int64_t)tin->dims[axis] - known_sum;
        if (rest < 0 || rest > tin->dims[axis]) return;
        splits[infer_idx] = (int)rest;
    }
    /* Split sizes are tensor data: reject any set that would read or write out of bounds. */
    int64_t total = 0;
    for (int i = 0; i < od->n_out; i++) {
        if (splits[i] < 0) return;
        total += splits[i];
        if ((int64_t)outer * splits[i] * inner > tfl_tensor_bytes(&sg->tensors[od->outs[i]])) return;
    }
    if (total > tin->dims[axis]) return;

    int src_axis_off = 0;
    for (int i = 0; i < od->n_out; i++) {
        const TFLTensorDesc *tout = &sg->tensors[od->outs[i]];
        uint8_t *out_p = tfl_tensor_ptr(inst, tout);
        int out_axis_bytes = splits[i] * inner;
        if (out_axis_bytes <= 0) continue;
        for (int o = 0; o < outer; o++) {
            memcpy(out_p + (size_t)o * (size_t)out_axis_bytes,
                   in_p + (size_t)o * (size_t)in_axis_bytes + (size_t)src_axis_off,
                   (size_t)out_axis_bytes);
        }
        src_axis_off += out_axis_bytes;
    }
}

static void tfl_op_strided_slice(MWWInstance *inst, const TFLSubgraph *sg, const TFLOpDesc *od) {
    const TFLTensorDesc *tin = &sg->tensors[od->ins[0]];
    const TFLTensorDesc *tbeg = &sg->tensors[od->ins[1]];
    const TFLTensorDesc *tend = &sg->tensors[od->ins[2]];
    const TFLTensorDesc *tstr = &sg->tensors[od->ins[3]];
    const TFLTensorDesc *tout = &sg->tensors[od->outs[0]];

    const int32_t *beg_v = (const int32_t *)tfl_tensor_ptr(inst, tbeg);
    const int32_t *end_v = (const int32_t *)tfl_tensor_ptr(inst, tend);
    const int32_t *str_v = (const int32_t *)tfl_tensor_ptr(inst, tstr);

    int nd = tin->ndim;
    int b[4] = {0, 0, 0, 0};
    int e[4] = {1, 1, 1, 1};
    int st[4] = {1, 1, 1, 1};
    int idims[4] = {1, 1, 1, 1};

    for (int d = 0; d < nd; d++) {
        int dim = tin->dims[d];
        idims[d] = dim;
        st[d] = str_v[d];
        if (od->begin_mask & (1 << d)) {
            b[d] = 0;
        } else {
            b[d] = beg_v[d];
            if (b[d] < 0) b[d] += dim;
            if (b[d] < 0) b[d] = 0;
            if (b[d] > dim) b[d] = dim;
        }
        if (od->shrink_axis_mask & (1 << d)) {
            e[d] = b[d] + 1;
        } else if (od->end_mask & (1 << d)) {
            e[d] = dim;
        } else {
            e[d] = end_v[d];
            if (e[d] < 0) e[d] += dim;
            if (e[d] < 0) e[d] = 0;
            if (e[d] > dim) e[d] = dim;
        }
    }

    /* Begin/end/strides are tensor data: require positive strides, in-range ends, and an
     * output that fits; strides above the dim are equivalent to the dim. */
    int64_t count = 1;
    for (int d = 0; d < 4; d++) {
        if (st[d] < 1 || e[d] > idims[d]) return;
        if (st[d] > idims[d]) st[d] = idims[d] > 0 ? idims[d] : 1;
        count *= (e[d] > b[d]) ? ((int64_t)e[d] - b[d] + st[d] - 1) / st[d] : 0;
    }
    if (count == 0 || count * tin->elem_size > tfl_tensor_bytes(tout)) return;

    const uint8_t *in_p = tfl_tensor_ptr(inst, tin);
    uint8_t *out_p = tfl_tensor_ptr(inst, tout);
    size_t es = (size_t)tin->elem_size;

    /* Fast contiguous slice path (covers 100% of microWakeWord ring-buffer shifts!) */
    if (st[0] == 1 && st[1] == 1 && st[2] == 1 && st[3] == 1 &&
        b[2] == 0 && e[2] == idims[2] && b[3] == 0 && e[3] == idims[3]) {
        size_t row_bytes = (size_t)idims[2] * (size_t)idims[3] * es;
        size_t chunk_bytes = (size_t)(e[1] - b[1]) * row_bytes;
        size_t in_stride0 = (size_t)idims[1] * row_bytes;
        size_t out_off = 0;
        for (int i0 = b[0]; i0 < e[0]; i0++) {
            size_t in_off = (size_t)i0 * in_stride0 + (size_t)b[1] * row_bytes;
            memcpy(out_p + out_off, in_p + in_off, chunk_bytes);
            out_off += chunk_bytes;
        }
        return;
    }

    size_t out_idx = 0;

    for (int i0 = b[0]; i0 < e[0]; i0 += st[0]) {
        for (int i1 = b[1]; i1 < e[1]; i1 += st[1]) {
            for (int i2 = b[2]; i2 < e[2]; i2 += st[2]) {
                for (int i3 = b[3]; i3 < e[3]; i3 += st[3]) {
                    size_t in_idx = (size_t)(((i0 * idims[1] + i1) * idims[2] + i2) * idims[3] + i3);
                    memcpy(out_p + out_idx * es, in_p + in_idx * es, es);
                    out_idx++;
                }
            }
        }
    }
}

static void tfl_op_conv2d(MWWInstance *inst, const TFLSubgraph *sg, const TFLOpDesc *od) {
    const TFLTensorDesc *tin = &sg->tensors[od->ins[0]];
    const TFLTensorDesc *tw  = &sg->tensors[od->ins[1]];
    const TFLTensorDesc *tb  = (od->n_in >= 3 && od->ins[2] >= 0) ? &sg->tensors[od->ins[2]] : NULL;
    const TFLTensorDesc *tout = &sg->tensors[od->outs[0]];

    const int8_t *in_p = (const int8_t *)tfl_tensor_ptr(inst, tin);
    const int8_t *w_p  = (const int8_t *)tfl_tensor_ptr(inst, tw);
    const int32_t *b_p = tb ? (const int32_t *)tfl_tensor_ptr(inst, tb) : NULL;
    int8_t *out_p      = (int8_t *)tfl_tensor_ptr(inst, tout);

    int batch = tin->dims[0], in_h = tin->dims[1], in_w = tin->dims[2], in_c = tin->dims[3];
    int out_c = tw->dims[0], kh = tw->dims[1], kw = tw->dims[2];
    int out_h = tout->dims[1], out_w = tout->dims[2];

    int pad_h, pad_w;
    tfl_same_pad(od, kh, kw, in_h, in_w, out_h, out_w, &pad_h, &pad_w);
    TFLQuantIO qio = tfl_quant_io(tin, tout, od->act);
    int32_t in_zp = qio.in_zp, out_zp = qio.out_zp, act_lo = qio.act_lo, act_hi = qio.act_hi;
    float in_over_out = qio.in_sc / qio.out_sc;

    for (int n = 0; n < batch; n++) {
        for (int oh = 0; oh < out_h; oh++) {
            for (int ow = 0; ow < out_w; ow++) {
                int ih0 = oh * od->stride_h - pad_h;
                int iw0 = ow * od->stride_w - pad_w;
                int8_t *op = out_p + (((n * out_h + oh) * out_w + ow) * out_c);

                /* Contiguous dot fast path: 1x1 pointwise (60% of MACs) or khx1 with in_w==1 (27% of MACs) */
                bool is_1x1 = (kh == 1 && kw == 1 && ih0 >= 0 && ih0 < in_h && iw0 >= 0 && iw0 < in_w);
                bool is_kh1 = (!is_1x1 && kw == 1 && in_w == 1 && od->dilation_h == 1 &&
                               ih0 >= 0 && (ih0 + kh) <= in_h && iw0 == 0);
                if (is_1x1 || is_kh1) {
                    const int8_t *ip = is_1x1
                        ? (in_p + (((n * in_h + ih0) * in_w + iw0) * in_c))
                        : (in_p + ((n * in_h + ih0) * in_c));
                    int dot_len = is_1x1 ? in_c : (kh * in_c);
                    if (od->has_fast_conv) {
                        int oc = 0;
                        for (; oc + 4 <= out_c; oc += 4) {
                            int32_t d[4];
                            tfl_dot4_s8_raw(ip,
                                            w_p + (oc + 0) * dot_len,
                                            w_p + (oc + 1) * dot_len,
                                            w_p + (oc + 2) * dot_len,
                                            w_p + (oc + 3) * dot_len,
                                            dot_len, d);
                            int32_t acc4[4] = {
                                od->eff_bias[oc + 0] + d[0], od->eff_bias[oc + 1] + d[1],
                                od->eff_bias[oc + 2] + d[2], od->eff_bias[oc + 3] + d[3]
                            };
                            tfl_requant4_s8(acc4, &od->eff_scale[oc], out_zp, act_lo, act_hi, op + oc);
                        }
                        for (; oc < out_c; oc++) {
                            const int8_t *wp = w_p + oc * dot_len;
                            int32_t acc = (b_p ? b_p[oc] : 0) + tfl_dot_s8_zp0(ip, wp, dot_len, in_zp);
                            int32_t q = tfl_round_f32((float)acc * od->eff_scale[oc]) + out_zp;
                            op[oc] = (int8_t)tfl_clamp_i32(q, act_lo, act_hi);
                        }
                        continue;
                    }
                    for (int oc = 0; oc < out_c; oc++) {
                        const int8_t *wp = w_p + oc * dot_len;
                        int32_t acc = b_p ? b_p[oc] : 0;
                        int32_t w_zp = tfl_w_zp(tw, oc);
                        if (w_zp == 0) {
                            acc += tfl_dot_s8_zp0(ip, wp, dot_len, in_zp);
                        } else {
                            for (int k = 0; k < dot_len; k++) {
                                acc += ((int32_t)ip[k] - in_zp) * ((int32_t)wp[k] - w_zp);
                            }
                        }
                        int32_t qv = tfl_round_f32((float)acc * (in_over_out * tfl_w_sc(tw, oc))) + out_zp;
                        op[oc] = (int8_t)tfl_clamp_i32(qv, act_lo, act_hi);
                    }
                    continue;
                }

                for (int oc = 0; oc < out_c; oc++) {
                    int32_t acc = b_p ? b_p[oc] : 0;
                    int32_t w_zp = tfl_w_zp(tw, oc);
                    const int8_t *w_oc = w_p + oc * kh * kw * in_c;
                    for (int fh = 0; fh < kh; fh++) {
                        int ih = ih0 + fh * od->dilation_h;
                        if (ih < 0 || ih >= in_h) continue;
                        for (int fw = 0; fw < kw; fw++) {
                            int iw = iw0 + fw * od->dilation_w;
                            if (iw < 0 || iw >= in_w) continue;
                            const int8_t *ip = in_p + (((n * in_h + ih) * in_w + iw) * in_c);
                            const int8_t *wp = w_oc + ((fh * kw + fw) * in_c);
                            if (w_zp == 0) {
                                acc += tfl_dot_s8_zp0(ip, wp, in_c, in_zp);
                            } else {
                                for (int ic = 0; ic < in_c; ic++) {
                                    acc += ((int32_t)ip[ic] - in_zp) * ((int32_t)wp[ic] - w_zp);
                                }
                            }
                        }
                    }
                    int32_t qv = tfl_round_f32((float)acc * (in_over_out * tfl_w_sc(tw, oc))) + out_zp;
                    op[oc] = (int8_t)tfl_clamp_i32(qv, act_lo, act_hi);
                }
            }
        }
    }
}

static void tfl_op_depthwise_conv2d(MWWInstance *inst, const TFLSubgraph *sg, const TFLOpDesc *od) {
    const TFLTensorDesc *tin = &sg->tensors[od->ins[0]];
    const TFLTensorDesc *tw  = &sg->tensors[od->ins[1]];
    const TFLTensorDesc *tb  = (od->n_in >= 3 && od->ins[2] >= 0) ? &sg->tensors[od->ins[2]] : NULL;
    const TFLTensorDesc *tout = &sg->tensors[od->outs[0]];

    const int8_t *in_p = (const int8_t *)tfl_tensor_ptr(inst, tin);
    const int8_t *w_p  = (const int8_t *)tfl_tensor_ptr(inst, tw);
    const int32_t *b_p = tb ? (const int32_t *)tfl_tensor_ptr(inst, tb) : NULL;
    int8_t *out_p      = (int8_t *)tfl_tensor_ptr(inst, tout);

    int batch = tin->dims[0], in_h = tin->dims[1], in_w = tin->dims[2], in_c = tin->dims[3];
    int kh = tw->dims[1], kw = tw->dims[2], out_c = tw->dims[3];
    int out_h = tout->dims[1], out_w = tout->dims[2];
    int dm = od->depth_mult;

    int pad_h, pad_w;
    tfl_same_pad(od, kh, kw, in_h, in_w, out_h, out_w, &pad_h, &pad_w);
    TFLQuantIO qio = tfl_quant_io(tin, tout, od->act);
    int32_t in_zp = qio.in_zp, out_zp = qio.out_zp, act_lo = qio.act_lo, act_hi = qio.act_hi;
    float in_over_out = qio.in_sc / qio.out_sc;

    /* Fast path flag precomputed in mww_model_parse */
    int all_wzp_zero = od->has_fast_conv;
    if (!all_wzp_zero && dm == 1) {
        all_wzp_zero = 1;
        for (int oc = 0; oc < out_c && all_wzp_zero; oc++) all_wzp_zero = (tfl_w_zp(tw, oc) == 0);
    }

    for (int n = 0; n < batch; n++) {
        for (int oh = 0; oh < out_h; oh++) {
            for (int ow = 0; ow < out_w; ow++) {
                int ih0 = oh * od->stride_h - pad_h;
                int iw0 = ow * od->stride_w - pad_w;
                int8_t *op = out_p + (((n * out_h + oh) * out_w + ow) * out_c);

                /* Contiguous channel-inner fast path for dm == 1 & w_zp == 0 (NEON 8-wide!) */
                if (dm == 1 && all_wzp_zero && out_c <= MWW_MAX_Q_CH) {
                    int32_t acc_buf[MWW_MAX_Q_CH];
                    if (b_p) memcpy(acc_buf, b_p, (size_t)out_c * sizeof(int32_t));
                    else memset(acc_buf, 0, (size_t)out_c * sizeof(int32_t));

                    for (int fh = 0; fh < kh; fh++) {
                        int ih = ih0 + fh * od->dilation_h;
                        if (ih < 0 || ih >= in_h) continue;
                        for (int fw = 0; fw < kw; fw++) {
                            int iw = iw0 + fw * od->dilation_w;
                            if (iw < 0 || iw >= in_w) continue;
                            const int8_t *ip = in_p + (((n * in_h + ih) * in_w + iw) * in_c);
                            const int8_t *wp = w_p + ((fh * kw + fw) * out_c);
                            int oc = 0;
#if MWW_HAVE_NEON
                            int16x8_t v_izp = vdupq_n_s16((int16_t)in_zp);
                            for (; oc + 8 <= out_c; oc += 8) {
                                int16x8_t vi = vsubq_s16(vmovl_s8(vld1_s8(ip + oc)), v_izp);
                                int16x8_t vw = vmovl_s8(vld1_s8(wp + oc));
                                int32x4_t a_lo = vld1q_s32(acc_buf + oc);
                                int32x4_t a_hi = vld1q_s32(acc_buf + oc + 4);
                                a_lo = vmlal_s16(a_lo, vget_low_s16(vi), vget_low_s16(vw));
                                a_hi = vmlal_s16(a_hi, vget_high_s16(vi), vget_high_s16(vw));
                                vst1q_s32(acc_buf + oc, a_lo);
                                vst1q_s32(acc_buf + oc + 4, a_hi);
                            }
#endif
                            for (; oc < out_c; oc++) {
                                acc_buf[oc] += ((int32_t)ip[oc] - in_zp) * (int32_t)wp[oc];
                            }
                        }
                    }
                    if (od->has_fast_conv) {
                        int oc = 0;
                        for (; oc + 4 <= out_c; oc += 4) {
                            tfl_requant4_s8(acc_buf + oc, &od->eff_scale[oc], out_zp, act_lo, act_hi, op + oc);
                        }
                        for (; oc < out_c; oc++) {
                            int32_t q = tfl_round_f32((float)acc_buf[oc] * od->eff_scale[oc]) + out_zp;
                            op[oc] = (int8_t)tfl_clamp_i32(q, act_lo, act_hi);
                        }
                    } else {
                        for (int oc = 0; oc < out_c; oc++) {
                            int32_t q = tfl_round_f32((float)acc_buf[oc] * (in_over_out * tfl_w_sc(tw, oc))) + out_zp;
                            op[oc] = (int8_t)tfl_clamp_i32(q, act_lo, act_hi);
                        }
                    }
                    continue;
                }

                for (int ic = 0; ic < in_c; ic++) {
                    for (int m = 0; m < dm; m++) {
                        int oc = ic * dm + m;
                        int32_t acc = b_p ? b_p[oc] : 0;
                        int32_t w_zp = tfl_w_zp(tw, oc);
                        for (int fh = 0; fh < kh; fh++) {
                            int ih = ih0 + fh * od->dilation_h;
                            if (ih < 0 || ih >= in_h) continue;
                            for (int fw = 0; fw < kw; fw++) {
                                int iw = iw0 + fw * od->dilation_w;
                                if (iw < 0 || iw >= in_w) continue;
                                int8_t iv = in_p[(((n * in_h + ih) * in_w + iw) * in_c) + ic];
                                int8_t wv = w_p[((fh * kw + fw) * out_c) + oc];
                                acc += ((int32_t)iv - in_zp) * ((int32_t)wv - w_zp);
                            }
                        }
                        int32_t q = tfl_round_f32((float)acc * (in_over_out * tfl_w_sc(tw, oc))) + out_zp;
                        op[oc] = (int8_t)tfl_clamp_i32(q, act_lo, act_hi);
                    }
                }
            }
        }
    }
}

static void tfl_op_fully_connected(MWWInstance *inst, const TFLSubgraph *sg, const TFLOpDesc *od) {
    const TFLTensorDesc *tin = &sg->tensors[od->ins[0]];
    const TFLTensorDesc *tw  = &sg->tensors[od->ins[1]];
    const TFLTensorDesc *tb  = (od->n_in >= 3 && od->ins[2] >= 0) ? &sg->tensors[od->ins[2]] : NULL;
    const TFLTensorDesc *tout = &sg->tensors[od->outs[0]];

    const int8_t *in_p = (const int8_t *)tfl_tensor_ptr(inst, tin);
    const int8_t *w_p  = (const int8_t *)tfl_tensor_ptr(inst, tw);
    const int32_t *b_p = tb ? (const int32_t *)tfl_tensor_ptr(inst, tb) : NULL;
    int8_t *out_p      = (int8_t *)tfl_tensor_ptr(inst, tout);

    int out_c = tw->dims[0];
    int in_c  = tw->dims[1];
    int batch = tin->numel / in_c;
    TFLQuantIO qio = tfl_quant_io(tin, tout, od->act);

    for (int n = 0; n < batch; n++) {
        const int8_t *ip = in_p + n * in_c;
        int8_t *op = out_p + n * out_c;
        for (int oc = 0; oc < out_c; oc++) {
            const int8_t *wp = w_p + oc * in_c;
            int32_t w_zp = tfl_w_zp(tw, oc);
            int32_t acc = b_p ? b_p[oc] : 0;
            if (w_zp == 0) {
                acc += tfl_dot_s8_zp0(ip, wp, in_c, qio.in_zp);
            } else {
                for (int ic = 0; ic < in_c; ic++) {
                    acc += ((int32_t)ip[ic] - qio.in_zp) * ((int32_t)wp[ic] - w_zp);
                }
            }
            float mult = (qio.in_sc * tfl_w_sc(tw, oc)) / qio.out_sc;
            int32_t q = tfl_round_f32((float)acc * mult) + qio.out_zp;
            op[oc] = (int8_t)tfl_clamp_i32(q, qio.act_lo, qio.act_hi);
        }
    }
}

static void tfl_op_logistic(MWWInstance *inst, const TFLSubgraph *sg, const TFLOpDesc *od) {
    const TFLTensorDesc *tin = &sg->tensors[od->ins[0]];
    const TFLTensorDesc *tout = &sg->tensors[od->outs[0]];
    const uint8_t *in_p = tfl_tensor_ptr(inst, tin);
    uint8_t *out_p = tfl_tensor_ptr(inst, tout);

    float in_sc = tin->scales[0];
    int32_t in_zp = tin->zero_points[0];
    float out_sc = tout->scales[0];
    int32_t out_zp = tout->zero_points[0];

    for (int i = 0; i < tin->numel; i++) {
        int32_t iv = (tin->type == TFL_UINT8) ? (int32_t)in_p[i] : (int32_t)((const int8_t *)in_p)[i];
        float x = (float)(iv - in_zp) * in_sc;
        float y = 1.0f / (1.0f + expf(-x));
        int32_t q = tfl_round_f32(y / out_sc) + out_zp;
        if (tout->type == TFL_UINT8) {
            out_p[i] = (uint8_t)tfl_clamp_i32(q, 0, 255);
        } else {
            ((int8_t *)out_p)[i] = (int8_t)tfl_clamp_i32(q, -128, 127);
        }
    }
}

static void tfl_op_quantize(MWWInstance *inst, const TFLSubgraph *sg, const TFLOpDesc *od) {
    const TFLTensorDesc *tin = &sg->tensors[od->ins[0]];
    const TFLTensorDesc *tout = &sg->tensors[od->outs[0]];
    const uint8_t *in_p = tfl_tensor_ptr(inst, tin);
    uint8_t *out_p = tfl_tensor_ptr(inst, tout);

    float in_sc = tin->scales[0];
    int32_t in_zp = tin->zero_points[0];
    float out_sc = tout->scales[0];
    int32_t out_zp = tout->zero_points[0];
    float ratio = in_sc / out_sc;

    for (int i = 0; i < tin->numel; i++) {
        int32_t iv = (tin->type == TFL_UINT8) ? (int32_t)in_p[i] : (int32_t)((const int8_t *)in_p)[i];
        int32_t q = tfl_round_f32((float)(iv - in_zp) * ratio) + out_zp;
        if (tout->type == TFL_UINT8) {
            out_p[i] = (uint8_t)tfl_clamp_i32(q, 0, 255);
        } else {
            ((int8_t *)out_p)[i] = (int8_t)tfl_clamp_i32(q, -128, 127);
        }
    }
}

static int mww_run_subgraph_ex(MWWInstance *inst, int sg_idx, int flush_step) {
    const MWWModel *m = inst->model;
    if (sg_idx < 0 || sg_idx >= m->n_subgraphs) return -1;
    const TFLSubgraph *sg = &m->subgraphs[sg_idx];
    int use_flush_opt = (sg_idx == 0 && flush_step >= 2 && m->flush_opt_ready);

    for (int o = 0; o < sg->n_ops; o++) {
        /* Bit-exact constant-prefix skip during silence-flush probe */
        if (use_flush_opt && o == m->flush_c1_start_op) {
            if (flush_step >= m->flush_c2_min_k && inst->flush_c2_valid) {
                memcpy(tfl_tensor_ptr(inst, &sg->tensors[m->flush_c2_tensor]),
                       inst->flush_c2, (size_t)m->flush_c2_bytes);
                o = m->flush_c2_end_op;
                continue;
            }
            if (inst->flush_c1_valid) {
                memcpy(tfl_tensor_ptr(inst, &sg->tensors[m->flush_c1_tensor]),
                       inst->flush_c1, (size_t)m->flush_c1_bytes);
                o = m->flush_c1_end_op;
                continue;
            }
        }

        const TFLOpDesc *od = &sg->ops[o];
        switch (od->opcode) {
            case TFL_OP_CALL_ONCE:
                if (!inst->initialized_once) {
                    inst->initialized_once = 1;
                    if (mww_run_subgraph_ex(inst, od->init_subgraph_idx, 0) != 0) return -1;
                }
                break;
            case TFL_OP_VAR_HANDLE:
                break;
            case TFL_OP_READ_VARIABLE: {
                int vid = od->resolved_var_id;
                const TFLTensorDesc *tout = &sg->tensors[od->outs[0]];
                if (vid >= 0 && vid < m->n_vars) {
                    memcpy(tfl_tensor_ptr(inst, tout),
                           inst->var_mem + m->var_offsets[vid],
                           (size_t)tout->numel * (size_t)tout->elem_size);
                }
                break;
            }
            case TFL_OP_ASSIGN_VARIABLE: {
                int vid = od->resolved_var_id;
                const TFLTensorDesc *tval = &sg->tensors[od->ins[1]];
                if (vid >= 0 && vid < m->n_vars) {
                    memcpy(inst->var_mem + m->var_offsets[vid],
                           tfl_tensor_ptr(inst, tval),
                           (size_t)tval->numel * (size_t)tval->elem_size);
                }
                break;
            }
            case TFL_OP_RESHAPE: {
                const TFLTensorDesc *tin = &sg->tensors[od->ins[0]];
                const TFLTensorDesc *tout = &sg->tensors[od->outs[0]];
                memcpy(tfl_tensor_ptr(inst, tout),
                       tfl_tensor_ptr(inst, tin),
                       (size_t)tin->numel * (size_t)tin->elem_size);
                break;
            }
            case TFL_OP_CONCAT:
                tfl_op_concat(inst, sg, od);
                break;
            case TFL_OP_SPLIT_V:
                tfl_op_split_v(inst, sg, od);
                break;
            case TFL_OP_STRIDED_SLICE:
                tfl_op_strided_slice(inst, sg, od);
                break;
            case TFL_OP_CONV_2D:
                tfl_op_conv2d(inst, sg, od);
                break;
            case TFL_OP_DEPTHWISE_CONV:
                tfl_op_depthwise_conv2d(inst, sg, od);
                break;
            case TFL_OP_FULLY_CONNECTED:
                tfl_op_fully_connected(inst, sg, od);
                break;
            case TFL_OP_LOGISTIC:
                tfl_op_logistic(inst, sg, od);
                break;
            case TFL_OP_QUANTIZE:
                tfl_op_quantize(inst, sg, od);
                break;
            default:
                fprintf(stderr, "mww_tflite: unsupported opcode %d at op %d\n", od->opcode, o);
                return -1;
        }

        /* Populate one-time constant flush caches on first probe */
        if (use_flush_opt) {
            if (!inst->flush_c1_valid && o == m->flush_c1_end_op) {
                memcpy(inst->flush_c1,
                       tfl_tensor_ptr(inst, &sg->tensors[m->flush_c1_tensor]),
                       (size_t)m->flush_c1_bytes);
                inst->flush_c1_valid = 1;
            } else if (!inst->flush_c2_valid && flush_step >= m->flush_c2_min_k && o == m->flush_c2_end_op) {
                memcpy(inst->flush_c2,
                       tfl_tensor_ptr(inst, &sg->tensors[m->flush_c2_tensor]),
                       (size_t)m->flush_c2_bytes);
                inst->flush_c2_valid = 1;
            }
        }
    }
    return 0;
}

static int mww_run_subgraph(MWWInstance *inst, int sg_idx) {
    return mww_run_subgraph_ex(inst, sg_idx, 0);
}

static void mww_instance_free(MWWInstance *inst) {
    if (inst->arena_heap && inst->arena) free(inst->arena);
    if (inst->var_heap && inst->var_mem) free(inst->var_mem);
    inst->model = NULL;
    inst->arena = NULL;
    inst->var_mem = NULL;
    inst->arena_heap = false;
    inst->var_heap = false;
}

static int mww_instance_init(MWWInstance *inst, const MWWModel *model) {
    memset(inst, 0, sizeof(*inst));
    if (!model || !model->valid) return -1;
    inst->model = model;
    size_t max_arena = 0;
    for (int s = 0; s < model->n_subgraphs; s++) {
        if (model->subgraphs[s].arena_bytes > max_arena) {
            max_arena = model->subgraphs[s].arena_bytes;
        }
    }
    if (max_arena <= MWW_INLINE_ARENA_BYTES) {
        inst->arena = inst->inline_arena;
        inst->arena_heap = false;
    } else {
        inst->arena = (uint8_t *)calloc(1, max_arena);
        inst->arena_heap = true;
    }
    if (model->total_var_bytes <= MWW_INLINE_VAR_BYTES) {
        inst->var_mem = inst->inline_vars;
        inst->var_heap = false;
    } else {
        inst->var_mem = (uint8_t *)calloc(1, model->total_var_bytes);
        inst->var_heap = true;
    }
    if (!inst->arena || !inst->var_mem) {
        mww_instance_free(inst);
        return -1;
    }
    inst->initialized_once = 0;
    return 0;
}

static void mww_instance_reset(MWWInstance *inst) {
    if (!inst || !inst->model) return;
    inst->initialized_once = 0;
    if (inst->var_mem && inst->model->total_var_bytes > 0) {
        memset(inst->var_mem, 0, inst->model->total_var_bytes);
    }
}

/* Dequantized SG0 output (wake probability) after a run. */
static float mww_output_prob(MWWInstance *inst) {
    const MWWModel *m = inst->model;
    const TFLSubgraph *sg0 = &m->subgraphs[0];
    const uint8_t *out_p = tfl_tensor_ptr(inst, &sg0->tensors[sg0->output_tensor]);
    int32_t ov = (m->output_type == TFL_UINT8) ? (int32_t)out_p[0] : (int32_t)((const int8_t *)out_p)[0];
    return (float)(ov - m->output_zp) * m->output_scale;
}

/* Quantize `stride * 40` raw uint16 frontend features into SG0 input tensor,
 * run streaming inference, and return dequantized probability in [0, 1]. */
static float mww_instance_invoke_raw_u16(MWWInstance *inst, const uint16_t *raw_feats) {
    const MWWModel *m = inst->model;
    const TFLSubgraph *sg0 = &m->subgraphs[0];
    const TFLTensorDesc *tin = &sg0->tensors[sg0->input_tensor];

    uint8_t *in_p = tfl_tensor_ptr(inst, tin);
    int n = tin->numel;
    float mult = MWW_FE_FLOAT_SCALE / m->input_scale;
    int32_t zp = m->input_zp;

    int i = 0;
#if MWW_HAVE_NEON && (defined(__aarch64__) || defined(__ARM_FEATURE_DIRECTED_ROUNDING))
    if (m->input_type == TFL_INT8) {
        float32x4_t vmult = vdupq_n_f32(mult);
        float32x4_t vzp = vdupq_n_f32((float)zp);
        int32x4_t vlo = vdupq_n_s32(-128);
        int32x4_t vhi = vdupq_n_s32(127);
        int8_t *ip8 = (int8_t *)in_p;
        for (; i + 4 <= n; i += 4) {
            uint32x4_t vu = vmovl_u16(vld1_u16(raw_feats + i));
            float32x4_t vf = vmlaq_f32(vzp, vcvtq_f32_u32(vu), vmult);
            int32x4_t vq = vminq_s32(vmaxq_s32(vcvtnq_s32_f32(vf), vlo), vhi);
            int16x4_t v16 = vmovn_s32(vq);
            int8x8_t v8 = vmovn_s16(vcombine_s16(v16, v16));
            uint32_t packed = vget_lane_u32(vreinterpret_u32_s8(v8), 0);
            memcpy(ip8 + i, &packed, 4);
        }
    }
#endif
    for (; i < n; i++) {
        /* Exact match to pymicro-features * pymicro-wakeword:
         * float_feat = raw_u16 * 0.0390625f
         * q = round(float_feat / input_scale + input_zero_point) */
        int32_t q = (int32_t)lrintf((float)raw_feats[i] * mult + (float)zp);
        if (m->input_type == TFL_UINT8) {
            in_p[i] = (uint8_t)tfl_clamp_i32(q, 0, 255);
        } else {
            ((int8_t *)in_p)[i] = (int8_t)tfl_clamp_i32(q, -128, 127);
        }
    }

    if (mww_run_subgraph(inst, 0) != 0) return 0.0f;
    return mww_output_prob(inst);
}

/* Zero-feature streaming invocation for silence-flush probes (flush_step = 1..K).
 * Bit-identical to mww_instance_invoke_raw_u16(inst, zeros) while skipping constant
 * early Conv/DWConv stages once their ring buffers have saturated with zeros. */
static float mww_instance_invoke_flush_zero(MWWInstance *inst, int flush_step) {
    const MWWModel *m = inst->model;
    const TFLSubgraph *sg0 = &m->subgraphs[0];
    const TFLTensorDesc *tin = &sg0->tensors[sg0->input_tensor];

    uint8_t *in_p = tfl_tensor_ptr(inst, tin);
    int n = tin->numel;
    if (m->input_type == TFL_UINT8) {
        memset(in_p, (uint8_t)tfl_clamp_i32(m->input_zp, 0, 255), (size_t)n);
    } else {
        memset(in_p, (uint8_t)(int8_t)tfl_clamp_i32(m->input_zp, -128, 127), (size_t)n);
    }

    if (mww_run_subgraph_ex(inst, 0, flush_step) != 0) return 0.0f;
    return mww_output_prob(inst);
}

#endif /* ECHO_MWW_TFLITE_C */
