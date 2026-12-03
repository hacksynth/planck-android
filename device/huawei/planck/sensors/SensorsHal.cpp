/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Qualcomm SLPI (SSC) AIDL v3 Sensors HAL for HUAWEI MateBook E 2019 (planck).
 */

#include "SensorsHal.h"

#include <android-base/logging.h>
#include <linux/qrtr.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <utils/SystemClock.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

namespace aidl::android::hardware::sensors {

using EventPayload = Event::EventPayload;
using MetaDataEventType = Event::EventPayload::MetaData::MetaDataEventType;

namespace {

constexpr uint32_t kSscServiceId = 400;  // QMI SNS_CLIENT_API
constexpr uint16_t kQmiSnsClientReq = 0x0020;
constexpr uint16_t kQmiSnsClientReportInd = 0x0021;
constexpr uint16_t kQmiSnsClientJumboReportInd = 0x0022;

constexpr uint64_t kSuidLookupSensor = 0xababababababababULL;
constexpr uint32_t kSnsClientMsgIdDisableReq = 10;
constexpr uint32_t kSnsSuidMsgIdReq = 512;
constexpr uint32_t kSnsStdSensorMsgIdConfig = 513;
constexpr uint32_t kSnsStdSensorMsgIdOnChangeConfig = 514;
constexpr uint32_t kSnsSuidMsgIdEvent = 768;
constexpr uint32_t kSnsProximityMsgIdEvent = 769;
constexpr uint32_t kSnsStdSensorMsgIdEvent = 1025;

constexpr int32_t kHandleAccel = 1;
constexpr int32_t kHandleGyro = 2;
constexpr int32_t kHandleLight = 3;

int64_t boottimeNanos() {
    struct timespec ts {};
    clock_gettime(CLOCK_BOOTTIME, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1'000'000'000LL + ts.tv_nsec;
}

// Minimal protobuf wire helpers (zero external dependencies)
size_t pbVarint(uint8_t* buf, uint64_t v) {
    size_t n = 0;
    while (v >= 0x80) {
        buf[n++] = static_cast<uint8_t>((v & 0x7f) | 0x80);
        v >>= 7;
    }
    buf[n++] = static_cast<uint8_t>(v);
    return n;
}

size_t pbTag(uint8_t* buf, uint32_t field, uint32_t wire) {
    return pbVarint(buf, (static_cast<uint64_t>(field) << 3) | wire);
}

size_t pbFixed32(uint8_t* buf, uint32_t field, uint32_t v) {
    size_t n = pbTag(buf, field, 5);
    std::memcpy(buf + n, &v, 4);
    return n + 4;
}

size_t pbFloat(uint8_t* buf, uint32_t field, float v) {
    uint32_t u = 0;
    std::memcpy(&u, &v, 4);
    return pbFixed32(buf, field, u);
}

size_t pbFixed64(uint8_t* buf, uint32_t field, uint64_t v) {
    size_t n = pbTag(buf, field, 1);
    std::memcpy(buf + n, &v, 8);
    return n + 8;
}

size_t pbBytes(uint8_t* buf, uint32_t field, const void* data, size_t len) {
    size_t n = pbTag(buf, field, 2);
    n += pbVarint(buf + n, len);
    if (len > 0) {
        std::memcpy(buf + n, data, len);
    }
    return n + len;
}

bool readVarint(const uint8_t* buf, size_t len, size_t* pos, uint64_t* out) {
    uint64_t v = 0;
    int shift = 0;
    while (*pos < len && shift < 64) {
        uint8_t b = buf[(*pos)++];
        v |= static_cast<uint64_t>(b & 0x7f) << shift;
        if ((b & 0x80) == 0) {
            *out = v;
            return true;
        }
        shift += 7;
    }
    return false;
}

bool skipPbField(const uint8_t* buf, size_t len, size_t* pos, uint32_t wire) {
    if (wire == 0) {
        uint64_t d;
        return readVarint(buf, len, pos, &d);
    } else if (wire == 1) {
        if (*pos + 8 > len) return false;
        *pos += 8;
        return true;
    } else if (wire == 2) {
        uint64_t l;
        if (!readVarint(buf, len, pos, &l) || *pos + l > len) return false;
        *pos += l;
        return true;
    } else if (wire == 5) {
        if (*pos + 4 > len) return false;
        *pos += 4;
        return true;
    }
    return false;
}

bool sendSscQmiReq(int fd, uint32_t node, uint32_t port, uint16_t txnId,
                   uint64_t suidLow, uint64_t suidHigh, uint32_t msgId,
                   const uint8_t* payload, size_t payloadLen, bool wakeup) {
    uint8_t suidBuf[32];
    size_t suidLen = 0;
    suidLen += pbFixed64(suidBuf + suidLen, 1, suidLow);
    suidLen += pbFixed64(suidBuf + suidLen, 2, suidHigh);

    // suspend_config: client_proc_type=0 (APSS), delivery_type=0 (WAKEUP) or 1 (NO_WAKEUP)
    uint8_t suspBuf[16];
    size_t suspLen = 0;
    suspLen += pbTag(suspBuf + suspLen, 1, 0);
    suspLen += pbVarint(suspBuf + suspLen, 0);
    suspLen += pbTag(suspBuf + suspLen, 2, 0);
    suspLen += pbVarint(suspBuf + suspLen, wakeup ? 0 : 1);

    uint8_t stdReq[256];
    size_t stdReqLen = 0;
    if (payload != nullptr && payloadLen > 0) {
        stdReqLen += pbBytes(stdReq + stdReqLen, 2, payload, payloadLen);
    }

    uint8_t pb[512];
    size_t pbLen = 0;
    pbLen += pbBytes(pb + pbLen, 1, suidBuf, suidLen);
    pbLen += pbFixed32(pb + pbLen, 2, msgId);
    pbLen += pbBytes(pb + pbLen, 3, suspBuf, suspLen);
    pbLen += pbBytes(pb + pbLen, 4, stdReq, stdReqLen);

    uint8_t qmi[1024];
    uint8_t* tlv = qmi + 7;
    size_t tlvLen = 0;

    // TLV 0x01: payload (uint16 len + bytes)
    tlv[tlvLen++] = 0x01;
    uint16_t valLen = static_cast<uint16_t>(2 + pbLen);
    std::memcpy(tlv + tlvLen, &valLen, 2);
    tlvLen += 2;
    uint16_t pbLen16 = static_cast<uint16_t>(pbLen);
    std::memcpy(tlv + tlvLen, &pbLen16, 2);
    tlvLen += 2;
    std::memcpy(tlv + tlvLen, pb, pbLen);
    tlvLen += pbLen;

    qmi[0] = 0x00;  // QMI_REQUEST
    uint16_t qmiMsgId = kQmiSnsClientReq;
    uint16_t msgLen = static_cast<uint16_t>(tlvLen);
    std::memcpy(qmi + 1, &txnId, 2);
    std::memcpy(qmi + 3, &qmiMsgId, 2);
    std::memcpy(qmi + 5, &msgLen, 2);

    struct sockaddr_qrtr addr {};
    addr.sq_family = AF_QIPCRTR;
    addr.sq_node = node;
    addr.sq_port = port;
    ssize_t sent = sendto(fd, qmi, 7 + tlvLen, 0,
                          reinterpret_cast<const struct sockaddr*>(&addr), sizeof(addr));
    return sent == static_cast<ssize_t>(7 + tlvLen);
}

bool parseSuidPair(const uint8_t* buf, size_t len, uint64_t* lo, uint64_t* hi) {
    size_t pos = 0;
    bool gotLo = false, gotHi = false;
    while (pos < len) {
        uint64_t tag;
        if (!readVarint(buf, len, &pos, &tag)) break;
        uint32_t f = static_cast<uint32_t>(tag >> 3);
        uint32_t w = static_cast<uint32_t>(tag & 7);
        if (w == 1 && pos + 8 <= len) {
            uint64_t v;
            std::memcpy(&v, buf + pos, 8);
            pos += 8;
            if (f == 1) {
                *lo = v;
                gotLo = true;
            } else if (f == 2) {
                *hi = v;
                gotHi = true;
            }
        } else {
            if (!skipPbField(buf, len, &pos, w)) break;
        }
    }
    return gotLo && gotHi;
}

SensorStatus toSensorStatus(int sscStatus) {
    switch (sscStatus) {
        case 1:
            return SensorStatus::ACCURACY_LOW;
        case 2:
            return SensorStatus::ACCURACY_MEDIUM;
        case 3:
            return SensorStatus::ACCURACY_HIGH;
        default:
            return SensorStatus::UNRELIABLE;
    }
}

}  // namespace

PlanckSensors::PlanckSensors() {
    mWakeFd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);

