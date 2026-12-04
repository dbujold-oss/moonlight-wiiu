// Latency stats for Moonlight Wii U.
//  - "show_stats = true" in moonlight.conf: a box with the numbers in the
//    top-left corner while streaming.
//  - "stats_log = true": the same numbers, and a few more, saved once a second
//    to a file on the SD card, in wiiu/apps/moonlight/stats/ (one file per
//    stream, named after the date and time it started).
// Either can be on without the other.

#include "wiiu.h"

#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include <unistd.h>
#include <sys/stat.h>

#include <coreinit/time.h>
#include <coreinit/thread.h>
#include <coreinit/event.h>
#include <coreinit/fastmutex.h>

int show_stats = 0;
int stats_log = 0;

// How often the box is refreshed, and how often the log gets a line
#define STATS_UPDATE_MS 500
#define STATS_LOG_MS 1000

// The box, in GamePad pixels (the GamePad screen is 854 x 480)
#define STATS_BOX_X 8
#define STATS_BOX_Y 8
#define STATS_BOX_WIDTH 360
#define STATS_BOX_HEIGHT 106
#define STATS_FONT_SIZE 18
#define STATS_SCREEN_WIDTH 854.0f
#define STATS_SCREEN_HEIGHT 480.0f

// Where the log files go
#ifndef STATS_LOG_DIR
#define STATS_LOG_DIR "/vol/external01/wiiu/apps/moonlight/stats"
#endif

// The log's columns. Times are in ms; counts are for that line's second.
#define LOG_COLUMNS \
  "clock,seconds,fps,frames_in,skipped,lost,keyframes,decode_errors,video_kbps," \
  "ping_ms,ping_jitter_ms,pc_ms,receive_ms,receive_max_ms,queue_ms," \
  "decode_ms,decode_max_ms,screen_wait_ms,pickup_ms,draw_ms,draw_max_ms,vsync_ms," \
  "total_ms,total_max_ms,longest_gap_ms," \
  "audio_ms,audio_runouts,audio_trims,audio_cushion_ms"

// Totals for the frames shown since the last refresh (or the last log line)
typedef struct {
  uint32_t shown;        // frames put on screen
  uint32_t dropped;      // frames skipped because a newer one was already there
  uint32_t hostFrames;   // frames where the PC said how long it took
  uint64_t hostTenthMs;  // PC capture + encode time, in tenths of a ms
  uint64_t receiveMs;    // first to last packet of each frame
  uint64_t queueMs;      // waiting for our decoder to pick the frame up
  uint64_t decodeUs;     // copying + decoding
  uint64_t waitUs;       // decoded until on screen, made up of:
  uint64_t pickupUs;     //   decoded until the drawing loop took it
  uint64_t drawUs;       //   drawing it (until the GPU finished)
  uint64_t vsyncUs;      //   waiting for the screen refresh that shows it
  // The worst single frame (only the log uses these)
  uint32_t receiveMaxMs;
  uint32_t decodeMaxUs;
  uint32_t drawMaxUs;
  uint32_t frameMaxUs;   // PC + receive + queue + decode + screen wait, for one frame
  uint32_t gapMaxUs;     // longest time between two frames reaching the screen
} stats_window_t;

static stats_window_t boxWindow, logWindow;
static OSTime boxStart, logStart, streamStart;
static OSTime lastShownTime; // 0 until the first frame of a stream is shown
static bool boxReady;

// Counted by the decoder thread, read by the main thread. Only the decoder
// thread changes them, and only by adding, so the main thread just compares
// them with what it read for the previous log line.
static volatile uint32_t videoFrames, videoBytes, videoLost, videoKeyframes, videoErrors;
static int lastFrameNumber = -1; // decoder thread only (reset before it starts)

// What the counters said at the previous log line
static uint32_t prevFrames, prevBytes, prevLost, prevKeyframes, prevErrors;
static uint32_t prevRunouts, prevTrims;

// The log. The main loop never touches the SD card: it puts finished lines in
// a queue, and a low-priority thread writes them to the file.
#define LOG_SLOTS 64 // must be a power of two
#define LOG_LINE_MAX 320
#define LOG_STACK_SIZE (128 * 1024)
#define LOG_THREAD_PRIORITY 24 // 0 is the most urgent, 31 the least
#define LOG_SYNC_EVERY 10 // lines; makes sure the file survives a power-off

