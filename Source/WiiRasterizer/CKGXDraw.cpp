// Vertex submission through the GX FIFO: vertex buffers as indexed GX arrays,
// engine memory in immediate mode or staged as arrays.

#include "CKGXRasterizer.h"

#include "WiiSystem.h"

#include <malloc.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

// libogc's console font: 256 characters of 8x16 pixels, one byte per row,
// leftmost pixel in the top bit.
extern "C" u8 console_font_8x16[];

namespace
{
    // Printable ASCII (32..127) from the console font, 16 characters per row
    // of a 128x96 intensity texture.
    const int kFontColumns = 16;
    const int kFontWidth = kFontColumns * 8;
    const int kFontHeight = 6 * 16;

    u8 *OverlayFont()
    {
        static u8 *s_Font = NULL;
        if (s_Font)
            return s_Font;
        s_Font = (u8 *)memalign(32, kFontWidth * kFontHeight);
        if (!s_Font)
            return NULL;
        for (int y = 0; y < kFontHeight; ++y)
        {
            for (int x = 0; x < kFontWidth; ++x)
            {
                const int c = 32 + (y / 16) * kFontColumns + x / 8;
                const bool set = (console_font_8x16[c * 16 + y % 16] & (0x80 >> (x % 8))) != 0;
                // I8 textures are stored in 8x4 tiles.
                const int tile = (y / 4) * (kFontWidth / 8) + x / 8;
                s_Font[tile * 32 + (y % 4) * 8 + x % 8] = set ? 0xFF : 0x00;
            }
        }
        DCFlushRange(s_Font, kFontWidth * kFontHeight);
        return s_Font;
    }

    void OverlayQuad(float x0, float y0, float x1, float y1, u32 color)
    {
        GX_Begin(GX_QUADS, GX_VTXFMT0, 4);
        GX_Position3f32(x0, y0, 0.0f);
        GX_Color1u32(color);
        GX_Position3f32(x1, y0, 0.0f);
        GX_Color1u32(color);
        GX_Position3f32(x1, y1, 0.0f);
        GX_Color1u32(color);
        GX_Position3f32(x0, y1, 0.0f);
        GX_Color1u32(color);
        GX_End();
    }

    // A 3x5 block font for the diagnostic panel. Solid quads need no texture,
    // which keeps the panel readable while the 2D text path is diagnosed.
    const char kDiagChars[] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ -./:?";
    const u8 kDiagGlyphs[][5] = {
        {7, 5, 5, 5, 7}, {2, 6, 2, 2, 7}, {7, 1, 7, 4, 7}, {7, 1, 7, 1, 7}, {5, 5, 7, 1, 1},
        {7, 4, 7, 1, 7}, {7, 4, 7, 5, 7}, {7, 1, 1, 2, 2}, {7, 5, 7, 5, 7}, {7, 5, 7, 1, 7},
        {7, 5, 7, 5, 5}, {6, 5, 6, 5, 6}, {7, 4, 4, 4, 7}, {6, 5, 5, 5, 6}, {7, 4, 7, 4, 7},
        {7, 4, 7, 4, 4}, {7, 4, 5, 5, 7}, {5, 5, 7, 5, 5}, {7, 2, 2, 2, 7}, {1, 1, 1, 5, 7},
        {5, 5, 6, 5, 5}, {4, 4, 4, 4, 7}, {5, 7, 7, 5, 5}, {6, 5, 5, 5, 5}, {7, 5, 5, 5, 7},
        {7, 5, 7, 4, 4}, {7, 5, 5, 7, 1}, {7, 5, 7, 6, 5}, {7, 4, 7, 1, 7}, {7, 2, 2, 2, 2},
        {5, 5, 5, 5, 7}, {5, 5, 5, 5, 2}, {5, 5, 7, 7, 5}, {5, 5, 2, 5, 5}, {5, 5, 2, 2, 2},
        {7, 1, 2, 4, 7}, {0, 0, 0, 0, 0}, {0, 0, 7, 0, 0}, {0, 0, 0, 0, 2}, {1, 1, 2, 4, 4},
        {0, 2, 0, 2, 0}, {7, 1, 2, 0, 2},
    };

    const u8 *DiagGlyph(char c)
    {
        if (c >= 'a' && c <= 'z')
            c = (char)(c - 'a' + 'A');
        for (int i = 0; kDiagChars[i]; ++i)
        {
            if (kDiagChars[i] == c)
                return kDiagGlyphs[i];
        }
        return kDiagGlyphs[sizeof(kDiagChars) - 2]; // '?'
    }
    u8 GXPrimitive(VXPRIMITIVETYPE type)
    {
        switch (type)
        {
        case VX_POINTLIST: return GX_POINTS;
        case VX_LINELIST: return GX_LINES;
        case VX_LINESTRIP: return GX_LINESTRIP;
        case VX_TRIANGLESTRIP: return GX_TRIANGLESTRIP;
        case VX_TRIANGLEFAN: return GX_TRIANGLEFAN;
        case VX_TRIANGLELIST:
        default: return GX_TRIANGLES;
        }
    }

    const char *PrimitiveName(VXPRIMITIVETYPE type)
    {
        switch (type)
        {
        case VX_POINTLIST: return "points";
        case VX_LINELIST: return "lines";
        case VX_LINESTRIP: return "linestrip";
        case VX_TRIANGLESTRIP: return "tristrip";
        case VX_TRIANGLEFAN: return "trifan";
        case VX_TRIANGLELIST:
        default: return "triangles";
        }
    }

    const char *CullName(CKDWORD mode)
    {
        switch (mode)
        {
        case VXCULL_NONE: return "none";
        case VXCULL_CW: return "cw";
        case VXCULL_CCW: return "ccw";
        default: return "?";
        }
    }

