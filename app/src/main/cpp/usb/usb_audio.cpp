#include "usb_audio.h"

#include <android/log.h>
#include <libusb.h>

#include <sched.h>
#include <sys/resource.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <string>

#define LOG_TAG "hifitest.usb"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO,  LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN,  LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace hifitest {

namespace {

// UAC constants
constexpr uint8_t kAudioClass              = 0x01;
constexpr uint8_t kSubclassAudioControl    = 0x01;
constexpr uint8_t kSubclassAudioStreaming  = 0x02;

// Class-specific descriptor type
constexpr uint8_t kCsInterface = 0x24;

// AC interface descriptor subtypes (UAC2)
constexpr uint8_t kAcSubtypeClockSource = 0x0A;

// AS interface descriptor subtypes (UAC2)
constexpr uint8_t kAsSubtypeGeneral    = 0x01;
constexpr uint8_t kAsSubtypeFormatType = 0x02;

// UAC2 Clock Source sample-frequency control selector
constexpr uint8_t kCsSamFreqControl = 0x01;

// UAC2 class-specific request codes
constexpr uint8_t kUac2RequestCur    = 0x01;  // SET_CUR
constexpr uint8_t kUac2RequestGetCur = 0x81;  // GET_CUR

// Feedback smoothing: exponential moving-average weight per report. Small
// enough to reject per-microframe jitter, large enough to track real drift.
constexpr double kFeedbackEmaAlpha = 0.25;

// Compact hex dump for descriptor diagnostics.
std::string hexdump(const uint8_t* p, size_t n) {
    std::ostringstream os;
    os << std::hex << std::setfill('0');
    for (size_t i = 0; i < n; ++i) {
        os << std::setw(2) << static_cast<unsigned>(p[i]) << ' ';
    }
    return os.str();
}

// Pin the calling thread to the "big" (highest-frequency) cores so the audio
// resubmission loop can't be scheduled onto a slow little core. Detection uses
// cpufreq max-freq sysfs; if unreadable (SELinux), fall back to the upper half
// of the CPU range, which is where big cores sit on most big.LITTLE SoCs.
void pin_to_big_cores() {
    const int ncpu = static_cast<int>(sysconf(_SC_NPROCESSORS_ONLN));
    if (ncpu <= 0) return;

    long max_freq = -1;
    std::vector<int> big;
    for (int i = 0; i < ncpu; ++i) {
        std::ifstream f("/sys/devices/system/cpu/cpu" + std::to_string(i) +
                        "/cpufreq/cpuinfo_max_freq");
        long freq = 0;
        if (f >> freq && freq > 0) {
            if (freq > max_freq) {
                max_freq = freq;
                big.clear();
                big.push_back(i);
            } else if (freq == max_freq) {
                big.push_back(i);
            }
        }
    }

    cpu_set_t set;
    CPU_ZERO(&set);
    if (big.empty()) {
        // Fallback: upper half of the CPU range (assumed big cluster).
        for (int i = ncpu / 2; i < ncpu; ++i) CPU_SET(i, &set);
    } else {
        for (int c : big) CPU_SET(c, &set);
    }

    if (sched_setaffinity(gettid(), sizeof(cpu_set_t), &set) != 0) {
        LOGW("pin_to_big_cores: sched_setaffinity failed (errno=%d)", errno);
    } else {
        std::string cores;
        for (int i = 0; i < ncpu; ++i) {
            if (CPU_ISSET(i, &set)) cores += std::to_string(i) + " ";
        }
        LOGI("audio thread pinned to cores: [%s] (ncpu=%d)", cores.c_str(), ncpu);
    }
}

} // namespace

UsbAudio::UsbAudio() = default;

UsbAudio::~UsbAudio() {
    stop();
    close();
}

// ── open / close ────────────────────────────────────────────────────────────

