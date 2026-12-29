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
#define SPT_GR_BASEW 34u /* base_weight */
#define SPT_GR_SSW 35u   /* subsurface_weight */
#define SPT_GR_BASE 36u  /* colours at the path's first three wavelengths */
#define SPT_GR_COATC 39u
#define SPT_GR_SSC 42u
#define SPT_GR_NORMAL 45u /* unit shading normal, on the viewer's side */
#define SPT_GR_TRANS 48u  /* glass: transmission_weight, transmission_depth, */
#define SPT_GR_TDEPTH 49u
/* A negative shift selects direct coefficients. TRANSC and SCATC then
 * contain absorption and scattering per scene unit, with TDEPTH = 1. */
#define SPT_DIRECT_SIGMA (-1)
#define SPT_GR_TSCAT 50u  /* what keeps the absorption from being negative (spt_glass_sigma), */
#define SPT_GR_TRANSC 51u /* and transmission_color at the first three wavelengths */
#define SPT_GR_EMIT 54u  /* emission: factors of the material's ke spectrum at the first */
#define SPT_GR_EMITS 57u /* three wavelengths, and the strength */
#define SPT_GR_SCALE 58u /* factor of the whole BSDF at the first three wavelengths, */
#define SPT_GR_SCALES 61u /* and its scalar part */
#define SPT_GR_LOBE 62u  /* SPT_LOBE_*: the hit has this lobe instead of LightBSDF, */
#define SPT_GR_AX 63u    /* and SPT_LOBE_ANISO's GGX widths along the uv tangent and across */
#define SPT_GR_AY 64u
#define SPT_GR_SCATC 65u /* glass: transmission_scatter at the first three wavelengths */
#define SPT_GR_METAL_N 68u /* real index and extinction, three wavelengths each */
#define SPT_GR_METAL_K 71u
#define SPT_GR_STACK 74u /* four pairs of index and thickness (nm), outermost first */
#define SPT_GR_COAT_STACK 82u
#define SPT_GR_N 90u
#define SPT_GF_STACK 8192u
#define SPT_GF_HERO_SCATTER 16384u /* high contrast direct scattering spectrum */

/* Nested glass: the media a path is inside (spt_med in spt_kernel.h). */
#define SPT_MED_MAX 4
#define SPT_MED_W 5
#define SPT_MED_NOTE (1 + SPT_MED_W * SPT_MED_MAX) /* kept across samples: what was left out */
#define SPT_MED_N (SPT_MED_NOTE + 1)
#define SPT_NOTE_DEEP 1 /* a medium beyond SPT_MED_MAX */
#define SPT_NOTE_CROSS 4 /* glass meshes of the same priority cross */

/* Lobes that LightBSDF lacks. Their colour is the base colour, their roughness SPT_LB_ROUGH. The
 * sheen lobes are divided by the albedo fits that weight them against what lies below. */
#define SPT_LOBE_TRANSLUCENT 1.0f /* Lambertian to the other side */
#define SPT_LOBE_CONTY 2.0f       /* Conty-Kulla sheen */
#define SPT_LOBE_ZELTNER 3.0f     /* Zeltner's sheen, a linearly transformed cosine */
#define SPT_LOBE_ANISO 4.0f       /* anisotropic GGX metal */
#define SPT_LOBE_HAIR 5.0f        /* Chiang et al.'s hair; its parameters are in the slots below */
#define SPT_GR_HAIR_TT SPT_GR_SSC       /* colours of TT and TRT; R's is the base colour */
#define SPT_GR_HAIR_TRT SPT_GR_COATC
#define SPT_GR_HAIR_T SPT_GR_TRANSC     /* exp(-absorption) */
#define SPT_GR_HAIR_TILT 12u             /* cuticle_angle, in the coat index; the index is SPT_LB_IOR */
/* variance and azimuthal scale: R in AX, AY, TT in SPT_LB_ROUGH, SPT_LB_COAT_ROUGH, TRT in TDEPTH, TSCAT */

/* SptMatK.g_flags */
#define SPT_GF_KD 1u     /* the base colour is the material's Kd texture */
#define SPT_GF_NORMAL 2u /* the program writes SPT_GR_NORMAL */
#define SPT_GF_GLASS 4u  /* transmission_weight may be positive */
#define SPT_GF_EMIT 16u  /* the graph writes SPT_GR_EMIT; spt_k_emit applies it to light samples */
#define SPT_GF_SCALE 32u /* the program writes SPT_GR_SCALE */
#define SPT_GF_LOBE 64u  /* the program may write SPT_GR_LOBE */
#define SPT_GF_ANISO 128u /* needs the albedo table of SPT_LOBE_ANISO */
#define SPT_GF_POLISH 512u /* set by the host for spt_light.h: opaque, smooth in places (spt_polished) */
#define SPT_GF_MIRROR 256u /* set by the host for spt_light.h: smooth metal or a clear, smooth thin wall */
#define SPT_GF_VARY 1024u /* the absorption of this glass depends on where it is met */
#define SPT_GF_NK 4096u /* explicit spectral conductor index */
#define SPT_GF_FILM 2048u /* film parameters can change at each hit */
#define SPT_GF_THIN 8u   /* thin walls: transmitted light goes straight on */

#endif