static char logLines[LOG_SLOTS][LOG_LINE_MAX];
static uint32_t logWriteIndex, logReadIndex; // protected by logMutex
static uint32_t logLinesLost;                // protected by logMutex
static int logAccepting, logStopping;        // protected by logMutex
static OSFastMutex logMutex;
static OSEvent logEvent; // signalled when there's something to write
static OSThread logThread;
static bool logReady;   // logMutex and logEvent are set up
static bool logRunning; // main thread: the writer thread is running
static volatile int logStatus; // 1 = file open, -1 = couldn't create it, 0 = not yet known
static char logPath[160];

void stats_reset(void)
{
  memset(&boxWindow, 0, sizeof(boxWindow));
  boxStart = OSGetSystemTime();
  lastShownTime = 0;
  lastFrameNumber = -1;

  if (boxReady) {
    Font_OverlaySetText("Stats: waiting for video...");
  }
}

void stats_init(void)
{
  if (show_stats) {
    boxReady = Font_OverlayInit(STATS_BOX_WIDTH, STATS_BOX_HEIGHT, STATS_FONT_SIZE,
                                STATS_BOX_X, STATS_BOX_Y, STATS_SCREEN_WIDTH, STATS_SCREEN_HEIGHT);
  }

  if (stats_log && !logReady) {
    OSFastMutex_Init(&logMutex, "StatsLog");
    OSInitEvent(&logEvent, FALSE, OS_EVENT_MODE_AUTO);
    logReady = true;
  }

  stats_reset();
}

void stats_fini(void)
{
  stats_log_stop();

  if (show_stats) {
    Font_OverlayDeinit();
    boxReady = false;
  }
}

// ---- Counting ---------------------------------------------------------------

void stats_video_frame(int frameNumber, int frameType, int bytes)
{
  // Frame numbers count up by one. A jump means frames never arrived in one
  // piece (lost on Wi-Fi) or were thrown away before reaching our decoder.
  if (lastFrameNumber >= 0 && frameNumber > lastFrameNumber + 1) {
    videoLost += (uint32_t) (frameNumber - lastFrameNumber - 1);
  }
  lastFrameNumber = frameNumber;

  videoFrames++;
  if (bytes > 0) {
    videoBytes += (uint32_t) bytes;
  }
  if (frameType == FRAME_TYPE_IDR) {
    videoKeyframes++;
  }
}

void stats_video_error(void)
{
  videoErrors++;
}

// The time from a to b in microseconds (0 if b isn't after a)
static uint32_t us_between(OSTime a, OSTime b)
{
  return b > a ? (uint32_t) OSTicksToMicroseconds(b - a) : 0;
}

static void window_add_frame(stats_window_t* w, const frame_info_t* info,
                             uint32_t receiveMs, uint32_t queueMs, uint32_t waitUs,
                             uint32_t pickupUs, uint32_t drawUs, uint32_t vsyncUs,
                             uint32_t frameUs, uint32_t gapUs)
{
  w->shown++;

  if (info->hostLatencyTenthMs) {
    w->hostFrames++;
    w->hostTenthMs += info->hostLatencyTenthMs;
  }

  w->receiveMs += receiveMs;
  w->queueMs += queueMs;
  w->decodeUs += info->decodeUs;
  w->waitUs += waitUs;
  w->pickupUs += pickupUs;
  w->drawUs += drawUs;
  w->vsyncUs += vsyncUs;

  if (receiveMs > w->receiveMaxMs) w->receiveMaxMs = receiveMs;
  if (info->decodeUs > w->decodeMaxUs) w->decodeMaxUs = info->decodeUs;
  if (drawUs > w->drawMaxUs) w->drawMaxUs = drawUs;
  if (frameUs > w->frameMaxUs) w->frameMaxUs = frameUs;
  if (gapUs > w->gapMaxUs) w->gapMaxUs = gapUs;
}

void stats_frames_dropped(uint32_t count)
{
  boxWindow.dropped += count;
  logWindow.dropped += count;
}