bool UsbAudio::open(int fd, int sample_rate_hz, int preferred_bit_res,
                    bool force_s32_container) {
    if (handle_) {
        LOGW("open() called twice");
        return false;
    }
    force_s32_container_ = force_s32_container;

    int r = libusb_set_option(nullptr, LIBUSB_OPTION_NO_DEVICE_DISCOVERY);
    if (r != LIBUSB_SUCCESS && r != LIBUSB_ERROR_NOT_SUPPORTED) {
        LOGE("libusb_set_option NO_DEVICE_DISCOVERY: %s", libusb_error_name(r));
    }

    r = libusb_init(&ctx_);
    if (r != LIBUSB_SUCCESS) {
        LOGE("libusb_init: %s", libusb_error_name(r));
        return false;
    }

    r = libusb_wrap_sys_device(ctx_, (intptr_t) fd, &handle_);
    if (r != LIBUSB_SUCCESS) {
        LOGE("libusb_wrap_sys_device(fd=%d): %s", fd, libusb_error_name(r));
        libusb_exit(ctx_);
        ctx_ = nullptr;
        return false;
    }

    if (!find_streaming_alt(preferred_bit_res)) {
        LOGE("no AudioStreaming alt setting with the requested format");
        close();
        return false;
    }

    // Determine scheduling granularity and feedback packet width from the bus
    // speed. This must be known before start() sizes the feedback transfer.
    {
        libusb_device* dev = libusb_get_device(handle_);
        const int speed = libusb_get_device_speed(dev);
        switch (speed) {
            case LIBUSB_SPEED_FULL:
                frames_per_second_ = 1000;   // one 1 ms frame per slot
                fb_bytes_ = 3;               // 10.14 fixed point
                fb_scale_ = 16384.0;
                break;
            case LIBUSB_SPEED_HIGH:
            case LIBUSB_SPEED_SUPER:
            case LIBUSB_SPEED_SUPER_PLUS:
                frames_per_second_ = 8000;   // eight 125 µs microframes
                fb_bytes_ = 4;               // 16.16 fixed point
                fb_scale_ = 65536.0;
                break;
            default:
                // Unknown speed: assume high-speed (the common UAC2 case).
                frames_per_second_ = 8000;
                fb_bytes_ = 4;
                fb_scale_ = 65536.0;
                LOGW("unknown bus speed; assuming high-speed scheduling");
                break;
        }
        LOGI("bus speed=%d → %d slots/s, %d-byte feedback",
             speed, frames_per_second_, fb_bytes_);
    }

    if (!find_clock_source()) {
        LOGW("no Clock Source found — will try endpoint-level SAM_FREQ (UAC1?)");
    }

    libusb_set_auto_detach_kernel_driver(handle_, 1);

    // Claim the AudioControl interface first so the clock-source control
    // request lands on a claimed target. Needed on Android's usbfs.
    if (ac_if_num_ >= 0) {
        int rc = libusb_claim_interface(handle_, ac_if_num_);
        if (rc != LIBUSB_SUCCESS) {
            LOGW("claim_interface(AC=%d): %s (continuing)",
                 ac_if_num_, libusb_error_name(rc));
        } else {
            LOGI("claimed AC interface %d", ac_if_num_);
        }
    }

    // Activate the streaming alt setting FIRST, then program the sample rate —
    // this matches the kernel snd-usb-audio order. Several dongle DACs
    // (CX31993) latch the clock unreliably when SET_CUR races the alt-setting
    // transition, which shows up as intermittent noise after a rate change.
    r = libusb_claim_interface(handle_, as_if_num_);
    if (r != LIBUSB_SUCCESS) {
        LOGE("claim_interface(AS=%d): %s", as_if_num_, libusb_error_name(r));
        close();
        return false;
    }

    r = libusb_set_interface_alt_setting(handle_, as_if_num_, as_alt_);
    if (r != LIBUSB_SUCCESS) {
        LOGE("set_interface_alt_setting(if=%d alt=%d): %s",
             as_if_num_, as_alt_, libusb_error_name(r));
        close();
        return false;
    }

    // Program the sample rate, verify with GET_CUR, and retry on mismatch so a
    // rate change is deterministic rather than probabilistic.
    bool rate_set = false;
    if (clock_id_ != 0) {
        rate_set = set_clock_frequency_verified(sample_rate_hz);
        if (!rate_set) {
            LOGW("clock-source SET_CUR failed; trying endpoint-level SET_CUR");
        }
    }
    if (!rate_set) {
        // UAC1 / generic fallback: SET_CUR SAM_FREQ on the ISO OUT endpoint.
        rate_set = set_endpoint_frequency(sample_rate_hz);
    }
    if (!rate_set) {
        LOGW("sample-rate set failed; device may remain at a prior rate");
    }

    LOGI("claimed AS interface %d, alt %d, ep=0x%02x, fb=0x%02x, max_packet=%u",
         as_if_num_, as_alt_, ep_out_, ep_fb_, max_packet_);

    sample_rate_ = sample_rate_hz;
    eff_rate_    = sample_rate_hz;
    sample_acc_  = 0.0;
    fb_smooth_   = 0.0;
    fb_active_   = false;
    return true;
}