    inline bool Finite(float value)
    {
        return value == value && fabsf(value) < 1.0e30f;
    }

    CKDWORD PrimitiveCount(VXPRIMITIVETYPE type, int count)
    {
        switch (type)
        {
        case VX_POINTLIST: return (CKDWORD)count;
        case VX_LINELIST: return (CKDWORD)(count / 2);
        case VX_LINESTRIP: return count > 1 ? (CKDWORD)(count - 1) : 0;
        case VX_TRIANGLELIST: return (CKDWORD)(count / 3);
        case VX_TRIANGLESTRIP:
        case VX_TRIANGLEFAN: return count > 2 ? (CKDWORD)(count - 2) : 0;
        default: return 0;
        }
    }

    // The largest GX_Begin batch that keeps whole primitives together.
    int BatchSize(VXPRIMITIVETYPE type)
    {
        switch (type)
        {
        case VX_TRIANGLELIST: return 65535;   // multiple of 3
        case VX_LINELIST: return 65534;       // multiple of 2
        case VX_POINTLIST: return 65535;
        default: return 0;                    // strips and fans cannot be split
        }
    }

    // Direct3D colours are ARGB dwords; GX reads R, G, B, A bytes.
    inline u32 ToRGBA(u32 argb)
    {
        return (argb << 8) | (argb >> 24);
    }

    // Display lists recorded from index buffers, all buffers together. A level
    // needs a few hundred kilobytes.
    const u32 kMaxDisplayListBytes = 8 * 1024 * 1024;

    // Per-draw tracing (TraceDraw) walks every vertex of the draws it logs, so
    // it stays compiled in but off; the frame summaries in BackToFront are cheap.
    const bool kRasterTrace = false;

    // Vertices of indexed draws from engine memory, per frame. Draws of fewer
    // vertices, or that use each vertex about once, are sent directly.
    const u32 kStagingSize = 1024 * 1024;
    const CKDWORD kMinStagedVertices = 32;

    inline u8 *Align32(u8 *p)
    {
        return (u8 *)(((uintptr_t)p + 31) & ~(uintptr_t)31);
    }
}

// Copies the vertices of a draw from engine memory into the staging area as
// packed GX arrays: positions and normals as three floats, colours as RGBA,
// texture coordinates as two floats. False when they do not fit this frame.
CKBOOL CKGXRasterizerContext::StageVertices(const VertexSource &source, CKDWORD vertexCount, bool normals,
                                            int texcoordSets, VertexSource &staged)
{
    if (!m_Staging)
    {
        m_Staging = (u8 *)memalign(32, kStagingSize);
        if (!m_Staging)
            return FALSE;
    }
    const u32 positionBytes = vertexCount * 12;
    const u32 normalBytes = normals ? vertexCount * 12 : 0;
    const u32 colorBytes = source.Diffuse ? vertexCount * 4 : 0;
    const u32 texcoordBytes = vertexCount * 8;
    const u32 needed = positionBytes + normalBytes + colorBytes + texcoordSets * texcoordBytes + (3 + texcoordSets) * 32;
    if (needed > kStagingSize - m_StagingUsed)
        return FALSE;

    u8 *const start = m_Staging + m_StagingUsed;
    u8 *out = start;
    staged = source;
    staged.Buffer = NULL;

    float *positions = (float *)out;
    for (CKDWORD v = 0; v < vertexCount; ++v)
    {
        const float *p = (const float *)(source.Position + (size_t)v * source.PositionStride);
        positions[3 * v + 0] = p[0];
        positions[3 * v + 1] = p[1];
        positions[3 * v + 2] = p[2];
    }
    staged.Position = out;
    staged.PositionStride = 12;
    out = Align32(out + positionBytes);

    if (normals)
    {
        float *normal = (float *)out;
        for (CKDWORD v = 0; v < vertexCount; ++v)
        {
            const float *n = (const float *)(source.Normal + (size_t)v * source.NormalStride);
            normal[3 * v + 0] = n[0];
            normal[3 * v + 1] = n[1];
            normal[3 * v + 2] = n[2];
        }
        staged.Normal = out;
        staged.NormalStride = 12;
        out = Align32(out + normalBytes);
    }

    if (source.Diffuse)
    {
        u32 *colors = (u32 *)out;
        for (CKDWORD v = 0; v < vertexCount; ++v)
            colors[v] = ToRGBA(*(const u32 *)(source.Diffuse + (size_t)v * source.DiffuseStride));
        staged.Diffuse = out;
        staged.DiffuseStride = 4;
        out = Align32(out + colorBytes);
    }

    for (int set = 0; set < texcoordSets; ++set)
    {
        float *uv = (float *)out;
        for (CKDWORD v = 0; v < vertexCount; ++v)
        {
            const float *t = (const float *)(source.Texcoord[set] + (size_t)v * source.TexcoordStride[set]);
            uv[2 * v + 0] = t[0];
            uv[2 * v + 1] = t[1];
        }
        staged.Texcoord[set] = out;
        staged.TexcoordStride[set] = 8;
        out = Align32(out + texcoordBytes);
    }

    // The GPU reads the staged vertices with DMA: the cache lines have to be
    // in main memory before the draw.
    DCFlushRange(start, (u32)(out - start));
    m_StagingUsed += (u32)(out - start);
    return TRUE;
}