void stats_frame_shown(const frame_info_t* info, OSTime pickedTime, OSTime drawnTime, OSTime shownTime)
{
  uint32_t receiveMs = info->enqueueMs >= info->receiveMs ? (uint32_t) (info->enqueueMs - info->receiveMs) : 0;
  uint32_t queueMs = info->submitMs >= info->enqueueMs ? (uint32_t) (info->submitMs - info->enqueueMs) : 0;
  uint32_t waitUs = us_between(info->readyTime, shownTime);
  uint32_t pickupUs = us_between(info->readyTime, pickedTime);
  uint32_t drawUs = us_between(pickedTime, drawnTime);
  uint32_t vsyncUs = us_between(drawnTime, shownTime);

  // This frame's time from the PC starting on it to it being on screen, apart
  // from the network trip (added when the numbers are written out)
  uint32_t frameUs = info->hostLatencyTenthMs * 100u + (receiveMs + queueMs) * 1000u + info->decodeUs + waitUs;

  uint32_t gapUs = 0;
  if (lastShownTime != 0 && shownTime > lastShownTime) {
    gapUs = (uint32_t) OSTicksToMicroseconds(shownTime - lastShownTime);
  }
  lastShownTime = shownTime;

  window_add_frame(&boxWindow, info, receiveMs, queueMs, waitUs, pickupUs, drawUs, vsyncUs, frameUs, gapUs);
  window_add_frame(&logWindow, info, receiveMs, queueMs, waitUs, pickupUs, drawUs, vsyncUs, frameUs, gapUs);
}

// ---- The log file -------------------------------------------------------------

// Adds text to the end of a line, never past its end
typedef struct {
  char* text;
  size_t size;
  size_t length;
} line_t;

static void line_add(line_t* line, const char* format, ...)
{
  if (line->length + 1 >= line->size) {
    return;
  }

  va_list args;
  va_start(args, format);
  int written = vsnprintf(line->text + line->length, line->size - line->length, format, args);
  va_end(args);

  if (written > 0) {
    line->length += (size_t) written;
    if (line->length >= line->size) {
      line->length = line->size - 1;
    }
  }
}

// ",12.3" from a value in tenths
static void line_add_tenths(line_t* line, uint32_t tenths)
{
  line_add(line, ",%lu.%lu", (unsigned long) (tenths / 10), (unsigned long) (tenths % 10));
}

static void line_add_count(line_t* line, uint32_t count)
{
  line_add(line, ",%lu", (unsigned long) count);
}

static void line_add_blank(line_t* line)
{
  line_add(line, ",");
}

// Puts a finished line in the queue for the writer thread. Safe from any thread.
static void log_push(const char* text)
{
  if (!logReady) {
    return;
  }

  OSFastMutex_Lock(&logMutex);
  if (logAccepting) {
    if (logWriteIndex - logReadIndex < LOG_SLOTS) {
      snprintf(logLines[logWriteIndex & (LOG_SLOTS - 1)], LOG_LINE_MAX, "%s", text);
      logWriteIndex++;
    }
    else {
      logLinesLost++;
    }
  }
  OSFastMutex_Unlock(&logMutex);

  OSSignalEvent(&logEvent);
}

// Takes the oldest line out of the queue (writer thread)
static bool log_pop(char* out)
{
  bool got = false;

  OSFastMutex_Lock(&logMutex);
  if (logReadIndex != logWriteIndex) {
    memcpy(out, logLines[logReadIndex & (LOG_SLOTS - 1)], LOG_LINE_MAX);
    logReadIndex++;
    got = true;
  }
  OSFastMutex_Unlock(&logMutex);

  return got;
}

// The writer thread is done once it's been told to stop and everything is written
static bool log_finished(uint32_t* lostOut)
{
  OSFastMutex_Lock(&logMutex);
  bool finished = logStopping && logReadIndex == logWriteIndex;
  *lostOut = logLinesLost;
  OSFastMutex_Unlock(&logMutex);

  return finished;
}

static int log_thread_proc(int argc, const char** argv)
{
  mkdir(STATS_LOG_DIR, 0777); // fails harmlessly if the folder is already there
  FILE* file = fopen(logPath, "w");
  logStatus = file ? 1 : -1;

  char line[LOG_LINE_MAX];
  uint32_t lostReported = 0;
  int linesSinceSync = 0;

  while (true) {
    // Wake up when there's a line, or now and then to check for the stop
    OSWaitEventWithTimeout(&logEvent, OSMillisecondsToTicks(500));

    int written = 0;
    while (log_pop(line)) {
      if (file) {
        fputs(line, file);
      }
      written++;
    }

    uint32_t lost;
    bool finished = log_finished(&lost);

    if (file && lost != lostReported) {
      fprintf(file, "# %lu lines were lost: the SD card was too slow\n", (unsigned long) (lost - lostReported));
      lostReported = lost;
      written++;
    }

    if (file && written) {
      fflush(file);
      linesSinceSync += written;
      if (linesSinceSync >= LOG_SYNC_EVERY) {
        fsync(fileno(file));
        linesSinceSync = 0;
      }
    }

    if (finished) {
      break;
    }
  }

  if (file) {
    fclose(file);
  }

  return 0;
}

