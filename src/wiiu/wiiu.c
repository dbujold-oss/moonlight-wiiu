#include "wiiu.h"

#include <stdlib.h>
#include <stdio.h>
#include <malloc.h>
#include <stdarg.h>

#include <whb/proc.h>
#include <whb/gfx.h>
#include <coreinit/fastmutex.h>
#include <coreinit/event.h>
#include <coreinit/time.h>
#include <gx2/mem.h>
#include <gx2/draw.h>
#include <gx2/event.h>
#include <gx2/registers.h>

#include "shaders/display.h"

#define ATTRIB_SIZE (8 * 2 * sizeof(float))
#define ATTRIB_STRIDE (4 * sizeof(float))

// How long the main loop sleeps waiting for a new frame before it goes back
// to check other things (HOME button, power button, the stream ending).
#define FRAME_WAIT_TIMEOUT OSMillisecondsToTicks(50)

static GX2Sampler screenSamp;
static WHBGfxShaderGroup shaderGroup;

static float* tvAttribs;
static float* drcAttribs;

static float tvScreenSize[2];
static float drcScreenSize[2];

static OSFastMutex queueMutex;
static OSEvent frameEvent; // signalled by the decoder each time it queues a frame
static yuv_texture_t* queueMessages[MAX_QUEUEMESSAGES];
static uint32_t queueWriteIndex;
static uint32_t queueReadIndex;

void wiiu_stream_init(uint32_t width, uint32_t height)
{
  OSFastMutex_Init(&queueMutex, "");
  OSInitEvent(&frameEvent, FALSE, OS_EVENT_MODE_AUTO);
  queueReadIndex = queueWriteIndex = 0;

  if (!WHBGfxLoadGFDShaderGroup(&shaderGroup, 0, display_gsh)) {
    printf("Cannot load shader\n");
  }

  WHBGfxInitShaderAttribute(&shaderGroup, "in_pos", 0, 0, GX2_ATTRIB_FORMAT_FLOAT_32_32);
  WHBGfxInitShaderAttribute(&shaderGroup, "in_texCoord", 0, 8, GX2_ATTRIB_FORMAT_FLOAT_32_32);

  if (!WHBGfxInitFetchShader(&shaderGroup)) {
    printf("cannot init shader\n");
  }

  GX2InitSampler(&screenSamp, GX2_TEX_CLAMP_MODE_WRAP, GX2_TEX_XY_FILTER_MODE_POINT);

  GX2ColorBuffer* cb = WHBGfxGetTVColourBuffer();
  tvScreenSize[0] = 1.0f / (float) cb->surface.width;
  tvScreenSize[1] = 1.0f / (float) cb->surface.height;

  tvAttribs = memalign(GX2_VERTEX_BUFFER_ALIGNMENT, ATTRIB_SIZE);
  int i = 0;

  tvAttribs[i++] = 0.0f;                      tvAttribs[i++] = 0.0f;
  tvAttribs[i++] = 0.0f;                      tvAttribs[i++] = 0.0f;

  tvAttribs[i++] = (float) cb->surface.width; tvAttribs[i++] = 0.0f;
  tvAttribs[i++] = 1.0f;                      tvAttribs[i++] = 0.0f;

  tvAttribs[i++] = (float) cb->surface.width; tvAttribs[i++] = (float) cb->surface.height;
  tvAttribs[i++] = 1.0f;                      tvAttribs[i++] = 1.0f;

  tvAttribs[i++] = 0.0f;                      tvAttribs[i++] = (float) cb->surface.height;
  tvAttribs[i++] = 0.0f;                      tvAttribs[i++] = 1.0f;
  GX2Invalidate(GX2_INVALIDATE_MODE_CPU_ATTRIBUTE_BUFFER, tvAttribs, ATTRIB_SIZE);

  cb = WHBGfxGetDRCColourBuffer();
  drcScreenSize[0] = 1.0f / (float) cb->surface.width;
  drcScreenSize[1] = 1.0f / (float) cb->surface.height;

  drcAttribs = memalign(GX2_VERTEX_BUFFER_ALIGNMENT, ATTRIB_SIZE);
  i = 0;

  drcAttribs[i++] = 0.0f;                      drcAttribs[i++] = 0.0f;
  drcAttribs[i++] = 0.0f;                      drcAttribs[i++] = 0.0f;

  drcAttribs[i++] = (float) cb->surface.width; drcAttribs[i++] = 0.0f;
  drcAttribs[i++] = 1.0f;                      drcAttribs[i++] = 0.0f;

  drcAttribs[i++] = (float) cb->surface.width; drcAttribs[i++] = (float) cb->surface.height;
  drcAttribs[i++] = 1.0f;                      drcAttribs[i++] = 1.0f;

  drcAttribs[i++] = 0.0f;                      drcAttribs[i++] = (float) cb->surface.height;
  drcAttribs[i++] = 0.0f;                      drcAttribs[i++] = 1.0f;
  GX2Invalidate(GX2_INVALIDATE_MODE_CPU_ATTRIBUTE_BUFFER, drcAttribs, ATTRIB_SIZE);

  if (stats_enabled()) {
    stats_init();
  }
}

