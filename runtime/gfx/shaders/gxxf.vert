/* The transform unit on the GPU: position, lighting and texture coordinate
 * generation per vertex, from the raw attributes the stream carries.
 *
 * This is raster.c's `transform`/`project`/`to_screen` and vertex.c's
 * texgen and `light_channel`, line for line, including their quirks (which
 * matrix rows count as present, the per-vertex depth clamp, the 8-bit
 * rounding of a lit colour), so the two paths draw the same picture. What
 * the CPU did by clipping at the near plane the GPU does by its own clip
 * volume: depth 0 is GX's near plane, and only the far side is clamped.
 *
 * The outputs are exactly gx.vert's, so gxtev.frag serves both. */
#version 450

layout(location = 0)  in vec3  in_pos;
layout(location = 1)  in vec3  in_nrm;
layout(location = 2)  in vec3  in_bt0;
layout(location = 3)  in vec3  in_bt1;
layout(location = 4)  in uint  in_col0;      /* ARGB */
layout(location = 5)  in uint  in_col1;
layout(location = 6)  in vec4  in_tc01;      /* u0 v0 u1 v1 */
layout(location = 7)  in vec4  in_tc23;
layout(location = 8)  in vec4  in_tc45;
layout(location = 9)  in vec4  in_tc67;
layout(location = 10) in uvec3 in_mtx;       /* bytes: pos, tex0..tex7 */

layout(location = 0) out vec4 v_colour;
layout(location = 1) out vec3 v_uv[4];

layout(std140, set = 1, binding = 0) uniform Xf {
    vec4  mtx[64];       /* XF 0x000-0x0FF: 64 rows of four */
    vec4  nrm[24];       /* XF 0x400-0x45F: 96 floats */
    vec4  post[64];      /* XF 0x500-0x5FF */
    uvec4 light[32];     /* XF 0x600-0x67F: eight lights of sixteen words */
    uvec4 chan;          /* colour0, colour1, alpha0, alpha1 control */
    uvec4 matamb;        /* material 0, 1, ambient 0, 1 (RGBA) */
    uvec4 texgen[8];     /* x: config, y: post-transform info */
    ivec4 unit;          /* coordinate set per texture unit, -1 = none */
    uvec4 misc;          /* x: texgens, y: dual texture, z: ortho, w: no texgen */
    vec4  proj0;         /* p0 p1 p2 p3 */
    vec4  proj1;         /* p4 p5 */
    vec4  vp0;           /* wx wy wz ox */
    vec4  vp1;           /* oy oz */
    vec4  scr;           /* x: horizontal squeeze, y: target width, z: height */
} X;

float mtxf(uint i)  { i &= 255u; return X.mtx[i >> 2][i & 3u]; }
float postf(uint i) { i &= 255u; return X.post[i >> 2][i & 3u]; }
float nrmf(uint i)  { i %= 96u;  return X.nrm[i >> 2][i & 3u]; }
float lightf(uint i) { return uintBitsToFloat(X.light[i >> 2][i & 3u]); }
uint  lightu(uint i) { return X.light[i >> 2][i & 3u]; }

uint mtxbyte(uint k)
{
    uint w = k < 4u ? in_mtx.x : (k < 8u ? in_mtx.y : in_mtx.z);
    return (w >> (8u * (k & 3u))) & 0xFFu;
}

vec4 rgba_of(uint rgba)       /* the XF registers' RGBA */
{
    return vec4(float((rgba >> 24) & 0xFFu), float((rgba >> 16) & 0xFFu),
                float((rgba >> 8) & 0xFFu), float(rgba & 0xFFu)) / 255.0;
}