static void log_thread_deallocator(OSThread* thread, void* stack)
{
  free(stack);
}

static bool log_thread_start(void)
{
  uint8_t* stack = (uint8_t*) memalign(16, LOG_STACK_SIZE);
  if (!stack) {
    return false;
  }

  if (!OSCreateThread(&logThread, log_thread_proc, 0, NULL,
                      stack + LOG_STACK_SIZE, LOG_STACK_SIZE,
                      LOG_THREAD_PRIORITY, OS_THREAD_ATTRIB_AFFINITY_ANY)) {
    free(stack);
    return false;
  }

  OSSetThreadName(&logThread, "StatsLog");
  OSSetThreadDeallocator(&logThread, log_thread_deallocator);
  OSResumeThread(&logThread);
  return true;
}

static void clock_text(char* out, size_t size, OSCalendarTime* timeOut)
{
  OSCalendarTime t;
  OSTicksToCalendarTime(OSGetTime(), &t);
  snprintf(out, size, "%02d:%02d:%02d", (int) t.tm_hour, (int) t.tm_min, (int) t.tm_sec);

  if (timeOut) {
    *timeOut = t;
  }
}

// Remembers where the counters are, so the next line only counts what's new
static void log_take_baseline(OSTime now)
{
  memset(&logWindow, 0, sizeof(logWindow));
  logStart = now;

  prevFrames = videoFrames;
  prevBytes = videoBytes;
  prevLost = videoLost;
  prevKeyframes = videoKeyframes;
  prevErrors = videoErrors;
  prevRunouts = wiiu_audio_runouts();
  prevTrims = wiiu_audio_trims();
}

// Writes one line covering the time since the previous one
static void log_row(OSTime now)
{
  const stats_window_t* w = &logWindow;

  uint64_t elapsedUs = OSTicksToMicroseconds(now - logStart);
  if (elapsedUs == 0) {
    elapsedUs = 1;
  }

  // Counter changes since the last line (wrapping around is fine)
  uint32_t frames = videoFrames - prevFrames;
  uint32_t bytes = videoBytes - prevBytes;
  uint32_t lost = videoLost - prevLost;
  uint32_t keyframes = videoKeyframes - prevKeyframes;
  uint32_t errors = videoErrors - prevErrors;
  uint32_t runouts = wiiu_audio_runouts() - prevRunouts;
  uint32_t trims = wiiu_audio_trims() - prevTrims;

  uint32_t rtt = 0, rttVariance = 0;
  bool haveRtt = LiGetEstimatedRttInfo(&rtt, &rttVariance);

  char text[LOG_LINE_MAX];
  line_t line = { text, sizeof(text), 0 };
  text[0] = '\0';

  char clock[16];
  clock_text(clock, sizeof(clock), NULL);
  line_add(&line, "%s", clock);

  line_add_tenths(&line, (uint32_t) (OSTicksToMilliseconds(now - streamStart) / 100));
  line_add_tenths(&line, (uint32_t) ((w->shown * 10000000ull + elapsedUs / 2) / elapsedUs)); // fps
  line_add_count(&line, frames);
  line_add_count(&line, w->dropped);
  line_add_count(&line, lost);
  line_add_count(&line, keyframes);
  line_add_count(&line, errors);
  line_add_count(&line, (uint32_t) ((uint64_t) bytes * 8000ull / elapsedUs)); // kbps

  if (haveRtt) {
    line_add_count(&line, rtt);
    line_add_count(&line, rttVariance);
  }
  else {
    line_add_blank(&line);
    line_add_blank(&line);
  }

  if (w->shown) {
    // Averages, in tenths of a ms, the same way the box works them out
    uint32_t hostTenths = w->hostFrames ? (uint32_t) (w->hostTenthMs / w->hostFrames) : 0;
    uint32_t receiveTenths = (uint32_t) (w->receiveMs * 10 / w->shown);
    uint32_t queueTenths = (uint32_t) (w->queueMs * 10 / w->shown);
    uint32_t decodeTenths = (uint32_t) (w->decodeUs / 100 / w->shown);
    uint32_t waitTenths = (uint32_t) (w->waitUs / 100 / w->shown);
    uint32_t halfRttTenths = haveRtt ? rtt * 5 : 0;
    uint32_t totalTenths = hostTenths + halfRttTenths + receiveTenths + queueTenths + decodeTenths + waitTenths;

    if (w->hostFrames) {
      line_add_tenths(&line, hostTenths);
    }
    else {
      line_add_blank(&line);
    }
    line_add_tenths(&line, receiveTenths);
    line_add_count(&line, w->receiveMaxMs);
    line_add_tenths(&line, queueTenths);
    line_add_tenths(&line, decodeTenths);
    line_add_tenths(&line, w->decodeMaxUs / 100);
    line_add_tenths(&line, waitTenths);
    line_add_tenths(&line, (uint32_t) (w->pickupUs / 100 / w->shown));
    line_add_tenths(&line, (uint32_t) (w->drawUs / 100 / w->shown));
    line_add_tenths(&line, w->drawMaxUs / 100);
    line_add_tenths(&line, (uint32_t) (w->vsyncUs / 100 / w->shown));
    line_add_tenths(&line, totalTenths);
    line_add_tenths(&line, w->frameMaxUs / 100 + halfRttTenths);
  }
  else {
    for (int i = 0; i < 13; i++) {
      line_add_blank(&line);
    }
  }

  // Longest time the picture stood still: between two frames this second, or
  // since the last frame if it's still waiting for the next one
  uint32_t gapUs = w->gapMaxUs;
  if (lastShownTime != 0 && now > lastShownTime) {
    uint64_t waitingUs = OSTicksToMicroseconds(now - lastShownTime);
    if (waitingUs > gapUs) {
      gapUs = waitingUs > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t) waitingUs;
    }
  }
  if (gapUs) {
    line_add_tenths(&line, gapUs / 100);
  }
  else {
    line_add_blank(&line);
  }

  int audioMs = wiiu_audio_buffered_ms();
  if (audioMs >= 0) {
    line_add_count(&line, (uint32_t) audioMs);
  }
  else {
    line_add_blank(&line);
  }
  line_add_count(&line, runouts);
  line_add_count(&line, trims);
  int cushionMs = wiiu_audio_cushion_ms();
  if (cushionMs >= 0) {
    line_add_count(&line, (uint32_t) cushionMs);
  }
  else {
    line_add_blank(&line);
  }

  line_add(&line, "\n");
  log_push(text);

  log_take_baseline(now);
}

