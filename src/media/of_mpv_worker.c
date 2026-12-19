/* SPDX-License-Identifier: MIT */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "openfalcon/mpv_worker_shm.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <time.h>
#include <unistd.h>

/* Minimal C99 ABI declarations matching mpv 0.35.1 client.h & render.h */
typedef struct mpv_handle mpv_handle;
typedef struct mpv_render_context mpv_render_context;
typedef void (*mpv_wakeup_cb_fn)(void *d);
typedef void (*mpv_render_update_fn)(void *cb_ctx);

enum {
    OF_MPV_FORMAT_NONE   = 0,
    OF_MPV_FORMAT_STRING = 1,
    OF_MPV_FORMAT_FLAG   = 3,
    OF_MPV_FORMAT_INT64  = 4,
    OF_MPV_FORMAT_DOUBLE = 5,
};

enum {
    OF_MPV_EVENT_NONE            = 0,
    OF_MPV_EVENT_SHUTDOWN        = 1,
    OF_MPV_EVENT_END_FILE        = 7,
    OF_MPV_EVENT_FILE_LOADED     = 8,
    OF_MPV_EVENT_PROPERTY_CHANGE = 22,
};

enum {
    OF_MPV_END_FILE_REASON_EOF   = 0,
    OF_MPV_END_FILE_REASON_STOP  = 2,
    OF_MPV_END_FILE_REASON_QUIT  = 3,
    OF_MPV_END_FILE_REASON_ERROR = 4,
};

enum {
    OF_MPV_RENDER_PARAM_INVALID               = 0,
    OF_MPV_RENDER_PARAM_API_TYPE              = 1,
    OF_MPV_RENDER_PARAM_BLOCK_FOR_TARGET_TIME = 12,
    OF_MPV_RENDER_PARAM_SW_SIZE               = 17,
    OF_MPV_RENDER_PARAM_SW_FORMAT             = 18,
    OF_MPV_RENDER_PARAM_SW_STRIDE             = 19,
    OF_MPV_RENDER_PARAM_SW_POINTER            = 20,
};

enum {
    OF_MPV_RENDER_UPDATE_FRAME = 1,
};

typedef struct mpv_event_property {
    const char *name;
    int format;
    void *data;
} mpv_event_property;

typedef struct mpv_event_end_file {
    int reason;
    int error;
    int64_t playlist_entry_id;
    int64_t playlist_insert_id;
    int playlist_insert_num_entries;
} mpv_event_end_file;

typedef struct mpv_event {
    int event_id;
    int error;
    uint64_t reply_userdata;
    void *data;
} mpv_event;

typedef struct mpv_render_param {
    int type;
    void *data;
} mpv_render_param;

typedef struct MpvApi {
    void *handle;
    mpv_handle *(*create)(void);
    int (*initialize)(mpv_handle *);
    void (*terminate_destroy)(mpv_handle *);
    int (*set_option_string)(mpv_handle *, const char *, const char *);
    int (*set_property)(mpv_handle *, const char *, int, void *);
    int (*set_property_string)(mpv_handle *, const char *, const char *);
    int (*command)(mpv_handle *, const char **);
    int (*observe_property)(mpv_handle *, uint64_t, const char *, int);
    void (*set_wakeup_callback)(mpv_handle *, mpv_wakeup_cb_fn, void *);
    mpv_event *(*wait_event)(mpv_handle *, double);
    const char *(*error_string)(int);

    int (*render_context_create)(mpv_render_context **, mpv_handle *, mpv_render_param *);
    void (*render_context_set_update_callback)(mpv_render_context *, mpv_render_update_fn, void *);
    uint64_t (*render_context_update)(mpv_render_context *);
    int (*render_context_render)(mpv_render_context *, mpv_render_param *);
    void (*render_context_report_swap)(mpv_render_context *);
    void (*render_context_free)(mpv_render_context *);
} MpvApi;