void UsbAudio::close() {
    stop();
    if (handle_) {
        // Park the AS interface on alt 0 (zero-bandwidth) so the device
        // is quiet before we hand it back to the kernel.
        if (as_if_num_ >= 0) {
            libusb_set_interface_alt_setting(handle_, as_if_num_, 0);
            libusb_release_interface(handle_, as_if_num_);
        }
        if (ac_if_num_ >= 0) {
            libusb_release_interface(handle_, ac_if_num_);
        }
        libusb_close(handle_);
        handle_ = nullptr;
        LOGI("usb close: released AC=%d AS=%d", ac_if_num_, as_if_num_);
    }
    if (ctx_) {
        libusb_exit(ctx_);
        ctx_ = nullptr;
    }
    // Defensive: stop() normally frees these, but a failed open() can reach
    // here without ever having started streaming.
    if (fb_xfer_) {
        libusb_free_transfer(fb_xfer_);
        fb_xfer_ = nullptr;
    }
    fb_buffer_.clear();
    as_if_num_ = -1;
    as_alt_    = 0;
    ep_out_    = 0;
    ep_fb_     = 0;
    max_packet_ = 0;
    ac_if_num_ = -1;
    clock_id_  = 0;
    sample_rate_ = 0;
    eff_rate_    = 0.0;
    sample_acc_  = 0.0;
    fb_smooth_   = 0.0;
    fb_active_   = false;
    frames_per_second_ = 8000;
    fb_bytes_ = 0;
    fb_scale_ = 0.0;
}

// ── descriptor walk ─────────────────────────────────────────────────────────

