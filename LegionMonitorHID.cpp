// Copyright (c) 2026 KSLengYu
// SPDX-License-Identifier: BSD-2-Clause

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/graphics/IOFramebuffer.h>
#include <IOKit/graphics/IODisplay.h>
#include <IOKit/hid/IOHIDDevice.h>
#include <IOKit/i2c/IOI2CInterface.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <mach/kmod.h>
#include <stdint.h>
#include <string.h>

#define LMH_LOG(fmt, ...) IOLog("LegionMonitorHID: " fmt "\n", ##__VA_ARGS__)

static const uint8_t kVcpBrightness = 0x10;
static const uint16_t kDdcMaxDefault = 100;
static const uint16_t kHidBrightMin = 4;
static const uint16_t kHidBrightMax = 400;
static const uint16_t kHidBrightDefault = 200;
static const uint32_t kMaxScanAttempts = 60;
static const uint64_t kScanIntervalMs = 150;
static const uint64_t kUnpluggedPollMs = 1000;
static const uint64_t kHotplugPollMs = 2000;

// USB Monitor Control Class (0x80/0x01) + EDID Feature Report (ID 1, 128B)
// + VESA Virtual Controls Brightness Feature Report (ID 2, 0x82/0x10, 16-bit 4..400, UnitExponent 0).
static const uint8_t kMonitorReportDescriptor[] = {
    0x05, 0x80,       // Usage Page (USB Monitor)
    0x09, 0x01,       // Usage (Monitor Control)
    0xA1, 0x01,       // Collection (Application)
    0x85, 0x01,       //   Report ID (1)
    0x09, 0x02,       //   Usage (EDID Information)
    0x15, 0x00,       //   Logical Minimum (0)
    0x26, 0xFF, 0x00, //   Logical Maximum (255)
    0x75, 0x08,       //   Report Size (8)
    0x95, 0x80,       //   Report Count (128)
    0xB1, 0x02,       //   Feature (Data, Variable, Absolute)
    0x05, 0x82,       //   Usage Page (VESA Virtual Controls)
    0x85, 0x02,       //   Report ID (2)
    0x09, 0x10,       //   Usage (Brightness)
    0x15, 0x04,       //   Logical Minimum (4)
    0x26, 0x90, 0x01, //   Logical Maximum (400)
    0x55, 0x00,       //   Unit Exponent (0)
    0x75, 0x10,       //   Report Size (16)
    0x95, 0x01,       //   Report Count (1)
    0xB1, 0x02,       //   Feature (Data, Variable, Absolute)
    0xC0              // End Collection
};

static uint16_t ddcToHid(uint16_t cur, uint16_t maxVal) {
    uint16_t m = maxVal > 0 ? maxVal : kDdcMaxDefault;
    uint16_t c = cur > m ? m : cur;
    uint32_t span = static_cast<uint32_t>(kHidBrightMax - kHidBrightMin);
    uint32_t val = kHidBrightMin + (static_cast<uint32_t>(c) * span + (m / 2U)) / m;
    if (val < kHidBrightMin) {
        val = kHidBrightMin;
    } else if (val > kHidBrightMax) {
        val = kHidBrightMax;
    }
    return static_cast<uint16_t>(val);
}

static uint16_t hidToDdc(uint16_t hidVal, uint16_t maxVal) {
    uint16_t m = maxVal > 0 ? maxVal : kDdcMaxDefault;
    uint16_t h = hidVal;
    if (h < kHidBrightMin) {
        h = kHidBrightMin;
    } else if (h > kHidBrightMax) {
        h = kHidBrightMax;
    }
    uint32_t span = static_cast<uint32_t>(kHidBrightMax - kHidBrightMin);
    uint32_t val = (static_cast<uint32_t>(h - kHidBrightMin) * m + (span / 2U)) / span;
    if (val > m) {
        val = m;
    }
    return static_cast<uint16_t>(val);
}

class LegionMonitorHID : public IOHIDDevice {
    OSDeclareDefaultStructors(LegionMonitorHID)

public:
    bool initWithDisplay(IOFramebuffer *framebuffer,
                         const uint8_t edid[128],
                         uint32_t vendorId,
                         uint32_t productId,
                         uint32_t serialNumber,
                         const char *containerUuidStr);

    bool handleStart(IOService *provider) override;
    void handleStop(IOService *provider) override;
    bool willTerminate(IOService *provider, IOOptionBits options) override;
    void free() override;

    OSString *newTransportString() const override;
    OSString *newManufacturerString() const override;
    OSString *newProductString() const override;
    OSString *newSerialNumberString() const override;
    OSNumber *newVendorIDNumber() const override;
    OSNumber *newProductIDNumber() const override;
    OSNumber *newVersionNumber() const override;
    OSNumber *newPrimaryUsagePageNumber() const override;
    OSNumber *newPrimaryUsageNumber() const override;

    IOReturn newReportDescriptor(IOMemoryDescriptor **descriptor) const override;

    using IOHIDDevice::getReport;
    using IOHIDDevice::setReport;
    IOReturn getReport(IOMemoryDescriptor *report,
                       IOHIDReportType reportType,
                       IOOptionBits options) override;
    IOReturn setReport(IOMemoryDescriptor *report,
                       IOHIDReportType reportType,
                       IOOptionBits options = 0) override;

private:
    IOFramebuffer *fFramebuffer;
    uint8_t fEdid[128];
    uint32_t fVendorId;
    uint32_t fProductId;
    uint32_t fSerialNumber;
    char fSerialStr[16];
    char fProductStr[16];
    char fContainerUuidStr[40];

    IOLock *fLock;
    thread_call_t fWriteCall;
    bool fStopping;
    bool fWorkerRunning;
    bool fPendingWrite;
    uint16_t fCachedHidBrightness;
    uint16_t fMaxBrightness;
    uint16_t fPendingHidBrightness;
    uint64_t fLastWriteNs;

    uint32_t fGetLogCount;
    uint32_t fSetLogCount;
    uint32_t fI2cLogCount;

    static void writeWorkerEntry(thread_call_param_t param0, thread_call_param_t param1);
    void runWriteWorker();
    void extractEdidProductName();
    uint64_t currentTimeNs() const;