    // 1. Accelerometer (Bosch BMI160 / ST LSM6DS3C on SLPI SPI #3)
    {
        SensorSlot slot;
        slot.info.sensorHandle = kHandleAccel;
        slot.info.name = "Planck SLPI Accelerometer";
        slot.info.vendor = "Bosch/STMicro";
        slot.info.version = 1;
        slot.info.type = SensorType::ACCELEROMETER;
        slot.info.typeAsString = "";
        slot.info.maxRange = 39.24f;  // +/- 4g
        slot.info.resolution = 0.0012f;
        slot.info.power = 0.18f;
        slot.info.minDelayUs = 5000;     // 200 Hz
        slot.info.maxDelayUs = 1000000;  // 1 Hz
        slot.info.fifoReservedEventCount = 0;
        slot.info.fifoMaxEventCount = 0;
        slot.info.requiredPermission = "";
        slot.info.flags = 0;
        slot.sscDataType = "accel";
        slot.isOnChange = false;
        slot.isWakeUp = false;
        mSensors.emplace(kHandleAccel, std::move(slot));
    }

    // 2. Gyroscope (Bosch BMI160 / ST LSM6DS3C on SLPI SPI #3)
    {
        SensorSlot slot;
        slot.info.sensorHandle = kHandleGyro;
        slot.info.name = "Planck SLPI Gyroscope";
        slot.info.vendor = "Bosch/STMicro";
        slot.info.version = 1;
        slot.info.type = SensorType::GYROSCOPE;
        slot.info.typeAsString = "";
        slot.info.maxRange = 34.91f;  // +/- 2000 dps
        slot.info.resolution = 0.0011f;
        slot.info.power = 0.90f;
        slot.info.minDelayUs = 5000;
        slot.info.maxDelayUs = 1000000;
        slot.info.fifoReservedEventCount = 0;
        slot.info.fifoMaxEventCount = 0;
        slot.info.requiredPermission = "";
        slot.info.flags = 0;
        slot.sscDataType = "gyro";
        slot.isOnChange = false;
        slot.isWakeUp = false;
        mSensors.emplace(kHandleGyro, std::move(slot));
    }

