// A simple software font renderer using freetype + gx2, to replace OSScreen
#include "font.h"

#include <stdarg.h>
#include <string.h>
#include <stdlib.h>
#include <malloc.h>

#include <coreinit/memory.h>
#include <whb/gfx.h>
#include <gx2/draw.h>
#include <gx2/mem.h>
#include <gx2/registers.h>
#include <gx2/utils.h>
#include <gx2r/surface.h>
#include <gx2r/draw.h>
#include <ft2build.h>
#include FT_FREETYPE_H

#include "shaders/font_texture.h"

static WHBGfxShaderGroup fontShader = {};
static GX2Texture fontTexture = {};
static GX2Sampler fontSampler = {};
static FT_Library ft_lib = NULL;
static FT_Face ft_face   = NULL;

static uint8_t font_r = 255, font_g = 255, font_b = 255, font_a = 255;

static const float font_vertex_buffer[] __attribute__ ((aligned (GX2_VERTEX_BUFFER_ALIGNMENT))) = {
   -1.0f, -1.0f,  0.0f, 1.0f,
    1.0f, -1.0f,  1.0f, 1.0f,
    1.0f,  1.0f,  1.0f, 0.0f,
   -1.0f,  1.0f,  0.0f, 0.0f,
};

void Font_Init(void)
{
    // Load the system font
    void *font = NULL;
    uint32_t size = 0;
    OSGetSharedData(OS_SHAREDDATATYPE_FONT_STANDARD, 0, &font, &size);

    if (font && size) {
        FT_Init_FreeType(&ft_lib);
        FT_New_Memory_Face(ft_lib, (FT_Byte *) font, size, 0, &ft_face);
    }

    // Load the shader
    WHBGfxLoadGFDShaderGroup(&fontShader, 0, font_texture_gsh);

    // Initialize the shader attributes
    WHBGfxInitShaderAttribute(&fontShader, "in_pos", 0, 0, GX2_ATTRIB_FORMAT_FLOAT_32_32);
    WHBGfxInitShaderAttribute(&fontShader, "in_texCoord", 0, 8, GX2_ATTRIB_FORMAT_FLOAT_32_32);
    
    // Initialize the fetch shader
    WHBGfxInitFetchShader(&fontShader);

    // Create a texture to draw the text to
    fontTexture.surface.dim = GX2_SURFACE_DIM_TEXTURE_2D;
    fontTexture.surface.use = GX2_SURFACE_USE_TEXTURE;
    fontTexture.surface.format = GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8;
    fontTexture.surface.tileMode = GX2_TILE_MODE_LINEAR_ALIGNED;
    fontTexture.surface.depth = 1;
    fontTexture.surface.width = FONT_BUFFER_WIDTH;
    fontTexture.surface.height = FONT_BUFFER_HEIGHT;
    fontTexture.surface.mipLevels = 1;
    fontTexture.viewNumSlices = 1;
    fontTexture.viewNumMips = 1;
    fontTexture.compMap = GX2_COMP_MAP(GX2_SQ_SEL_R, GX2_SQ_SEL_G, GX2_SQ_SEL_B, GX2_SQ_SEL_A);

    GX2RCreateSurface(&fontTexture.surface, GX2R_RESOURCE_BIND_TEXTURE | GX2R_RESOURCE_USAGE_CPU_WRITE | GX2R_RESOURCE_USAGE_GPU_READ);
    GX2InitTextureRegs(&fontTexture);

    // Create a sampler
    GX2InitSampler(&fontSampler, GX2_TEX_CLAMP_MODE_WRAP, GX2_TEX_MIP_FILTER_MODE_POINT);

    // Clear the texture buffer
    Font_Clear();
}

void Font_Deinit(void)
{
    FT_Done_Face(ft_face);
    FT_Done_FreeType(ft_lib);

    WHBGfxFreeShaderGroup(&fontShader);
    GX2RDestroySurfaceEx(&fontTexture.surface, GX2R_RESOURCE_BIND_NONE);
}

void Font_Draw(void)
{
    GX2SetFetchShader(&fontShader.fetchShader);
    GX2SetVertexShader(fontShader.vertexShader);
    GX2SetPixelShader(fontShader.pixelShader);

    GX2SetPixelTexture(&fontTexture, 0);
    GX2SetPixelSampler(&fontSampler, 0);

    GX2SetAttribBuffer(0, sizeof(font_vertex_buffer), 4 * sizeof(float), font_vertex_buffer);
    GX2DrawEx(GX2_PRIMITIVE_MODE_QUADS, 4, 0, 1);
}

