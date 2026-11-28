# Tab5 小智固件 · 音频链路增强补丁（板载喇叭调音 + USB 外接音响）

目标：M5Stack Tab5（ESP32-P4）跑小智固件时，**放音**更厚更响、或者干脆把音频整条
数字地丢给一只真正的音箱（B&O Beosound A1 等 UAC 1.0 设备），**收音**更干净。

补丁含两个互相独立的特性，可以只用其中一个：

| 特性 | 解决什么 | 触发条件 | 文件 |
|---|---|---|---|
| A. 输出 DSP 链 | 板载那颗 1W@8Ω 小喇叭"又薄又干"，不像音响 | 用板载喇叭放音时自动启用 | `tab5_audio_dsp.h/.cc` |
| B. USB 音响输出 | 把 TTS 音频全数字送到外接 UAC 音响，绕过 1W 喇叭 | 插上 USB-C 音响即自动接管 | `tab5_usb_audio.h/.cc` |
| C. 麦克风侧建议 | 上行降噪/AGC/Opus 编码质量 | 手动改 3 处（见 §7） | 无（diff 形式） |

> 先说为什么 A 有用：Tab5 的"不像音响"**不是音量不够，而是设备端输出链上一路没有 DSP**。
> 从 Opus 解码到 ES8388 的 I2S 数据流是 `memcpy` 级别的直通：没有 EQ、没有动态压缩、
> 没有限幅、没有响度补偿。要么靠拧大音量（会破音），要么自己插一段处理链。
>
> 再说为什么 B 更彻底：**能外接就外接**。板载喇叭的物理下限（单只 1W、腔体只有
> 133×46mm）决定了再怎么 EQ 也做不出 55Hz 的下潜和 92dB 的声压；而 A1 是
> 1×0.6" 高音 + 1×3¼" 低音、30W+30W、54–20kHz、92dB SPL@1m。
> 换硬件带来的差距，远大于任何 DSP。

---

## 1. 特性 A：板载喇叭的输出 DSP 链

在 `Tab5AudioCodec::Write()`（PCM 送进 ES8388 之前的最后一道口子）插入三段处理：

```
Opus 解码 → 重采样到 24kHz → [ DRC → EQ → 软限幅 ] → ES8388 → 喇叭
                                 ↑ 新增（仅板载喇叭路径）
```

**为什么是「先压后塑形」而不是常见的「EQ 在前」**：`esp_ae_eq` 内部按 int16 处理，
如果先加 +3.8dB 的 EQ 提升，接近满幅的语音当场就顶到 0dBFS 被截断，后面再压缩也救不回来。
让 DRC 先把电平压到 −16dBFS 留出空间，EQ 的提升就落在这段空间里，全程没有中间级削波。

| 环节 | 作用 | 默认参数 | 实测频响 |
|---|---|---|---|
| DRC | 先压电平腾空间，再把小信号抬 6dB | 四点曲线、attack 8ms / release 200ms / hold 5ms、makeup **+6dB** | 见 §1.2 电平表 |
| 高通 80Hz | 切掉小喇叭推不动的次低频，省功率、去糊 | fc=80Hz, Q=0.70 | 50Hz **−4.3dB**，80Hz +1.4dB |
| 低架 240Hz | 补"厚度/箱体感"，这是"音响感"的主要来源 | **+4.5dB**, Q=0.80 | 100Hz +2.9dB，**150Hz +3.7dB** |
| 峰值 800Hz | 压掉小腔体的闷盒共振 | **−1.5dB**, Q=1.00 | 800Hz −1.4dB |
| 峰值 2900Hz | 抬清晰度/齿音存在感，人声更靠前 | **+2.5dB**, Q=1.20 | 2900Hz +2.4dB |
| 高架 7200Hz | 补"空气感"，让声音不发闷（24k 采样 Nyquist=12k） | **+2.0dB**, Q=0.70 | 10kHz +2.0dB |
| 软限幅 | 兜底，超过 −1.72dBFS 的部分用 tanh 平滑压回，杜绝 int16 回绕爆音 | knee=0.82 | — |