CKBOOL CKGXRasterizerContext::CallDisplayList(CKGXBuffer &indexBuffer, VXPRIMITIVETYPE type, CKDWORD startIndex,
                                              int indexCount, CKDWORD vertexCount, CKDWORD vertexFormat,
                                              int attributes)
{
    for (int i = 0; i < indexBuffer.ListCount; ++i)
    {
        const CKGXDisplayList &list = indexBuffer.Lists[i];
        if (list.StartIndex == startIndex && list.IndexCount == (CKDWORD)indexCount &&
            list.VertexCount == vertexCount && list.VertexFormat == vertexFormat &&
            list.Primitive == (u8)type && list.Attributes == (u8)attributes)
        {
            GX_CallDispList(list.Data, list.Size);
            indexBuffer.UsedThisFrame = TRUE;
            ++m_FrameDisplayListCalls;
            return TRUE;
        }
    }

    // A buffer written this frame may be written every frame: keep sending
    // its indices directly.
    if (indexBuffer.LockedFrame == m_Stats.FrameNumber + 1)
        return FALSE;
    int batch = BatchSize(type);
    if (batch == 0)
    {
        if (indexCount > 65535)
            return FALSE;
        batch = indexCount;
    }
    const u32 batches = (u32)((indexCount + batch - 1) / batch);
    const u32 size = (batches * 3 + (u32)indexCount * (u32)attributes * 2 + 31) & ~31u;
    if (size > kMaxDisplayListBytes - m_DisplayListBytes)
        return FALSE;
    if (indexBuffer.ListCount == indexBuffer.ListCapacity)
    {
        const int capacity = indexBuffer.ListCapacity ? indexBuffer.ListCapacity * 2 : 4;
        CKGXDisplayList *lists =
            (CKGXDisplayList *)realloc(indexBuffer.Lists, capacity * sizeof(CKGXDisplayList));
        if (!lists)
            return FALSE;
        indexBuffer.Lists = lists;
        indexBuffer.ListCapacity = capacity;
    }
    u8 *data = (u8 *)memalign(32, size);
    if (!data)
        return FALSE;

    // The commands GX_Begin and GX_IndexNx16 would put in the FIFO, padded with
    // GX_NOP (0) to whole 32-byte lines.
    const CKWORD *indices = (const CKWORD *)indexBuffer.Data + startIndex;
    const u8 primitive = (u8)(GXPrimitive(type) | GX_VTXFMT0);
    u8 *out = data;
    for (int start = 0; start < indexCount; start += batch)
    {
        const int n = (indexCount - start) < batch ? (indexCount - start) : batch;
        *out++ = primitive;
        *out++ = (u8)(n >> 8);
        *out++ = (u8)n;
        for (int i = 0; i < n; ++i)
        {
            const CKDWORD index = indices[start + i];
            const u16 value = (u16)(index < vertexCount ? index : 0);
            for (int a = 0; a < attributes; ++a)
            {
                *out++ = (u8)(value >> 8);
                *out++ = (u8)value;
            }
        }
    }
    memset(out, 0, data + size - out);
    DCFlushRange(data, size);

    CKGXDisplayList &list = indexBuffer.Lists[indexBuffer.ListCount++];
    list.Data = data;
    list.Size = size;
    list.StartIndex = startIndex;
    list.IndexCount = (CKDWORD)indexCount;
    list.VertexCount = vertexCount;
    list.VertexFormat = vertexFormat;
    list.Primitive = (u8)type;
    list.Attributes = (u8)attributes;
    m_DisplayListBytes += size;

    GX_CallDispList(data, size);
    indexBuffer.UsedThisFrame = TRUE;
    ++m_FrameDisplayListCalls;
    return TRUE;
}

// Drops an index buffer's display lists; ones the GPU may still read this
// frame are freed once it is idle.
void CKGXRasterizerContext::ReleaseDisplayLists(CKGXBuffer &indexBuffer, CKBOOL gpuMayRead)
{
    for (int i = 0; i < indexBuffer.ListCount; ++i)
    {
        m_DisplayListBytes -= indexBuffer.Lists[i].Size;
        if (gpuMayRead)
            m_PendingBufferFrees.PushBack(indexBuffer.Lists[i].Data);
        else
            free(indexBuffer.Lists[i].Data);
    }
    indexBuffer.ListCount = 0;
}

void CKGXRasterizerContext::BuildVertexSource(CKGXBuffer &buffer, CKDWORD startVertex, VertexSource &source) const
{
    const CKVertexBufferDesc &desc = buffer.VertexDesc;
    CKRSTVertexLayout layout;
    CKRSTGetVertexLayout(desc.m_VertexFormat, desc.m_TexcoordDims, &layout);
    const CKDWORD stride = desc.m_VertexSize;
    const CKBYTE *data = buffer.Data + (size_t)startVertex * stride;

    memset(&source, 0, sizeof(source));
    source.Format = desc.m_VertexFormat;
    source.Buffer = &buffer;
    source.Position = data + layout.PositionOffset;
    source.PositionStride = stride;
    if (layout.NormalOffset >= 0)
    {
        source.Normal = data + layout.NormalOffset;
        source.NormalStride = stride;
    }
    if (layout.DiffuseOffset >= 0 && buffer.Colors)
    {
        // The RGBA copy, as GX reads colours.
        source.Diffuse = (const CKBYTE *)(buffer.Colors + startVertex);
        source.DiffuseStride = sizeof(u32);
    }
    for (int i = 0; i < layout.TexcoordCount; ++i)
    {
        source.Texcoord[i] = data + layout.TexcoordOffset[i];
        source.TexcoordStride[i] = stride;
    }
    source.TexcoordCount = layout.TexcoordCount;
}

