#define LOG_TAG "PlanckFingerprintQsee"

#include "QseeFingerprint.h"

#include <android-base/logging.h>
#include <android/log.h>
#include <dirent.h>

#define FP_LOGI(fmt, ...) __android_log_print(ANDROID_LOG_INFO, "PlanckFP", fmt, ##__VA_ARGS__)
#define FP_LOGE(fmt, ...) __android_log_print(ANDROID_LOG_ERROR, "PlanckFP", fmt, ##__VA_ARGS__)
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/bsg.h>
#include <poll.h>
#include <scsi/sg.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstring>

namespace planck::fp {
namespace {

constexpr const char* kDevicePath = "/dev/planck_fp";
constexpr const char* kTaPath = "/vendor/firmware/planck/FINGERPR.MBN";
constexpr const char* kFpDataDir = "/data/vendor/fingerprint";
constexpr const char* kGpfsDataRoot = "/data/vendor/fingerprint/tzdata/";
constexpr const char* kGpfsPersistRoot = "/data/vendor/fingerprint/tzpersist/";
// Adaptive template learning (0x9009) is opt-in. It has been observed to
// degrade the stored template over a few matches until every verify returns -1,
// which only a re-enroll recovers from. Touch this flag to re-enable it.
constexpr const char* kTemplateUpdateFlag = "/data/vendor/fingerprint/enable_template_update";

constexpr int kMaxTemplates = 5;

// planck_fp kernel UAPI (mirrors drivers/misc/planck_fp.c)
struct planck_fp_info {
    uint32_t qsee_version;
    uint32_t vendor_gpio;
    uint32_t irq_count;
    uint32_t irq_level;
    uint32_t power_on;
    uint32_t app_id;
};

struct planck_fp_lookup {
    char name[64];
    uint32_t app_id;
    int32_t err;
};

struct planck_fp_load_app {
    uint64_t image_ptr;
    uint32_t total_len;
    uint32_t mdt_len;
    uint32_t img_len;
    uint32_t app_id;
    uint64_t scm_result;
    uint64_t resp_type;
    uint64_t data;
};

struct planck_fp_send_cmd {
    uint32_t app_id;
    uint32_t req_len;
    uint32_t rsp_len;
    uint32_t reserved;
    uint64_t req_ptr;
    uint64_t rsp_ptr;
    uint64_t scm_result;
    uint64_t resp_type;
    uint64_t data;
};

struct planck_fp_listener_reg {
    uint32_t id;
    uint32_t size;
    uint64_t result;
};

struct planck_fp_listener_io {
    uint32_t id;
    uint32_t status;
    uint32_t len;
    uint32_t reserved;
    uint64_t buf_ptr;
    uint64_t result;
    uint64_t resp_type;
    uint64_t data;
};

constexpr unsigned char kIocMagic = 'P';
#define PLANCK_FP_IOC_GET_INFO _IOR(kIocMagic, 0x01, struct planck_fp_info)
#define PLANCK_FP_IOC_SET_POWER _IOW(kIocMagic, 0x02, uint32_t)
#define PLANCK_FP_IOC_RESET _IOW(kIocMagic, 0x03, uint32_t)
#define PLANCK_FP_IOC_LOOKUP_APP _IOWR(kIocMagic, 0x04, struct planck_fp_lookup)
#define PLANCK_FP_IOC_LOAD_APP _IOWR(kIocMagic, 0x05, struct planck_fp_load_app)
#define PLANCK_FP_IOC_SEND_CMD _IOWR(kIocMagic, 0x07, struct planck_fp_send_cmd)
#define PLANCK_FP_IOC_LISTENER_REGISTER _IOWR(kIocMagic, 0x0b, struct planck_fp_listener_reg)
#define PLANCK_FP_IOC_LISTENER_READ _IOW(kIocMagic, 0x0c, struct planck_fp_listener_io)
#define PLANCK_FP_IOC_LISTENER_RESPOND _IOWR(kIocMagic, 0x0d, struct planck_fp_listener_io)

// QSEE listener service IDs & buffer sizes
constexpr uint32_t kRpmbServiceId = 0x2000;
constexpr uint32_t kRpmbBufLen = 65536;
constexpr uint32_t kGpfsServiceId = 0x7000;
constexpr uint32_t kGpfsBufLen = 504 * 1024;
constexpr uint32_t kGpfsMaxData = 500 * 1024;

// Elan TA command IDs (ELAN_TA_CMD_DeCoder)
constexpr uint32_t kCmdElanInitMode = 0x8086;
constexpr uint32_t kCmdElanFpInit = 0x9001;
constexpr uint32_t kCmdWoeMode = 0x9002;
constexpr uint32_t kCmdSensingMode = 0x9003;
constexpr uint32_t kCmdCaptureEnroll = 0x9004;
constexpr uint32_t kCmdCaptureVerify = 0x9005;
constexpr uint32_t kCmdEnroll = 0x9006;
constexpr uint32_t kCmdVerify = 0x9007;
constexpr uint32_t kCmdGetRecognizedIdx = 0x9008;
constexpr uint32_t kCmdUpdateAll = 0x9009;
constexpr uint32_t kCmdIsFingerReleased = 0x9012;
constexpr uint32_t kCmdResetEnrollVerify = 0x9013;
constexpr uint32_t kCmdEnrollInit = 0x9016;
constexpr uint32_t kCmdRemoveTemplate = 0x9018;
constexpr uint32_t kCmdTemplateInit = 0x9019;
constexpr uint32_t kCmdGetAlgVersion = 0x9022;
constexpr uint32_t kCmdGetEnrollRemain = 0x9023;
constexpr uint32_t kCmdGetRecognizedFid = 0x9030;
constexpr uint32_t kCmdGetEnrollingFid = 0x9031;
constexpr uint32_t kCmdGetAuthId = 0x9034;
constexpr uint32_t kCmdIsExistFid = 0x9035;
constexpr uint32_t kCmdIsElanIc = 0x9045;
constexpr uint32_t kCmdReK = 0x9046;
constexpr uint32_t kCmdEnableIrq = 0x9047;
constexpr uint32_t kCmdDisableIrq = 0x9048;
constexpr uint32_t kCmdGetDuplicateFlag = 0x9050;
constexpr uint32_t kCmdReadTaVersion = 0x9805;

// UFS BSG / RPMB structures
constexpr uint32_t kRpmbBlkSize = 512;
constexpr uint32_t kUfsRpmbDevType = 9;
constexpr uint8_t kScsiReqSense = 0x03;
constexpr uint8_t kScsiSecIn = 0xA2;
constexpr uint8_t kScsiSecOut = 0xB5;
constexpr uint8_t kScsiSecProt = 0xEC;
constexpr uint16_t kScsiSecUfsProtId = 0x0001;

struct utp_upiu_header {
    uint32_t dword_0;
    uint32_t dword_1;
    uint32_t dword_2;
};

struct utp_upiu_query {
    uint8_t opcode;
    uint8_t idn;
    uint8_t index;
    uint8_t selector;
    uint16_t reserved_osf;
    uint16_t length;
    uint32_t value;
    uint32_t reserved[2];
};

struct utp_upiu_req {
    struct utp_upiu_header header;
    union {
        struct utp_upiu_query qr;
        uint8_t raw[20];
    };
};

struct ufs_bsg_request {
    uint32_t msgcode;
    struct utp_upiu_req upiu_req;
};

struct ufs_bsg_reply {
    uint32_t result;
    uint32_t reply_payload_rcv_len;
    struct utp_upiu_req upiu_rsp;
};

static inline uint32_t makeBeDword(uint8_t b3, uint8_t b2, uint8_t b1, uint8_t b0) {
    return htobe32((static_cast<uint32_t>(b3) << 24) | (static_cast<uint32_t>(b2) << 16) |
                   (static_cast<uint32_t>(b1) << 8) | b0);
}

struct __attribute__((packed)) TzRpmbInitReq {
    uint32_t cmd_id;
    uint32_t version;
};

struct __attribute__((packed)) TzRpmbInitResV1 {
    uint32_t cmd_id;
    uint32_t version;
    int32_t status;
    uint32_t num_sectors;
    uint32_t rel_wr_count;
};

struct __attribute__((packed)) TzRpmbInitResV2 {
    uint32_t cmd_id;
    uint32_t version;
    int32_t status;
    uint32_t num_sectors;
    uint32_t rel_wr_count;
    uint32_t dev_type;
    uint32_t reserved[4];
};

struct __attribute__((packed)) TzRpmbRwReq {
    uint32_t cmd_id;
    uint32_t num_sectors;
    uint32_t req_buff_len;
    uint32_t req_buff_offset;
    uint32_t version;
    uint32_t rel_wr_count;
};

struct __attribute__((packed)) TzRpmbRwRes {
    uint32_t cmd_id;
    int32_t status;
    uint32_t res_buff_len;
    uint32_t res_buff_offset;
    uint32_t version;
};

struct __attribute__((packed)) TzRpmbPartReq {
    uint32_t cmd_id;
    uint32_t version;
    uint32_t dev_id;
};

struct __attribute__((packed)) TzRpmbPartRsp {
    uint32_t cmd_id;
    uint32_t status;
    uint32_t num_partitions;
    uint32_t rsp_buff_offset;
};

struct __attribute__((packed)) GpfsReadReq {
    uint32_t cmd_id;
    char pathname[256];
    int32_t offset;
    uint32_t count;
};

struct __attribute__((packed)) GpfsReadRsp {
    uint32_t cmd_id;
    int32_t err;
    uint32_t num_bytes_read;
    uint8_t buf[kGpfsMaxData];
};

struct __attribute__((packed)) GpfsWriteReq {
    uint32_t cmd_id;
    char pathname[256];
    int32_t offset;
    uint32_t count;
    uint32_t backup;
    uint8_t buf[kGpfsMaxData];
};

struct __attribute__((packed)) GpfsWriteRsp {
    uint32_t cmd_id;
    int32_t err;
    uint32_t num_bytes_written;
};

struct __attribute__((packed)) GpfsRmReq {
    uint32_t cmd_id;
    char pathname[256];
};

struct __attribute__((packed)) GpfsRmRsp {
    uint32_t cmd_id;
    int32_t err;
};

struct __attribute__((packed)) GpfsMvReq {
    uint32_t cmd_id;
    char from[256];
    char to[256];
};

struct __attribute__((packed)) GpfsVerRsp {
    uint32_t cmd_id;
    uint32_t version;
    int32_t err;
};

void mkdirParents(const std::string& fullPath) {
    for (size_t pos = 1; pos < fullPath.size(); ++pos) {
        if (fullPath[pos] == '/') {
            std::string sub = fullPath.substr(0, pos);
            mkdir(sub.c_str(), 0770);
        }
    }
}

bool buildSafeGpfsPath(bool isPersist, const char* rawRel, std::string* out) {
    std::string rel(rawRel, strnlen(rawRel, 256));
    std::replace(rel.begin(), rel.end(), '\\', '/');

    if (rel.rfind("/persist/data/", 0) == 0) {
        isPersist = true;
        rel = rel.substr(14);
    } else if (rel.rfind("/persist/", 0) == 0) {
        isPersist = true;
        rel = rel.substr(9);
    } else if (rel.rfind("/data/misc/qsee/", 0) == 0) {
        isPersist = false;
        rel = rel.substr(16);
    } else if (rel.rfind("/data/", 0) == 0) {
        isPersist = false;
        rel = rel.substr(6);
    }

    while (!rel.empty() && rel.front() == '/') rel.erase(rel.begin());
    if (rel.empty() || rel.find("..") != std::string::npos) return false;

    *out = std::string(isPersist ? kGpfsPersistRoot : kGpfsDataRoot) + rel;
    return true;
}

int backupExistingFile(const std::string& path) {
    int src = open(path.c_str(), O_RDONLY);
    if (src < 0) return (errno == ENOENT) ? 0 : errno;

    std::string bak = path + ".bak";
    int dst = open(bak.c_str(), O_CREAT | O_WRONLY | O_TRUNC | O_SYNC, 0660);
    if (dst < 0) {
        int e = errno;
        close(src);
        return e;
    }

    uint8_t tmp[4096];
    int err = 0;
    for (;;) {
        ssize_t n = read(src, tmp, sizeof(tmp));
        if (n < 0) {
            err = errno;
            break;
        }
        if (n == 0) break;
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = write(dst, tmp + off, n - off);
            if (w <= 0) {
                err = errno;
                break;
            }
            off += w;
        }
        if (err) break;
    }