### 1.1 整链频响（`verify_response.py` 离线算，24kHz）

| Hz | 50 | 80 | 100 | 150 | 200 | 300 | 800 | 2000 | 2900 | 4000 | 10000 |
|---|---|---|---|---|---|---|---|---|---|---|---|
| dB | −4.3 | +1.4 | +2.9 | **+3.7** | +3.0 | +0.9 | −1.4 | +1.0 | **+2.4** | +1.4 | +2.0 |

关键指标：120~260Hz 平均 **+3.0dB**（这是"厚"），300~3000Hz 语音主体 **+0.5dB**（不糊），
最大提升 **+3.8dB @142Hz**（小喇叭能推动的频段，而非往下硬挖 60Hz）。

### 1.2 电平映射与预算

| 输入 dBFS | −60 | −40 | −30 | −20 | −10 | −6 | −3 | 0 |
|---|---|---|---|---|---|---|---|---|
| 输出 dBFS | −54.0 | −34.0 | −24.0 | −14.0 | −12.0 | −11.2 | −10.6 | **−10.0** |

净效果：小信号约 **+6dB**（明显更响），满幅落在 **−10dBFS**，叠加 EQ 峰值最坏
**−6.24dBFS**，离软限幅拐点（−1.72dBFS）还有 **4.52dB** 余量——"加响不破音"，
而不是靠削波硬顶出来的响。

### 1.3 硬件级确定性设置

`ConfigureEs8388AnalogStage()` 把 ES8388 的 L1/R1 模拟输出音量固定为 0dB（`0x1E`）
并解除 DAC 静音位。这两个值驱动 `es8388_open()` 本来也会写，但 Tab5 上没有任何代码
去复核它，跑久了被别处改写就会莫名变小声。
**故意不动 L2/R2**（`0x30`/`0x31`）：驱动把它们留在 −30dB，若喇叭实际挂在 SPK 那一路，
抬到 0dB 等于瞬间 +30dB，风险不值得。

---

## 2. 特性 B：USB 外接音响（UAC 1.0）

### 2.1 为什么是 USB 而不是蓝牙

Tab5 的无线是 ESP32-C6-MINI-1U，**只有 BLE 5.3，没有 Classic BR/EDR**。
A2DP 跑在 Classic 上，所以 C6 当不了 A2DP source；LE Audio 也不支持（只有 ESP32-H4 有）。
A2DP 在 Tab5 上**在控制器层就是不可行的**，不是缺代码。

而 B&O Beosound A1 二代的 USB-C 口是**真正的 UAC 1.0 声卡**（Windows 上免驱枚举，
端点格式实测 48000Hz / 16bit / 2ch，采集端 48000Hz/16bit/1ch），
恰好落在 `espressif/usb_host_uac`（仅支持 UAC 1.0）的能力范围内。
于是 Tab5 作 USB Host 直接喂 PCM：**全数字、无二次编码、连麦克风都能上行**。

### 2.2 链路

```
Opus 解码(24kHz mono) → Write() ─┬─ USB 在？ → 上采 48k → 复制 L/R → UAC → 音响
                                 └─ 否则    → DSP 链 → ES8388 → 板载喇叭
```

- **USB 链路整链旁路 DSP**。EQ/DRC 那套是给 1W 小喇叭补低频的（240Hz +4.5dB 之类），
  A1 自带 60W 单元与 B&O App 里的 EQ，再叠一层只会糊。
- **采样率不变**：`output_sample_rate()` 仍是 24000，双工 I2S 仍停在 24k，
  ES7210 与 AEC 完全不受影响；24k→48k 在 `Tab5UsbAudio::Write()` 内部做。
  这是有意绕开 `tab5_audio_codec.cc:95` 的 `assert(input_sample_rate_ == output_sample_rate_)`
  ——不动双工时钟是最小改动面。
- **板载喇叭会自动静音**：音响就绪时把 PI4IOE1 的 P1（SPK_EN）拉低。
  驱动里 `pa_pin = -1` 管不到功放，只能由板级注入。拔掉音响自动拉高回落。