void Font_Draw_TVDRC(void)
{
    WHBGfxBeginRender();

    WHBGfxBeginRenderTV();
    WHBGfxClearColor(GX2_CLEAR_COLOR);
    Font_Draw();
    WHBGfxFinishRenderTV();

    WHBGfxBeginRenderDRC();
    WHBGfxClearColor(GX2_CLEAR_COLOR);
    Font_Draw();
    WHBGfxFinishRenderDRC();

    WHBGfxFinishRender();
}

void Font_Clear(void)
{
    uint8_t* pixels = (uint8_t*) GX2RLockSurfaceEx(&fontTexture.surface, 0, GX2R_RESOURCE_BIND_NONE);
    memset(pixels, 0, fontTexture.surface.imageSize);
    GX2RUnlockSurfaceEx(&fontTexture.surface, 0, GX2R_RESOURCE_BIND_NONE);
}

static void draw_freetype_bitmap(FT_Bitmap *bitmap, FT_Int x, FT_Int y, uint8_t* dst_buffer) {
    FT_Int i, j, p, q;
    FT_Int x_max = x + bitmap->width;
    FT_Int y_max = y + bitmap->rows;

    for (i = x, p = 0; i < x_max; i++, p++) {
        for (j = y, q = 0; j < y_max; j++, q++) {
            if (i < 0 || j < 0 || i >= FONT_BUFFER_WIDTH || j >= FONT_BUFFER_HEIGHT) {
                continue;
            }

            float opacity = bitmap->buffer[q * bitmap->pitch + p] / 255.0f;
            uint32_t offset = (i + j * fontTexture.surface.pitch) * 4;
            dst_buffer[offset    ] = font_r;
            dst_buffer[offset + 1] = font_g;
            dst_buffer[offset + 2] = font_b;
            dst_buffer[offset + 3] = font_a * opacity;
        }
    }
}

void Font_Printw(uint32_t x, uint32_t y, const wchar_t* string)
{
    FT_GlyphSlot slot = ft_face->glyph;
    FT_Vector pen = {(int) x, (int) y};
    uint8_t* pixels = (uint8_t*) GX2RLockSurfaceEx(&fontTexture.surface, 0, GX2R_RESOURCE_BIND_NONE);

    for (; *string; string++) {
        uint32_t charcode = *string;

        if (charcode == '\n') {
            pen.y += ft_face->size->metrics.height >> 6;
            pen.x = x;
            continue;
        }

        FT_Load_Glyph(ft_face, FT_Get_Char_Index(ft_face, charcode), FT_LOAD_DEFAULT);
        FT_Render_Glyph(slot, FT_RENDER_MODE_NORMAL);

        draw_freetype_bitmap(&slot->bitmap, pen.x + slot->bitmap_left, pen.y - slot->bitmap_top, pixels);
        pen.x += slot->advance.x >> 6;
    }

    GX2RUnlockSurfaceEx(&fontTexture.surface, 0, GX2R_RESOURCE_BIND_NONE);
}

void Font_Print(uint32_t x, uint32_t y, const char* string)
{
    wchar_t *buffer = calloc(strlen(string) + 1, sizeof(wchar_t));

    size_t num = mbstowcs(buffer, string, strlen(string));
    if (num > 0) {
        buffer[num] = 0;
    } 
    else {
        wchar_t* tmp = buffer;
        while ((*tmp++ = *string++));
    }

    Font_Printw(x, y, buffer);
    free(buffer);
}

void Font_Printf(uint32_t x, uint32_t y, const char* msg, ...)
{
    va_list args;
    va_start(args, msg);

    char* tmp = NULL;
    if((vasprintf(&tmp, msg, args) >= 0) && tmp) {
        Font_Print(x, y, tmp);
    }

    va_end(args);
    free(tmp);
}

void Font_SetColor(uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
    font_r = r;
    font_g = g;
    font_b = b;
    font_a = a;
}

void Font_SetSize(uint32_t size)
{
    FT_Set_Pixel_Sizes(ft_face, 0, size);
}

// ---------------------------------------------------------------------------
// Overlay box: a small text box drawn on top of the stream (stats overlay).
// It uses its own small texture instead of the full-screen one above, and the
// letters are rendered once up front, so updating the text costs very little.
// ---------------------------------------------------------------------------

#define OVERLAY_FIRST_CHAR 32  // ' '
#define OVERLAY_LAST_CHAR 126  // '~'
#define OVERLAY_PADDING 6
#define OVERLAY_BACKGROUND_ALPHA 170 // dark, partly see-through background

typedef struct {
    uint8_t* bitmap; // 8-bit coverage, width * rows
    int16_t left;    // bitmap position relative to the pen
    int16_t top;
    uint16_t width;
    uint16_t rows;
    int16_t advance; // how far the pen moves after this letter
} OverlayGlyph;