    close(dst);
    close(src);
    return err;
}

std::string findDeviceNode(const std::vector<const char*>& dirs, const char* suffix) {
    size_t slen = strlen(suffix);
    for (const char* dpath : dirs) {
        DIR* dir = opendir(dpath);
        if (!dir) continue;
        while (struct dirent* ent = readdir(dir)) {
            size_t len = strlen(ent->d_name);
            if (len >= slen && strcmp(ent->d_name + len - slen, suffix) == 0) {
                std::string res = std::string(dpath) + "/" + ent->d_name;
                closedir(dir);
                return res;
            }
        }
        closedir(dir);
    }
    return {};
}

int ufsBsgQueryDesc(const std::string& path, uint8_t idn, uint8_t index, uint8_t* buf,
                    uint16_t len) {
    int fd = open(path.c_str(), O_RDWR);
    if (fd < 0) {
        PLOG(ERROR) << "open(" << path << ") failed";
        return -errno;
    }

    ufs_bsg_request req{};
    ufs_bsg_reply rsp{};
    req.msgcode = 0x16;
    req.upiu_req.header.dword_0 = makeBeDword(0x16, 0, 0, 0);
    req.upiu_req.header.dword_1 = makeBeDword(0, 0x01, 0, 0);
    req.upiu_req.header.dword_2 = makeBeDword(0, 0, len >> 8, len & 0xff);
    req.upiu_req.qr.opcode = 0x01;
    req.upiu_req.qr.idn = idn;
    req.upiu_req.qr.index = index;
    req.upiu_req.qr.length = htobe16(len);

    sg_io_v4 io{};
    io.guard = 'Q';
    io.protocol = BSG_PROTOCOL_SCSI;
    io.subprotocol = BSG_SUB_PROTOCOL_SCSI_TRANSPORT;
    io.request_len = sizeof(req);
    io.request = reinterpret_cast<uintptr_t>(&req);
    io.response = reinterpret_cast<uintptr_t>(&rsp);
    io.max_response_len = sizeof(rsp);
    io.din_xfer_len = len;
    io.din_xferp = reinterpret_cast<uintptr_t>(buf);

    int r = ioctl(fd, SG_IO, &io);
    int savedErrno = errno;
    close(fd);
    if (r || io.info || rsp.result) {
        LOG(ERROR) << "ufsBsgQueryDesc(idn=" << static_cast<int>(idn) << ") failed: r=" << r
                   << " errno=" << savedErrno << " info=" << io.info << " rsp=" << rsp.result;
        return -EIO;
    }
    return 0;
}

int scsiBsgCmd(int fd, uint8_t* cdb, uint8_t cdbLen, void* buf, uint32_t len, bool fromDev) {
    uint8_t sense[96]{};
    sg_io_v4 io{};
    io.guard = 'Q';
    io.protocol = BSG_PROTOCOL_SCSI;
    io.subprotocol = BSG_SUB_PROTOCOL_SCSI_CMD;
    io.request_len = cdbLen;
    io.request = reinterpret_cast<uintptr_t>(cdb);
    io.response = reinterpret_cast<uintptr_t>(sense);
    io.max_response_len = sizeof(sense);
    if (fromDev) {
        io.din_xfer_len = len;
        io.din_xferp = reinterpret_cast<uintptr_t>(buf);
    } else {
        io.dout_xfer_len = len;
        io.dout_xferp = reinterpret_cast<uintptr_t>(buf);
    }

    int r = ioctl(fd, SG_IO, &io);
    if (r || io.info) {
        LOG(ERROR) << "scsiBsgCmd(op=0x" << std::hex << static_cast<int>(cdb[0]) << ") failed: r="
                   << std::dec << r << " errno=" << errno << " info=" << io.info
                   << " sk=0x" << std::hex << static_cast<int>(sense[2] & 0x0f);
        return -EIO;
    }
    return 0;
}

void fillSecCdb(uint8_t cdb[12], uint8_t op, uint32_t bytes) {
    memset(cdb, 0, 12);
    cdb[0] = op;
    cdb[1] = kScsiSecProt;
    cdb[2] = (kScsiSecUfsProtId >> 8) & 0xff;
    cdb[3] = kScsiSecUfsProtId & 0xff;
    cdb[6] = (bytes >> 24) & 0xff;
    cdb[7] = (bytes >> 16) & 0xff;
    cdb[8] = (bytes >> 8) & 0xff;
    cdb[9] = bytes & 0xff;
}

bool isCancelSignaled(int cancelFd) {
    if (cancelFd < 0) return false;
    pollfd p{cancelFd, POLLIN, 0};
    return poll(&p, 1, 0) > 0 && (p.revents & POLLIN);
}

}  // namespace