### 2.3 线程模型

与 esp-usb 官方 `usb_audio_player` 例程一致：

| 任务 | 栈 | 优先级 | 职责 |
|---|---|---|---|
| `tab5_usb_host` | 4096 | 5 | `usb_host_install()` + 循环 `usb_host_lib_handle_events()`，永不退出（支持反复拔插） |
| `tab5_usb_ctl` | 5120 | 4 | 等 host 就绪 → `uac_host_install()` → 消费事件队列，在**任务上下文**里做 open/start/close |
| UAC 内部任务 | 4096 | 5 | 由 `uac_host_install({.create_background_task=true})` 创建 |

驱动回调**只投队列、绝不做 open/start**——在 UAC 自己的事件任务里做控制传输会死锁。

### 2.4 参数

| 常量 | 值 | 为什么是这个值 |
|---|---|---|
| `kRingBufferBytes` | 16384 | 48k/16bit/2ch = 192000 B/s，约 85ms。**必须装得下一整块的提交量** |
| `kRingBufferThreshold` | 4096 | 降到这个水位驱动会发 `TX_DONE`，本方案不使用该事件 |
| `kMaxChunkBytes` | 4096 | 单次 `xRingbufferSend` 上限 = 1024 帧 = 21ms，是 4 的倍数不切断立体声帧 |
| 写入超时 | 200ms | 设备拔掉后环不再被消费，靠它把控制权交还音频任务 |
| 首选采样率 | 48000, 44100, 32000, 24000, 16000 | 探测顺序，优先 48k（A1 实测就是这个）；先找 16bit 的 alt，找不到退化为任意 PCM alt |

重采样用 `esp_ae_rate_cvt`，`complexity = 3`（最高质量），`perf_type = SPEED`。

**环缓冲与分块的坑（初版踩过，会表现为"插上音响完全没声音"）**：
`xRingbufferSend()` 在 `RINGBUF_TYPE_BYTEBUF` 下要求一块**连续**空间，
一次提交长度超过整个环容量时**永远失败**——不是"满了等一会儿"，而是"装不下，等多久都没用"。
小智一帧是 60ms：24kHz 单声道 1440 样本 → 上采到 48k 双声道后是
2880 帧 × 2ch × 2B = **11520 字节**。初版环只有 8192，于是 `uac_host_device_write()`
每次都返回 `ESP_FAIL`，一帧都发不出去。现在的双保险是：环给到 16384，
同时 `Write()` 把数据切成 4096 字节的块循环提交。

### 2.5 硬件连接注意

- 必须用**数据线**（充电线没有数据脚，不会枚举出设备——实测踩过）。
- Tab5 的 USB-A 是 Host 口，A1 是 USB-C，需要 **A-to-C 数据线**（或 C-to-C 配转接头）。
  板级构造函数已调 `SetUsb5vEn(true)`（E2.P3）给 Host 供电。
- **未验证**：A1 同一 USB-C 能否边放音边充电（理论上 UAC 与充电可并存，但需要实测）。

---

## 3. 文件清单

| 文件 | 说明 | 目标位置 |
|---|---|---|
| `tab5_audio_dsp.h` | 新增。DSP 链类声明 | `main/boards/m5stack/tab5/` |
| `tab5_audio_dsp.cc` | 新增。EQ/DRC/软限幅实现 | 同上 |
| `tab5_usb_audio.h` | 新增。UAC 输出通道类声明 | 同上 |
| `tab5_usb_audio.cc` | 新增。USB Host + UAC 驱动封装 | 同上 |
| `tab5_audio_codec.h` | **覆盖**。加 `dsp_` / `usb_` 成员与 `SetSpeakerEnableCallback` | 同上 |
| `tab5_audio_codec.cc` | **覆盖**。`Write()` 分流、DSP 接线、USB 启动 | 同上 |
| `m5stack_tab5.cc` | **需手工改**。加 `SetSpeakerEn()` 并注入回调（见 §4） | 同上 |
| `idf_component.yml` | **需手工改**。加 `espressif/usb_host_uac` 依赖（见 §4） | `main/` |
| `CMakeLists.txt` | **需手工改**。把 `espressif__usb_host_uac` 加进 PRIV_REQUIRES（见 §4） | `main/` |
| `verify_response.py` | 离线验算频响/电平 | 任意位置 |
| `check_consistency.py` | 从真实源码解析参数并断言合法性与电平预算 | 同上 |
| `check_usb_wiring.py` | 断言 USB 通路的接线（位深宏、alt 索引、回落、SPK_EN、构建配置） | 同上 |
| `sweep.py` | 扫单旋钮的余量边界 | 同上 |

