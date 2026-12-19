/* SPDX-License-Identifier: MIT */
#pragma once

#include "openfalcon/host_audio_mixer.h"
#include "openfalcon/mpv_worker_shm.h"

#include <cstdint>
#include <mutex>
#include <string>
#include <sys/types.h>
#include <utility>
#include <vector>

namespace openfalcon {

bool isLowRamVideoConstrainedDevice();
bool isMpvWorkerAvailable();

class MpvWorkerSession {
public:
    MpvWorkerSession() = default;
    ~MpvWorkerSession();

    MpvWorkerSession(const MpvWorkerSession &) = delete;
    MpvWorkerSession &operator=(const MpvWorkerSession &) = delete;

    bool start(const std::string &appId,
               int videoW = 0,
               int videoH = 0,
               const std::vector<std::pair<std::string, std::string>> &headers = {});
    void stop();

    bool load(const std::string &url,
              double startSec,
              bool loop,
              double rate,
              double vol0to1,
              bool muted);
    bool setPaused(bool paused);
    bool seek(double sec);
    bool setRate(double rate);
    bool setVolume(double vol0to1);
    bool setMuted(bool muted);
    bool setLoop(bool loop);

    int ctrlFd() const { return mCtrlFd; }
    pid_t pid() const { return mPid; }

    bool copyLatestVideoFrame(uint64_t &ioLastSeq,
                              std::vector<uint8_t> &outTightBgra,
                              int &outW,
                              int &outH) const;

private:
    bool sendLine(const std::string &line);

    std::mutex mWriteMtx;
    std::string mAppId;
    pid_t mPid = -1;
    int mCtrlFd = -1;
    int mAudioShmFd = -1;
    int mVideoShmFd = -1;
    OfAudioShmRing *mAudioRing = nullptr;
    OfMpvVideoShmHeader *mVideoShm = nullptr;
    size_t mVideoShmBytes = 0;
};

} // namespace openfalcon
