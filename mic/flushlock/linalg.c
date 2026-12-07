/* Small dense Hermitian linear algebra (Cholesky, triangular solve, inverse, Jacobi eigh).
 * Matrices are stored in row-major order with stride lda (usually equal to n). */
#ifndef ECHO_LINALG_C
#define ECHO_LINALG_C

#include "common.h"

#if (defined(__ARM_NEON) || defined(__ARM_NEON__)) && !defined(ECHO_USE_DOUBLE)
#include <arm_neon.h>
#define LINALG_HAVE_NEON 1
#else
#define LINALG_HAVE_NEON 0
#endif

/* Hermitian Cholesky factorization A = L * L^H (lower triangular L, reads lower triangle of A).
 * Writes inv_diag[i] = 1.0 / L[i,i].r when inv_diag != NULL to eliminate divisions in solves.
 * Returns 0 on success, -1 if non-positive-definite. */
static int cholesky_herm_invd(int n, const c64 *A, int lda, c64 *L, int ldl, real_t *inv_diag) {
    real_t id_local[MAX_WPD_DIM];
    real_t *id = inv_diag ? inv_diag : id_local;
    for (int i = 0; i < n; i++) {
        c64 *Li = L + i * ldl;
        const c64 *Ai = A + i * lda;
        for (int j = 0; j <= i; j++) {
            const c64 *Lj = L + j * ldl;
            real_t sr = Ai[j].r, si = Ai[j].i;
            int k = 0;
#if LINALG_HAVE_NEON
            if (j >= 4) {
                float32x4_t vsr = vdupq_n_f32(0.0f);
                float32x4_t vsi = vdupq_n_f32(0.0f);
                const float *lif = &Li[0].r;
                const float *ljf = &Lj[0].r;
                for (; k + 4 <= j; k += 4) {
                    float32x4x2_t vi = vld2q_f32(lif + 2 * k);
                    float32x4x2_t vj = vld2q_f32(ljf + 2 * k);
                    vsr = vmlaq_f32(vsr, vi.val[0], vj.val[0]);
                    vsr = vmlaq_f32(vsr, vi.val[1], vj.val[1]);
                    vsi = vmlaq_f32(vsi, vi.val[1], vj.val[0]);
                    vsi = vmlsq_f32(vsi, vi.val[0], vj.val[1]);
                }
                float32x2_t r2 = vadd_f32(vget_low_f32(vsr), vget_high_f32(vsr));
                float32x2_t i2 = vadd_f32(vget_low_f32(vsi), vget_high_f32(vsi));
                sr -= vget_lane_f32(r2, 0) + vget_lane_f32(r2, 1);
                si -= vget_lane_f32(i2, 0) + vget_lane_f32(i2, 1);
            }
#endif
            for (; k < j; k++) {
                /* sum -= Li[k] * conj(Lj[k]) */
                sr -= Li[k].r * Lj[k].r + Li[k].i * Lj[k].i;
                si -= Li[k].i * Lj[k].r - Li[k].r * Lj[k].i;
            }
            if (i == j) {
                if (!(sr > (real_t)1e-30)) return -1;
                real_t d = REAL_SQRT(sr);
                Li[i].r = d;
                Li[i].i = (real_t)0.0;
                id[i] = (real_t)1.0 / d;
            } else {
                real_t invd = id[j];
                Li[j].r = sr * invd;
                Li[j].i = si * invd;
            }
        }
    }
    return 0;
}

static int cholesky_herm(int n, const c64 *A, int lda, c64 *L, int ldl) {
    return cholesky_herm_invd(n, A, lda, L, ldl, NULL);
}

/* Compute first M columns of A^-1 = (L^H)^-1 L^-1 into U_cols[M][K] (row-major: m * K + k).
 * Exploits e_m having zeros in 0..m-1, precomputed inv_diag, and contiguous row-AXPY backward solve. */