bool UsbAudio::find_streaming_alt(int preferred_bit_res) {
    libusb_device* dev = libusb_get_device(handle_);
    libusb_config_descriptor* cfg = nullptr;
    int r = libusb_get_active_config_descriptor(dev, &cfg);
    if (r != LIBUSB_SUCCESS) {
        LOGE("get_active_config_descriptor: %s", libusb_error_name(r));
        return false;
    }

    struct Cand {
        int if_num;
        int alt_num;
        int subslot;
        int bit_res;
        int channels;
        uint8_t ep;
        uint8_t fb;
        uint16_t mp;
    };
    std::vector<Cand> candidates;

    LOGI("walking config: %d interfaces", cfg->bNumInterfaces);
    for (uint8_t i = 0; i < cfg->bNumInterfaces; ++i) {
        const libusb_interface& intf = cfg->interface[i];
        for (int a = 0; a < intf.num_altsetting; ++a) {
            const libusb_interface_descriptor& alt = intf.altsetting[a];

            if (alt.bInterfaceClass == kAudioClass &&
                alt.bInterfaceSubClass == kSubclassAudioControl) {
                if (ac_if_num_ < 0) ac_if_num_ = alt.bInterfaceNumber;
                continue;
            }
            if (alt.bInterfaceClass != kAudioClass ||
                alt.bInterfaceSubClass != kSubclassAudioStreaming) {
                continue;
            }

            int subslot = 0, bit_res = 0, channels = 0;
            const uint8_t* p   = alt.extra;
            const uint8_t* end = p + alt.extra_length;
            while (p + 2 <= end && p[0] >= 2 && p + p[0] <= end) {
                if (p[1] == kCsInterface && p[0] >= 3) {
                    // UAC2 FORMAT_TYPE_I (spec §4.9.2). This device reports
                    // bLength=6 with NO bNrChannels field:
                    //   [0] bLength  [1] 0x24  [2] 0x02(FORMAT_TYPE)
                    //   [3] bFormatType(1)  [4] bSubslotSize  [5] bBitResolution
                    // Channel count comes from the AS_GENERAL bNrChPins below.
                    if (p[2] == kAsSubtypeFormatType && p[0] >= 6 && p[3] == 1) {
                        subslot = p[4];   // bytes per sample (2/3/4)
                        bit_res = p[5];   // bits per sample (16/24/32)
                    }
                    // UAC2 AS_GENERAL: bNrChPins at offset 10 = channel count.
                    if (p[2] == kAsSubtypeGeneral && p[0] >= 11) {
                        channels = p[10];
                    }
                }
                p += p[0];
            }

            uint8_t ep = 0;
            uint8_t fb = 0;
            uint16_t mp = 0;
            for (uint8_t e = 0; e < alt.bNumEndpoints; ++e) {
                const libusb_endpoint_descriptor& epd = alt.endpoint[e];
                const bool is_iso =
                    (epd.bmAttributes & LIBUSB_TRANSFER_TYPE_MASK) ==
                    LIBUSB_TRANSFER_TYPE_ISOCHRONOUS;
                if (!is_iso) continue;
                const bool is_out =
                    (epd.bEndpointAddress & LIBUSB_ENDPOINT_DIR_MASK) ==
                    LIBUSB_ENDPOINT_OUT;
                if (is_out) {
                    ep = epd.bEndpointAddress;
                    mp = epd.wMaxPacketSize & 0x07FF;
                    LOGI("    OUT ep=0x%02x wMaxPacketSize=0x%04x (packet=%u +%d xact/microframe) bInterval=%d",
                         ep, epd.wMaxPacketSize, mp,
                         (epd.wMaxPacketSize >> 11) & 0x3, epd.bInterval);
                } else {
                    fb = epd.bEndpointAddress;  // async feedback endpoint
                }
            }

            LOGI("  AS if=%d alt=%d  subslot=%d bits=%d ch=%d ep=0x%02x fb=0x%02x mp=%u extra=%d",
                 alt.bInterfaceNumber, alt.bAlternateSetting,
                 subslot, bit_res, channels, ep, fb, mp, alt.extra_length);
            if (alt.extra_length > 0) {
                LOGI("    extra[%u]: %s", alt.extra_length,
                     hexdump(alt.extra, alt.extra_length).c_str());
            }

            if (ep != 0 && alt.bAlternateSetting > 0) {
                candidates.push_back({
                    alt.bInterfaceNumber, alt.bAlternateSetting,
                    subslot, bit_res, channels, ep, fb, mp
                });
            }
        }
    }

    libusb_free_config_descriptor(cfg);

    if (candidates.empty()) {
        LOGE("no AS alt settings with an ISO OUT endpoint");
        return false;
    }

    // Preference order:
    //   0) (compat) 24-bit data in a 32-bit container, stereo
    //   1) requested bit depth, stereo
    //   2) 24-bit stereo, subslot 3 or 4
    //   3) any stereo with a known bit_res
    //   4) any candidate (format unknown but has ISO OUT)
    auto pick = [&](auto pred) -> int {
        for (size_t i = 0; i < candidates.size(); ++i) {
            if (pred(candidates[i])) return int(i);
        }
        return -1;
    };
    int idx = -1;
    if (force_s32_container_ && preferred_bit_res == 24) {
        // Compatibility workaround for CX31993-class DACs: send 24-bit samples
        // left-justified in a 32-bit subslot instead of native 3-byte S24_3LE.
        idx = pick([&](const Cand& c) { return c.subslot == 4 && c.channels == 2; });
        if (idx < 0) idx = pick([&](const Cand& c) { return c.subslot == 4; });
    }
    if (idx < 0) idx = pick([&](const Cand& c) {
        return c.bit_res == preferred_bit_res && c.channels == 2;
    });
    if (idx < 0) idx = pick([](const Cand& c) {
        return c.bit_res == 24 && (c.subslot == 3 || c.subslot == 4) && c.channels == 2;
    });
    if (idx < 0) idx = pick([](const Cand& c) {
        return c.bit_res >= 16 && c.channels == 2;
    });
    if (idx < 0) idx = pick([](const Cand& c) { return c.subslot > 0; });
    if (idx < 0) idx = 0;

    const Cand& c = candidates[idx];
    as_if_num_    = c.if_num;
    as_alt_       = c.alt_num;
    ep_out_       = c.ep;
    ep_fb_        = c.fb;
    max_packet_   = c.mp;
    subslot_size_ = c.subslot;
    bit_res_      = c.bit_res;
    channels_     = c.channels > 0 ? c.channels : 2;

    // In 24-in-32 mode the wire subslot stays 4 bytes but the meaningful
    // resolution is 24 (left-justified), so report bit_res_ = 24.
    if (force_s32_container_ && preferred_bit_res == 24 && subslot_size_ == 4) {
        bit_res_ = 24;
    }

    LOGI("picked AS if=%d alt=%d  subslot=%d bits=%d ch=%d ep=0x%02x fb=0x%02x mp=%u%s",
         as_if_num_, as_alt_, subslot_size_, bit_res_, channels_, ep_out_, ep_fb_,
         max_packet_,
         (force_s32_container_ && preferred_bit_res == 24) ? " [24-in-32]" : "");
    return true;
}

