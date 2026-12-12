/* SPDX-License-Identifier: MIT */
/* Minimal ALSA external I/O plugin forwarding 48kHz S16_LE PCM into OpenFalcon's
 * shared-memory audio ring (OPENFALCON_AUDIO_SHM_FD) for unified BlueALSA/speaker routing. */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#ifndef PIC
#define PIC 1
#endif
#include <alsa/asoundlib.h>
#include <alsa/pcm_external.h>
#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/timerfd.h>
#include <unistd.h>

#define OF_AUDIO_SHM_MAGIC   0x4F464155u
#define OF_AUDIO_SHM_VERSION 1u
#define OF_AUDIO_RING_FRAMES 8192u
#define OF_AUDIO_CHANNELS    2u
#define OF_AUDIO_SAMPLE_RATE 48000u

typedef struct __attribute__((aligned(64))) OfAudioShmRing {
    uint32_t magic;
    uint32_t version;
    uint32_t sampleRate;
    uint32_t channels;
    uint32_t capacityFrames;
    uint32_t active;
    uint32_t paused;
    uint32_t reserved0;
    uint8_t pad0[32];
    uint64_t writeFrame;
    uint8_t pad1[56];
    uint64_t readFrame;
    uint8_t pad2[56];
    int16_t pcm[OF_AUDIO_RING_FRAMES * OF_AUDIO_CHANNELS];
} OfAudioShmRing;

typedef struct OfShmPlug {
    snd_pcm_ioplug_t io;
    OfAudioShmRing *ring;
    size_t mapSize;
    int timerFd;
    uint64_t baseReadFrame;
    uint64_t writtenTotal;
    uint64_t lastHwFrames;
    snd_pcm_uframes_t boundary;
} OfShmPlug;

static int ofshm_start(snd_pcm_ioplug_t *io) {
    OfShmPlug *p = (OfShmPlug *)io->private_data;
    if (!p || !p->ring) return -ENODEV;
    __atomic_store_n(&p->ring->paused, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&p->ring->active, 1u, __ATOMIC_RELEASE);
    if (p->timerFd >= 0) {
        struct itimerspec its;
        memset(&its, 0, sizeof(its));
        its.it_value.tv_nsec = 5000000L;    /* 5ms */
        its.it_interval.tv_nsec = 5000000L; /* 5ms */
        timerfd_settime(p->timerFd, 0, &its, NULL);
    }
    return 0;
}

static int ofshm_stop(snd_pcm_ioplug_t *io) {
    OfShmPlug *p = (OfShmPlug *)io->private_data;
    if (!p || !p->ring) return 0;
    __atomic_store_n(&p->ring->active, 0u, __ATOMIC_RELEASE);
    if (p->timerFd >= 0) {
        struct itimerspec its;
        memset(&its, 0, sizeof(its));
        timerfd_settime(p->timerFd, 0, &its, NULL);
    }
    return 0;
}

static int ofshm_prepare(snd_pcm_ioplug_t *io) {
    OfShmPlug *p = (OfShmPlug *)io->private_data;
    if (!p || !p->ring) return -ENODEV;
    uint64_t w = __atomic_load_n(&p->ring->writeFrame, __ATOMIC_ACQUIRE);
    __atomic_store_n(&p->ring->readFrame, w, __ATOMIC_RELEASE);
    __atomic_store_n(&p->ring->paused, 0u, __ATOMIC_RELEASE);
    p->baseReadFrame = w;
    p->writtenTotal = 0;
    p->lastHwFrames = 0;
    return 0;
}

static int ofshm_pause(snd_pcm_ioplug_t *io, int enable) {
    OfShmPlug *p = (OfShmPlug *)io->private_data;
    if (!p || !p->ring) return -ENODEV;
    __atomic_store_n(&p->ring->paused, enable ? 1u : 0u, __ATOMIC_RELEASE);
    return 0;
}

static int ofshm_sw_params(snd_pcm_ioplug_t *io, snd_pcm_sw_params_t *params) {
    OfShmPlug *p = (OfShmPlug *)io->private_data;
    if (!p) return -ENODEV;
    snd_pcm_uframes_t b = 0;
    if (params && snd_pcm_sw_params_get_boundary(params, &b) >= 0 && b > 0) {
        p->boundary = b;
    } else {
        p->boundary = 0;
    }
    return 0;
}

static int ofshm_delay(snd_pcm_ioplug_t *io, snd_pcm_sframes_t *delayp) {
    OfShmPlug *p = (OfShmPlug *)io->private_data;
    if (!p || !p->ring || !delayp) return -ENODEV;
    uint64_t w = __atomic_load_n(&p->ring->writeFrame, __ATOMIC_ACQUIRE);
    uint64_t r = __atomic_load_n(&p->ring->readFrame, __ATOMIC_ACQUIRE);
    uint64_t ringUsed = (w > r) ? (w - r) : 0;
    snd_pcm_uframes_t hwAvail = snd_pcm_ioplug_hw_avail(io, io->hw_ptr, io->appl_ptr);
    uint64_t total = (ringUsed > (uint64_t)hwAvail) ? ringUsed : (uint64_t)hwAvail;
    *delayp = (snd_pcm_sframes_t)total;
    return 0;
}

