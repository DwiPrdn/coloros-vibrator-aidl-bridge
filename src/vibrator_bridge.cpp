#include <android/binder_ibinder.h>
#include <android/binder_parcel.h>
#include <android/binder_status.h>
#include <android/log.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#define LOG_TAG "VibratorAidlBridge"
#define ALOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define ALOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define ALOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

// Platform LL-NDK libbinder_ndk symbols
extern "C" {
binder_status_t AServiceManager_addService(AIBinder* binder, const char* instance);
bool ABinderProcess_setThreadPoolMaxThreadCount(uint32_t numThreads);
void ABinderProcess_startThreadPool(void);
void ABinderProcess_joinThreadPool(void);
void AIBinder_markVintfStability(AIBinder* binder);
binder_status_t AIBinder_setExtension(AIBinder* binder, AIBinder* ext);
}

// ============================================================================
// AIDL V2 IVibrator + ColorOS 17 V2 IOplusVibrator Extension Constants
// Verified from stock_cos/odm/lib64/android.hardware.vibrator-V2-ndk.so and
// oplus-services.jar vendor.oplus.hardware.oplusvibrator.IOplusVibrator$Stub
// ============================================================================

static constexpr const char* kIVibratorDescriptor = "android.hardware.vibrator.IVibrator";
static constexpr const char* kIVibratorInstance = "android.hardware.vibrator.IVibrator/default";
static constexpr const char* kIVibratorCbDescriptor = "android.hardware.vibrator.IVibratorCallback";
static constexpr int32_t kIVibratorVersion = 2;
static constexpr const char* kIVibratorHash = "ea8742d6993e1a82917da38b9938e537aa7fcb54";

static constexpr const char* kIOplusVibDescriptor =
        "vendor.oplus.hardware.oplusvibrator.IOplusVibrator";
static constexpr int32_t kIOplusVibVersion = 2;
static constexpr const char* kIOplusVibHash = "b103e6d812aa472b9c5b7deefd7986fa729ce1a8";

static constexpr transaction_code_t kTxGetInterfaceVersion = 16777215;
static constexpr transaction_code_t kTxGetInterfaceHash = 16777214;

// IVibrator capabilities
static constexpr int32_t CAP_ON_CALLBACK = 1 << 0;
static constexpr int32_t CAP_PERFORM_CALLBACK = 1 << 1;
static constexpr int32_t CAP_AMPLITUDE_CONTROL = 1 << 2;
static constexpr int32_t CAP_COMPOSE_EFFECTS = 1 << 5;

namespace {

// ============================================================================
// Low-level Hardware Motor Driver (/sys/class/leds/vibrator or timed_output)
// Verified from redmi_stock/vendor/lib64/hw/vibrator.default.so
// ============================================================================

enum class MotorBackend {
    NONE,
    LEDS_TRANSIENT,  // /sys/class/leds/vibrator/{state,duration,activate}
    TIMED_OUTPUT,    // /sys/class/timed_output/vibrator/enable
};

static MotorBackend gBackend = MotorBackend::NONE;
static std::mutex gHwMutex;

static bool writeSysfs(const char* path, const char* val) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        ALOGW("open(%s) failed: %s", path, strerror(errno));
        return false;
    }
    ssize_t len = static_cast<ssize_t>(strlen(val));
    ssize_t n = write(fd, val, len);
    close(fd);
    if (n != len) {
        ALOGW("write(%s, '%s') failed: %s", path, val, strerror(errno));
        return false;
    }
    return true;
}

static void probeMotorBackend() {
    if (access("/sys/class/leds/vibrator/activate", W_OK) == 0 &&
        access("/sys/class/leds/vibrator/duration", W_OK) == 0) {
        gBackend = MotorBackend::LEDS_TRANSIENT;
        ALOGI("Detected LEDs transient vibrator backend (/sys/class/leds/vibrator)");
    } else if (access("/sys/class/timed_output/vibrator/enable", W_OK) == 0) {
        gBackend = MotorBackend::TIMED_OUTPUT;
        ALOGI("Detected timed_output vibrator backend (/sys/class/timed_output/vibrator/enable)");
    } else {
        gBackend = MotorBackend::NONE;
        ALOGW("No writable vibrator sysfs node found (running in dry-run mode)");
    }
}

