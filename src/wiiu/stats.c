// On-screen latency stats, shown on the GamePad (and TV) while streaming.
// Turn them on with "show_stats = true" in moonlight.conf.

#include "wiiu.h"

#include <stdio.h>
#include <string.h>

#include <coreinit/time.h>

int show_stats = 0;

// How often the numbers are refreshed
#define STATS_UPDATE_MS 500

// The box, in GamePad pixels (the GamePad screen is 854 x 480)
#define STATS_BOX_X 8
#define STATS_BOX_Y 8
#define STATS_BOX_WIDTH 360
#define STATS_BOX_HEIGHT 106
#define STATS_FONT_SIZE 18
#define STATS_SCREEN_WIDTH 854.0f
#define STATS_SCREEN_HEIGHT 480.0f

// Totals for the frames shown since the last refresh
typedef struct {
  uint32_t shown;       // frames put on screen
  uint32_t dropped;     // frames skipped because a newer one was already there
  uint32_t hostFrames;  // frames where the PC said how long it took
  uint64_t hostTenthMs; // PC capture + encode time, in tenths of a ms
  uint64_t receiveMs;   // first to last packet of each frame
  uint64_t queueMs;     // waiting for our decoder to pick the frame up
  uint64_t decodeUs;    // copying + decoding
  uint64_t waitUs;      // decoded until on screen
} stats_window_t;

static stats_window_t window;
static OSTime windowStart;
static bool ready;

void stats_init(void)
{
  ready = Font_OverlayInit(STATS_BOX_WIDTH, STATS_BOX_HEIGHT, STATS_FONT_SIZE,
                           STATS_BOX_X, STATS_BOX_Y, STATS_SCREEN_WIDTH, STATS_SCREEN_HEIGHT);
  stats_reset();
}

void stats_fini(void)
{
  Font_OverlayDeinit();
  ready = false;
}

void stats_reset(void)
{
  memset(&window, 0, sizeof(window));
  windowStart = OSGetSystemTime();

  if (ready) {
    Font_OverlaySetText("Stats: waiting for video...");
  }
}

void stats_frames_dropped(uint32_t count)
{
  window.dropped += count;
}

void stats_frame_shown(const frame_info_t* info, OSTime shownTime)
{
  window.shown++;

  if (info->hostLatencyTenthMs) {
    window.hostFrames++;
    window.hostTenthMs += info->hostLatencyTenthMs;
  }

  if (info->enqueueMs >= info->receiveMs) {
    window.receiveMs += info->enqueueMs - info->receiveMs;
  }

  if (info->submitMs >= info->enqueueMs) {
    window.queueMs += info->submitMs - info->enqueueMs;
  }

  window.decodeUs += info->decodeUs;

  if (shownTime > info->readyTime) {
    window.waitUs += OSTicksToMicroseconds(shownTime - info->readyTime);
  }
}

void stats_draw(void)
{
  if (ready) {
    Font_OverlayDraw();
  }
}

// Writes a value given in tenths as "12.3"
static void format_tenths(char* out, size_t size, uint32_t tenths)
{
  snprintf(out, size, "%lu.%lu", (unsigned long) (tenths / 10), (unsigned long) (tenths % 10));
}

void stats_update(void)
{
  if (!ready) {
    return;
  }

  OSTime now = OSGetSystemTime();
  uint64_t elapsedUs = OSTicksToMicroseconds(now - windowStart);
  if (elapsedUs < STATS_UPDATE_MS * 1000ull) {
    return;
  }

  char text[256];
  char host[16], net[16], decode[16], wait[16], total[16];

  // Frames per second, rounded
  uint32_t fps = (uint32_t) ((window.shown * 1000000ull + elapsedUs / 2) / elapsedUs);
  uint32_t droppedPerSecond = (uint32_t) ((window.dropped * 1000000ull + elapsedUs / 2) / elapsedUs);

  // Audio
  char audio[32];
  int audioMs = wiiu_audio_buffered_ms();
  if (audioMs >= 0) {
    snprintf(audio, sizeof(audio), "%d ms", audioMs);
  } else {
    snprintf(audio, sizeof(audio), "--");
  }

  if (window.shown == 0) {
    snprintf(text, sizeof(text),
             "No video in the last %lu ms\n"
             "Audio %s | %lu skips",
             (unsigned long) (elapsedUs / 1000), audio, (unsigned long) wiiu_audio_skips());
  }
  else {
    // Averages, in tenths of a ms
    uint32_t hostTenths = window.hostFrames ? (uint32_t) (window.hostTenthMs / window.hostFrames) : 0;
    uint32_t receiveTenths = (uint32_t) (window.receiveMs * 10 / window.shown);
    uint32_t queueTenths = (uint32_t) (window.queueMs * 10 / window.shown);
    uint32_t decodeTenths = (uint32_t) (window.decodeUs / 100 / window.shown);
    uint32_t waitTenths = (uint32_t) (window.waitUs / 100 / window.shown);

    // Network: half the round trip (an estimate of the one-way trip), plus
    // the time between the first and last packet of a frame, plus queueing
    uint32_t rtt = 0, rttVariance = 0;
    bool haveRtt = LiGetEstimatedRttInfo(&rtt, &rttVariance);
    uint32_t netTenths = (haveRtt ? rtt * 5 : 0) + receiveTenths + queueTenths;

    uint32_t totalTenths = hostTenths + netTenths + decodeTenths + waitTenths;

    if (window.hostFrames) {
      format_tenths(host, sizeof(host), hostTenths);
    } else {
      snprintf(host, sizeof(host), "--");
    }
    format_tenths(net, sizeof(net), netTenths);
    format_tenths(decode, sizeof(decode), decodeTenths);
    format_tenths(wait, sizeof(wait), waitTenths);
    format_tenths(total, sizeof(total), totalTenths);

    snprintf(text, sizeof(text),
             "%lu fps | %lu dropped/s\n"
             "PC %s | Net %s%s | Decode %s\n"
             "Screen wait %s | Total ~%s ms\n"
             "Audio %s | %lu skips",
             (unsigned long) fps, (unsigned long) droppedPerSecond,
             host, haveRtt ? "~" : "", net, decode,
             wait, total,
             audio, (unsigned long) wiiu_audio_skips());
  }

  Font_OverlaySetText(text);

  memset(&window, 0, sizeof(window));
  windowStart = now;
}