    bool ddcGetBrightness(uint16_t *outCurrent, uint16_t *outMax);
    bool ddcSetBrightness(uint16_t value);
    bool withI2CInterface(bool (*fn)(IOService *owner, IOI2CInterface *iface, void *ctx), void *ctx);
};

class LegionMonitorHIDController : public IOService {
    OSDeclareDefaultStructors(LegionMonitorHIDController)

public:
    IOService *probe(IOService *provider, SInt32 *score) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    bool willTerminate(IOService *provider, IOOptionBits options) override;
    void free() override;

private:
    IOFramebuffer *fFramebuffer;
    LegionMonitorHID *fHidDevice;
    IODisplay *fTrackedDisplay;
    uint32_t fTrackedVid;
    uint32_t fTrackedPid;
    uint32_t fTrackedSn;
    IOLock *fLock;
    thread_call_t fScanCall;
    uint32_t fScanAttempts;
    uint32_t fPostPublishChecks;
    bool fHasSeenDisplay;
    bool fStopping;
    bool fScanRunning;

    static void scanWorkerEntry(thread_call_param_t param0, thread_call_param_t param1);
    void scanForDisplay();
    void scheduleScanDelay(uint64_t delayMs);
    void teardownChild();
    IODisplay *findExternalDisplay() const;
    static bool ensureDisplayContainerId(IODisplay *display,
                                         uint8_t outEdid128[128],
                                         uint32_t *outVid,
                                         uint32_t *outPid,
                                         uint32_t *outSn,
                                         char outUuidStr[40],
                                         bool verbose);
};

OSDefineMetaClassAndStructors(LegionMonitorHID, IOHIDDevice)
OSDefineMetaClassAndStructors(LegionMonitorHIDController, IOService)

// --- Helpers ---

uint64_t LegionMonitorHID::currentTimeNs() const {
    uint64_t absNow = 0;
    uint64_t ns = 0;
    clock_get_uptime(&absNow);
    absolutetime_to_nanoseconds(absNow, &ns);
    return ns;
}

void LegionMonitorHID::extractEdidProductName() {
    strlcpy(fProductStr, "External Monitor", sizeof(fProductStr));
    // Parse standard 18-byte detailed descriptor blocks at offsets 54, 72, 90, 108 for tag 0xFC.
    for (int off = 54; off <= 108; off += 18) {
        if (fEdid[off] == 0x00 && fEdid[off + 1] == 0x00 &&
            fEdid[off + 2] == 0x00 && fEdid[off + 3] == 0xFC) {
            char buf[14];
            size_t out = 0;
            for (int i = 5; i < 18 && out < sizeof(buf) - 1; ++i) {
                uint8_t c = fEdid[off + i];
                if (c == '\n' || c == '\r' || c == 0) {
                    break;
                }
                if (c >= 0x20 && c <= 0x7E) {
                    buf[out++] = static_cast<char>(c);
                }
            }
            while (out > 0 && buf[out - 1] == ' ') {
                --out;
            }
            buf[out] = '\0';
            if (out > 0) {
                strlcpy(fProductStr, buf, sizeof(fProductStr));
                return;
            }
        }
    }
}

bool LegionMonitorHID::initWithDisplay(IOFramebuffer *framebuffer,
                                       const uint8_t edid[128],
                                       uint32_t vendorId,
                                       uint32_t productId,
                                       uint32_t serialNumber,
                                       const char *containerUuidStr) {
    if (!IOHIDDevice::init(nullptr)) {
        return false;
    }

    fFramebuffer = framebuffer;
    if (fFramebuffer != nullptr) {
        fFramebuffer->retain();
    }
    memcpy(fEdid, edid, sizeof(fEdid));
    fVendorId = vendorId;
    fProductId = productId;
    fSerialNumber = serialNumber;
    snprintf(fSerialStr, sizeof(fSerialStr), "%08X", serialNumber);
    strlcpy(fContainerUuidStr, containerUuidStr ? containerUuidStr : "", sizeof(fContainerUuidStr));
    extractEdidProductName();

    fLock = nullptr;
    fWriteCall = nullptr;
    fStopping = false;
    fWorkerRunning = false;
    fPendingWrite = false;
    fCachedHidBrightness = kHidBrightDefault;
    fMaxBrightness = kDdcMaxDefault;
    fPendingHidBrightness = kHidBrightDefault;
    fLastWriteNs = 0;
    fGetLogCount = 0;
    fSetLogCount = 0;
    fI2cLogCount = 0;
    return true;
}

bool LegionMonitorHID::handleStart(IOService *provider) {
    if (!IOHIDDevice::handleStart(provider)) {
        return false;
    }

    fLock = IOLockAlloc();
    if (fLock == nullptr) {
        return false;
    }

    fWriteCall = thread_call_allocate(writeWorkerEntry, this);
    if (fWriteCall == nullptr) {
        IOLockFree(fLock);
        fLock = nullptr;
        return false;
    }

    if (fContainerUuidStr[0] != '\0') {
        setProperty("kUSBContainerID", fContainerUuidStr);
    }

    uint16_t cur = 50;
    uint16_t maxVal = kDdcMaxDefault;
    if (ddcGetBrightness(&cur, &maxVal)) {
        if (maxVal == 0) {
            maxVal = kDdcMaxDefault;
        }
        fMaxBrightness = maxVal;
        fCachedHidBrightness = ddcToHid(cur, maxVal);
        LMH_LOG("handleStart '%s' vid=0x%x pid=0x%x kUSBContainerID=%s initial DDC=%u/%u (hid=%u)",
                fProductStr, fVendorId, fProductId, fContainerUuidStr, cur, maxVal, fCachedHidBrightness);
    } else {
        LMH_LOG("handleStart '%s' vid=0x%x pid=0x%x kUSBContainerID=%s initial DDC unavailable, default hid=%u",
                fProductStr, fVendorId, fProductId, fContainerUuidStr, fCachedHidBrightness);
    }

    return true;
}

bool LegionMonitorHID::willTerminate(IOService *provider, IOOptionBits options) {
    if (fLock != nullptr) {
        IOLockLock(fLock);
        fStopping = true;
        IOLockUnlock(fLock);
    } else {
        fStopping = true;
    }
    if (fWriteCall != nullptr) {
        thread_call_cancel(fWriteCall);
    }
    return IOHIDDevice::willTerminate(provider, options);
}