// Draws one video frame into the current render target (TV or GamePad).
static void draw_frame(yuv_texture_t* tex, float* screenSize, float* attribs)
{
  WHBGfxClearColor(0.0f, 0.0f, 0.0f, 1.0f);

  GX2SetPixelTexture(&tex->yTex, 0);
  GX2SetPixelTexture(&tex->uvTex, 1);
  GX2SetPixelSampler(&screenSamp, 0);
  GX2SetPixelSampler(&screenSamp, 1);

  GX2SetFetchShader(&shaderGroup.fetchShader);
  GX2SetVertexShader(shaderGroup.vertexShader);
  GX2SetPixelShader(shaderGroup.pixelShader);

  GX2SetVertexUniformReg(0, 2, screenSize);
  GX2SetAttribBuffer(0, ATTRIB_SIZE, ATTRIB_STRIDE, attribs);
  GX2DrawEx(GX2_PRIMITIVE_MODE_QUADS, 4, 0, 1);

  if (show_stats) {
    stats_draw();
  }
}

// Blocks until everything we've handed to the display is actually on screen.
// A swap becomes visible ("flips") at the next screen refresh.
static void wait_for_flip(void)
{
  uint32_t swapCount, flipCount;
  OSTime lastFlip, lastVsync;

  // Same safety limit as WHBGfxBeginRender, in case the GPU stops responding
  for (int i = 0; i < 10; i++) {
    GX2GetSwapStatus(&swapCount, &flipCount, &lastFlip, &lastVsync);
    if (flipCount >= swapCount) {
      break;
    }

    GX2WaitForVsync();
  }
}

void wiiu_stream_draw(void)
{
  frame_info_t info;
  uint32_t dropped = 0;

  // Sleep until the decoder hands us a frame, instead of spinning. The timeout
  // lets the main loop still notice HOME, the power button and the stream ending.
  yuv_texture_t* tex = get_newest_frame(&dropped, &info);
  if (!tex) {
    OSWaitEventWithTimeout(&frameEvent, FRAME_WAIT_TIMEOUT);
    tex = get_newest_frame(&dropped, &info);
    if (!tex) {
      // Still nothing: keep the log going, so a freeze shows up in it
      if (stats_enabled()) {
        stats_idle();
      }
      return;
    }
  }

  // Anything older than this frame was never shown, because a newer one replaced it
  if (stats_enabled()) {
    stats_frames_dropped(dropped);
  }

  WHBGfxBeginRender();

  WHBGfxBeginRenderTV();
  draw_frame(tex, tvScreenSize, tvAttribs);
  WHBGfxFinishRenderTV();

  WHBGfxBeginRenderDRC();
  draw_frame(tex, drcScreenSize, drcAttribs);
  WHBGfxFinishRenderDRC();

  WHBGfxFinishRender();

  // Wait now, right after this frame, until it's on screen. Waiting here instead
  // of at the start of the next frame means the next frame gets picked after the
  // refresh, so it's always the newest one available.
  wait_for_flip();

  if (stats_enabled()) {
    stats_frame_shown(&info, OSGetSystemTime());
    stats_update();
  }
}