QseeFingerprint::QseeFingerprint() : mListenerBuf(kGpfsBufLen, 0) {}

QseeFingerprint::~QseeFingerprint() {
    if (mFd >= 0) close(mFd);
}

bool QseeFingerprint::init() {
    std::lock_guard<std::mutex> lock(mLock);
    if (mReady) return true;

    mkdir(kFpDataDir, 0770);
    mkdir(kGpfsDataRoot, 0770);
    mkdir(kGpfsPersistRoot, 0770);

    if (!openDeviceAndRegisterListeners()) return false;
    if (!loadOrAttachTa()) return false;
    if (!initElanSensor()) return false;

    mReady = true;
    FP_LOGI("ELAN7002 ready: app_id=%u ta=%s alg=%d", mAppId, mTaVersion.c_str(), mAlgVersion);
    return true;
}

bool QseeFingerprint::openDeviceAndRegisterListeners() {
    if (mFd < 0) {
        mFd = open(kDevicePath, O_RDWR | O_CLOEXEC);
        if (mFd < 0) {
            PLOG(ERROR) << "Failed to open " << kDevicePath;
            return false;
        }
    }

    planck_fp_info info{};
    if (ioctl(mFd, PLANCK_FP_IOC_GET_INFO, &info) == 0) {
        LOG(INFO) << "QSEE ver=0x" << std::hex << info.qsee_version << std::dec
                  << " vendor_gpio=" << info.vendor_gpio
                  << (info.vendor_gpio ? " (ELAN7002)" : " (GXFP61A2)");
        if (info.vendor_gpio == 0) {
            LOG(ERROR) << "Goodix GXFP61A2 variant is not yet implemented";
            return false;
        }
    }

    planck_fp_listener_reg regRpmb{kRpmbServiceId, kRpmbBufLen, 0};
    if (ioctl(mFd, PLANCK_FP_IOC_LISTENER_REGISTER, &regRpmb) < 0 && errno != EEXIST) {
        PLOG(ERROR) << "Failed to register RPMB listener 0x2000";
        return false;
    }

    planck_fp_listener_reg regGpfs{kGpfsServiceId, kGpfsBufLen, 0};
    if (ioctl(mFd, PLANCK_FP_IOC_LISTENER_REGISTER, &regGpfs) < 0 && errno != EEXIST) {
        PLOG(ERROR) << "Failed to register GPFS listener 0x7000";
        return false;
    }

    return true;
}