void LegionMonitorHID::handleStop(IOService *provider) {
    if (fLock != nullptr) {
        IOLockLock(fLock);
        fStopping = true;
        IOLockUnlock(fLock);
    } else {
        fStopping = true;
    }

    if (fWriteCall != nullptr) {
        thread_call_cancel(fWriteCall);
        for (int i = 0; i < 100; ++i) {
            bool running = false;
            if (fLock != nullptr) {
                IOLockLock(fLock);
                running = fWorkerRunning;
                IOLockUnlock(fLock);
            }
            if (!running) {
                break;
            }
            IOSleep(10);
        }
    }

    IOHIDDevice::handleStop(provider);
}

void LegionMonitorHID::free() {
    if (fWriteCall != nullptr) {
        thread_call_free(fWriteCall);
        fWriteCall = nullptr;
    }
    if (fLock != nullptr) {
        IOLockFree(fLock);
        fLock = nullptr;
    }
    OSSafeReleaseNULL(fFramebuffer);
    IOHIDDevice::free();
}

OSString *LegionMonitorHID::newTransportString() const {
    return OSString::withCString("USB");
}

OSString *LegionMonitorHID::newManufacturerString() const {
    return OSString::withCString("LG Electronics");
}

OSString *LegionMonitorHID::newProductString() const {
    return OSString::withCString(fProductStr);
}

OSString *LegionMonitorHID::newSerialNumberString() const {
    return OSString::withCString(fSerialStr);
}

OSNumber *LegionMonitorHID::newVendorIDNumber() const {
    return OSNumber::withNumber(fVendorId, 32);
}

OSNumber *LegionMonitorHID::newProductIDNumber() const {
    return OSNumber::withNumber(fProductId, 32);
}

OSNumber *LegionMonitorHID::newVersionNumber() const {
    return OSNumber::withNumber(0x0203U, 32);
}

OSNumber *LegionMonitorHID::newPrimaryUsagePageNumber() const {
    return OSNumber::withNumber(0x80U, 32);
}

OSNumber *LegionMonitorHID::newPrimaryUsageNumber() const {
    return OSNumber::withNumber(0x01U, 32);
}

IOReturn LegionMonitorHID::newReportDescriptor(IOMemoryDescriptor **descriptor) const {
    if (descriptor == nullptr) {
        return kIOReturnBadArgument;
    }
    IOBufferMemoryDescriptor *buf = IOBufferMemoryDescriptor::withBytes(
        kMonitorReportDescriptor, sizeof(kMonitorReportDescriptor), kIODirectionOutIn);
    if (buf == nullptr) {
        return kIOReturnNoMemory;
    }
    *descriptor = buf;
    return kIOReturnSuccess;
}

IOReturn LegionMonitorHID::getReport(IOMemoryDescriptor *report,
                                     IOHIDReportType reportType,
                                     IOOptionBits options) {
    if (report == nullptr) {
        return kIOReturnBadArgument;
    }

    uint32_t reportID = static_cast<uint32_t>(options & 0xFFU);
    IOByteCount len = report->getLength();

    if (reportID == 1) {
        if (len >= 129) {
            uint8_t out[129];
            out[0] = 0x01;
            memcpy(out + 1, fEdid, 128);
            report->writeBytes(0, out, sizeof(out));
        } else if (len >= 128) {
            report->writeBytes(0, fEdid, 128);
        } else {
            return kIOReturnOverrun;
        }
        if (fGetLogCount < 30) {
            ++fGetLogCount;
            LMH_LOG("getReport id=1 EDID type=%d len=%llu",
                    static_cast<int>(reportType), static_cast<uint64_t>(len));
        }
        return kIOReturnSuccess;
    }

    if (reportID == 2) {
        uint16_t cached = kHidBrightDefault;
        uint16_t maxVal = kDdcMaxDefault;
        bool shouldRefresh = false;
        uint64_t nowNs = currentTimeNs();

        if (fLock != nullptr) {
            IOLockLock(fLock);
            cached = fCachedHidBrightness;
            maxVal = fMaxBrightness;
            if (!fPendingWrite && !fWorkerRunning && (nowNs - fLastWriteNs) > 1000000000ULL) {
                shouldRefresh = true;
            }
            IOLockUnlock(fLock);
        }

        if (shouldRefresh) {
            uint16_t ddcCur = 0;
            uint16_t ddcMax = maxVal;
            if (ddcGetBrightness(&ddcCur, &ddcMax)) {
                if (ddcMax == 0) {
                    ddcMax = kDdcMaxDefault;
                }
                uint16_t hidVal = ddcToHid(ddcCur, ddcMax);
                if (fLock != nullptr) {
                    IOLockLock(fLock);
                    if (!fPendingWrite) {
                        fCachedHidBrightness = hidVal;
                        fMaxBrightness = ddcMax;
                        cached = hidVal;
                    } else {
                        cached = fCachedHidBrightness;
                    }
                    IOLockUnlock(fLock);
                } else {
                    cached = hidVal;
                }
            }
        }

        uint8_t lo = static_cast<uint8_t>(cached & 0xFFU);
        uint8_t hi = static_cast<uint8_t>((cached >> 8) & 0xFFU);
        if (len >= 3) {
            uint8_t out[3] = { 0x02, lo, hi };
            report->writeBytes(0, out, sizeof(out));
        } else if (len == 2) {
            uint8_t out[2] = { lo, hi };
            report->writeBytes(0, out, sizeof(out));
        } else if (len == 1) {
            uint8_t out[1] = { lo };
            report->writeBytes(0, out, sizeof(out));
        } else {
            return kIOReturnBadArgument;
        }

        if (fGetLogCount < 30) {
            ++fGetLogCount;
            LMH_LOG("getReport id=2 hid=%u (bytes=%02x %02x) type=%d len=%llu",
                    cached, lo, hi, static_cast<int>(reportType), static_cast<uint64_t>(len));
        }
        return kIOReturnSuccess;
    }

    if (fGetLogCount < 30) {
        ++fGetLogCount;
        LMH_LOG("getReport unsupported id=%u type=%d len=%llu",
                reportID, static_cast<int>(reportType), static_cast<uint64_t>(len));
    }
    return kIOReturnUnsupported;
}

