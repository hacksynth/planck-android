#define LOG_TAG "PlanckFingerprintMain"

#include <android-base/logging.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>

#include <cstdlib>
#include <string>

#include "FingerprintHal.h"

using aidl::android::hardware::biometrics::fingerprint::PlanckFingerprint;

int main(int /*argc*/, char** argv) {
    android::base::InitLogging(argv, android::base::LogdLogger(android::base::DEFAULT));
    ABinderProcess_setThreadPoolMaxThreadCount(0);

    auto hal = ndk::SharedRefBase::make<PlanckFingerprint>();
    if (!hal->init()) {
        LOG(ERROR) << "Failed to initialize Planck fingerprint hardware; exiting";
        return EXIT_FAILURE;
    }

    const std::string instance = std::string(PlanckFingerprint::descriptor) + "/default";
    binder_status_t status = AServiceManager_addService(hal->asBinder().get(), instance.c_str());
    CHECK_EQ(status, STATUS_OK) << "Failed to register " << instance;

    LOG(INFO) << "Registered " << instance;
    ABinderProcess_joinThreadPool();
    return EXIT_FAILURE;
}