static snd_pcm_sframes_t ofshm_pointer(snd_pcm_ioplug_t *io) {
    OfShmPlug *p = (OfShmPlug *)io->private_data;
    if (!p || !p->ring) return -ENODEV;
    uint64_t r = __atomic_load_n(&p->ring->readFrame, __ATOMIC_ACQUIRE);
    uint64_t consumed = (r > p->baseReadFrame) ? (r - p->baseReadFrame) : 0;
    if (consumed > p->writtenTotal) {
        consumed = p->writtenTotal;
    }
    if (consumed < p->lastHwFrames) {
        consumed = p->lastHwFrames;
    }
    p->lastHwFrames = consumed;
    snd_pcm_uframes_t wrap = (p->boundary > 0) ? p->boundary : io->buffer_size;
    if (wrap == 0) return 0;
    return (snd_pcm_sframes_t)(consumed % wrap);
}

static snd_pcm_sframes_t ofshm_transfer(snd_pcm_ioplug_t *io,
                                        const snd_pcm_channel_area_t *areas,
                                        snd_pcm_uframes_t offset,
                                        snd_pcm_uframes_t size) {
    OfShmPlug *p = (OfShmPlug *)io->private_data;
    if (!p || !p->ring) return -ENODEV;
    if (size == 0) return 0;

    uint64_t w = __atomic_load_n(&p->ring->writeFrame, __ATOMIC_RELAXED);
    uint64_t r = __atomic_load_n(&p->ring->readFrame, __ATOMIC_ACQUIRE);
    uint64_t used = (w > r) ? (w - r) : 0;
    if (used >= OF_AUDIO_RING_FRAMES) {
        return io->nonblock ? -EAGAIN : 0;
    }
    uint64_t freeFrames = OF_AUDIO_RING_FRAMES - used;
    snd_pcm_uframes_t take = (size > freeFrames) ? (snd_pcm_uframes_t)freeFrames : size;

    const uint8_t *basePtr = (const uint8_t *)areas[0].addr + (areas[0].first / 8);
    const size_t stepBytes = areas[0].step / 8;

    if (stepBytes == 4) {
        const int16_t *src = (const int16_t *)(basePtr + offset * 4);
        for (snd_pcm_uframes_t i = 0; i < take; ++i) {
            uint64_t idx = (w + i) % OF_AUDIO_RING_FRAMES;
            p->ring->pcm[idx * 2] = src[i * 2];
            p->ring->pcm[idx * 2 + 1] = src[i * 2 + 1];
        }
    } else {
        for (snd_pcm_uframes_t i = 0; i < take; ++i) {
            const int16_t *ch0 = (const int16_t *)((const uint8_t *)areas[0].addr + (areas[0].first + (offset + i) * areas[0].step) / 8);
            const int16_t *ch1 = (const int16_t *)((const uint8_t *)areas[1].addr + (areas[1].first + (offset + i) * areas[1].step) / 8);
            uint64_t idx = (w + i) % OF_AUDIO_RING_FRAMES;
            p->ring->pcm[idx * 2] = *ch0;
            p->ring->pcm[idx * 2 + 1] = *ch1;
        }
    }

    __atomic_store_n(&p->ring->writeFrame, w + take, __ATOMIC_RELEASE);
    if (io->state == SND_PCM_STATE_RUNNING) {
        __atomic_store_n(&p->ring->active, 1u, __ATOMIC_RELEASE);
    }
    p->writtenTotal += take;
    return (snd_pcm_sframes_t)take;
}

static int ofshm_poll_revents(snd_pcm_ioplug_t *io,
                              struct pollfd *pfd,
                              unsigned int nfds,
                              unsigned short *revents) {
    OfShmPlug *p = (OfShmPlug *)io->private_data;
    *revents = 0;
    if (!p || !p->ring || nfds < 1) return 0;
    if (pfd[0].revents & POLLIN) {
        uint64_t exp = 0;
        (void)read(p->timerFd, &exp, sizeof(exp));
    }
    if (io->state != SND_PCM_STATE_RUNNING) {
        *revents = POLLOUT;
        return 0;
    }
    uint64_t w = __atomic_load_n(&p->ring->writeFrame, __ATOMIC_RELAXED);
    uint64_t r = __atomic_load_n(&p->ring->readFrame, __ATOMIC_ACQUIRE);
    uint64_t freeFrames = (w > r) ? (OF_AUDIO_RING_FRAMES - (w - r)) : OF_AUDIO_RING_FRAMES;
    snd_pcm_uframes_t need = (io->period_size > 0 && io->period_size <= OF_AUDIO_RING_FRAMES / 2)
                                 ? io->period_size
                                 : 256;
    if (freeFrames >= need) {
        *revents = POLLOUT;
    }
    return 0;
}

