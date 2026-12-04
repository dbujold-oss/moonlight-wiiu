/*
 * This file is part of Moonlight Embedded.
 *
 * Copyright (C) 2015-2017 Iwan Timmer
 *
 * Moonlight is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 *
 * Moonlight is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with Moonlight; if not, see <http://www.gnu.org/licenses/>.
 */

#include "wiiu.h"

#include <SDL2/SDL.h>
#include <SDL2/SDL_audio.h>

#include <stdio.h>
#include <stdlib.h>
#include <opus/opus_multistream.h>

// Size of each audio buffer in samples, set with "audio_buffer" in
// moonlight.conf. Smaller means less delay, but too small can crackle.
// The Wii U plays from two of these buffers in turn. Moonlight Wii U used to
// use 4096 (about 85 ms per buffer at 48 kHz).
#define AUDIO_BUFFER_DEFAULT 1024
#define AUDIO_BUFFER_MIN 256
#define AUDIO_BUFFER_MAX 8192
int audio_buffer_samples = AUDIO_BUFFER_DEFAULT;

static OpusMSDecoder* decoder;
static short* pcmBuffer;
static int samplesPerFrame;
static SDL_AudioDeviceID dev;
static int channelCount;
static int sampleRate;
static int deviceSamples;

// The cushion: how many packets of audio we keep in hand against Wi-Fi
// hiccups. It starts small. Each time the audio runs out, it grows by one
// packet; after 30 seconds without running out, it shrinks by one again.
#define CUSHION_MIN_PACKETS 2
#define CUSHION_MAX_PACKETS 8
#define CUSHION_SHRINK_AFTER_SECONDS 30

// Limits for the decoded audio waiting in SDL's queue, in bytes
static uint32_t frameBytes;     // one audio packet from the PC (usually 10 ms)
static uint32_t deviceBytes;    // one device buffer
static uint32_t startBytes;     // start playing once this much is waiting
static uint32_t maxQueuedBytes; // above this, skip packets to catch up
static int cushionPackets;
static uint32_t samplesSinceRunOut;
static int playing;               // has playback started?
static volatile uint32_t runouts; // times the sound ran out
static volatile uint32_t trims;   // packets skipped to keep the delay down

static void set_cushion(int packets) {
  cushionPackets = packets;
  startBytes = deviceBytes + cushionPackets * frameBytes;
  maxQueuedBytes = deviceBytes + (cushionPackets + 2) * frameBytes;
}

// SDL works best with a power of two, so round down to one inside the limits
static int pick_buffer_size(int requested) {
  if (requested < AUDIO_BUFFER_MIN)
    requested = AUDIO_BUFFER_MIN;
  if (requested > AUDIO_BUFFER_MAX)
    requested = AUDIO_BUFFER_MAX;

  int size = AUDIO_BUFFER_MIN;
  while (size * 2 <= requested)
    size *= 2;

  return size;
}

static int sdl_renderer_init(int audioConfiguration, POPUS_MULTISTREAM_CONFIGURATION opusConfig, void* context, int arFlags) {
  int rc;
  decoder = opus_multistream_decoder_create(opusConfig->sampleRate, opusConfig->channelCount, opusConfig->streams, opusConfig->coupledStreams, opusConfig->mapping, &rc);
  if (decoder == NULL) {
    printf("Failed to create audio decoder: %d\n", rc);
    return -1;
  }

  channelCount = opusConfig->channelCount;
  samplesPerFrame = opusConfig->samplesPerFrame;
  sampleRate = opusConfig->sampleRate;
  pcmBuffer = malloc(sizeof(short) * channelCount * samplesPerFrame);
  if (pcmBuffer == NULL)
    return -1;

  SDL_AudioSpec want, have;
  SDL_zero(want);
  want.freq = opusConfig->sampleRate;
  want.format = AUDIO_S16LSB;
  want.channels = opusConfig->channelCount;
  want.samples = pick_buffer_size(audio_buffer_samples);

  dev = SDL_OpenAudioDevice(NULL, 0, &want, &have, SDL_AUDIO_ALLOW_FORMAT_CHANGE);
  if (dev == 0) {
    printf("Failed to open audio: %s\n", SDL_GetError());
    return -1;
  }

  // The device starts paused. It only starts playing once one buffer plus the
  // cushion has arrived, so a short Wi-Fi hiccup doesn't immediately cause a
  // gap. If more than one buffer plus the cushion plus two packets piles up,
  // packets get skipped so the delay can't keep growing.
  deviceSamples = have.samples;
  frameBytes = samplesPerFrame * channelCount * sizeof(short);
  deviceBytes = deviceSamples * channelCount * sizeof(short);
  set_cushion(CUSHION_MIN_PACKETS);
  samplesSinceRunOut = 0;
  playing = 0;
  runouts = 0;
  trims = 0;

  printf("Audio buffer: %d samples\n", deviceSamples);

  return 0;
}