    // 3. Ambient Light Sensor (Lite-On LTR578 on SLPI I2C #1)
    {
        SensorSlot slot;
        slot.info.sensorHandle = kHandleLight;
        slot.info.name = "Planck SLPI Ambient Light";
        slot.info.vendor = "Lite-On";
        slot.info.version = 1;
        slot.info.type = SensorType::LIGHT;
        slot.info.typeAsString = "";
        slot.info.maxRange = 65535.0f;
        slot.info.resolution = 0.1f;
        slot.info.power = 0.15f;
        slot.info.minDelayUs = 0;
        slot.info.maxDelayUs = 0;
        slot.info.fifoReservedEventCount = 0;
        slot.info.fifoMaxEventCount = 0;
        slot.info.requiredPermission = "";
        slot.info.flags = static_cast<uint32_t>(SensorInfo::SENSOR_FLAG_BITS_ON_CHANGE_MODE);
        slot.sscDataType = "ambient_light";
        slot.isOnChange = true;
        slot.isWakeUp = false;
        mSensors.emplace(kHandleLight, std::move(slot));
    }

    mPollThread = std::thread(&PlanckSensors::pollLoop, this);
    mDiscoveryThread = std::thread(&PlanckSensors::discoveryLoop, this);
}

PlanckSensors::~PlanckSensors() {
    mStop.store(true);
    wakePollThread();

    if (mDiscoveryThread.joinable()) mDiscoveryThread.join();
    if (mPollThread.joinable()) mPollThread.join();

    {
        std::lock_guard<std::mutex> lock(mStateLock);
        for (auto& [_, slot] : mSensors) {
            stopSensorLocked(slot);
        }
    }

    if (mReadWakeLockQueueRun.load()) {
        mReadWakeLockQueueRun.store(false);
        if (mWakeLockThread.joinable()) mWakeLockThread.join();
    }

    {
        std::lock_guard<std::mutex> lock(mWriteLock);
        deleteEventFlagLocked();
    }

    if (mWakeFd >= 0) {
        close(mWakeFd);
        mWakeFd = -1;
    }
}

void PlanckSensors::wakePollThread() {
    if (mWakeFd >= 0) {
        uint64_t v = 1;
        ssize_t ignored = write(mWakeFd, &v, sizeof(v));
        (void)ignored;
    }
}

bool PlanckSensors::lookupSscService(uint32_t* outNode, uint32_t* outPort) {
    int fd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        PLOG(ERROR) << "socket(AF_QIPCRTR) failed";
        return false;
    }

    struct sockaddr_qrtr local {};
    socklen_t len = sizeof(local);
    if (getsockname(fd, reinterpret_cast<struct sockaddr*>(&local), &len) < 0) {
        PLOG(ERROR) << "getsockname(AF_QIPCRTR) failed";
        close(fd);
        return false;
    }

    struct qrtr_ctrl_pkt pkt {};
    pkt.cmd = QRTR_TYPE_NEW_LOOKUP;
    pkt.server.service = kSscServiceId;
    pkt.server.instance = 0;

    struct sockaddr_qrtr ctrl {};
    ctrl.sq_family = AF_QIPCRTR;
    ctrl.sq_node = local.sq_node;
    ctrl.sq_port = QRTR_PORT_CTRL;

    if (sendto(fd, &pkt, sizeof(pkt), 0,
               reinterpret_cast<const struct sockaddr*>(&ctrl), sizeof(ctrl)) < 0) {
        PLOG(WARNING) << "QRTR lookup sendto failed";
        close(fd);
        return false;
    }

    bool found = false;
    struct pollfd pfd { fd, POLLIN, 0 };
    while (poll(&pfd, 1, 1000) > 0) {
        struct qrtr_ctrl_pkt resp {};
        ssize_t n = recv(fd, &resp, sizeof(resp), 0);
        if (n < static_cast<ssize_t>(sizeof(resp))) break;
        if (resp.cmd == QRTR_TYPE_NEW_SERVER) {
            if (resp.server.service == 0 && resp.server.node == 0 && resp.server.port == 0) {
                break;  // End of lookup list
            }
            if (resp.server.service == kSscServiceId) {
                *outNode = resp.server.node;
                *outPort = resp.server.port;
                found = true;
            }
        }
    }

    close(fd);
    return found;
}