static void cholesky_solve_basis_cols(int K, int M, const c64 *L, int ldl, const real_t *inv_diag, c64 *U_cols) {
    c64 y[MAX_WPD_DIM];
    for (int m = 0; m < M; m++) {
        /* Forward solve L * y = e_m (y[0..m-1] = 0, y[m] = inv_diag[m]) */
        for (int k = 0; k < m; k++) { y[k].r = (real_t)0.0; y[k].i = (real_t)0.0; }
        y[m].r = inv_diag[m];
        y[m].i = (real_t)0.0;
        for (int i = m + 1; i < K; i++) {
            const c64 *Li = L + i * ldl;
            real_t sr = (real_t)0.0, si = (real_t)0.0;
            int k = m;
#if LINALG_HAVE_NEON
            if (i - k >= 4) {
                float32x4_t vsr = vdupq_n_f32(0.0f);
                float32x4_t vsi = vdupq_n_f32(0.0f);
                const float *lif = &Li[0].r;
                const float *yf = &y[0].r;
                for (; k + 4 <= i; k += 4) {
                    float32x4x2_t vl = vld2q_f32(lif + 2 * k);
                    float32x4x2_t vy = vld2q_f32(yf + 2 * k);
                    vsr = vmlaq_f32(vsr, vl.val[0], vy.val[0]);
                    vsr = vmlsq_f32(vsr, vl.val[1], vy.val[1]);
                    vsi = vmlaq_f32(vsi, vl.val[0], vy.val[1]);
                    vsi = vmlaq_f32(vsi, vl.val[1], vy.val[0]);
                }
                float32x2_t r2 = vadd_f32(vget_low_f32(vsr), vget_high_f32(vsr));
                float32x2_t i2 = vadd_f32(vget_low_f32(vsi), vget_high_f32(vsi));
                sr -= vget_lane_f32(r2, 0) + vget_lane_f32(r2, 1);
                si -= vget_lane_f32(i2, 0) + vget_lane_f32(i2, 1);
            }
#endif
            for (; k < i; k++) {
                sr -= Li[k].r * y[k].r - Li[k].i * y[k].i;
                si -= Li[k].r * y[k].i + Li[k].i * y[k].r;
            }
            real_t invd = inv_diag[i];
            y[i].r = sr * invd;
            y[i].i = si * invd;
        }
        /* Backward solve L^H * u = y via contiguous row-AXPY (reads row L[i][0..i-1] sequentially!) */
        c64 *u = U_cols + m * K;
        memcpy(u, y, (size_t)K * sizeof(c64));
        for (int i = K - 1; i >= 0; i--) {
            real_t invd = inv_diag[i];
            real_t ur = u[i].r * invd;
            real_t ui = u[i].i * invd;
            u[i].r = ur;
            u[i].i = ui;
            const c64 *Li = L + i * ldl;
            int j = 0;
#if LINALG_HAVE_NEON
            if (i >= 4) {
                float32x4_t vur = vdupq_n_f32(ur);
                float32x4_t vui = vdupq_n_f32(ui);
                const float *lif = &Li[0].r;
                float *uf = &u[0].r;
                for (; j + 4 <= i; j += 4) {
                    float32x4x2_t vl = vld2q_f32(lif + 2 * j);
                    float32x4x2_t vu = vld2q_f32(uf + 2 * j);
                    vu.val[0] = vmlsq_f32(vu.val[0], vl.val[0], vur);
                    vu.val[0] = vmlsq_f32(vu.val[0], vl.val[1], vui);
                    vu.val[1] = vmlsq_f32(vu.val[1], vl.val[0], vui);
                    vu.val[1] = vmlaq_f32(vu.val[1], vl.val[1], vur);
                    vst2q_f32(uf + 2 * j, vu);
                }
            }
#endif
            for (; j < i; j++) {
                u[j].r -= Li[j].r * ur + Li[j].i * ui;
                u[j].i -= Li[j].r * ui - Li[j].i * ur;
            }
        }
    }
}

/* Quadratic form w^H R w reading ONLY lower triangle of Hermitian R (K x K). */
static inline double quad_herm_lower(int K, const c64 *R, const c64 *w) {
    real_t acc = (real_t)0.0;
    for (int i = 0; i < K; i++) {
        const c64 *Ri = R + i * K;
        c64 wi = w[i];
        acc += Ri[i].r * (wi.r * wi.r + wi.i * wi.i);
        real_t off = (real_t)0.0;
        for (int j = 0; j < i; j++) {
            real_t rwr = Ri[j].r * w[j].r - Ri[j].i * w[j].i;
            real_t rwi = Ri[j].r * w[j].i + Ri[j].i * w[j].r;
            off += wi.r * rwr + wi.i * rwi;
        }
        acc += (real_t)2.0 * off;
    }
    return (double)acc;
}