bool UsbAudio::find_clock_source() {
    if (ac_if_num_ < 0) return false;
    libusb_device* dev = libusb_get_device(handle_);
    libusb_config_descriptor* cfg = nullptr;
    if (libusb_get_active_config_descriptor(dev, &cfg) != LIBUSB_SUCCESS) {
        return false;
    }

    bool found = false;
    for (uint8_t i = 0; i < cfg->bNumInterfaces; ++i) {
        const libusb_interface& intf = cfg->interface[i];
        for (int a = 0; a < intf.num_altsetting; ++a) {
            const libusb_interface_descriptor& alt = intf.altsetting[a];
            if (alt.bInterfaceClass != kAudioClass ||
                alt.bInterfaceSubClass != kSubclassAudioControl) {
                continue;
            }
            const uint8_t* p   = alt.extra;
            const uint8_t* end = p + alt.extra_length;
            while (p + 3 <= end && p[0] >= 3 && p + p[0] <= end) {
                if (p[1] == kCsInterface) {
                    // UAC2 AC subtypes: 0x01 HEADER, 0x02 INPUT_TERMINAL,
                    //   0x03 OUTPUT_TERMINAL, 0x0A CLOCK_SOURCE,
                    //   0x0B CLOCK_SELECTOR, 0x0C CLOCK_MULTIPLIER,
                    //   0x06 FEATURE_UNIT
                    const int subtype = p[2];
                    const int id = (p[0] >= 4) ? p[3] : -1;
                    LOGI("  AC desc subtype=0x%02x id=0x%02x len=%u",
                         subtype, id, p[0]);
                    if (subtype == kAcSubtypeClockSource && p[0] >= 8 && !found) {
                        clock_id_ = p[3];
                        LOGI("    ClockSource id=0x%02x bmAttr=0x%02x bmControls=0x%02x",
                             clock_id_, p[4], p[5]);
                        found = true;
                    }
                }
                p += p[0];
            }
        }
    }
    libusb_free_config_descriptor(cfg);
    return found;
}

bool UsbAudio::set_clock_frequency(int rate) {
    // UAC2: SET_CUR on CS_SAM_FREQ_CONTROL of the Clock Source entity.
    // bmRequestType = 0x21 (Class | Interface | Host-to-Device)
    // wValue        = (CS << 8) | CN ; CS=CS_SAM_FREQ_CONTROL, CN=0
    // wIndex        = (EntityID << 8) | InterfaceNumber
    const uint16_t wValue = uint16_t(kCsSamFreqControl) << 8;
    const uint16_t wIndex = (uint16_t(clock_id_) << 8) | uint16_t(ac_if_num_ & 0xFF);

    uint8_t payload[4] = {
        (uint8_t)(rate         & 0xFF),
        (uint8_t)((rate >>  8) & 0xFF),
        (uint8_t)((rate >> 16) & 0xFF),
        (uint8_t)((rate >> 24) & 0xFF),
    };
    const int r = libusb_control_transfer(
        handle_, /*bmReqType*/ 0x21, kUac2RequestCur,
        wValue, wIndex, payload, sizeof(payload), /*timeout*/ 1000);
    if (r < 0) {
        LOGE("SET_CUR SAM_FREQ(%d) on clock 0x%02x/if%d: %s",
             rate, clock_id_, ac_if_num_, libusb_error_name(r));
        return false;
    }
    LOGI("SET_CUR SAM_FREQ(%d) on clock 0x%02x/if%d → %d bytes",
         rate, clock_id_, ac_if_num_, r);
    return true;
}

int UsbAudio::get_clock_frequency() {
    // UAC2: GET_CUR on CS_SAM_FREQ_CONTROL of the Clock Source entity.
    // bmRequestType = 0xA1 (Class | Interface | Device-to-Host)
    const uint16_t wValue = uint16_t(kCsSamFreqControl) << 8;
    const uint16_t wIndex = (uint16_t(clock_id_) << 8) | uint16_t(ac_if_num_ & 0xFF);
    uint8_t data[4] = {0, 0, 0, 0};
    const int r = libusb_control_transfer(
        handle_, /*bmReqType*/ 0xA1, kUac2RequestGetCur,
        wValue, wIndex, data, sizeof(data), /*timeout*/ 1000);
    if (r < 0) {
        LOGW("GET_CUR SAM_FREQ on clock 0x%02x: %s",
             clock_id_, libusb_error_name(r));
        return -1;
    }
    if (r < 4) {
        LOGW("GET_CUR SAM_FREQ short read: %d bytes", r);
        return -1;
    }
    const int v = static_cast<int>(data[0])
                | (static_cast<int>(data[1]) << 8)
                | (static_cast<int>(data[2]) << 16)
                | (static_cast<int>(data[3]) << 24);
    LOGI("GET_CUR SAM_FREQ on clock 0x%02x → %d", clock_id_, v);
    return v;
}

bool UsbAudio::set_clock_frequency_verified(int rate) {
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (!set_clock_frequency(rate)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        const int got = get_clock_frequency();
        if (got < 0) {
            // GET_CUR unsupported on this firmware: trust the SET_CUR.
            return true;
        }
        if (got == rate) return true;
        LOGW("clock rate verify failed (got %d, want %d), retry %d/3",
             got, rate, attempt + 1);
    }
    return false;
}

