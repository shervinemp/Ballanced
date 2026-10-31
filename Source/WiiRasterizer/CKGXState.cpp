// Translation of the Virtools (Direct3D 7-style) fixed-function state into GX.

#include "CKGXRasterizer.h"

#include "WiiSystem.h"

#include <math.h>
#include <string.h>

namespace
{
    GXColor ToGXColor(CKDWORD argb)
    {
        GXColor color = {(u8)(argb >> 16), (u8)(argb >> 8), (u8)argb, (u8)(argb >> 24)};
        return color;
    }

    u8 ToByte(float value)
    {
        if (value <= 0.0f)
            return 0;
        if (value >= 1.0f)
            return 255;
        return (u8)(value * 255.0f + 0.5f);
    }

    GXColor ToGXColor(const VxColor &color)
    {
        GXColor result = {ToByte(color.r), ToByte(color.g), ToByte(color.b), ToByte(color.a)};
        return result;
    }

    float AsFloat(CKDWORD value)
    {
        float result;
        memcpy(&result, &value, sizeof(result));
        return result;
    }

    u8 CompareFunction(CKDWORD cmp)
    {
        switch (cmp)
        {
        case VXCMP_NEVER: return GX_NEVER;
        case VXCMP_LESS: return GX_LESS;
        case VXCMP_EQUAL: return GX_EQUAL;
        case VXCMP_LESSEQUAL: return GX_LEQUAL;
        case VXCMP_GREATER: return GX_GREATER;
        case VXCMP_NOTEQUAL: return GX_NEQUAL;
        case VXCMP_GREATEREQUAL: return GX_GEQUAL;
        case VXCMP_ALWAYS:
        default: return GX_ALWAYS;
        }
    }

    // GX reads source factors against the destination colour and vice versa,
    // so "colour" factors exist only on the side where they are legal.
    u8 SourceBlend(CKDWORD blend)
    {
        switch (blend)
        {
        case VXBLEND_ZERO: return GX_BL_ZERO;
        case VXBLEND_ONE: return GX_BL_ONE;
        case VXBLEND_SRCALPHA:
        case VXBLEND_SRCALPHASAT:
        case VXBLEND_BOTHSRCALPHA: return GX_BL_SRCALPHA;
        case VXBLEND_INVSRCALPHA:
        case VXBLEND_BOTHINVSRCALPHA: return GX_BL_INVSRCALPHA;
        case VXBLEND_DESTALPHA: return GX_BL_DSTALPHA;
        case VXBLEND_INVDESTALPHA: return GX_BL_INVDSTALPHA;
        case VXBLEND_DESTCOLOR: return GX_BL_DSTCLR;
        case VXBLEND_INVDESTCOLOR: return GX_BL_INVDSTCLR;
        case VXBLEND_SRCCOLOR: return GX_BL_ONE;      // Not a GX source factor
        case VXBLEND_INVSRCCOLOR: return GX_BL_ZERO;  // Not a GX source factor
        default: return GX_BL_ONE;
        }
    }

    u8 DestinationBlend(CKDWORD blend, CKDWORD sourceBlend)
    {
        // BOTH* source modes force the matching destination factor.
        if (sourceBlend == VXBLEND_BOTHSRCALPHA)
            return GX_BL_INVSRCALPHA;
        if (sourceBlend == VXBLEND_BOTHINVSRCALPHA)
            return GX_BL_SRCALPHA;
        switch (blend)
        {
        case VXBLEND_ZERO: return GX_BL_ZERO;
        case VXBLEND_ONE: return GX_BL_ONE;
        case VXBLEND_SRCCOLOR: return GX_BL_SRCCLR;
        case VXBLEND_INVSRCCOLOR: return GX_BL_INVSRCCLR;
        case VXBLEND_SRCALPHA: return GX_BL_SRCALPHA;
        case VXBLEND_INVSRCALPHA: return GX_BL_INVSRCALPHA;
        case VXBLEND_DESTALPHA: return GX_BL_DSTALPHA;
        case VXBLEND_INVDESTALPHA: return GX_BL_INVDSTALPHA;
        case VXBLEND_DESTCOLOR: return GX_BL_ONE;      // Not a GX destination factor
        case VXBLEND_INVDESTCOLOR: return GX_BL_ZERO;  // Not a GX destination factor
        default: return GX_BL_ZERO;
        }
    }

    // Virtools uses row vectors (v * World * View) and looks down +Z; GX uses
    // column vectors and looks down -Z.
    void ToGXModelView(const VxMatrix &world, const VxMatrix &view, Mtx out)
    {
        float mv[4][4];
        for (int i = 0; i < 4; ++i)
        {
            for (int j = 0; j < 4; ++j)
                mv[i][j] = world[i][0] * view[0][j] + world[i][1] * view[1][j] +
                           world[i][2] * view[2][j] + world[i][3] * view[3][j];
        }
        for (int r = 0; r < 3; ++r)
        {
            for (int c = 0; c < 4; ++c)
                out[r][c] = mv[c][r];
        }
        for (int c = 0; c < 4; ++c)
            out[2][c] = -out[2][c];
    }

    // Normals need the inverse transpose; GX does not renormalize them, so the
    // matrix is rescaled to keep unit normals unit length under uniform scale.
    void ToGXNormalMatrix(Mtx modelView, Mtx out)
    {
        Mtx inverse;
        if (!guMtxInverse(modelView, inverse))
        {
            guMtxCopy(modelView, out);
            return;
        }
        guMtxTranspose(inverse, out);
        out[0][3] = out[1][3] = out[2][3] = 0.0f;
        float length = 0.0f;
        for (int r = 0; r < 3; ++r)
            length += sqrtf(out[r][0] * out[r][0] + out[r][1] * out[r][1] + out[r][2] * out[r][2]);
        length /= 3.0f;
        if (length > 0.000001f)
        {
            const float scale = 1.0f / length;
            for (int r = 0; r < 3; ++r)
            {
                for (int c = 0; c < 3; ++c)
                    out[r][c] *= scale;
            }
        }
    }

    // Direct3D projection (row vectors, depth 0..1) to GX (column vectors,
    // camera looking down -Z, depth -1..0).
    u8 ToGXProjection(const VxMatrix &p, Mtx44 out)
    {
        for (int r = 0; r < 4; ++r)
        {
            for (int c = 0; c < 4; ++c)
                out[r][c] = p[c][r];
        }
        for (int r = 0; r < 4; ++r)
            out[r][2] = -out[r][2];
        for (int c = 0; c < 4; ++c)
            out[2][c] -= out[3][c];

        return p[3][3] == 0.0f ? GX_PERSPECTIVE : GX_ORTHOGRAPHIC;
    }

    void TransformPoint(const VxMatrix &m, const VxVector &v, guVector &out)
    {
        out.x = v.x * m[0][0] + v.y * m[1][0] + v.z * m[2][0] + m[3][0];
        out.y = v.x * m[0][1] + v.y * m[1][1] + v.z * m[2][1] + m[3][1];
        out.z = -(v.x * m[0][2] + v.y * m[1][2] + v.z * m[2][2] + m[3][2]);
    }

