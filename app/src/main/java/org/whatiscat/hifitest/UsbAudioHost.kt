package org.whatiscat.hifitest

/**
 * JNI wrapper around the libusb-based UAC2 host.
 *
 * Native side: app/src/main/cpp/usb/usb_audio.cpp (bit-perfect UAC2, adapted
 * from couchfi-player) + app/src/main/cpp/usb_jni_bridge.cpp (JNI glue +
 * sine/WAV filler) + app/src/main/cpp/wav_loader.cpp (WAV decoder).
 *
 * The Java side only opens a [android.hardware.usb.UsbDeviceConnection] and
 * hands its file descriptor to native; interface claiming, sample-rate control
 * and isochronous streaming all happen inside libusb.
 */
object UsbAudioHost {

    init {
        System.loadLibrary("hifitest")
    }

    /**
     * Wrap [fd] (from UsbDeviceConnection.fileDescriptor) and open the UAC2 device.
     *
     * @param forceS32 when true and [bitDepth] is 24, send 24-bit samples in a
     *   32-bit container (S32_LE, left-justified) instead of native 3-byte
     *   S24_3LE — a compatibility workaround for CX31993-class DACs.
     */
    external fun nativeOpen(fd: Int, sampleRate: Int, bitDepth: Int, useWav: Boolean, forceS32: Boolean): Boolean

    /** Start isochronous streaming (1 kHz sine or the loaded WAV file). */
    external fun nativeStart(): Boolean

    /** Stop streaming and release the device. */
    external fun nativeStop(): Boolean

    // Diagnostics (valid after nativeOpen()).
    external fun nativeGetAltSetting(): Int
    external fun nativeGetMaxPacket(): Int
    external fun nativeGetSubslot(): Int
    external fun nativeGetBitResolution(): Int
    external fun nativeGetChannels(): Int
    external fun nativeGetClockId(): Int

    /** @return the async feedback endpoint address (0x8x), or 0 if none (synchronous DAC). */
    external fun nativeGetFeedbackEndpoint(): Int

    /**
     * @return true once the async feedback endpoint is delivering valid
     * sample-rate reports and closed-loop pacing has engaged (async DAC only).
     */
    external fun nativeIsFeedbackActive(): Boolean

    /** @return the TID of the native streaming thread, or 0 if not started. */
    external fun nativeGetAudioThreadId(): Int
    external fun nativeGetLastError(): String

    /** Load a WAV file for playback (must be called while stopped). */
    external fun nativeLoadWavFile(path: String): Boolean

    /** @return the loaded WAV file's sample rate, or 0 if none loaded. */
    external fun nativeGetWavSampleRate(): Int

    /** @return the loaded WAV file's channel count, or 0 if none loaded. */
    external fun nativeGetWavChannels(): Int

    /** @return the loaded WAV file's total frame count, or 0 if none loaded. */
    external fun nativeGetWavTotalFrames(): Int

    /** @return the current WAV playback position in frames (for the seek bar). */
    external fun nativeGetWavPosition(): Int

    /** Seek the WAV playback to [frame] (clamped). */
    external fun nativeSeekWav(frame: Int): Boolean
}
