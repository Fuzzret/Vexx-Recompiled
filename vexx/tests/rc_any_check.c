/* Compares the renderer's any-program combiner shader (k_rc_any) with the
 * shader rc_source() writes for one program, on random programs and inputs.
 *
 *   cmake --build vexx/build --config Release --target rc_any_check
 *   rc_any_check [programs] [seed]
 *
 * Exit code 0: no program had more than a few pixels apart. A pixel or two may
 * be: a mux or an alpha test on a value that is exactly at its threshold. */
#include "../src/nv2a_d3d11_backend.c"

/* what the renderer wants from the rest of the program */
void vexx_prof_watch_this_thread(const char *name) { (void)name; }
int vexx_bug_report(const char *graphics) { (void)graphics; return 0; }
int vexx_level_request(const char *path) { (void)path; return 0; }
int vexx_level_state(void) { return 1; }
const char *vexx_game_dir(void) { return "."; }
/* and what the toolkit's kernel wants from the generated code */
void *recomp_lookup(uint32_t va) { (void)va; return NULL; }
void *recomp_lookup_manual(uint32_t va) { (void)va; return NULL; }

#define SZ 64
static uint32_t s_rnd = 1;
static uint32_t rnd(void) { s_rnd ^= s_rnd << 13; s_rnd ^= s_rnd >> 17; s_rnd ^= s_rnd << 5; return s_rnd; }
static uint32_t rnd32(void) { return rnd() ^ (rnd() << 16); }
static float rndf(float lo, float hi) { return lo + (hi - lo) * (float)(rnd() & 0xFFFF) / 65535.0f; }

/* Four input bytes: any register, mostly the plain mappings, so that products
 * do not all end up at 0 or 1. */
static uint32_t rnd_icw(void)
{
    static const uint8_t map[8] = { 0, 0, 0, 1, 1, 6, 6, 0xFF };
    static const uint8_t reg[16] = { 4, 5, 8, 9, 10, 11, 12, 13, 1, 2, 3, 0, 8, 9, 12, 13 };
    uint32_t w = 0;
    int i;
    for (i = 0; i < 4; i++) {
        uint32_t m = map[rnd() & 7];
        if (m == 0xFF) m = rnd() & 7;
        w = w << 8 | m << 5 | (rnd() & 0x10) | reg[rnd() & 15];
    }
    return w;
}

/* An output word: three destinations, and the flags in `also` << 18. */
static uint32_t rnd_ocw(uint32_t also)
{
    static const uint8_t dst[8] = { 0, 0, 12, 13, 12, 13, 8, 9 };
    uint32_t w = dst[rnd() & 7] | dst[rnd() & 7] << 4 | dst[rnd() & 7] << 8;
    if (!(rnd() & 3)) w |= (rnd() & 7) << 12;               /* dot products, mux */
    if (!(rnd() & 3)) w |= (rnd() % 7) << 15;               /* scale and bias */
    if (!(rnd() & 1)) w |= (rnd() & also) << 18;            /* blue to alpha */
    if (!(rnd() & 7)) w = (w & ~0xFFFu) | (rnd() & 0xFFF);   /* any register at all */
    return w;
}

static ID3D11Texture2D *make(DXGI_FORMAT f, UINT bind, D3D11_USAGE u, UINT cpu, const void *px, UINT pitch, UINT n)
{
    D3D11_TEXTURE2D_DESC d;
    D3D11_SUBRESOURCE_DATA in;
    ID3D11Texture2D *t = NULL;
    memset(&d, 0, sizeof d);
    d.Width = d.Height = n; d.MipLevels = d.ArraySize = 1; d.Format = f; d.SampleDesc.Count = 1;
    d.BindFlags = bind; d.Usage = u; d.CPUAccessFlags = cpu;
    in.pSysMem = px; in.SysMemPitch = pitch; in.SysMemSlicePitch = 0;
    ID3D11Device_CreateTexture2D(s_dev, &d, px ? &in : NULL, &t);
    return t;
}

static void grab(ID3D11Texture2D *rt, ID3D11Texture2D *stage, uint8_t *out)
{
    D3D11_MAPPED_SUBRESOURCE m;
    int y;
    ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)stage, (ID3D11Resource *)rt);
    ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)stage, 0, D3D11_MAP_READ, 0, &m);
    for (y = 0; y < SZ; y++) memcpy(out + y * SZ * 4, (uint8_t *)m.pData + y * m.RowPitch, SZ * 4);
    ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)stage, 0);
}