bool PlanckSensors::querySuid(uint32_t node, uint32_t port, const std::string& dataType,
                              uint64_t* outLow, uint64_t* outHigh) {
    int fd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;

    uint8_t suidReq[128];
    size_t suidReqLen = 0;
    suidReqLen += pbBytes(suidReq + suidReqLen, 1, dataType.data(), dataType.size());
    suidReqLen += pbTag(suidReq + suidReqLen, 2, 0);
    suidReqLen += pbVarint(suidReq + suidReqLen, 1);  // register_updates = true

    if (!sendSscQmiReq(fd, node, port, 1, kSuidLookupSensor, kSuidLookupSensor,
                       kSnsSuidMsgIdReq, suidReq, suidReqLen, true)) {
        close(fd);
        return false;
    }

    bool found = false;
    uint8_t rx[4096];
    struct pollfd pfd { fd, POLLIN, 0 };
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
    while (!found && !mStop.load()) {
        auto now = std::chrono::steady_clock::now();
        if (now >= deadline) break;
        int waitMs = static_cast<int>(
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
        if (poll(&pfd, 1, waitMs) <= 0) break;

        ssize_t n = recv(fd, rx, sizeof(rx), 0);
        if (n < 7) continue;
        uint16_t rmid = 0;
        std::memcpy(&rmid, rx + 3, 2);
        if (rmid != kQmiSnsClientReportInd && rmid != kQmiSnsClientJumboReportInd) continue;

        size_t pos = 7;
        while (pos + 3 <= static_cast<size_t>(n)) {
            uint8_t t = rx[pos];
            uint16_t l = 0;
            std::memcpy(&l, rx + pos + 1, 2);
            pos += 3;
            if (pos + l > static_cast<size_t>(n)) break;
            if (t == 0x02 && l >= 2) {
                uint16_t plen = 0;
                std::memcpy(&plen, rx + pos, 2);
                const uint8_t* pb = rx + pos + 2;
                if (2 + plen <= l) {
                    size_t p = 0;
                    while (p < plen && !found) {
                        uint64_t tag;
                        if (!readVarint(pb, plen, &p, &tag)) break;
                        uint32_t f = static_cast<uint32_t>(tag >> 3);
                        uint32_t w = static_cast<uint32_t>(tag & 7);
                        if (f == 2 && w == 2) {
                            uint64_t el;
                            if (!readVarint(pb, plen, &p, &el) || p + el > plen) break;
                            size_t ep = p, eend = p + el;
                            uint32_t emid = 0;
                            const uint8_t* epl = nullptr;
                            size_t eplLen = 0;
                            while (ep < eend) {
                                uint64_t et;
                                if (!readVarint(pb, eend, &ep, &et)) break;
                                uint32_t ef = static_cast<uint32_t>(et >> 3);
                                uint32_t ew = static_cast<uint32_t>(et & 7);
                                if (ef == 1 && ew == 5 && ep + 4 <= eend) {
                                    std::memcpy(&emid, pb + ep, 4);
                                    ep += 4;
                                } else if (ef == 3 && ew == 2) {
                                    uint64_t pl2;
                                    if (!readVarint(pb, eend, &ep, &pl2) || ep + pl2 > eend) break;
                                    epl = pb + ep;
                                    eplLen = pl2;
                                    ep += pl2;
                                } else {
                                    if (!skipPbField(pb, eend, &ep, ew)) break;
                                }
                            }
                            if (emid == kSnsSuidMsgIdEvent && epl != nullptr) {
                                size_t sp = 0;
                                while (sp < eplLen) {
                                    uint64_t stag;
                                    if (!readVarint(epl, eplLen, &sp, &stag)) break;
                                    uint32_t sf = static_cast<uint32_t>(stag >> 3);
                                    uint32_t sw = static_cast<uint32_t>(stag & 7);
                                    if (sf == 2 && sw == 2) {
                                        uint64_t sl;
                                        if (!readVarint(epl, eplLen, &sp, &sl) || sp + sl > eplLen)
                                            break;
                                        if (parseSuidPair(epl + sp, sl, outLow, outHigh)) {
                                            found = true;
                                            break;
                                        }
                                        sp += sl;
                                    } else {
                                        if (!skipPbField(epl, eplLen, &sp, sw)) break;
                                    }
                                }
                            }
                            p += el;
                        } else {
                            if (!skipPbField(pb, plen, &p, w)) break;
                        }
                    }
                }
            }
            pos += l;
        }
    }

    close(fd);
    return found;
}

void PlanckSensors::discoveryLoop() {
    LOG(INFO) << "SLPI sensor discovery thread started";
    while (!mStop.load()) {
        uint32_t node = 0, port = 0;
        {
            std::lock_guard<std::mutex> lock(mStateLock);
            if (mSscReady) {
                node = mSscNode;
                port = mSscPort;
            }
        }

        if (node == 0 && port == 0) {
            if (!lookupSscService(&node, &port)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
                continue;
            }
            LOG(INFO) << "Found SLPI SNS_CLIENT_API service 400 at QRTR " << node << ":" << port;
            std::lock_guard<std::mutex> lock(mStateLock);
            mSscReady = true;
            mSscNode = node;
            mSscPort = port;
        }

        bool allFound = true;
        std::vector<std::pair<int32_t, std::string>> pending;
        {
            std::lock_guard<std::mutex> lock(mStateLock);
            for (const auto& [handle, slot] : mSensors) {
                if (!slot.hasSuid) {
                    pending.emplace_back(handle, slot.sscDataType);
                }
            }
        }

        for (const auto& [handle, dtype] : pending) {
            if (mStop.load()) break;
            uint64_t lo = 0, hi = 0;
            if (querySuid(node, port, dtype, &lo, &hi)) {
                LOG(INFO) << "Discovered SLPI sensor '" << dtype << "' handle=" << handle
                          << " suid=" << std::hex << hi << ":" << lo << std::dec;
                std::lock_guard<std::mutex> lock(mStateLock);
                auto it = mSensors.find(handle);
                if (it != mSensors.end()) {
                    it->second.suidLow = lo;
                    it->second.suidHigh = hi;
                    it->second.hasSuid = true;
                    if (it->second.enabled && it->second.qrtrFd < 0) {
                        startSensorLocked(it->second);
                    }
                }
            } else {
                allFound = false;
            }
        }

        if (allFound) {
            LOG(INFO) << "All SLPI sensors discovered successfully";
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1000));
    }
}

