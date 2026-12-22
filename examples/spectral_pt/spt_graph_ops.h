/* spt_graph_ops.h - instruction set and record layout of the material graph
 * interpreter, shared by spt_graph.h (C and CUDA) and vk/spt_graph.comp.
 *
 * An instruction is four words:
 *   w0  op | dst << 8 | ext << 16
 *   w1  a | b << 16        w2  c | d << 16        w3  imm
 * An operand is a register (0..31), or with SPT_GS_CONST a vec4 of the
 * program's constants; with SPT_GS_X its x lane fills all four. Every register
 * is a vec4; the compiler knows how many lanes mean something. */
#ifndef SPT_GRAPH_OPS_H_
#define SPT_GRAPH_OPS_H_

#define SPT_G_NREG 32
#define SPT_GS_CONST 0x8000u
#define SPT_GS_X 0x4000u
#define SPT_GS_INDEX 0x3fffu

/* lanewise */
#define SPT_G_ADD 1u
#define SPT_G_SUB 2u
#define SPT_G_MUL 3u
#define SPT_G_DIV 4u
#define SPT_G_MIN 5u     /* a < b ? a : b */
#define SPT_G_MAX 6u     /* a > b ? a : b */
#define SPT_G_POW 7u
#define SPT_G_ATAN2 8u
#define SPT_G_SIN 9u
#define SPT_G_COS 10u
#define SPT_G_TAN 11u
#define SPT_G_ASIN 12u
#define SPT_G_ACOS 13u
#define SPT_G_ATAN 14u
#define SPT_G_SQRT 15u
#define SPT_G_LOG 16u
#define SPT_G_EXP 17u
#define SPT_G_ABS 18u
#define SPT_G_FLOOR 19u
#define SPT_G_CEIL 20u
#define SPT_G_ROUND 21u  /* half away from zero */
#define SPT_G_SELGT 22u  /* a > b ? c : d */
#define SPT_G_SELGE 23u  /* a >= b ? c : d */
#define SPT_G_SELEQ 24u  /* a == b ? c : d */
#define SPT_G_CLAMP 25u  /* a < b ? b : a > c ? c : a */
#define SPT_G_MIX 26u    /* b * (1 - c) + a * c */
#define SPT_G_LERP 27u   /* b + c * (a - b) */
/* across lanes */
#define SPT_G_DOT 32u    /* the first ext lanes, into every lane */
#define SPT_G_CROSS 33u
#define SPT_G_SWIZ 34u   /* imm: 4 bits per lane: 0-3 lane of a, 4 = 0, 5 = 1 */
#define SPT_G_PACK 35u   /* a.x, b.x, c.x, d.x */
#define SPT_G_RGB2HSV 36u
#define SPT_G_HSV2RGB 37u
/* noise: ext = width of the result (1..4) */
#define SPT_G_NOISE2 40u
#define SPT_G_NOISE3 41u
#define SPT_G_FRACT2 42u /* b octaves, c lacunarity, d diminish */
#define SPT_G_FRACT3 43u
#define SPT_G_CELL2 44u
#define SPT_G_CELL3 45u
#define SPT_G_WORLEY 46u /* b jitter; ext = width | style << 4 | 3d << 5 */
/* scene */
#define SPT_G_GEOM 50u   /* ext: SPT_GG_* */
#define SPT_G_TEX 51u    /* a uv, b default; w2 = first texel; imm = w-1 | (h-1) << 16; ext = SPT_GT_* */
#define SPT_G_TEXS 52u   /* as TEX, 8 coefficients of a spectral texel into dst and dst + 1 */
#define SPT_G_NORMALMAP 53u /* a = texel, b = scale */
/* results */
#define SPT_G_OUT 60u    /* the first ext lanes of a to record[imm] on */
#define SPT_G_OUTRGB 61u /* colour a through the uplift rows at constants imm.. to record[ext + lane] */
#define SPT_G_OUTS8 62u  /* cosine coefficients a, b, likewise */
#define SPT_G_OUTTAB 63u /* the 81-bin spectrum at tex[imm], likewise */

#define SPT_GG_UV 0u
#define SPT_GG_P 1u
#define SPT_GG_N 2u
#define SPT_GG_T 3u
#define SPT_GG_B 4u
#define SPT_GG_V 5u
#define SPT_GG_RND 6u /* uniform in [0,1), one per hit: draws a layer stack */

#define SPT_GT_SRGB 1u
#define SPT_GT_CLOSEST 2u
#define SPT_GT_U 4u  /* address modes, 2 bits each: 0 periodic, 1 clamp, 2 mirror, 3 constant */
#define SPT_GT_V 16u
/* bits 6-15: 0 = no mip levels; else levels follow the image, each half the size
 * down to 1x1, and 512 + 8 log2 of the texture coordinate's scale to the surface's uv */
#define SPT_GT_LOD 64u

/* The record of a hit, in floats: the SPT_LB_* parameters, then */
#define SPT_GR_BASEW 29u /* base_weight */
#define SPT_GR_SSW 30u   /* subsurface_weight */
#define SPT_GR_BASE 31u  /* colours at the path's first three wavelengths */
#define SPT_GR_COATC 34u
#define SPT_GR_SSC 37u
#define SPT_GR_NORMAL 40u /* unit shading normal, on the viewer's side */
#define SPT_GR_TRANS 43u  /* glass: transmission_weight, transmission_depth, */
#define SPT_GR_TDEPTH 44u
#define SPT_GR_TSCAT 45u  /* the mean of transmission_scatter, */
#define SPT_GR_TRANSC 46u /* and transmission_color at the first three wavelengths */
#define SPT_GR_EMIT 49u  /* emission: factors of the material's ke spectrum at the first */
#define SPT_GR_EMITS 52u /* three wavelengths, and the strength */
#define SPT_GR_SCALE 53u /* factor of the whole BSDF at the first three wavelengths, */
#define SPT_GR_SCALES 56u /* and its scalar part */
#define SPT_GR_N 57u

/* SptMatK.g_flags */
#define SPT_GF_KD 1u     /* the base colour is the material's Kd texture */
#define SPT_GF_NORMAL 2u /* the program writes SPT_GR_NORMAL */
#define SPT_GF_GLASS 4u  /* transmission_weight may be positive */
#define SPT_GF_EMIT 16u  /* the graph writes SPT_GR_EMIT; spt_k_emit applies it to light samples */
#define SPT_GF_SCALE 32u /* the program writes SPT_GR_SCALE */
#define SPT_GF_THIN 8u   /* thin walls: transmitted light goes straight on */

#endif
