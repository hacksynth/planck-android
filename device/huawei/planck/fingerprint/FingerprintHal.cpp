#define LOG_TAG "PlanckFingerprintHal"

#include "FingerprintHal.h"

#include <android-base/logging.h>
#include <android/log.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#define FP_LOGI(fmt, ...) __android_log_print(ANDROID_LOG_INFO, "PlanckFP", fmt, ##__VA_ARGS__)

#include <random>

namespace aidl::android::hardware::biometrics::fingerprint {
namespace {

constexpr int32_t kSensorId = 0;
constexpr int32_t kMaxEnrollmentsPerUser = 5;
constexpr int32_t kTimedLockoutThreshold = 5;
constexpr int32_t kPermanentLockoutThreshold = 20;
constexpr int64_t kTimedLockoutDurationMs = 30000;

int64_t generateRandomChallenge() {
    int64_t val = 0;
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        (void)read(fd, &val, sizeof(val));
        close(fd);
    }
    if (val == 0) {
        std::random_device rd;
        val = (static_cast<int64_t>(rd()) << 32) | rd();
        if (val == 0) val = 1;
    }
    return val;
}

AcquiredInfo mapCaptureAcquired(planck::fp::CaptureResult r) {
    using planck::fp::CaptureResult;
    switch (r) {
        case CaptureResult::OK:
            return AcquiredInfo::GOOD;
        case CaptureResult::PARTIAL_AREA:
            return AcquiredInfo::PARTIAL;
        case CaptureResult::FINGER_MOVED:
            return AcquiredInfo::TOO_FAST;
        case CaptureResult::DIRTY:
            return AcquiredInfo::SENSOR_DIRTY;
        case CaptureResult::UNSTABLE:
        case CaptureResult::CAPTURE_ERROR:
        case CaptureResult::NEEDS_REK:
        case CaptureResult::ESD:
            return AcquiredInfo::INSUFFICIENT;
        default:
            return AcquiredInfo::UNKNOWN;
    }
}

void onClientDeath(void* cookie) {
    auto* session = static_cast<PlanckSession*>(cookie);
    if (session && !session->isClosed()) {
        LOG(WARNING) << "FingerprintService died; closing session";
        session->close();
    }
}

}  // namespace

EventCancellationSignal::EventCancellationSignal() {
    mEventFd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
}

EventCancellationSignal::~EventCancellationSignal() {
    if (mEventFd >= 0) close(mEventFd);
}

ndk::ScopedAStatus EventCancellationSignal::cancel() {
    mCanceled.store(true, std::memory_order_release);
    if (mEventFd >= 0) {
        uint64_t one = 1;
        (void)write(mEventFd, &one, sizeof(one));
    }
    return ndk::ScopedAStatus::ok();
}

WorkerQueue::WorkerQueue() : mThread(&WorkerQueue::loop, this) {}

WorkerQueue::~WorkerQueue() {
    {
        std::lock_guard<std::mutex> lock(mMutex);
        mStop = true;
    }
    mCv.notify_all();
    if (mThread.joinable()) mThread.join();
}

void WorkerQueue::schedule(std::function<void()> task) {
    {
        std::lock_guard<std::mutex> lock(mMutex);
        mTasks.push_back(std::move(task));
    }
    mCv.notify_one();
}

void WorkerQueue::loop() {
    for (;;) {
        std::function<void()> task;
        {
            std::unique_lock<std::mutex> lock(mMutex);
            mCv.wait(lock, [this] { return mStop || !mTasks.empty(); });
            if (mStop && mTasks.empty()) return;
            task = std::move(mTasks.front());
            mTasks.pop_front();
        }
        if (task) task();
    }
}

PlanckSession::PlanckSession(int32_t sensorId, int32_t userId,
                             std::shared_ptr<ISessionCallback> cb,
                             planck::fp::QseeFingerprint* hw, WorkerQueue* worker)
    : mSensorId(sensorId),
      mUserId(userId),
      mCb(std::move(cb)),
      mHw(hw),
      mWorker(worker) {
    mDeathRecipient = AIBinder_DeathRecipient_new(onClientDeath);
}

