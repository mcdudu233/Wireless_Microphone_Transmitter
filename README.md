# 无线领夹式麦克风-发射器 (Wireless Microphone Transmitter)

当前固件版本为 V2.3。V2.0、V2.1、V2.2 配置会在首次启动时自动迁移，保留已有电池校准；V2.2 的开发者参数也会保留。请同时更新接收器和发射器，并保留 NVS 分区（不要整片擦除），以保留用户配置和配对信息。

自动增益和峰值减少先扫描当前采集帧，再应用该帧的增益；即使前面的安静声音已把增益抬高，突发强音也受峰值上限约束。峰值减少对负数增益向下取整，只降低不回升；安全峰值优先于正常 AGC 增益下限。手动增益仍按设置值放大，过高时会削顶，需要降低输入增益。

无线电平值来自声道/位深转换后的完整 PCM 峰值，使用 -60～0 dBFS 刻度，-20 dBFS 对应满幅约 10%。它反映数字信号，不能判断麦克风模拟前端或接收器模拟输出是否失真。主机回归覆盖当前帧突发峰值保护和所有 18 种 PCM 格式；真实 ADC、编解码声音质量以及接收器 3.5 mm 输出仍需实机验证。

**本文件夹是开源无线领夹式麦克风的发射器的代码，喜欢可以给个 Star 哦~**