    void TransformDirection(const VxMatrix &m, const VxVector &v, guVector &out)
    {
        out.x = v.x * m[0][0] + v.y * m[1][0] + v.z * m[2][0];
        out.y = v.x * m[0][1] + v.y * m[1][1] + v.z * m[2][1];
        out.z = -(v.x * m[0][2] + v.y * m[1][2] + v.z * m[2][2]);
        guVecNormalize(&out);
    }

    // Default combine of a stage from its legacy TEXTUREMAPBLEND (as CKFFPLib).
    struct StageOps
    {
        CKDWORD ColorOp, ColorArg0, ColorArg1, ColorArg2;
        CKDWORD AlphaOp, AlphaArg0, AlphaArg1, AlphaArg2;
        CKDWORD ResultArg;
    };

    StageOps LegacyBlendOps(CKDWORD blend)
    {
        StageOps ops = {CKRST_TOP_MODULATE, CKRST_TA_CURRENT, CKRST_TA_TEXTURE, CKRST_TA_CURRENT,
                        CKRST_TOP_MODULATE, CKRST_TA_CURRENT, CKRST_TA_TEXTURE, CKRST_TA_CURRENT,
                        CKRST_TA_CURRENT};
        switch (blend & VXTEXTUREBLEND_MASK)
        {
        case VXTEXTUREBLEND_DECAL:
        case VXTEXTUREBLEND_COPY:
            ops.ColorOp = CKRST_TOP_SELECTARG1;
            ops.AlphaOp = CKRST_TOP_SELECTARG1;
            break;
        case VXTEXTUREBLEND_DECALALPHA:
        case VXTEXTUREBLEND_DECALMASK:
            ops.ColorOp = CKRST_TOP_BLENDTEXTUREALPHA;
            ops.AlphaOp = CKRST_TOP_SELECTARG1;
            ops.AlphaArg1 = CKRST_TA_DIFFUSE;
            break;
        case VXTEXTUREBLEND_ADD:
            ops.ColorOp = CKRST_TOP_ADD;
            ops.AlphaOp = CKRST_TOP_SELECTARG1;
            ops.AlphaArg1 = CKRST_TA_CURRENT;
            break;
        case VXTEXTUREBLEND_DOTPRODUCT3:
            ops.ColorOp = CKRST_TOP_DOTPRODUCT3;
            ops.ColorArg2 = CKRST_TA_TFACTOR;
            ops.AlphaOp = CKRST_TOP_SELECTARG1;
            ops.AlphaArg1 = CKRST_TA_CURRENT;
            break;
        default:
            break;
        }
        return ops;
    }

    // One GX TEV stage input set: d + ((1 - c) * a + c * b).
    struct TevInputs
    {
        u8 a, b, c, d;
    };

    enum
    {
        TA_BASE_MASK = 0x0F,
    };
}

// ---------------------------------------------------------------------------
// Transforms

void CKGXRasterizerContext::ApplyTransforms(CKBOOL pretransformed)
{
    AppliedState &applied = m_Applied;
    if (pretransformed)
    {
        const int targetWidth = m_Target ? m_TargetWidth : m_Width;
        const int targetHeight = m_Target ? m_TargetHeight : m_Height;
        if (applied.Transform == TRANSFORM_SCREEN && applied.ScreenWidth == targetWidth &&
            applied.ScreenHeight == targetHeight)
            return;
        applied.Transform = TRANSFORM_SCREEN;
        applied.ScreenWidth = targetWidth;
        applied.ScreenHeight = targetHeight;

        // Screen-space vertices: pixels to clip space, depth 0..1 to -1..0.
        const float width = (float)targetWidth;
        const float height = (float)targetHeight;
        Mtx44 ortho = {
            {2.0f / width, 0.0f, 0.0f, -1.0f},
            {0.0f, -2.0f / height, 0.0f, 1.0f},
            {0.0f, 0.0f, 1.0f, -1.0f},
            {0.0f, 0.0f, 0.0f, 1.0f},
        };
        GX_LoadProjectionMtx(ortho, GX_ORTHOGRAPHIC);
        Mtx identity;
        guMtxIdentity(identity);
        GX_LoadPosMtxImm(identity, GX_PNMTX0);
        GX_LoadNrmMtxImm(identity, GX_PNMTX0);
        GX_SetCurrentMtx(GX_PNMTX0);
        return;
    }

    // Meshes drawn in several parts, and objects sharing a matrix, keep the
    // matrices of the draw before.
    const VxMatrix &projectionMatrix = m_Matrices[CKRSTMatrixSlot(VXMATRIX_PROJECTION)];
    const VxMatrix &world = m_Matrices[CKRSTMatrixSlot(VXMATRIX_WORLD)];
    const VxMatrix &view = m_Matrices[CKRSTMatrixSlot(VXMATRIX_VIEW)];
    const bool known = applied.Transform == TRANSFORM_WORLD;
    if (!known || memcmp(&applied.Projection, &projectionMatrix, sizeof(VxMatrix)) != 0)
    {
        Mtx44 projection;
        const u8 type = ToGXProjection(projectionMatrix, projection);
        GX_LoadProjectionMtx(projection, type);
        applied.Projection = projectionMatrix;
    }
    if (!known || memcmp(&applied.World, &world, sizeof(VxMatrix)) != 0 ||
        memcmp(&applied.View, &view, sizeof(VxMatrix)) != 0)
    {
        Mtx modelView, normal;
        ToGXModelView(world, view, modelView);
        ToGXNormalMatrix(modelView, normal);
        GX_LoadPosMtxImm(modelView, GX_PNMTX0);
        GX_LoadNrmMtxImm(normal, GX_PNMTX0);
        applied.World = world;
        applied.View = view;
    }
    if (!known)
        GX_SetCurrentMtx(GX_PNMTX0);
    applied.Transform = TRANSFORM_WORLD;

    if (m_RenderStates[VXRENDERSTATE_VERTEXBLEND] != 0)
        Diag(CKRST_DIAG_APPROX_VERTEX_BLEND_WEIGHTS);
}

// ---------------------------------------------------------------------------
// Lights: GX evaluates them in eye space.