static void hwMotorOn(int32_t durationMs) {
    if (durationMs <= 0) return;
    if (durationMs > 60000) durationMs = 60000;
    std::lock_guard<std::mutex> lock(gHwMutex);
    char buf[32];
    snprintf(buf, sizeof(buf), "%d", durationMs);
    if (gBackend == MotorBackend::LEDS_TRANSIENT) {
        writeSysfs("/sys/class/leds/vibrator/state", "1");
        writeSysfs("/sys/class/leds/vibrator/duration", buf);
        writeSysfs("/sys/class/leds/vibrator/activate", "1");
    } else if (gBackend == MotorBackend::TIMED_OUTPUT) {
        writeSysfs("/sys/class/timed_output/vibrator/enable", buf);
    }
}

static void hwMotorOff() {
    std::lock_guard<std::mutex> lock(gHwMutex);
    if (gBackend == MotorBackend::LEDS_TRANSIENT) {
        writeSysfs("/sys/class/leds/vibrator/activate", "0");
    } else if (gBackend == MotorBackend::TIMED_OUTPUT) {
        writeSysfs("/sys/class/timed_output/vibrator/enable", "0");
    }
}

// ============================================================================
// Vibration Sequencer Worker Thread (handles pulses, patterns, loops, callbacks)
// ============================================================================

struct VibSegment {
    int32_t delayMs;  // wait before pulse
    int32_t onMs;     // motor on duration
};

struct VibJob {
    uint64_t seq = 0;
    std::vector<VibSegment> segments;
    bool loop = false;
    AIBinder* callback = nullptr;  // optional IVibratorCallback (owned ref)
};

static std::mutex gJobMutex;
static std::condition_variable gJobCv;
static uint64_t gCurrentSeq = 0;
static VibJob gPendingJob;
static bool gHasPendingJob = false;
static std::atomic<float> gAmplitude{1.0f};
static std::atomic<int32_t> gVmax{2000};
static std::atomic<int32_t> gTouchStyle{0};

static AIBinder_Class* gVibCbClass = nullptr;
static void* onCreateDummy(void* a) { return a; }
static void onDestroyDummy(void*) {}
static binder_status_t onTransactDummy(AIBinder*, transaction_code_t, const AParcel*, AParcel*) {
    return STATUS_UNKNOWN_TRANSACTION;
}

static void notifyVibratorComplete(AIBinder* cb) {
    if (!cb) return;
    if (!gVibCbClass) {
        gVibCbClass = AIBinder_Class_define(
                kIVibratorCbDescriptor, onCreateDummy, onDestroyDummy, onTransactDummy);
    }
    AIBinder_associateClass(cb, gVibCbClass);
    AParcel* in = nullptr;
    AParcel* out = nullptr;
    if (AIBinder_prepareTransaction(cb, &in) == STATUS_OK) {
        // IVibratorCallback::onComplete() is tx 1, oneway
        AIBinder_transact(cb, 1, &in, &out, FLAG_ONEWAY);
        if (out) AParcel_delete(out);
    }
}

static void cancelVibration() {
    {
        std::lock_guard<std::mutex> lock(gJobMutex);
        ++gCurrentSeq;
        if (gHasPendingJob && gPendingJob.callback) {
            AIBinder_decStrong(gPendingJob.callback);
            gPendingJob.callback = nullptr;
        }
        gHasPendingJob = false;
    }
    gJobCv.notify_all();
    hwMotorOff();
}

static void submitVibration(std::vector<VibSegment> segments, bool loop, AIBinder* cbOwned) {
    {
        std::lock_guard<std::mutex> lock(gJobMutex);
        ++gCurrentSeq;
        if (gHasPendingJob && gPendingJob.callback) {
            AIBinder_decStrong(gPendingJob.callback);
            gPendingJob.callback = nullptr;
        }
        gPendingJob.seq = gCurrentSeq;
        gPendingJob.segments = std::move(segments);
        gPendingJob.loop = loop;
        gPendingJob.callback = cbOwned;
        gHasPendingJob = true;
    }
    gJobCv.notify_all();
}