static int load_mpv_api(MpvApi *api) {
    memset(api, 0, sizeof(*api));
    api->handle = dlopen("libmpv.so.2", RTLD_NOW | RTLD_LOCAL);
    if (!api->handle) {
        api->handle = dlopen("libmpv.so", RTLD_NOW | RTLD_LOCAL);
    }
    if (!api->handle) {
        return -1;
    }

#define LOAD_SYM(field, sym)                                    \
    do {                                                        \
        api->field = dlsym(api->handle, sym);                   \
        if (!api->field) {                                      \
            dlclose(api->handle);                               \
            api->handle = NULL;                                 \
            return -1;                                          \
        }                                                       \
    } while (0)

    LOAD_SYM(create, "mpv_create");
    LOAD_SYM(initialize, "mpv_initialize");
    LOAD_SYM(terminate_destroy, "mpv_terminate_destroy");
    LOAD_SYM(set_option_string, "mpv_set_option_string");
    LOAD_SYM(set_property, "mpv_set_property");
    LOAD_SYM(set_property_string, "mpv_set_property_string");
    LOAD_SYM(command, "mpv_command");
    LOAD_SYM(observe_property, "mpv_observe_property");
    LOAD_SYM(set_wakeup_callback, "mpv_set_wakeup_callback");
    LOAD_SYM(wait_event, "mpv_wait_event");
    LOAD_SYM(error_string, "mpv_error_string");
    LOAD_SYM(render_context_create, "mpv_render_context_create");
    LOAD_SYM(render_context_set_update_callback, "mpv_render_context_set_update_callback");
    LOAD_SYM(render_context_update, "mpv_render_context_update");
    LOAD_SYM(render_context_render, "mpv_render_context_render");
    LOAD_SYM(render_context_report_swap, "mpv_render_context_report_swap");
    LOAD_SYM(render_context_free, "mpv_render_context_free");
#undef LOAD_SYM
    return 0;
}

static int64_t now_monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

static void write_all(int fd, const char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n > 0) {
            off += (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
}

static void ctrl_printf(int ctrl_fd, const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0) {
        size_t len = (size_t)((n < (int)sizeof(buf)) ? n : (int)sizeof(buf) - 1);
        write_all(ctrl_fd, buf, len);
    }
}

static void set_nonblock(int fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) {
        (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    }
}

static void drain_pipe(int fd) {
    char buf[64];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            break;
        }
    }
}

static void signal_pipe_cb(void *userdata) {
    int write_fd = (int)(intptr_t)userdata;
    char ch = 1;
    ssize_t ignored = write(write_fd, &ch, 1);
    (void)ignored;
}

typedef struct WorkerState {
    int ctrl_fd;
    MpvApi api;
    mpv_handle *mpv;
    mpv_render_context *rctx;
    OfMpvVideoShmHeader *vshm;
    size_t vshm_bytes;
    int has_video;
    int paused;
    int render_dirty;
    int quit;
    int use_bgr0;
    double cur_dur;
    int cur_vw;
    int cur_vh;
    int64_t last_pos_emit_ms;
    int64_t last_render_ms;
    double last_pos_val;
} WorkerState;

static void emit_meta(WorkerState *ws) {
    ctrl_printf(ws->ctrl_fd, "META %.3f %d %d\n", ws->cur_dur, ws->cur_vw, ws->cur_vh);
}