static GX2Texture overlayTexture;
static GX2Sampler overlaySampler;
static float* overlayVertices = NULL;
static OverlayGlyph overlayGlyphs[OVERLAY_LAST_CHAR - OVERLAY_FIRST_CHAR + 1];
static int overlayLineHeight = 0;
static int overlayAscender = 0;
static bool overlayReady = false;

#define OVERLAY_VERTICES_SIZE (16 * sizeof(float))

bool Font_OverlayInit(uint32_t width, uint32_t height, uint32_t fontSize,
                      float x, float y, float screenWidth, float screenHeight)
{
    if (overlayReady || !ft_face) {
        return overlayReady;
    }

    // Render the printable ASCII letters once, at the overlay's size
    FT_UShort previousSize = ft_face->size ? ft_face->size->metrics.y_ppem : 0;
    FT_Set_Pixel_Sizes(ft_face, 0, fontSize);
    overlayLineHeight = ft_face->size->metrics.height >> 6;
    overlayAscender = ft_face->size->metrics.ascender >> 6;

    for (int c = OVERLAY_FIRST_CHAR; c <= OVERLAY_LAST_CHAR; c++) {
        OverlayGlyph* glyph = &overlayGlyphs[c - OVERLAY_FIRST_CHAR];
        memset(glyph, 0, sizeof(*glyph));

        if (FT_Load_Char(ft_face, c, FT_LOAD_RENDER) != 0) {
            continue;
        }

        FT_GlyphSlot slot = ft_face->glyph;
        glyph->left = slot->bitmap_left;
        glyph->top = slot->bitmap_top;
        glyph->advance = slot->advance.x >> 6;

        FT_Bitmap* bitmap = &slot->bitmap;
        if (bitmap->width == 0 || bitmap->rows == 0 || bitmap->pitch <= 0 ||
            bitmap->pixel_mode != FT_PIXEL_MODE_GRAY) {
            continue; // nothing to draw (a space, for example)
        }

        glyph->bitmap = malloc(bitmap->width * bitmap->rows);
        if (!glyph->bitmap) {
            continue;
        }

        glyph->width = bitmap->width;
        glyph->rows = bitmap->rows;
        for (unsigned int row = 0; row < bitmap->rows; row++) {
            memcpy(glyph->bitmap + row * bitmap->width, bitmap->buffer + row * bitmap->pitch, bitmap->width);
        }
    }

    // Put the main text size back the way it was
    if (previousSize) {
        FT_Set_Pixel_Sizes(ft_face, 0, previousSize);
    }

    // The box's texture
    memset(&overlayTexture, 0, sizeof(overlayTexture));
    overlayTexture.surface.dim = GX2_SURFACE_DIM_TEXTURE_2D;
    overlayTexture.surface.use = GX2_SURFACE_USE_TEXTURE;
    overlayTexture.surface.format = GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8;
    overlayTexture.surface.tileMode = GX2_TILE_MODE_LINEAR_ALIGNED;
    overlayTexture.surface.depth = 1;
    overlayTexture.surface.width = width;
    overlayTexture.surface.height = height;
    overlayTexture.surface.mipLevels = 1;
    overlayTexture.viewNumSlices = 1;
    overlayTexture.viewNumMips = 1;
    overlayTexture.compMap = GX2_COMP_MAP(GX2_SQ_SEL_R, GX2_SQ_SEL_G, GX2_SQ_SEL_B, GX2_SQ_SEL_A);

    if (!GX2RCreateSurface(&overlayTexture.surface, GX2R_RESOURCE_BIND_TEXTURE | GX2R_RESOURCE_USAGE_CPU_WRITE | GX2R_RESOURCE_USAGE_GPU_READ)) {
        Font_OverlayDeinit();
        return false;
    }
    GX2InitTextureRegs(&overlayTexture);
    GX2InitSampler(&overlaySampler, GX2_TEX_CLAMP_MODE_CLAMP, GX2_TEX_XY_FILTER_MODE_LINEAR);

    // Where the box goes on screen (-1..1 coordinates, y pointing up)
    overlayVertices = memalign(GX2_VERTEX_BUFFER_ALIGNMENT, OVERLAY_VERTICES_SIZE);
    if (!overlayVertices) {
        Font_OverlayDeinit();
        return false;
    }

    float x0 = -1.0f + 2.0f * x / screenWidth;
    float x1 = -1.0f + 2.0f * (x + width) / screenWidth;
    float y0 = 1.0f - 2.0f * y / screenHeight;            // top edge
    float y1 = 1.0f - 2.0f * (y + height) / screenHeight; // bottom edge
    const float vertices[16] = {
        // position   texture position
        x0, y1,       0.0f, 1.0f, // bottom left
        x1, y1,       1.0f, 1.0f, // bottom right
        x1, y0,       1.0f, 0.0f, // top right
        x0, y0,       0.0f, 0.0f, // top left
    };
    memcpy(overlayVertices, vertices, sizeof(vertices));
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_ATTRIBUTE_BUFFER, overlayVertices, OVERLAY_VERTICES_SIZE);

    overlayReady = true;
    Font_OverlaySetText("");
    return true;
}