bool PlanckSensors::sendSscConfigLocked(SensorSlot& slot) {
    if (slot.qrtrFd < 0 || !slot.hasSuid || !mSscReady) return false;
    if (slot.isOnChange) {
        return sendSscQmiReq(slot.qrtrFd, mSscNode, mSscPort, slot.txnId++,
                             slot.suidLow, slot.suidHigh,
                             kSnsStdSensorMsgIdOnChangeConfig, nullptr, 0, slot.isWakeUp);
    }

    float rateHz = 50.0f;
    if (slot.samplingPeriodNs > 0) {
        rateHz = 1e9f / static_cast<float>(slot.samplingPeriodNs);
    }
    rateHz = std::clamp(rateHz, 1.0f, 200.0f);

    uint8_t cfg[16];
    size_t cfgLen = pbFloat(cfg, 1, rateHz);
    return sendSscQmiReq(slot.qrtrFd, mSscNode, mSscPort, slot.txnId++,
                         slot.suidLow, slot.suidHigh,
                         kSnsStdSensorMsgIdConfig, cfg, cfgLen, slot.isWakeUp);
}

bool PlanckSensors::startSensorLocked(SensorSlot& slot) {
    if (!mSscReady || !slot.hasSuid) return false;
    if (slot.qrtrFd >= 0) {
        return sendSscConfigLocked(slot);
    }
    int fd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        PLOG(ERROR) << "socket(AF_QIPCRTR) failed for " << slot.sscDataType;
        return false;
    }
    slot.qrtrFd = fd;
    slot.txnId = 1;
    if (!sendSscConfigLocked(slot)) {
        PLOG(ERROR) << "Failed to start SLPI sensor " << slot.sscDataType;
        close(slot.qrtrFd);
        slot.qrtrFd = -1;
        return false;
    }
    LOG(INFO) << "Started SLPI sensor '" << slot.sscDataType
              << "' periodNs=" << slot.samplingPeriodNs;
    wakePollThread();
    return true;
}

void PlanckSensors::stopSensorLocked(SensorSlot& slot) {
    if (slot.qrtrFd < 0) return;
    if (mSscReady && slot.hasSuid) {
        sendSscQmiReq(slot.qrtrFd, mSscNode, mSscPort, slot.txnId++,
                      slot.suidLow, slot.suidHigh,
                      kSnsClientMsgIdDisableReq, nullptr, 0, false);
    }
    close(slot.qrtrFd);
    slot.qrtrFd = -1;
    LOG(INFO) << "Stopped SLPI sensor '" << slot.sscDataType << "'";
    wakePollThread();
}

