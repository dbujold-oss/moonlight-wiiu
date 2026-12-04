#pragma once

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#define VERSION_STRING "v1.6-lowlatency"

enum {
  STATE_INVALID,
  STATE_DISCONNECTED,
  STATE_CONNECTING,
  STATE_CONNECTED,
  STATE_PAIRING,
  STATE_START_STREAM,
  STATE_STOP_STREAM,
  STATE_STREAMING,
};

#include <Limelight.h>
#include <stdint.h>
#include <stdbool.h>
#include "font.h"

#include <gx2/texture.h>
#include <coreinit/time.h>

extern int state;
extern int is_error;
extern char message_buffer[1024];

#define FRAME_BUFFER 12

void wiiu_stream_init(uint32_t width, uint32_t height);
void wiiu_stream_draw(void);
void wiiu_stream_fini(void);
void wiiu_setup_renderstate(void);

// Three decode buffers: one on screen, one ready to show, one being decoded.
// With only two, the decoder could write over a picture while it was being drawn.
#define NUM_BUFFERS 3
#define MAX_QUEUEMESSAGES 16

// Timing for one video frame, used by the stats overlay.
typedef struct {
  uint64_t receiveMs;          // first packet of the frame arrived (LiGetMillis clock)
  uint64_t enqueueMs;          // whole frame received, waiting for our decoder (LiGetMillis clock)
  uint64_t submitMs;           // our decoder picked it up (LiGetMillis clock)
  uint32_t decodeUs;           // time spent copying + decoding it
  uint32_t hostLatencyTenthMs; // how long the PC took to capture and encode it (0 = unknown)
  OSTime readyTime;            // decoded and ready to show (OSGetSystemTime clock)
} frame_info_t;

typedef struct {
  GX2Texture yTex;
  GX2Texture uvTex;
  frame_info_t info;
} yuv_texture_t;

// Frame queue between the decoder thread and the main (drawing) thread.
// get_newest_frame() hands back the most recent frame and throws away older
// ones, reporting how many were skipped. It copies the frame's timing into
// infoOut while the queue is locked.
yuv_texture_t* get_newest_frame(uint32_t* droppedOut, frame_info_t* infoOut);
void add_frame(yuv_texture_t* msg);
void reset_frame_queue(void); // call when a new stream starts

// stats overlay (stats.c)
extern int show_stats;
void stats_init(void);
void stats_fini(void);
void stats_reset(void);
void stats_frames_dropped(uint32_t count);
void stats_frame_shown(const frame_info_t* info, OSTime shownTime);
void stats_draw(void); // draws the overlay into the current render target (TV or DRC)
void stats_update(void); // refreshes the numbers about twice a second; call after a frame is shown

// audio (audio.c)
extern int audio_buffer_samples;
int wiiu_audio_buffered_ms(void);
uint32_t wiiu_audio_skips(void);

extern AUDIO_RENDERER_CALLBACKS audio_callbacks_wiiu;
extern DECODER_RENDERER_CALLBACKS decoder_callbacks_wiiu;

// input
void wiiu_input_init(void);
void wiiu_input_update(void); // this is only relevant while streaming
uint32_t wiiu_input_num_controllers(void);
uint32_t wiiu_input_buttons_triggered(void); // only really used for the menu
void start_input_thread(void);
void stop_input_thread(void);

// proc
void wiiu_proc_init(void);
void wiiu_proc_shutdown(void);
void wiiu_proc_register_home_callback(void);
int wiiu_proc_running(void);
void wiiu_proc_stop_running(void);
void wiiu_proc_set_home_enabled(int enabled);

// net
void wiiu_net_init(void);
void wiiu_net_shutdown(void);