void Font_OverlayDeinit(void)
{
    overlayReady = false;

    if (overlayTexture.surface.image) {
        GX2RDestroySurfaceEx(&overlayTexture.surface, GX2R_RESOURCE_BIND_NONE);
        overlayTexture.surface.image = NULL;
    }

    free(overlayVertices);
    overlayVertices = NULL;

    for (int i = 0; i <= OVERLAY_LAST_CHAR - OVERLAY_FIRST_CHAR; i++) {
        free(overlayGlyphs[i].bitmap);
        overlayGlyphs[i].bitmap = NULL;
    }
}

void Font_OverlaySetText(const char* text)
{
    if (!overlayReady) {
        return;
    }

    uint8_t* pixels = (uint8_t*) GX2RLockSurfaceEx(&overlayTexture.surface, 0, GX2R_RESOURCE_BIND_NONE);
    if (!pixels) {
        return;
    }

    const int pitch = overlayTexture.surface.pitch; // in pixels
    const int width = overlayTexture.surface.width;
    const int height = overlayTexture.surface.height;

    // Background
    for (int y = 0; y < height; y++) {
        uint8_t* row = pixels + y * pitch * 4;
        for (int x = 0; x < width; x++) {
            row[x * 4 + 0] = 0;
            row[x * 4 + 1] = 0;
            row[x * 4 + 2] = 0;
            row[x * 4 + 3] = OVERLAY_BACKGROUND_ALPHA;
        }
    }

    // White letters on top
    int penX = OVERLAY_PADDING;
    int baseline = OVERLAY_PADDING + overlayAscender;
    for (const char* p = text; *p; p++) {
        unsigned char c = (unsigned char) *p;
        if (c == '\n') {
            penX = OVERLAY_PADDING;
            baseline += overlayLineHeight;
            continue;
        }
        if (c < OVERLAY_FIRST_CHAR || c > OVERLAY_LAST_CHAR) {
            c = '?';
        }

        const OverlayGlyph* glyph = &overlayGlyphs[c - OVERLAY_FIRST_CHAR];
        if (glyph->bitmap) {
            const int left = penX + glyph->left;
            const int top = baseline - glyph->top;
            for (int gy = 0; gy < glyph->rows; gy++) {
                const int y = top + gy;
                if (y < 0 || y >= height) {
                    continue;
                }
                for (int gx = 0; gx < glyph->width; gx++) {
                    const int x = left + gx;
                    if (x < 0 || x >= width) {
                        continue;
                    }

                    const uint32_t a = glyph->bitmap[gy * glyph->width + gx];
                    if (a == 0) {
                        continue;
                    }

                    // white "over" whatever is already there
                    uint8_t* d = pixels + (y * pitch + x) * 4;
                    const uint32_t below = d[3] * (255 - a) / 255;
                    const uint32_t outAlpha = a + below;
                    d[0] = (uint8_t) ((255 * a + d[0] * below) / outAlpha);
                    d[1] = (uint8_t) ((255 * a + d[1] * below) / outAlpha);
                    d[2] = (uint8_t) ((255 * a + d[2] * below) / outAlpha);
                    d[3] = (uint8_t) outAlpha;
                }
            }
        }

        penX += glyph->advance;
    }

    GX2RUnlockSurfaceEx(&overlayTexture.surface, 0, GX2R_RESOURCE_BIND_NONE);
}

void Font_OverlayDraw(void)
{
    if (!overlayReady) {
        return;
    }

    GX2SetFetchShader(&fontShader.fetchShader);
    GX2SetVertexShader(fontShader.vertexShader);
    GX2SetPixelShader(fontShader.pixelShader);

    GX2SetPixelTexture(&overlayTexture, 0);
    GX2SetPixelSampler(&overlaySampler, 0);

    GX2SetAttribBuffer(0, OVERLAY_VERTICES_SIZE, 4 * sizeof(float), overlayVertices);
    GX2DrawEx(GX2_PRIMITIVE_MODE_QUADS, 4, 0, 1);
}
