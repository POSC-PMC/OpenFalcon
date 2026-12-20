// SPDX-License-Identifier: MIT
#include "openfalcon/device_hal.h"
#include "device_hal_internal.h"
#include "alsa_dyn.h"
#include "openfalcon/host_audio_mixer.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <unistd.h>

namespace openfalcon {

namespace hal_internal {

int codecRawToPercentHal(int raw, const HardwareHalConfig &hal) {
    if (raw <= 0) return 0;
    if (hal.volumeCurve == VolumeCurveKind::LinearPercent) {
        int hi = std::max(1, hal.volumeRawMax);
        return std::clamp((raw * 100 + hi / 2) / hi, 1, 100);
    }
    int rMin = std::max(1, hal.volumeRawMin);
    int rMax = std::max(rMin + 1, hal.volumeRawMax);
    int span = rMax - rMin;
    if (raw < rMin) return std::clamp((raw * 10 + rMin / 2) / rMin, 1, 10);
    int clamped = std::min(raw, rMax);
    return std::clamp(1 + ((clamped - rMin) * 99 + span / 2) / span, 1, 100);
}

int percentToCodecRawHal(int pct, const HardwareHalConfig &hal) {
    pct = std::clamp(pct, 0, 100);
    if (pct == 0) return 0;
    if (hal.volumeCurve == VolumeCurveKind::LinearPercent) {
        return (pct * std::max(1, hal.volumeRawMax) + 50) / 100;
    }
    int rMin = std::max(1, hal.volumeRawMin);
    int span = std::max(1, hal.volumeRawMax - rMin);
    return rMin + ((pct - 1) * span + 49) / 99;
}

ParsedHeadSetStatus parseStockHeadSetStatusText(const std::string &raw) {
    ParsedHeadSetStatus out;
    if (raw.empty()) return out;
    out.present = true;
    size_t at1 = raw.find('@');
    if (at1 != std::string::npos) {
        out.code = std::atoi(raw.substr(0, at1).c_str());
        size_t at2 = raw.find('@', at1 + 1);
        if (at2 != std::string::npos) {
            out.payload = raw.substr(at1 + 1, at2 - at1 - 1);
        } else {
            out.payload = raw.substr(at1 + 1);
        }
    } else {
        out.code = std::atoi(raw.c_str());
    }
    return out;
}

} // namespace hal_internal

namespace {

using hal_internal::codecRawToPercentHal;
using hal_internal::isValidMacAddress;
using hal_internal::ParsedHeadSetStatus;
using hal_internal::parseStockHeadSetStatusText;
using hal_internal::percentToCodecRawHal;
using hal_internal::readSmallText;
using hal_internal::runBinaryCaptureTimeout;
using hal_internal::runBinaryWaitTimeout;

bool readMixerElementRangeAndVal(const char *mixerDev,
                                 const std::vector<std::string> &preferredNames,
                                 const char *substrMatch,
                                 long &outMin,
                                 long &outMax,
                                 long &outVal,
                                 std::string *outElemName = nullptr) {
    auto &alsa = AlsaDyn::instance();
    if (!alsa.mixerAvailable() || !mixerDev || !mixerDev[0]) return false;

    snd_mixer_t *mixer = nullptr;
    if (alsa.snd_mixer_open(&mixer, 0) < 0 || !mixer) return false;
    if (alsa.snd_mixer_attach(mixer, mixerDev) < 0 ||
        alsa.snd_mixer_selem_register(mixer, nullptr, nullptr) < 0 ||
        alsa.snd_mixer_load(mixer) < 0) {
        alsa.snd_mixer_close(mixer);
        return false;
    }

    auto tryElem = [&](snd_mixer_elem_t *elem) -> bool {
        if (!elem || !alsa.snd_mixer_selem_has_playback_volume(elem)) return false;
        long lo = 0, hi = 100, val = 0;
        if (alsa.snd_mixer_selem_get_playback_volume_range(elem, &lo, &hi) < 0 || hi <= lo) return false;
        if (alsa.snd_mixer_selem_get_playback_volume(elem, 0, &val) < 0) return false;
        outMin = lo;
        outMax = hi;
        outVal = val;
        if (outElemName) {
            const char *nm = alsa.snd_mixer_selem_get_name(elem);
            *outElemName = nm ? nm : "";
        }
        return true;
    };

    for (const auto &pref : preferredNames) {
        if (pref.empty()) continue;
        for (snd_mixer_elem_t *e = alsa.snd_mixer_first_elem(mixer); e; e = alsa.snd_mixer_elem_next(e)) {
            const char *nm = alsa.snd_mixer_selem_get_name(e);
            if (nm && pref == nm && tryElem(e)) {
                alsa.snd_mixer_close(mixer);
                return true;
            }
        }
    }

    if (substrMatch && substrMatch[0]) {
        for (snd_mixer_elem_t *e = alsa.snd_mixer_first_elem(mixer); e; e = alsa.snd_mixer_elem_next(e)) {
            const char *nm = alsa.snd_mixer_selem_get_name(e);
            if (nm && std::strstr(nm, substrMatch) != nullptr && tryElem(e)) {
                alsa.snd_mixer_close(mixer);
                return true;
            }
        }
    }

    alsa.snd_mixer_close(mixer);
    return false;
}

bool writeMixerElementVal(const char *mixerDev,
                          const std::vector<std::string> &preferredNames,
                          const char *substrMatch,
                          int targetPct,
                          bool useRawCurve,
                          const HardwareHalConfig &hal) {
    auto &alsa = AlsaDyn::instance();
    if (!alsa.mixerAvailable() || !mixerDev || !mixerDev[0]) return false;

    snd_mixer_t *mixer = nullptr;
    if (alsa.snd_mixer_open(&mixer, 0) < 0 || !mixer) return false;
    if (alsa.snd_mixer_attach(mixer, mixerDev) < 0 ||
        alsa.snd_mixer_selem_register(mixer, nullptr, nullptr) < 0 ||
        alsa.snd_mixer_load(mixer) < 0) {
        alsa.snd_mixer_close(mixer);
        return false;
    }

    auto applyElem = [&](snd_mixer_elem_t *elem) -> bool {
        if (!elem || !alsa.snd_mixer_selem_has_playback_volume(elem)) return false;
        long lo = 0, hi = 100;
        if (alsa.snd_mixer_selem_get_playback_volume_range(elem, &lo, &hi) < 0 || hi <= lo) return false;
        long targetVal = lo;
        if (useRawCurve && hal.volumeCurve == VolumeCurveKind::Rk817Db && hi >= hal.volumeRawMax) {
            targetVal = std::clamp<long>(percentToCodecRawHal(targetPct, hal), lo, hi);
        } else {
            targetVal = lo + static_cast<long>(std::llround((static_cast<double>(hi - lo) * targetPct) / 100.0));
        }
        int rc = alsa.snd_mixer_selem_set_playback_volume_all(elem, targetVal);
        if (alsa.snd_mixer_selem_has_playback_switch && alsa.snd_mixer_selem_has_playback_switch(elem)) {
            (void)alsa.snd_mixer_selem_set_playback_switch_all(elem, targetPct > 0 ? 1 : 0);
        }
        return rc >= 0;
    };

    for (const auto &pref : preferredNames) {
        if (pref.empty()) continue;
        for (snd_mixer_elem_t *e = alsa.snd_mixer_first_elem(mixer); e; e = alsa.snd_mixer_elem_next(e)) {
            const char *nm = alsa.snd_mixer_selem_get_name(e);
            if (nm && pref == nm && applyElem(e)) {
                alsa.snd_mixer_close(mixer);
                return true;
            }
        }
    }

    if (substrMatch && substrMatch[0]) {
        for (snd_mixer_elem_t *e = alsa.snd_mixer_first_elem(mixer); e; e = alsa.snd_mixer_elem_next(e)) {
            const char *nm = alsa.snd_mixer_selem_get_name(e);
            if (nm && std::strstr(nm, substrMatch) != nullptr && applyElem(e)) {
                alsa.snd_mixer_close(mixer);
                return true;
            }
        }
    }

    alsa.snd_mixer_close(mixer);
    return false;
}

snd_mixer_elem_t *findBluealsaPlaybackElem(AlsaDyn &alsa, snd_mixer_t *mixer) {
    snd_mixer_elem_t *matchDashA2dp = nullptr;
    snd_mixer_elem_t *matchA2dp = nullptr;
    snd_mixer_elem_t *matchAny = nullptr;
    for (snd_mixer_elem_t *e = alsa.snd_mixer_first_elem(mixer); e; e = alsa.snd_mixer_elem_next(e)) {
        if (!alsa.snd_mixer_selem_has_playback_volume(e)) continue;
        const char *nm = alsa.snd_mixer_selem_get_name(e);
        if (!nm) continue;
        if (!matchDashA2dp && std::strstr(nm, " - A2DP") != nullptr) {
            matchDashA2dp = e;
            break;
        }
        if (!matchA2dp && std::strstr(nm, "A2DP") != nullptr) {
            matchA2dp = e;
        }
        if (!matchAny) {
            matchAny = e;
        }
    }
    return matchDashA2dp ? matchDashA2dp : (matchA2dp ? matchA2dp : matchAny);
}

bool readBluealsaA2dpVolume(long &outMin, long &outMax, long &outVal, std::string *outElemName = nullptr) {
    auto &alsa = AlsaDyn::instance();
    if (alsa.mixerAvailable()) {
        snd_mixer_t *mixer = nullptr;
        if (alsa.snd_mixer_open(&mixer, 0) >= 0 && mixer) {
            bool ok = false;
            if (alsa.snd_mixer_attach(mixer, "bluealsa") >= 0 &&
                alsa.snd_mixer_selem_register(mixer, nullptr, nullptr) >= 0 &&
                alsa.snd_mixer_load(mixer) >= 0) {
                if (snd_mixer_elem_t *elem = findBluealsaPlaybackElem(alsa, mixer)) {
                    long lo = 0, hi = 127, val = 0;
                    if (alsa.snd_mixer_selem_get_playback_volume_range(elem, &lo, &hi) >= 0 &&
                        hi > lo &&
                        alsa.snd_mixer_selem_get_playback_volume(elem, 0, &val) >= 0) {
                        outMin = lo;
                        outMax = hi;
                        outVal = val;
                        if (outElemName) {
                            const char *nm = alsa.snd_mixer_selem_get_name(elem);
                            *outElemName = nm ? nm : "";
                        }
                        ok = true;
                    }
                }
            }
            alsa.snd_mixer_close(mixer);
            if (ok) return true;
        }
    }

    // Bounded non-shell fallback via execv (zero `/bin/sh` popen overhead)
    char *const argv[] = {
        const_cast<char *>("amixer"),
        const_cast<char *>("-D"),
        const_cast<char *>("bluealsa"),
        const_cast<char *>("contents"),
        nullptr
    };
    std::string out = runBinaryCaptureTimeout("/usr/bin/amixer", argv, 350);
    if (out.empty()) return false;
    size_t pos = out.find("A2DP Playback Volume");
    if (pos == std::string::npos) return false;
    size_t lineStart = out.rfind('\n', pos);
    lineStart = (lineStart == std::string::npos) ? 0 : lineStart + 1;
    if (outElemName) {
        size_t nameQuote1 = out.find("name='", lineStart);
        if (nameQuote1 != std::string::npos && nameQuote1 < pos) {
            nameQuote1 += 6;
            *outElemName = out.substr(nameQuote1, pos - nameQuote1);
            if (outElemName->size() >= 3 && outElemName->substr(outElemName->size() - 3) == " - ") {
                outElemName->resize(outElemName->size() - 3);
            }
        }
    }
    long lo = 0, hi = 127, val = 0;
    size_t minPos = out.find("min=", pos);
    size_t maxPos = out.find("max=", pos);
    size_t valPos = out.find(": values=", pos);
    if (minPos != std::string::npos) lo = std::atol(out.c_str() + minPos + 4);
    if (maxPos != std::string::npos) hi = std::atol(out.c_str() + maxPos + 4);
    if (valPos != std::string::npos) {
        val = std::atol(out.c_str() + valPos + 9);
        outMin = lo;
        outMax = hi;
        outVal = val;
        return hi > lo;
    }
    return false;
}

bool writeBluealsaA2dpVolume(int targetPct) {
    targetPct = std::clamp(targetPct, 0, 100);
    auto &alsa = AlsaDyn::instance();
    if (alsa.mixerAvailable()) {
        snd_mixer_t *mixer = nullptr;
        if (alsa.snd_mixer_open(&mixer, 0) >= 0 && mixer) {
            bool ok = false;
            if (alsa.snd_mixer_attach(mixer, "bluealsa") >= 0 &&
                alsa.snd_mixer_selem_register(mixer, nullptr, nullptr) >= 0 &&
                alsa.snd_mixer_load(mixer) >= 0) {
                if (snd_mixer_elem_t *elem = findBluealsaPlaybackElem(alsa, mixer)) {
                    long lo = 0, hi = 127;
                    if (alsa.snd_mixer_selem_get_playback_volume_range(elem, &lo, &hi) >= 0 && hi > lo) {
                        long targetVal = lo + static_cast<long>(std::llround(
                                                  (static_cast<double>(hi - lo) * targetPct) / 100.0));
                        int rc = alsa.snd_mixer_selem_set_playback_volume_all(elem, targetVal);
                        if (alsa.snd_mixer_selem_has_playback_switch &&
                            alsa.snd_mixer_selem_has_playback_switch(elem)) {
                            (void)alsa.snd_mixer_selem_set_playback_switch_all(elem, targetPct > 0 ? 1 : 0);
                        }
                        ok = (rc >= 0);
                    }
                }
            }
            alsa.snd_mixer_close(mixer);
            if (ok) return true;
        }
    }

    char *const listArgv[] = {
        const_cast<char *>("amixer"),
        const_cast<char *>("-D"),
        const_cast<char *>("bluealsa"),
        const_cast<char *>("controls"),
        nullptr
    };
    std::string ctls = runBinaryCaptureTimeout("/usr/bin/amixer", listArgv, 350);
    int volNumid = -1;
    int swNumid = -1;
    size_t pos = 0;
    while (pos < ctls.size()) {
        size_t nl = ctls.find('\n', pos);
        if (nl == std::string::npos) nl = ctls.size();
        std::string line = ctls.substr(pos, nl - pos);
        if (line.find("A2DP Playback Volume") != std::string::npos && volNumid < 0) {
            size_t np = line.find("numid=");
            if (np != std::string::npos) volNumid = std::atoi(line.c_str() + np + 6);
        } else if (line.find("A2DP Playback Switch") != std::string::npos && swNumid < 0) {
            size_t np = line.find("numid=");
            if (np != std::string::npos) swNumid = std::atoi(line.c_str() + np + 6);
        }
        pos = nl + 1;
    }
    if (swNumid > 0) {
        std::string numArg = "numid=" + std::to_string(swNumid);
        char *const swArgv[] = {
            const_cast<char *>("amixer"),
            const_cast<char *>("-D"),
            const_cast<char *>("bluealsa"),
            const_cast<char *>("-q"),
            const_cast<char *>("cset"),
            const_cast<char *>(numArg.c_str()),
            const_cast<char *>((targetPct > 0) ? "on" : "off"),
            nullptr
        };
        (void)runBinaryWaitTimeout("/usr/bin/amixer", swArgv, 350);
    }
    if (volNumid > 0) {
        std::string numArg = "numid=" + std::to_string(volNumid);
        std::string pctArg = std::to_string(targetPct) + "%";
        char *const volArgv[] = {
            const_cast<char *>("amixer"),
            const_cast<char *>("-D"),
            const_cast<char *>("bluealsa"),
            const_cast<char *>("-q"),
            const_cast<char *>("cset"),
            const_cast<char *>(numArg.c_str()),
            const_cast<char *>(pctArg.c_str()),
            nullptr
        };
        return runBinaryWaitTimeout("/usr/bin/amixer", volArgv, 350);
    }
    return false;
}

std::string parseCapturePcmFromAsoundConf() {
    std::ifstream ifs("/etc/asound.conf", std::ios::binary);
    if (!ifs.is_open()) return {};
    std::string line;
    while (std::getline(ifs, line)) {
        size_t commentPos = line.find('#');
        if (commentPos != std::string::npos) line.resize(commentPos);
        size_t pos = line.find("capture.pcm");
        if (pos == std::string::npos) continue;
        size_t q1 = line.find('"', pos + 11);
        if (q1 == std::string::npos) continue;
        size_t q2 = line.find('"', q1 + 1);
        if (q2 != std::string::npos && q2 > q1 + 1) {
            return line.substr(q1 + 1, q2 - q1 - 1);
        }
    }
    return {};
}

std::string parseCapturePcmFromProcAsound() {
    std::ifstream ifs("/proc/asound/pcm", std::ios::binary);
    if (!ifs.is_open()) return {};
    std::string line;
    while (std::getline(ifs, line)) {
        if (line.find(": capture ") == std::string::npos) continue;
        int card = -1, dev = -1;
        if (std::sscanf(line.c_str(), "%d-%d:", &card, &dev) == 2 && card >= 0 && dev >= 0) {
            return "plughw:" + std::to_string(card) + "," + std::to_string(dev);
        }
    }
    return {};
}

} // namespace

const char *audioOutputKindToString(AudioOutputKind kind) {
    switch (kind) {
        case AudioOutputKind::BluetoothA2dp:     return "bluetooth";
        case AudioOutputKind::UsbDigitalHeadset: return "usb_headset";
        case AudioOutputKind::AnalogHeadset:     return "analog_headset";
        case AudioOutputKind::Speaker:
        default:                                 return "speaker";
    }
}

std::string probeFirstAvailableAlsaPlaybackControl(int card, const std::vector<std::string> &candidates) {
    auto &alsa = AlsaDyn::instance();
    if (!alsa.mixerAvailable() || candidates.empty()) return {};
    const std::string dev = "hw:" + std::to_string(card);
    snd_mixer_t *mixer = nullptr;
    if (alsa.snd_mixer_open(&mixer, 0) < 0 || !mixer) return {};
    std::string found;
    if (alsa.snd_mixer_attach(mixer, dev.c_str()) >= 0 &&
        alsa.snd_mixer_selem_register(mixer, nullptr, nullptr) >= 0 &&
        alsa.snd_mixer_load(mixer) >= 0) {
        for (const auto &cand : candidates) {
            if (cand.empty()) continue;
            for (snd_mixer_elem_t *e = alsa.snd_mixer_first_elem(mixer); e; e = alsa.snd_mixer_elem_next(e)) {
                if (!alsa.snd_mixer_selem_has_playback_volume(e)) continue;
                const char *nm = alsa.snd_mixer_selem_get_name(e);
                if (nm && cand == nm) {
                    found = cand;
                    break;
                }
            }
            if (!found.empty()) break;
        }
    }
    alsa.snd_mixer_close(mixer);
    return found;
}

bool DeviceHalHub::hasPcmSpeakerInAsoundConf() const {
    std::string conf = readSmallText("/etc/asound.conf");
    return conf.find("pcm.speaker") != std::string::npos;
}

std::string DeviceHalHub::probeBluealsaDeviceName(const std::string &mac) const {
    long lo = 0, hi = 0, val = 0;
    std::string elemName;
    if (readBluealsaA2dpVolume(lo, hi, val, &elemName) && !elemName.empty()) {
        size_t pos = elemName.find(" - A2DP");
        if (pos != std::string::npos && pos > 0) {
            return elemName.substr(0, pos);
        }
        pos = elemName.find(" Playback Volume");
        if (pos != std::string::npos && pos > 0) {
            return elemName.substr(0, pos);
        }
        return elemName;
    }
    if (mac.size() >= 17) {
        return std::string("蓝牙耳机 (") + mac.substr(12) + ")";
    }
    return "蓝牙耳机";
}

AudioRouteState DeviceHalHub::probeAudioRouteLocked() {
    AudioRouteState st;
    const std::string speakerPcm = hasPcmSpeakerInAsoundConf() ? "speaker" : "default";

    const ParsedHeadSetStatus hs = parseStockHeadSetStatusText(readSmallText("/tmp/headSetStatus"));
    const bool hasHeadSetFile = hs.present;
    const int code = hs.code;
    const std::string &payload = hs.payload;

    bool btFound = false;
    std::string btMac;
    if (code == 4 && isValidMacAddress(payload)) {
        btFound = true;
        btMac = payload;
    } else if (!hasHeadSetFile &&
               ::access("/sys/class/bluetooth/hci0", F_OK) == 0 &&
               ::access("/usr/bin/bluealsa-aplay", X_OK) == 0) {
        // Only fall back to bounded bluealsa-aplay capture when /tmp/headSetStatus is absent.
        char *const argv[] = {
            const_cast<char *>("bluealsa-aplay"),
            const_cast<char *>("-L"),
            nullptr
        };
        std::string btOut = runBinaryCaptureTimeout("/usr/bin/bluealsa-aplay", argv, 350);
        size_t pos = 0;
        while ((pos = btOut.find("DEV=", pos)) != std::string::npos) {
            pos += 4;
            if (pos + 17 <= btOut.size()) {
                std::string mac = btOut.substr(pos, 17);
                size_t lineEnd = btOut.find('\n', pos);
                std::string lineRest = (lineEnd == std::string::npos)
                                           ? btOut.substr(pos)
                                           : btOut.substr(pos, lineEnd - pos);
                if (isValidMacAddress(mac) && lineRest.find("PROFILE=a2dp") != std::string::npos) {
                    btFound = true;
                    btMac = mac;
                    break;
                }
            }
        }
    }

    if (!btFound) {
        mManualSpeakerOverride = false;
        mPendingOpenFalconSpeakerOverride = false;
    } else if (hasHeadSetFile && (code != mLastHeadSetFileCode || payload != mLastHeadSetFileMac)) {
        if (code == 4 && isValidMacAddress(payload)) {
            if (!mPendingOpenFalconSpeakerOverride) {
                mManualSpeakerOverride = false;
            }
        } else if (code == 0) {
            mPendingOpenFalconSpeakerOverride = false;
            if (mLastHeadSetFileCode == 4) {
                mManualSpeakerOverride = true;
            }
        }
    }

    mLastHeadSetFileCode = hasHeadSetFile ? code : -1;
    mLastHeadSetFileMac = payload;

    st.manualSpeakerOverride = mManualSpeakerOverride;
    if (btFound) {
        st.btConnected = true;
        st.btMac = btMac;
        st.deviceName = probeBluealsaDeviceName(btMac);
        if (!mManualSpeakerOverride) {
            st.kind = AudioOutputKind::BluetoothA2dp;
            st.alsaPcm = "bluealsa:PROFILE=a2dp,DEV=" + btMac;
            return st;
        }
    } else if (code == 2 || (code > 0 && ::access("/proc/asound/card2", F_OK) == 0)) {
        if (!mManualSpeakerOverride) {
            st.kind = AudioOutputKind::UsbDigitalHeadset;
            st.alsaPcm = "tc_digital";
            st.deviceName = "Type-C 数字耳机";
            return st;
        }
    } else if (code == 1 || code == 3) {
        if (!mManualSpeakerOverride) {
            st.kind = AudioOutputKind::AnalogHeadset;
            st.alsaPcm = "tc_analog";
            st.deviceName = "有线耳机";
            return st;
        }
    }

    st.kind = AudioOutputKind::Speaker;
    st.alsaPcm = speakerPcm;
    if (!st.btConnected) {
        st.deviceName = "扬声器";
    }
    return st;
}

std::string DeviceHalHub::resolveAlsaCapturePcmForProfile(const RuntimePlatformProfile &prof) {
    if (!prof.hal.alsaCapturePcm.empty()) {
        return prof.hal.alsaCapturePcm;
    }
    std::string fromAsound = parseCapturePcmFromAsoundConf();
    if (!fromAsound.empty()) return fromAsound;
    return parseCapturePcmFromProcAsound();
}

std::string DeviceHalHub::resolveAlsaCapturePcm() const {
    RuntimePlatformProfile profCopy;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        profCopy = mProfile;
    }
    return resolveAlsaCapturePcmForProfile(profCopy);
}