CKBOOL CKGXRasterizerContext::Submit(VXPRIMITIVETYPE type, const VertexSource &source, CKDWORD vertexCount,
                                     const CKWORD *indices, int indexCount, CKDWORD baseVertex,
                                     CKGXBuffer *indexBuffer, CKDWORD startIndex)
{
    const int count = indices ? indexCount : (int)vertexCount;
    ++m_FrameDrawCalls;
    m_FramePrimitives += PrimitiveCount(type, count);
    m_FrameOpen = TRUE;
    if (m_Options.DebugFlags & CKRST_DEBUG_IFH)
        return TRUE;

    const CKBOOL pretransformed = (source.Format & CKRST_DP_TRANSFORM) == 0;
    CKBOOL lit = FALSE;
    ApplyViewport(pretransformed);
    ApplyTransforms(pretransformed);
    ApplyChannels(source, pretransformed, &lit);
    ApplyTextureStages(source, pretransformed, lit);
    ApplyPixelState(pretransformed);

    for (int i = 0; i < 8; ++i)
    {
        if (m_RenderStates[VXRENDERSTATE_WRAP0 + i])
        {
            Diag(CKRST_DIAG_IGNORE_WRAP);
            break;
        }
    }

    // Vertex layout. Normals also feed sphere-map texture generation.
    const bool sendNormal = !pretransformed && source.Normal != NULL;
    const bool sendColor = source.Diffuse != NULL;
    int texcoordSets = 0;
    while (texcoordSets < source.TexcoordCount && texcoordSets < 8 && source.Texcoord[texcoordSets])
        ++texcoordSets;

    // Engine memory drawn with indices that reuse its vertices: staged as arrays.
    VertexSource stagedSource;
    const bool staged = wiisystem::GetVertexArrays() && !source.Buffer && indices && baseVertex == 0 &&
                        vertexCount >= kMinStagedVertices && vertexCount <= 0x10000 &&
                        (CKDWORD)count > vertexCount &&
                        StageVertices(source, vertexCount, sendNormal, texcoordSets, stagedSource);
    const VertexSource &vertices = staged ? stagedSource : source;

    // Vertex buffer and staged colours are already RGBA. GX arrays take an
    // 8-bit stride and 16-bit indices.
    const bool rgbaColors = source.Buffer != NULL || staged;
    const bool arrays = wiisystem::GetVertexArrays() &&
                        (staged || (source.Buffer && source.PositionStride <= 255 && vertexCount <= 0x10000));
    const u8 input = arrays ? GX_INDEX16 : GX_DIRECT;

    if (pretransformed)
        ++m_Frame2DDraws;
    else
        ++m_Frame3DDraws;
    if (staged)
    {
        ++m_FrameStagedDraws;
        ++m_FrameArrayDraws;
    }
    else if (arrays)
        ++m_FrameArrayDraws;
    else
        ++m_FrameDirectDraws;
    if (indices)
        m_FrameIndexedVertices += (CKDWORD)count;

    // The vertex descriptor only when the attributes change; arrays every draw.
    const u32 vertexFormat = (arrays ? 1u : 0u) | (sendNormal ? 2u : 0u) | (sendColor ? 4u : 0u) | ((u32)texcoordSets << 3);
    if (!m_Applied.VertexFormatValid || m_Applied.VertexFormat != vertexFormat)
    {
        GX_ClearVtxDesc();
        GX_SetVtxDesc(GX_VA_POS, input);
        GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
        if (sendNormal)
        {
            GX_SetVtxDesc(GX_VA_NRM, input);
            GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_NRM, GX_NRM_XYZ, GX_F32, 0);
        }
        if (sendColor)
        {
            GX_SetVtxDesc(GX_VA_CLR0, input);
            GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_CLR0, GX_CLR_RGBA, GX_RGBA8, 0);
        }
        for (int i = 0; i < texcoordSets; ++i)
        {
            GX_SetVtxDesc(GX_VA_TEX0 + i, input);
            GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_TEX0 + i, GX_TEX_ST, GX_F32, 0);
        }
        m_Applied.VertexFormatValid = true;
        m_Applied.VertexFormat = vertexFormat;
    }
    if (arrays)
    {
        GX_SetArray(GX_VA_POS, (void *)vertices.Position, (u8)vertices.PositionStride);
        if (sendNormal)
            GX_SetArray(GX_VA_NRM, (void *)vertices.Normal, (u8)vertices.NormalStride);
        if (sendColor)
            GX_SetArray(GX_VA_CLR0, (void *)vertices.Diffuse, (u8)vertices.DiffuseStride);
        for (int i = 0; i < texcoordSets; ++i)
            GX_SetArray(GX_VA_TEX0 + i, (void *)vertices.Texcoord[i], (u8)vertices.TexcoordStride[i]);

        // Indexed data is cached by the GP.  Dolphin does not model that cache,
        // so a missing invalidate only shows up on a console: after moving an
        // array, vertices can otherwise come from the previous mesh's cache
        // lines (the level disappears while the immediate-mode HUD still
        // draws).  The invalidate is two GP cycles, so do it for every array
        // change rather than trying to track which pointers moved.
        GX_InvVtxCache();
    }
    if (source.Buffer)
        source.Buffer->UsedThisFrame = TRUE;

    if (kRasterTrace && !pretransformed)
    {
        if (m_Trace3DDraws < 12)
        {
            TraceDraw("3D", type, vertices, vertexCount, count, baseVertex, arrays, staged);
            ++m_Trace3DDraws;
        }
        if (count >= 500 && m_TraceBig3DDraws < 12)
        {
            TraceDraw("3D big", type, vertices, vertexCount, count, baseVertex, arrays, staged);
            ++m_TraceBig3DDraws;
        }
    }

    auto vertexIndex = [&](int i) -> CKDWORD {
        CKDWORD index = indices ? (CKDWORD)indices[i] : (CKDWORD)i;
        index += baseVertex;
        return index < vertexCount ? index : 0;
    };
    // Position and texture coordinates from one vertex, normal and colour
    // from another (the same one unless flat shading).
    auto emit = [&](CKDWORD index, CKDWORD attributes) {
        if (arrays)
        {
            GX_Position1x16((u16)index);
            if (sendNormal)
                GX_Normal1x16((u16)attributes);
            if (sendColor)
                GX_Color1x16((u16)attributes);
            for (int set = 0; set < texcoordSets; ++set)
                GX_TexCoord1x16((u16)index);
            return;
        }
        const float *position = (const float *)(source.Position + (size_t)index * source.PositionStride);
        GX_Position3f32(position[0], position[1], position[2]);
        if (sendNormal)
        {
            const float *normal = (const float *)(source.Normal + (size_t)attributes * source.NormalStride);
            GX_Normal3f32(normal[0], normal[1], normal[2]);
        }
        if (sendColor)
        {
            const u32 color = *(const u32 *)(source.Diffuse + (size_t)attributes * source.DiffuseStride);
            GX_Color1u32(rgbaColors ? color : ToRGBA(color));
        }
        for (int set = 0; set < texcoordSets; ++set)
        {
            const float *uv = (const float *)(source.Texcoord[set] + (size_t)index * source.TexcoordStride[set]);
            GX_TexCoord2f32(uv[0], uv[1]);
        }
    };

    // GX always interpolates. Direct3D flat shading gives each triangle the
    // colour of its first vertex (the second for fans), so send separate
    // triangles that repeat it; strips keep their alternating winding.
    const bool flat = m_RenderStates[VXRENDERSTATE_SHADEMODE] == VXSHADE_FLAT && (sendColor || sendNormal) &&
                      (type == VX_TRIANGLELIST || type == VX_TRIANGLESTRIP || type == VX_TRIANGLEFAN);
    if (flat)
    {
        const int triangles = (int)PrimitiveCount(type, count);
        const int perBatch = 65535 / 3;
        for (int first = 0; first < triangles; first += perBatch)
        {
            const int n = (triangles - first) < perBatch ? (triangles - first) : perBatch;
            GX_Begin(GX_TRIANGLES, GX_VTXFMT0, (u16)(n * 3));
            for (int t = first; t < first + n; ++t)
            {
                int v[3];
                int provoking;
                if (type == VX_TRIANGLESTRIP)
                {
                    v[0] = (t & 1) ? t + 1 : t;
                    v[1] = (t & 1) ? t : t + 1;
                    v[2] = t + 2;
                    provoking = t;
                }
                else if (type == VX_TRIANGLEFAN)
                {
                    v[0] = 0;
                    v[1] = t + 1;
                    v[2] = t + 2;
                    provoking = t + 1;
                }
                else
                {
                    v[0] = 3 * t;
                    v[1] = 3 * t + 1;
                    v[2] = 3 * t + 2;
                    provoking = 3 * t;
                }
                const CKDWORD attributes = vertexIndex(provoking);
                for (int k = 0; k < 3; ++k)
                    emit(vertexIndex(v[k]), attributes);
            }
            GX_End();
        }
        return TRUE;
    }

    const u8 primitive = GXPrimitive(type);
    int batch = BatchSize(type);
    if (batch == 0)
    {
        batch = count;
        if (batch > 65535)
        {
            Diag(CKRST_DIAG_REJECT_INVALID_PARAMETER);
            batch = 65535;
        }
    }

    // Every attribute of a vertex shares its index: send it once per attribute.
    const int attributeCount = 1 + (sendNormal ? 1 : 0) + (sendColor ? 1 : 0) + texcoordSets;
    if (wiisystem::GetDisplayLists() && arrays && indexBuffer && indices && baseVertex == 0 &&
        CallDisplayList(*indexBuffer, type, startIndex, count, vertexCount, vertexFormat, attributeCount))
        return TRUE;
    for (int start = 0; start < count; start += batch)
    {
        const int n = (count - start) < batch ? (count - start) : batch;
        GX_Begin(primitive, GX_VTXFMT0, (u16)n);
        if (arrays)
        {
            for (int i = 0; i < n; ++i)
            {
                const u16 index = (u16)vertexIndex(start + i);
                for (int a = 0; a < attributeCount; ++a)
                    wgPipe->U16 = index;
            }
        }
        else
        {
            for (int i = 0; i < n; ++i)
            {
                const CKDWORD index = vertexIndex(start + i);
                emit(index, index);
            }
        }
        GX_End();
    }
    return TRUE;
}