IOReturn LegionMonitorHID::setReport(IOMemoryDescriptor *report,
                                     IOHIDReportType reportType,
                                     IOOptionBits options) {
    if (report == nullptr) {
        return kIOReturnBadArgument;
    }

    uint32_t reportID = static_cast<uint32_t>(options & 0xFFU);
    IOByteCount len = report->getLength();
    uint8_t buf[8] = {};
    IOByteCount toRead = len < sizeof(buf) ? len : sizeof(buf);
    if (toRead > 0) {
        report->readBytes(0, buf, toRead);
    }
    if (reportID == 0 && toRead > 0) {
        reportID = buf[0];
    }

    if (reportID != 2) {
        if (fSetLogCount < 40) {
            ++fSetLogCount;
            LMH_LOG("setReport unsupported id=%u type=%d len=%llu",
                    reportID, static_cast<int>(reportType), static_cast<uint64_t>(len));
        }
        return kIOReturnUnsupported;
    }

    uint16_t rawVal = 0;
    if (toRead >= 3) {
        rawVal = static_cast<uint16_t>(
            static_cast<uint16_t>(buf[1]) | (static_cast<uint16_t>(buf[2]) << 8));
    } else if (toRead == 2) {
        rawVal = static_cast<uint16_t>(
            static_cast<uint16_t>(buf[0]) | (static_cast<uint16_t>(buf[1]) << 8));
    } else if (toRead == 1) {
        rawVal = static_cast<uint16_t>(buf[0]);
    } else {
        return kIOReturnBadArgument;
    }

    uint16_t clamped = rawVal;
    if (clamped < kHidBrightMin) {
        clamped = kHidBrightMin;
    } else if (clamped > kHidBrightMax) {
        clamped = kHidBrightMax;
    }

    bool shouldSchedule = false;
    if (fLock != nullptr) {
        IOLockLock(fLock);
        if (!fStopping) {
            fCachedHidBrightness = clamped;
            fPendingHidBrightness = clamped;
            fPendingWrite = true;
            fLastWriteNs = currentTimeNs();
            shouldSchedule = (fWriteCall != nullptr);
        }
        IOLockUnlock(fLock);
    }

    if (fSetLogCount < 40) {
        ++fSetLogCount;
        LMH_LOG("setReport id=2 raw=%u clamped=%u type=%d len=%llu buf=%02x %02x %02x",
                rawVal, clamped, static_cast<int>(reportType),
                static_cast<uint64_t>(len), buf[0], buf[1], buf[2]);
    }

    if (shouldSchedule) {
        thread_call_enter(fWriteCall);
    }
    return kIOReturnSuccess;
}

void LegionMonitorHID::writeWorkerEntry(thread_call_param_t param0, thread_call_param_t) {
    LegionMonitorHID *self = static_cast<LegionMonitorHID *>(param0);
    if (self != nullptr) {
        self->runWriteWorker();
    }
}

void LegionMonitorHID::runWriteWorker() {
    if (fLock == nullptr) {
        return;
    }

    for (;;) {
        IOLockLock(fLock);
        if (fStopping || !fPendingWrite) {
            fWorkerRunning = false;
            IOLockUnlock(fLock);
            return;
        }
        fWorkerRunning = true;
        uint16_t targetHid = fPendingHidBrightness;
        uint16_t maxVal = fMaxBrightness > 0 ? fMaxBrightness : kDdcMaxDefault;
        fPendingWrite = false;
        IOLockUnlock(fLock);

        uint16_t ddcVal = hidToDdc(targetHid, maxVal);
        ddcSetBrightness(ddcVal);

        IOLockLock(fLock);
        fLastWriteNs = currentTimeNs();
        bool again = (!fStopping && fPendingWrite);
        if (!again) {
            fWorkerRunning = false;
        }
        IOLockUnlock(fLock);

        if (!again) {
            return;
        }
        IOSleep(15);
    }
}

// --- DDC / I2C ---

struct DdcGetCtx {
    uint16_t cur;
    uint16_t max;
    bool ok;
    uint32_t *logCount;
};

struct DdcSetCtx {
    uint16_t val;
    bool ok;
    uint32_t *logCount;
};

static bool ddcGetCallback(IOService *owner, IOI2CInterface *iface, void *ctxPtr) {
    DdcGetCtx *ctx = static_cast<DdcGetCtx *>(ctxPtr);
    if (!iface->open(owner)) {
        if (*ctx->logCount < 15) {
            ++(*ctx->logCount);
            LMH_LOG("i2c DDC GET open returned false");
        }
        return false;
    }

    uint8_t cmd[5] = { 0x51, 0x82, 0x01, kVcpBrightness, 0 };
    cmd[4] = static_cast<uint8_t>(0x6E ^ cmd[0] ^ cmd[1] ^ cmd[2] ^ cmd[3]);

    IOReturn sendKr = kIOReturnSuccess;
    IOReturn sendRes = kIOReturnSuccess;
    IOReturn readKr = kIOReturnSuccess;
    IOReturn readRes = kIOReturnSuccess;
    uint8_t lastReply[6] = {};

    for (int attempt = 0; attempt < 3; ++attempt) {
        IOI2CRequest req = {};
        req.sendAddress = 0x6E;
        req.sendTransactionType = kIOI2CSimpleTransactionType;
        req.sendBuffer = reinterpret_cast<vm_address_t>(cmd);
        req.sendBytes = sizeof(cmd);
        req.replyTransactionType = kIOI2CNoTransactionType;

        sendKr = iface->startIO(&req);
        sendRes = req.result;
        if (sendKr != kIOReturnSuccess || sendRes != kIOReturnSuccess) {
            IOSleep(35);
            continue;
        }

        IOSleep(45);

        uint8_t reply[12] = {};
        IOI2CRequest rreq = {};
        rreq.sendTransactionType = kIOI2CNoTransactionType;
        rreq.replyAddress = 0x6F;
        rreq.replyTransactionType = kIOI2CSimpleTransactionType;
        rreq.replyBuffer = reinterpret_cast<vm_address_t>(reply);
        rreq.replyBytes = sizeof(reply);

        readKr = iface->startIO(&rreq);
        readRes = rreq.result;
        memcpy(lastReply, reply, sizeof(lastReply));

        if (readKr == kIOReturnSuccess && readRes == kIOReturnSuccess &&
            reply[2] == 0x02 && reply[3] == 0x00 && reply[4] == kVcpBrightness) {
            ctx->max = static_cast<uint16_t>(
                (static_cast<uint16_t>(reply[6]) << 8) | static_cast<uint16_t>(reply[7]));
            ctx->cur = static_cast<uint16_t>(
                (static_cast<uint16_t>(reply[8]) << 8) | static_cast<uint16_t>(reply[9]));
            ctx->ok = true;
            iface->close(owner);
            if (*ctx->logCount < 25) {
                ++(*ctx->logCount);
                LMH_LOG("i2c DDC GET cur=%u max=%u (attempt %d)", ctx->cur, ctx->max, attempt + 1);
            }
            return true;
        }
        IOSleep(35);
    }

    iface->close(owner);
    if (*ctx->logCount < 15) {
        ++(*ctx->logCount);
        LMH_LOG("i2c DDC GET failed send=(0x%x/0x%x) read=(0x%x/0x%x) reply=%02x %02x %02x %02x %02x %02x",
                sendKr, sendRes, readKr, readRes,
                lastReply[0], lastReply[1], lastReply[2],
                lastReply[3], lastReply[4], lastReply[5]);
    }
    return false;
}