`main/CMakeLists.txt` 用 `file(GLOB ... boards/m5stack/tab5/*.cc)` 收集板级源文件，
新增的 4 个 `.cc` 会被自动纳入，**不需要**把它们写进 CMakeLists 的 SOURCES。

---

## 4. 安装（3 处手工改）

### 4.1 拷贝 6 个板级文件

```powershell
copy tab5_audio_dsp.h tab5_audio_dsp.cc tab5_usb_audio.h tab5_usb_audio.cc `
     tab5_audio_codec.h tab5_audio_codec.cc `
     <xiaozhi-esp32>\main\boards\m5stack\tab5\
```

### 4.2 `main/idf_component.yml`：新增依赖

```diff
   espressif/iot_usbh_rndis:
     version: ^0.3.1
     rules:
     - if: target in [esp32s3, esp32p4]
+
+  espressif/usb_host_uac:
+    version: ^1.5.0
+    rules:
+    - if: target in [esp32p4]
```

`usb_host_uac` 自己会拉入 `cmake_utilities 0.5.*`，并在 `idf_version >= 6.0` 时
以 public 依赖拉入 `usb` 组件 —— 所以不需要另外声明 `espressif/usb`。

### 4.3 `main/CMakeLists.txt`：加 PRIV_REQUIRES

在 `set(MAIN_PRIV_REQUIRES_EXTRA "")` 之后的任意 `list(APPEND ...)` 区域追加：

```diff
+if(BOARD_DIR STREQUAL "m5stack/tab5")
+    list(APPEND MAIN_PRIV_REQUIRES_EXTRA
+        espressif__usb_host_uac
+    )
+endif()
```

（`BOARD_DIR` 在 `main/CMakeLists.txt:278` 已被设为 `m5stack/tab5`，此处直接可用。）

### 4.4 `main/boards/m5stack/tab5/m5stack_tab5.cc`：注入 SPK_EN 回调

两处改动。

**（a）`GetAudioCodec()` 里注入回调**（`m5stack_tab5.cc:577`）：

```diff
         static Tab5AudioCodec audio_codec(i2c_bus_, 
                                         ...
                                         AUDIO_INPUT_REFERENCE);
+        // 板载功放 SPK_EN = PI4IOE1 P1，ES8388 驱动的 pa_pin 是 -1 管不到，
+        // 只能由板级注入。USB 音响接管输出时拉低，避免两个声源同时响。
+        audio_codec.SetSpeakerEnableCallback([this](bool en) {
+            SetSpeakerEn(en);
+        });
         return &audio_codec;
```

**（b）在 `SetExt5vEn()` 后面加 `SetSpeakerEn()`**（`m5stack_tab5.cc:639` 附近）：

```diff
     void SetExt5vEn(bool en) {
         ...
     }
+
+    // P1 = SPK_EN，驱动 NS4150B 功放。耳机插孔由 E1.P7(HP_DET) 指示，
+    // 硬件本身不做自动静音，所以外接 USB 音响时必须软件关掉这一路。
+    void SetSpeakerEn(bool en) {
+        if (pi4ioe1_) {
+            uint8_t value = pi4ioe1_->ReadOutSet();
+            if (en) {
+                setbit(value, 1);  // P1 = SPK_EN
+            } else {
+                clrbit(value, 1);
+            }
+            pi4ioe1_->WriteOutSet(value);
+            ESP_LOGI(TAG, "Onboard speaker amp %s", en ? "enabled" : "disabled");
+        }
+    }
 };
```

