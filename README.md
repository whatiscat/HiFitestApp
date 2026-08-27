# HiFitest — USB DAC 直连示例项目（libusb + UAC2，bit-perfect）

一个最小、可移植的 Android 示例：**绕过 AudioFlinger，用 libusb 直接向 UAC2 USB DAC
推送等时（isochronous）PCM**，实现逐位正确的 bit-perfect 播放。目标芯片：
Conexant CX31993 类 USB-C 小尾巴（同样适用于 XMOS 等 UAC2 DAC）。

> **AI 参与声明**：本项目由 AI（大语言模型）辅助开发，参与范围包括代码实现、真机调试、
> 问题定位与文档撰写；AI 生成内容均已经过人工审查与验证。项目以
> [Apache License 2.0](LICENSE) 开源，完整声明见 [NOTICE](NOTICE)。

## 定位

| 层 | 文件 | 是否可移植 |
| --- | --- | --- |
| **核心（可移植）** | `app/src/main/cpp/usb/usb_audio.{h,cpp}` | ✅ 自包含，只依赖 libusb |
| 示例辅助 | `app/src/main/cpp/wav_loader.{h,cpp}` | ✅ 自包含（WAV 解码） |
| 示例粘合 | `app/src/main/cpp/usb_jni_bridge.cpp` | 示例：JNI + 正弦波/WAV 填充器 |
| 示例 UI | `UsbAudioHost.kt` / `UsbDacActivity.kt` | 示例：设备枚举/权限/进度条 |

> **真机验证结论**：传输层零丢包（logcat 无 `iso pkt` 错误），采样率/位深/变长包全部逐位正确。
> 真机调试中定位到两类独立问题：① CX31993 采样率重协商时序（`SET_CUR` 与 alt-setting 竞争，
> 已改为「先 set alt、再 SET_CUR」并加 `GET_CUR` 回读校验）；② **系统侧因素**——华为 iAware
> 后台强杀 + 热降频导致的「随机杂音/无声」，与 USB 音频代码无关，集成时须用前台服务等手段处理，
> 详见下文「集成注意事项」。

## 目录结构

```
app/src/main/
├── java/org/whatiscat/hifitest/
│   ├── UsbAudioHost.kt        # JNI 封装（native 方法 + loadLibrary）
│   └── UsbDacActivity.kt      # UI：枚举/权限/WAV 选择/进度条 seek/日志
├── cpp/
│   ├── CMakeLists.txt         # 链接预编译 libusb，编译核心 + 粘合层
│   ├── usb/usb_audio.h        # ★ UsbAudio 核心（可移植）
│   ├── usb/usb_audio.cpp      # ★ UAC2 等时传输实现
│   ├── usb_jni_bridge.cpp     # JNI 桥接 + 填充器示例
│   ├── wav_loader.h/.cpp      # WAV 解码（PCM 8/16/24/32 + float 32/64 + 0xFFFE 扩展格式）
│   ├── include/libusb.h       # libusb 头文件
│   └── libs/arm64-v8a/libusb-1.0.a  # libusb 1.0.27 预编译静态库
└── res/layout/activity_usb_dac.xml
```

## 架构

```
┌─────────────────────────────────────────────┐
│ Kotlin（UsbDacActivity）                    │
│  UsbManager 枚举/权限 → UsbDeviceConnection │
│        │  fileDescriptor (fd)               │
└────────┼────────────────────────────────────┘
         │ JNI
┌────────▼────────────────────────────────────┐
│ usb_jni_bridge.cpp（粘合层示例）             │
│  · 持有 UsbAudio 实例                        │
│  · PcmFiller 回调：正弦波 或 WAV(线性重采样) │
│  · seek / 位置查询（g_pos_mu 互斥）          │
└────────┬────────────────────────────────────┘
         │ C++
┌────────▼────────────────────────────────────┐
│ UsbAudio（核心，可移植）                      │
│  · libusb_wrap_sys_device(fd)                │
│  · 描述符遍历 → 选 alt setting（按位深）     │
│  · 解析 Clock Source → SET_CUR SAM_FREQ      │
│  · 等时 OUT：变长包 + 分数累加器             │
│  · 异步模式：读 feedback IN → 闭环调速       │
└────────┬───────────────────────▲────────────┘
         │ USB isochronous OUT   │ feedback IN (异步 DAC)
         ▼                       │
      UAC2 USB DAC ──────────────┘
```

## 构建

- Android Studio（AGP 8.13 / Gradle 8.13 / Kotlin 2.0.21，compileSdk 36）。
- NDK `27.0.12077973`（已在 `build.gradle.kts` 固定，与预编译 libusb 一致）。
- 仅 `arm64-v8a`（预编译 libusb 只有该 ABI；其他 ABI 需自行交叉编译 libusb）。

