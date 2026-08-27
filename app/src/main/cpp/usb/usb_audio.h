#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <thread>
#include <vector>

struct libusb_context;
struct libusb_device_handle;
struct libusb_transfer;

namespace hifitest {

// =============================================================================
// UsbAudio — self-contained UAC2 isochronous-OUT sink over libusb (bit-perfect).
//
// This is the PORTABLE core of the sample project. To use it in another app
// you only need:
//   * this .h/.cpp pair
//   * a libusb 1.0.27+ static lib + its header (see the sample CMakeLists.txt)
//   * an already-open USB device file descriptor (Android's
//     UsbDeviceConnection.fileDescriptor, or any libusb-usable sys fd)
//
// It is framework-agnostic: no JNI, no Android UI, no file formats — those
// live in usb_jni_bridge.cpp / wav_loader.cpp as the example glue.
//
// Bit-perfect rate: per-packet sample counts come from a fractional
// accumulator, so the long-term rate is exactly sample_rate_hz (44.1 kHz's
// 22.05 samples/microframe becomes a 5/6 alternating packet pattern).
//
// Async (closed-loop) mode: if the streaming interface exposes a UAC2 async
// feedback endpoint (an ISO IN endpoint), the host also submits a feedback
// transfer and adjusts the pacing rate to follow the DAC's reported sample
// count instead of the fixed nominal rate. This removes the drift that a
// synchronous DAC suffers (see feedback_active()).
//
// Sample layout: interleaved, LEFT-justified (MSB-aligned) per UAC2 §2.3.1.2.
// subslot_size()/bit_resolution()/channels() report the negotiated format.
//
// Life cycle:
//   UsbAudio a;
//   a.open(fd, 48000, 24);        // fd, sample rate, preferred bit depth
//   a.start([](uint8_t* buf, int nbytes) { /* fill interleaved PCM */ });
//   ...
//   a.stop();
//   a.close();                    // destructor also calls stop()+close()
//
// Adapted from couchfi-player (edevinney/couchfi-player), verified end-to-end
// on XMOS-based UAC2 DACs.
// =============================================================================
class UsbAudio {
public:
    using PcmFiller = std::function<void(uint8_t* buf, int nbytes)>;

    UsbAudio();
    ~UsbAudio();

    UsbAudio(const UsbAudio&) = delete;
    UsbAudio& operator=(const UsbAudio&) = delete;

    // Opens the device, finds the right UAC2 alt setting for the preferred
    // bit depth, and configures the clock source for `sample_rate_hz`.
    // Does not start streaming.
    //
    // `force_s32_container` is a compatibility knob for CX31993-class DACs
    // whose native 24-bit (3-byte S24_3LE) mode is unreliable: when true and
    // preferred_bit_res == 24, the host selects a 32-bit (4-byte) alt setting
    // and sends 24-bit samples left-justified inside the 32-bit subslot.
    bool open(int fd, int sample_rate_hz, int preferred_bit_res = 24,
              bool force_s32_container = false);
    void close();

    // Starts submitting ISO transfers on a background event thread.
    // `filler` is called from that thread whenever a buffer needs samples.
    bool start(PcmFiller filler);
    void stop();

    // Diagnostics (populated after open()).
    int alt_setting()      const { return as_alt_; }
    int max_packet_bytes() const { return max_packet_; }
    int clock_source_id()  const { return clock_id_; }
    int subslot_size()     const { return subslot_size_; }  // bytes per sample
    int bit_resolution()   const { return bit_res_; }
    int channels()         const { return channels_; }
    int feedback_endpoint() const { return ep_fb_; }

    // True once the async feedback endpoint has delivered at least one valid
    // sample-rate report and closed-loop pacing has taken over. Always false
    // for synchronous DACs (no feedback endpoint).
    bool feedback_active() const { return fb_active_.load(); }

    // TID of the streaming event thread (0 until start()). Exposed so the Java
    // layer can attach a PerformanceHintManager hint session to it.
    int audio_thread_tid() const { return audio_tid_.load(); }

private:
    static void on_transfer_done_trampoline(libusb_transfer* xfer);
    void on_transfer_done(libusb_transfer* xfer);

    static void on_feedback_done_trampoline(libusb_transfer* xfer);
    void on_feedback_done(libusb_transfer* xfer);

    bool find_streaming_alt(int preferred_bit_res);
    bool find_clock_source();
    bool set_clock_frequency(int rate);
    int  get_clock_frequency();               // GET_CUR, or -1 if unsupported
    bool set_clock_frequency_verified(int rate);  // SET_CUR + GET_CUR + retry
    bool set_endpoint_frequency(int rate);

    // Allocate + submit the (single) async feedback IN transfer. Returns
    // false and releases resources if the endpoint is absent or submit fails.
    bool submit_feedback();

    // Populates per-packet lengths (bytes) for one ISO transfer.
    // Returns total bytes = sum of the per-packet lengths.
    int compute_packet_lengths(int* out_bytes, int count);

    libusb_context*        ctx_     = nullptr;
    libusb_device_handle*  handle_  = nullptr;

    int      as_if_num_     = -1;
    int      as_alt_        = 0;
    uint8_t  ep_out_        = 0;
    uint8_t  ep_fb_         = 0;    // async feedback endpoint (0 = none)
    uint16_t max_packet_    = 0;
    int      ac_if_num_     = -1;   // AudioControl interface, for descriptors
    uint8_t  clock_id_      = 0;    // UAC2 Clock Source entity ID
    int      sample_rate_   = 0;
    int      subslot_size_  = 0;    // bytes per sample in the chosen alt
    int      bit_res_       = 0;
    int      channels_      = 0;
    bool     force_s32_container_ = false;  // 24-bit-in-32-bit compatibility mode

    // Scheduling granularity: high/super speed = 8000 microframes per second,
    // full speed = 1000 one-millisecond frames per second. Low speed has no
    // isochronous transfers and is not supported for audio.
    int      frames_per_second_ = 8000;

    PcmFiller filler_;
    std::vector<libusb_transfer*>        xfers_;
    std::vector<std::vector<uint8_t>>    buffers_;

    // 8 iso-packets per transfer = 8 microframes = 1 ms (high-speed). 16 ms was
    // the original pipeline depth; 24 ms is a +50% middle ground: enough extra
    // headroom to absorb an occasional ~20 ms scheduler stall (the suspected
    // cause of the intermittent noise), while staying well under the queue
    // depth that made >48 kHz streams go silent (32/100 transfers).
    static constexpr int kNumXfers            = 24;
    static constexpr int kIsoPacketsPerXfer   = 8;

    // Fractional-rate accumulator. `eff_rate_` is the pacing rate in Hz:
    // it equals sample_rate_ while open-loop, and tracks the DAC's feedback
    // once closed-loop is engaged. Touched only on the event thread (or on
    // the caller thread before the event thread is started).
    double   sample_acc_ = 0.0;
    double   eff_rate_   = 0.0;

    // Async feedback state. Everything except fb_active_ is touched only on
    // the event thread.
    libusb_transfer*     fb_xfer_   = nullptr;
    std::vector<uint8_t> fb_buffer_;
    int                  fb_bytes_  = 0;    // 3 = full speed, 4 = high/super
    double               fb_scale_  = 0.0;  // 16384 (10.14) or 65536 (16.16)
    double               fb_smooth_ = 0.0;  // EMA of samples per scheduling slot
    std::atomic<bool>    fb_active_{false};

    std::atomic<bool>  running_{false};
    std::atomic<int>   in_flight_{0};
    std::atomic<int>   audio_tid_{0};
    std::thread        event_thread_;
};

} // namespace hifitest