static bool ddcSetCallback(IOService *owner, IOI2CInterface *iface, void *ctxPtr) {
    DdcSetCtx *ctx = static_cast<DdcSetCtx *>(ctxPtr);
    if (!iface->open(owner)) {
        if (*ctx->logCount < 15) {
            ++(*ctx->logCount);
            LMH_LOG("i2c DDC SET open returned false");
        }
        return false;
    }

    uint8_t cmd[7] = {
        0x51,
        0x84,
        0x03,
        kVcpBrightness,
        static_cast<uint8_t>((ctx->val >> 8) & 0xFFU),
        static_cast<uint8_t>(ctx->val & 0xFFU),
        0
    };
    cmd[6] = static_cast<uint8_t>(0x6E ^ cmd[0] ^ cmd[1] ^ cmd[2] ^ cmd[3] ^ cmd[4] ^ cmd[5]);

    IOReturn sendKr = kIOReturnSuccess;
    IOReturn sendRes = kIOReturnSuccess;
    for (int attempt = 0; attempt < 2; ++attempt) {
        IOI2CRequest req = {};
        req.sendAddress = 0x6E;
        req.sendTransactionType = kIOI2CSimpleTransactionType;
        req.sendBuffer = reinterpret_cast<vm_address_t>(cmd);
        req.sendBytes = sizeof(cmd);
        req.replyTransactionType = kIOI2CNoTransactionType;

        sendKr = iface->startIO(&req);
        sendRes = req.result;
        if (sendKr == kIOReturnSuccess && sendRes == kIOReturnSuccess) {
            ctx->ok = true;
            iface->close(owner);
            IOSleep(25);
            if (*ctx->logCount < 25) {
                ++(*ctx->logCount);
                LMH_LOG("i2c DDC SET val=%u (attempt %d)", ctx->val, attempt + 1);
            }
            return true;
        }
        IOSleep(35);
    }

    iface->close(owner);
    if (*ctx->logCount < 15) {
        ++(*ctx->logCount);
        LMH_LOG("i2c DDC SET failed val=%u send=(0x%x/0x%x)", ctx->val, sendKr, sendRes);
    }
    return false;
}

bool LegionMonitorHID::withI2CInterface(
    bool (*fn)(IOService *owner, IOI2CInterface *iface, void *ctx), void *ctx) {
    if (fFramebuffer == nullptr) {
        return false;
    }
    OSIterator *iter = fFramebuffer->getChildIterator(gIOServicePlane);
    if (iter == nullptr) {
        return false;
    }
    bool done = false;
    OSObject *obj = nullptr;
    while (!done && (obj = iter->getNextObject()) != nullptr) {
        IOI2CInterface *iface = OSDynamicCast(IOI2CInterface, obj);
        if (iface != nullptr) {
            done = fn(this, iface, ctx);
        }
    }
    iter->release();
    return done;
}

bool LegionMonitorHID::ddcGetBrightness(uint16_t *outCurrent, uint16_t *outMax) {
    DdcGetCtx ctx = { 0, kDdcMaxDefault, false, &fI2cLogCount };
    if (!withI2CInterface(ddcGetCallback, &ctx) || !ctx.ok) {
        return false;
    }
    if (outCurrent != nullptr) {
        *outCurrent = ctx.cur;
    }
    if (outMax != nullptr) {
        *outMax = ctx.max;
    }
    return true;
}

bool LegionMonitorHID::ddcSetBrightness(uint16_t value) {
    DdcSetCtx ctx = { value, false, &fI2cLogCount };
    return withI2CInterface(ddcSetCallback, &ctx) && ctx.ok;
}

// --- Controller ---

IOService *LegionMonitorHIDController::probe(IOService *provider, SInt32 *score) {
    if (provider == nullptr) {
        return nullptr;
    }
    const char *cls = provider->getMetaClass() ? provider->getMetaClass()->getClassName() : "";
    if (strcmp(cls, "NVRMNVDAFramebuffer") != 0 &&
        strcmp(cls, "XeGfxIntelExtFramebuffer") != 0) {
        return nullptr;
    }
    if (score != nullptr) {
        *score = 1000;
    }
    LMH_LOG("controller probe matched %s", cls);
    return this;
}