bool QseeFingerprint::drainInterruptedListener() {
    uint32_t lid = kGpfsServiceId;
    for (int i = 0; i < 64; ++i) {
        planck_fp_listener_io io{};
        io.id = lid;
        io.status = static_cast<uint32_t>(-1);
        int r = ioctl(mFd, PLANCK_FP_IOC_LISTENER_RESPOND, &io);
        if (r < 0 || io.result != 1) return true;
        lid = static_cast<uint32_t>(io.data);
    }
    return false;
}

bool QseeFingerprint::loadOrAttachTa() {
    uint32_t on = 1;
    uint32_t pulseMs = 15;
    if (ioctl(mFd, PLANCK_FP_IOC_SET_POWER, &on) < 0) {
        PLOG(ERROR) << "SET_POWER(1) failed";
        return false;
    }
    if (ioctl(mFd, PLANCK_FP_IOC_RESET, &pulseMs) < 0) {
        PLOG(ERROR) << "RESET(15) failed";
        return false;
    }

    planck_fp_lookup lk{};
    strncpy(lk.name, "fingerprint", sizeof(lk.name) - 1);
    ioctl(mFd, PLANCK_FP_IOC_LOOKUP_APP, &lk);
    if (lk.err == -EBUSY) {
        LOG(WARNING) << "QSEE busy from interrupted listener; draining...";
        drainInterruptedListener();
        memset(&lk, 0, sizeof(lk));
        strncpy(lk.name, "fingerprint", sizeof(lk.name) - 1);
        ioctl(mFd, PLANCK_FP_IOC_LOOKUP_APP, &lk);
    }

    if (lk.err == 0 && lk.app_id != 0) {
        mAppId = lk.app_id;
        LOG(INFO) << "Attached to running fingerprint TA app_id=" << mAppId;
        return true;
    }

    int afd = open(kTaPath, O_RDONLY | O_CLOEXEC);
    if (afd < 0) {
        PLOG(ERROR) << "Cannot open TA firmware " << kTaPath;
        return false;
    }
    struct stat st{};
    if (fstat(afd, &st) < 0 || st.st_size <= 0) {
        PLOG(ERROR) << "Invalid TA firmware stat";
        close(afd);
        return false;
    }

    std::vector<uint8_t> image(static_cast<size_t>(st.st_size));
    size_t got = 0;
    while (got < image.size()) {
        ssize_t n = read(afd, image.data() + got, image.size() - got);
        if (n <= 0) {
            PLOG(ERROR) << "Failed to read TA firmware";
            close(afd);
            return false;
        }
        got += static_cast<size_t>(n);
    }
    close(afd);

    planck_fp_load_app la{};
    la.image_ptr = reinterpret_cast<uintptr_t>(image.data());
    la.total_len = static_cast<uint32_t>(image.size());
    la.mdt_len = 0;
    la.img_len = static_cast<uint32_t>(image.size());

    if (ioctl(mFd, PLANCK_FP_IOC_LOAD_APP, &la) < 0 || la.app_id == 0) {
        PLOG(ERROR) << "LOAD_APP failed (scm_result=" << la.scm_result << ")";
        return false;
    }

    mAppId = la.app_id;
    LOG(INFO) << "Loaded " << kTaPath << " into QSEE as app_id=" << mAppId;
    return true;
}

bool QseeFingerprint::initElanSensor() {
    uint8_t rsp[256]{};
    int32_t v = 0;

    if (sendCmdLocked(kCmdElanInitMode, 0, 0, rsp, sizeof(rsp), &v) < 0 || v != 1) {
        LOG(ERROR) << "Elan init mode (0x8086) failed: " << v;
        return false;
    }

    if (sendCmdLocked(kCmdReadTaVersion, 0, 0, rsp, sizeof(rsp)) == 0) {
        rsp[sizeof(rsp) - 1] = '\0';
        mTaVersion = reinterpret_cast<const char*>(rsp);
    }

    if (sendCmdLocked(kCmdIsElanIc, 0, 0, rsp, sizeof(rsp), &v) < 0 || v <= 0) {
        LOG(ERROR) << "isElanIC (0x9045) failed: " << v;
        return false;
    }
    LOG(INFO) << "Detected Elan sensor IC code=" << v;

    if (sendCmdLocked(kCmdElanFpInit, 0, 0, rsp, sizeof(rsp), &v) < 0 || v != 0) {
        LOG(ERROR) << "ElanFP_Initialize (0x9001) failed: " << v;
        return false;
    }

    mAlgVersion = simpleCmdLocked(kCmdGetAlgVersion);
    simpleCmdLocked(kCmdTemplateInit, 0);
    mActiveUser = 0;
    simpleCmdLocked(kCmdWoeMode);
    return true;
}