bool UsbAudio::set_endpoint_frequency(int rate) {
    // UAC1 / generic fallback: SET_CUR on the ISO OUT endpoint.
    // bmRequestType = 0x22 (Class | Endpoint | Host-to-Device)
    // wValue        = (CS_SAM_FREQ << 8) | CN
    // wIndex        = endpoint address
    const uint16_t wValue = uint16_t(kCsSamFreqControl) << 8;
    uint8_t payload[4] = {
        (uint8_t)(rate         & 0xFF),
        (uint8_t)((rate >>  8) & 0xFF),
        (uint8_t)((rate >> 16) & 0xFF),
        (uint8_t)((rate >> 24) & 0xFF),
    };
    const int r = libusb_control_transfer(
        handle_, /*bmReqType*/ 0x22, kUac2RequestCur,
        wValue, ep_out_, payload, sizeof(payload), /*timeout*/ 1000);
    if (r < 0) {
        LOGW("SET_CUR SAM_FREQ(ep 0x%02x): %s", ep_out_, libusb_error_name(r));
        return false;
    }
    LOGI("SET_CUR SAM_FREQ(ep 0x%02x) → %d Hz", ep_out_, rate);
    return true;
}

// ── streaming ───────────────────────────────────────────────────────────────

int UsbAudio::compute_packet_lengths(int* out_bytes, int count) {
    const int frame_bytes = subslot_size_ * channels_;
    if (frame_bytes <= 0) {
        for (int i = 0; i < count; ++i) out_bytes[i] = 0;
        return 0;
    }
    const int fps = frames_per_second_ > 0 ? frames_per_second_ : 8000;
    const int max_frames = max_packet_ / frame_bytes;
    int total = 0;
    for (int i = 0; i < count; ++i) {
        sample_acc_ += eff_rate_;
        int n_frames = static_cast<int>(sample_acc_ / fps);
        sample_acc_ -= static_cast<double>(n_frames) * fps;

        // Clamp to what the endpoint can carry in one slot, and push the
        // surplus back into the accumulator so no samples are silently lost
        // (the previous code clamped the byte count and dropped the rest,
        // which skewed the long-term rate).
        if (n_frames > max_frames) {
            sample_acc_ += static_cast<double>(n_frames - max_frames) * fps;
            n_frames = max_frames;
        }
        if (n_frames < 0) n_frames = 0;

        const int pkt = n_frames * frame_bytes;
        out_bytes[i] = pkt;
        total += pkt;
    }
    return total;
}

