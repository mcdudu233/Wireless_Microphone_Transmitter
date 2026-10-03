# 音频包与重组回归验证

从 `code/` 根目录执行，产物放在临时目录，不进入两个独立仓库：

```powershell
& "$env:USERPROFILE\.platformio\penv\Scripts\python.exe" Transmitter/test/rf_audio/run.py --output "$env:TEMP\wireless_mic_rf_audio\tx"
& "$env:USERPROFILE\.platformio\penv\Scripts\python.exe" Receiver/test/rf_audio/run.py --output "$env:TEMP\wireless_mic_rf_audio\rx" --fixtures "$env:TEMP\wireless_mic_rf_audio\tx\packets.bin"
```

Windows 默认使用 `cl`，自动选择已安装、带 C++ 标准库头文件的完整 MSVC 工具集。也可用 `--compiler <g++ 路径>` 指定主机编译器。MSVC 兼容头只转换 GCC 的 `packed` 语法，保留所有生产字段和算法；测试启用编译警告并把警告视为错误。

发射器穷举两条发包路径的 1～12288 字节帧，验证字节完整性、包长、MTU、每次网络分配失败后的清理及重试、BLE 未确认重发、环形历史覆盖和序号回绕。另验证写满后仍未提交的帧不可见、分片分配期间覆盖所有历史槽、WiFi 分配失败后固定快照重试、BLE 快照跨覆盖重发、restart 取消正在写入的帧，以及真实主机线程交错写入最大帧的字节一致性。92 组实际线上包由 Python 独立解析，再由接收器生产重组代码验证 PCM 的 18 个格式组合以及 ALAC/OPUS 的分片边界、乱序、重复、首片丢失、序号回绕、旧配置拒绝、整帧空洞、USB/解码读取消费和旧包兼容。

两端测试还从各自 `rf.cpp` 原样提取 BLE SDU 接收分支，用严格 mbuf/队列假实现检查整链复制、整链释放、496/512/513 字节边界、坏链、队列满及继续准备下一次接收。还覆盖 CoC 接受时分配失败、接收续挂失败、EBUSY 未接管缓冲释放、ENOENT 已接管缓冲避免二次释放、GAP 断开失败后重试、句柄复用前取消、定时器初始化失败和反复协议栈关闭。接收器另验证 IPv4 最大 MTU、IHL 选项、协议类型、长度错误和超长数据报。

发射器还原样提取 `encoder.cpp` 的增益和峰值函数，验证自动增益从安静大增益切到强音时第一帧仍满足峰值上限、左右任一声道的短脉冲、负数增益向下取整、手动饱和不回绕，以及全部 18 种 PCM 格式的完整峰值和 -20 dBFS / 0 dBFS 标定。这些检查不验证模拟输入或模拟输出的失真。

还应分别运行 `test/rf_link/run.py` 和 PlatformIO `debug` 构建。主机测试不覆盖真实控制器的 BLE 协商、空中重传、持续无线吞吐、任务栈余量或屏幕显示；实机待验证项目见完整 `code/` 工作区中的共享 [音频传输协议](../../../docs/firmware/audio_transport.md)。
