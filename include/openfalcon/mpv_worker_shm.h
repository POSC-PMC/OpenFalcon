/* SPDX-License-Identifier: MIT */
#pragma once

#include <stdint.h>

#define OF_MPV_VIDEO_SHM_MAGIC   0x4F464D56u /* "OFMV" */
#define OF_MPV_VIDEO_SHM_VERSION 1u

typedef struct __attribute__((aligned(64))) OfMpvVideoShmHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t width;
    uint32_t height;
    uint32_t stride;     /* 64-byte aligned: ((width * 4 + 63) & ~63) */
    uint32_t slotBytes;  /* stride * height */
    uint32_t activeSlot; /* 0 or 1 */
    uint32_t reserved0;
    uint64_t frameSeq;   /* incremented with __ATOMIC_RELEASE after each frame */
} OfMpvVideoShmHeader;