void DeviceHalHub::writeDynamicAsoundConf(const std::string &alsaPcm) const {
    if (alsaPcm.empty()) return;
    std::string body = "# Auto-generated by OpenFalcon DeviceHalHub\n";
    if (::access("/usr/share/alsa/alsa.conf", R_OK) == 0) {
        body += "</usr/share/alsa/alsa.conf>\n";
    }
    if (::access("/etc/asound.conf", R_OK) == 0) {
        body += "</etc/asound.conf>\n";
    }
    if (::access("/etc/alsa/conf.d/20-bluealsa.conf", R_OK) == 0) {
        body += "</etc/alsa/conf.d/20-bluealsa.conf>\n";
    }
    const std::string capPcm = resolveAlsaCapturePcm();
    if (!capPcm.empty()) {
        body += "pcm.!default {\n"
                "    type asym\n"
                "    playback.pcm \"" + alsaPcm + "\"\n"
                "    capture.pcm \"" + capPcm + "\"\n"
                "}\n";
    } else {
        body += "pcm.!default {\n"
                "    type plug\n"
                "    slave.pcm \"" + alsaPcm + "\"\n"
                "}\n";
    }

    const char *tmpPath = "/tmp/openfalcon_asound.conf.tmp";
    const char *dstPath = "/tmp/openfalcon_asound.conf";
    FILE *fp = std::fopen(tmpPath, "wb");
    if (!fp) return;
    std::fwrite(body.data(), 1, body.size(), fp);
    std::fclose(fp);
    (void)::rename(tmpPath, dstPath);
}