bool QseeFingerprint::initUfsRpmbLocked() {
    if (mRpmbInited) return true;

    mUfsBsgPath = findDeviceNode({"/dev/bsg", "/dev"}, "ufs-bsg0");
    if (mUfsBsgPath.empty()) mUfsBsgPath = findDeviceNode({"/dev/bsg", "/dev"}, "ufs-bsg");
    mRpmbBsgPath = findDeviceNode({"/dev/bsg", "/dev"}, ":49476");
    if (mUfsBsgPath.empty() || mRpmbBsgPath.empty()) {
        LOG(ERROR) << "Missing UFS/RPMB BSG device nodes (ufs='" << mUfsBsgPath
                   << "', rpmb='" << mRpmbBsgPath << "')";
        return false;
    }

    uint8_t dev[0x40]{};
    uint8_t geo[0x48]{};
    uint8_t unit[0x23]{};
    if (ufsBsgQueryDesc(mUfsBsgPath, 0x00, 0, dev, sizeof(dev)) < 0 ||
        ufsBsgQueryDesc(mUfsBsgPath, 0x07, 0, geo, sizeof(geo)) < 0 ||
        ufsBsgQueryDesc(mUfsBsgPath, 0x02, 0xC4, unit, sizeof(unit)) < 0) {
        return false;
    }

    uint16_t spec = (static_cast<uint16_t>(dev[16]) << 8) | dev[17];
    mRpmbRelWr = geo[23] ? geo[23] : 1;
    if (spec < 0x300) {
        uint32_t blks = (static_cast<uint32_t>(unit[15]) << 24) |
                        (static_cast<uint32_t>(unit[16]) << 16) |
                        (static_cast<uint32_t>(unit[17]) << 8) | unit[18];
        mRpmbSectors = blks / 2;
    } else {
        mRpmbSectors = static_cast<uint32_t>(unit[19]) * 256;
    }

    int rfd = open(mRpmbBsgPath.c_str(), O_RDWR | O_SYNC | O_CLOEXEC);
    if (rfd < 0) {
        PLOG(ERROR) << "open(" << mRpmbBsgPath << ") failed";
        return false;
    }
    uint8_t cdb[6] = {kScsiReqSense, 0, 0, 0, 18, 0};
    uint8_t sbuf[18]{};
    scsiBsgCmd(rfd, cdb, sizeof(cdb), sbuf, sizeof(sbuf), true);
    close(rfd);

    mRpmbInited = true;
    LOG(INFO) << "UFS RPMB initialized (" << mRpmbBsgPath << ", sectors=" << mRpmbSectors
              << ", rel_wr=" << mRpmbRelWr << ")";
    return true;
}

int QseeFingerprint::handleRpmb(uint8_t* buf, uint32_t* outLen) {
    uint32_t cmdId = 0;
    memcpy(&cmdId, buf, sizeof(cmdId));
    if (!initUfsRpmbLocked()) return -1;

    if (cmdId == 0x101) {
        TzRpmbInitReq req{};
        memcpy(&req, buf, sizeof(req));
        if (req.version == 1) {
            TzRpmbInitResV1 res{0x101, 1, 0, mRpmbSectors, mRpmbRelWr};
            memcpy(buf, &res, sizeof(res));
            *outLen = sizeof(res);
        } else {
            TzRpmbInitResV2 res{0x101, 2, 0, mRpmbSectors, mRpmbRelWr, kUfsRpmbDevType, {0}};
            memcpy(buf, &res, sizeof(res));
            *outLen = sizeof(res);
        }
        return 0;
    }

    if (cmdId == 0x102) {
        TzRpmbRwReq req{};
        memcpy(&req, buf, sizeof(req));
        uint32_t blkCnt = req.num_sectors;
        uint32_t ntrans = (blkCnt + mRpmbRelWr - 1) / mRpmbRelWr;
        if (req.req_buff_offset + ntrans * kRpmbBlkSize > kRpmbBufLen ||
            sizeof(TzRpmbRwRes) + blkCnt * kRpmbBlkSize > kRpmbBufLen) {
            return -1;
        }
        std::vector<uint8_t> reqCopy(ntrans * kRpmbBlkSize);
        memcpy(reqCopy.data(), buf + req.req_buff_offset, reqCopy.size());

        uint8_t* respFrames = buf + sizeof(TzRpmbRwRes);
        int rfd = open(mRpmbBsgPath.c_str(), O_RDWR | O_SYNC | O_CLOEXEC);
        int ret = (rfd < 0) ? -1 : 0;
        uint32_t rem = blkCnt;
        for (uint32_t i = 0; ret == 0 && i < ntrans; ++i) {
            uint32_t n = std::min(rem, mRpmbRelWr);
            uint8_t cdb[12];
            fillSecCdb(cdb, kScsiSecOut, kRpmbBlkSize);
            ret = scsiBsgCmd(rfd, cdb, 12, reqCopy.data() + i * kRpmbBlkSize, kRpmbBlkSize, false);
            if (ret == 0) {
                fillSecCdb(cdb, kScsiSecIn, n * kRpmbBlkSize);
                ret = scsiBsgCmd(rfd, cdb, 12, respFrames, n * kRpmbBlkSize, true);
            }
            respFrames += n * kRpmbBlkSize;
            rem -= n;
        }
        if (rfd >= 0) close(rfd);

        TzRpmbRwRes res{req.cmd_id, ret, blkCnt * kRpmbBlkSize, sizeof(TzRpmbRwRes), req.version};
        memcpy(buf, &res, sizeof(res));
        *outLen = sizeof(res) + res.res_buff_len;
        return 0;
    }

    if (cmdId == 0x103) {
        TzRpmbRwReq req{};
        memcpy(&req, buf, sizeof(req));
        uint32_t blkCnt = req.num_sectors;
        uint32_t per = req.rel_wr_count ? req.rel_wr_count : 1;
        if (per > mRpmbRelWr || req.req_buff_offset + blkCnt * kRpmbBlkSize > kRpmbBufLen) {
            return -1;
        }
        uint32_t ntrans = blkCnt / per;
        std::vector<uint8_t> reqCopy(blkCnt * kRpmbBlkSize);
        memcpy(reqCopy.data(), buf + req.req_buff_offset, reqCopy.size());

        uint8_t resRegReq[kRpmbBlkSize]{};
        resRegReq[511] = 0x05;

        uint8_t* respFrame = buf + sizeof(TzRpmbRwRes);
        int rfd = open(mRpmbBsgPath.c_str(), O_RDWR | O_SYNC | O_CLOEXEC);
        int ret = (rfd < 0) ? -1 : 0;
        for (uint32_t i = 0; ret == 0 && i < ntrans; ++i) {
            uint8_t cdb[12];
            fillSecCdb(cdb, kScsiSecOut, per * kRpmbBlkSize);
            ret = scsiBsgCmd(rfd, cdb, 12, reqCopy.data() + i * per * kRpmbBlkSize,
                             per * kRpmbBlkSize, false);
            if (ret == 0) {
                fillSecCdb(cdb, kScsiSecOut, kRpmbBlkSize);
                ret = scsiBsgCmd(rfd, cdb, 12, resRegReq, kRpmbBlkSize, false);
            }
            if (ret == 0) {
                fillSecCdb(cdb, kScsiSecIn, kRpmbBlkSize);
                ret = scsiBsgCmd(rfd, cdb, 12, respFrame, kRpmbBlkSize, true);
            }
        }
        if (rfd >= 0) close(rfd);

        TzRpmbRwRes res{req.cmd_id, ret, kRpmbBlkSize, sizeof(TzRpmbRwRes), req.version};
        memcpy(buf, &res, sizeof(res));
        *outLen = sizeof(res) + res.res_buff_len;
        return 0;
    }

    if (cmdId == 0x104) {
        TzRpmbPartReq req{};
        memcpy(&req, buf, sizeof(req));
        TzRpmbPartRsp rsp{req.cmd_id, static_cast<uint32_t>(-1), 0, sizeof(rsp)};
        memcpy(buf, &rsp, sizeof(rsp));
        *outLen = sizeof(rsp);
        return 0;
    }

    LOG(WARNING) << "Unknown RPMB listener cmd=0x" << std::hex << cmdId;
    return -1;
}