static void vibratorWorkerLoop() {
    while (true) {
        VibJob job;
        {
            std::unique_lock<std::mutex> lock(gJobMutex);
            gJobCv.wait(lock, []() { return gHasPendingJob; });
            job = std::move(gPendingJob);
            gPendingJob.callback = nullptr;
            gHasPendingJob = false;
        }

        bool cancelled = false;
        do {
            for (const auto& seg : job.segments) {
                if (seg.delayMs > 0) {
                    std::unique_lock<std::mutex> lock(gJobMutex);
                    if (gJobCv.wait_for(lock, std::chrono::milliseconds(seg.delayMs),
                                        [&]() { return gCurrentSeq != job.seq; })) {
                        cancelled = true;
                        break;
                    }
                }
                if (seg.onMs > 0) {
                    hwMotorOn(seg.onMs);
                    std::unique_lock<std::mutex> lock(gJobMutex);
                    if (gJobCv.wait_for(lock, std::chrono::milliseconds(seg.onMs),
                                        [&]() { return gCurrentSeq != job.seq; })) {
                        cancelled = true;
                        break;
                    }
                }
            }
            if (cancelled) break;
            if (job.loop) {
                std::unique_lock<std::mutex> lock(gJobMutex);
                if (gJobCv.wait_for(lock, std::chrono::milliseconds(220),
                                    [&]() { return gCurrentSeq != job.seq; })) {
                    cancelled = true;
                    break;
                }
            }
        } while (job.loop);

        if (!cancelled) {
            hwMotorOff();
            if (job.callback) {
                notifyVibratorComplete(job.callback);
            }
        }
        if (job.callback) {
            AIBinder_decStrong(job.callback);
        }
    }
}

// Map ERM spin-up-safe duration modulated mildly by strength/amplitude
static int32_t scaleErmDuration(int32_t baseMs, int8_t strength) {
    float mult = 1.0f;
    if (strength == 0) mult = 0.78f;       // LIGHT
    else if (strength == 2) mult = 1.25f;  // STRONG
    float amp = gAmplitude.load();
    if (amp > 0.05f && amp < 0.99f) {
        mult *= (0.65f + 0.35f * amp);
    }
    int32_t out = static_cast<int32_t>(baseMs * mult + 0.5f);
    if (out < 14) out = 14;  // ERM minimum spin-up pulse
    return out;
}

static int32_t performStandardEffect(int32_t effect, int8_t strength, AIBinder* cbOwned) {
    std::vector<VibSegment> segs;
    int32_t totalMs = 0;
    switch (effect) {
        case 0: {  // CLICK
            int32_t d = scaleErmDuration(24, strength);
            segs.push_back({0, d});
            totalMs = d;
            break;
        }
        case 1: {  // DOUBLE_CLICK
            int32_t d = scaleErmDuration(22, strength);
            segs.push_back({0, d});
            segs.push_back({45, d});
            totalMs = d + 45 + d;
            break;
        }
        case 2: {  // TICK
            int32_t d = scaleErmDuration(18, strength);
            segs.push_back({0, d});
            totalMs = d;
            break;
        }
        case 3: {  // THUD
            int32_t d = scaleErmDuration(35, strength);
            segs.push_back({0, d});
            totalMs = d;
            break;
        }
        case 4: {  // POP
            int32_t d = scaleErmDuration(22, strength);
            segs.push_back({0, d});
            totalMs = d;
            break;
        }
        case 5: {  // HEAVY_CLICK
            int32_t d = scaleErmDuration(42, strength);
            segs.push_back({0, d});
            totalMs = d;
            break;
        }
        case 21: {  // TEXTURE_TICK
            int32_t d = scaleErmDuration(15, strength);
            segs.push_back({0, d});
            totalMs = d;
            break;
        }
        default: {  // Ringtone / other effects -> pleasant default pulse
            int32_t d = scaleErmDuration(28, strength);
            segs.push_back({0, d});
            totalMs = d;
            break;
        }
    }
    submitVibration(std::move(segs), false, cbOwned);
    return totalMs;
}

static int32_t primitiveDurationMs(int32_t primitive) {
    switch (primitive) {
        case 1: return 22;  // CLICK
        case 2: return 32;  // THUD
        case 3: return 45;  // SPIN
        case 4: return 30;  // QUICK_RISE
        case 5: return 45;  // SLOW_RISE
        case 6: return 26;  // QUICK_FALL
        case 7: return 15;  // LIGHT_TICK (TICK)
        case 8: return 18;  // LOW_TICK
        default: return 20;
    }
}

// ============================================================================
// Parcel Helpers
// ============================================================================

static void writeOkStatus(AParcel* out) {
    AStatus* st = AStatus_newOk();
    AParcel_writeStatusHeader(out, st);
    AStatus_delete(st);
}