---

## 5. 编译

本机没有 ESP-IDF，必须在装好 IDF 的环境里编。**ESP-IDF 需 ≥ v6.0.1，推荐 `release/v6.1`**：

```bash
cd <xiaozhi-esp32>
python ./scripts/build.py m5stack-tab5       # Tab5 Rev < 3
python ./scripts/build.py m5stack-tab5-p4x   # Tab5 Rev >= 3
```

编错了会进不去系统，报：
`bootloader/bootloader.bin requires chip revision in range [v3.0 - v3.99] (this chip is revision v1.x)`
—— 换另一个 variant 重刷即可。

烧录：长按复位键约 2 秒至绿灯快闪，进入下载模式，然后 `idf.py -p <COMx> flash`。

### 5.1 依赖版本红线（别踩）

- **`esp_audio_effects` 必须留在 `~1.3.0`**。`v1.4.2` 起要求 ESP32-P4 芯片版本 ≥ 3.0，
  而 Tab5 有大量 Rev<3 的机器（固件为此专门分了 `m5stack-tab5` / `m5stack-tab5-p4x`），
  升上去直接构建失败。仓库里已有注释说明这一点。
- **`usb_host_uac` 用 `^1.5.0`**。`1.5.0` 给 `uac_host_dev_alt_param_t` 加了一个
  `uint8_t subframe_size` 字段（插在 `channels` 与 `bit_resolution` 之间），
  并用它算 USB 包长；`1.3.x` 在高采样率下 TX 包长会漂。本补丁的代码按 1.5.0 的结构写。

---

## 6. 调音：想更"猛"或更"稳"

所有旋钮都在 `tab5_audio_dsp.cc` 的 `Open()` 和 `tab5_audio_dsp.h` 的成员默认值里。
**注意这些只影响板载喇叭路径**，USB 音响路径是直通的。

### 6.1 低频还不够（最常见）

```cpp
float low_shelf_db_ = 4.5f;   // → 7.0f 明显更厚；8.0f 起余量只剩 1.2dB
```

`uv run --with numpy python sweep.py` 扫出来的边界：

| low shelf | EQ 峰值 | 最坏电平 | 余量 | 判定 |
|---|---|---|---|---|
| 4.5dB（默认） | +3.8dB @142Hz | −6.2dBFS | 4.5dB | ok |
| 6.0dB | +5.2dB @137Hz | −4.8dBFS | 3.1dB | ok |
| 7.0dB | +6.1dB @134Hz | −3.9dBFS | 2.2dB | ok |
| 8.0dB | +7.1dB @131Hz | −2.9dBFS | 1.2dB | 偏紧 |
| 10.0dB | +9.0dB @126Hz | −1.1dBFS | −0.7dB | **会削波** |

**不要**降高通的 `fc`（现在 80Hz）。单只小口径喇叭 60~80Hz 推不动，
降下去只会多耗功率、让中频更糊。要"沉"是抬 150~250Hz 的厚度，不是往下挖。

### 6.2 人声不够清楚

```cpp
float presence_db_ = 2.5f;    // 2.9kHz → 4.0f 明显更清楚；8.0f 起余量只剩 0.4dB
```

代价是齿音更刺。`q` 从 1.2 调到 1.6 可收窄影响范围，免得把 2kHz 也抬起来变"电话音"。

### 6.3 吵、听久了累

优先降 `makeup_db_`（6.0 → 3.0~4.0），再把 `presence_db_` / `air_db_` 各降到 1.0。

### 6.4 破音/爆音

按序排查：① 降 `makeup_db_`（整体电平，影响最大）→ ② 降 `low_shelf_db_`（低频最吃功率）
→ ③ 才动 `kSoftClipKnee`（0.82 → 0.75 会更早介入，声音变"软"）。

改完务必跑 `check_consistency.py`，它会重算 EQ 峰值 + DRC 天花板并确认仍在拐点以下。

### 6.5 用 USB 音响时觉得不够响