void CKGXRasterizerContext::TraceDraw(const char *label, VXPRIMITIVETYPE type, const VertexSource &source,
                                      CKDWORD vertexCount, int indexCount, CKDWORD baseVertex, bool arrays,
                                      bool staged)
{
    float minX = 0.0f, minY = 0.0f, minZ = 0.0f;
    float maxX = 0.0f, maxY = 0.0f, maxZ = 0.0f;
    bool haveBounds = false;
    int bad = 0, samples = 0;
    if (source.Position && source.PositionStride >= 12)
    {
        CKDWORD limit = vertexCount;
        if (limit > 65536)
            limit = 65536;
        for (CKDWORD i = 0; i < limit; ++i)
        {
            const float *p = (const float *)(source.Position + (size_t)i * source.PositionStride);
            if (!Finite(p[0]) || !Finite(p[1]) || !Finite(p[2]))
            {
                ++bad;
                continue;
            }
            if (!haveBounds)
            {
                minX = maxX = p[0];
                minY = maxY = p[1];
                minZ = maxZ = p[2];
                haveBounds = true;
            }
            else
            {
                if (p[0] < minX) minX = p[0];
                if (p[0] > maxX) maxX = p[0];
                if (p[1] < minY) minY = p[1];
                if (p[1] > maxY) maxY = p[1];
                if (p[2] < minZ) minZ = p[2];
                if (p[2] > maxZ) maxZ = p[2];
            }
            ++samples;
        }
    }

    char bounds[160];
    if (haveBounds)
        snprintf(bounds, sizeof(bounds), "pos [%.3g %.3g %.3g]..[%.3g %.3g %.3g]",
                 minX, minY, minZ, maxX, maxY, maxZ);
    else
        snprintf(bounds, sizeof(bounds), "pos unavailable");

    const CKDWORD cull = m_RenderStates[VXRENDERSTATE_CULLMODE];
    const CKDWORD ztest = m_RenderStates[VXRENDERSTATE_ZENABLE];
    const CKDWORD zfunc = m_RenderStates[VXRENDERSTATE_ZFUNC];
    const CKDWORD zwrite = m_RenderStates[VXRENDERSTATE_ZWRITEENABLE];
    const CKDWORD blend = m_RenderStates[VXRENDERSTATE_ALPHABLENDENABLE];
    const CKDWORD alphaTest = m_RenderStates[VXRENDERSTATE_ALPHATESTENABLE];
    const VxMatrix &projection = m_Matrices[CKRSTMatrixSlot(VXMATRIX_PROJECTION)];

    wiisystem::Trace("%s: %s, %s, %d indices, %u vertices, base %u, %s (%d bad/%d); "
                     "cull %s, ztest %u/%u/%u, blend %u, alpha %u, tex %u/%u; "
                     "viewport %dx%d; proj z %.4f %.4f %.4f %.4f",
                     label, PrimitiveName(type), staged ? "staged" : (arrays ? "array" : "direct"),
                     indexCount, vertexCount, baseVertex, bounds, bad, samples,
                     CullName(cull), ztest, zfunc, zwrite, blend, alphaTest,
                     m_Textures[0], m_Textures[1],
                     (int)m_Viewport.ViewWidth, (int)m_Viewport.ViewHeight,
                     projection[2][2], projection[2][3], projection[3][2], projection[3][3]);
}