int main(int argc, char **argv)
{
    int programs = argc > 1 ? atoi(argv[1]) : 300, i, k, st, bad = 0, near_ = 0, seen = 0;
    ID3D11Texture2D *rt, *stage;
    ID3D11RenderTargetView *rtv;
    ID3D11ShaderResourceView *col[4], *dep[4];
    ID3D11SamplerState *smp, *cmp;
    static uint8_t a[SZ * SZ * 4], b[SZ * SZ * 4];
    float *f = (float *)malloc(16 * 16 * 4);
    uint32_t *px = (uint32_t *)malloc(16 * 16 * 4);
    D3D11_SAMPLER_DESC sd;
    D3D11_VIEWPORT vp = { 0, 0, SZ, SZ, 0, 1 };

    s_rnd = argc > 2 ? (uint32_t)atoi(argv[2]) * 7919u + 1u : 1u;
    _putenv_s("VEXX_SHADER_CACHE", "0");
    _putenv_s("VEXX_GPU_ANY", "1");
    if (!device_init() || !rc_init()) { fprintf(stderr, "no device or no shader\n"); return 2; }
    for (i = 0; i < 1500 && !s_rc_any; i++) { Sleep(20); rc_jobs_collect(); }
    if (!s_rc_any) { fprintf(stderr, "no any-program shader\n"); return 2; }
    rt = make(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET, D3D11_USAGE_DEFAULT, 0, NULL, 0, SZ);
    stage = make(DXGI_FORMAT_R8G8B8A8_UNORM, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ, NULL, 0, SZ);
    ID3D11Device_CreateRenderTargetView(s_dev, (ID3D11Resource *)rt, NULL, &rtv);
    for (st = 0; st < 4; st++) {
        ID3D11Texture2D *t;
        for (k = 0; k < 256; k++) { px[k] = rnd32(); f[k] = rndf(0, 1); }
        t = make(DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 0, px, 64, 16);
        ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)t, NULL, &col[st]);
        t = make(DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 0, f, 64, 16);
        ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)t, NULL, &dep[st]);
    }
    memset(&sd, 0, sizeof sd);
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    ID3D11Device_CreateSamplerState(s_dev, &sd, &smp);
    sd.Filter = D3D11_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT;
    sd.ComparisonFunc = D3D11_COMPARISON_LESS_EQUAL;
    ID3D11Device_CreateSamplerState(s_dev, &sd, &cmp);

    for (i = 0; i < programs; i++) {
        Nv2aCombiner rc;
        RcConsts pc;
        RcVertex v[6];
        uint32_t bound = 0, clip = rnd() & 0xFFFF, bump = 0, in[4] = { 0, 0, 0, 0 }, n = 1 + rnd() % 8;
        ID3DBlob *blob;
        ID3D11PixelShader *own;
        D3D11_MAPPED_SUBRESOURCE m;
        UINT stride = sizeof(RcVertex), offset = 0;
        static const float clear[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
        int pass, diff = 0, worst = 0, drawn = 0;

        memset(&rc, 0, sizeof rc);
        rc.control = n | ((rnd() & 1) | (rnd() & 0x110)) << 8;
        for (k = 0; k < (int)n; k++) {
            rc.color_icw[k] = rnd_icw(); rc.alpha_icw[k] = rnd_icw();
            rc.color_ocw[k] = rnd_ocw(3); rc.alpha_ocw[k] = rnd_ocw(0);
        }
        rc.color_ocw[n - 1] = (rc.color_ocw[n - 1] & ~0xF00u) | 0xC00u;     /* something reaches r0 */
        if (rnd() & 3) {
            rc.final0 = rnd_icw(); rc.final1 = (rnd_icw() & 0xFFFFFF00u) | (rnd() & 0xE0);
            if (rnd() & 1) rc.final0 = (rc.final0 & 0xFFFFFF00u) | 0x0C;
        }
        for (st = 0; st < 4; st++) {
            uint32_t mode = rnd() % 10, r = rnd();
            if (mode == 5 && (rnd() & 7)) mode = 1;                 /* clip planes hide the rest */
            rc.stage_program |= mode << (st * 5);
            if (r & 7) bound |= 1u << st;
            if ((bound >> st & 1) && mode >= 1 && mode <= 3 && !(r & 0x30)) bound |= RC_SHADOW(st);
            if ((bound >> st & 1) && !(bound & RC_SHADOW(st)) && (r & 0x40)) bound |= RC_BUMP(st);
            in[st] = rnd() % 4;
            if (mode == 6 || mode == 7) bump |= in[st] << (st * 4);
        }
        memset(&pc, 0, sizeof pc);
        pc.alpha_test = !(rnd() & 7); pc.alpha_func = 0x200 + rnd() % 8; pc.alpha_ref = rndf(0, 1);
        for (k = 0; k < (int)((sizeof pc - offsetof(RcConsts, c0)) / 4); k++) pc.c0[0][k] = rndf(0, 1);
        for (st = 0; st < 4; st++) for (k = 0; k < 4; k++) pc.bmat[st][k] = rndf(-0.5f, 0.5f);
        for (k = 0; k < 6; k++) {
            static const float xy[6][2] = { {-1,-1}, {-1,1}, {1,1}, {-1,-1}, {1,1}, {1,-1} };
            int c;
            v[k].pos[0] = xy[k][0]; v[k].pos[1] = xy[k][1]; v[k].pos[2] = 0.5f; v[k].pos[3] = 1.0f;
            v[k].d0 = rnd32(); v[k].d1 = rnd32(); v[k].fog = rndf(0, 1);
            for (st = 0; st < 4; st++) {
                for (c = 0; c < 4; c++) v[k].tc[st][c] = rndf(-0.4f, 1.6f);
                v[k].tc[st][3] = rndf(0.7f, 1.4f);
                if (bound & RC_SHADOW(st)) v[k].tc[st][2] *= 16777215.0f;
            }
        }
        rc_source(&rc, bound, clip, in);
        blob = compile_src(s_src, s_srclen, "ps_rc", s_ps_target);
        own = rc_create(blob);
        if (blob) ID3D10Blob_Release(blob);
        if (!own) { printf("program %d: its own shader does not build\n", i); bad++; continue; }
        if (!rc_buffer(&s_rc_vb, &s_rc_vb_cap, &s_rc_vb_pos, 6, 1024, sizeof(RcVertex), D3D11_BIND_VERTEX_BUFFER, &m)) return 2;
        memcpy((RcVertex *)m.pData + s_rc_vb_pos, v, sizeof v);
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_rc_vb, 0);
        ID3D11DeviceContext_UpdateSubresource(s_ctx, (ID3D11Resource *)s_rc_cb, 0, NULL, &pc, 0, 0);
        rc_any_setup(&rc, n, bound, clip, bump);
        for (pass = 0; pass < 2; pass++) {
            ID3D11DeviceContext_ClearRenderTargetView(s_ctx, rtv, clear);
            ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 1, &rtv, NULL);
            ID3D11DeviceContext_RSSetViewports(s_ctx, 1, &vp);
            ID3D11DeviceContext_RSSetState(s_ctx, s_rs);
            ID3D11DeviceContext_IASetInputLayout(s_ctx, s_rc_layout);
            ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            ID3D11DeviceContext_IASetVertexBuffers(s_ctx, 0, 1, &s_rc_vb, &stride, &offset);
            ID3D11DeviceContext_VSSetShader(s_ctx, s_rc_vs, NULL, 0);
            ID3D11DeviceContext_PSSetShader(s_ctx, pass ? s_rc_any : own, NULL, 0);
            ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 0, 1, &s_rc_cb);
            ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 1, 1, &s_rc_any_cb);
            for (st = 0; st < 4; st++) {
                ID3D11DeviceContext_PSSetShaderResources(s_ctx, st, 1, bound & RC_SHADOW(st) ? &dep[st] : &col[st]);
                ID3D11DeviceContext_PSSetSamplers(s_ctx, st, 1, &smp);
                ID3D11DeviceContext_PSSetSamplers(s_ctx, 4 + st, 1, &cmp);
            }
            ID3D11DeviceContext_Draw(s_ctx, 6, s_rc_vb_pos);
            grab(rt, stage, pass ? b : a);
        }
        s_rc_vb_pos += 6;
        ID3D11PixelShader_Release(own);
        for (k = 0; k < SZ * SZ; k++) {
            int c, d = 0;
            for (c = 0; c < 4; c++) { int e = abs(a[k * 4 + c] - b[k * 4 + c]); if (e > d) d = e; }
            if (d > 2) diff++;
            if (d > worst) worst = d;
            if (a[k * 4] != 64 || a[k * 4 + 1] != 127 || a[k * 4 + 2] != 191) drawn++;
        }
        {   /* a picture: more than a few different colours in it */
            uint32_t c[16], col_;
            int nc = 0, q;
            for (k = 0; k < SZ * SZ && nc < 16; k += 7) {
                memcpy(&col_, a + k * 4, 4);
                for (q = 0; q < nc && c[q] != col_; q++) {}
                if (q == nc) c[nc++] = col_;
            }
            if (nc == 16) seen++;
            if (getenv("RC_CHECK_VERBOSE")) printf("program %d: %d drawn, %d colours, first %08X\n", i, drawn, nc, c[0]);
        }
        if (diff) {
            int far_ = diff > SZ * SZ / 50;
            if (far_) bad++; else near_++;
            printf("program %d: %d of %d pixels apart, by up to %d (stages %u, control %06X, textures %05X, bound %03X, drawn %d)%s\n",
                   i, diff, SZ * SZ, worst, n, rc.control, rc.stage_program, bound, drawn, far_ ? "  BAD" : "");
        }
    }
    printf("%d programs (%d with a picture): %d differ, %d with a few pixels at a threshold\n",
           programs, seen, bad, near_);
    return bad ? 1 : 0;
}