static void writeUnsupportedStatus(AParcel* out, const char* msg) {
    AStatus* st = AStatus_fromExceptionCodeWithMessage(EX_UNSUPPORTED_OPERATION, msg);
    AParcel_writeStatusHeader(out, st);
    AStatus_delete(st);
}

static bool readInt32ArrayVec(const AParcel* in, std::vector<int32_t>& out) {
    auto alloc = [](void* vecPtr, int32_t len, int32_t** outBuf) -> bool {
        auto* vec = static_cast<std::vector<int32_t>*>(vecPtr);
        if (len < 0) {
            vec->clear();
            *outBuf = nullptr;
            return true;
        }
        vec->resize(static_cast<size_t>(len));
        *outBuf = vec->data();
        return true;
    };
    return AParcel_readInt32Array(in, &out, alloc) == STATUS_OK;
}

// ============================================================================
// ColorOS 17 IOplusVibrator V2 Extension (attached via AIBinder_setExtension)
// Wire format verified from oplus-services.jar IOplusVibrator$Stub::onTransact
// ============================================================================

static binder_status_t onTransactOplusVib(
        AIBinder*, transaction_code_t code, const AParcel* in, AParcel* out) {
    switch (code) {
        case 1: {  // oneway init(IRichtapCallback)
            ALOGI("IOplusVibrator::init()");
            return STATUS_OK;
        }
        case 2: {  // oneway setDynamicScale(int32 scale, IRichtapCallback)
            int32_t scale = 100;
            AParcel_readInt32(in, &scale);
            float amp = std::clamp(scale / 100.0f, 0.2f, 1.0f);
            gAmplitude.store(amp);
            return STATUS_OK;
        }
        case 3: {  // oneway setF0(int32 f0, IRichtapCallback)
            return STATUS_OK;
        }
        case 4: {  // sync stop(IRichtapCallback)
            cancelVibration();
            writeOkStatus(out);
            return STATUS_OK;
        }
        case 5: {  // oneway setAmplitude(int32 amp, IRichtapCallback)
            int32_t amp = 255;
            AParcel_readInt32(in, &amp);
            gAmplitude.store(std::clamp(amp / 255.0f, 0.1f, 1.0f));
            return STATUS_OK;
        }
        case 6: {  // sync performHeParam(int32, int32, int32, IRichtapCallback)
            writeOkStatus(out);
            return STATUS_OK;
        }
        case 7: {  // oneway off(IRichtapCallback)
            cancelVibration();
            return STATUS_OK;
        }
        case 8: {  // oneway on(int32 timeoutMs, IRichtapCallback)
            int32_t ms = 0;
            AParcel_readInt32(in, &ms);
            if (ms > 0) {
                int32_t d = ms < 14 ? 14 : ms;
                ALOGI("IOplusVibrator::on(%dms)", d);
                submitVibration({{0, d}}, false, nullptr);
            } else {
                cancelVibration();
            }
            return STATUS_OK;
        }
        case 9: {  // sync perform(int32 effect, byte strength, IRichtapCallback) -> int32
            int32_t effect = 0;
            int8_t strength = 1;
            AParcel_readInt32(in, &effect);
            AParcel_readByte(in, &strength);
            ALOGI("IOplusVibrator::perform(effect=%d, strength=%d)", effect, strength);
            int32_t dur = performStandardEffect(effect, strength, nullptr);
            writeOkStatus(out);
            AParcel_writeInt32(out, dur);
            return STATUS_OK;
        }
        case 10: {  // oneway performEnvelope(int32[] env, bool fastFlag, IRichtapCallback)
            std::vector<int32_t> env;
            readInt32ArrayVec(in, env);
            int32_t dur = 28;
            if (env.size() >= 3) {
                // Envelope tuples often include duration ms; clamp to safe crisp haptic pulse
                int32_t sum = 0;
                for (size_t i = 0; i < env.size(); i += 3) {
                    if (env[i] > 0 && env[i] < 1000) sum += env[i];
                }
                if (sum >= 15) dur = std::min(sum, 250);
            }
            ALOGI("IOplusVibrator::performEnvelope(len=%zu -> %dms)", env.size(), dur);
            submitVibration({{0, dur}}, false, nullptr);
            return STATUS_OK;
        }
        case 11: {  // oneway performRtp(ParcelFileDescriptor, IRichtapCallback)
            ALOGI("IOplusVibrator::performRtp() -> 35ms pulse");
            submitVibration({{0, 35}}, false, nullptr);
            return STATUS_OK;
        }
        case 12: {  // oneway performHe(looper, interval, amp, freq, int32[] he, IRichtapCallback)
            int32_t looper = 0, interval = 0, amp = 255, freq = 0;
            std::vector<int32_t> he;
            AParcel_readInt32(in, &looper);
            AParcel_readInt32(in, &interval);
            AParcel_readInt32(in, &amp);
            AParcel_readInt32(in, &freq);
            readInt32ArrayVec(in, he);
            int32_t pulse = 24;
            if (amp > 0 && amp <= 255) {
                pulse = std::clamp(14 + (amp * 22) / 255, 16, 40);
            }
            ALOGI("IOplusVibrator::performHe(looper=%d interval=%d amp=%d len=%zu -> %dms)",
                  looper, interval, amp, he.size(), pulse);
            submitVibration({{0, pulse}}, looper < 0, nullptr);
            return STATUS_OK;
        }
        case 13: {  // oneway setHapticParam(int32[] data, int32 len, IRichtapCallback)
            return STATUS_OK;
        }
        case 14: {  // sync linearMotorVibratorOff()
            ALOGI("IOplusVibrator::linearMotorVibratorOff()");
            cancelVibration();
            writeOkStatus(out);
            return STATUS_OK;
        }
        case 15: {  // sync linearMotorVibratorOn(int32 waveformId, int32 strength, bool loop)
            int32_t waveformId = 0;
            int32_t strength = 1000;
            bool loop = false;
            AParcel_readInt32(in, &waveformId);
            AParcel_readInt32(in, &strength);
            AParcel_readBool(in, &loop);
            ALOGI("IOplusVibrator::linearMotorVibratorOn(waveform=%d, strength=%d, loop=%d)",
                  waveformId, strength, loop ? 1 : 0);

            int8_t strLvl = 1;
            if (strength > 0 && strength < 1200) strLvl = 0;
            else if (strength >= 2200) strLvl = 2;

            if (loop) {
                submitVibration({{0, 140}}, true, nullptr);
            } else if (waveformId == 3 || waveformId == 4 || waveformId == 68 ||
                       waveformId == 69 || waveformId == 153) {
                // Error / double-tap / warning haptics (e.g. FOD error effectType=69!)
                int32_t d = scaleErmDuration(22, strLvl);
                submitVibration({{0, d}, {45, d}}, false, nullptr);
            } else if (waveformId == 0 || waveformId == 1 || waveformId == 2 ||
                       waveformId == 152 || waveformId == 154 || waveformId == 407 ||
                       (waveformId >= 100 && waveformId <= 115)) {
                // Crisp UI click / keyboard / FOD success / scroll tick
                int32_t d = scaleErmDuration(22, strLvl);
                submitVibration({{0, d}}, false, nullptr);
            } else {
                // General ColorOS waveform effect
                int32_t d = scaleErmDuration(30, strLvl);
                submitVibration({{0, d}}, false, nullptr);
            }
            writeOkStatus(out);
            return STATUS_OK;
        }
        case 16: {  // sync startCalibrate()
            writeOkStatus(out);
            return STATUS_OK;
        }
        case 17: {  // sync getCalibrateResults() -> int32[]
            int32_t res[2] = {170, 0};
            writeOkStatus(out);
            AParcel_writeInt32Array(out, res, 2);
            return STATUS_OK;
        }
        case 18: {  // sync getStatus() -> int32
            writeOkStatus(out);
            AParcel_writeInt32(out, 0);
            return STATUS_OK;
        }
        case 19: {  // sync setVmax(int32 vmax)
            int32_t vmax = 2000;
            AParcel_readInt32(in, &vmax);
            gVmax.store(vmax);
            writeOkStatus(out);
            return STATUS_OK;
        }
        case 20: {  // sync setMotorOldTest(int32)
            writeOkStatus(out);
            return STATUS_OK;
        }
        case 21: {  // sync getSupportFeatures() -> byte[]
            writeOkStatus(out);
            AParcel_writeByteArray(out, nullptr, 0);
            return STATUS_OK;
        }
        case 22:    // writeGunType
        case 23:    // writeGunMode
        case 24:    // writeBulletNum
        case 25:    // writeHapticAudio
        case 28: {  // setPowerOnVibratorSwitch
            writeOkStatus(out);
            return STATUS_OK;
        }
        case 26: {  // sync setVibratorTouchStyle(int32 style)
            int32_t style = 0;
            AParcel_readInt32(in, &style);
            gTouchStyle.store(style);
            writeOkStatus(out);
            return STATUS_OK;
        }
        case 27: {  // sync getVibratorTouchStyle() -> int32
            writeOkStatus(out);
            AParcel_writeInt32(out, gTouchStyle.load());
            return STATUS_OK;
        }
        case kTxGetInterfaceVersion: {
            writeOkStatus(out);
            AParcel_writeInt32(out, kIOplusVibVersion);
            return STATUS_OK;
        }
        case kTxGetInterfaceHash: {
            writeOkStatus(out);
            AParcel_writeString(out, kIOplusVibHash, strlen(kIOplusVibHash));
            return STATUS_OK;
        }
        default:
            ALOGW("IOplusVibrator: unhandled tx=%u", code);
            return STATUS_UNKNOWN_TRANSACTION;
    }
}