bool LegionMonitorHIDController::start(IOService *provider) {
    if (!IOService::start(provider)) {
        return false;
    }

    fFramebuffer = OSDynamicCast(IOFramebuffer, provider);
    if (fFramebuffer == nullptr) {
        return false;
    }
    fFramebuffer->retain();

    fLock = IOLockAlloc();
    if (fLock == nullptr) {
        OSSafeReleaseNULL(fFramebuffer);
        return false;
    }

    fScanCall = thread_call_allocate(scanWorkerEntry, this);
    if (fScanCall == nullptr) {
        IOLockFree(fLock);
        fLock = nullptr;
        OSSafeReleaseNULL(fFramebuffer);
        return false;
    }

    fHidDevice = nullptr;
    fTrackedDisplay = nullptr;
    fTrackedVid = 0;
    fTrackedPid = 0;
    fTrackedSn = 0;
    fScanAttempts = 0;
    fPostPublishChecks = 0;
    fHasSeenDisplay = false;
    fStopping = false;
    fScanRunning = false;

    registerService();
    scheduleScanDelay(kScanIntervalMs);
    const char *cls = provider->getMetaClass() ? provider->getMetaClass()->getClassName() : "?";
    LMH_LOG("controller started on %s", cls);
    return true;
}

void LegionMonitorHIDController::scheduleScanDelay(uint64_t delayMs) {
    if (fScanCall == nullptr || fStopping) {
        return;
    }
    uint64_t deadline = 0;
    clock_interval_to_deadline(static_cast<uint32_t>(delayMs), kMillisecondScale, &deadline);
    thread_call_enter_delayed(fScanCall, deadline);
}

void LegionMonitorHIDController::scanWorkerEntry(thread_call_param_t param0, thread_call_param_t) {
    LegionMonitorHIDController *self = static_cast<LegionMonitorHIDController *>(param0);
    if (self != nullptr) {
        self->scanForDisplay();
    }
}

static uint8_t computeZeroSumByte(const uint8_t *bytes, uint32_t count) {
    uint32_t sum = 0;
    for (uint32_t i = 0; i < count; ++i) {
        sum += bytes[i];
    }
    return static_cast<uint8_t>((0x100U - (sum & 0xFFU)) & 0xFFU);
}

bool LegionMonitorHIDController::ensureDisplayContainerId(IODisplay *display,
                                                          uint8_t outEdid128[128],
                                                          uint32_t *outVid,
                                                          uint32_t *outPid,
                                                          uint32_t *outSn,
                                                          char outUuidStr[40],
                                                          bool verbose) {
    OSObject *edidObj = display->copyProperty("IODisplayEDID");
    OSData *edidData = OSDynamicCast(OSData, edidObj);
    if (edidData == nullptr) {
        OSSafeReleaseNULL(edidObj);
        return false;
    }
    uint32_t edidLen = edidData->getLength();
    if (edidLen < 128 || edidLen > 1024 || (edidLen % 128) != 0) {
        OSSafeReleaseNULL(edidObj);
        return false;
    }

    const uint8_t *rawEdid = static_cast<const uint8_t *>(edidData->getBytesNoCopy());
    memcpy(outEdid128, rawEdid, 128);

    uint32_t vid = (static_cast<uint32_t>(outEdid128[8]) << 8) | outEdid128[9];
    uint32_t pid = static_cast<uint32_t>(outEdid128[10]) | (static_cast<uint32_t>(outEdid128[11]) << 8);
    uint32_t sn = static_cast<uint32_t>(outEdid128[12]) |
                  (static_cast<uint32_t>(outEdid128[13]) << 8) |
                  (static_cast<uint32_t>(outEdid128[14]) << 16) |
                  (static_cast<uint32_t>(outEdid128[15]) << 24);

    OSObject *vidObj = display->copyProperty("DisplayVendorID");
    if (OSNumber *n = OSDynamicCast(OSNumber, vidObj)) {
        vid = n->unsigned32BitValue();
    }
    OSSafeReleaseNULL(vidObj);

    OSObject *pidObj = display->copyProperty("DisplayProductID");
    if (OSNumber *n = OSDynamicCast(OSNumber, pidObj)) {
        pid = n->unsigned32BitValue();
    }
    OSSafeReleaseNULL(pidObj);

    OSObject *snObj = display->copyProperty("DisplaySerialNumber");
    if (OSNumber *n = OSDynamicCast(OSNumber, snObj)) {
        sn = n->unsigned32BitValue();
    }
    OSSafeReleaseNULL(snObj);

    uint8_t uuid[16] = {};
    bool hasUuid = false;
    uint32_t freeBlockOff = 0;
    uint32_t freePos = 0;
    uint32_t freeSecLen = 0;

    for (uint32_t off = 128; off + 128 <= edidLen && !hasUuid; off += 128) {
        const uint8_t *blk = rawEdid + off;
        if (blk[0] != 0x70) {
            continue;
        }
        uint32_t secLen = blk[2];
        if (secLen > 121) {
            secLen = 121;
        }
        uint32_t pos = 0;
        while (pos + 3 <= secLen) {
            uint8_t tag = blk[5 + pos];
            uint8_t rev = blk[6 + pos];
            uint8_t dlen = blk[7 + pos];
            if (tag == 0x29 && rev == 0x00 && dlen == 0x10 && pos + 19 <= secLen) {
                memcpy(uuid, blk + 8 + pos, 16);
                hasUuid = true;
                break;
            }
            if (tag == 0 && rev == 0 && dlen == 0) {
                if (freeBlockOff == 0) {
                    freeBlockOff = off;
                    freePos = pos;
                    freeSecLen = secLen;
                }
                break;
            }
            if (pos + 3 + dlen > secLen) {
                break;
            }
            pos += 3 + dlen;
        }
    }

    int patched = 0;
    if (!hasUuid) {
        uint8_t deterministic[16] = {
            0x4C, 0x4D, 0x48, 0x00,
            static_cast<uint8_t>((vid >> 8) & 0xFFU),
            static_cast<uint8_t>(vid & 0xFFU),
            static_cast<uint8_t>((pid >> 8) & 0xFFU),
            static_cast<uint8_t>(pid & 0xFFU),
            static_cast<uint8_t>((sn >> 24) & 0xFFU),
            static_cast<uint8_t>((sn >> 16) & 0xFFU),
            static_cast<uint8_t>((sn >> 8) & 0xFFU),
            static_cast<uint8_t>(sn & 0xFFU),
            0x4C, 0x47, 0x48, 0x44
        };
        memcpy(uuid, deterministic, sizeof(uuid));

        uint8_t edidBuf[1024] = {};
        if (freeBlockOff != 0 && freePos + 19 <= freeSecLen) {
            memcpy(edidBuf, rawEdid, edidLen);
            uint8_t *blk = edidBuf + freeBlockOff;
            blk[5 + freePos] = 0x29;
            blk[6 + freePos] = 0x00;
            blk[7 + freePos] = 0x10;
            memcpy(blk + 8 + freePos, uuid, 16);
            blk[5 + freeSecLen] = computeZeroSumByte(blk + 1, 4 + freeSecLen);
            blk[127] = computeZeroSumByte(blk, 127);

            OSData *newEdid = OSData::withBytes(edidBuf, edidLen);
            if (newEdid != nullptr) {
                display->setProperty("IODisplayEDID", newEdid);
                newEdid->release();
                patched = 1;
            }
        } else if (edidLen + 128 <= sizeof(edidBuf)) {
            memcpy(edidBuf, rawEdid, edidLen);
            edidBuf[126] = static_cast<uint8_t>(edidBuf[126] + 1);
            edidBuf[127] = computeZeroSumByte(edidBuf, 127);

            uint8_t *blk = edidBuf + edidLen;
            blk[0] = 0x70;
            blk[1] = 0x12;
            blk[2] = 0x13;
            blk[3] = 0x03;
            blk[4] = 0x00;
            blk[5] = 0x29;
            blk[6] = 0x00;
            blk[7] = 0x10;
            memcpy(blk + 8, uuid, 16);
            blk[24] = computeZeroSumByte(blk + 1, 23);
            blk[127] = computeZeroSumByte(blk, 127);

            OSData *newEdid = OSData::withBytes(edidBuf, edidLen + 128);
            if (newEdid != nullptr) {
                display->setProperty("IODisplayEDID", newEdid);
                newEdid->release();
                patched = 2;
            }
        }
    }

    OSSafeReleaseNULL(edidObj);

    snprintf(outUuidStr, 40,
             "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
             uuid[0], uuid[1], uuid[2], uuid[3],
             uuid[4], uuid[5], uuid[6], uuid[7],
             uuid[8], uuid[9], uuid[10], uuid[11],
             uuid[12], uuid[13], uuid[14], uuid[15]);
    if (patched != 0 || verbose) {
        LMH_LOG("ContainerID=%s (patched=%d, edidLen=%u)", outUuidStr, patched, edidLen);
    }

    *outVid = vid;
    *outPid = pid;
    *outSn = sn;
    return true;
}