int QseeFingerprint::handleGpfs(uint8_t* buf, uint32_t* outLen) {
    uint32_t cmdId = 0;
    memcpy(&cmdId, buf, sizeof(cmdId));

    if (cmdId == 0x0c) {
        GpfsVerRsp rsp{0x0c, 2, 0};
        memcpy(buf, &rsp, sizeof(rsp));
        *outLen = sizeof(rsp);
        return 0;
    }

    if (cmdId == 0x00 || cmdId == 0x04 || cmdId == 0x08) {
        GpfsReadReq req{};
        memcpy(&req, buf, sizeof(req));
        std::string path;
        auto* rsp = reinterpret_cast<GpfsReadRsp*>(buf);
        int err = 0;
        uint32_t got = 0;

        if (!buildSafeGpfsPath(cmdId == 0x08, req.pathname, &path)) {
            err = EINVAL;
        } else {
            uint32_t want = std::min(req.count, kGpfsMaxData);
            int f = open(path.c_str(), O_RDONLY | O_CLOEXEC);
            if (f < 0) {
                err = errno;
            } else {
                if (lseek(f, req.offset, SEEK_SET) < 0) {
                    err = errno;
                } else {
                    while (got < want) {
                        ssize_t n = read(f, rsp->buf + got, want - got);
                        if (n < 0) {
                            err = errno;
                            break;
                        }
                        if (n == 0) break;
                        got += static_cast<uint32_t>(n);
                    }
                }
                close(f);
            }
        }
        rsp->cmd_id = cmdId;
        rsp->err = err;
        rsp->num_bytes_read = err ? 0 : got;
        *outLen = 12 + rsp->num_bytes_read;
        return 0;
    }

    if (cmdId == 0x01 || cmdId == 0x05 || cmdId == 0x09) {
        auto* req = reinterpret_cast<GpfsWriteReq*>(buf);
        char rawPath[256];
        memcpy(rawPath, req->pathname, sizeof(rawPath));
        int32_t off = req->offset;
        uint32_t cnt = std::min(req->count, kGpfsMaxData);
        bool doBackup = (req->backup != 0);

        std::string path;
        int err = 0;
        uint32_t wrote = 0;
        if (!buildSafeGpfsPath(cmdId == 0x09, rawPath, &path)) {
            err = EINVAL;
        } else {
            mkdirParents(path);
            if (doBackup) {
                err = backupExistingFile(path);
            }
            if (err == 0) {
                int f = open(path.c_str(), O_CREAT | O_RDWR | O_SYNC | O_CLOEXEC, 0660);
                if (f < 0) {
                    err = errno;
                } else {
                    if (lseek(f, off, SEEK_SET) < 0) {
                        err = errno;
                    } else {
                        while (wrote < cnt) {
                            ssize_t n = write(f, req->buf + wrote, cnt - wrote);
                            if (n <= 0) {
                                err = errno;
                                break;
                            }
                            wrote += static_cast<uint32_t>(n);
                        }
                    }
                    close(f);
                }
            }
        }
        GpfsWriteRsp rsp{cmdId, err, err ? 0 : wrote};
        memcpy(buf, &rsp, sizeof(rsp));
        *outLen = sizeof(rsp);
        return 0;
    }

    if (cmdId == 0x02 || cmdId == 0x06 || cmdId == 0x0a) {
        GpfsRmReq req{};
        memcpy(&req, buf, sizeof(req));
        std::string path;
        int err = 0;
        if (!buildSafeGpfsPath(cmdId == 0x0a, req.pathname, &path)) {
            err = EINVAL;
        } else if (unlink(path.c_str()) < 0) {
            err = errno;
        }
        GpfsRmRsp rsp{cmdId, err};
        memcpy(buf, &rsp, sizeof(rsp));
        *outLen = sizeof(rsp);
        return 0;
    }

    if (cmdId == 0x03 || cmdId == 0x07 || cmdId == 0x0b) {
        GpfsMvReq req{};
        memcpy(&req, buf, sizeof(req));
        std::string p1, p2;
        int err = 0;
        if (!buildSafeGpfsPath(cmdId == 0x0b, req.from, &p1) ||
            !buildSafeGpfsPath(cmdId == 0x0b, req.to, &p2)) {
            err = EINVAL;
        } else {
            mkdirParents(p2);
            if (rename(p1.c_str(), p2.c_str()) < 0) err = errno;
        }
        GpfsRmRsp rsp{cmdId, err};
        memcpy(buf, &rsp, sizeof(rsp));
        *outLen = sizeof(rsp);
        return 0;
    }

    LOG(WARNING) << "Unknown GPFS listener cmd=0x" << std::hex << cmdId;
    GpfsRmRsp rsp{cmdId, -1};
    memcpy(buf, &rsp, sizeof(rsp));
    *outLen = sizeof(rsp);
    return 0;
}