vec4 lit(uint ctrl, vec4 m, vec4 a, vec3 pos, vec3 n, bool alpha)
{
    if ((ctrl & 2u) == 0u) return m;
    vec4 acc = a;
    uint mask = ((ctrl >> 2) & 0xFu) | (((ctrl >> 11) & 0xFu) << 4);
    uint dfn = (ctrl >> 7) & 3u, afn = (ctrl >> 9) & 3u;
    for (uint i = 0u; i < 8u; ++i) {
        if ((mask & (1u << i)) == 0u) continue;
        uint b = i * 16u;
        vec3 ca = vec3(lightf(b + 4u), lightf(b + 5u), lightf(b + 6u));
        vec3 da = vec3(lightf(b + 7u), lightf(b + 8u), lightf(b + 9u));
        vec3 lp = vec3(lightf(b + 10u), lightf(b + 11u), lightf(b + 12u));
        vec3 ld = vec3(lightf(b + 13u), lightf(b + 14u), lightf(b + 15u));
        vec4 col = rgba_of(lightu(b + 3u));
        vec3 ldir = lp - pos;
        float attn, d;
        if (afn == 3u) {
            float dist2 = dot(ldir, ldir), dist = sqrt(dist2);
            if (dist > 0.0) ldir /= dist;
            float cosa = max(dot(ldir, ld), 0.0);
            attn = max(ca.x + ca.y * cosa + ca.z * cosa * cosa, 0.0);
            float den = da.x + da.y * dist + da.z * dist2;
            attn = den != 0.0 ? attn / den : 0.0;
        } else if (afn == 1u) {
            float len = length(ldir);
            if (len > 0.0) ldir /= len;
            float nd = dot(n, ldir);
            float s = dot(n, ld);
            s = (nd >= 0.0 && s > 0.0) ? s : 0.0;
            vec3 dn = da;
            if (dfn != 0u) { float dl = length(dn); if (dl > 0.0) dn /= dl; }
            attn = max(ca.x + ca.y * s + ca.z * s * s, 0.0);
            float den = dn.x + dn.y * s + dn.z * s * s;
            attn = den != 0.0 ? attn / den : 0.0;
        } else {
            float len = length(ldir);
            if (len > 0.0) ldir /= len; else ldir = n;
            attn = 1.0;
        }
        if (dfn == 0u) d = 1.0;
        else { d = dot(n, ldir); if (dfn == 2u && d < 0.0) d = 0.0; }
        if (alpha) acc.a += attn * d * col.a;
        else acc.rgb += attn * d * col.rgb;
    }
    return m * clamp(acc, 0.0, 1.0);
}

vec2 rawtc(uint i)
{
    vec4 p = i < 2u ? in_tc01 : (i < 4u ? in_tc23 : (i < 6u ? in_tc45 : in_tc67));
    return (i & 1u) != 0u ? p.zw : p.xy;
}

/* One generated coordinate, as vertex.c makes it: (s, t, q) with the
 * per-pixel divide left to the fragment shader. */
vec3 texgen(uint i)
{
    vec2 raw = rawtc(i);
    if (X.misc.w != 0u || i >= X.misc.x) return vec3(raw, 1.0);
    uint cfg = X.texgen[i].x;
    uint stq = (cfg >> 1) & 1u, abc1 = (cfg >> 2) & 1u;
    uint type = (cfg >> 4) & 7u, srow = (cfg >> 7) & 0x1Fu;
    uint row = mtxbyte(1u + i);
    vec3 src;
    if (type != 0u) return vec3(raw, 1.0);
    if (srow == 0u) src = in_pos;
    else if (srow == 1u) src = in_nrm;
    else if (srow == 3u) src = in_bt0;
    else if (srow == 4u) src = in_bt1;
    else if (srow >= 5u && srow <= 12u) src = vec3(rawtc(srow - 5u), 1.0);
    else return vec3(raw, 1.0);
    if (isnan(src.x)) src.x = 1.0;
    if (isnan(src.y)) src.y = 1.0;
    if (isnan(src.z)) src.z = 1.0;
    bool ident = row >= 60u || row * 4u + (stq != 0u ? 12u : 8u) > 256u;
    vec4 r0 = ident ? vec4(1, 0, 0, 0) : vec4(mtxf(row * 4u), mtxf(row * 4u + 1u), mtxf(row * 4u + 2u), mtxf(row * 4u + 3u));
    vec4 r1 = ident ? vec4(0, 1, 0, 0) : vec4(mtxf(row * 4u + 4u), mtxf(row * 4u + 5u), mtxf(row * 4u + 6u), mtxf(row * 4u + 7u));
    vec4 r2 = ident ? vec4(0, 0, 1, 0) : vec4(mtxf(row * 4u + 8u), mtxf(row * 4u + 9u), mtxf(row * 4u + 10u), mtxf(row * 4u + 11u));
    vec4 h = abc1 != 0u ? vec4(src, 1.0) : vec4(src.xy, 1.0, 1.0);
    float s0 = dot(r0, h), t0 = dot(r1, h);
    float q0 = stq != 0u ? dot(r2, h) : 1.0;
    if (X.misc.y != 0u) {
        uint pi = X.texgen[i].y, pidx = pi & 0x3Fu;
        bool pid = !(pidx * 4u + 12u <= 256u);
        vec3 a = vec3(s0, t0, q0);
        if (((pi >> 8) & 1u) != 0u) { float len = length(a); if (len > 0.0) a /= len; }
        vec4 a1 = vec4(a, 1.0);
        s0 = pid ? a.x : dot(vec4(postf(pidx * 4u), postf(pidx * 4u + 1u), postf(pidx * 4u + 2u), postf(pidx * 4u + 3u)), a1);
        t0 = pid ? a.y : dot(vec4(postf(pidx * 4u + 4u), postf(pidx * 4u + 5u), postf(pidx * 4u + 6u), postf(pidx * 4u + 7u)), a1);
        q0 = pid ? a.z : dot(vec4(postf(pidx * 4u + 8u), postf(pidx * 4u + 9u), postf(pidx * 4u + 10u), postf(pidx * 4u + 11u)), a1);
    }
    if (stq == 0u) q0 = 1.0;
    if (q0 == 0.0) return vec3(clamp(s0 / 2.0, -1.0, 1.0), clamp(t0 / 2.0, -1.0, 1.0), 1.0);
    return vec3(s0, t0, q0);
}