void stats_log_start(const char* settings)
{
  if (!stats_log || !logReady || logRunning) {
    return;
  }

  char clock[16];
  OSCalendarTime t;
  clock_text(clock, sizeof(clock), &t);

  snprintf(logPath, sizeof(logPath), STATS_LOG_DIR "/%04d-%02d-%02d_%02d-%02d-%02d.csv",
           (int) t.tm_year, (int) t.tm_mon + 1, (int) t.tm_mday,
           (int) t.tm_hour, (int) t.tm_min, (int) t.tm_sec);

  OSFastMutex_Lock(&logMutex);
  logReadIndex = logWriteIndex = 0;
  logLinesLost = 0;
  logStopping = 0;
  logAccepting = 1;
  OSFastMutex_Unlock(&logMutex);
  OSResetEvent(&logEvent);
  logStatus = 0;

  char text[LOG_LINE_MAX];
  snprintf(text, sizeof(text), "# Moonlight Wii U %s stats log, started %04d-%02d-%02d %s\n",
           VERSION_STRING, (int) t.tm_year, (int) t.tm_mon + 1, (int) t.tm_mday, clock);
  log_push(text);
  snprintf(text, sizeof(text), "# Settings: %s, audio_buffer %d\n", settings ? settings : "?", audio_buffer_samples);
  log_push(text);
  log_push(LOG_COLUMNS "\n");

  streamStart = OSGetSystemTime();
  log_take_baseline(streamStart);

  if (!log_thread_start()) {
    OSFastMutex_Lock(&logMutex);
    logAccepting = 0;
    OSFastMutex_Unlock(&logMutex);
    logStatus = -1;
    return;
  }

  logRunning = true;
}

void stats_log_stop(void)
{
  if (!logRunning) {
    return;
  }

  // The last part of a second
  OSTime now = OSGetSystemTime();
  if (OSTicksToMilliseconds(now - logStart) >= 100) {
    log_row(now);
  }

  OSFastMutex_Lock(&logMutex);
  logAccepting = 0;
  logStopping = 1;
  OSFastMutex_Unlock(&logMutex);

  OSSignalEvent(&logEvent);
  OSJoinThread(&logThread, NULL);
  logRunning = false;
}