// A screen-space rectangle with fixed state, for clears.
void CKGXRasterizerContext::DrawScreenQuad(float x0, float y0, float x1, float y1, float z, CKDWORD color,
                                           CKBOOL writeColor, CKBOOL writeDepth)
{
    const int width = m_Target ? m_TargetWidth : m_Width;
    const int height = m_Target ? m_TargetHeight : m_Height;
    GX_SetViewport(0.0f, 0.0f, (f32)width, (f32)height, 0.0f, 1.0f);
    GX_SetScissor(0, 0, width, height);
    ApplyTransforms(TRUE);

    GX_SetNumChans(1);
    GX_SetChanCtrl(GX_COLOR0A0, GX_DISABLE, GX_SRC_REG, GX_SRC_VTX, GX_LIGHTNULL, GX_DF_NONE, GX_AF_NONE);
    GX_SetNumTexGens(0);
    GX_SetNumTevStages(1);
    GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLOR0A0);
    GX_SetTevOp(GX_TEVSTAGE0, GX_PASSCLR);

    GX_SetZMode(GX_TRUE, GX_ALWAYS, writeDepth ? GX_TRUE : GX_FALSE);
    GX_SetZCompLoc(GX_TRUE);
    GX_SetAlphaCompare(GX_ALWAYS, 0, GX_AOP_AND, GX_ALWAYS, 0);
    GX_SetBlendMode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_CLEAR);
    GX_SetColorUpdate(writeColor ? GX_TRUE : GX_FALSE);
    GX_SetAlphaUpdate(writeColor ? GX_TRUE : GX_FALSE);
    GX_SetCullMode(GX_CULL_NONE);
    GXColor none = {0, 0, 0, 0};
    GX_SetFog(GX_FOG_NONE, 0.0f, 1.0f, 0.1f, 1.0f, none);

    GX_ClearVtxDesc();
    GX_SetVtxDesc(GX_VA_POS, GX_DIRECT);
    GX_SetVtxDesc(GX_VA_CLR0, GX_DIRECT);
    GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
    GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_CLR0, GX_CLR_RGBA, GX_RGBA8, 0);

    const u32 rgba = ToRGBA(color);
    GX_Begin(GX_QUADS, GX_VTXFMT0, 4);
    GX_Position3f32(x0, y0, z);
    GX_Color1u32(rgba);
    GX_Position3f32(x1, y0, z);
    GX_Color1u32(rgba);
    GX_Position3f32(x1, y1, z);
    GX_Color1u32(rgba);
    GX_Position3f32(x0, y1, z);
    GX_Color1u32(rgba);
    GX_End();

    GX_SetColorUpdate(GX_TRUE);
    ForgetAppliedState();
}