static void handle_ctrl_line(WorkerState *ws, char *line) {
    if (!line || !line[0]) return;
    if (strcmp(line, "QUIT") == 0) {
        ws->quit = 1;
        return;
    }
    if (strncmp(line, "LOAD ", 5) == 0) {
        char *p = line + 5;
        double start_sec = strtod(p, &p);
        long loop_flag = strtol(p, &p, 10);
        double rate = strtod(p, &p);
        double vol = strtod(p, &p);
        long mute_flag = strtol(p, &p, 10);
        while (*p == ' ') ++p;
        if (!*p) return;

        ws->cur_dur = 0.0;
        ws->cur_vw = 0;
        ws->cur_vh = 0;
        ws->last_pos_emit_ms = 0;
        ws->last_pos_val = -1.0;

        ws->api.set_property_string(ws->mpv, "loop-file", loop_flag ? "inf" : "no");
        ws->api.set_property(ws->mpv, "speed", OF_MPV_FORMAT_DOUBLE, &rate);
        ws->api.set_property(ws->mpv, "volume", OF_MPV_FORMAT_DOUBLE, &vol);
        int mute_val = mute_flag ? 1 : 0;
        ws->api.set_property(ws->mpv, "mute", OF_MPV_FORMAT_FLAG, &mute_val);

        if (start_sec > 0.05) {
            char sbuf[32];
            snprintf(sbuf, sizeof(sbuf), "+%.3f", start_sec);
            ws->api.set_property_string(ws->mpv, "start", sbuf);
        } else {
            ws->api.set_property_string(ws->mpv, "start", "none");
        }

        int pause_val = 0;
        ws->paused = 0;
        ws->api.set_property(ws->mpv, "pause", OF_MPV_FORMAT_FLAG, &pause_val);

        const char *cmd[] = {"loadfile", p, "replace", NULL};
        int rc = ws->api.command(ws->mpv, cmd);
        if (rc < 0) {
            ctrl_printf(ws->ctrl_fd, "ERR %s\n", ws->api.error_string(rc));
        }
        return;
    }
    if (strncmp(line, "PAUSE ", 6) == 0) {
        int pval = (atoi(line + 6) != 0) ? 1 : 0;
        ws->paused = pval;
        ws->api.set_property(ws->mpv, "pause", OF_MPV_FORMAT_FLAG, &pval);
        return;
    }
    if (strncmp(line, "SEEK ", 5) == 0) {
        double sec = strtod(line + 5, NULL);
        if (sec < 0.0) sec = 0.0;
        char sbuf[32];
        snprintf(sbuf, sizeof(sbuf), "%.3f", sec);
        const char *cmd[] = {"seek", sbuf, "absolute", "exact", NULL};
        (void)ws->api.command(ws->mpv, cmd);
        ws->last_pos_emit_ms = 0;
        return;
    }
    if (strncmp(line, "SPEED ", 6) == 0) {
        double r = strtod(line + 6, NULL);
        if (r < 0.25) r = 0.25;
        if (r > 4.0) r = 4.0;
        ws->api.set_property(ws->mpv, "speed", OF_MPV_FORMAT_DOUBLE, &r);
        return;
    }
    if (strncmp(line, "VOL ", 4) == 0) {
        double v = strtod(line + 4, NULL);
        if (v < 0.0) v = 0.0;
        if (v > 100.0) v = 100.0;
        ws->api.set_property(ws->mpv, "volume", OF_MPV_FORMAT_DOUBLE, &v);
        return;
    }
    if (strncmp(line, "MUTE ", 5) == 0) {
        int m = (atoi(line + 5) != 0) ? 1 : 0;
        ws->api.set_property(ws->mpv, "mute", OF_MPV_FORMAT_FLAG, &m);
        return;
    }
    if (strncmp(line, "LOOP ", 5) == 0) {
        int lp = (atoi(line + 5) != 0) ? 1 : 0;
        ws->api.set_property_string(ws->mpv, "loop-file", lp ? "inf" : "no");
        return;
    }
}

