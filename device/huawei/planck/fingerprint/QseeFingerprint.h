#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace planck::fp {

enum class CaptureResult : int32_t {
    OK = 0,
    UNSTABLE = -1,
    CAPTURE_ERROR = -2,
    WAIT_FINGER = -3,
    FINGER_MOVED = -4,
    PARTIAL_AREA = -5,
    NEEDS_REK = -66,
    NO_FINGER = -99,
    ESD = -1001,
    DIRTY = 1001,
    CANCELED = -9999,
    HW_ERROR = -9998,
};

struct EnrollStepResult {
    int32_t enroll_ret = -1;
    int32_t remaining = -1;
    int32_t fid = 0;
    bool duplicate = false;
};

struct VerifyResult {
    bool matched = false;
    int32_t fp_index = -1;
    int32_t fid = 0;
};

class QseeFingerprint {
  public:
    QseeFingerprint();
    ~QseeFingerprint();

    bool init();
    bool isReady() const { return mReady; }
    std::string taVersion() const { return mTaVersion; }
    int32_t algVersion() const { return mAlgVersion; }

    // Switch active user and load templates from hardware-encrypted QSEE SFS.
    bool selectUser(int32_t userId);

    // Sensor wake-on-event + capture. Blocks until touch or cancelFd signals.
    CaptureResult waitAndCapture(bool forEnroll, int cancelFd);

    // Capture another frame while already in sensing mode (no WOE wait).
    CaptureResult captureNextFrame(bool forEnroll, int cancelFd);

    // Non-blocking check whether the finger has been lifted from the sensor.
    bool isFingerReleased();

    // Wait until finger is lifted from sensor or cancelFd signals.
    bool waitFingerUp(int cancelFd, int timeoutMs = 8000);

    // Enrollment flow.
    bool beginEnroll(int32_t userId);
    EnrollStepResult enrollStep();
    void resetEnrollVerifyState();

    // Verification flow (after waitAndCapture(false, ...)).
    VerifyResult verifyCaptured();
    void updateTemplateAfterMatch();

    // Template management.
    std::vector<int32_t> enumerateEnrollments(int32_t userId);
    std::vector<int32_t> removeEnrollments(int32_t userId, const std::vector<int32_t>& fids);
    int64_t getAuthenticatorId(int32_t userId, bool generateNew);

    // Put sensor back to low-power WOE mode when idle.
    void enterIdle();

  private:
    bool openDeviceAndRegisterListeners();
    bool loadOrAttachTa();
    bool initElanSensor();
    bool drainInterruptedListener();

    int sendCmdLocked(uint32_t cmdId, uint32_t p1, uint32_t p2, uint8_t* rsp, uint32_t rspLen,
                      int32_t* outWord0 = nullptr);
    int32_t simpleCmdLocked(uint32_t cmdId, uint32_t p1 = 0, uint32_t p2 = 0);

    // QSEE listeners (RPMB 0x2000 + GPFS 0x7000)
    int handleRpmb(uint8_t* buf, uint32_t* outLen);
    int handleGpfs(uint8_t* buf, uint32_t* outLen);
    bool initUfsRpmbLocked();

    void clearPendingIrqsLocked();

    mutable std::mutex mLock;
    int mFd = -1;
    uint32_t mAppId = 0;
    int32_t mActiveUser = -1;
    bool mReady = false;
    std::string mTaVersion;
    int32_t mAlgVersion = 0;

    // UFS RPMB parameters
    bool mRpmbInited = false;
    uint32_t mRpmbSectors = 0;
    uint32_t mRpmbRelWr = 1;
    std::string mUfsBsgPath;
    std::string mRpmbBsgPath;

    // Reusable 504 KiB listener scratch buffer (guarded by mLock)
    std::vector<uint8_t> mListenerBuf;
};

}  // namespace planck::fp