// System screens over the picture: the on-screen keyboard and the HOME menu.
void CKGXRasterizerContext::DrawOverlay()
{
    int total = 0;
    for (int layer = 0; layer < wiisystem::OVERLAY_LAYER_COUNT; ++layer)
        total += wiisystem::GetOverlay((wiisystem::OverlayLayer)layer, NULL);
    u8 *font = total > 0 ? OverlayFont() : NULL;
    if (!font)
        return;

    GX_SetViewport(0.0f, 0.0f, (f32)m_Width, (f32)m_Height, 0.0f, 1.0f);
    GX_SetScissor(0, 0, m_Width, m_Height);
    ApplyTransforms(TRUE);
    GX_SetNumChans(1);
    GX_SetChanCtrl(GX_COLOR0A0, GX_DISABLE, GX_SRC_REG, GX_SRC_VTX, GX_LIGHTNULL, GX_DF_NONE, GX_AF_NONE);
    GX_SetNumTevStages(1);
    GX_SetZMode(GX_FALSE, GX_ALWAYS, GX_FALSE);
    GX_SetAlphaCompare(GX_ALWAYS, 0, GX_AOP_AND, GX_ALWAYS, 0);
    GX_SetBlendMode(GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_CLEAR);
    GX_SetColorUpdate(GX_TRUE);
    GX_SetCullMode(GX_CULL_NONE);
    GXColor none = {0, 0, 0, 0};
    GX_SetFog(GX_FOG_NONE, 0.0f, 1.0f, 0.1f, 1.0f, none);

    GXTexObj fontObject;
    GX_InitTexObj(&fontObject, font, kFontWidth, kFontHeight, GX_TF_I8, GX_CLAMP, GX_CLAMP, GX_FALSE);
    GX_InitTexObjLOD(&fontObject, GX_NEAR, GX_NEAR, 0.0f, 0.0f, 0.0f, GX_FALSE, GX_FALSE, GX_ANISO_1);
    GX_LoadTexObj(&fontObject, GX_TEXMAP0);
    GX_SetTexCoordGen(GX_TEXCOORD0, GX_TG_MTX2x4, GX_TG_TEX0, GX_IDENTITY);

    for (int layer = 0; layer < wiisystem::OVERLAY_LAYER_COUNT; ++layer)
    {
        const wiisystem::OverlayItem *items = NULL;
        const int count = wiisystem::GetOverlay((wiisystem::OverlayLayer)layer, &items);
        for (int i = 0; i < count; ++i)
        {
            const wiisystem::OverlayItem &item = items[i];

            // Box: fill, then a two-pixel border.
            GX_SetNumTexGens(0);
            GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLOR0A0);
            GX_SetTevOp(GX_TEVSTAGE0, GX_PASSCLR);
            GX_ClearVtxDesc();
            GX_SetVtxDesc(GX_VA_POS, GX_DIRECT);
            GX_SetVtxDesc(GX_VA_CLR0, GX_DIRECT);
            GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
            GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_CLR0, GX_CLR_RGBA, GX_RGBA8, 0);
            if (item.Fill & 0xFF)
                OverlayQuad(item.X0, item.Y0, item.X1, item.Y1, item.Fill);
            if (item.Border & 0xFF)
            {
                const float b = 2.0f;
                OverlayQuad(item.X0, item.Y0, item.X1, item.Y0 + b, item.Border);
                OverlayQuad(item.X0, item.Y1 - b, item.X1, item.Y1, item.Border);
                OverlayQuad(item.X0, item.Y0 + b, item.X0 + b, item.Y1 - b, item.Border);
                OverlayQuad(item.X1 - b, item.Y0 + b, item.X1, item.Y1 - b, item.Border);
            }

            // Text, centered: the glyph texture's intensity is the coverage.
            const int length = (int)strnlen(item.Text, sizeof(item.Text));
            if (length == 0 || !(item.TextColor & 0xFF))
                continue;
            GX_SetNumTexGens(1);
            GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP0, GX_COLOR0A0);
            GX_SetTevOp(GX_TEVSTAGE0, GX_MODULATE);
            GX_SetVtxDesc(GX_VA_TEX0, GX_DIRECT);
            GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_TEX0, GX_TEX_ST, GX_F32, 0);

            const float scale = item.TextScale > 0.0f ? item.TextScale : 1.0f;
            const float cw = 8.0f * scale;
            const float ch = 16.0f * scale;
            float x = floorf((item.X0 + item.X1 - length * cw) * 0.5f);
            const float y = floorf((item.Y0 + item.Y1 - ch) * 0.5f);
            GX_Begin(GX_QUADS, GX_VTXFMT0, (u16)(length * 4));
            for (int c = 0; c < length; ++c, x += cw)
            {
                int glyph = (u8)item.Text[c] - 32;
                if (glyph < 0 || glyph >= kFontColumns * 6)
                    glyph = '?' - 32;
                const float u0 = (float)(glyph % kFontColumns * 8) / kFontWidth;
                const float v0 = (float)(glyph / kFontColumns * 16) / kFontHeight;
                const float u1 = u0 + 8.0f / kFontWidth;
                const float v1 = v0 + 16.0f / kFontHeight;
                GX_Position3f32(x, y, 0.0f);
                GX_Color1u32(item.TextColor);
                GX_TexCoord2f32(u0, v0);
                GX_Position3f32(x + cw, y, 0.0f);
                GX_Color1u32(item.TextColor);
                GX_TexCoord2f32(u1, v0);
                GX_Position3f32(x + cw, y + ch, 0.0f);
                GX_Color1u32(item.TextColor);
                GX_TexCoord2f32(u1, v1);
                GX_Position3f32(x, y + ch, 0.0f);
                GX_Color1u32(item.TextColor);
                GX_TexCoord2f32(u0, v1);
            }
            GX_End();
        }
    }
    ForgetAppliedState();
}

