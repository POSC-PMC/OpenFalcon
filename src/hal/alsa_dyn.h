// SPDX-License-Identifier: MIT
#pragma once

#include <cerrno>
#include <cstdint>
#include <dlfcn.h>
#include <mutex>

namespace openfalcon {

// Minimal self-contained ALSA C ABI declarations so OpenFalcon works across all stock
// sysroots (even when <alsa/asoundlib.h> or libasound.so dev symlinks are absent)
// via runtime dlopen("libasound.so.2").
struct snd_pcm_t;
struct snd_pcm_sw_params_t;
struct snd_mixer_t;
struct snd_mixer_elem_t;
struct snd_mixer_selem_id_t;

using snd_pcm_sframes_t = long;
using snd_pcm_uframes_t = unsigned long;

enum snd_pcm_stream_t_of : int {
    OF_SND_PCM_STREAM_PLAYBACK = 0,
    OF_SND_PCM_STREAM_CAPTURE = 1,
};

enum snd_pcm_format_t_of : int {
    OF_SND_PCM_FORMAT_S16_LE = 2,
};

enum snd_pcm_access_t_of : int {
    OF_SND_PCM_ACCESS_RW_INTERLEAVED = 3,
};

class AlsaDyn {
public:
    static AlsaDyn &instance() {
        static AlsaDyn sInst;
        return sInst;
    }

    bool available() const {
        return mLoaded && snd_pcm_open && snd_pcm_close && snd_pcm_set_params && snd_pcm_writei;
    }

    bool mixerAvailable() const {
        return mLoaded && snd_mixer_open && snd_mixer_close && snd_mixer_attach &&
               snd_mixer_selem_register && snd_mixer_load && snd_mixer_first_elem &&
               snd_mixer_elem_next && snd_mixer_selem_get_name &&
               snd_mixer_selem_has_playback_volume &&
               snd_mixer_selem_get_playback_volume_range &&
               snd_mixer_selem_get_playback_volume &&
               snd_mixer_selem_set_playback_volume_all;
    }

    int (*snd_pcm_open)(snd_pcm_t **pcm, const char *name, int stream, int mode) = nullptr;
    int (*snd_pcm_close)(snd_pcm_t *pcm) = nullptr;
    int (*snd_pcm_set_params)(snd_pcm_t *pcm,
                              int format,
                              int access,
                              unsigned int channels,
                              unsigned int rate,
                              int soft_resample,
                              unsigned int latency) = nullptr;
    int (*snd_pcm_get_params)(snd_pcm_t *pcm,
                              snd_pcm_uframes_t *buffer_size,
                              snd_pcm_uframes_t *period_size) = nullptr;
    snd_pcm_sframes_t (*snd_pcm_writei)(snd_pcm_t *pcm, const void *buffer, snd_pcm_uframes_t size) = nullptr;
    int (*snd_pcm_recover)(snd_pcm_t *pcm, int err, int silent) = nullptr;
    int (*snd_pcm_prepare)(snd_pcm_t *pcm) = nullptr;
    int (*snd_pcm_drain)(snd_pcm_t *pcm) = nullptr;
    int (*snd_pcm_drop)(snd_pcm_t *pcm) = nullptr;
    snd_pcm_sframes_t (*snd_pcm_avail_update)(snd_pcm_t *pcm) = nullptr;
    size_t (*snd_pcm_sw_params_sizeof)() = nullptr;
    int (*snd_pcm_sw_params_current)(snd_pcm_t *pcm, snd_pcm_sw_params_t *params) = nullptr;
    int (*snd_pcm_sw_params_set_start_threshold)(snd_pcm_t *pcm,
                                                 snd_pcm_sw_params_t *params,
                                                 snd_pcm_uframes_t val) = nullptr;
    int (*snd_pcm_sw_params_set_avail_min)(snd_pcm_t *pcm,
                                           snd_pcm_sw_params_t *params,
                                           snd_pcm_uframes_t val) = nullptr;
    int (*snd_pcm_sw_params)(snd_pcm_t *pcm, snd_pcm_sw_params_t *params) = nullptr;
    const char *(*snd_strerror)(int errnum) = nullptr;
    int (*snd_config_update_free_global)(void) = nullptr;