IODisplay *LegionMonitorHIDController::findExternalDisplay() const {
    if (fFramebuffer == nullptr) {
        return nullptr;
    }
    IODisplay *found = nullptr;
    OSIterator *fbIter = fFramebuffer->getChildIterator(gIOServicePlane);
    if (fbIter == nullptr) {
        return nullptr;
    }
    OSObject *child = nullptr;
    while (found == nullptr && (child = fbIter->getNextObject()) != nullptr) {
        if (IODisplay *direct = OSDynamicCast(IODisplay, child)) {
            if (!direct->isInactive() && OSDynamicCast(IOBacklightDisplay, direct) == nullptr) {
                direct->retain();
                found = direct;
            }
        } else if (IODisplayConnect *conn = OSDynamicCast(IODisplayConnect, child)) {
            if (conn->isInactive()) {
                continue;
            }
            OSIterator *cIter = conn->getChildIterator(gIOServicePlane);
            if (cIter != nullptr) {
                OSObject *sub = nullptr;
                while (found == nullptr && (sub = cIter->getNextObject()) != nullptr) {
                    IODisplay *dsp = OSDynamicCast(IODisplay, sub);
                    if (dsp != nullptr && !dsp->isInactive() &&
                        OSDynamicCast(IOBacklightDisplay, dsp) == nullptr) {
                        dsp->retain();
                        found = dsp;
                    }
                }
                cIter->release();
            }
        }
    }
    fbIter->release();
    return found;
}

