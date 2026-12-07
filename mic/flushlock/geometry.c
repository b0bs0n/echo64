/* Array-agnostic microphone geometry, steering vectors, and diffuse coherence. */
#ifndef ECHO_GEOMETRY_C
#define ECHO_GEOMETRY_C

#include "common.h"

typedef struct {
    int num_mics;
    double pos[MAX_MICS][2];  /* Centered horizontal (x, y) in meters */
    double pos_z[MAX_MICS];   /* Optional vertical z in meters (used in 3D diffuse coherence) */
    int sample_rate;
    double c_sound;
    double diffraction_scale;
} ArrayGeometry;

static void geometry_init(
    ArrayGeometry *g,
    int num_mics,
    const double (*positions_xy)[2],
    int sample_rate,
    double c_sound,
    double diffraction_scale
) {
    memset(g, 0, sizeof(*g));
    g->num_mics = num_mics;
    g->sample_rate = sample_rate;
    g->c_sound = c_sound;
    g->diffraction_scale = diffraction_scale;

    double mx = 0.0, my = 0.0;
    for (int m = 0; m < num_mics; m++) {
        mx += positions_xy[m][0];
        my += positions_xy[m][1];
    }
    mx /= (double)num_mics;
    my /= (double)num_mics;
    for (int m = 0; m < num_mics; m++) {
        g->pos[m][0] = positions_xy[m][0] - mx;
        g->pos[m][1] = positions_xy[m][1] - my;
    }
}

/* Built-in Echo Dot 5th gen (dot5) 3-mic L-array geometry from devices.json. */
static void geometry_init_dot5(ArrayGeometry *g) {
    static const double dot5_pos[3][2] = {
        { 0.00172,  0.01668},
        {-0.01035, -0.00230},
        { 0.00863, -0.01438},
    };
    geometry_init(g, 3, dot5_pos, 16000, 343.0, 1.0);
}

/* Built-in Echo Pop 1st gen (churro) 3-mic isosceles table-plane geometry:
 * 29.4 mm front-to-side, 52.1 mm side-to-side; ch1 front (+x), ch0 viewer's right (-y), ch2 viewer's left (+y).
 * The PCB tilts ~54 deg front-up, raising ch1 by ~18.8 mm (true 3D front-to-side spacing ~34.9 mm for gamma_diff). */
static void geometry_init_churro(ArrayGeometry *g) {
    static const double churro_pos[3][2] = {
        {-0.00456, -0.02607},
        { 0.00912,  0.00000},
        {-0.00456,  0.02607},
    };
    geometry_init(g, 3, churro_pos, 16000, 343.0, 1.0);
    g->pos_z[1] = 0.0188;
}

#if MAX_MICS >= 4
/* Built-in Echo 2nd gen (radar) 4-mic subset {0, 2, 4, 6}: 3 equilateral outer mics (62.4 mm) + center (36 mm). */
static void geometry_init_radar4(ArrayGeometry *g) {
    static const double radar4_pos[4][2] = {
        {-0.01112,  0.03424}, /* mic 0 (108 deg) */
        {-0.02409, -0.02675}, /* mic 2 (228 deg) */
        { 0.03521, -0.00748}, /* mic 4 (348 deg) */
        { 0.00000,  0.00000}, /* mic 6 (center)  */
    };
    geometry_init(g, 4, radar4_pos, 16000, 343.0, 1.0);
}
#endif

static double geometry_max_spacing(const ArrayGeometry *g) {
    double d_max = 0.0;
    for (int i = 0; i < g->num_mics; i++) {
        for (int j = i + 1; j < g->num_mics; j++) {
            double dx = g->pos[i][0] - g->pos[j][0];
            double dy = g->pos[i][1] - g->pos[j][1];
            double d = sqrt(dx * dx + dy * dy);
            if (d > d_max) d_max = d;
        }
    }
    return d_max;
}

static double angular_distance_deg(double a_deg, double b_deg) {
    double d = fmod(a_deg - b_deg + 180.0, 360.0);
    if (d < 0.0) d += 360.0;
    return d - 180.0;
}

/* Compute plane-wave steering vector d[f, m] = exp(+j * 2*pi * f * (u . p_m) * scale / c).
 * Output layout: out[f * M + m] for f=0..n_freqs-1, m=0..M-1. */
static void geometry_steering_vec(
    const ArrayGeometry *g,
    const double *freqs,
    int n_freqs,
    double azimuth_deg,
    double scale,
    c64 *out
) {
    int M = g->num_mics;
    double rad = azimuth_deg * (M_PI / 180.0);
    double ux = cos(rad);
    double uy = sin(rad);
    double taus[MAX_MICS];
    for (int m = 0; m < M; m++) {
        taus[m] = scale * (ux * g->pos[m][0] + uy * g->pos[m][1]) / g->c_sound;
    }
    for (int f = 0; f < n_freqs; f++) {
        double w = 2.0 * M_PI * freqs[f];
        for (int m = 0; m < M; m++) {
            double ph = w * taus[m];
            out[f * M + m] = c64_make(cos(ph), sin(ph));
        }
    }
}

/* Compute 3D isotropic diffuse coherence matrix gamma[f, m, n] = sinc(2 * f * d_mn / c).
 * Note: numpy.sinc(x) = sin(pi * x) / (pi * x), so sinc(2*f*d/c) = sin(2*pi*f*d/c)/(2*pi*f*d/c). */
static void geometry_diffuse_coherence(
    const ArrayGeometry *g,
    const double *freqs,
    int n_freqs,
    double diag_reg,
    c64 *gamma_out /* [n_freqs * M * M] */
) {
    int M = g->num_mics;
    double dist[MAX_MICS][MAX_MICS];
    for (int i = 0; i < M; i++) {
        for (int j = 0; j < M; j++) {
            double dx = g->pos[i][0] - g->pos[j][0];
            double dy = g->pos[i][1] - g->pos[j][1];
            double dz = g->pos_z[i] - g->pos_z[j];
            dist[i][j] = sqrt(dx * dx + dy * dy + dz * dz);
        }
    }
    for (int f = 0; f < n_freqs; f++) {
        c64 *G = &gamma_out[f * M * M];
        for (int i = 0; i < M; i++) {
            for (int j = 0; j < M; j++) {
                double val;
                if (i == j) {
                    val = 1.0 + diag_reg;
                } else {
                    double arg = 2.0 * M_PI * freqs[f] * dist[i][j] / g->c_sound;
                    val = (fabs(arg) < 1e-12) ? 1.0 : (sin(arg) / arg);
                }
                G[i * M + j] = c64_make(val, 0.0);
            }
        }
    }
}

#endif /* ECHO_GEOMETRY_C */
