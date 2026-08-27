#include <jni.h>

#include <android/log.h>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>

#include "usb/usb_audio.h"
#include "wav_loader.h"

#define LOG_TAG "hifitest.usbjni"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace {

std::unique_ptr<hifitest::UsbAudio> g_usb;
std::mutex g_mu;
std::mutex g_pos_mu;   // guards g_wav_playhead (event thread vs. UI seek/query)
std::string g_last_error;

// Output format, configured in nativeOpen() before start().
int g_subslot  = 0;
int g_bitres   = 0;
int g_channels = 0;
int g_rate     = 0;

// Sine state (only mutated by the libusb event thread after start).
double g_phase = 0.0;
double g_step  = 0.0;

// WAV source (loaded by nativeLoadWavFile() while stopped).
hifitest::WavData g_wav;
bool g_use_wav = false;
double g_wav_playhead = 0.0;   // only mutated by the event thread
double g_wav_ratio    = 1.0;   // WAV frames consumed per output frame

constexpr double kTwoPi     = 2.0 * 3.14159265358979323846;
constexpr double kSineHz    = 1000.0;
constexpr double kAmplitude = 0.25;   // ~ -12 dBFS

// Pack one float sample into a UAC2 subslot. UAC2 §2.3.1.2: samples are
// LEFT-justified (MSB-aligned) within the subslot (e.g. 24-in-32).
void pack_sample(uint8_t* dst, double v, int subslot, int bitres) {
    const int shift = (subslot * 8) - bitres;
    const double scale = double((int64_t(1) << (bitres - 1)) - 1);
    if (v > 1.0) v = 1.0;
    if (v < -1.0) v = -1.0;
    const int32_t  s = int32_t(v * scale);
    const uint32_t u = uint32_t(s) << shift;
    for (int b = 0; b < subslot; ++b) {
        dst[b] = uint8_t((u >> (b * 8)) & 0xFF);
    }
}

float read_wav_sample(double pos, int ch) {
    const int total = g_wav.total_frames;
    const int wch = g_wav.channels;
    if (total <= 0 || wch <= 0) return 0.0f;
    if (ch >= wch) ch = wch - 1;
    if (ch < 0) ch = 0;
    int i0 = static_cast<int>(pos);
    if (i0 >= total) i0 = total - 1;
    if (i0 < 0) i0 = 0;
    const float frac = static_cast<float>(pos - static_cast<double>(i0));
    const int i1 = (i0 + 1 < total) ? (i0 + 1) : i0;
    const float s0 = g_wav.samples[static_cast<size_t>(i0) * wch + ch];
    const float s1 = g_wav.samples[static_cast<size_t>(i1) * wch + ch];
    return s0 + (s1 - s0) * frac;
}

void source_filler(uint8_t* buf, int nbytes) {
    if (g_subslot <= 0 || g_channels <= 0) {
        std::memset(buf, 0, nbytes);
        return;
    }
    const int frame_bytes = g_subslot * g_channels;
    const int frames = nbytes / frame_bytes;
    const bool use_wav = g_use_wav && g_wav.valid();
    const int wch = use_wav ? g_wav.channels : 0;

    double wav_pos = 0.0;
    if (use_wav) {
        std::lock_guard<std::mutex> lk(g_pos_mu);
        wav_pos = g_wav_playhead;
    }

    for (int f = 0; f < frames; ++f) {
        for (int c = 0; c < g_channels; ++c) {
            double s;
            if (use_wav) {
                s = read_wav_sample(wav_pos, (wch == 1) ? 0 : c);
            } else {
                s = std::sin(g_phase) * kAmplitude;
            }
            pack_sample(buf + f * frame_bytes + c * g_subslot, s, g_subslot, g_bitres);
        }
        if (use_wav) {
            wav_pos += g_wav_ratio;
            if (wav_pos >= static_cast<double>(g_wav.total_frames)) {
                wav_pos = 0.0;  // loop
            }
        } else {
            g_phase += g_step;
            if (g_phase >= kTwoPi) g_phase -= kTwoPi;
        }
    }

    if (use_wav) {
        std::lock_guard<std::mutex> lk(g_pos_mu);
        g_wav_playhead = wav_pos;
    }
}

}  // namespace