// The Wii Remote pointer, drawn over the picture while the game shows its cursor.
void CKGXRasterizerContext::DrawDiagnosticOverlay()
{
    if (!wiisystem::GetDiagnosticOverlay() || !m_DiagLines[0][0])
        return;

    GX_SetViewport(0.0f, 0.0f, (f32)m_Width, (f32)m_Height, 0.0f, 1.0f);
    GX_SetScissor(0, 0, m_Width, m_Height);
    ApplyTransforms(TRUE);
    GX_SetNumChans(1);
    GX_SetChanCtrl(GX_COLOR0A0, GX_DISABLE, GX_SRC_REG, GX_SRC_VTX, GX_LIGHTNULL, GX_DF_NONE, GX_AF_NONE);
    GX_SetNumTexGens(0);
    GX_SetNumTevStages(1);
    GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLOR0A0);
    GX_SetTevOp(GX_TEVSTAGE0, GX_PASSCLR);
    GX_SetZMode(GX_FALSE, GX_ALWAYS, GX_FALSE);
    GX_SetAlphaCompare(GX_ALWAYS, 0, GX_AOP_AND, GX_ALWAYS, 0);
    GX_SetBlendMode(GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_CLEAR);
    GX_SetColorUpdate(GX_TRUE);
    GX_SetCullMode(GX_CULL_NONE);
    GXColor none = {0, 0, 0, 0};
    GX_SetFog(GX_FOG_NONE, 0.0f, 1.0f, 0.1f, 1.0f, none);

    GX_ClearVtxDesc();
    GX_SetVtxDesc(GX_VA_POS, GX_DIRECT);
    GX_SetVtxDesc(GX_VA_CLR0, GX_DIRECT);
    GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
    GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_CLR0, GX_CLR_RGBA, GX_RGBA8, 0);

    // 3x5 cells, two pixels between characters and three between lines.
    const float cw = 4.0f;
    const float ch = 6.0f;
    const float glyphWidth = 3.0f * cw;
    const float linePitch = 5.0f * ch + 4.0f;
    OverlayQuad(2.0f, 2.0f, 14.0f + 33.0f * (glyphWidth + 2.0f), 8.0f + 5.0f * linePitch,
                0x000000A0);

    for (int line = 0; line < 5; ++line)
    {
        const char *text = m_DiagLines[line];
        const float y = 6.0f + line * linePitch;
        for (int i = 0; text[i] && i < 40; ++i)
        {
            const u8 *glyph = DiagGlyph(text[i]);
            const float x = 6.0f + i * (glyphWidth + 2.0f);
            for (int row = 0; row < 5; ++row)
            {
                for (int col = 0; col < 3; ++col)
                {
                    if (glyph[row] & (4 >> col))
                    {
                        OverlayQuad(x + col * cw, y + row * ch, x + col * cw + cw - 1.0f,
                                    y + row * ch + ch - 1.0f, 0xFFFFFFFF);
                    }
                }
            }
        }
    }
}

void CKGXRasterizerContext::DrawPointer()
{
    float x, y, angle;
    if (!wiisystem::GetPointer(&x, &y, &angle))
        return;

    // Arrow outline (tip at the origin), in pixels.
    static const float kArrow[][2] = {
        {0.0f, 0.0f}, {0.0f, 19.0f}, {5.0f, 15.0f}, {9.0f, 23.0f},
        {12.0f, 21.5f}, {8.5f, 13.5f}, {14.0f, 13.5f},
    };
    // Triangles of the (concave) arrow.
    static const int kTriangles[][3] = {
        {0, 1, 2}, {0, 2, 5}, {0, 5, 6}, {2, 3, 4}, {2, 4, 5},
    };

    const float radians = angle * (float)M_PI / 180.0f;
    const float cs = cosf(radians);
    const float sn = sinf(radians);

    GX_SetViewport(0.0f, 0.0f, (f32)m_Width, (f32)m_Height, 0.0f, 1.0f);
    GX_SetScissor(0, 0, m_Width, m_Height);
    ApplyTransforms(TRUE);
    GX_SetNumChans(1);
    GX_SetChanCtrl(GX_COLOR0A0, GX_DISABLE, GX_SRC_REG, GX_SRC_VTX, GX_LIGHTNULL, GX_DF_NONE, GX_AF_NONE);
    GX_SetNumTexGens(0);
    GX_SetNumTevStages(1);
    GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLOR0A0);
    GX_SetTevOp(GX_TEVSTAGE0, GX_PASSCLR);
    GX_SetZMode(GX_FALSE, GX_ALWAYS, GX_FALSE);
    GX_SetAlphaCompare(GX_ALWAYS, 0, GX_AOP_AND, GX_ALWAYS, 0);
    GX_SetBlendMode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_CLEAR);
    GX_SetColorUpdate(GX_TRUE);
    GX_SetCullMode(GX_CULL_NONE);
    GXColor none = {0, 0, 0, 0};
    GX_SetFog(GX_FOG_NONE, 0.0f, 1.0f, 0.1f, 1.0f, none);

    GX_ClearVtxDesc();
    GX_SetVtxDesc(GX_VA_POS, GX_DIRECT);
    GX_SetVtxDesc(GX_VA_CLR0, GX_DIRECT);
    GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
    GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_CLR0, GX_CLR_RGBA, GX_RGBA8, 0);

    // A dark, slightly larger copy first gives the white arrow an outline.
    const struct
    {
        float Scale;
        float OffsetX;
        float OffsetY;
        u32 Color;
    } passes[] = {
        {1.18f, -1.2f, -1.6f, 0x202020FF},
        {1.0f, 0.0f, 0.0f, 0xFFFFFFFF},
    };
    const int triangleCount = (int)(sizeof(kTriangles) / sizeof(kTriangles[0]));
    for (size_t pass = 0; pass < sizeof(passes) / sizeof(passes[0]); ++pass)
    {
        GX_Begin(GX_TRIANGLES, GX_VTXFMT0, (u16)(triangleCount * 3));
        for (int t = 0; t < triangleCount; ++t)
        {
            for (int v = 0; v < 3; ++v)
            {
                const float px = kArrow[kTriangles[t][v]][0] * passes[pass].Scale + passes[pass].OffsetX;
                const float py = kArrow[kTriangles[t][v]][1] * passes[pass].Scale + passes[pass].OffsetY;
                GX_Position3f32(x + px * cs - py * sn, y + px * sn + py * cs, 0.0f);
                GX_Color1u32(passes[pass].Color);
            }
        }
        GX_End();
    }
    ForgetAppliedState();
}