static void drain_mpv_events(WorkerState *ws) {
    for (;;) {
        mpv_event *ev = ws->api.wait_event(ws->mpv, 0.0);
        if (!ev || ev->event_id == OF_MPV_EVENT_NONE) break;

        switch (ev->event_id) {
            case OF_MPV_EVENT_SHUTDOWN:
                ws->quit = 1;
                return;
            case OF_MPV_EVENT_FILE_LOADED:
                ctrl_printf(ws->ctrl_fd, "LOADED\n");
                break;
            case OF_MPV_EVENT_END_FILE: {
                mpv_event_end_file *ef = (mpv_event_end_file *)ev->data;
                if (ef && ef->reason == OF_MPV_END_FILE_REASON_EOF) {
                    ctrl_printf(ws->ctrl_fd, "EOF\n");
                } else if (ef && ef->reason == OF_MPV_END_FILE_REASON_ERROR) {
                    const char *msg = ws->api.error_string ? ws->api.error_string(ef->error) : "playback error";
                    ctrl_printf(ws->ctrl_fd, "ERR %s\n", msg ? msg : "playback error");
                }
                break;
            }
            case OF_MPV_EVENT_PROPERTY_CHANGE: {
                mpv_event_property *prop = (mpv_event_property *)ev->data;
                if (!prop || !prop->data) break;
                if (ev->reply_userdata == 1 && prop->format == OF_MPV_FORMAT_DOUBLE) {
                    double d = *(double *)prop->data;
                    if (d > 0.0) {
                        ws->cur_dur = d;
                        emit_meta(ws);
                    }
                } else if (ev->reply_userdata == 5 && prop->format == OF_MPV_FORMAT_INT64) {
                    int w = (int)(*(int64_t *)prop->data);
                    if (w > 0) {
                        ws->cur_vw = w;
                        emit_meta(ws);
                    }
                } else if (ev->reply_userdata == 6 && prop->format == OF_MPV_FORMAT_INT64) {
                    int h = (int)(*(int64_t *)prop->data);
                    if (h > 0) {
                        ws->cur_vh = h;
                        emit_meta(ws);
                    }
                } else if (ev->reply_userdata == 2 && prop->format == OF_MPV_FORMAT_DOUBLE) {
                    double pos = *(double *)prop->data;
                    if (pos < 0.0) pos = 0.0;
                    int64_t now = now_monotonic_ms();
                    int wrapped = (ws->last_pos_val >= 0.0 && pos + 0.5 < ws->last_pos_val);
                    int crossed_sec = (ws->last_pos_val < 0.0 || (int)pos != (int)ws->last_pos_val);
                    if (wrapped || crossed_sec || (now - ws->last_pos_emit_ms) >= 200) {
                        ws->last_pos_emit_ms = now;
                        ws->last_pos_val = pos;
                        ctrl_printf(ws->ctrl_fd, "POS %.3f\n", pos);
                    }
                }
                break;
            }
            default:
                break;
        }
    }
}

#define OF_MPV_MIN_FRAME_INTERVAL_MS 25

static void render_video_frame_if_ready(WorkerState *ws) {
    if (!ws->has_video || !ws->rctx || !ws->vshm) return;
    int64_t now = now_monotonic_ms();
    if ((now - ws->last_render_ms) < OF_MPV_MIN_FRAME_INTERVAL_MS) return;

    uint64_t flags = ws->api.render_context_update(ws->rctx);
    ws->render_dirty = 0;
    if (!(flags & OF_MPV_RENDER_UPDATE_FRAME)) {
        return;
    }

    OfMpvVideoShmHeader *hdr = ws->vshm;
    uint32_t next_slot = (hdr->activeSlot == 0u) ? 1u : 0u;
    uint8_t *slot_base = (uint8_t *)hdr + sizeof(OfMpvVideoShmHeader) +
                         (size_t)next_slot * (size_t)hdr->slotBytes;

    int sz[2] = {(int)hdr->width, (int)hdr->height};
    size_t stride = (size_t)hdr->stride;
    int block = 0;
    const char *fmt = ws->use_bgr0 ? "bgr0" : "bgra";

    mpv_render_param params[] = {
        {OF_MPV_RENDER_PARAM_SW_SIZE, sz},
        {OF_MPV_RENDER_PARAM_SW_FORMAT, (void *)fmt},
        {OF_MPV_RENDER_PARAM_SW_STRIDE, &stride},
        {OF_MPV_RENDER_PARAM_SW_POINTER, slot_base},
        {OF_MPV_RENDER_PARAM_BLOCK_FOR_TARGET_TIME, &block},
        {OF_MPV_RENDER_PARAM_INVALID, NULL},
    };
    int rc = ws->api.render_context_render(ws->rctx, params);
    if (rc < 0 && !ws->use_bgr0) {
        ws->use_bgr0 = 1;
        params[1].data = (void *)"bgr0";
        rc = ws->api.render_context_render(ws->rctx, params);
    }
    if (rc < 0) {
        return;
    }
    ws->api.render_context_report_swap(ws->rctx);

    /* Skip full-frame CPU alpha fixup when RGA/bgr0 already writes opaque 0xFF alpha */
    if (hdr->height > 0 && hdr->width > 0) {
        const uint32_t *top_row = (const uint32_t *)slot_base;
        const uint32_t *mid_row = (const uint32_t *)(slot_base + (size_t)(hdr->height / 2u) * stride);
        const int need_alpha =
            ((top_row[0] & 0xFF000000u) != 0xFF000000u) ||
            ((mid_row[hdr->width / 2u] & 0xFF000000u) != 0xFF000000u);
        if (need_alpha) {
            for (uint32_t y = 0; y < hdr->height; ++y) {
                uint32_t *row = (uint32_t *)(slot_base + (size_t)y * stride);
                for (uint32_t x = 0; x < hdr->width; ++x) {
                    row[x] |= 0xFF000000u;
                }
            }
        }
    }

    __atomic_store_n(&hdr->activeSlot, next_slot, __ATOMIC_RELEASE);
    uint64_t new_seq = hdr->frameSeq + 1u;
    __atomic_store_n(&hdr->frameSeq, new_seq, __ATOMIC_RELEASE);
    ws->last_render_ms = now;
    ctrl_printf(ws->ctrl_fd, "FRAME %llu\n", (unsigned long long)new_seq);
}

