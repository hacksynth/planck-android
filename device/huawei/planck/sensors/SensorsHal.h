/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Qualcomm SLPI (SSC) AIDL v3 Sensors HAL for HUAWEI MateBook E 2019 (planck).
 */

#pragma once

#include <aidl/android/hardware/common/fmq/SynchronizedReadWrite.h>
#include <aidl/android/hardware/sensors/BnSensors.h>
#include <fmq/AidlMessageQueue.h>
#include <hardware_legacy/power.h>

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace aidl::android::hardware::sensors {

using ::aidl::android::hardware::common::fmq::MQDescriptor;
using ::aidl::android::hardware::common::fmq::SynchronizedReadWrite;
using ::android::AidlMessageQueue;
using ::android::hardware::EventFlag;

class PlanckSensors final : public BnSensors {
  public:
    PlanckSensors();
    ~PlanckSensors() override;

    ::ndk::ScopedAStatus activate(int32_t in_sensorHandle, bool in_enabled) override;
    ::ndk::ScopedAStatus batch(int32_t in_sensorHandle, int64_t in_samplingPeriodNs,
                               int64_t in_maxReportLatencyNs) override;
    ::ndk::ScopedAStatus configDirectReport(
            int32_t in_sensorHandle, int32_t in_channelHandle,
            ISensors::RateLevel in_rate, int32_t* _aidl_return) override;
    ::ndk::ScopedAStatus flush(int32_t in_sensorHandle) override;
    ::ndk::ScopedAStatus getSensorsList(std::vector<SensorInfo>* _aidl_return) override;
    ::ndk::ScopedAStatus initialize(
            const MQDescriptor<Event, SynchronizedReadWrite>& in_eventQueueDescriptor,
            const MQDescriptor<int32_t, SynchronizedReadWrite>& in_wakeLockDescriptor,
            const std::shared_ptr<ISensorsCallback>& in_sensorsCallback) override;
    ::ndk::ScopedAStatus injectSensorData(const Event& in_event) override;
    ::ndk::ScopedAStatus registerDirectChannel(
            const ISensors::SharedMemInfo& in_mem, int32_t* _aidl_return) override;
    ::ndk::ScopedAStatus setOperationMode(ISensors::OperationMode in_mode) override;
    ::ndk::ScopedAStatus unregisterDirectChannel(int32_t in_channelHandle) override;

  private:
    struct SensorSlot {
        SensorInfo info;
        std::string sscDataType;
        bool isOnChange = false;
        bool isWakeUp = false;

        bool hasSuid = false;
        uint64_t suidLow = 0;
        uint64_t suidHigh = 0;

        bool enabled = false;
        int64_t samplingPeriodNs = 20'000'000LL;  // 50 Hz default
        int qrtrFd = -1;
        uint16_t txnId = 1;
        int64_t lastTimestampNs = 0;
    };

    void postEvents(const std::vector<Event>& events, bool wakeup);
    void deleteEventFlagLocked();
    void readWakeLockFMQ();
    void updateWakeLock(int32_t eventsWritten, int32_t eventsHandled);

    void discoveryLoop();
    void pollLoop();
    void wakePollThread();

    bool lookupSscService(uint32_t* outNode, uint32_t* outPort);
    bool querySuid(uint32_t node, uint32_t port, const std::string& dataType,
                   uint64_t* outLow, uint64_t* outHigh);
    bool startSensorLocked(SensorSlot& slot);
    void stopSensorLocked(SensorSlot& slot);
    bool sendSscConfigLocked(SensorSlot& slot);
    void handleQrtrPacket(int32_t handle, const uint8_t* data, size_t len);

    static constexpr const char* kWakeLockName = "PlanckSensorsHAL_WAKEUP";

    std::mutex mStateLock;
    std::map<int32_t, SensorSlot> mSensors;
    bool mSscReady = false;
    uint32_t mSscNode = 0;
    uint32_t mSscPort = 0;

    int mWakeFd = -1;
    std::atomic_bool mStop{false};
    std::thread mDiscoveryThread;
    std::thread mPollThread;

    std::mutex mWriteLock;
    std::unique_ptr<AidlMessageQueue<Event, SynchronizedReadWrite>> mEventQueue;
    std::unique_ptr<AidlMessageQueue<int32_t, SynchronizedReadWrite>> mWakeLockQueue;
    EventFlag* mEventQueueFlag = nullptr;
    std::shared_ptr<ISensorsCallback> mCallback;

    std::mutex mWakeLockLock;
    uint32_t mOutstandingWakeUpEvents = 0;
    std::atomic_bool mReadWakeLockQueueRun{false};
    std::thread mWakeLockThread;
    int64_t mAutoReleaseWakeLockTime = 0;
    bool mHasWakeLock = false;
};

}  // namespace aidl::android::hardware::sensors
