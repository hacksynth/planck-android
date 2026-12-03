/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Entry point for HUAWEI MateBook E 2019 (planck) SLPI Sensors AIDL HAL.
 */

#include "SensorsHal.h"

#include <android-base/logging.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>

using aidl::android::hardware::sensors::PlanckSensors;

int main(int /* argc */, char** argv) {
    android::base::InitLogging(argv, android::base::LogdLogger(android::base::SYSTEM));
    ABinderProcess_setThreadPoolMaxThreadCount(0);

    auto service = ndk::SharedRefBase::make<PlanckSensors>();
    const std::string instance = std::string(PlanckSensors::descriptor) + "/default";
    binder_status_t status =
            AServiceManager_addService(service->asBinder().get(), instance.c_str());
    CHECK_EQ(status, STATUS_OK);

    LOG(INFO) << "Registered " << instance;
    ABinderProcess_joinThreadPool();
    return EXIT_FAILURE;
}
