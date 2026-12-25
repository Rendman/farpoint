/* SPDX-License-Identifier: MIT */
/*
 * farpoint-audio (Windows): the virtual "Speakers (Farstation)" and "Microphone (Farstation)" (a WaveRT
 * driver based on Microsoft's SimpleAudioSample) and the Farpoint host service. Plain C, built by MSVC
 * (driver) and MinGW-w64 (host).
 *
 * The devices are always there (installed once, Windows' defaults): applications never see one come or go,
 * whatever Farstation does (its own output and microphone are chosen in its sidebar). Between sessions the
 * speakers' audio is dropped and the microphone is silent.
 *
 * Audio moves through one shared region the host owns: the host opens FP_AUDIO_DEVICE_PATH and sends
 * IOCTL_FP_AUDIO_MAP with a page-aligned buffer of FP_AUDIO_MAP_SIZE bytes (overlapped). The driver keeps
 * that request pending, the buffer locked, for as long as the host runs; the host closing the handle or
 * exiting ends it (the driver lets go first). The driver fills in the header's formats.
 *
 *   render ring   (speakers): the driver writes what Windows plays, as it plays (real time); the host reads.
 *                 A host behind by more than the ring skips ahead.
 *   capture ring  (microphone): the host writes Farstation's microphone audio; the driver reads it in real
 *                 time into the capture stream (silence when the ring runs dry; it skips ahead when the
 *                 ring holds more than FP_AUDIO_CAPTURE_MAX_MS, keeping the delay bounded).
 * Ring positions are byte counts since the map (never wrap); offset in the ring = position % FP_AUDIO_RING_BYTES.
 * render_running / capture_running: an application has the speakers / microphone stream running (the host
 * sends MIC on=1 while capture_running).
 */
#ifndef FARPOINT_AUDIO_UAPI_H
#define FARPOINT_AUDIO_UAPI_H

#if defined(_KERNEL_MODE)   /* (no stdint.h in kernel builds) */
typedef INT64 int64_t;
typedef INT32 int32_t;
typedef UINT32 uint32_t;
typedef UINT8 uint8_t;
#else
#include <stdint.h>
#endif

#define FP_AUDIO_VERSION 1
#define FP_AUDIO_DEVICE_PATH L"\\\\.\\FarpointAudio"
#define FP_AUDIO_RING_BYTES (1u << 18)          /* each ring: 256 KiB (~1.4 s of speakers, ~0.7 s of mic) */
#define FP_AUDIO_HEADER_BYTES 4096u
#define FP_AUDIO_MAP_SIZE (FP_AUDIO_HEADER_BYTES + 2u * FP_AUDIO_RING_BYTES)
#define FP_AUDIO_CAPTURE_MAX_MS 80

/* CTL_CODE(FILE_DEVICE_UNKNOWN, 0x900, METHOD_OUT_DIRECT, FILE_ANY_ACCESS) */
#define IOCTL_FP_AUDIO_MAP ((0x00000022u << 16) | (0x900u << 2) | 2u)

struct fp_audio_ring {
    volatile int64_t write;       /* bytes written since the map */
    volatile int64_t read;        /* bytes read since the map */
    uint32_t rate, channels, bits, is_float;   /* the stream's format (filled in by the driver) */
    volatile int64_t dropped;     /* render: bytes the host missed; capture: bytes of silence the driver filled in */
};

struct fp_audio_shared {
    uint32_t version;             /* FP_AUDIO_VERSION (driver) */
    uint32_t size;                /* FP_AUDIO_MAP_SIZE */
    volatile int32_t render_running;
    volatile int32_t capture_running;
    struct fp_audio_ring render;
    struct fp_audio_ring capture;
    /* render ring data at FP_AUDIO_HEADER_BYTES, capture ring data after it */
};

#define FP_AUDIO_RENDER_DATA(sh) ((uint8_t*)(sh) + FP_AUDIO_HEADER_BYTES)
#define FP_AUDIO_CAPTURE_DATA(sh) ((uint8_t*)(sh) + FP_AUDIO_HEADER_BYTES + FP_AUDIO_RING_BYTES)

#endif