void LegionMonitorHIDController::scanForDisplay() {
    if (fLock == nullptr) {
        return;
    }

    IOLockLock(fLock);
    if (fStopping) {
        fScanRunning = false;
        IOLockUnlock(fLock);
        return;
    }
    fScanRunning = true;
    IODisplay *prevDisplay = fTrackedDisplay;
    LegionMonitorHID *prevHid = fHidDevice;
    uint32_t prevVid = fTrackedVid;
    uint32_t prevPid = fTrackedPid;
    uint32_t prevSn = fTrackedSn;
    uint32_t postChecks = fPostPublishChecks;
    bool hasSeen = fHasSeenDisplay;
    if (prevHid == nullptr) {
        ++fScanAttempts;
    }
    uint32_t attempt = fScanAttempts;
    IOLockUnlock(fLock);

    IODisplay *curDisplay = findExternalDisplay();
    if (curDisplay != nullptr && curDisplay == prevDisplay && prevHid != nullptr) {
        if (postChecks < 2) {
            uint8_t edid[128] = {};
            uint32_t vid = 0;
            uint32_t pid = 0;
            uint32_t sn = 0;
            char uuidStr[40] = {};
            ensureDisplayContainerId(curDisplay, edid, &vid, &pid, &sn, uuidStr, false);
        }
        curDisplay->release();
        IOLockLock(fLock);
        if (postChecks < 2) {
            ++fPostPublishChecks;
        }
        fScanRunning = false;
        bool cont = !fStopping;
        IOLockUnlock(fLock);
        if (cont) {
            scheduleScanDelay(kHotplugPollMs);
        }
        return;
    }

    uint8_t edid[128] = {};
    uint32_t vid = 0;
    uint32_t pid = 0;
    uint32_t sn = 0;
    char uuidStr[40] = {};
    bool validEdid = (curDisplay != nullptr) &&
                     ensureDisplayContainerId(curDisplay, edid, &vid, &pid, &sn, uuidStr, true);

    if (validEdid) {
        if (prevHid != nullptr && prevDisplay != nullptr &&
            vid == prevVid && pid == prevPid && sn == prevSn) {
            IODisplay *oldTracked = nullptr;
            IOLockLock(fLock);
            if (!fStopping && fHidDevice == prevHid) {
                oldTracked = fTrackedDisplay;
                fTrackedDisplay = curDisplay;
                curDisplay = nullptr;
                fPostPublishChecks = 0;
                fHasSeenDisplay = true;
            }
            fScanRunning = false;
            bool cont = !fStopping;
            IOLockUnlock(fLock);
            OSSafeReleaseNULL(oldTracked);
            OSSafeReleaseNULL(curDisplay);
            LMH_LOG("re-tracked recreated IODisplay (vid=0x%x pid=0x%x sn=0x%x)", vid, pid, sn);
            if (cont) {
                scheduleScanDelay(kHotplugPollMs);
            }
            return;
        }

        if (prevHid != nullptr) {
            IODisplay *oldTracked = nullptr;
            LegionMonitorHID *oldHid = nullptr;
            IOLockLock(fLock);
            oldHid = fHidDevice;
            fHidDevice = nullptr;
            oldTracked = fTrackedDisplay;
            fTrackedDisplay = nullptr;
            fTrackedVid = 0;
            fTrackedPid = 0;
            fTrackedSn = 0;
            fPostPublishChecks = 0;
            IOLockUnlock(fLock);
            if (oldHid != nullptr) {
                oldHid->terminate();
                oldHid->detach(this);
                oldHid->release();
            }
            OSSafeReleaseNULL(oldTracked);
        }

        LegionMonitorHID *hid = OSTypeAlloc(LegionMonitorHID);
        if (hid != nullptr && hid->initWithDisplay(fFramebuffer, edid, vid, pid, sn, uuidStr)) {
            if (hid->attach(this)) {
                if (hid->start(this)) {
                    IOLockLock(fLock);
                    bool published = false;
                    if (!fStopping && fHidDevice == nullptr) {
                        fHidDevice = hid;
                        hid = nullptr;
                        fTrackedDisplay = curDisplay;
                        curDisplay = nullptr;
                        fTrackedVid = vid;
                        fTrackedPid = pid;
                        fTrackedSn = sn;
                        fPostPublishChecks = 0;
                        fHasSeenDisplay = true;
                        published = true;
                    }
                    fScanRunning = false;
                    bool cont = (published && !fStopping);
                    IOLockUnlock(fLock);
                    if (published) {
                        LMH_LOG("published HID nub (attempt %u, vid=0x%x pid=0x%x sn=0x%x)",
                                attempt, vid, pid, sn);
                        if (cont) {
                            scheduleScanDelay(kHotplugPollMs);
                        }
                        return;
                    }
                    hid->terminate();
                }
                hid->detach(this);
            }
        }
        OSSafeReleaseNULL(hid);
        OSSafeReleaseNULL(curDisplay);
    } else {
        OSSafeReleaseNULL(curDisplay);
        if (prevHid != nullptr || prevDisplay != nullptr) {
            LegionMonitorHID *oldHid = nullptr;
            IODisplay *oldTracked = nullptr;
            IOLockLock(fLock);
            oldHid = fHidDevice;
            fHidDevice = nullptr;
            oldTracked = fTrackedDisplay;
            fTrackedDisplay = nullptr;
            fTrackedVid = 0;
            fTrackedPid = 0;
            fTrackedSn = 0;
            fPostPublishChecks = 0;
            fHasSeenDisplay = true;
            IOLockUnlock(fLock);
            if (oldHid != nullptr) {
                oldHid->terminate();
                oldHid->detach(this);
                oldHid->release();
            }
            OSSafeReleaseNULL(oldTracked);
            LMH_LOG("external display detached; tore down HID nub");
        }
    }

    IOLockLock(fLock);
    fScanRunning = false;
    bool cont = !fStopping;
    hasSeen = fHasSeenDisplay;
    IOLockUnlock(fLock);

    if (cont) {
        uint64_t nextMs = (!hasSeen && attempt < kMaxScanAttempts) ? kScanIntervalMs : kUnpluggedPollMs;
        scheduleScanDelay(nextMs);
    }
}

void LegionMonitorHIDController::teardownChild() {
    LegionMonitorHID *hid = nullptr;
    IODisplay *tracked = nullptr;
    if (fLock != nullptr) {
        IOLockLock(fLock);
        fStopping = true;
        hid = fHidDevice;
        fHidDevice = nullptr;
        tracked = fTrackedDisplay;
        fTrackedDisplay = nullptr;
        IOLockUnlock(fLock);
    } else {
        fStopping = true;
    }

    if (fScanCall != nullptr) {
        thread_call_cancel(fScanCall);
        for (int i = 0; i < 100; ++i) {
            bool running = false;
            if (fLock != nullptr) {
                IOLockLock(fLock);
                running = fScanRunning;
                IOLockUnlock(fLock);
            }
            if (!running) {
                break;
            }
            IOSleep(10);
        }
    }

    if (hid != nullptr) {
        hid->terminate();
        hid->detach(this);
        hid->release();
    }
    OSSafeReleaseNULL(tracked);
}

bool LegionMonitorHIDController::willTerminate(IOService *provider, IOOptionBits options) {
    if (fLock != nullptr) {
        IOLockLock(fLock);
        fStopping = true;
        IOLockUnlock(fLock);
    } else {
        fStopping = true;
    }
    if (fScanCall != nullptr) {
        thread_call_cancel(fScanCall);
    }
    return IOService::willTerminate(provider, options);
}

void LegionMonitorHIDController::stop(IOService *provider) {
    teardownChild();
    IOService::stop(provider);
}

void LegionMonitorHIDController::free() {
    OSSafeReleaseNULL(fTrackedDisplay);
    if (fScanCall != nullptr) {
        thread_call_free(fScanCall);
        fScanCall = nullptr;
    }
    if (fLock != nullptr) {
        IOLockFree(fLock);
        fLock = nullptr;
    }
    OSSafeReleaseNULL(fFramebuffer);
    IOService::free();
}

extern "C" {
kern_return_t _start(kmod_info_t *ki, void *data);
kern_return_t _stop(kmod_info_t *ki, void *data);

__attribute__((visibility("default"))) KMOD_EXPLICIT_DECL(
    com.kslengyu.LegionMonitorHID, "0.2.3", _start, _stop)

kern_return_t _start(kmod_info_t *, void *) {
    return KERN_SUCCESS;
}

kern_return_t _stop(kmod_info_t *, void *) {
    return KERN_SUCCESS;
}
}