// ============================================================================
// Standard AIDL V2 IVibrator Implementation (tx 1..24)
// ============================================================================

static binder_status_t onTransactVibrator(
        AIBinder*, transaction_code_t code, const AParcel* in, AParcel* out) {
    switch (code) {
        case 1: {  // getCapabilities() -> int32
            int32_t caps = CAP_ON_CALLBACK | CAP_PERFORM_CALLBACK |
                           CAP_AMPLITUDE_CONTROL | CAP_COMPOSE_EFFECTS;
            writeOkStatus(out);
            AParcel_writeInt32(out, caps);
            return STATUS_OK;
        }
        case 2: {  // off()
            cancelVibration();
            writeOkStatus(out);
            return STATUS_OK;
        }
        case 3: {  // on(int32 timeoutMs, IVibratorCallback cb)
            int32_t timeoutMs = 0;
            AIBinder* cb = nullptr;
            AParcel_readInt32(in, &timeoutMs);
            AParcel_readStrongBinder(in, &cb);
            if (timeoutMs <= 0) {
                cancelVibration();
                if (cb) {
                    notifyVibratorComplete(cb);
                    AIBinder_decStrong(cb);
                }
            } else {
                int32_t d = timeoutMs < 14 ? 14 : timeoutMs;
                ALOGI("IVibrator::on(%dms)", d);
                submitVibration({{0, d}}, false, cb);
            }
            writeOkStatus(out);
            return STATUS_OK;
        }
        case 4: {  // perform(int32 effect, byte strength, IVibratorCallback cb) -> int32
            int32_t effect = 0;
            int8_t strength = 1;
            AIBinder* cb = nullptr;
            AParcel_readInt32(in, &effect);
            AParcel_readByte(in, &strength);
            AParcel_readStrongBinder(in, &cb);
            int32_t dur = performStandardEffect(effect, strength, cb);
            ALOGI("IVibrator::perform(effect=%d, strength=%d) -> %dms", effect, strength, dur);
            writeOkStatus(out);
            AParcel_writeInt32(out, dur);
            return STATUS_OK;
        }
        case 5: {  // getSupportedEffects() -> int32[]
            static const int32_t kEffects[] = {0, 1, 2, 3, 4, 5, 21};
            writeOkStatus(out);
            AParcel_writeInt32Array(out, kEffects, sizeof(kEffects) / sizeof(kEffects[0]));
            return STATUS_OK;
        }
        case 6: {  // setAmplitude(float amplitude)
            float amp = 1.0f;
            AParcel_readFloat(in, &amp);
            if (amp <= 0.0f || amp > 1.0f) {
                AStatus* st = AStatus_fromExceptionCode(EX_ILLEGAL_ARGUMENT);
                AParcel_writeStatusHeader(out, st);
                AStatus_delete(st);
                return STATUS_OK;
            }
            gAmplitude.store(amp);
            writeOkStatus(out);
            return STATUS_OK;
        }
        case 7: {  // setExternalControl(bool enabled)
            writeUnsupportedStatus(out, "external control unsupported");
            return STATUS_OK;
        }
        case 8: {  // getCompositionDelayMax() -> int32
            writeOkStatus(out);
            AParcel_writeInt32(out, 1000);
            return STATUS_OK;
        }
        case 9: {  // getCompositionSizeMax() -> int32
            writeOkStatus(out);
            AParcel_writeInt32(out, 64);
            return STATUS_OK;
        }
        case 10: {  // getSupportedPrimitives() -> int32[]
            static const int32_t kPrims[] = {1, 2, 3, 4, 5, 6, 7, 8};
            writeOkStatus(out);
            AParcel_writeInt32Array(out, kPrims, sizeof(kPrims) / sizeof(kPrims[0]));
            return STATUS_OK;
        }
        case 11: {  // getPrimitiveDuration(int32 primitive) -> int32
            int32_t prim = 1;
            AParcel_readInt32(in, &prim);
            writeOkStatus(out);
            AParcel_writeInt32(out, primitiveDurationMs(prim));
            return STATUS_OK;
        }
        case 12: {  // compose(CompositeEffect[] composite, IVibratorCallback cb)
            int32_t count = 0;
            AParcel_readInt32(in, &count);
            std::vector<VibSegment> segs;
            if (count > 0 && count <= 64) {
                for (int32_t i = 0; i < count; ++i) {
                    int32_t nonNull = 0;
                    if (AParcel_readInt32(in, &nonNull) != STATUS_OK) break;
                    if (nonNull == 0) continue;
                    int32_t startPos = AParcel_getDataPosition(in);
                    int32_t pSize = 0;
                    if (AParcel_readInt32(in, &pSize) != STATUS_OK || pSize < 4) break;
                    int32_t delayMs = 0, prim = 1;
                    float scale = 1.0f;
                    AParcel_readInt32(in, &delayMs);
                    AParcel_readInt32(in, &prim);
                    AParcel_readFloat(in, &scale);
                    AParcel_setDataPosition(in, startPos + pSize);
                    int32_t dur = static_cast<int32_t>(
                            primitiveDurationMs(prim) * std::clamp(scale, 0.5f, 1.3f));
                    if (dur < 14) dur = 14;
                    segs.push_back({delayMs > 0 ? delayMs : 0, dur});
                }
            }
            AIBinder* cb = nullptr;
            AParcel_readStrongBinder(in, &cb);
            ALOGI("IVibrator::compose(count=%d -> %zu segs)", count, segs.size());
            if (!segs.empty()) {
                submitVibration(std::move(segs), false, cb);
            } else if (cb) {
                notifyVibratorComplete(cb);
                AIBinder_decStrong(cb);
            }
            writeOkStatus(out);
            return STATUS_OK;
        }
        case 13: {  // getSupportedAlwaysOnEffects() -> int32[]
            writeOkStatus(out);
            AParcel_writeInt32Array(out, nullptr, 0);
            return STATUS_OK;
        }
        case 14:    // alwaysOnEnable
        case 15:    // alwaysOnDisable
        case 16:    // getResonantFrequency
        case 17:    // getQFactor
        case 18:    // getFrequencyResolution
        case 19:    // getFrequencyMinimum
        case 20:    // getBandwidthAmplitudeMap
        case 21:    // getPwlePrimitiveDurationMax
        case 22:    // getPwleCompositionSizeMax
        case 23:    // getSupportedBraking
        case 24: {  // composePwle
            writeUnsupportedStatus(out, "feature unsupported on ERM motor");
            return STATUS_OK;
        }
        case kTxGetInterfaceVersion: {
            writeOkStatus(out);
            AParcel_writeInt32(out, kIVibratorVersion);
            return STATUS_OK;
        }
        case kTxGetInterfaceHash: {
            writeOkStatus(out);
            AParcel_writeString(out, kIVibratorHash, strlen(kIVibratorHash));
            return STATUS_OK;
        }
        default:
            ALOGW("IVibrator: unhandled tx=%u", code);
            return STATUS_UNKNOWN_TRANSACTION;
    }
}