PlanckSession::~PlanckSession() {
    if (mDeathRecipient) {
        AIBinder_DeathRecipient_delete(mDeathRecipient);
    }
}

void PlanckSession::linkToDeath(AIBinder* binder) {
    if (binder && mDeathRecipient) {
        AIBinder_linkToDeath(binder, mDeathRecipient, this);
    }
}

ndk::ScopedAStatus PlanckSession::generateChallenge() {
    auto self = ref<PlanckSession>();
    mWorker->schedule([this, self] {
        int64_t challenge = generateRandomChallenge();
        {
            std::lock_guard<std::mutex> lock(mStateMutex);
            mActiveChallenges.insert(challenge);
        }
        LOG(INFO) << "generateChallenge -> " << challenge;
        mCb->onChallengeGenerated(challenge);
    });
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus PlanckSession::revokeChallenge(int64_t challenge) {
    auto self = ref<PlanckSession>();
    mWorker->schedule([this, self, challenge] {
        {
            std::lock_guard<std::mutex> lock(mStateMutex);
            mActiveChallenges.erase(challenge);
        }
        LOG(INFO) << "revokeChallenge(" << challenge << ")";
        mCb->onChallengeRevoked(challenge);
    });
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus PlanckSession::enroll(const keymaster::HardwareAuthToken& /*hat*/,
                                         std::shared_ptr<common::ICancellationSignal>* out) {
    auto cancel = ndk::SharedRefBase::make<EventCancellationSignal>();
    {
        std::lock_guard<std::mutex> lock(mStateMutex);
        mActiveCancel = cancel;
    }
    *out = cancel;

    auto self = ref<PlanckSession>();
    mWorker->schedule([this, self, cancel] { runEnroll(cancel); });
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus PlanckSession::enrollWithContext(
        const keymaster::HardwareAuthToken& hat, const common::OperationContext& /*context*/,
        std::shared_ptr<common::ICancellationSignal>* out) {
    return enroll(hat, out);
}

void PlanckSession::runEnroll(std::shared_ptr<EventCancellationSignal> cancel) {
    using planck::fp::CaptureResult;
    LOG(INFO) << "Starting enrollment for sensor " << mSensorId << " user " << mUserId;

    if (cancel->isCanceled()) {
        mCb->onError(Error::CANCELED, 0);
        return;
    }

    auto existing = mHw->enumerateEnrollments(mUserId);
    if (static_cast<int32_t>(existing.size()) >= kMaxEnrollmentsPerUser) {
        LOG(WARNING) << "No space for additional enrollment";
        mCb->onError(Error::NO_SPACE, 0);
        return;
    }

    if (!mHw->beginEnroll(mUserId)) {
        mCb->onError(Error::HW_UNAVAILABLE, 0);
        return;
    }

    for (;;) {
        if (cancel->isCanceled() || isClosed()) {
            mHw->resetEnrollVerifyState();
            mHw->enterIdle();
            mCb->onError(Error::CANCELED, 0);
            return;
        }

        CaptureResult cap = mHw->waitAndCapture(true, cancel->fd());
        if (cap == CaptureResult::CANCELED || isClosed()) {
            mHw->resetEnrollVerifyState();
            mHw->enterIdle();
            mCb->onError(Error::CANCELED, 0);
            return;
        }
        if (cap == CaptureResult::HW_ERROR) {
            mHw->enterIdle();
            mCb->onError(Error::HW_UNAVAILABLE, 0);
            return;
        }
        if (cap == CaptureResult::NO_FINGER) {
            continue;
        }
        if (cap != CaptureResult::OK) {
            AcquiredInfo info = mapCaptureAcquired(cap);
            if (info != AcquiredInfo::UNKNOWN) {
                mCb->onAcquired(info, 0);
            }
            mHw->waitFingerUp(cancel->fd());
            continue;
        }

        mCb->onAcquired(AcquiredInfo::GOOD, 0);
        auto step = mHw->enrollStep();
        LOG(INFO) << "enrollStep: ret=" << step.enroll_ret << " remain=" << step.remaining
                  << " fid=" << step.fid << " dup=" << step.duplicate;

        if (step.enroll_ret == 0 && step.fid != 0 && step.remaining >= 0) {
            if (step.remaining == 0) {
                // Update authenticatorId before reporting completion.
                (void)mHw->getAuthenticatorId(mUserId, true);
                mCb->onEnrollmentProgress(step.fid, 0);
                mHw->waitFingerUp(cancel->fd(), 3000);
                mHw->enterIdle();
                LOG(INFO) << "Enrollment succeeded: fid=" << step.fid;
                return;
            }
            mCb->onEnrollmentProgress(step.fid, step.remaining);
        } else {
            mCb->onAcquired(AcquiredInfo::INSUFFICIENT, 0);
        }

        mHw->waitFingerUp(cancel->fd());
    }
}

ndk::ScopedAStatus PlanckSession::authenticate(int64_t operationId,
                                               std::shared_ptr<common::ICancellationSignal>* out) {
    auto cancel = ndk::SharedRefBase::make<EventCancellationSignal>();
    {
        std::lock_guard<std::mutex> lock(mStateMutex);
        mActiveCancel = cancel;
    }
    *out = cancel;

    auto self = ref<PlanckSession>();
    mWorker->schedule([this, self, operationId, cancel] { runAuthenticate(operationId, cancel); });
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus PlanckSession::authenticateWithContext(
        int64_t operationId, const common::OperationContext& /*context*/,
        std::shared_ptr<common::ICancellationSignal>* out) {
    return authenticate(operationId, out);
}

bool PlanckSession::checkLockoutAndNotify() {
    int64_t remMs = 0;
    bool permanent = false;
    {
        std::lock_guard<std::mutex> lock(mStateMutex);
        if (mFailedAttempts >= kPermanentLockoutThreshold) {
            permanent = true;
        } else {
            auto now = std::chrono::steady_clock::now();
            if (now < mTimedLockoutUntil) {
                remMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                mTimedLockoutUntil - now)
                                .count();
            }
        }
    }
    if (permanent) {
        FP_LOGI("lockout: permanent");
        mCb->onLockoutPermanent();
        return true;
    }
    if (remMs > 0) {
        FP_LOGI("lockout: timed %lld ms", static_cast<long long>(remMs));
        mCb->onLockoutTimed(remMs);
        auto cb = mCb;
        auto self = ref<PlanckSession>();
        std::thread([this, self, cb, remMs]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(remMs + 50));
            if (isClosed()) return;
            bool shouldClear = false;
            {
                std::lock_guard<std::mutex> lock(mStateMutex);
                if (mFailedAttempts < kPermanentLockoutThreshold &&
                    mTimedLockoutUntil != std::chrono::steady_clock::time_point{} &&
                    std::chrono::steady_clock::now() >= mTimedLockoutUntil) {
                    mTimedLockoutUntil = {};
                    shouldClear = true;
                }
            }
            if (shouldClear) {
                FP_LOGI("lockout: timer expired -> onLockoutCleared()");
                cb->onLockoutCleared();
            }
        }).detach();
        return true;
    }
    return false;
}

void PlanckSession::recordFailedAttempt() {
    std::lock_guard<std::mutex> lock(mStateMutex);
    mFailedAttempts++;
    if (mFailedAttempts >= kPermanentLockoutThreshold) {
        return;
    }
    if (mFailedAttempts % kTimedLockoutThreshold == 0) {
        mTimedLockoutUntil = std::chrono::steady_clock::now() +
                             std::chrono::milliseconds(kTimedLockoutDurationMs);
    }
}

void PlanckSession::clearLockout() {
    std::lock_guard<std::mutex> lock(mStateMutex);
    mFailedAttempts = 0;
    mTimedLockoutUntil = {};
}

void PlanckSession::runAuthenticate(int64_t /*operationId*/,
                                    std::shared_ptr<EventCancellationSignal> cancel) {
    using planck::fp::CaptureResult;
    FP_LOGI("runAuthenticate START user=%d", mUserId);

    if (cancel->isCanceled()) {
        mCb->onError(Error::CANCELED, 0);
        return;
    }

    // If currently in timed lockout, wait out the remaining window (cancelable)
    // instead of immediately bouncing onLockoutTimed in a tight loop.
    {
        int64_t waitMs = 0;
        {
            std::lock_guard<std::mutex> lock(mStateMutex);
            if (mFailedAttempts >= kPermanentLockoutThreshold) {
                mCb->onLockoutPermanent();
                return;
            }
            auto now = std::chrono::steady_clock::now();
            if (now < mTimedLockoutUntil) {
                waitMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 mTimedLockoutUntil - now)
                                 .count();
            }
        }
        if (waitMs > 0) {
            pollfd p{cancel->fd(), POLLIN, 0};
            int pr = poll(&p, 1, static_cast<int>(waitMs));
            if (pr > 0 || cancel->isCanceled() || isClosed()) {
                mCb->onError(Error::CANCELED, 0);
                return;
            }
            {
                std::lock_guard<std::mutex> lock(mStateMutex);
                mTimedLockoutUntil = {};
            }
            mCb->onLockoutCleared();
        }
    }

    mHw->selectUser(mUserId);

    for (;;) {
        if (cancel->isCanceled() || isClosed()) {
            mHw->enterIdle();
            mCb->onError(Error::CANCELED, 0);
            return;
        }

        if (checkLockoutAndNotify()) {
            mHw->enterIdle();
            return;
        }

        mHw->resetEnrollVerifyState();
        CaptureResult cap = mHw->waitAndCapture(false, cancel->fd());
        if (cap == CaptureResult::CANCELED || isClosed()) {
            mHw->enterIdle();
            mCb->onError(Error::CANCELED, 0);
            return;
        }
        if (cap == CaptureResult::HW_ERROR) {
            mHw->enterIdle();
            mCb->onError(Error::HW_UNAVAILABLE, 0);
            return;
        }
        if (cap == CaptureResult::NO_FINGER) {
            continue;
        }
        if (cap != CaptureResult::OK) {
            AcquiredInfo info = mapCaptureAcquired(cap);
            if (info != AcquiredInfo::UNKNOWN) {
                mCb->onAcquired(info, 0);
            }
            mHw->waitFingerUp(cancel->fd());
            continue;
        }

        // Try up to 4 frames on a single press while the finger stays down.
        // Side-mounted capacitive sensors often trigger WOE before the fingertip
        // has settled flat; retrying 2-3 fresh frames avoids false rejections.
        planck::fp::VerifyResult vr{};
        for (int attempt = 0; attempt < 4; ++attempt) {
            if (attempt > 0) {
                pollfd p{cancel->fd(), POLLIN, 0};
                if (poll(&p, 1, 40) > 0 || cancel->isCanceled() || isClosed()) {
                    mHw->enterIdle();
                    mCb->onError(Error::CANCELED, 0);
                    return;
                }
                if (mHw->isFingerReleased()) {
                    break;
                }
                CaptureResult rcap = mHw->captureNextFrame(false, cancel->fd());
                if (rcap == CaptureResult::CANCELED || isClosed()) {
                    mHw->enterIdle();
                    mCb->onError(Error::CANCELED, 0);
                    return;
                }
                if (rcap == CaptureResult::NO_FINGER) {
                    break;
                }
                if (rcap != CaptureResult::OK) {
                    continue;
                }
            }

            vr = mHw->verifyCaptured();
            if (vr.matched) {
                break;
            }
        }

        mCb->onAcquired(AcquiredInfo::GOOD, 0);
        if (vr.matched) {
            FP_LOGI("Auth MATCHED idx=%d fid=%d", vr.fp_index, vr.fid);
            clearLockout();

            int32_t cbVer = 0;
            if (mCb->getInterfaceVersion(&cbVer).isOk() && cbVer >= 5) {
                AuthenticateSuccess result{};
                result.enrollmentId = vr.fid;
                result.hat = {};
                mCb->onAuthenticationSucceededWithResult(result);
            } else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
                mCb->onAuthenticationSucceeded(vr.fid, {});
#pragma clang diagnostic pop
            }

            // Adaptive template update & idle after notifying framework so unlock is instant.
            mHw->updateTemplateAfterMatch();
            mHw->enterIdle();
            return;
        }

        FP_LOGI("Auth REJECTED (failedAttempts=%d)", mFailedAttempts + 1);
        mCb->onAuthenticationFailed();
        recordFailedAttempt();
        if (checkLockoutAndNotify()) {
            mHw->enterIdle();
            return;
        }
        mHw->waitFingerUp(cancel->fd());
    }
}