static int ofshm_close(snd_pcm_ioplug_t *io) {
    OfShmPlug *p = (OfShmPlug *)io->private_data;
    if (p) {
        if (p->ring && p->ring != MAP_FAILED) {
            __atomic_store_n(&p->ring->active, 0u, __ATOMIC_RELEASE);
            munmap(p->ring, p->mapSize);
        }
        if (p->timerFd >= 0) {
            close(p->timerFd);
        }
        free(p);
        io->private_data = NULL;
    }
    return 0;
}

static const snd_pcm_ioplug_callback_t g_ofshm_callbacks = {
    .start = ofshm_start,
    .stop = ofshm_stop,
    .pointer = ofshm_pointer,
    .transfer = ofshm_transfer,
    .close = ofshm_close,
    .sw_params = ofshm_sw_params,
    .prepare = ofshm_prepare,
    .pause = ofshm_pause,
    .poll_revents = ofshm_poll_revents,
    .delay = ofshm_delay,
};

SND_PCM_PLUGIN_DEFINE_FUNC(ofshm) {
    (void)root;
    (void)conf;
    if (stream != SND_PCM_STREAM_PLAYBACK) {
        return -EINVAL;
    }
    const char *fdEnv = getenv("OPENFALCON_AUDIO_SHM_FD");
    if (!fdEnv || !fdEnv[0]) {
        return -ENODEV;
    }
    int shmFd = atoi(fdEnv);
    if (shmFd < 0) return -ENODEV;

    void *mapped = mmap(NULL, sizeof(OfAudioShmRing), PROT_READ | PROT_WRITE, MAP_SHARED, shmFd, 0);
    if (mapped == MAP_FAILED) {
        return -errno;
    }
    OfAudioShmRing *ring = (OfAudioShmRing *)mapped;
    if (ring->magic != OF_AUDIO_SHM_MAGIC || ring->version != OF_AUDIO_SHM_VERSION) {
        munmap(mapped, sizeof(OfAudioShmRing));
        return -EINVAL;
    }

    OfShmPlug *p = (OfShmPlug *)calloc(1, sizeof(OfShmPlug));
    if (!p) {
        munmap(mapped, sizeof(OfAudioShmRing));
        return -ENOMEM;
    }
    p->ring = ring;
    p->mapSize = sizeof(OfAudioShmRing);
    p->timerFd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);

    p->io.version = SND_PCM_IOPLUG_VERSION;
    p->io.name = "OpenFalcon Shared Audio Mixer";
    p->io.flags = SND_PCM_IOPLUG_FLAG_MONOTONIC | SND_PCM_IOPLUG_FLAG_BOUNDARY_WA;
    p->io.poll_fd = p->timerFd;
    p->io.poll_events = POLLIN;
    p->io.callback = &g_ofshm_callbacks;
    p->io.private_data = p;

    int err = snd_pcm_ioplug_create(&p->io, name, stream, mode);
    if (err < 0) {
        ofshm_close(&p->io);
        return err;
    }

    static const unsigned int kAccessList[] = {SND_PCM_ACCESS_RW_INTERLEAVED};
    static const unsigned int kFmtList[] = {SND_PCM_FORMAT_S16_LE};
    snd_pcm_ioplug_set_param_list(&p->io, SND_PCM_IOPLUG_HW_ACCESS, 1, kAccessList);
    snd_pcm_ioplug_set_param_list(&p->io, SND_PCM_IOPLUG_HW_FORMAT, 1, kFmtList);
    snd_pcm_ioplug_set_param_minmax(&p->io, SND_PCM_IOPLUG_HW_CHANNELS, OF_AUDIO_CHANNELS, OF_AUDIO_CHANNELS);
    snd_pcm_ioplug_set_param_minmax(&p->io, SND_PCM_IOPLUG_HW_RATE, OF_AUDIO_SAMPLE_RATE, OF_AUDIO_SAMPLE_RATE);
    snd_pcm_ioplug_set_param_minmax(&p->io, SND_PCM_IOPLUG_HW_PERIOD_BYTES, 256, 16384);
    snd_pcm_ioplug_set_param_minmax(&p->io, SND_PCM_IOPLUG_HW_BUFFER_BYTES, 1024, 32768);
    snd_pcm_ioplug_set_param_minmax(&p->io, SND_PCM_IOPLUG_HW_PERIODS, 2, 64);

    *pcmp = p->io.pcm;
    return 0;
}

SND_PCM_PLUGIN_SYMBOL(ofshm);