int main(void) {
    (void)prctl(PR_SET_PDEATHSIG, SIGTERM);
    (void)signal(SIGPIPE, SIG_IGN);
    (void)setlocale(LC_NUMERIC, "C");

    const char *ctrl_env = getenv("OPENFALCON_MPV_CTRL_FD");
    if (!ctrl_env || !ctrl_env[0]) {
        return 2;
    }
    int ctrl_fd = atoi(ctrl_env);
    if (ctrl_fd < 0) return 2;

    OfMpvVideoShmHeader *vshm = NULL;
    size_t vshm_bytes = 0;
    const char *vfd_env = getenv("OPENFALCON_MPV_VIDEO_SHM_FD");
    if (vfd_env && vfd_env[0]) {
        int vfd = atoi(vfd_env);
        if (vfd >= 0) {
            void *hdr_map = mmap(NULL, sizeof(OfMpvVideoShmHeader), PROT_READ | PROT_WRITE, MAP_SHARED, vfd, 0);
            if (hdr_map != MAP_FAILED) {
                OfMpvVideoShmHeader tmp;
                memcpy(&tmp, hdr_map, sizeof(tmp));
                munmap(hdr_map, sizeof(OfMpvVideoShmHeader));
                if (tmp.magic == OF_MPV_VIDEO_SHM_MAGIC &&
                    tmp.version == OF_MPV_VIDEO_SHM_VERSION &&
                    tmp.width > 0 && tmp.height > 0 && tmp.slotBytes >= tmp.width * 4u) {
                    vshm_bytes = sizeof(OfMpvVideoShmHeader) + (size_t)tmp.slotBytes * 2u;
                    void *full_map = mmap(NULL, vshm_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, vfd, 0);
                    if (full_map != MAP_FAILED) {
                        vshm = (OfMpvVideoShmHeader *)full_map;
                        /* Pre-fault both SHM slots and initialize to opaque black */
                        for (uint32_t s = 0; s < 2u; ++s) {
                            uint8_t *sbase = (uint8_t *)vshm + sizeof(OfMpvVideoShmHeader) +
                                             (size_t)s * (size_t)vshm->slotBytes;
                            for (uint32_t y = 0; y < vshm->height; ++y) {
                                uint32_t *row = (uint32_t *)(sbase + (size_t)y * (size_t)vshm->stride);
                                for (uint32_t x = 0; x < vshm->width; ++x) {
                                    row[x] = 0xFF000000u;
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    WorkerState ws;
    memset(&ws, 0, sizeof(ws));
    ws.ctrl_fd = ctrl_fd;
    ws.vshm = vshm;
    ws.vshm_bytes = vshm_bytes;
    ws.has_video = (vshm != NULL);
    ws.last_pos_val = -1.0;

    if (load_mpv_api(&ws.api) != 0) {
        const char *dlerr = dlerror();
        ctrl_printf(ctrl_fd, "ERR dlopen libmpv failed: %s\n", dlerr ? dlerr : "unknown");
        if (vshm) munmap(vshm, vshm_bytes);
        return 3;
    }

    ws.mpv = ws.api.create();
    if (!ws.mpv) {
        ctrl_printf(ctrl_fd, "ERR mpv_create failed\n");
        if (vshm) munmap(vshm, vshm_bytes);
        return 4;
    }

    ws.api.set_option_string(ws.mpv, "config", "no");
    ws.api.set_option_string(ws.mpv, "terminal", "no");
    ws.api.set_option_string(ws.mpv, "msg-level", "all=no");
    ws.api.set_option_string(ws.mpv, "osc", "no");
    ws.api.set_option_string(ws.mpv, "osd-level", "0");
    ws.api.set_option_string(ws.mpv, "input-default-bindings", "no");
    ws.api.set_option_string(ws.mpv, "input-vo-keyboard", "no");
    ws.api.set_option_string(ws.mpv, "sub-auto", "no");
    ws.api.set_option_string(ws.mpv, "keep-open", "no");
    ws.api.set_option_string(ws.mpv, "idle", "yes");
    ws.api.set_option_string(ws.mpv, "ao", "alsa");
    ws.api.set_option_string(ws.mpv, "audio-samplerate", "48000");
    ws.api.set_option_string(ws.mpv, "audio-channels", "stereo");
    ws.api.set_option_string(ws.mpv, "audio-format", "s16");
    ws.api.set_option_string(ws.mpv, "audio-pitch-correction", "yes");
    ws.api.set_option_string(ws.mpv, "cache", "yes");
    ws.api.set_option_string(ws.mpv, "demuxer-max-bytes", "8MiB");
    ws.api.set_option_string(ws.mpv, "demuxer-max-back-bytes", "2MiB");
    {
        const char *ua = "Mozilla/5.0 (Linux; aarch64) OpenFalcon/1.0";
        const char *env_hdrs = getenv("OF_VIDEO_HEADERS");
        char custom_ua[1024];
        char custom_ref[1024];
        char header_fields[4096];
        custom_ua[0] = '\0';
        custom_ref[0] = '\0';
        header_fields[0] = '\0';
        size_t hf_len = 0;
        if (env_hdrs && *env_hdrs) {
            const char *line = env_hdrs;
            while (*line) {
                const char *nl = strchr(line, '\n');
                size_t len = nl ? (size_t)(nl - line) : strlen(line);
                const char *colon = (const char *)memchr(line, ':', len);
                if (colon && colon > line) {
                    size_t klen = (size_t)(colon - line);
                    const char *val = colon + 1;
                    size_t vlen = len - klen - 1;
                    while (vlen > 0 && (*val == ' ' || *val == '\t')) { ++val; --vlen; }
                    if (klen == 10 && strncasecmp(line, "User-Agent", 10) == 0 && vlen > 0) {
                        if (vlen >= sizeof(custom_ua)) vlen = sizeof(custom_ua) - 1;
                        memcpy(custom_ua, val, vlen);
                        custom_ua[vlen] = '\0';
                        ua = custom_ua;
                    } else if (klen == 7 && strncasecmp(line, "Referer", 7) == 0 && vlen > 0) {
                        if (vlen >= sizeof(custom_ref)) vlen = sizeof(custom_ref) - 1;
                        memcpy(custom_ref, val, vlen);
                        custom_ref[vlen] = '\0';
                    } else if (vlen > 0 && hf_len + len + 4 < sizeof(header_fields)) {
                        if (hf_len > 0) header_fields[hf_len++] = ',';
                        memcpy(header_fields + hf_len, line, len);
                        hf_len += len;
                        header_fields[hf_len] = '\0';
                    }
                }
                line = nl ? (nl + 1) : (line + len);
            }
        }
        ws.api.set_option_string(ws.mpv, "user-agent", ua);
        if (custom_ref[0] != '\0') {
            ws.api.set_option_string(ws.mpv, "referrer", custom_ref);
        }
        if (hf_len > 0) {
            ws.api.set_option_string(ws.mpv, "http-header-fields", header_fields);
        }
    }

    if (ws.has_video) {
        const int has_mpp = (access("/dev/mpp_service", R_OK | W_OK) == 0);
        const int has_rga = (access("/dev/rga", R_OK | W_OK) == 0) &&
                            (access("/usr/lib/librga.so.2", R_OK) == 0 ||
                             access("/lib/librga.so.2", R_OK) == 0 ||
                             access("/usr/lib/aarch64-linux-gnu/librga.so.2", R_OK) == 0);
        /* mpv 0.35.1 vd_lavc.c matches --hwdec literally (no comma-separated lists). */
        const char *hwdec_mode = has_mpp ? (has_rga ? "rkmpp" : "rkmpp-copy") : "auto-copy";
        ws.api.set_option_string(ws.mpv, "vo", "libmpv");
        ws.api.set_option_string(ws.mpv, "hwdec", hwdec_mode);
        ws.api.set_option_string(ws.mpv, "sws-scaler", "fast-bilinear");
        ws.api.set_option_string(ws.mpv, "sws-fast", "yes");
        ws.api.set_option_string(ws.mpv, "vd-lavc-threads", "2");
        ws.api.set_option_string(ws.mpv, "video-timing-offset", "0");
    } else {
        ws.api.set_option_string(ws.mpv, "vid", "no");
        ws.api.set_option_string(ws.mpv, "vo", "null");
    }

    int init_rc = ws.api.initialize(ws.mpv);
    if (init_rc < 0) {
        ctrl_printf(ctrl_fd, "ERR mpv_initialize failed: %s\n", ws.api.error_string(init_rc));
        ws.api.terminate_destroy(ws.mpv);
        if (vshm) munmap(vshm, vshm_bytes);
        return 5;
    }

    int wake_pipe[2] = {-1, -1};
    int render_pipe[2] = {-1, -1};
    if (pipe2(wake_pipe, O_CLOEXEC | O_NONBLOCK) != 0) {
        ws.api.terminate_destroy(ws.mpv);
        if (vshm) munmap(vshm, vshm_bytes);
        return 6;
    }
    ws.api.set_wakeup_callback(ws.mpv, signal_pipe_cb, (void *)(intptr_t)wake_pipe[1]);

    if (ws.has_video) {
        mpv_render_param rparams[] = {
            {OF_MPV_RENDER_PARAM_API_TYPE, (void *)"sw"},
            {OF_MPV_RENDER_PARAM_INVALID, NULL},
        };
        int rrc = ws.api.render_context_create(&ws.rctx, ws.mpv, rparams);
        if (rrc < 0 || !ws.rctx) {
            ctrl_printf(ctrl_fd, "ERR mpv_render_context_create failed: %s\n", ws.api.error_string(rrc));
            close(wake_pipe[0]);
            close(wake_pipe[1]);
            ws.api.terminate_destroy(ws.mpv);
            munmap(vshm, vshm_bytes);
            return 7;
        }
        if (pipe2(render_pipe, O_CLOEXEC | O_NONBLOCK) != 0) {
            ws.api.render_context_free(ws.rctx);
            close(wake_pipe[0]);
            close(wake_pipe[1]);
            ws.api.terminate_destroy(ws.mpv);
            munmap(vshm, vshm_bytes);
            return 7;
        }
        ws.api.render_context_set_update_callback(
            ws.rctx, signal_pipe_cb, (void *)(intptr_t)render_pipe[1]);
    }

    ws.api.observe_property(ws.mpv, 1, "duration", OF_MPV_FORMAT_DOUBLE);
    ws.api.observe_property(ws.mpv, 2, "time-pos", OF_MPV_FORMAT_DOUBLE);
    ws.api.observe_property(ws.mpv, 5, "video-params/w", OF_MPV_FORMAT_INT64);
    ws.api.observe_property(ws.mpv, 6, "video-params/h", OF_MPV_FORMAT_INT64);

    set_nonblock(ctrl_fd);
    ctrl_printf(ctrl_fd, "READY\n");

    char cmd_buf[4096];
    size_t cmd_len = 0;

    while (!ws.quit) {
        struct pollfd pfds[3];
        nfds_t nfds = 2;
        pfds[0].fd = ctrl_fd;
        pfds[0].events = POLLIN;
        pfds[0].revents = 0;
        pfds[1].fd = wake_pipe[0];
        pfds[1].events = POLLIN;
        pfds[1].revents = 0;
        if (render_pipe[0] >= 0) {
            pfds[2].fd = render_pipe[0];
            pfds[2].events = POLLIN;
            pfds[2].revents = 0;
            nfds = 3;
        }

        int timeout_ms = 200;
        if (ws.render_dirty) {
            int64_t elapsed = now_monotonic_ms() - ws.last_render_ms;
            if (elapsed >= OF_MPV_MIN_FRAME_INTERVAL_MS) {
                timeout_ms = 0;
            } else {
                timeout_ms = (int)(OF_MPV_MIN_FRAME_INTERVAL_MS - elapsed);
            }
        }

        int pr = poll(pfds, nfds, timeout_ms);
        if (pr < 0 && errno == EINTR) continue;

        if (pfds[0].revents & POLLIN) {
            for (;;) {
                if (cmd_len >= sizeof(cmd_buf) - 1) {
                    cmd_len = 0;
                }
                ssize_t n = read(ctrl_fd, cmd_buf + cmd_len, sizeof(cmd_buf) - 1 - cmd_len);
                if (n > 0) {
                    cmd_len += (size_t)n;
                    cmd_buf[cmd_len] = '\0';
                    char *start = cmd_buf;
                    for (;;) {
                        char *nl = strchr(start, '\n');
                        if (!nl) break;
                        *nl = '\0';
                        if (nl > start && nl[-1] == '\r') nl[-1] = '\0';
                        handle_ctrl_line(&ws, start);
                        start = nl + 1;
                    }
                    size_t rem = strlen(start);
                    if (rem > 0 && start != cmd_buf) {
                        memmove(cmd_buf, start, rem);
                    }
                    cmd_len = rem;
                } else if (n == 0) {
                    ws.quit = 1;
                    break;
                } else {
                    if (errno == EINTR) continue;
                    break;
                }
            }
        }
        if (pfds[0].revents & (POLLHUP | POLLERR | POLLNVAL)) {
            ws.quit = 1;
        }
        if (pfds[1].revents & POLLIN) {
            drain_pipe(wake_pipe[0]);
        }
        if (render_pipe[0] >= 0 && (pfds[2].revents & POLLIN)) {
            drain_pipe(render_pipe[0]);
            ws.render_dirty = 1;
        }

        drain_mpv_events(&ws);
        if (ws.render_dirty) {
            render_video_frame_if_ready(&ws);
        }
    }

    if (ws.rctx) {
        ws.api.render_context_set_update_callback(ws.rctx, NULL, NULL);
        ws.api.render_context_free(ws.rctx);
        ws.rctx = NULL;
    }
    if (ws.mpv) {
        ws.api.terminate_destroy(ws.mpv);
        ws.mpv = NULL;
    }
    if (render_pipe[0] >= 0) close(render_pipe[0]);
    if (render_pipe[1] >= 0) close(render_pipe[1]);
    close(wake_pipe[0]);
    close(wake_pipe[1]);
    if (vshm) munmap(vshm, vshm_bytes);
    if (ws.api.handle) dlclose(ws.api.handle);
    return 0;
}
