#pragma once

#include <aidl/android/hardware/biometrics/common/BnCancellationSignal.h>
#include <aidl/android/hardware/biometrics/fingerprint/BnFingerprint.h>
#include <aidl/android/hardware/biometrics/fingerprint/BnSession.h>
#include <aidl/android/hardware/biometrics/fingerprint/ISessionCallback.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

#include "QseeFingerprint.h"

namespace aidl::android::hardware::biometrics::fingerprint {

namespace common = aidl::android::hardware::biometrics::common;
namespace keymaster = aidl::android::hardware::keymaster;

class EventCancellationSignal : public common::BnCancellationSignal {
  public:
    EventCancellationSignal();
    ~EventCancellationSignal() override;

    ndk::ScopedAStatus cancel() override;
    int fd() const { return mEventFd; }
    bool isCanceled() const { return mCanceled.load(std::memory_order_acquire); }

  private:
    int mEventFd = -1;
    std::atomic<bool> mCanceled{false};
};

class WorkerQueue {
  public:
    WorkerQueue();
    ~WorkerQueue();

    void schedule(std::function<void()> task);

  private:
    void loop();

    std::mutex mMutex;
    std::condition_variable mCv;
    std::deque<std::function<void()>> mTasks;
    bool mStop = false;
    std::thread mThread;
};

class PlanckSession : public BnSession {
  public:
    PlanckSession(int32_t sensorId, int32_t userId, std::shared_ptr<ISessionCallback> cb,
                  planck::fp::QseeFingerprint* hw, WorkerQueue* worker);
    ~PlanckSession() override;

    ndk::ScopedAStatus generateChallenge() override;
    ndk::ScopedAStatus revokeChallenge(int64_t challenge) override;
    ndk::ScopedAStatus enroll(const keymaster::HardwareAuthToken& hat,
                              std::shared_ptr<common::ICancellationSignal>* out) override;
    ndk::ScopedAStatus authenticate(int64_t operationId,
                                    std::shared_ptr<common::ICancellationSignal>* out) override;
    ndk::ScopedAStatus detectInteraction(
            std::shared_ptr<common::ICancellationSignal>* out) override;
    ndk::ScopedAStatus enumerateEnrollments() override;
    ndk::ScopedAStatus removeEnrollments(const std::vector<int32_t>& enrollmentIds) override;
    ndk::ScopedAStatus getAuthenticatorId() override;
    ndk::ScopedAStatus invalidateAuthenticatorId() override;
    ndk::ScopedAStatus resetLockout(const keymaster::HardwareAuthToken& hat) override;
    ndk::ScopedAStatus close() override;

    // UDFPS/Side-FPS context & touch callbacks (not required for dedicated capacitive sensor)
    ndk::ScopedAStatus onPointerDown(int32_t pointerId, int32_t x, int32_t y, float minor,
                                     float major) override;
    ndk::ScopedAStatus onPointerUp(int32_t pointerId) override;
    ndk::ScopedAStatus onUiReady() override;
    ndk::ScopedAStatus authenticateWithContext(
            int64_t operationId, const common::OperationContext& context,
            std::shared_ptr<common::ICancellationSignal>* out) override;
    ndk::ScopedAStatus enrollWithContext(
            const keymaster::HardwareAuthToken& hat, const common::OperationContext& context,
            std::shared_ptr<common::ICancellationSignal>* out) override;
    ndk::ScopedAStatus detectInteractionWithContext(
            const common::OperationContext& context,
            std::shared_ptr<common::ICancellationSignal>* out) override;
    ndk::ScopedAStatus onPointerDownWithContext(const PointerContext& context) override;
    ndk::ScopedAStatus onPointerUpWithContext(const PointerContext& context) override;
    ndk::ScopedAStatus onContextChanged(const common::OperationContext& context) override;
    ndk::ScopedAStatus onPointerCancelWithContext(const PointerContext& context) override;
    ndk::ScopedAStatus setIgnoreDisplayTouches(bool shouldIgnore) override;

    bool isClosed() const { return mClosed.load(std::memory_order_acquire); }
    void linkToDeath(AIBinder* binder);

  private:
    void runEnroll(std::shared_ptr<EventCancellationSignal> cancel);
    void runAuthenticate(int64_t operationId, std::shared_ptr<EventCancellationSignal> cancel);
    void runDetectInteraction(std::shared_ptr<EventCancellationSignal> cancel);

    bool checkLockoutAndNotify();
    void recordFailedAttempt();
    void clearLockout();

    int32_t mSensorId;
    int32_t mUserId;
    std::shared_ptr<ISessionCallback> mCb;
    planck::fp::QseeFingerprint* mHw;
    WorkerQueue* mWorker;
    std::atomic<bool> mClosed{false};

    std::mutex mStateMutex;
    std::set<int64_t> mActiveChallenges;
    int32_t mFailedAttempts = 0;
    std::chrono::steady_clock::time_point mTimedLockoutUntil{};
    std::shared_ptr<EventCancellationSignal> mActiveCancel;

    AIBinder_DeathRecipient* mDeathRecipient = nullptr;
};

class PlanckFingerprint : public BnFingerprint {
  public:
    PlanckFingerprint();

    bool init();

    ndk::ScopedAStatus getSensorProps(std::vector<SensorProps>* out) override;
    ndk::ScopedAStatus createSession(int32_t sensorId, int32_t userId,
                                     const std::shared_ptr<ISessionCallback>& cb,
                                     std::shared_ptr<ISession>* out) override;

  private:
    planck::fp::QseeFingerprint mHw;
    WorkerQueue mWorker;
    std::mutex mSessionMutex;
    std::shared_ptr<PlanckSession> mSession;
};

}  // namespace aidl::android::hardware::biometrics::fingerprint