void PlanckSensors::handleQrtrPacket(int32_t handle, const uint8_t* data, size_t len) {
    if (len < 7) return;
    uint16_t rmid = 0;
    std::memcpy(&rmid, data + 3, 2);
    if (rmid != kQmiSnsClientReportInd && rmid != kQmiSnsClientJumboReportInd) return;

    SensorType sensorType = SensorType::META_DATA;
    bool isWakeUp = false;
    int64_t lastTs = 0;
    {
        std::lock_guard<std::mutex> lock(mStateLock);
        auto it = mSensors.find(handle);
        if (it == mSensors.end() || !it->second.enabled) return;
        sensorType = it->second.info.type;
        isWakeUp = it->second.isWakeUp;
        lastTs = it->second.lastTimestampNs;
    }

    std::vector<Event> outEvents;
    size_t pos = 7;
    while (pos + 3 <= len) {
        uint8_t t = data[pos];
        uint16_t l = 0;
        std::memcpy(&l, data + pos + 1, 2);
        pos += 3;
        if (pos + l > len) break;
        if (t == 0x02 && l >= 2) {
            uint16_t plen = 0;
            std::memcpy(&plen, data + pos, 2);
            const uint8_t* pb = data + pos + 2;
            if (2 + plen <= l) {
                size_t p = 0;
                while (p < plen) {
                    uint64_t tag;
                    if (!readVarint(pb, plen, &p, &tag)) break;
                    uint32_t f = static_cast<uint32_t>(tag >> 3);
                    uint32_t w = static_cast<uint32_t>(tag & 7);
                    if (f == 2 && w == 2) {
                        uint64_t el;
                        if (!readVarint(pb, plen, &p, &el) || p + el > plen) break;
                        size_t ep = p, eend = p + el;
                        uint32_t emid = 0;
                        const uint8_t* epl = nullptr;
                        size_t eplLen = 0;
                        while (ep < eend) {
                            uint64_t et;
                            if (!readVarint(pb, eend, &ep, &et)) break;
                            uint32_t ef = static_cast<uint32_t>(et >> 3);
                            uint32_t ew = static_cast<uint32_t>(et & 7);
                            if (ef == 1 && ew == 5 && ep + 4 <= eend) {
                                std::memcpy(&emid, pb + ep, 4);
                                ep += 4;
                            } else if (ef == 3 && ew == 2) {
                                uint64_t pl2;
                                if (!readVarint(pb, eend, &ep, &pl2) || ep + pl2 > eend) break;
                                epl = pb + ep;
                                eplLen = pl2;
                                ep += pl2;
                            } else {
                                if (!skipPbField(pb, eend, &ep, ew)) break;
                            }
                        }

                        if (emid == kSnsStdSensorMsgIdEvent && epl != nullptr) {
                            float vals[8] = {};
                            int nv = 0;
                            int status = 3;
                            size_t sp = 0;
                            while (sp < eplLen) {
                                uint64_t stag;
                                if (!readVarint(epl, eplLen, &sp, &stag)) break;
                                uint32_t sf = static_cast<uint32_t>(stag >> 3);
                                uint32_t sw = static_cast<uint32_t>(stag & 7);
                                if (sf == 1 && sw == 5 && sp + 4 <= eplLen) {
                                    if (nv < 8) std::memcpy(&vals[nv++], epl + sp, 4);
                                    sp += 4;
                                } else if (sf == 1 && sw == 2) {
                                    uint64_t sl;
                                    if (!readVarint(epl, eplLen, &sp, &sl) || sp + sl > eplLen)
                                        break;
                                    for (size_t i = 0; i + 4 <= sl && nv < 8; i += 4) {
                                        std::memcpy(&vals[nv++], epl + sp + i, 4);
                                    }
                                    sp += sl;
                                } else if (sf == 2 && sw == 0) {
                                    uint64_t sv;
                                    if (!readVarint(epl, eplLen, &sp, &sv)) break;
                                    status = static_cast<int>(sv);
                                } else {
                                    if (!skipPbField(epl, eplLen, &sp, sw)) break;
                                }
                            }

                            if ((sensorType == SensorType::ACCELEROMETER ||
                                 sensorType == SensorType::GYROSCOPE) &&
                                nv >= 3 && status > 0) {
                                int64_t now = boottimeNanos();
                                if (now <= lastTs) now = lastTs + 1;
                                lastTs = now;

                                Event ev{};
                                ev.sensorHandle = handle;
                                ev.sensorType = sensorType;
                                ev.timestamp = now;
                                EventPayload::Vec3 vec3 = {
                                        .x = vals[0],
                                        .y = vals[1],
                                        .z = vals[2],
                                        .status = toSensorStatus(status),
                                };
                                ev.payload.set<EventPayload::Tag::vec3>(vec3);
                                outEvents.push_back(ev);
                            } else if (sensorType == SensorType::LIGHT && nv >= 1) {
                                int64_t now = boottimeNanos();
                                if (now <= lastTs) now = lastTs + 1;
                                lastTs = now;

                                Event ev{};
                                ev.sensorHandle = handle;
                                ev.sensorType = sensorType;
                                ev.timestamp = now;
                                ev.payload.set<EventPayload::Tag::scalar>(std::max(0.0f, vals[0]));
                                outEvents.push_back(ev);
                            }
                        } else if (emid == kSnsProximityMsgIdEvent && epl != nullptr &&
                                   sensorType == SensorType::PROXIMITY) {
                            uint64_t proxType = 0;  // 0 = FAR, 1 = NEAR
                            size_t sp = 0;
                            while (sp < eplLen) {
                                uint64_t stag;
                                if (!readVarint(epl, eplLen, &sp, &stag)) break;
                                uint32_t sf = static_cast<uint32_t>(stag >> 3);
                                uint32_t sw = static_cast<uint32_t>(stag & 7);
                                if (sf == 1 && sw == 0) {
                                    readVarint(epl, eplLen, &sp, &proxType);
                                } else {
                                    if (!skipPbField(epl, eplLen, &sp, sw)) break;
                                }
                            }
                            int64_t now = boottimeNanos();
                            if (now <= lastTs) now = lastTs + 1;
                            lastTs = now;

                            Event ev{};
                            ev.sensorHandle = handle;
                            ev.sensorType = sensorType;
                            ev.timestamp = now;
                            ev.payload.set<EventPayload::Tag::scalar>(proxType == 1 ? 0.0f : 5.0f);
                            outEvents.push_back(ev);
                        }
                        p += el;
                    } else {
                        if (!skipPbField(pb, plen, &p, w)) break;
                    }
                }
            }
        }
        pos += l;
    }

    if (!outEvents.empty()) {
        {
            std::lock_guard<std::mutex> lock(mStateLock);
            auto it = mSensors.find(handle);
            if (it != mSensors.end()) {
                it->second.lastTimestampNs = lastTs;
            }
        }
        postEvents(outEvents, isWakeUp);
    }
}

