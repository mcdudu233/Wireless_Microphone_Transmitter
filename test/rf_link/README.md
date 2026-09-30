# 断连检测回归验证

`watchdog.cpp` 直接使用生产固件的 `rf_link_watch.h` 和 RF 常量，以编译期断言
覆盖无音频心跳、连续四次丢包、首次建链/协议迁移宽限、持续失联回退、迟到包、
不同设备/协议隔离，以及约 49.7 天的 `millis()` 溢出。无需板卡即可执行：

```powershell
& "$env:USERPROFILE\.platformio\penv\Scripts\python.exe" test/rf_link/run.py --compiler "$env:USERPROFILE\.platformio\packages\toolchain-xtensa-esp-elf\bin\xtensa-esp32s3-elf-g++.exe"
```

所有音频协议每 200ms 发送状态心跳，接收器用现有 SERVER_ACK 包确认。
编解码参数仍每 1s 发送。有效回执停止约 1s 后，WiFi 主动重连、BLE 释放 GAP
并恢复广播；WiFi 持续无回执 4s 后停止音频并返回 BLE 配对。WiFi 重试不
重置失联计时。首次协议迁移有 10s 宽限，避免 AP 尚未启动时错误回退。

## 必须补做的实机验证

当前自动回归和 debug 编译无法证明射频环境下的实际耗时，以下项目未做实机验证：

- 在 BLE、WiFi、WiFi LR、自动模式分别突然关闭接收器，测量发射器重连
  灯效、WiFi 关联重试以及 BLE 广播恢复的时间。
- 短暂干扰后，应在回退期限前恢复原 WiFi 链路；持续失联、接收器重启
  或发射器重启后，应重新配对、恢复音频，不播放断线前的旧缓冲。
- 无音频、首次建链、协议/采样格式切换及高码率音频不应误触发看门狗。
- 远距离 LR 和 BLE CoC 信用拥塞下检查心跳/回执优先级，以及重复断电
  后的 CoC/GAP 状态。两端固件必须同时更新。
- 检查超时日志中的 `stack_min` 及系统日志里的任务栈高水位。

源文件和编译通过不代表上述行为已在硬件上完全验证。