/* Solve L * y = b (lower triangular L). y may alias b. */
static void solve_lower(int n, const c64 *L, int ldl, const c64 *b, c64 *y) {
    for (int i = 0; i < n; i++) {
        c64 sum = b[i];
        for (int k = 0; k < i; k++) {
            sum = c64_sub(sum, c64_mul(L[i * ldl + k], y[k]));
        }
        double d = L[i * ldl + i].r;
        y[i] = c64_make(sum.r / d, sum.i / d);
    }
}

/* Solve L^H * x = y (conjugate transpose of lower triangular L). x may alias y. */
static void solve_lower_h(int n, const c64 *L, int ldl, const c64 *y, c64 *x) {
    for (int i = n - 1; i >= 0; i--) {
        c64 sum = y[i];
        for (int k = i + 1; k < n; k++) {
            sum = c64_sub(sum, c64_mul_conj_a(L[k * ldl + i], x[k]));
        }
        double d = L[i * ldl + i].r;
        x[i] = c64_make(sum.r / d, sum.i / d);
    }
}

/* Solve A * x = b given Cholesky factor L (A = L * L^H). */
static inline void cholesky_solve_vec(int n, const c64 *L, int ldl, const c64 *b, c64 *x) {
    c64 y[MAX_WPD_DIM];
    solve_lower(n, L, ldl, b, y);
    solve_lower_h(n, L, ldl, y, x);
}

/* Compute exact inverse of lower-triangular matrix L (stored in Linv). */
static void invert_lower(int n, const c64 *L, int ldl, c64 *Linv, int ldli) {
    for (int i = 0; i < n; i++) {
        for (int j = 0; j < n; j++) {
            Linv[i * ldli + j] = c64_make(0.0, 0.0);
        }
    }
    for (int j = 0; j < n; j++) {
        Linv[j * ldli + j] = c64_make(1.0 / L[j * ldl + j].r, 0.0);
        for (int i = j + 1; i < n; i++) {
            c64 sum = c64_make(0.0, 0.0);
            for (int k = j; k < i; k++) {
                sum = c64_add(sum, c64_mul(L[i * ldl + k], Linv[k * ldli + j]));
            }
            double d = L[i * ldl + i].r;
            Linv[i * ldli + j] = c64_make(-sum.r / d, -sum.i / d);
        }
    }
}

/* Invert Hermitian positive-definite matrix A via Cholesky: Ainv = (L^H)^-1 L^-1. */
static int invert_hpd(int n, const c64 *A, int lda, c64 *Ainv, int ldai) {
    c64 L[MAX_MICS * MAX_MICS];
    c64 Linv[MAX_MICS * MAX_MICS];
    if (cholesky_herm(n, A, lda, L, n) != 0) {
        return -1;
    }
    invert_lower(n, L, n, Linv, n);
    /* Ainv = Linv^H * Linv */
    for (int i = 0; i < n; i++) {
        for (int j = 0; j < n; j++) {
            c64 sum = c64_make(0.0, 0.0);
            int k0 = i > j ? i : j;
            for (int k = k0; k < n; k++) {
                sum = c64_add(sum, c64_mul_conj_a(Linv[k * n + i], Linv[k * n + j]));
            }
            Ainv[i * ldai + j] = sum;
        }
    }
    return 0;
}

/* Hermitian eigendecomposition A = V * diag(evals) * V^H for small n <= MAX_MICS.
 * Uses cyclic complex Jacobi rotations; eigenvalues and columns of V are sorted ascending
 * (so evals[n-1] and column n-1 of V are the principal eigenvalue/eigenvector).
 * V[row * ldv + col] stores row `row` of eigenvector `col`. */