void main()
{
    uint pm = mtxbyte(0u) & 0x3Fu;

    /* Position: raster.c position_matrix/transform (rows past the end
     * fall back to the first matrix). */
    uint row = pm * 4u;
    if (row + 12u > 256u) row = 0u;
    vec4 p = vec4(in_pos, 1.0);
    vec3 view = vec3(dot(X.mtx[row >> 2], p), dot(X.mtx[(row >> 2) + 1u], p),
                     dot(X.mtx[(row >> 2) + 2u], p));

    /* Projection: raster.c project, with the widescreen squeeze. */
    vec4 clip;
    if (X.misc.z != 0u) {
        clip = vec4(X.proj0.x * view.x + X.proj0.y, X.proj0.z * view.y + X.proj0.w,
                    X.proj1.x * view.z + X.proj1.y, 1.0);
    } else {
        clip = vec4(X.proj0.x * view.x + X.proj0.y * view.z,
                    X.proj0.z * view.y + X.proj0.w * view.z,
                    X.proj1.x * view.z + X.proj1.y, -view.z);
    }
    clip.x *= X.scr.x;

    /* Viewport, then back to the GPU's clip space - raster.c to_screen and
     * the vertex the CPU path builds, written without the divide so a
     * vertex behind the eye stays a clippable one. */
    float tw = X.scr.y, th = X.scr.z;
    float w = clip.w;
    gl_Position.x = clip.x * (2.0 * X.vp0.x / tw) + w * (2.0 * (X.vp0.w - 342.0) / tw - 1.0);
    gl_Position.y = -clip.y * (2.0 * X.vp0.y / th) + w * (1.0 - 2.0 * (X.vp1.x - 342.0) / th);
    gl_Position.z = min((clip.z * X.vp0.z + w * X.vp1.y) / 16777215.0, w);
    gl_Position.w = w;

    /* Lighting: vertex.c mgs_gx_light_vertex. */
    uint lrow = (pm * 4u) & 0xFFu;
    vec3 lpos = vec3(mtxf(lrow) * in_pos.x + mtxf(lrow + 1u) * in_pos.y + mtxf(lrow + 2u) * in_pos.z + mtxf(lrow + 3u),
                     mtxf(lrow + 4u) * in_pos.x + mtxf(lrow + 5u) * in_pos.y + mtxf(lrow + 6u) * in_pos.z + mtxf(lrow + 7u),
                     mtxf(lrow + 8u) * in_pos.x + mtxf(lrow + 9u) * in_pos.y + mtxf(lrow + 10u) * in_pos.z + mtxf(lrow + 11u));
    uint nb = ((pm & 31u) * 3u) % 96u;
    vec3 n = vec3(nrmf(nb) * in_nrm.x + nrmf(nb + 1u) * in_nrm.y + nrmf(nb + 2u) * in_nrm.z,
                  nrmf(nb + 3u) * in_nrm.x + nrmf(nb + 4u) * in_nrm.y + nrmf(nb + 5u) * in_nrm.z,
                  nrmf(nb + 6u) * in_nrm.x + nrmf(nb + 7u) * in_nrm.y + nrmf(nb + 8u) * in_nrm.z);
    { float l = length(n); if (l > 0.0) n /= l; }
    {
        uint cc = X.chan.x, ac = X.chan.z;
        uint vargb = in_col0;
        uint vrgba = (vargb << 8) | (vargb >> 24);
        vec4 c = lit(cc, rgba_of((cc & 1u) != 0u ? vrgba : X.matamb.x),
                     rgba_of((cc & 0x40u) != 0u ? vrgba : X.matamb.z), lpos, n, false);
        vec4 a = lit(ac, rgba_of((ac & 1u) != 0u ? vrgba : X.matamb.x),
                     rgba_of((ac & 0x40u) != 0u ? vrgba : X.matamb.z), lpos, n, true);
        /* Rounded to eight bits, as the CPU path stores it. */
        v_colour = floor(vec4(c.rgb, a.a) * 255.0 + 0.5) / 255.0;
    }

    for (int u = 0; u < 4; ++u) {
        int c = X.unit[u];
        if (c < 0) { v_uv[u] = vec3(0.0, 0.0, 1.0); continue; }
        vec3 t = texgen(uint(c));
        if (!(t.z > 1e-20 || t.z < -1e-20)) t.z = 1.0;
        v_uv[u] = t;
    }
}