    int (*snd_mixer_open)(snd_mixer_t **mixer, int mode) = nullptr;
    int (*snd_mixer_close)(snd_mixer_t *mixer) = nullptr;
    int (*snd_mixer_attach)(snd_mixer_t *mixer, const char *name) = nullptr;
    int (*snd_mixer_selem_register)(snd_mixer_t *mixer, void *options, void **classp) = nullptr;
    int (*snd_mixer_load)(snd_mixer_t *mixer) = nullptr;
    snd_mixer_elem_t *(*snd_mixer_first_elem)(snd_mixer_t *mixer) = nullptr;
    snd_mixer_elem_t *(*snd_mixer_elem_next)(snd_mixer_elem_t *elem) = nullptr;
    const char *(*snd_mixer_selem_get_name)(snd_mixer_elem_t *elem) = nullptr;
    int (*snd_mixer_selem_has_playback_volume)(snd_mixer_elem_t *elem) = nullptr;
    int (*snd_mixer_selem_has_playback_switch)(snd_mixer_elem_t *elem) = nullptr;
    int (*snd_mixer_selem_get_playback_volume_range)(snd_mixer_elem_t *elem, long *min, long *max) = nullptr;
    int (*snd_mixer_selem_get_playback_volume)(snd_mixer_elem_t *elem, int channel, long *value) = nullptr;
    int (*snd_mixer_selem_set_playback_volume_all)(snd_mixer_elem_t *elem, long value) = nullptr;
    int (*snd_mixer_selem_set_playback_switch_all)(snd_mixer_elem_t *elem, int value) = nullptr;

    const char *errStr(int err) const {
        if (snd_strerror) {
            const char *s = snd_strerror(err);
            if (s) return s;
        }
        return "alsa error";
    }

private:
    AlsaDyn() {
        mHandle = ::dlopen("libasound.so.2", RTLD_LAZY | RTLD_GLOBAL);
        if (!mHandle) {
            mHandle = ::dlopen("libasound.so", RTLD_LAZY | RTLD_GLOBAL);
        }
        if (!mHandle) return;

        auto load = [&](auto &fn, const char *sym) {
            fn = reinterpret_cast<std::decay_t<decltype(fn)>>(::dlsym(mHandle, sym));
        };
        load(snd_pcm_open, "snd_pcm_open");
        load(snd_pcm_close, "snd_pcm_close");
        load(snd_pcm_set_params, "snd_pcm_set_params");
        load(snd_pcm_get_params, "snd_pcm_get_params");
        load(snd_pcm_writei, "snd_pcm_writei");
        load(snd_pcm_recover, "snd_pcm_recover");
        load(snd_pcm_prepare, "snd_pcm_prepare");
        load(snd_pcm_drain, "snd_pcm_drain");
        load(snd_pcm_drop, "snd_pcm_drop");
        load(snd_pcm_avail_update, "snd_pcm_avail_update");
        load(snd_pcm_sw_params_sizeof, "snd_pcm_sw_params_sizeof");
        load(snd_pcm_sw_params_current, "snd_pcm_sw_params_current");
        load(snd_pcm_sw_params_set_start_threshold, "snd_pcm_sw_params_set_start_threshold");
        load(snd_pcm_sw_params_set_avail_min, "snd_pcm_sw_params_set_avail_min");
        load(snd_pcm_sw_params, "snd_pcm_sw_params");
        load(snd_strerror, "snd_strerror");
        load(snd_config_update_free_global, "snd_config_update_free_global");

        load(snd_mixer_open, "snd_mixer_open");
        load(snd_mixer_close, "snd_mixer_close");
        load(snd_mixer_attach, "snd_mixer_attach");
        load(snd_mixer_selem_register, "snd_mixer_selem_register");
        load(snd_mixer_load, "snd_mixer_load");
        load(snd_mixer_first_elem, "snd_mixer_first_elem");
        load(snd_mixer_elem_next, "snd_mixer_elem_next");
        load(snd_mixer_selem_get_name, "snd_mixer_selem_get_name");
        load(snd_mixer_selem_has_playback_volume, "snd_mixer_selem_has_playback_volume");
        load(snd_mixer_selem_has_playback_switch, "snd_mixer_selem_has_playback_switch");
        load(snd_mixer_selem_get_playback_volume_range, "snd_mixer_selem_get_playback_volume_range");
        load(snd_mixer_selem_get_playback_volume, "snd_mixer_selem_get_playback_volume");
        load(snd_mixer_selem_set_playback_volume_all, "snd_mixer_selem_set_playback_volume_all");
        load(snd_mixer_selem_set_playback_switch_all, "snd_mixer_selem_set_playback_switch_all");

        mLoaded = (snd_pcm_open != nullptr && snd_pcm_writei != nullptr);
    }

    ~AlsaDyn() = default;
    AlsaDyn(const AlsaDyn &) = delete;
    AlsaDyn &operator=(const AlsaDyn &) = delete;

    void *mHandle = nullptr;
    bool mLoaded = false;
};

} // namespace openfalcon