USB 路径不经过 DSP，音量只有两个来源：UAC Feature Unit 音量（跟小智音量键联动）
和 A1 自己的音量。若小智拉到 100 还不够，用 B&O App 把 A1 调高，
**不要**去改 `usb_.SetVolume` 的映射——有些设备不实现 Feature Unit，会静默失败。

### 6.6 插上 USB 音响没反应

按这个顺序查（前两条能解决 90% 的情况）：

1. **线**。必须是**数据线**。大量 USB-C 线是充电线，没有 D+/D- 数据脚，
   插上根本不会枚举——在电脑上试也是一样不认。你实测能弹出"Beosound A1"就说明这根线没问题。
2. **接口**。Tab5 的 **Type-A 是 Host**，A1 是 Type-C，所以要用 **A-to-C 数据线**
   或一个 A 口 Hub。Type-C 口在 Tab5 上是烧录/充电，不跑 USB Host。
3. **看日志**。接串口 `idf.py monitor`，正常应依次出现：
   `USB Host library installed` → `UAC host driver installed` →
   `UAC speaker found: iface=? alts=?` → `Selected alt ?: 48000 Hz / 16 bit / 2 ch` →
   `USB speaker ready: 48000 Hz / 2 ch / 16 bit`。
   - 完全没有 `USB Host library installed`：USB Host 任务没起来，查内存。
   - 有 host 但无 `UAC speaker found`：设备没枚举到，回到第 1、2 条。
   - 有 `UAC speaker found` 但 `No suitable PCM alt setting found`：设备的 alt 不是
     PCM 16bit，把 `SelectFormat()` 的 `pass == 0` 那层过滤放开即可。
   - `uac_host_device_start failed: ESP_ERR_INVALID_SIZE`：包长超过端点上限，
     基本只发生在高采样率 + 多声道，A1 上不会。
4. **USB 供电**。Tab5 的 Type-A 供电由 PI4IOE2 的 P3(`USB5V_EN`) 控制，
   板级构造函数已经 `SetUsb5vEn(true)`。若你改过电源相关代码，确认这一位还是高的。
5. **两个声源同时响**：说明 `SetSpeakerEn(false)` 没跑到，查是否有
   `Onboard speaker amp disabled` 日志。没有就是板级回调没注入（见 §4.4）。

---

## 7. 麦克风侧（"接入"部分）

输出变好之后，常有人反过来觉得"我说话它反应慢/听不清"。设备端上行链路上有两个
被硬关掉的处理，建议打开。

### 7.1 开降噪与 AGC

文件：`main/audio/engines/afe_audio_engine.cc`

```diff
@@ line 136 @@
-    afe_config->ns_init = false;
+    afe_config->ns_init = true;      // 开降噪：风扇/空调/回声残留会明显变干净
```

```diff
@@ line 184 @@
-    afe_config->agc_init = false;
+    afe_config->agc_init = true;     // 开自动增益：离得远也不用喊
```

**关于 AEC**：`afe_audio_engine.cc:207-209` 有一段

```cpp
if (codec_->input_reference()) {
    afe_iface_->disable_aec(afe_data_);
}
```

这不是 bug，是设计：设备端 AEC 只在"边播放边录音"的全双工场景才需要，
小智默认"说完再答"的半双工，开 AEC 反而会吃掉一部分语音。**不建议动。**
真需要边播边听（打断唤醒），改 `main/application.cc:30` 的 `CONFIG_USE_DEVICE_AEC`，
并在 `main/Kconfig.projbuild` 的 `USE_DEVICE_AEC` depends 白名单里加
`BOARD_TYPE_M5STACK_CORE_TAB5`（当前白名单没有 Tab5，这个选项在 Tab5 上根本不可选）。

### 7.2 上行编码质量

文件：`main/audio/audio_service.h:67-80`

```diff
-        .complexity = 0,
+        .complexity = 3,        // 0 会触发库内 "Complexity must be in[1,3]" 告警，实际无效
-        .enable_fec = false,
+        .enable_fec = true,     // 开前向纠错，弱网下丢包不"咔咔"
```