void wiiu_stream_fini(void)
{
  free(tvAttribs);
  free(drcAttribs);

  WHBGfxFreeShaderGroup(&shaderGroup);

  if (stats_enabled()) {
    stats_fini();
  }
}

yuv_texture_t* get_newest_frame(uint32_t* droppedOut, frame_info_t* infoOut)
{
  OSFastMutex_Lock(&queueMutex);

  uint32_t elements_in = queueWriteIndex - queueReadIndex;
  if (elements_in == 0) {
    OSFastMutex_Unlock(&queueMutex);
    *droppedOut = 0;
    return NULL; // framequeue is empty
  }

  // Take the newest frame and skip everything older: showing an older frame
  // would only add delay.
  yuv_texture_t* message = queueMessages[(queueWriteIndex - 1) & (MAX_QUEUEMESSAGES - 1)];
  queueReadIndex = queueWriteIndex;
  *infoOut = message->info;

  OSFastMutex_Unlock(&queueMutex);

  *droppedOut = elements_in - 1;
  return message;
}

void add_frame(yuv_texture_t* msg)
{
  OSFastMutex_Lock(&queueMutex);

  uint32_t elements_in = queueWriteIndex - queueReadIndex;
  if (elements_in == MAX_QUEUEMESSAGES) {
    // framequeue is full: forget the oldest frame so the newest one still gets in
    queueReadIndex++;
  }

  uint32_t i = (queueWriteIndex)++ & (MAX_QUEUEMESSAGES - 1);
  queueMessages[i] = msg;

  OSFastMutex_Unlock(&queueMutex);

  // wake up the main loop
  OSSignalEvent(&frameEvent);
}

void reset_frame_queue(void)
{
  OSFastMutex_Lock(&queueMutex);
  queueReadIndex = queueWriteIndex = 0;
  OSFastMutex_Unlock(&queueMutex);

  OSResetEvent(&frameEvent);

  if (stats_enabled()) {
    stats_reset();
  }
}

void wiiu_setup_renderstate(void)
{
  WHBGfxBeginRenderTV();
  GX2SetColorControl(GX2_LOGIC_OP_COPY, 0xFF, FALSE, TRUE);
  GX2SetBlendControl(GX2_RENDER_TARGET_0,
    GX2_BLEND_MODE_SRC_ALPHA, GX2_BLEND_MODE_INV_SRC_ALPHA,
    GX2_BLEND_COMBINE_MODE_ADD,
    TRUE,
    GX2_BLEND_MODE_ONE, GX2_BLEND_MODE_INV_SRC_ALPHA,
    GX2_BLEND_COMBINE_MODE_ADD
  );
  GX2SetDepthOnlyControl(FALSE, FALSE, GX2_COMPARE_FUNC_ALWAYS);
  WHBGfxBeginRenderDRC();
  GX2SetColorControl(GX2_LOGIC_OP_COPY, 0xFF, FALSE, TRUE);
  GX2SetBlendControl(GX2_RENDER_TARGET_0,
    GX2_BLEND_MODE_SRC_ALPHA, GX2_BLEND_MODE_INV_SRC_ALPHA,
    GX2_BLEND_COMBINE_MODE_ADD,
    TRUE,
    GX2_BLEND_MODE_ONE, GX2_BLEND_MODE_INV_SRC_ALPHA,
    GX2_BLEND_COMBINE_MODE_ADD
  );
  GX2SetDepthOnlyControl(FALSE, FALSE, GX2_COMPARE_FUNC_ALWAYS);
}