**完整开源项目见[根目录](https://github.com/mcdudu233/Wireless_Microphone.git)，硬件开源见[立创平台](https://oshwhub.com/dudu233/wireless-microphone)。**

发射器主要用于采集和传输音频，因此代码主要实现了用 I2S 采集 PCM1822 的音频数据，并用 ESP32-S3 自带的 WIFI 或 BLE 传输无损的音频数据。音频数据采用了缓冲区进行储存，并用代码完成录制频率、比特数和通道数等等参数的调整。受制于硬件限制，发射器最高传输 192kHZ(32bit) 的无损麦克风音频数据。

---

## 操作说明

### 基本操作

刚下载好程序后，处于开机状态，长按按钮直至红色闪灯，即可关机。如果按钮按到一半终端，则关机取消。

接着长按按钮直至绿色闪灯，完成开机，看到绿灯后松开按钮。开机前提前松开会取消开机。开机时继续按住不会触发关机，必须先稳定松开，再重新长按 2 秒才能关机。

开机后默认进入 BLE 配对，蓝灯缓慢呼吸。USB 供电自动启动（包括无电池时）直接显示蓝色待连接灯效，不播放绿色开机提示；绿色只用于按键开机确认。接收器开始建立链路或切换协议时，指示灯以当前模式颜色柔和常亮；最终链路稳定后才双闪确认，之后熄灭，每 4 秒轻闪一次。连接意外断开时，先用当前模式颜色慢速双闪，再显示等待或重连灯效。快速切换会合并中途的提示，不会反复播放闪灯；灯效由电源任务异步刷新，不延后 RF 建链。

协议切换和断线重连会完整释放 WiFi 默认接口的驱动及事件回调。重新进入 BLE 时清除旧链路的接收队列和通道状态，每次协议栈启动只注册一次 L2CAP 服务；广播在主机同步后启动，临时失败会定时重试。请配合更新后的接收器检查持续推流中的 BLE → 自动 → BLE 往返；WiFi 建链超时会自动回到 BLE 配对，无需重启发射器。实际空中重连、指示灯和任务栈余量仍需实机验证。

协议切换期间保持音频采集和 I2S DMA；进入 BLE 或 WiFi LR 时，已开启的采集会立即调整为固定音频格式。WiFi 静态发送缓冲设为 48 个，发送缓存保持 128 个。WiFi 初始化失败（包括内存不足）仍会立即恢复 BLE 配对，BLE 初始化临时失败时每 5 秒重试。默认诊断日志会记录 WiFi 初始化前的内部内存和 DMA 余量。需要两端同时更新，并实机复测持续推流、最高音频码率及反复切换；当前缓冲和采集配置下，内存不足问题尚未完成实机验证。

音频写入先进入独立暂存区，完整提交后才进入发送历史；WiFi 分包和 BLE 未确认重发使用完整帧快照，历史槽被覆盖也不会混入下一帧的内容。I2S、转换器或编码器启动失败时，状态保持“未启动”，再次收到相同的录音启动指令会重新尝试；正在录音时的格式变更失败也遵循此规则。

BLE 接收缓冲不足时拒绝新的 CoC；已连接通道无法继续接收时会断开 GAP，按原配对流程重连。断开请求临时失败会在 NimBLE 主机队列中重试，旧请求在 GAP 连接/断开及协议栈关闭时清除。此恢复可能带来短暂音频中断。主机回归覆盖缓冲所有权、失败重试和跨线程完整帧传输；真实 PSRAM 拷贝耗时、最高码率持续传输、内存压力下空中重连及声音质量仍需实机验证。

### 指示灯说明

| 当前传输模式 | 指示色 |
| --- | --- |
| BLE | 湛蓝 |
| WiFi | 翠绿 |
| WiFi LR | 琥珀橙 |
| 自动模式 | 紫罗兰 |

| 状态 | 灯效（使用上表中的模式颜色） |
| --- | --- |
| 等待配对 | 2.4 秒周期缓慢呼吸 |
| 建立链路或重连中 | 柔和常亮，不重复闪烁 |
| 最终链路稳定 | 双闪一次；中途模式切换会取消旧提示 |
| 已连接 | 平时熄灭，每 4 秒低亮短闪一次 |
| 意外断线 | 较慢的双闪一次，然后进入等待或重连灯效 |

长按开机为绿色渐亮、绿色双闪；开机确认双闪由灯光任务播放，RF 会同时启动，建链开始时确认灯效会提前结束。开机后的按键须连续松开至少 30 ms 才接受新的关机长按，松开过程的短暂抖动不会误触发红色关机提示。长按关机为红色渐亮、红色双闪。电量低于 20% 时红灯常亮，低于 5% 时红灯呼吸，电量过低时自动关机。长按关机提示优先于低电量提示，低电量提示优先于连接灯效；低电量解除后恢复当前模式与链路状态的灯效。

无电池 USB 上电、开机持续按住、松开后重新长按关机、提前松开取消关机及真实灯效仍需实机验证。

### 固件兼容性与传输限制

两端使用紧凑音频传输协议时，需要同时升级接收器和发射器，建议先更新接收器。新发射器发送的新包不能交给未支持该协议的旧接收器；支持该协议的接收器仍兼容旧发射器音频包。

192 kHz / 32 bit 是采集上限，实际可用的采样率、位深、声道数和编码组合还受当前射频模式的带宽策略限制。音频按 5 ms 帧发送，帧内分片不会额外等待攒包；小于单包预算的编码帧立即发送。

实际 BLE 协商、持续无线吞吐、空中重传、WiFi/BLE 切换与重连，以及高负载下的任务栈余量仍需组装硬件验证。主机回归和固件构建通过不能替代这些检查。

---

## 目录结构

本目录下：

- [components](https://github.com/mcdudu233/Wireless_Microphone/blob/main/Transmitter/components) --> 依赖组件目录
- [config](https://github.com/mcdudu233/Wireless_Microphone/blob/main/Transmitter/config) --> 配置目录
  - [board.json](https://github.com/mcdudu233/Wireless_Microphone/blob/main/Transmitter/config/board.json) --> 板子配置
  - [partition.csv](https://github.com/mcdudu233/Wireless_Microphone/blob/main/Transmitter/config/partition.csv) --> 分区表配置
- [include](https://github.com/mcdudu233/Wireless_Microphone/blob/main/Transmitter/include) --> 头文件目录
- [src](https://github.com/mcdudu233/Wireless_Microphone/blob/main/Transmitter/src) --> 源代码目录
- [test](https://github.com/mcdudu233/Wireless_Microphone/blob/main/Transmitter/test) --> 主机回归测试与运行说明
- [lib](https://github.com/mcdudu233/Wireless_Microphone/blob/main/Transmitter/lib) --> 库文件目录 (无)
- [.gitignore](https://github.com/mcdudu233/Wireless_Microphone/blob/main/Transmitter/.gitignore) --> Git 忽略文件
- [CMakeLists.txt](https://github.com/mcdudu233/Wireless_Microphone/blob/main/Transmitter/CMakeLists.txt) --> CMake 配置文件 (不需要动)
- [platformio.ini](https://github.com/mcdudu233/Wireless_Microphone/blob/main/Transmitter/platformio.ini) --> PlatformIO 配置文件 (框架, 依赖库, 编译标志)
- [LICENSE](https://github.com/mcdudu233/Wireless_Microphone/blob/main/Transmitter/LICENSE) --> 使用协议
- [README.md](https://github.com/mcdudu233/Wireless_Microphone/blob/main/Transmitter/README.md) --> 介绍

项目技术文档统一位于完整 `code/` 工作区的 `docs/`，不在本项目内创建 `docs/` 文件夹。共享索引见 [docs/README.md](../docs/README.md)，两端共用的音频协议见 [audio_transport.md](../docs/firmware/audio_transport.md)。这些共享文档位于本独立 Git 仓库之外，需要完整工作区才能访问；必要的使用信息已在本 README 中说明。

---

## 下载&编译

项目基于 PlatformIO 开发，使用 Arduino 和 ESP-IDF 双框架。

### 直接下载

所有版本都将会发布在 **[Release](https://github.com/mcdudu233/Wireless_Microphone/releases)** 里，直接下载即可。

固件下载请用 ESP32 官方提供的 FlashDownloadTool 程序下载器，选择“ESP32-S3”打开主界面，将“Receiver.bin”或者“Transmitter.bin”固件写入到地址“0x0”即可。建议“SPI SPEED”为“80MHz”，“SPI MODE”为“QIO”，以实现最大性能。

### 手动编译

1. 用 Visual Studio Code 打开 **发射器(Transmitter)** 或者 **接收器(Receiver)** 的项目
   
   本项目需要使用 **Visual Studio Code** 打开，如没有请先下载安装。
   
   安装好 Visual Studio Code 后，请在左边界面安装 **PlatformIO** 插件。
   
   根据提示重新打开这个项目， PlatformIO 会自动下载依赖等等数据，这时候请不要编译或者上传固件。

2. 修改代码 *(如有需要)*
   
   根据 **README.md** 提供的 **目录结构** ，可以快速理解代码的原理，根据自己需要修改代码。

3. 点击界面左下角或者左边的 Build 进行编译即可
   
   找到 PlatformIO 自带的 **Build** 按钮编译即可，这时候会自动下载依赖编译程序，如有问题欢迎提交 **Issues** 。

---

## 使用协议

使用前请查看 [LICENSE](https://github.com/mcdudu233/Wireless_Microphone_Transmitter/blob/master/LICENSE)。

---

## 相关链接

- [项目介绍](https://oshwhub.com/dudu233/wireless-microphone)
- [固件开源](https://github.com/mcdudu233/Wireless_Microphone.git)
- [固件下载](https://github.com/mcdudu233/Wireless_Microphone/releases)
- [我的博客](https://www.mcso.top/)