int QseeFingerprint::sendCmdLocked(uint32_t cmdId, uint32_t p1, uint32_t p2, uint8_t* rsp,
                                   uint32_t rspLen, int32_t* outWord0) {
    if (mFd < 0 || mAppId == 0) return -ENODEV;

    uint32_t req[16]{};
    req[0] = cmdId;
    req[2] = p1;
    req[3] = p2;
    memset(rsp, 0, rspLen);

    planck_fp_send_cmd sc{};
    sc.app_id = mAppId;
    sc.req_len = sizeof(req);
    sc.rsp_len = rspLen;
    sc.req_ptr = reinterpret_cast<uintptr_t>(req);
    sc.rsp_ptr = reinterpret_cast<uintptr_t>(rsp);

    int r = ioctl(mFd, PLANCK_FP_IOC_SEND_CMD, &sc);
    uint64_t res = sc.scm_result;
    uint64_t data = sc.data;

    int guard = 0;
    while (r == 0 && res == 1 && guard++ < 256) {
        uint32_t lid = static_cast<uint32_t>(data);
        uint32_t rsz = (lid == kGpfsServiceId) ? kGpfsBufLen : kRpmbBufLen;

        planck_fp_listener_io io{};
        io.id = lid;
        io.len = rsz;
        io.buf_ptr = reinterpret_cast<uintptr_t>(mListenerBuf.data());
        if (ioctl(mFd, PLANCK_FP_IOC_LISTENER_READ, &io) < 0) {
            PLOG(ERROR) << "LISTENER_READ(0x" << std::hex << lid << ") failed";
            r = -1;
            break;
        }

        uint32_t wlen = 0;
        int st = -1;
        if (lid == kRpmbServiceId) {
            st = handleRpmb(mListenerBuf.data(), &wlen);
        } else if (lid == kGpfsServiceId) {
            st = handleGpfs(mListenerBuf.data(), &wlen);
        } else {
            LOG(WARNING) << "Unhandled QSEE listener id=0x" << std::hex << lid;
        }

        memset(&io, 0, sizeof(io));
        io.id = lid;
        io.status = static_cast<uint32_t>(st);
        io.len = wlen;
        io.buf_ptr = reinterpret_cast<uintptr_t>(mListenerBuf.data());
        r = ioctl(mFd, PLANCK_FP_IOC_LISTENER_RESPOND, &io);
        res = io.result;
        data = io.data;
    }

    if (r < 0 || res != 0) {
        LOG(ERROR) << "TA cmd 0x" << std::hex << cmdId << " failed: ioctl=" << std::dec << r
                   << " res=" << res;
        return -EIO;
    }

    if (outWord0 && rspLen >= 4) {
        memcpy(outWord0, rsp, 4);
    }
    return 0;
}

int32_t QseeFingerprint::simpleCmdLocked(uint32_t cmdId, uint32_t p1, uint32_t p2) {
    uint8_t rsp[64]{};
    int32_t v = -1;
    if (sendCmdLocked(cmdId, p1, p2, rsp, sizeof(rsp), &v) < 0) return -1;
    return v;
}

void QseeFingerprint::clearPendingIrqsLocked() {
    pollfd p{mFd, POLLIN, 0};
    uint32_t cnt = 0;
    while (poll(&p, 1, 0) > 0 && (p.revents & POLLIN)) {
        if (read(mFd, &cnt, sizeof(cnt)) <= 0) break;
    }
}

bool QseeFingerprint::selectUser(int32_t userId) {
    std::lock_guard<std::mutex> lock(mLock);
    if (!mReady) return false;
    if (mActiveUser == userId) return true;
    int32_t ret = simpleCmdLocked(kCmdTemplateInit, static_cast<uint32_t>(userId));
    if (ret != 0) {
        LOG(WARNING) << "template_Initialize(" << userId << ") returned " << ret;
    }
    mActiveUser = userId;
    return true;
}

CaptureResult QseeFingerprint::waitAndCapture(bool forEnroll, int cancelFd) {
    int fpFd = -1;
    {
        std::lock_guard<std::mutex> lock(mLock);
        if (!mReady) return CaptureResult::HW_ERROR;
        simpleCmdLocked(kCmdWoeMode);
        simpleCmdLocked(kCmdEnableIrq);
        clearPendingIrqsLocked();
        fpFd = mFd;
    }

    // Block in poll() without holding mLock so cancel/control paths stay responsive.
    for (;;) {
        pollfd pfds[2] = {
            {fpFd, POLLIN, 0},
            {cancelFd, POLLIN, 0},
        };
        int nfds = (cancelFd >= 0) ? 2 : 1;
        int pr = poll(pfds, nfds, -1);
        if (pr < 0) {
            if (errno == EINTR) continue;
            return CaptureResult::HW_ERROR;
        }
        if (nfds == 2 && (pfds[1].revents & POLLIN)) {
            return CaptureResult::CANCELED;
        }
        if (pfds[0].revents & POLLIN) {
            uint32_t cnt = 0;
            (void)read(fpFd, &cnt, sizeof(cnt));
            break;
        }
    }

    if (isCancelSignaled(cancelFd)) return CaptureResult::CANCELED;

    // Brief settle delay after WOE edge IRQ so the fingertip lands flat on the
    // narrow side-mounted sensor instead of capturing a grazing partial edge.
    if (cancelFd >= 0) {
        pollfd p{cancelFd, POLLIN, 0};
        if (poll(&p, 1, 50) > 0) return CaptureResult::CANCELED;
    } else {
        usleep(50000);
    }

    {
        std::lock_guard<std::mutex> lock(mLock);
        simpleCmdLocked(kCmdSensingMode);
    }

    return captureNextFrame(forEnroll, cancelFd);
}

CaptureResult QseeFingerprint::captureNextFrame(bool forEnroll, int cancelFd) {
    uint32_t capCmd = forEnroll ? kCmdCaptureEnroll : kCmdCaptureVerify;
    CaptureResult last = CaptureResult::UNSTABLE;
    for (int tries = 0; tries < 6; ++tries) {
        if (isCancelSignaled(cancelFd)) return CaptureResult::CANCELED;
        int32_t ret = -1;
        int32_t qual = 0, area = 0;
        {
            std::lock_guard<std::mutex> lock(mLock);
            ret = simpleCmdLocked(capCmd, 0, 0);
            qual = simpleCmdLocked(0x9803);
            area = simpleCmdLocked(0x9029);
        }
        FP_LOGI("capture(0x%x) try=%d ret=%d qual=%d area=%d", capCmd, tries, ret, qual, area);
        last = static_cast<CaptureResult>(ret);
        if (ret == 0) return CaptureResult::OK;
        if (ret == static_cast<int32_t>(CaptureResult::NO_FINGER)) {
            return CaptureResult::NO_FINGER;
        }
        if (ret == static_cast<int32_t>(CaptureResult::NEEDS_REK) ||
            ret == static_cast<int32_t>(CaptureResult::ESD)) {
            std::lock_guard<std::mutex> lock(mLock);
            simpleCmdLocked(kCmdReK);
            return last;
        }
        if (cancelFd >= 0) {
            pollfd p{cancelFd, POLLIN, 0};
            if (poll(&p, 1, 35) > 0) return CaptureResult::CANCELED;
        } else {
            usleep(35000);
        }
    }
    return last;
}