## 使用

1. 插入 USB DAC → 打开应用 → 点「刷新」选中设备。
2. 选采样率（44.1k/48k/96k/192k/384k）与位深（16/24/32）。
3. 信号源选「1kHz 正弦波」或「WAV 文件」（WAV 模式有进度条，可拖动跳转）。
4. 点「开始播放（测试）」。

调试：`adb logcat -s hifitest.usb hifitest.usbjni`

## 核心 API：`UsbAudio`（可移植模块）

```cpp
namespace hifitest {

class UsbAudio {
public:
    using PcmFiller = std::function<void(uint8_t* buf, int nbytes)>;

    // 打开设备：包装 fd，找 UAC2 alt setting（优先 preferred_bit_res），
    // 设时钟采样率。不开始播放。
    bool open(int fd, int sample_rate_hz, int preferred_bit_res = 24);
    void close();

    // 开始等时传输；filler 在 libusb 事件线程上被调用，负责填 PCM。
    bool start(PcmFiller filler);
    void stop();

    // 诊断（open() 后有效）
    int alt_setting()      const;  // 选中的 alternate setting
    int max_packet_bytes() const;
    int clock_source_id()  const;
    int subslot_size()     const;  // 每样本字节数（2/3/4）
    int bit_resolution()   const;  // 16/24/32
    int channels()         const;
    int feedback_endpoint() const; // 异步 feedback 端点，0=同步 DAC
    bool feedback_active() const;  // 已收到有效 feedback 并进入闭环调速
};
}
```

**填充器约定**：`filler(buf, nbytes)` 需要向 `buf` 写入 `nbytes` 字节的**交织**PCM，
格式为 UAC2 §2.3.1.2 的**左对齐（MSB 对齐）**，字节数 = `subslot_size × channels × 帧数`。
示例见 `usb_jni_bridge.cpp` 的 `pack_sample()`（16/24/32-bit、24-in-32 左对齐）。

## 移植到你的播放器

1. **拷贝文件**：
   - `usb/usb_audio.{h,cpp}`
   - `include/libusb.h` + `libs/arm64-v8a/libusb-1.0.a`（或自备 libusb 1.0.27+）
2. **CMake 链接**：
   ```cmake
   add_library(libusb STATIC IMPORTED)
   set_target_properties(libusb PROPERTIES
       IMPORTED_LOCATION ${CMAKE_CURRENT_SOURCE_DIR}/libs/${ANDROID_ABI}/libusb-1.0.a)
   add_library(your_native SHARED usb/usb_audio.cpp ...)
   target_include_directories(your_native PRIVATE
       ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)
   find_library(log-lib log)
   target_link_libraries(your_native libusb android ${log-lib})
   ```
3. **取 fd**（Java/Kotlin）：`UsbManager` 申请权限 → `UsbDeviceConnection.open` →
   `connection.fileDescriptor`，把 int fd 经 JNI 传给 `UsbAudio::open`。
   **注意**：native 持有 fd 期间不要关闭 `UsbDeviceConnection`。
4. **喂 PCM**：用你自己的解码/重采样逻辑实现 `PcmFiller`；生产级建议把源数据先
   重采样到 DAC 采样率再填（参考 `wav_loader` + 线性重采样的示例）。
5. **采样率**：`UsbAudio` 内部会 `SET_CUR SAM_FREQ` 设置 DAC 时钟；对同步 DAC，实际
   采样率由变长包的**平均速率**决定，务必让 `sample_rate_hz` 与你的 PCM 速率一致。

## 集成注意事项（真机定位，重要）

> 在某 EMUI/华为 手机（Kirin 大核小核）上长时间实测结论：**`UsbAudio` 核心的数字传输是
> 干净的**，但「随机杂音 / 无声 / 停止卡住」这类问题，根因往往在**系统侧**而非 USB 音频代码。
> 集成到真实播放器时，必须处理以下事项。

### 1. 前台服务（防后台被杀）★ 必做

EMUI 的 `iAware SystemManager` 会在应用退到后台（`oom_adj=700`）后几毫秒~几秒内 **Force-stop**
应用，直接打断连续播放。对策：播放期间运行**前台服务**并持有常驻通知，把进程优先级抬离「后台缓存」。