static AIBinder_Class* gVibClass = nullptr;
static AIBinder_Class* gOplusVibClass = nullptr;

static AIBinder* createVibratorServiceBinder() {
    if (!gVibClass) {
        gVibClass = AIBinder_Class_define(
                kIVibratorDescriptor, onCreateDummy, onDestroyDummy, onTransactVibrator);
    }
    if (!gOplusVibClass) {
        gOplusVibClass = AIBinder_Class_define(
                kIOplusVibDescriptor, onCreateDummy, onDestroyDummy, onTransactOplusVib);
    }
    AIBinder* vib = AIBinder_new(gVibClass, nullptr);
    AIBinder_markVintfStability(vib);

    AIBinder* oplusExt = AIBinder_new(gOplusVibClass, nullptr);
    AIBinder_markVintfStability(oplusExt);

    binder_status_t extSt = AIBinder_setExtension(vib, oplusExt);
    ALOGI("AIBinder_setExtension(IOplusVibrator V2) -> %d", extSt);
    AIBinder_decStrong(oplusExt);
    return vib;
}

}  // namespace

static int runSelfTest() {
    printf("[VibratorAidlBridge] Running self-test...\n");
    gBackend = MotorBackend::NONE;  // keep self-test silent/non-intrusive
    std::thread(vibratorWorkerLoop).detach();

    AIBinder* vib = createVibratorServiceBinder();

    // 1. Check IVibrator version & capabilities
    AParcel *in = nullptr, *out = nullptr;
    AStatus* st = nullptr;
    int32_t ver = -1, caps = 0;
    AIBinder_prepareTransaction(vib, &in);
    AIBinder_transact(vib, kTxGetInterfaceVersion, &in, &out, 0);
    if (out) {
        AParcel_readStatusHeader(out, &st);
        AParcel_readInt32(out, &ver);
        AParcel_delete(out);
        if (st) AStatus_delete(st);
    }
    in = nullptr; out = nullptr; st = nullptr;
    AIBinder_prepareTransaction(vib, &in);
    AIBinder_transact(vib, 1, &in, &out, 0);
    if (out) {
        AParcel_readStatusHeader(out, &st);
        AParcel_readInt32(out, &caps);
        AParcel_delete(out);
        if (st) AStatus_delete(st);
    }
    printf("  IVibrator: ver=%d caps=0x%x\n", ver, caps);

    // 2. Check getExtension() returns IOplusVibrator V2
    AIBinder* ext = nullptr;
    binder_status_t gst = AIBinder_getExtension(vib, &ext);
    int32_t extVer = -1, perfDur = -1;
    if (gst == STATUS_OK && ext) {
        in = nullptr; out = nullptr; st = nullptr;
        AIBinder_prepareTransaction(ext, &in);
        AIBinder_transact(ext, kTxGetInterfaceVersion, &in, &out, 0);
        if (out) {
            AParcel_readStatusHeader(out, &st);
            AParcel_readInt32(out, &extVer);
            AParcel_delete(out);
            if (st) AStatus_delete(st);
        }
        in = nullptr; out = nullptr; st = nullptr;
        AIBinder_prepareTransaction(ext, &in);
        AParcel_writeInt32(in, 0);
        AParcel_writeByte(in, 1);
        AParcel_writeStrongBinder(in, nullptr);
        AIBinder_transact(ext, 9, &in, &out, 0);
        if (out) {
            AParcel_readStatusHeader(out, &st);
            AParcel_readInt32(out, &perfDur);
            AParcel_delete(out);
            if (st) AStatus_delete(st);
        }
        AIBinder_decStrong(ext);
    }
    printf("  IOplusVibrator extension: gst=%d extVer=%d perform(CLICK)=%dms\n",
           gst, extVer, perfDur);

    AIBinder_decStrong(vib);
    int rc = (ver == 2 && caps == 39 && gst == STATUS_OK && extVer == 2 && perfDur > 0) ? 0 : 1;
    fflush(stdout);
    _exit(rc);
}

int main(int argc, char** argv) {
    if (argc > 1 && strcmp(argv[1], "--self-test") == 0) {
        return runSelfTest();
    }

    ALOGI("VibratorAidlBridge starting (AIDL V2 IVibrator + ColorOS IOplusVibrator V2 extension)...");
    probeMotorBackend();
    std::thread(vibratorWorkerLoop).detach();

    ABinderProcess_setThreadPoolMaxThreadCount(4);
    ABinderProcess_startThreadPool();

    AIBinder* vib = createVibratorServiceBinder();
    binder_status_t st = AServiceManager_addService(vib, kIVibratorInstance);
    if (st != STATUS_OK) {
        ALOGE("AServiceManager_addService(%s) failed: %d", kIVibratorInstance, st);
        return 1;
    }
    ALOGI("Registered %s (with IOplusVibrator V2 extension) successfully!", kIVibratorInstance);

    ABinderProcess_joinThreadPool();
    ALOGE("ABinderProcess_joinThreadPool() exited unexpectedly!");
    return 1;
}