void CKGXRasterizerContext::ApplyLights()
{
    if (!m_LightsDirty)
        return;
    m_LightsDirty = FALSE;

    const VxMatrix &view = m_Matrices[CKRSTMatrixSlot(VXMATRIX_VIEW)];
    for (int i = 0; i < CKRST_MAX_LIGHTS; ++i)
    {
        const CKLightData &light = m_Lights[i];
        GXLightObj object;
        // The spot fields are only written for point/spot lights.  Clear the
        // whole object so the GP never sees stack junk in the unused fields.
        memset(&object, 0, sizeof(object));
        GX_InitLightColor(&object, ToGXColor(light.Diffuse));

        if (light.Type == VX_LIGHTDIREC || light.Type == VX_LIGHTPARA)
        {
            // A point far away along the reverse of its direction.  The old
            // 1e18 position overflowed the GP's light arithmetic on hardware;
            // 1e6 is far enough to behave as a directional light.
            guVector direction;
            TransformDirection(view, light.Direction, direction);
            GX_InitLightPos(&object, -direction.x * 1.0e6f, -direction.y * 1.0e6f, -direction.z * 1.0e6f);
            GX_InitLightDir(&object, direction.x, direction.y, direction.z);
            GX_InitLightSpot(&object, 90.0f, GX_SP_COS2);
            GX_InitLightAttn(&object, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f);
        }
        else
        {
            guVector position;
            TransformPoint(view, light.Position, position);
            GX_InitLightPos(&object, position.x, position.y, position.z);

            // Legacy Virtools/DX5 intensity coefficients to 1 / (k0 + k1 d + k2 d^2),
            // the conversion the original DX8 rasterizer applied.
            float k0 = light.Attenuation0;
            float k1 = light.Attenuation1;
            float k2 = light.Attenuation2;
            const double sum = (double)light.Attenuation0 + light.Attenuation1 + light.Attenuation2;
            if (sum > 0.0 && light.Range > 0.0f)
            {
                const double constant = 1.0 / sum;
                const double range = light.Range;
                const double linear = (2.0 * light.Attenuation2 + light.Attenuation1) * (constant / range) * constant;
                const double quadratic = constant * light.Attenuation2 * constant / (range * range) +
                                         linear * linear / constant;
                k0 = (float)constant;
                k1 = (float)linear;
                k2 = (float)quadratic;
            }
            if (k0 <= 0.0f && k1 <= 0.0f && k2 <= 0.0f)
                k0 = 1.0f;

            if (light.Type == VX_LIGHTSPOT)
            {
                guVector direction;
                TransformDirection(view, light.Direction, direction);
                GX_InitLightDir(&object, direction.x, direction.y, direction.z);
                const float cutoff = light.OuterSpotCone * 0.5f * 180.0f / (float)M_PI;
                // Angular falloff from the cone, distance falloff from the converted terms.
                GX_InitLightSpot(&object, cutoff > 90.0f ? 90.0f : cutoff, GX_SP_COS2);
                GX_InitLightAttnK(&object, k0, k1, k2);
            }
            else
            {
                // Point lights have no spot direction; a wide default cone
                // keeps the spot attenuation function from blacking them.
                GX_InitLightSpot(&object, 90.0f, GX_SP_COS2);
                GX_InitLightAttn(&object, 1.0f, 0.0f, 0.0f, k0, k1, k2);
            }
        }
        GX_LoadLightObj(&object, (u8)(GX_LIGHT0 << i));
    }
}

// ---------------------------------------------------------------------------
// Colour channels: vertex lighting and material colours.

void CKGXRasterizerContext::ApplyChannels(const VertexSource &source, CKBOOL pretransformed, CKBOOL *litOut)
{
    const CKBOOL hasNormals = !pretransformed && (source.Format & CKRST_DP_LIGHT) && source.Normal;
    const CKBOOL lighting = wiisystem::GetLighting() && m_RenderStates[VXRENDERSTATE_LIGHTING] && hasNormals;
    // Without lighting, draw white so a diagnosis cannot hide behind black
    // vertex colours.
    const CKBOOL vertexColor = wiisystem::GetLighting() && source.Diffuse != NULL;

    if (!lighting)
    {
        // Unlit: vertex colour, or white.
        *litOut = FALSE;
        const u8 key[16] = {1, (u8)(vertexColor ? 1 : 0)};
        if (m_Applied.ChannelsValid && memcmp(m_Applied.ChannelKey, key, sizeof(key)) == 0)
            return;
        memcpy(m_Applied.ChannelKey, key, sizeof(key));
        m_Applied.ChannelsValid = true;
        GXColor white = {255, 255, 255, 255};
        GX_SetNumChans(1);
        GX_SetChanCtrl(GX_COLOR0A0, GX_DISABLE, GX_SRC_REG, vertexColor ? GX_SRC_VTX : GX_SRC_REG,
                       GX_LIGHTNULL, GX_DF_NONE, GX_AF_NONE);
        GX_SetChanMatColor(GX_COLOR0A0, white);
        return;
    }

    ApplyLights();
    u8 lightMask = 0;
    bool spotAttenuation = false;
    VxColor lightAmbient(0.0f, 0.0f, 0.0f, 0.0f);
    for (int i = 0; i < CKRST_MAX_LIGHTS; ++i)
    {
        if (!m_LightEnabled[i])
            continue;
        lightMask |= (u8)(GX_LIGHT0 << i);
        lightAmbient.r += m_Lights[i].Ambient.r;
        lightAmbient.g += m_Lights[i].Ambient.g;
        lightAmbient.b += m_Lights[i].Ambient.b;
        if (m_Lights[i].Type != VX_LIGHTDIREC && m_Lights[i].Type != VX_LIGHTPARA)
            spotAttenuation = true;
    }

    const CKBOOL diffuseFromVertex = vertexColor && m_RenderStates[VXRENDERSTATE_COLORVERTEX] &&
                                     m_RenderStates[VXRENDERSTATE_DIFFUSEFROMVERTEX];

    // Direct3D adds emissive and ambient light outside the diffuse term; GX
    // multiplies its ambient by the material, so the TEV adds this instead.
    const CKDWORD globalAmbient = m_RenderStates[VXRENDERSTATE_AMBIENT];
    VxColor ambient;
    ambient.r = m_Material.Emissive.r + m_Material.Ambient.r * (((globalAmbient >> 16) & 0xFF) / 255.0f + lightAmbient.r);
    ambient.g = m_Material.Emissive.g + m_Material.Ambient.g * (((globalAmbient >> 8) & 0xFF) / 255.0f + lightAmbient.g);
    ambient.b = m_Material.Emissive.b + m_Material.Ambient.b * ((globalAmbient & 0xFF) / 255.0f + lightAmbient.b);
    ambient.a = 0.0f;

    if (m_RenderStates[VXRENDERSTATE_SPECULARENABLE])
        Diag(CKRST_DIAG_APPROX_TEXTURE_OP);
    *litOut = TRUE;

    const GXColor material = ToGXColor(m_Material.Diffuse);
    const GXColor ambientColor = ToGXColor(ambient);
    const u8 key[16] = {2, (u8)(diffuseFromVertex ? 1 : 0), lightMask, material.r, material.g, material.b, material.a,
                        ambientColor.r, ambientColor.g, ambientColor.b, ambientColor.a, (u8)(spotAttenuation ? 1 : 0)};
    if (m_Applied.ChannelsValid && memcmp(m_Applied.ChannelKey, key, sizeof(key)) == 0)
        return;
    memcpy(m_Applied.ChannelKey, key, sizeof(key));
    m_Applied.ChannelsValid = true;
    GX_SetNumChans(1);
    GX_SetChanCtrl(GX_COLOR0, GX_ENABLE, GX_SRC_REG, diffuseFromVertex ? GX_SRC_VTX : GX_SRC_REG, lightMask,
                   GX_DF_CLAMP, spotAttenuation ? GX_AF_SPOT : GX_AF_NONE);
    GX_SetChanCtrl(GX_ALPHA0, GX_DISABLE, GX_SRC_REG, diffuseFromVertex ? GX_SRC_VTX : GX_SRC_REG,
                   GX_LIGHTNULL, GX_DF_NONE, GX_AF_NONE);
    GX_SetChanMatColor(GX_COLOR0A0, material);
    GXColor black = {0, 0, 0, 0};
    GX_SetChanAmbColor(GX_COLOR0A0, black);
    GX_SetTevKColor(GX_KCOLOR3, ambientColor);
}

