#pragma once

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stdint.h>
#include <stdio.h>
#include <stdbool.h>

#define GX2_CLEAR_COLOR 0.2f, 0.13f, 0.38f, 1.0f

#define FONT_BUFFER_WIDTH 1920
#define FONT_BUFFER_HEIGHT 1080

void Font_Init(void);

void Font_Deinit(void);

void Font_Draw(void);

void Font_Draw_TVDRC(void);

void Font_Clear(void);

void Font_Printw(uint32_t x, uint32_t y, const wchar_t* string);

void Font_Print(uint32_t x, uint32_t y, const char* string);

void Font_Printf(uint32_t x, uint32_t y, const char* msg, ...);

void Font_SetColor(uint8_t r, uint8_t g, uint8_t b, uint8_t a);

void Font_SetSize(uint32_t size);

// A small text box drawn on top of the stream (used by the stats overlay).
// It has its own small texture, and its letters are prepared once up front,
// so changing the text is quick. The box is width x height pixels, placed at
// (x, y) on a screen of screenWidth x screenHeight; other screens scale it.
bool Font_OverlayInit(uint32_t width, uint32_t height, uint32_t fontSize,
                      float x, float y, float screenWidth, float screenHeight);
void Font_OverlayDeinit(void);
void Font_OverlaySetText(const char* text);
void Font_OverlayDraw(void); // draws into the current render target (TV or GamePad)