`complexity = 0` 是实打实的 bug：`esp_opus_enc` 里有
`E (%lu) %s: Complexity must be in[1, 3], complexity(%hhu)`，0 越界，实际按库默认跑。
改成 3 多耗一点 CPU，P4 双核完全吃得下。

**上行采样率提不上去**：`websocket_protocol.cc:217-222` 和 `mqtt_protocol.cc:468-473`
都硬编码上报 `sample_rate: 16000`，服务端也只按这个解码。要改需协议协商 + 服务端支持，
不在本补丁范围内。

### 7.3 能不能用音响的麦克风

**可以，但本补丁没用**。A1 经 USB 会同时枚举出一个采集端点（实测 48kHz/16bit/1ch），
理论上能把上行切过去。没做的原因：板载双麦 + ES7210 AEC 与输出同处一个 I2S 时钟域，
回声参考天然对齐，稳定性远好于外接；且 A1 一拔就没了。若要做，在
`Tab5UsbAudio` 里加一路 `uac_host_device_read` 并把 `EnableInput` 重定向即可。

---

## 8. 还可以做（本补丁没做，按性价比排序）

1. **改音量曲线**：`esp_codec_dev_set_vol_curve()` 可自定义 0~100 → dB 映射。
   默认曲线是 1→−49.5dB、100→0dB，前段极陡，拖到 30 就已经很响，
   Tab5 README 里那条遗留问题"音量调节不对"很可能就是它。建议分段：
   0→−60dB（静音）、50→−14dB、100→0dB。
2. **加深播放队列**：`audio_service.h` 的 `MAX_PLAYBACK_TASKS_IN_QUEUE` 现在是 2
   （=120ms）。加到 4 可吸收更多网络抖动，代价是首字延迟 +120ms。
3. **提示音单独走低增益**：`PlaySound()` 与 TTS 共用同一条链，提示音经 +6dB 会偏吵。
4. **四麦选区**：ES7210 四路全开但只取 `MASK(0)` 一路，另三路白费。
   做 beamforming 要换 AFE 模式并喂四通道，改动量大。
5. **耳机孔 HP_DET**：E1.P7 是耳机检测，固件从未读过（`PI4IO_REG_IN_STA` 定义了却没人用），
   所以插耳机板载喇叭不会静音。补一段"读 P7 → 切 P1"即可，逻辑与 `SetSpeakerEn` 相同。

---

## 9. 已知限制

- **没有编译验证过**：本机无 ESP-IDF、无任何 C++ 编译器，代码是人工审查 + 离线数值验算
  的产物。首次编译若报错，最可能的三处是：`uac_host_uac` 的版本 API 差异、
  `usb_host_config_t` 的指定初始化器次序、`esp_ae_rate_cvt` 的枚举名。
- 跑 `uv run python check_usb_wiring.py <仓库根>` 可以把上面这类接线错误自动扫一遍
  （32 条断言，含位深宏名、alt 索引、回落顺序、SPK_EN 注入、三处构建配置）。
  `check_consistency.py` 管板载 DSP 的参数合法性与电平预算。
- 处理链跑在 `AudioOutputTask` 里（优先级较高），24kHz 单声道 5 段 EQ + DRC 的开销
  在 P4 上估计几百微秒/60ms 帧，占比很低，但**没有实测**。首刷后看
  `idf.py monitor` 有无 `Tab5AudioDsp` 告警或任务看门狗。
- `dsp_.Open()` 失败自动退化为直通（声音照旧，只是没增强），不会没声音。
- USB 写失败会自动回落板载喇叭并打 `ESP_LOGW`，不会静音。
- 开机就没声音时，先查 PI4IOE1 P1（SPK_EN）：驱动 `pa_pin = -1`，
  功放使能原本是 `m5stack_tab5.cc:70` 的 `WriteReg(PI4IO_REG_OUT_SET, 0b01110110)` 写死的。
  本补丁的 `SetSpeakerEn(false)` 会把它拉低——若音响拔出后没恢复，是回调没跑到。
- 仓库不是 git 仓库，无法 diff/回滚，改动前自行备份。