bool UsbAudio::start(PcmFiller filler) {
    if (!handle_ || running_) return false;

    const int frame_bytes = subslot_size_ * channels_;
    if (frame_bytes <= 0 || max_packet_ < frame_bytes) {
        LOGE("invalid streaming geometry (subslot=%d ch=%d max_packet=%u)",
             subslot_size_, channels_, max_packet_);
        return false;
    }

    filler_      = std::move(filler);
    running_     = true;
    in_flight_   = 0;
    sample_acc_  = 0.0;
    eff_rate_    = sample_rate_;
    fb_smooth_   = 0.0;
    fb_active_   = false;

    // Worst case: every packet may carry the endpoint's full payload.
    const int buf_size = max_packet_ * kIsoPacketsPerXfer;
    xfers_.assign(kNumXfers, nullptr);
    buffers_.assign(kNumXfers, std::vector<uint8_t>(buf_size));

    int submitted = 0;
    for (int i = 0; i < kNumXfers; ++i) {
        xfers_[i] = libusb_alloc_transfer(kIsoPacketsPerXfer);
        if (!xfers_[i]) {
            LOGE("alloc_transfer[%d] failed", i);
            goto fail;
        }

        int pkt_lens[kIsoPacketsPerXfer];
        const int total = compute_packet_lengths(pkt_lens, kIsoPacketsPerXfer);

        filler_(buffers_[i].data(), total);

        libusb_fill_iso_transfer(
            xfers_[i], handle_, ep_out_,
            buffers_[i].data(), total,
            kIsoPacketsPerXfer,
            &UsbAudio::on_transfer_done_trampoline, this,
            /* timeout */ 0);

        for (int p = 0; p < kIsoPacketsPerXfer; ++p) {
            xfers_[i]->iso_packet_desc[p].length = pkt_lens[p];
        }

        const int r = libusb_submit_transfer(xfers_[i]);
        if (r != LIBUSB_SUCCESS) {
            LOGE("submit_transfer[%d]: %s", i, libusb_error_name(r));
            goto fail;
        }
        submitted++;
        in_flight_++;
    }

    if (ep_fb_ != 0) {
        if (submit_feedback()) {
            in_flight_++;   // keep the event loop alive until feedback is reaped
        } else {
            LOGW("feedback endpoint 0x%02x: submit failed, open-loop fallback",
                 ep_fb_);
        }
    }

    event_thread_ = std::thread([this]() {
        // Record our TID (for PerformanceHintManager) and pin to the big
        // cores so the resubmission loop isn't scheduled onto a little core.
        audio_tid_ = static_cast<int>(gettid());
        pin_to_big_cores();
        // Best-effort: raise this thread's priority so isochronous resubmission
        // is less likely to underrun under GC/scheduling pressure. Harmless if
        // the OS caps the nice value (Android apps cannot use SCHED_FIFO).
        if (setpriority(PRIO_PROCESS, 0, -16) != 0) {
            LOGW("setpriority(-16) failed (errno=%d); audio thread may be "
                 "deprioritized under load", errno);
        }
        while (running_ || in_flight_ > 0) {
            timeval tv { 0, 100 * 1000 };
            libusb_handle_events_timeout_completed(ctx_, &tv, nullptr);
        }
        // The event thread is the sole owner of transfer teardown from here
        // on: by the time the loop exits every transfer has been reaped (its
        // callback returned without resubmitting), so nothing is in flight and
        // these frees cannot race stop().
        for (libusb_transfer* x : xfers_) {
            if (x) libusb_free_transfer(x);
        }
        xfers_.clear();
        buffers_.clear();
        if (fb_xfer_) {
            libusb_free_transfer(fb_xfer_);
            fb_xfer_ = nullptr;
        }
        fb_buffer_.clear();
        fb_active_ = false;
    });

    LOGI("streaming started: %d xfers × %d iso-packets, %s (mean %d B/pkt, max_packet=%u)",
         kNumXfers, kIsoPacketsPerXfer,
         (ep_fb_ != 0) ? "async feedback closed-loop" : "open-loop (no feedback)",
         (sample_rate_ * frame_bytes) / frames_per_second_, max_packet_);
    return true;

fail:
    // Unwind a partially-built pipeline so a failed start() leaves the object
    // reusable (previously this leaked transfers and left running_ set).
    running_ = false;
    for (int j = 0; j < submitted; ++j) {
        libusb_cancel_transfer(xfers_[j]);
    }
    while (in_flight_ > 0) {
        timeval tv { 0, 50 * 1000 };
        libusb_handle_events_timeout_completed(ctx_, &tv, nullptr);
    }
    for (libusb_transfer* x : xfers_) {
        if (x) libusb_free_transfer(x);
    }
    xfers_.clear();
    buffers_.clear();
    if (fb_xfer_) {
        libusb_free_transfer(fb_xfer_);
        fb_xfer_ = nullptr;
    }
    fb_buffer_.clear();
    fb_active_ = false;
    filler_ = nullptr;
    return false;
}

void UsbAudio::stop() {
    if (!running_) return;
    running_ = false;   // signal; the event thread drains and frees transfers
    if (event_thread_.joinable()) {
        event_thread_.join();
    }
    filler_ = nullptr;
    LOGI("streaming stopped");
}

// ── transfer callbacks ──────────────────────────────────────────────────────

void UsbAudio::on_transfer_done_trampoline(libusb_transfer* xfer) {
    static_cast<UsbAudio*>(xfer->user_data)->on_transfer_done(xfer);
}

void UsbAudio::on_transfer_done(libusb_transfer* xfer) {
    if (!running_ || xfer->status == LIBUSB_TRANSFER_CANCELLED) {
        in_flight_--;
        return;
    }
    if (xfer->status != LIBUSB_TRANSFER_COMPLETED) {
        LOGW("iso xfer status=%d", xfer->status);
    }
    // Per-packet status: the overall xfer status can be COMPLETED even if an
    // individual microframe was late/empty. A short actual_length (even with
    // status==COMPLETED) is a missed/underrun microframe — the real signal
    // for host-side scheduling problems. Flag both cases.
    for (int p = 0; p < xfer->num_iso_packets; ++p) {
        const int ps = xfer->iso_packet_desc[p].status;
        const unsigned al = xfer->iso_packet_desc[p].actual_length;
        const unsigned el = xfer->iso_packet_desc[p].length;
        if (ps != LIBUSB_TRANSFER_COMPLETED || al != el) {
            LOGW("iso pkt[%d] status=%d actual_len=%u expected=%u",
                 p, ps, al, el);
        }
    }

    int pkt_lens[kIsoPacketsPerXfer];
    const int total = compute_packet_lengths(pkt_lens, kIsoPacketsPerXfer);

    if (filler_) {
        filler_(xfer->buffer, total);
    }
    for (int p = 0; p < kIsoPacketsPerXfer; ++p) {
        xfer->iso_packet_desc[p].length = pkt_lens[p];
    }
    xfer->length = total;
    const int r = libusb_submit_transfer(xfer);
    if (r != LIBUSB_SUCCESS) {
        LOGE("resubmit: %s", libusb_error_name(r));
        in_flight_--;
    }
}