static void eigh_herm(int n, const c64 *Ain, int lda, double *evals, c64 *V, int ldv) {
    c64 A[MAX_MICS * MAX_MICS];
    for (int i = 0; i < n; i++) {
        for (int j = 0; j < n; j++) {
            /* Symmetrize explicitly */
            c64 aij = Ain[i * lda + j];
            c64 aji = c64_conj(Ain[j * lda + i]);
            A[i * n + j] = c64_scale(c64_add(aij, aji), 0.5);
            V[i * ldv + j] = (i == j) ? c64_make(1.0, 0.0) : c64_make(0.0, 0.0);
        }
        A[i * n + i].i = 0.0;
    }

    for (int sweep = 0; sweep < 40; sweep++) {
        double off = 0.0;
        for (int p = 0; p < n; p++) {
            for (int q = p + 1; q < n; q++) {
                off += c64_abs2(A[p * n + q]);
            }
        }
        if (off < 1e-28) break;

        for (int p = 0; p < n - 1; p++) {
            for (int q = p + 1; q < n; q++) {
                c64 apq = A[p * n + q];
                double mag = c64_abs(apq);
                if (mag < 1e-16) continue;

                /* Phase factor e^{i phi} = apq / |apq| so e^{-i phi} apq = mag > 0 */
                c64 phase = c64_make(apq.r / mag, apq.i / mag);
                double app = A[p * n + p].r;
                double aqq = A[q * n + q].r;
                double tau = (aqq - app) / (2.0 * mag);
                double t = (tau >= 0.0)
                               ? (1.0 / (tau + sqrt(1.0 + tau * tau)))
                               : (-1.0 / (-tau + sqrt(1.0 + tau * tau)));
                double c = 1.0 / sqrt(1.0 + t * t);
                double s = t * c;
                c64 s_pos = c64_scale(phase, s);          /* s * e^{i phi} */
                c64 s_neg = c64_scale(c64_conj(phase), s); /* s * e^{-i phi} */

                /* Update diagonal & zero (p, q) */
                A[p * n + p] = c64_make(app - t * mag, 0.0);
                A[q * n + q] = c64_make(aqq + t * mag, 0.0);
                A[p * n + q] = c64_make(0.0, 0.0);
                A[q * n + p] = c64_make(0.0, 0.0);

                /* Update remaining rows/cols k != p, q:
                 * G = [[c, s*e^{i phi}], [-s*e^{-i phi}, c]]  (A' = G^H A G) */
                for (int k = 0; k < n; k++) {
                    if (k == p || k == q) continue;
                    c64 akp = A[k * n + p];
                    c64 akq = A[k * n + q];
                    c64 nkp = c64_sub(c64_scale(akp, c), c64_mul(akq, s_neg));
                    c64 nkq = c64_add(c64_mul(akp, s_pos), c64_scale(akq, c));
                    A[k * n + p] = nkp;
                    A[p * n + k] = c64_conj(nkp);
                    A[k * n + q] = nkq;
                    A[q * n + k] = c64_conj(nkq);
                }

                /* Accumulate eigenvectors V = V * G */
                for (int k = 0; k < n; k++) {
                    c64 vkp = V[k * ldv + p];
                    c64 vkq = V[k * ldv + q];
                    V[k * ldv + p] = c64_sub(c64_scale(vkp, c), c64_mul(vkq, s_neg));
                    V[k * ldv + q] = c64_add(c64_mul(vkp, s_pos), c64_scale(vkq, c));
                }
            }
        }
    }

    for (int i = 0; i < n; i++) {
        evals[i] = A[i * n + i].r;
    }

    /* Insertion sort ascending by eigenvalue */
    for (int i = 1; i < n; i++) {
        double key = evals[i];
        c64 col[MAX_MICS];
        for (int r = 0; r < n; r++) col[r] = V[r * ldv + i];
        int j = i - 1;
        while (j >= 0 && evals[j] > key) {
            evals[j + 1] = evals[j];
            for (int r = 0; r < n; r++) V[r * ldv + j + 1] = V[r * ldv + j];
            j--;
        }
        evals[j + 1] = key;
        for (int r = 0; r < n; r++) V[r * ldv + j + 1] = col[r];
    }
}

#endif /* ECHO_LINALG_C */