void DeviceHalHub::refreshAudioRoute(bool triggerCallbacks) {
    AudioRouteState prev;
    AudioRouteState curr;
    RouteChangedCallback cb;
    bool changed = false;
    bool hwDisconnect = false;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        prev = mRoute;
        curr = probeAudioRouteLocked();
        if (curr.kind != prev.kind ||
            curr.alsaPcm != prev.alsaPcm ||
            curr.btMac != prev.btMac ||
            curr.btConnected != prev.btConnected ||
            curr.manualSpeakerOverride != prev.manualSpeakerOverride) {
            changed = true;
            hwDisconnect = (prev.kind != AudioOutputKind::Speaker &&
                            curr.kind == AudioOutputKind::Speaker &&
                            !curr.manualSpeakerOverride);
        }
        mRoute = curr;
        cb = mRouteChangedCb;
        mLastBtProbeMs = 0;
    }
    if (changed) {
        writeDynamicAsoundConf(curr.alsaPcm);
        if (curr.kind != AudioOutputKind::BluetoothA2dp) {
            HostAudioMixer::instance().setMasterGain(1.0);
        }
        std::fprintf(stderr, "[OpenFalcon/HAL] Audio route changed: %s -> %s (pcm='%s', dev='%s', hwDisconnect=%d)\n",
                     audioOutputKindToString(prev.kind),
                     audioOutputKindToString(curr.kind),
                     curr.alsaPcm.c_str(),
                     curr.deviceName.c_str(),
                     hwDisconnect ? 1 : 0);
        if (triggerCallbacks && cb) {
            cb(prev, curr, hwDisconnect);
        }
    }
}