void UsbAudio::on_feedback_done_trampoline(libusb_transfer* xfer) {
    static_cast<UsbAudio*>(xfer->user_data)->on_feedback_done(xfer);
}

void UsbAudio::on_feedback_done(libusb_transfer* xfer) {
    if (!running_ || xfer->status == LIBUSB_TRANSFER_CANCELLED) {
        in_flight_--;
        return;
    }

    if (xfer->status == LIBUSB_TRANSFER_COMPLETED &&
        xfer->iso_packet_desc[0].status == LIBUSB_TRANSFER_COMPLETED) {
        const unsigned alen = xfer->iso_packet_desc[0].actual_length;
        if (alen >= static_cast<unsigned>(fb_bytes_)) {
            // Little-endian sample-count report. UAC2 feedback:
            //   full speed : 3 bytes, 10.14 fixed point → samples per 1 ms frame
            //   high/super : 4 bytes, 16.16 fixed point → samples per microframe
            uint32_t raw = fb_buffer_[0] | (fb_buffer_[1] << 8);
            if (fb_bytes_ >= 3) raw |= static_cast<uint32_t>(fb_buffer_[2]) << 16;
            if (fb_bytes_ >= 4) raw |= static_cast<uint32_t>(fb_buffer_[3]) << 24;

            const double slot    = static_cast<double>(raw) / fb_scale_;
            const double nominal = static_cast<double>(sample_rate_) / frames_per_second_;

            // Ignore zero / absurd reports (device not locked yet, or garbage).
            if (raw != 0 && slot > 0.0 && slot < nominal * 8.0) {
                const double alpha = fb_active_ ? kFeedbackEmaAlpha : 1.0;
                fb_smooth_ = fb_smooth_ * (1.0 - alpha) + slot * alpha;
                eff_rate_  = fb_smooth_ * frames_per_second_;

                // Guard against a glitchy report overrunning the endpoint.
                if (eff_rate_ < sample_rate_ * 0.25) eff_rate_ = sample_rate_ * 0.25;
                if (eff_rate_ > sample_rate_ * 4.0)  eff_rate_ = sample_rate_ * 4.0;

                if (!fb_active_) {
                    fb_active_ = true;
                    LOGI("feedback engaged: ep=0x%02x (%d-byte %s), eff_rate=%.1f Hz",
                         ep_fb_, fb_bytes_,
                         (fb_bytes_ == 3 ? "10.14" : "16.16"), eff_rate_);
                }
            }
        }
    } else if (xfer->status != LIBUSB_TRANSFER_COMPLETED) {
        LOGW("feedback xfer status=%d", xfer->status);
    }

    if (!submit_feedback()) {
        LOGW("feedback resubmit failed; falling back to open-loop");
        fb_active_ = false;
        eff_rate_  = sample_rate_;
        in_flight_--;
    }
}

bool UsbAudio::submit_feedback() {
    if (ep_fb_ == 0 || fb_bytes_ <= 0) return false;

    if (!fb_xfer_) {
        fb_buffer_.assign(fb_bytes_ > 0 ? fb_bytes_ : 4, 0);
        fb_xfer_ = libusb_alloc_transfer(1);
        if (!fb_xfer_) {
            LOGE("alloc_transfer(feedback) failed");
            fb_buffer_.clear();
            return false;
        }
        libusb_fill_iso_transfer(
            fb_xfer_, handle_, ep_fb_,
            fb_buffer_.data(), fb_bytes_, 1,
            &UsbAudio::on_feedback_done_trampoline, this,
            /* timeout */ 0);
    }

    fb_xfer_->iso_packet_desc[0].length = fb_bytes_;
    fb_xfer_->length = fb_bytes_;
    const int r = libusb_submit_transfer(fb_xfer_);
    if (r != LIBUSB_SUCCESS) {
        LOGE("submit_transfer(feedback 0x%02x): %s", ep_fb_, libusb_error_name(r));
        libusb_free_transfer(fb_xfer_);
        fb_xfer_ = nullptr;
        fb_buffer_.clear();
        return false;
    }
    return true;
}

} // namespace hifitest