bool QseeFingerprint::isFingerReleased() {
    std::lock_guard<std::mutex> lock(mLock);
    if (!mReady) return true;
    int32_t r = simpleCmdLocked(kCmdIsFingerReleased);
    if (r == 2) {
        simpleCmdLocked(kCmdReK);
        return true;
    }
    return r == 1;
}

bool QseeFingerprint::waitFingerUp(int cancelFd, int timeoutMs) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        if (isCancelSignaled(cancelFd)) return false;
        int32_t r = 0;
        {
            std::lock_guard<std::mutex> lock(mLock);
            r = simpleCmdLocked(kCmdIsFingerReleased);
            if (r == 2) {
                simpleCmdLocked(kCmdReK);
                return true;
            }
        }
        if (r == 1) return true;
        if (cancelFd >= 0) {
            pollfd p{cancelFd, POLLIN, 0};
            if (poll(&p, 1, 40) > 0) return false;
        } else {
            usleep(40000);
        }
    }
    return true;
}

bool QseeFingerprint::beginEnroll(int32_t userId) {
    std::lock_guard<std::mutex> lock(mLock);
    if (!mReady) return false;
    if (mActiveUser != userId) {
        simpleCmdLocked(kCmdTemplateInit, static_cast<uint32_t>(userId));
        mActiveUser = userId;
    }
    simpleCmdLocked(kCmdResetEnrollVerify);
    simpleCmdLocked(kCmdEnrollInit, static_cast<uint32_t>(userId));
    return true;
}

EnrollStepResult QseeFingerprint::enrollStep() {
    std::lock_guard<std::mutex> lock(mLock);
    EnrollStepResult res{};
    if (!mReady) return res;
    res.enroll_ret = simpleCmdLocked(kCmdEnroll, 0, 0);
    res.remaining = simpleCmdLocked(kCmdGetEnrollRemain);
    res.fid = simpleCmdLocked(kCmdGetEnrollingFid);
    res.duplicate = (simpleCmdLocked(kCmdGetDuplicateFlag) != 0);
    return res;
}

void QseeFingerprint::resetEnrollVerifyState() {
    std::lock_guard<std::mutex> lock(mLock);
    if (!mReady) return;
    simpleCmdLocked(kCmdResetEnrollVerify);
}

VerifyResult QseeFingerprint::verifyCaptured() {
    std::lock_guard<std::mutex> lock(mLock);
    VerifyResult res{};
    if (!mReady) return res;
    int32_t enrolled = simpleCmdLocked(0x9015);
    int32_t v = simpleCmdLocked(kCmdVerify, 1, 0);
    int32_t idx = simpleCmdLocked(kCmdGetRecognizedIdx);
    int32_t fid = simpleCmdLocked(kCmdGetRecognizedFid);
    FP_LOGI("verifyCaptured: enrolled=%d verify_ret=%d idx=%d fid=%d", enrolled, v, idx, fid);
    if (v >= 0 && idx >= 0 && fid != 0) {
        res.fp_index = idx;
        res.fid = fid;
        res.matched = true;
    }
    return res;
}

void QseeFingerprint::updateTemplateAfterMatch() {
    std::lock_guard<std::mutex> lock(mLock);
    if (!mReady) return;
    if (access(kTemplateUpdateFlag, F_OK) != 0) {
        FP_LOGI("updateTemplateAfterMatch skipped: adaptive update disabled");
        return;
    }
    int32_t r = simpleCmdLocked(kCmdUpdateAll);
    FP_LOGI("updateTemplateAfterMatch (0x9009) -> %d", r);
}

std::vector<int32_t> QseeFingerprint::enumerateEnrollments(int32_t userId) {
    std::lock_guard<std::mutex> lock(mLock);
    std::vector<int32_t> out;
    if (!mReady) return out;
    if (mActiveUser != userId) {
        simpleCmdLocked(kCmdTemplateInit, static_cast<uint32_t>(userId));
        mActiveUser = userId;
    }
    for (int i = 0; i < kMaxTemplates; ++i) {
        int32_t fid = simpleCmdLocked(kCmdIsExistFid, static_cast<uint32_t>(i));
        if (fid != 0) out.push_back(fid);
    }
    return out;
}

std::vector<int32_t> QseeFingerprint::removeEnrollments(int32_t userId,
                                                        const std::vector<int32_t>& fids) {
    std::lock_guard<std::mutex> lock(mLock);
    std::vector<int32_t> removed;
    if (!mReady) return removed;
    if (mActiveUser != userId) {
        simpleCmdLocked(kCmdTemplateInit, static_cast<uint32_t>(userId));
        mActiveUser = userId;
    }
    for (int32_t target : fids) {
        for (int i = 0; i < kMaxTemplates; ++i) {
            int32_t fid = simpleCmdLocked(kCmdIsExistFid, static_cast<uint32_t>(i));
            if (fid != 0 && fid == target) {
                int32_t r = simpleCmdLocked(kCmdRemoveTemplate, static_cast<uint32_t>(userId),
                                            static_cast<uint32_t>(i));
                LOG(INFO) << "removeEnrollments(user=" << userId << ", idx=" << i
                          << ", fid=" << target << ") -> " << r;
                removed.push_back(target);
                break;
            }
        }
    }
    return removed;
}

int64_t QseeFingerprint::getAuthenticatorId(int32_t userId, bool generateNew) {
    std::lock_guard<std::mutex> lock(mLock);
    if (!mReady) return 0;
    if (mActiveUser != userId) {
        simpleCmdLocked(kCmdTemplateInit, static_cast<uint32_t>(userId));
        mActiveUser = userId;
    }
    int32_t id = simpleCmdLocked(kCmdGetAuthId, generateNew ? 1 : 0);
    if (id == 0) {
        id = simpleCmdLocked(kCmdGetAuthId, 1);
    }
    if (id == 0) return 1;
    return static_cast<int64_t>(static_cast<uint32_t>(id));
}

void QseeFingerprint::enterIdle() {
    std::lock_guard<std::mutex> lock(mLock);
    if (!mReady) return;
    simpleCmdLocked(kCmdDisableIrq);
    simpleCmdLocked(kCmdWoeMode);
}

}  // namespace planck::fp