```kotlin
// PlaybackService.kt —— 最小前台服务示例
class PlaybackService : Service() {
    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        val nm = getSystemService(NOTIFICATION_SERVICE) as NotificationManager
        nm.createNotificationChannel(
            NotificationChannel("playback", "播放", NotificationManager.IMPORTANCE_LOW))
        val n = Notification.Builder(this, "playback")
            .setContentTitle("HiFi 播放中")
            .setSmallIcon(R.drawable.ic_launcher_foreground)
            .build()
        startForeground(1, n)
        return START_NOT_STICKY
    }
    override fun onBind(intent: Intent?) = null
}
```

```xml
<!-- AndroidManifest.xml -->
<uses-permission android:name="android.permission.FOREGROUND_SERVICE" />
<uses-permission android:name="android.permission.FOREGROUND_SERVICE_MEDIA_PLAYBACK" />
<uses-permission android:name="android.permission.POST_NOTIFICATIONS" />
<service android:name=".PlaybackService"
         android:foregroundServiceType="mediaPlayback"
         android:exported="false" />
```

播放开始：`startForegroundService(Intent(this, PlaybackService::class.java))`；
播放结束：`stopService(...)`。

### 2. 采样率封顶（避开 384kHz 临界 + 发热）

CX31993 的 384kHz/32bit 是「每微帧正好占满 `wMaxPacketSize=384`」的最高负载，实测最容易
叠加热降频出问题。对这类同步小尾巴建议**封顶到 192kHz**：

```kotlin
val rates = intArrayOf(44100, 48000, 96000, 192000)  // 去掉 384000
```

### 3. 传输缓冲深度（`kNumXfers`）

`usb_audio.h` 的 `kNumXfers` 决定在途等时传输块数（×8 微帧 = 毫秒）。实测 **16ms 是最稳的
默认值**；调大到 32/100ms 虽然能吸收更长的调度停顿，但会在这类设备的 USB 栈上导致
「>48kHz 无声 + stop() 卡住」，勿盲目加大。

### 4. USB 拔插自动重连

收到 `UsbManager.ACTION_USB_DEVICE_ATTACHED` 后，若之前在播放则重新枚举并开流，避免
「重插才恢复」。

### 5. 电源与调度辅助（辅助，非充分）

- **WakeLock**：`PARTIAL_WAKE_LOCK`，防 CPU 深度休眠。
- **CPU 大核绑定**：把 libusb 事件线程绑到大核（示例见 `usb_audio.cpp` 的 `pin_to_big_cores()`，
  用 `sched_setaffinity`，Android 无 `pthread_setaffinity_np`）。
- **PerformanceHintManager**（Android 12+）：对音频线程建 hint session。

### 6. 华为设备白名单（用户侧设置）

EMUI 上最有效的一步：**设置 → 电池 → 应用启动管理 → 本应用 → 手动管理，允许后台活动/自启动**；
并加入「电池优化 → 不允许优化」。否则即便有前台服务也可能被回收。

### 7. 散热

高采样率时避免**同时充电 + 开 5G**（`warm_charger` + `warm_shell_5G` 热源叠加），否则会抬高
`warm_system_h` 等级 → CPU 降频 → 高负载流欠载。

## 已知限制

- **采样率重协商（已修复）**：曾误判为「同步 DAC SOF 时钟抖动」的随机杂音，实为
  CX31993 对采样率设置时序敏感 —— 原实现先 `SET_CUR SAM_FREQ` 再切 alt-setting，
  芯片偶尔锁到旧速率。现改为「先激活 alt-setting、再 SET_CUR 并用 GET_CUR 回读校验
  重试」（注意：CX31993 的 `GET_CUR` 返回 `LIBUSB_ERROR_PIPE`，即不支持回读，校验会
  自动退化为「信任 SET_CUR」）。
- **同步 DAC 仍开环**：CX31993 播放接口无 feedback 端点（同步模式），实际速率由变长
  包的平均速率决定；软件无法读 feedback 做闭环。换「异步 DAC」（描述符含 feedback 端点，
  如 XMOS）则本实现的 feedback 闭环调速会自动生效。
- **仅 arm64-v8a**：预编译 libusb 只有该 ABI。
- WAV 播放是**循环**；与 DAC 速率不一致时用线性插值重采样（非 bit-perfect，速率
  一致时才是 bit-perfect 直通）。

## 致谢

UAC2 宿主核心（`usb/usb_audio.cpp`）改编自
[couchfi-player](https://github.com/edevinney/couchfi-player)（其 libusb UAC2 实现已在
XMOS 等 DAC 上验证）；预编译 libusb 亦取自该项目。

## 许可证

本项目采用 [Apache License 2.0](LICENSE)，版权归属 HiFitest Authors。

- 完整许可证文本见 [`LICENSE`](LICENSE)。
- AI 参与声明与第三方致谢见 [`NOTICE`](NOTICE)。