// ---------------------------------------------------------------------------
// Texture stages -> TEV

namespace
{
    struct TevBuilder
    {
        int Stage;          // Next GX TEV stage
        bool Lit;           // Diffuse comes from TEVREG2 (lighting + ambient)

        u8 ColorDiffuse(bool alpha) const
        {
            if (Lit)
                return alpha ? GX_CC_A2 : GX_CC_C2;
            return alpha ? GX_CC_RASA : GX_CC_RASC;
        }

        u8 AlphaDiffuse() const
        {
            return Lit ? GX_CA_A2 : GX_CA_RASA;
        }
    };
}

int CKGXRasterizerContext::ApplyTextureStages(const VertexSource &source, CKBOOL pretransformed, CKBOOL lit)
{
    TevBuilder tev;
    tev.Stage = 0;
    tev.Lit = lit;

    const CKDWORD tfactor = m_RenderStates[VXRENDERSTATE_TEXTUREFACTOR];
    GX_SetTevKColor(GX_KCOLOR0, ToGXColor(tfactor));

    // Lighting pre-stage: diffuse = lit colour + ambient/emissive, into TEVREG2.
    if (lit)
    {
        GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLOR0A0);
        GX_SetTevKColorSel(GX_TEVSTAGE0, GX_TEV_KCSEL_K3);
        GX_SetTevColorIn(GX_TEVSTAGE0, GX_CC_KONST, GX_CC_ZERO, GX_CC_ZERO, GX_CC_RASC);
        GX_SetTevColorOp(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVREG2);
        GX_SetTevAlphaIn(GX_TEVSTAGE0, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_RASA);
        GX_SetTevAlphaOp(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVREG2);
        tev.Stage = 1;
    }

    int texGens = 0;
    bool anyStage = false;
    // With textures off, the loop adds nothing and the pass-through below
    // outputs the lit/unlit diffuse colour.
    const int stageLimit = wiisystem::GetTextures() ? CKRST_MAX_TEXTURE_STAGES : 0;
    for (int s = 0; s < stageLimit && tev.Stage < 15; ++s)
    {
        const CKDWORD *st = m_StageStates[s];
        const uint64_t setMask = m_StageSetMasks[s];
        CKGXResource *resource = m_Textures[s] ? Find(CKRST_OBJ_TEXTURE, m_Textures[s]) : NULL;
        const bool hasTexture = resource && resource->Texture.Loaded && resource->Texture.Data;
        const StageOps legacy = LegacyBlendOps(st[CKRST_TSS_TEXTUREMAPBLEND]);

        #define STAGE_SET(state) ((setMask & (UINT64_C(1) << (CKDWORD)(state))) != 0)
        CKDWORD colorOp = st[CKRST_TSS_OP] ? st[CKRST_TSS_OP] : (hasTexture ? legacy.ColorOp : (CKDWORD)CKRST_TOP_DISABLE);
        if (colorOp == CKRST_TOP_DISABLE)
            break;
        CKDWORD alphaOp = st[CKRST_TSS_AOP] ? st[CKRST_TSS_AOP] : (hasTexture ? legacy.AlphaOp : (CKDWORD)CKRST_TOP_DISABLE);
        const CKDWORD colorArg1 = (st[CKRST_TSS_ARG1] || STAGE_SET(CKRST_TSS_ARG1)) ? st[CKRST_TSS_ARG1] : (hasTexture ? legacy.ColorArg1 : (CKDWORD)CKRST_TA_DIFFUSE);
        const CKDWORD colorArg2 = (st[CKRST_TSS_ARG2] || STAGE_SET(CKRST_TSS_ARG2)) ? st[CKRST_TSS_ARG2] : legacy.ColorArg2;
        const CKDWORD colorArg0 = (st[CKRST_TSS_COLORARG0] || STAGE_SET(CKRST_TSS_COLORARG0)) ? st[CKRST_TSS_COLORARG0] : legacy.ColorArg0;
        CKDWORD alphaArg1 = (st[CKRST_TSS_AARG1] || STAGE_SET(CKRST_TSS_AARG1)) ? st[CKRST_TSS_AARG1] : (hasTexture ? legacy.AlphaArg1 : (CKDWORD)CKRST_TA_DIFFUSE);
        const CKDWORD alphaArg2 = (st[CKRST_TSS_AARG2] || STAGE_SET(CKRST_TSS_AARG2)) ? st[CKRST_TSS_AARG2] : legacy.AlphaArg2;
        const CKDWORD alphaArg0 = (st[CKRST_TSS_ALPHAARG0] || STAGE_SET(CKRST_TSS_ALPHAARG0)) ? st[CKRST_TSS_ALPHAARG0] : legacy.AlphaArg0;
        const CKDWORD resultArg = (st[CKRST_TSS_RESULTARG0] || STAGE_SET(CKRST_TSS_RESULTARG0)) ? st[CKRST_TSS_RESULTARG0] : legacy.ResultArg;
        #undef STAGE_SET
        if (alphaOp == CKRST_TOP_DISABLE)
        {
            // A disabled alpha stage passes the current alpha through.
            alphaOp = CKRST_TOP_SELECTARG1;
            alphaArg1 = CKRST_TA_CURRENT;
        }

        const bool first = !anyStage;
        anyStage = true;

        // Texture coordinates for this stage.
        u8 texCoord = GX_TEXCOORDNULL;
        u8 texMap = GX_TEXMAP_NULL;
        if (hasTexture && texGens < 8 && BindTexture(s, GX_TEXMAP0 + s))
        {
            texMap = (u8)(GX_TEXMAP0 + s);
            texCoord = (u8)(GX_TEXCOORD0 + texGens);
            const CKDWORD index = CKRSTTexcoordIndex(st[CKRST_TSS_TEXCOORDINDEX] ? st[CKRST_TSS_TEXCOORDINDEX] : (CKDWORD)s);
            const CKDWORD generation = CKRSTTexcoordGeneration(st[CKRST_TSS_TEXCOORDINDEX]);
            const CKDWORD transformFlags = st[CKRST_TSS_TEXTURETRANSFORMFLAGS];
            const u32 matrixId = GX_TEXMTX0 + 3 * texGens;

            if (generation == CKRST_TEXGEN_SPHEREMAP || generation == CKRST_TEXGEN_CAMERASPACEREFLECTIONVECTOR ||
                generation == CKRST_TEXGEN_CAMERASPACENORMAL)
            {
                // Sphere mapping from the eye-space normal e: uv = (e, 1) * M, with
                // the stage's texture matrix (Virtools uses scale 0.4, offset 0.5)
                // or uv = e.xy * (0.5, -0.5) + 0.5 without one. GX eye space has z
                // negated, and its texgen feeds the object normal, so the normal
                // matrix is folded in.
                Mtx modelView, normal;
                ToGXModelView(m_Matrices[CKRSTMatrixSlot(VXMATRIX_WORLD)], m_Matrices[CKRSTMatrixSlot(VXMATRIX_VIEW)], modelView);
                ToGXNormalMatrix(modelView, normal);
                VxMatrix m;
                if (transformFlags & 0xFF)
                {
                    m = m_Matrices[CKRSTMatrixSlot(VXMATRIX_TEXTURE(s))];
                }
                else
                {
                    Vx3DMatrixIdentity(m);
                    m[0][0] = 0.5f;
                    m[1][1] = -0.5f;
                    m[3][0] = 0.5f;
                    m[3][1] = 0.5f;
                }
                Mtx sphere;
                for (int c = 0; c < 3; ++c)
                {
                    sphere[0][c] = normal[0][c] * m[0][0] + normal[1][c] * m[1][0] - normal[2][c] * m[2][0];
                    sphere[1][c] = normal[0][c] * m[0][1] + normal[1][c] * m[1][1] - normal[2][c] * m[2][1];
                    sphere[2][c] = 0.0f;
                }
                sphere[0][3] = m[3][0];
                sphere[1][3] = m[3][1];
                sphere[2][3] = 1.0f;
                GX_LoadTexMtxImm(sphere, matrixId, GX_MTX2x4);
                GX_SetTexCoordGen(texCoord, GX_TG_MTX2x4, GX_TG_NRM, matrixId);
                if (generation != CKRST_TEXGEN_SPHEREMAP)
                    Diag(CKRST_DIAG_APPROX_TEXTURE_OP);
            }
            else
            {
                const int set = ((int)index < source.TexcoordCount && source.Texcoord[index]) ? (int)index
                                : (source.TexcoordCount > 0 && source.Texcoord[0] ? 0 : -1);
                if (set < 0)
                {
                    texCoord = GX_TEXCOORDNULL;
                    texMap = GX_TEXMAP_NULL;
                }
                else if (transformFlags & 0xFF)
                {
                    // Virtools: (u, v, 0, 1) * M, translation in row 3. GX feeds
                    // (s, t, 1, 1) to M * v, so row 3 becomes the last column.
                    const VxMatrix &m = m_Matrices[CKRSTMatrixSlot(VXMATRIX_TEXTURE(s))];
                    Mtx texture = {
                        {m[0][0], m[1][0], 0.0f, m[3][0]},
                        {m[0][1], m[1][1], 0.0f, m[3][1]},
                        {0.0f, 0.0f, 1.0f, 0.0f},
                    };
                    GX_LoadTexMtxImm(texture, matrixId, GX_MTX2x4);
                    GX_SetTexCoordGen(texCoord, GX_TG_MTX2x4, GX_TG_TEX0 + set, matrixId);
                }
                else
                {
                    GX_SetTexCoordGen(texCoord, GX_TG_MTX2x4, GX_TG_TEX0 + set, GX_IDENTITY);
                }
                if (generation != CKRST_TEXGEN_PASSTHRU)
                    Diag(CKRST_DIAG_APPROX_TEXTURE_OP);
            }
            if (texCoord != GX_TEXCOORDNULL)
                ++texGens;
        }
        const bool sampled = texMap != GX_TEXMAP_NULL;

        // Input mapping.
        int colorKonst = -1;
        int alphaKonst = -1;
        auto colorInput = [&](CKDWORD arg) -> u8 {
            const bool alpha = (arg & CKRST_TA_ALPHAREPLICATE) != 0;
            switch (arg & TA_BASE_MASK)
            {
            case CKRST_TA_DIFFUSE: return tev.ColorDiffuse(alpha);
            case CKRST_TA_CURRENT:
                if (first)
                    return tev.ColorDiffuse(alpha);
                return alpha ? GX_CC_APREV : GX_CC_CPREV;
            case CKRST_TA_TEXTURE:
                if (!sampled)
                    return GX_CC_ONE;
                return alpha ? GX_CC_TEXA : GX_CC_TEXC;
            case CKRST_TA_TFACTOR:
            case CKRST_TA_CONSTANT:
                colorKonst = alpha ? GX_TEV_KCSEL_K0_A : GX_TEV_KCSEL_K0;
                return GX_CC_KONST;
            case CKRST_TA_TEMP: return alpha ? GX_CC_A0 : GX_CC_C0;
            case CKRST_TA_SPECULAR:
            default: return GX_CC_ZERO;
            }
        };
        auto alphaInput = [&](CKDWORD arg) -> u8 {
            switch (arg & TA_BASE_MASK)
            {
            case CKRST_TA_DIFFUSE: return tev.AlphaDiffuse();
            case CKRST_TA_CURRENT: return first ? tev.AlphaDiffuse() : GX_CA_APREV;
            case CKRST_TA_TEXTURE:
                if (!sampled)
                {
                    alphaKonst = GX_TEV_KASEL_1;
                    return GX_CA_KONST;
                }
                return GX_CA_TEXA;
            case CKRST_TA_TFACTOR:
            case CKRST_TA_CONSTANT:
                alphaKonst = GX_TEV_KASEL_K0_A;
                return GX_CA_KONST;
            case CKRST_TA_TEMP: return GX_CA_A0;
            case CKRST_TA_SPECULAR:
            default: return GX_CA_ZERO;
            }
        };

        // Complemented arguments (1 - x) are computed by a stage of their own.
        auto complementColor = [&](CKDWORD arg) -> u8 {
            const u8 input = colorInput(arg & ~(CKDWORD)CKRST_TA_COMPLEMENT);
            const u8 stage = (u8)tev.Stage++;
            GX_SetTevOrder(stage, texCoord, texMap, GX_COLOR0A0);
            if (colorKonst >= 0)
                GX_SetTevKColorSel(stage, (u8)colorKonst);
            GX_SetTevColorIn(stage, GX_CC_ONE, GX_CC_ZERO, input, GX_CC_ZERO);
            GX_SetTevColorOp(stage, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVREG1);
            GX_SetTevAlphaIn(stage, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_APREV);
            GX_SetTevAlphaOp(stage, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVREG1);
            colorKonst = -1;
            return (arg & CKRST_TA_ALPHAREPLICATE) ? GX_CC_A1 : GX_CC_C1;
        };
        auto complementAlpha = [&](CKDWORD arg) -> u8 {
            const u8 input = alphaInput(arg & ~(CKDWORD)CKRST_TA_COMPLEMENT);
            const u8 stage = (u8)tev.Stage++;
            GX_SetTevOrder(stage, texCoord, texMap, GX_COLOR0A0);
            if (alphaKonst >= 0 && alphaKonst != GX_TEV_KASEL_1)
                Diag(CKRST_DIAG_APPROX_TEXTURE_OP);
            GX_SetTevKAlphaSel(stage, GX_TEV_KASEL_1);
            GX_SetTevColorIn(stage, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_CPREV);
            GX_SetTevColorOp(stage, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVREG1);
            GX_SetTevAlphaIn(stage, GX_CA_KONST, GX_CA_ZERO, input, GX_CA_ZERO);
            GX_SetTevAlphaOp(stage, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVREG1);
            alphaKonst = -1;
            return GX_CA_A1;
        };
        auto colorArg = [&](CKDWORD arg) -> u8 {
            return (arg & CKRST_TA_COMPLEMENT) ? complementColor(arg) : colorInput(arg);
        };
        auto alphaArg = [&](CKDWORD arg) -> u8 {
            return (arg & CKRST_TA_COMPLEMENT) ? complementAlpha(arg) : alphaInput(arg);
        };

        const u8 c1 = colorArg(colorArg1);
        const u8 c2 = colorArg(colorArg2);
        const u8 c0 = colorArg(colorArg0);
        auto c1Alpha = [&]() -> u8 {
            return colorInput((colorArg1 & ~(CKDWORD)CKRST_TA_COMPLEMENT) | CKRST_TA_ALPHAREPLICATE);
        };
        const u8 a1 = alphaArg(alphaArg1);
        const u8 a2 = alphaArg(alphaArg2);
        const u8 a0 = alphaArg(alphaArg0);
        if (tev.Stage >= 16)
            break;

        const u8 stage = (u8)tev.Stage++;
        GX_SetTevOrder(stage, texCoord, texMap, GX_COLOR0A0);

        // Colour operation.
        TevInputs ci = {GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, c1};
        u8 colorTevOp = GX_TEV_ADD;
        u8 colorBias = GX_TB_ZERO;
        u8 colorScale = GX_CS_SCALE_1;
        const u8 diffuseAlpha = tev.ColorDiffuse(true);
        const u8 currentAlpha = first ? diffuseAlpha : GX_CC_APREV;
        switch (colorOp)
        {
        case CKRST_TOP_SELECTARG1: ci = TevInputs{GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, c1}; break;
        case CKRST_TOP_SELECTARG2: ci = TevInputs{GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, c2}; break;
        case CKRST_TOP_MODULATE4X: colorScale = GX_CS_SCALE_4; ci = TevInputs{GX_CC_ZERO, c1, c2, GX_CC_ZERO}; break;
        case CKRST_TOP_MODULATE2X: colorScale = GX_CS_SCALE_2; ci = TevInputs{GX_CC_ZERO, c1, c2, GX_CC_ZERO}; break;
        case CKRST_TOP_ADD: ci = TevInputs{c2, GX_CC_ZERO, GX_CC_ZERO, c1}; break;
        case CKRST_TOP_ADDSIGNED: colorBias = GX_TB_SUBHALF; ci = TevInputs{c2, GX_CC_ZERO, GX_CC_ZERO, c1}; break;
        case CKRST_TOP_ADDSIGNED2X: colorBias = GX_TB_SUBHALF; colorScale = GX_CS_SCALE_2; ci = TevInputs{c2, GX_CC_ZERO, GX_CC_ZERO, c1}; break;
        case CKRST_TOP_SUBTRACT: colorTevOp = GX_TEV_SUB; ci = TevInputs{c2, GX_CC_ZERO, GX_CC_ZERO, c1}; break;
        case CKRST_TOP_ADDSMOOTH: ci = TevInputs{c2, GX_CC_ZERO, c1, c1}; break;
        case CKRST_TOP_BLENDDIFFUSEALPHA: ci = TevInputs{c2, c1, diffuseAlpha, GX_CC_ZERO}; break;
        case CKRST_TOP_BLENDTEXTUREALPHA: ci = TevInputs{c2, c1, sampled ? (u8)GX_CC_TEXA : (u8)GX_CC_ONE, GX_CC_ZERO}; break;
        case CKRST_TOP_BLENDFACTORALPHA:
            colorKonst = GX_TEV_KCSEL_K0_A;
            ci = TevInputs{c2, c1, GX_CC_KONST, GX_CC_ZERO};
            break;
        case CKRST_TOP_BLENDTEXTUREALPHAPM: ci = TevInputs{c2, GX_CC_ZERO, sampled ? (u8)GX_CC_TEXA : (u8)GX_CC_ONE, c1}; break;
        case CKRST_TOP_BLENDCURRENTALPHA: ci = TevInputs{c2, c1, currentAlpha, GX_CC_ZERO}; break;
        case CKRST_TOP_MODULATEALPHA_ADDCOLOR: ci = TevInputs{GX_CC_ZERO, c2, c1Alpha(), c1}; break;
        case CKRST_TOP_MODULATECOLOR_ADDALPHA: ci = TevInputs{GX_CC_ZERO, c1, c2, c1Alpha()}; break;
        case CKRST_TOP_MODULATEINVALPHA_ADDCOLOR: ci = TevInputs{c2, GX_CC_ZERO, c1Alpha(), c1}; break;
        case CKRST_TOP_MODULATEINVCOLOR_ADDALPHA: ci = TevInputs{c2, GX_CC_ZERO, c1, c1Alpha()}; break;
        case CKRST_TOP_MULTIPLYADD: ci = TevInputs{GX_CC_ZERO, c1, c2, c0}; break;
        case CKRST_TOP_LERP: ci = TevInputs{c2, c1, c0, GX_CC_ZERO}; break;
        case CKRST_TOP_MODULATE:
            ci = TevInputs{GX_CC_ZERO, c1, c2, GX_CC_ZERO};
            break;
        default:
            // DOTPRODUCT3, bump mapping and premodulation have no TEV equivalent here.
            Diag(CKRST_DIAG_APPROX_TEXTURE_OP);
            ci = TevInputs{GX_CC_ZERO, c1, c2, GX_CC_ZERO};
            break;
        }

        // Alpha operation.
        TevInputs ai = {GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, a1};
        u8 alphaTevOp = GX_TEV_ADD;
        u8 alphaBias = GX_TB_ZERO;
        u8 alphaScale = GX_CS_SCALE_1;
        const u8 diffuseAlphaA = tev.AlphaDiffuse();
        const u8 currentAlphaA = first ? diffuseAlphaA : GX_CA_APREV;
        switch (alphaOp)
        {
        case CKRST_TOP_SELECTARG1: ai = TevInputs{GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, a1}; break;
        case CKRST_TOP_SELECTARG2: ai = TevInputs{GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, a2}; break;
        case CKRST_TOP_MODULATE4X: alphaScale = GX_CS_SCALE_4; ai = TevInputs{GX_CA_ZERO, a1, a2, GX_CA_ZERO}; break;
        case CKRST_TOP_MODULATE2X: alphaScale = GX_CS_SCALE_2; ai = TevInputs{GX_CA_ZERO, a1, a2, GX_CA_ZERO}; break;
        case CKRST_TOP_ADD: ai = TevInputs{a2, GX_CA_ZERO, GX_CA_ZERO, a1}; break;
        case CKRST_TOP_ADDSIGNED: alphaBias = GX_TB_SUBHALF; ai = TevInputs{a2, GX_CA_ZERO, GX_CA_ZERO, a1}; break;
        case CKRST_TOP_ADDSIGNED2X: alphaBias = GX_TB_SUBHALF; alphaScale = GX_CS_SCALE_2; ai = TevInputs{a2, GX_CA_ZERO, GX_CA_ZERO, a1}; break;
        case CKRST_TOP_SUBTRACT: alphaTevOp = GX_TEV_SUB; ai = TevInputs{a2, GX_CA_ZERO, GX_CA_ZERO, a1}; break;
        case CKRST_TOP_ADDSMOOTH: ai = TevInputs{a2, GX_CA_ZERO, a1, a1}; break;
        case CKRST_TOP_BLENDDIFFUSEALPHA: ai = TevInputs{a2, a1, diffuseAlphaA, GX_CA_ZERO}; break;
        case CKRST_TOP_BLENDTEXTUREALPHA: ai = TevInputs{a2, a1, sampled ? (u8)GX_CA_TEXA : (u8)GX_CA_ZERO, GX_CA_ZERO}; break;
        case CKRST_TOP_BLENDCURRENTALPHA: ai = TevInputs{a2, a1, currentAlphaA, GX_CA_ZERO}; break;
        case CKRST_TOP_MULTIPLYADD: ai = TevInputs{GX_CA_ZERO, a1, a2, a0}; break;
        case CKRST_TOP_LERP: ai = TevInputs{a2, a1, a0, GX_CA_ZERO}; break;
        case CKRST_TOP_MODULATE:
        default:
            ai = TevInputs{GX_CA_ZERO, a1, a2, GX_CA_ZERO};
            break;
        }

        if (colorKonst >= 0)
            GX_SetTevKColorSel(stage, (u8)colorKonst);
        if (alphaKonst >= 0)
            GX_SetTevKAlphaSel(stage, (u8)alphaKonst);

        const u8 destination = ((resultArg & TA_BASE_MASK) == CKRST_TA_TEMP) ? GX_TEVREG0 : GX_TEVPREV;
        GX_SetTevColorIn(stage, ci.a, ci.b, ci.c, ci.d);
        GX_SetTevColorOp(stage, colorTevOp, colorBias, colorScale, GX_TRUE, destination);
        GX_SetTevAlphaIn(stage, ai.a, ai.b, ai.c, ai.d);
        GX_SetTevAlphaOp(stage, alphaTevOp, alphaBias, alphaScale, GX_TRUE, destination);
    }

    if (!anyStage)
    {
        // No texture: output the (lit) diffuse colour.
        const u8 stage = (u8)tev.Stage++;
        GX_SetTevOrder(stage, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLOR0A0);
        GX_SetTevColorIn(stage, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, tev.ColorDiffuse(false));
        GX_SetTevColorOp(stage, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
        GX_SetTevAlphaIn(stage, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, tev.AlphaDiffuse());
        GX_SetTevAlphaOp(stage, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
    }

    (void)pretransformed;
    GX_SetNumTexGens(texGens);
    GX_SetNumTevStages(tev.Stage);

    if (m_InvalidateTextures)
    {
        GX_InvalidateTexAll();
        m_InvalidateTextures = FALSE;
    }
    return texGens;
}

// ---------------------------------------------------------------------------
// Pixel pipeline: depth, alpha test, blending, culling, fog.

void CKGXRasterizerContext::ApplyPixelState(CKBOOL pretransformed)
{
    const CKDWORD *rs = m_RenderStates;
    // Each group of registers is sent when it differs from the last draw's.
    AppliedState &applied = m_Applied;
    const bool known = applied.PixelValid;
    applied.PixelValid = true;

    const bool depthTest = wiisystem::GetDepthTest();
    const u8 zMode[3] = {(u8)(depthTest && rs[VXRENDERSTATE_ZENABLE] ? GX_TRUE : GX_FALSE),
                         depthTest ? CompareFunction(rs[VXRENDERSTATE_ZFUNC]) : (u8)GX_ALWAYS,
                         (u8)(depthTest && rs[VXRENDERSTATE_ZWRITEENABLE] ? GX_TRUE : GX_FALSE)};
    if (!known || memcmp(applied.ZMode, zMode, sizeof(zMode)) != 0)
    {
        GX_SetZMode(zMode[0], zMode[1], zMode[2]);
        memcpy(applied.ZMode, zMode, sizeof(zMode));
    }

    // Depth must be tested after the TEV when alpha testing, or rejected
    // pixels would still write depth.
    const CKBOOL alphaTest = wiisystem::GetAlphaTest() && rs[VXRENDERSTATE_ALPHATESTENABLE] != 0;
    const u8 alphaCompare[3] = {(u8)(alphaTest ? CompareFunction(rs[VXRENDERSTATE_ALPHAFUNC]) : GX_ALWAYS),
                                (u8)(alphaTest ? (rs[VXRENDERSTATE_ALPHAREF] & 0xFF) : 0),
                                (u8)(alphaTest ? GX_FALSE : GX_TRUE)};
    if (!known || memcmp(applied.AlphaCompare, alphaCompare, sizeof(alphaCompare)) != 0)
    {
        GX_SetAlphaCompare(alphaCompare[0], alphaCompare[1], GX_AOP_AND, GX_ALWAYS, 0);
        GX_SetZCompLoc(alphaCompare[2]);
        memcpy(applied.AlphaCompare, alphaCompare, sizeof(alphaCompare));
    }

    u8 blend[4] = {GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_CLEAR};
    if (rs[VXRENDERSTATE_ALPHABLENDENABLE])
    {
        blend[0] = GX_BM_BLEND;
        blend[1] = SourceBlend(rs[VXRENDERSTATE_SRCBLEND]);
        blend[2] = DestinationBlend(rs[VXRENDERSTATE_DESTBLEND], rs[VXRENDERSTATE_SRCBLEND]);
    }
    if (!known || memcmp(applied.Blend, blend, sizeof(blend)) != 0)
    {
        GX_SetBlendMode(blend[0], blend[1], blend[2], blend[3]);
        memcpy(applied.Blend, blend, sizeof(blend));
    }

    const CKDWORD colorWrite = rs[VXRENDERSTATE_COLORWRITEENABLE];
    const u8 updates[2] = {
        (u8)((colorWrite & (CKRST_COLORWRITE_RED | CKRST_COLORWRITE_GREEN | CKRST_COLORWRITE_BLUE)) ? GX_TRUE : GX_FALSE),
        (u8)((colorWrite & CKRST_COLORWRITE_ALPHA) ? GX_TRUE : GX_FALSE)};
    if (!known || memcmp(applied.Updates, updates, sizeof(updates)) != 0)
    {
        GX_SetColorUpdate(updates[0]);
        GX_SetAlphaUpdate(updates[1]);
        memcpy(applied.Updates, updates, sizeof(updates));
    }

    // Both APIs see clockwise triangles as front facing.
    CKDWORD cull = rs[VXRENDERSTATE_CULLMODE];
    if (!wiisystem::GetCull())
        cull = VXCULL_NONE;
    else if (rs[VXRENDERSTATE_INVERSEWINDING])
        cull = (cull == VXCULL_CW) ? VXCULL_CCW : (cull == VXCULL_CCW ? VXCULL_CW : cull);
    const u8 cullMode = cull == VXCULL_CCW ? GX_CULL_BACK : (cull == VXCULL_CW ? GX_CULL_FRONT : GX_CULL_NONE);
    if (!known || applied.Cull != cullMode)
    {
        GX_SetCullMode(cullMode);
        applied.Cull = cullMode;
    }

    const u8 dither = rs[VXRENDERSTATE_DITHERENABLE] ? GX_ENABLE : GX_DISABLE;
    if (!known || applied.Dither != dither)
    {
        GX_SetDither(dither);
        applied.Dither = dither;
    }

    const float pointSize = AsFloat(rs[VXRENDERSTATE_POINTSIZE]);
    const u8 pointWidth = (u8)(pointSize > 0.0f && pointSize < 42.0f ? pointSize * 6.0f : 6.0f);
    if (!known || applied.PointSize != pointWidth)
    {
        GX_SetPointSize(pointWidth, GX_TO_ZERO);
        GX_SetLineWidth(6, GX_TO_ZERO);
        applied.PointSize = pointWidth;
    }

    // Fog, in eye-space depth. GX derives it from the depth value, so it needs
    // the near and far planes of a perspective (w = z) or orthographic
    // (affine depth) projection.
    const CKDWORD fogMode = rs[VXRENDERSTATE_FOGPIXELMODE] ? rs[VXRENDERSTATE_FOGPIXELMODE] : rs[VXRENDERSTATE_FOGVERTEXMODE];
    const VxMatrix &p = m_Matrices[CKRSTMatrixSlot(VXMATRIX_PROJECTION)];
    const bool perspective = p[3][3] == 0.0f && p[2][2] != 0.0f && p[2][2] != 1.0f;
    const bool orthographic = p[2][3] == 0.0f && p[3][3] != 0.0f && p[2][2] != 0.0f;
    if (!pretransformed && wiisystem::GetFog() && rs[VXRENDERSTATE_FOGENABLE] && fogMode != VXFOG_NONE &&
        (perspective || orthographic))
    {
        const float zNear = -p[3][2] / p[2][2];
        const float zFar = perspective ? p[2][2] * zNear / (p[2][2] - 1.0f) : (p[3][3] - p[3][2]) / p[2][2];
        float start = AsFloat(rs[VXRENDERSTATE_FOGSTART]);
        float end = AsFloat(rs[VXRENDERSTATE_FOGEND]);
        u8 type = perspective ? GX_FOG_PERSP_LIN : GX_FOG_ORTHO_LIN;
        if (fogMode == VXFOG_EXP || fogMode == VXFOG_EXP2)
        {
            // GX exponential fog spans start..end; reach ~95% where Direct3D would.
            const float density = AsFloat(rs[VXRENDERSTATE_FOGDENSITY]);
            start = 0.0f;
            end = density > 0.0f ? (fogMode == VXFOG_EXP ? 3.0f : 1.73f) / density : zFar;
            if (perspective)
                type = fogMode == VXFOG_EXP ? GX_FOG_PERSP_EXP : GX_FOG_PERSP_EXP2;
            else
                type = fogMode == VXFOG_EXP ? GX_FOG_ORTHO_EXP : GX_FOG_ORTHO_EXP2;
        }
        const GXColor color = ToGXColor(rs[VXRENDERSTATE_FOGCOLOR]);
        if (!known || applied.FogType != type || applied.Fog[0] != start || applied.Fog[1] != end ||
            applied.Fog[2] != zNear || applied.Fog[3] != zFar || memcmp(&applied.FogColor, &color, sizeof(color)) != 0)
        {
            GX_SetFog(type, start, end, zNear, zFar, color);
            applied.FogType = type;
            applied.Fog[0] = start;
            applied.Fog[1] = end;
            applied.Fog[2] = zNear;
            applied.Fog[3] = zFar;
            applied.FogColor = color;
        }
    }
    else if (!known || applied.FogType != GX_FOG_NONE)
    {
        GXColor none = {0, 0, 0, 0};
        GX_SetFog(GX_FOG_NONE, 0.0f, 1.0f, 0.1f, 1.0f, none);
        applied.FogType = GX_FOG_NONE;
    }

    if (rs[VXRENDERSTATE_STENCILENABLE])
        Diag(CKRST_DIAG_APPROX_STENCIL_WRITE_MASK);
}

void CKGXRasterizerContext::ApplyViewport(CKBOOL pretransformed)
{
    const int targetWidth = m_Target ? m_TargetWidth : m_Width;
    const int targetHeight = m_Target ? m_TargetHeight : m_Height;

    int x = (int)m_Viewport.ViewX;
    int y = (int)m_Viewport.ViewY;
    int w = (int)m_Viewport.ViewWidth;
    int h = (int)m_Viewport.ViewHeight;
    if (w <= 0 || h <= 0)
    {
        x = y = 0;
        w = targetWidth;
        h = targetHeight;
    }
    if (x + w > targetWidth)
        w = targetWidth - x;
    if (y + h > targetHeight)
        h = targetHeight - y;

    const f32 viewport[6] = {
        pretransformed ? 0.0f : (f32)x, pretransformed ? 0.0f : (f32)y,
        (f32)(pretransformed ? targetWidth : w), (f32)(pretransformed ? targetHeight : h),
        pretransformed ? 0.0f : m_Viewport.ViewZMin, pretransformed ? 1.0f : m_Viewport.ViewZMax};
    const u32 scissor[4] = {(u32)x, (u32)y, (u32)(w > 0 ? w : 0), (u32)(h > 0 ? h : 0)};
    if (m_Applied.ViewportValid && memcmp(m_Applied.Viewport, viewport, sizeof(viewport)) == 0 &&
        memcmp(m_Applied.Scissor, scissor, sizeof(scissor)) == 0)
        return;
    GX_SetViewport(viewport[0], viewport[1], viewport[2], viewport[3], viewport[4], viewport[5]);
    GX_SetScissor(scissor[0], scissor[1], scissor[2], scissor[3]);
    memcpy(m_Applied.Viewport, viewport, sizeof(viewport));
    memcpy(m_Applied.Scissor, scissor, sizeof(scissor));
    m_Applied.ViewportValid = true;
}
