/* Random rows for the wave-diffraction GPU tests: metal and coat (some over skin),
 * first and all orders, partial and full weight, half the pairs near the mirror. */
static uint64_t g_state = 0x853c49e6748fea9bULL;
static float rnd(void) {
    g_state = g_state * 6364136223846793005ULL + 1442695040888963407ULL;
    return (float)(uint32_t)(g_state >> 40) * 0x1p-24f;
}
typedef struct {
    LbsParams p;
    LbV wo, wi;
    float nm[3], r[4];
    uint32_t seed;
    LbsWave w;
} WaveRow;                      /* 109 words */
static void wave_row(int i, WaveRow *o) {
    memset(o, 0, sizeof *o);
    LbsParams *p = &o->p;
    int coat = i & 1, orders = i >> 1 & 1;
    p->base_weight = 1.0f; p->base_metalness = coat ? 0.0f : 1.0f;
    p->specular_weight = 1.0f; p->specular_roughness = 0.2f + 0.8f * rnd(); p->specular_ior = 1.3f + 0.5f * rnd();
    p->base_color[0] = 0.3f + 0.6f * rnd();
    for (int k = 1; k < 8; ++k) p->base_color[k] = (rnd() - 0.5f) * 0.3f / (float)k;
    if (coat) {
        p->coat_weight = i & 4 ? 1.0f : 0.05f + 0.9f * rnd();
        p->coat_roughness = 0.2f + 0.8f * rnd(); p->coat_ior = 1.3f + 0.5f * rnd();
        p->coat_color[0] = 1.0f;
        if (i & 8) {
            p->subsurface_weight = 1.0f; p->skin.weight = 1.0f; p->skin.melanin = 0.05f; p->skin.eumelanin = 0.9f;
            p->skin.epidermis = 60.0f; p->skin.blood = 0.02f; p->skin.oxygen = 0.75f;
        }
    }
    if (i % 5 == 0) {           /* dispersive: one wavelength in every lane */
        const float B[3] = {1.03961212f, 0.231792344f, 1.01046945f}, C[3] = {0.00600069867f, 0.0200179144f, 103.560653f};
        for (int k = 0; k < 3; ++k) { p->specular_b[k] = B[k]; p->specular_c[k] = C[k]; }
    }
    lbs_prepare(p);
    float h = powf(10.0f, 3.0f * rnd()), l = 300.0f * powf(300.0f, rnd()), t = i % 3 ? 1.0f : 0.1f + 0.8f * rnd();
    LbsWave w = {t, h, l, t, h, l, (float)orders, 0.0f, 0.0f, 0.0f, 0.0f};
    if (i >> 5 & 1)             /* brushed; not from rnd(), to keep the other columns */
        w.correlation_length_v_nm = w.coat_correlation_length_v_nm = 300.0f * powf(300.0f, (float)(i * 40503u >> 4 & 4095) / 4096.0f);
    if (i >> 6 & 1) {           /* a finer scale as well */
        w.fine_height_rms_nm = 5.0f + (float)(i * 30011u >> 5 & 63);
        w.fine_correlation_length_nm = 200.0f + (float)(i * 50021u >> 3 & 1023);
    }
    o->w = w;
    for (int k = 0; k < 3; ++k) o->nm[k] = 380.0f + 400.0f * rnd();
    for (int k = 0; k < 4; ++k) o->r[k] = rnd();
    o->seed = (uint32_t)(rnd() * 16777216.0f);
    float z = i % 7 ? 0.05f + 0.95f * rnd() : 0.05f * rnd() + 1e-3f, a = 6.2831853f * rnd(), q = sqrtf(1.0f - z * z);
    o->wo = lb_v(q * cosf(a), q * sinf(a), z);
    z = 0.02f + 0.98f * rnd(); a = 6.2831853f * rnd(); q = sqrtf(1.0f - z * z);
    o->wi = lb_v(q * cosf(a), q * sinf(a), z);
    if (i >> 4 & 1) {           /* within a few lobe widths of the mirror */
        float d = 3.0f * o->nm[0] / l * rnd(), x = -o->wo.x + d * cosf(a), y = -o->wo.y + d * sinf(a), s = 1.0f - x * x - y * y;
        if (s > 1e-4f) o->wi = lb_v(x, y, sqrtf(s));
    }
}
/* Result: value.xyz, pdf, ok, weight.xyz, sample pdf, wi.xyz, transmitted, delta. */
#define WAVE_RES 16
typedef struct { int bad, flips; double worst; } WaveCmp;
static WaveCmp wave_compare(const float *want, const float *got, int n, double tol) {
    WaveCmp c = {0, 0, 0.0};
    for (int i = 0; i < n; ++i) {
        const float *a = want + (size_t)i * WAVE_RES, *b = got + (size_t)i * WAVE_RES;
        if (a[4] != b[4] || (a[4] != 0.0f && (a[12] != b[12] || a[13] != b[13]))) { ++c.flips; continue; }
        int bad = 0;
        for (int k = 0; k < (a[4] != 0.0f ? 12 : 4); ++k) {
            double e = fabs((double)a[k] - b[k]) / (1e-2 + fabs((double)a[k]));
            if (!(e <= c.worst)) c.worst = e;
            bad |= !(e < tol);
        }
        c.bad += bad;
    }
    return c;
}