void PlanckSensors::pollLoop() {
    uint8_t rx[8192];
    while (!mStop.load()) {
        std::vector<struct pollfd> pfds;
        std::vector<int32_t> handles;

        pfds.push_back({mWakeFd, POLLIN, 0});
        handles.push_back(-1);

        {
            std::lock_guard<std::mutex> lock(mStateLock);
            for (const auto& [handle, slot] : mSensors) {
                if (slot.qrtrFd >= 0) {
                    pfds.push_back({slot.qrtrFd, POLLIN, 0});
                    handles.push_back(handle);
                }
            }
        }

        int ret = poll(pfds.data(), pfds.size(), 500);
        if (ret <= 0) continue;

        if (pfds[0].revents & POLLIN) {
            uint64_t v = 0;
            ssize_t ignored = read(mWakeFd, &v, sizeof(v));
            (void)ignored;
        }

        for (size_t i = 1; i < pfds.size(); ++i) {
            if (pfds[i].revents & POLLIN) {
                while (true) {
                    ssize_t n = recv(pfds[i].fd, rx, sizeof(rx), MSG_DONTWAIT);
                    if (n <= 0) break;
                    handleQrtrPacket(handles[i], rx, static_cast<size_t>(n));
                }
            }
        }
    }
}

::ndk::ScopedAStatus PlanckSensors::activate(int32_t in_sensorHandle, bool in_enabled) {
    std::lock_guard<std::mutex> lock(mStateLock);
    auto it = mSensors.find(in_sensorHandle);
    if (it == mSensors.end()) {
        return ::ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    it->second.enabled = in_enabled;
    if (in_enabled) {
        startSensorLocked(it->second);
    } else {
        stopSensorLocked(it->second);
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus PlanckSensors::batch(int32_t in_sensorHandle, int64_t in_samplingPeriodNs,
                                          int64_t /* in_maxReportLatencyNs */) {
    std::lock_guard<std::mutex> lock(mStateLock);
    auto it = mSensors.find(in_sensorHandle);
    if (it == mSensors.end()) {
        return ::ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    if (!it->second.isOnChange) {
        int64_t minNs = static_cast<int64_t>(it->second.info.minDelayUs) * 1000LL;
        int64_t maxNs = static_cast<int64_t>(it->second.info.maxDelayUs) * 1000LL;
        in_samplingPeriodNs = std::clamp(in_samplingPeriodNs, minNs, maxNs);
    }
    bool changed = (it->second.samplingPeriodNs != in_samplingPeriodNs);
    it->second.samplingPeriodNs = in_samplingPeriodNs;
    if (changed && it->second.enabled && it->second.qrtrFd >= 0) {
        sendSscConfigLocked(it->second);
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus PlanckSensors::configDirectReport(
        int32_t /* in_sensorHandle */, int32_t /* in_channelHandle */,
        ISensors::RateLevel /* in_rate */, int32_t* _aidl_return) {
    *_aidl_return = EX_UNSUPPORTED_OPERATION;
    return ::ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

::ndk::ScopedAStatus PlanckSensors::flush(int32_t in_sensorHandle) {
    bool isWakeUp = false;
    {
        std::lock_guard<std::mutex> lock(mStateLock);
        auto it = mSensors.find(in_sensorHandle);
        if (it == mSensors.end()) {
            return ::ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        }
        if (!it->second.enabled) {
            return ::ndk::ScopedAStatus::fromServiceSpecificError(
                    static_cast<int32_t>(BnSensors::ERROR_BAD_VALUE));
        }
        isWakeUp = it->second.isWakeUp;
    }

    Event ev{};
    ev.sensorHandle = in_sensorHandle;
    ev.sensorType = SensorType::META_DATA;
    EventPayload::MetaData meta = {
            .what = MetaDataEventType::META_DATA_FLUSH_COMPLETE,
    };
    ev.payload.set<EventPayload::Tag::meta>(meta);
    postEvents({ev}, isWakeUp);
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus PlanckSensors::getSensorsList(std::vector<SensorInfo>* _aidl_return) {
    std::lock_guard<std::mutex> lock(mStateLock);
    _aidl_return->clear();
    for (const auto& [_, slot] : mSensors) {
        _aidl_return->push_back(slot.info);
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus PlanckSensors::initialize(
        const MQDescriptor<Event, SynchronizedReadWrite>& in_eventQueueDescriptor,
        const MQDescriptor<int32_t, SynchronizedReadWrite>& in_wakeLockDescriptor,
        const std::shared_ptr<ISensorsCallback>& in_sensorsCallback) {
    LOG(INFO) << "PlanckSensors::initialize";

    {
        std::lock_guard<std::mutex> lock(mStateLock);
        for (auto& [_, slot] : mSensors) {
            slot.enabled = false;
            stopSensorLocked(slot);
        }
    }

    if (mReadWakeLockQueueRun.load()) {
        mReadWakeLockQueueRun.store(false);
        if (mWakeLockThread.joinable()) mWakeLockThread.join();
    }

    mCallback = in_sensorsCallback;
    ::ndk::ScopedAStatus result = ::ndk::ScopedAStatus::ok();

    {
        std::lock_guard<std::mutex> lock(mWriteLock);
        mEventQueue = std::make_unique<AidlMessageQueue<Event, SynchronizedReadWrite>>(
                in_eventQueueDescriptor, true /* resetPointers */);
        deleteEventFlagLocked();
        if (EventFlag::createEventFlag(mEventQueue->getEventFlagWord(), &mEventQueueFlag) !=
            ::android::OK) {
            result = ::ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        }
        mWakeLockQueue = std::make_unique<AidlMessageQueue<int32_t, SynchronizedReadWrite>>(
                in_wakeLockDescriptor, true /* resetPointers */);
        if (!mCallback || !mEventQueue || !mWakeLockQueue || mEventQueueFlag == nullptr) {
            result = ::ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        }
    }

    mReadWakeLockQueueRun.store(true);
    mWakeLockThread = std::thread(&PlanckSensors::readWakeLockFMQ, this);
    return result;
}

::ndk::ScopedAStatus PlanckSensors::injectSensorData(const Event& in_event) {
    if (in_event.sensorType == SensorType::ADDITIONAL_INFO) {
        return ::ndk::ScopedAStatus::ok();
    }
    return ::ndk::ScopedAStatus::fromServiceSpecificError(
            static_cast<int32_t>(BnSensors::ERROR_BAD_VALUE));
}

::ndk::ScopedAStatus PlanckSensors::registerDirectChannel(
        const ISensors::SharedMemInfo& /* in_mem */, int32_t* _aidl_return) {
    *_aidl_return = EX_UNSUPPORTED_OPERATION;
    return ::ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

::ndk::ScopedAStatus PlanckSensors::setOperationMode(ISensors::OperationMode in_mode) {
    if (in_mode == ISensors::OperationMode::NORMAL) {
        return ::ndk::ScopedAStatus::ok();
    }
    return ::ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

::ndk::ScopedAStatus PlanckSensors::unregisterDirectChannel(int32_t /* in_channelHandle */) {
    return ::ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

void PlanckSensors::postEvents(const std::vector<Event>& events, bool wakeup) {
    std::lock_guard<std::mutex> lock(mWriteLock);
    if (mEventQueue == nullptr || events.empty()) return;
    if (mEventQueue->write(events.data(), events.size())) {
        if (mEventQueueFlag == nullptr) return;
        mEventQueueFlag->wake(
                static_cast<uint32_t>(BnSensors::EVENT_QUEUE_FLAG_BITS_READ_AND_PROCESS));
        if (wakeup) {
            updateWakeLock(static_cast<int32_t>(events.size()), 0);
        }
    }
}

void PlanckSensors::deleteEventFlagLocked() {
    if (mEventQueueFlag != nullptr) {
        EventFlag::deleteEventFlag(&mEventQueueFlag);
        mEventQueueFlag = nullptr;
    }
}

void PlanckSensors::readWakeLockFMQ() {
    while (mReadWakeLockQueueRun.load()) {
        constexpr int64_t kReadTimeoutNs = 500'000'000LL;
        int32_t eventsHandled = 0;
        if (mWakeLockQueue != nullptr) {
            mWakeLockQueue->readBlocking(
                    &eventsHandled, 1, 0,
                    static_cast<uint32_t>(WAKE_LOCK_QUEUE_FLAG_BITS_DATA_WRITTEN),
                    kReadTimeoutNs);
            updateWakeLock(0, eventsHandled);
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
}

void PlanckSensors::updateWakeLock(int32_t eventsWritten, int32_t eventsHandled) {
    std::lock_guard<std::mutex> lock(mWakeLockLock);
    int32_t newVal = static_cast<int32_t>(mOutstandingWakeUpEvents) + eventsWritten - eventsHandled;
    mOutstandingWakeUpEvents = newVal < 0 ? 0 : static_cast<uint32_t>(newVal);

    if (eventsWritten > 0) {
        mAutoReleaseWakeLockTime = ::android::uptimeMillis() +
                                   static_cast<int64_t>(WAKE_LOCK_TIMEOUT_SECONDS) * 1000LL;
    }

    if (!mHasWakeLock && mOutstandingWakeUpEvents > 0 &&
        acquire_wake_lock(PARTIAL_WAKE_LOCK, kWakeLockName) == 0) {
        mHasWakeLock = true;
    } else if (mHasWakeLock) {
        if (::android::uptimeMillis() > mAutoReleaseWakeLockTime) {
            mOutstandingWakeUpEvents = 0;
        }
        if (mOutstandingWakeUpEvents == 0 && release_wake_lock(kWakeLockName) == 0) {
            mHasWakeLock = false;
        }
    }
}

}  // namespace aidl::android::hardware::sensors