static void sdl_renderer_cleanup() {
  if (decoder != NULL) {
    opus_multistream_decoder_destroy(decoder);
    decoder = NULL;
  }

  if (pcmBuffer != NULL) {
    free(pcmBuffer);
    pcmBuffer = NULL;
  }

  if (dev != 0) {
    SDL_CloseAudioDevice(dev);
    dev = 0;
  }
}

static void sdl_renderer_decode_and_play_sample(char* data, int length) {
  int decodeLen = opus_multistream_decode(decoder, (const unsigned char*) data, length, pcmBuffer, samplesPerFrame, 0);
  if (decodeLen <= 0) {
    printf("Opus error from decode: %d\n", decodeLen);
    return;
  }

  uint32_t bytes = decodeLen * channelCount * sizeof(short);
  uint32_t queued = SDL_GetQueuedAudioSize(dev);

  if (playing && queued == 0) {
    // We ran out of audio (a Wi-Fi hiccup). Pause and build a slightly bigger
    // cushion, instead of stuttering from here on.
    SDL_PauseAudioDevice(dev, 1);
    playing = 0;
    runouts++;
    if (cushionPackets < CUSHION_MAX_PACKETS)
      set_cushion(cushionPackets + 1);
    samplesSinceRunOut = 0;
  }
  else {
    // The connection has been steady for a while: try a smaller cushion
    samplesSinceRunOut += decodeLen;
    if (samplesSinceRunOut >= (uint32_t) sampleRate * CUSHION_SHRINK_AFTER_SECONDS) {
      if (cushionPackets > CUSHION_MIN_PACKETS)
        set_cushion(cushionPackets - 1);
      samplesSinceRunOut = 0;
    }
  }

  if (queued > maxQueuedBytes) {
    // Too much audio is waiting: skip this packet so the delay doesn't grow
    trims++;
    return;
  }

  SDL_QueueAudio(dev, pcmBuffer, bytes);

  if (!playing && queued + bytes >= startBytes) {
    SDL_PauseAudioDevice(dev, 0);
    playing = 1;
  }
}

// Roughly how much audio is waiting to be heard, in ms (-1 if not streaming):
// what's in the queue, plus on average one and a half device buffers.
int wiiu_audio_buffered_ms(void) {
  if (dev == 0 || sampleRate == 0 || channelCount == 0)
    return -1;

  uint32_t bytesPerSecond = sampleRate * channelCount * sizeof(short);
  uint32_t queuedMs = (uint32_t) ((uint64_t) SDL_GetQueuedAudioSize(dev) * 1000 / bytesPerSecond);
  uint32_t deviceMs = (uint32_t) ((uint64_t) deviceSamples * 3 * 1000 / (2 * sampleRate));
  return (int) (queuedMs + deviceMs);
}

// How many times audio was skipped or ran out since the stream started
uint32_t wiiu_audio_skips(void) {
  return runouts + trims;
}

uint32_t wiiu_audio_runouts(void) {
  return runouts;
}

uint32_t wiiu_audio_trims(void) {
  return trims;
}

// The current cushion against Wi-Fi hiccups, in ms (-1 if not streaming)
int wiiu_audio_cushion_ms(void) {
  if (dev == 0 || sampleRate == 0)
    return -1;

  return (int) ((uint64_t) cushionPackets * samplesPerFrame * 1000 / sampleRate);
}

AUDIO_RENDERER_CALLBACKS audio_callbacks_wiiu = {
  .init = sdl_renderer_init,
  .cleanup = sdl_renderer_cleanup,
  .decodeAndPlaySample = sdl_renderer_decode_and_play_sample,
  .capabilities = CAPABILITY_SUPPORTS_ARBITRARY_AUDIO_DURATION,
};