void stats_log_note(const char* format, ...)
{
  if (!stats_log || !logReady) {
    return;
  }

  char clock[16];
  clock_text(clock, sizeof(clock), NULL);

  char message[200];
  va_list args;
  va_start(args, format);
  vsnprintf(message, sizeof(message), format, args);
  va_end(args);

  char text[LOG_LINE_MAX];
  snprintf(text, sizeof(text), "# %s %s\n", clock, message);
  log_push(text);
}

static void log_tick(OSTime now)
{
  if (logRunning && OSTicksToMicroseconds(now - logStart) >= STATS_LOG_MS * 1000ull) {
    log_row(now);
  }
}

// ---- The box ------------------------------------------------------------------

void stats_draw(void)
{
  if (boxReady) {
    Font_OverlayDraw();
  }
}

// Writes a value given in tenths as "12.3"
static void format_tenths(char* out, size_t size, uint32_t tenths)
{
  snprintf(out, size, "%lu.%lu", (unsigned long) (tenths / 10), (unsigned long) (tenths % 10));
}

// Shows whether the log is being saved
static const char* log_marker(void)
{
  if (!stats_log) {
    return "";
  }
  return logStatus < 0 ? " | log error" : " | log on";
}

void stats_idle(void)
{
  log_tick(OSGetSystemTime());
}

void stats_update(void)
{
  OSTime now = OSGetSystemTime();
  log_tick(now);

  if (!boxReady) {
    return;
  }

  uint64_t elapsedUs = OSTicksToMicroseconds(now - boxStart);
  if (elapsedUs < STATS_UPDATE_MS * 1000ull) {
    return;
  }

  const stats_window_t* w = &boxWindow;
  char text[256];
  char host[16], net[16], decode[16], wait[16], total[16];

  // Frames per second, rounded
  uint32_t fps = (uint32_t) ((w->shown * 1000000ull + elapsedUs / 2) / elapsedUs);
  uint32_t droppedPerSecond = (uint32_t) ((w->dropped * 1000000ull + elapsedUs / 2) / elapsedUs);

  // Audio
  char audio[32];
  int audioMs = wiiu_audio_buffered_ms();
  if (audioMs >= 0) {
    snprintf(audio, sizeof(audio), "%d ms", audioMs);
  } else {
    snprintf(audio, sizeof(audio), "--");
  }

  if (w->shown == 0) {
    snprintf(text, sizeof(text),
             "No video in the last %lu ms%s\n"
             "Audio %s | %lu skips",
             (unsigned long) (elapsedUs / 1000), log_marker(), audio, (unsigned long) wiiu_audio_skips());
  }
  else {
    // Averages, in tenths of a ms
    uint32_t hostTenths = w->hostFrames ? (uint32_t) (w->hostTenthMs / w->hostFrames) : 0;
    uint32_t receiveTenths = (uint32_t) (w->receiveMs * 10 / w->shown);
    uint32_t queueTenths = (uint32_t) (w->queueMs * 10 / w->shown);
    uint32_t decodeTenths = (uint32_t) (w->decodeUs / 100 / w->shown);
    uint32_t waitTenths = (uint32_t) (w->waitUs / 100 / w->shown);

    // Network: half the round trip (an estimate of the one-way trip), plus
    // the time between the first and last packet of a frame, plus queueing
    uint32_t rtt = 0, rttVariance = 0;
    bool haveRtt = LiGetEstimatedRttInfo(&rtt, &rttVariance);
    uint32_t netTenths = (haveRtt ? rtt * 5 : 0) + receiveTenths + queueTenths;

    uint32_t totalTenths = hostTenths + netTenths + decodeTenths + waitTenths;

    if (w->hostFrames) {
      format_tenths(host, sizeof(host), hostTenths);
    } else {
      snprintf(host, sizeof(host), "--");
    }
    format_tenths(net, sizeof(net), netTenths);
    format_tenths(decode, sizeof(decode), decodeTenths);
    format_tenths(wait, sizeof(wait), waitTenths);
    format_tenths(total, sizeof(total), totalTenths);

    snprintf(text, sizeof(text),
             "%lu fps | %lu dropped/s%s\n"
             "PC %s | Net %s%s | Decode %s\n"
             "Screen wait %s | Total ~%s ms\n"
             "Audio %s | %lu skips",
             (unsigned long) fps, (unsigned long) droppedPerSecond, log_marker(),
             host, haveRtt ? "~" : "", net, decode,
             wait, total,
             audio, (unsigned long) wiiu_audio_skips());
  }

  Font_OverlaySetText(text);

  memset(&boxWindow, 0, sizeof(boxWindow));
  boxStart = now;
}