extern "C" {

JNIEXPORT jboolean JNICALL
Java_org_whatiscat_hifitest_UsbAudioHost_nativeOpen(
    JNIEnv* /* env */, jobject /* thiz */,
    jint fd, jint sampleRate, jint bitDepth, jboolean useWav,
    jboolean forceS32) {
    std::lock_guard<std::mutex> lock(g_mu);

    g_usb.reset();
    auto usb = std::make_unique<hifitest::UsbAudio>();
    if (!usb->open(int(fd), int(sampleRate), int(bitDepth),
                   forceS32 == JNI_TRUE)) {
        g_last_error = "UsbAudio::open failed (see logcat tag hifitest.usb)";
        return JNI_FALSE;
    }

    g_subslot  = usb->subslot_size();
    g_bitres   = usb->bit_resolution();
    g_channels = usb->channels();
    g_rate     = int(sampleRate);
    g_use_wav  = (useWav == JNI_TRUE);
    g_phase    = 0.0;
    g_step     = kTwoPi * kSineHz / (g_rate > 0 ? g_rate : 48000);
    g_wav_playhead = 0.0;
    g_wav_ratio = g_wav.sample_rate > 0
        ? double(g_wav.sample_rate) / double(g_rate > 0 ? g_rate : 48000)
        : 1.0;

    g_usb = std::move(usb);
    g_last_error.clear();

    LOGI("nativeOpen ok: alt=%d subslot=%d bits=%d ch=%d mp=%u clock=0x%02x src=%s",
         g_usb->alt_setting(), g_subslot, g_bitres, g_channels,
         g_usb->max_packet_bytes(), g_usb->clock_source_id(),
         g_use_wav ? "wav" : "sine");
    return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL
Java_org_whatiscat_hifitest_UsbAudioHost_nativeStart(
    JNIEnv* /* env */, jobject /* thiz */) {
    std::lock_guard<std::mutex> lock(g_mu);
    if (!g_usb) {
        g_last_error = "not open";
        return JNI_FALSE;
    }
    const bool ok = g_usb->start(&source_filler);
    if (!ok) g_last_error = "UsbAudio::start failed";
    return ok ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL
Java_org_whatiscat_hifitest_UsbAudioHost_nativeStop(
    JNIEnv* /* env */, jobject /* thiz */) {
    std::lock_guard<std::mutex> lock(g_mu);
    // Destructor calls stop() + close(): releases interfaces, re-parks alt 0,
    // and hands the device back via libusb_exit. The Java UsbDeviceConnection
    // is then closed by the activity.
    g_usb.reset();
    return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL
Java_org_whatiscat_hifitest_UsbAudioHost_nativeLoadWavFile(
    JNIEnv* env, jobject /* thiz */, jstring path) {
    const char* utf = env->GetStringUTFChars(path, nullptr);
    const std::string p = utf ? utf : "";
    if (utf) env->ReleaseStringUTFChars(path, utf);

    hifitest::WavData w;
    std::string error;
    std::lock_guard<std::mutex> lock(g_mu);
    if (!hifitest::load_wav_file(p, w, error)) {
        g_last_error = error;
        return JNI_FALSE;
    }
    g_wav = std::move(w);
    g_last_error.clear();
    LOGI("WAV loaded: rate=%d ch=%d frames=%d",
         g_wav.sample_rate, g_wav.channels, g_wav.total_frames);
    return JNI_TRUE;
}

JNIEXPORT jint JNICALL
Java_org_whatiscat_hifitest_UsbAudioHost_nativeGetWavSampleRate(
    JNIEnv* /* env */, jobject /* thiz */) {
    std::lock_guard<std::mutex> lock(g_mu);
    return g_wav.sample_rate;
}

JNIEXPORT jint JNICALL
Java_org_whatiscat_hifitest_UsbAudioHost_nativeGetWavChannels(
    JNIEnv* /* env */, jobject /* thiz */) {
    std::lock_guard<std::mutex> lock(g_mu);
    return g_wav.channels;
}

JNIEXPORT jint JNICALL
Java_org_whatiscat_hifitest_UsbAudioHost_nativeGetWavTotalFrames(
    JNIEnv* /* env */, jobject /* thiz */) {
    std::lock_guard<std::mutex> lock(g_mu);
    return g_wav.total_frames;
}

JNIEXPORT jint JNICALL
Java_org_whatiscat_hifitest_UsbAudioHost_nativeGetWavPosition(
    JNIEnv* /* env */, jobject /* thiz */) {
    std::lock_guard<std::mutex> lock(g_pos_mu);
    return static_cast<jint>(g_wav_playhead);
}

JNIEXPORT jboolean JNICALL
Java_org_whatiscat_hifitest_UsbAudioHost_nativeSeekWav(
    JNIEnv* /* env */, jobject /* thiz */, jint frame) {
    std::lock_guard<std::mutex> lock(g_pos_mu);
    if (g_wav.total_frames <= 0) return JNI_FALSE;
    int f = frame;
    if (f < 0) f = 0;
    if (f >= g_wav.total_frames) f = g_wav.total_frames - 1;
    g_wav_playhead = static_cast<double>(f);
    return JNI_TRUE;
}

JNIEXPORT jint JNICALL
Java_org_whatiscat_hifitest_UsbAudioHost_nativeGetAltSetting(
    JNIEnv* /* env */, jobject /* thiz */) {
    std::lock_guard<std::mutex> lock(g_mu);
    return g_usb ? g_usb->alt_setting() : 0;
}

JNIEXPORT jint JNICALL
Java_org_whatiscat_hifitest_UsbAudioHost_nativeGetMaxPacket(
    JNIEnv* /* env */, jobject /* thiz */) {
    std::lock_guard<std::mutex> lock(g_mu);
    return g_usb ? g_usb->max_packet_bytes() : 0;
}

JNIEXPORT jint JNICALL
Java_org_whatiscat_hifitest_UsbAudioHost_nativeGetSubslot(
    JNIEnv* /* env */, jobject /* thiz */) {
    std::lock_guard<std::mutex> lock(g_mu);
    return g_usb ? g_usb->subslot_size() : 0;
}

JNIEXPORT jint JNICALL
Java_org_whatiscat_hifitest_UsbAudioHost_nativeGetBitResolution(
    JNIEnv* /* env */, jobject /* thiz */) {
    std::lock_guard<std::mutex> lock(g_mu);
    return g_usb ? g_usb->bit_resolution() : 0;
}

JNIEXPORT jint JNICALL
Java_org_whatiscat_hifitest_UsbAudioHost_nativeGetChannels(
    JNIEnv* /* env */, jobject /* thiz */) {
    std::lock_guard<std::mutex> lock(g_mu);
    return g_usb ? g_usb->channels() : 0;
}

JNIEXPORT jint JNICALL
Java_org_whatiscat_hifitest_UsbAudioHost_nativeGetClockId(
    JNIEnv* /* env */, jobject /* thiz */) {
    std::lock_guard<std::mutex> lock(g_mu);
    return g_usb ? g_usb->clock_source_id() : 0;
}

JNIEXPORT jint JNICALL
Java_org_whatiscat_hifitest_UsbAudioHost_nativeGetFeedbackEndpoint(
    JNIEnv* /* env */, jobject /* thiz */) {
    std::lock_guard<std::mutex> lock(g_mu);
    return g_usb ? g_usb->feedback_endpoint() : 0;
}

JNIEXPORT jboolean JNICALL
Java_org_whatiscat_hifitest_UsbAudioHost_nativeIsFeedbackActive(
    JNIEnv* /* env */, jobject /* thiz */) {
    std::lock_guard<std::mutex> lock(g_mu);
    return (g_usb && g_usb->feedback_active()) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jint JNICALL
Java_org_whatiscat_hifitest_UsbAudioHost_nativeGetAudioThreadId(
    JNIEnv* /* env */, jobject /* thiz */) {
    std::lock_guard<std::mutex> lock(g_mu);
    return g_usb ? g_usb->audio_thread_tid() : 0;
}

JNIEXPORT jstring JNICALL
Java_org_whatiscat_hifitest_UsbAudioHost_nativeGetLastError(
    JNIEnv* env, jobject /* thiz */) {
    std::lock_guard<std::mutex> lock(g_mu);
    return env->NewStringUTF(g_last_error.c_str());
}

}  // extern "C"