AudioRouteState DeviceHalHub::currentAudioRoute() const {
    std::lock_guard<std::mutex> lk(mMutex);
    return mRoute;
}

bool DeviceHalHub::setManualSpeakerOverride(bool forceSpeaker) {
    {
        std::lock_guard<std::mutex> lk(mMutex);
        mManualSpeakerOverride = forceSpeaker;
        mPendingOpenFalconSpeakerOverride = forceSpeaker;
    }
    refreshAudioRoute(/*triggerCallbacks=*/true);

    AudioRouteState routeCopy;
    StockRouteSyncCallback syncCb;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        routeCopy = mRoute;
        syncCb = mStockRouteSyncCb;
    }
    if (syncCb && (routeCopy.btConnected || forceSpeaker)) {
        if (forceSpeaker) {
            syncCb(0, std::string(), std::string());
        } else {
            syncCb(4, routeCopy.btMac, routeCopy.deviceName);
        }
    }
    return true;
}

int DeviceHalHub::getVolumePercent() const {
    AudioRouteState route;
    HardwareHalConfig hal;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        route = mRoute;
        hal = mProfile.hal;
    }

    if (route.kind == AudioOutputKind::BluetoothA2dp) {
        long lo = 0, hi = 127, val = 0;
        if (readBluealsaA2dpVolume(lo, hi, val) && hi > lo) {
            int pct = std::clamp(static_cast<int>(std::llround((static_cast<double>(val - lo) * 100.0) / static_cast<double>(hi - lo))), 0, 100);
            mCachedBtVolumePct = pct;
            return pct;
        }
        return mCachedBtVolumePct;
    }

    std::vector<std::string> ctrls;
    if (!hal.alsaVolumeControl.empty()) ctrls.push_back(hal.alsaVolumeControl);
    if (!hal.alsaFallbackControl.empty()) ctrls.push_back(hal.alsaFallbackControl);
    ctrls.emplace_back("Master Playback Volume");
    ctrls.emplace_back("Master");
    ctrls.emplace_back("DAC Playback Volume");
    ctrls.emplace_back("DAC");
    ctrls.emplace_back("Speaker");

    int cards[3] = {hal.alsaCard, 1, 0};
    for (int i = 0; i < 3; ++i) {
        if (i > 0 && cards[i] == hal.alsaCard) continue;
        std::string dev = "hw:" + std::to_string(cards[i]);
        long lo = 0, hi = 100, val = 0;
        std::string matchedName;
        if (readMixerElementRangeAndVal(dev.c_str(), ctrls, nullptr, lo, hi, val, &matchedName) && hi > lo) {
            int pct = 65;
            if (hal.volumeCurve == VolumeCurveKind::Rk817Db && hi >= hal.volumeRawMax) {
                pct = codecRawToPercentHal(static_cast<int>(val), hal);
            } else {
                pct = std::clamp(static_cast<int>(std::llround((static_cast<double>(val - lo) * 100.0) / static_cast<double>(hi - lo))), 0, 100);
            }
            mCachedVolumePct = pct;
            return pct;
        }
    }

    long lo = 0, hi = 255, val = 0;
    if (readMixerElementRangeAndVal("default", ctrls, nullptr, lo, hi, val) && hi > lo) {
        int pct = std::clamp(static_cast<int>(std::llround((static_cast<double>(val - lo) * 100.0) / static_cast<double>(hi - lo))), 0, 100);
        mCachedVolumePct = pct;
        return pct;
    }
    return mCachedVolumePct;
}