ndk::ScopedAStatus PlanckSession::detectInteraction(
        std::shared_ptr<common::ICancellationSignal>* out) {
    auto cancel = ndk::SharedRefBase::make<EventCancellationSignal>();
    {
        std::lock_guard<std::mutex> lock(mStateMutex);
        mActiveCancel = cancel;
    }
    *out = cancel;

    auto self = ref<PlanckSession>();
    mWorker->schedule([this, self, cancel] { runDetectInteraction(cancel); });
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus PlanckSession::detectInteractionWithContext(
        const common::OperationContext& /*context*/,
        std::shared_ptr<common::ICancellationSignal>* out) {
    return detectInteraction(out);
}

void PlanckSession::runDetectInteraction(std::shared_ptr<EventCancellationSignal> cancel) {
    using planck::fp::CaptureResult;
    if (cancel->isCanceled()) {
        mCb->onError(Error::CANCELED, 0);
        return;
    }
    for (;;) {
        CaptureResult cap = mHw->waitAndCapture(false, cancel->fd());
        if (cap == CaptureResult::CANCELED || isClosed()) {
            mHw->enterIdle();
            mCb->onError(Error::CANCELED, 0);
            return;
        }
        if (cap == CaptureResult::HW_ERROR) {
            mHw->enterIdle();
            mCb->onError(Error::HW_UNAVAILABLE, 0);
            return;
        }
        if (cap == CaptureResult::NO_FINGER) continue;

        mCb->onInteractionDetected();
        mHw->enterIdle();
        return;
    }
}

ndk::ScopedAStatus PlanckSession::enumerateEnrollments() {
    auto self = ref<PlanckSession>();
    mWorker->schedule([this, self] {
        auto fids = mHw->enumerateEnrollments(mUserId);
        FP_LOGI("enumerateEnrollments user=%d count=%zu", mUserId, fids.size());
        mCb->onEnrollmentsEnumerated(fids);
    });
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus PlanckSession::removeEnrollments(const std::vector<int32_t>& enrollmentIds) {
    auto self = ref<PlanckSession>();
    mWorker->schedule([this, self, enrollmentIds] {
        auto removed = mHw->removeEnrollments(mUserId, enrollmentIds);
        LOG(INFO) << "removeEnrollments(user=" << mUserId << ") -> removed=" << removed.size();
        mCb->onEnrollmentsRemoved(removed);
    });
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus PlanckSession::getAuthenticatorId() {
    auto self = ref<PlanckSession>();
    mWorker->schedule([this, self] {
        int64_t id = mHw->getAuthenticatorId(mUserId, false);
        LOG(INFO) << "getAuthenticatorId(user=" << mUserId << ") -> " << id;
        mCb->onAuthenticatorIdRetrieved(id);
    });
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus PlanckSession::invalidateAuthenticatorId() {
    auto self = ref<PlanckSession>();
    mWorker->schedule([this, self] {
        int64_t id = mHw->getAuthenticatorId(mUserId, true);
        LOG(INFO) << "invalidateAuthenticatorId(user=" << mUserId << ") -> " << id;
        mCb->onAuthenticatorIdInvalidated(id);
    });
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus PlanckSession::resetLockout(const keymaster::HardwareAuthToken& /*hat*/) {
    auto self = ref<PlanckSession>();
    mWorker->schedule([this, self] {
        clearLockout();
        mCb->onLockoutCleared();
    });
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus PlanckSession::close() {
    mClosed.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(mStateMutex);
        if (mActiveCancel) {
            mActiveCancel->cancel();
        }
    }
    auto self = ref<PlanckSession>();
    mWorker->schedule([this, self] {
        mHw->enterIdle();
        mCb->onSessionClosed();
    });
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus PlanckSession::onPointerDown(int32_t, int32_t, int32_t, float, float) {
    return ndk::ScopedAStatus::ok();
}
ndk::ScopedAStatus PlanckSession::onPointerUp(int32_t) { return ndk::ScopedAStatus::ok(); }
ndk::ScopedAStatus PlanckSession::onUiReady() { return ndk::ScopedAStatus::ok(); }
ndk::ScopedAStatus PlanckSession::onPointerDownWithContext(const PointerContext&) {
    return ndk::ScopedAStatus::ok();
}
ndk::ScopedAStatus PlanckSession::onPointerUpWithContext(const PointerContext&) {
    return ndk::ScopedAStatus::ok();
}
ndk::ScopedAStatus PlanckSession::onContextChanged(const common::OperationContext&) {
    return ndk::ScopedAStatus::ok();
}
ndk::ScopedAStatus PlanckSession::onPointerCancelWithContext(const PointerContext&) {
    return ndk::ScopedAStatus::ok();
}
ndk::ScopedAStatus PlanckSession::setIgnoreDisplayTouches(bool) {
    return ndk::ScopedAStatus::ok();
}

PlanckFingerprint::PlanckFingerprint() = default;

bool PlanckFingerprint::init() {
    return mHw.init();
}

ndk::ScopedAStatus PlanckFingerprint::getSensorProps(std::vector<SensorProps>* out) {
    std::vector<common::ComponentInfo> componentInfo = {
        {"fingerprintSensor", "ELAN/ELAN7002", mHw.taVersion(), "planck", ""},
        {"matchingAlgorithm", "", "", "", std::to_string(mHw.algVersion())},
    };

    common::CommonProps commonProps{};
    commonProps.sensorId = kSensorId;
    commonProps.sensorStrength = common::SensorStrength::WEAK;
    commonProps.maxEnrollmentsPerUser = kMaxEnrollmentsPerUser;
    commonProps.componentInfo = std::move(componentInfo);

    SensorProps props{};
    props.commonProps = std::move(commonProps);
    props.sensorType = FingerprintSensorType::REAR;
    props.sensorLocations = {{}};
    props.supportsNavigationGestures = false;
    props.supportsDetectInteraction = true;
    props.halHandlesDisplayTouches = false;
    props.halControlsIllumination = false;

    *out = {std::move(props)};
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus PlanckFingerprint::createSession(int32_t sensorId, int32_t userId,
                                                    const std::shared_ptr<ISessionCallback>& cb,
                                                    std::shared_ptr<ISession>* out) {
    std::lock_guard<std::mutex> lock(mSessionMutex);
    if (mSession && !mSession->isClosed()) {
        LOG(WARNING) << "Closing previous open session before creating a new one";
        mSession->close();
    }

    mSession = ndk::SharedRefBase::make<PlanckSession>(sensorId, userId, cb, &mHw, &mWorker);
    mSession->linkToDeath(cb->asBinder().get());
    *out = mSession;

    LOG(INFO) << "createSession(sensorId=" << sensorId << ", userId=" << userId << ")";
    return ndk::ScopedAStatus::ok();
}

}  // namespace aidl::android::hardware::biometrics::fingerprint