bool DeviceHalHub::setVolumePercent(int pct) {
    pct = std::clamp(pct, 0, 100);
    AudioRouteState route;
    HardwareHalConfig hal;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        route = mRoute;
        hal = mProfile.hal;
    }

    if (route.kind == AudioOutputKind::BluetoothA2dp) {
        mCachedBtVolumePct = pct;
        if (writeBluealsaA2dpVolume(pct)) {
            HostAudioMixer::instance().setMasterGain(1.0);
            return true;
        }
        HostAudioMixer::instance().setMasterGain(static_cast<double>(pct) / 100.0);
        return true;
    }
    HostAudioMixer::instance().setMasterGain(1.0);

    mCachedVolumePct = pct;
    std::vector<std::string> ctrls;
    if (!hal.alsaVolumeControl.empty()) ctrls.push_back(hal.alsaVolumeControl);
    if (!hal.alsaFallbackControl.empty()) ctrls.push_back(hal.alsaFallbackControl);
    ctrls.emplace_back("Master Playback Volume");
    ctrls.emplace_back("Master");
    ctrls.emplace_back("DAC Playback Volume");
    ctrls.emplace_back("DAC");
    ctrls.emplace_back("Speaker");

    int cards[3] = {hal.alsaCard, 1, 0};
    for (int i = 0; i < 3; ++i) {
        if (i > 0 && cards[i] == hal.alsaCard) continue;
        std::string dev = "hw:" + std::to_string(cards[i]);
        if (writeMixerElementVal(dev.c_str(), ctrls, nullptr, pct, true, hal)) {
            return true;
        }
    }
    return writeMixerElementVal("default", ctrls, nullptr, pct, false, hal);
}

} // namespace openfalcon
