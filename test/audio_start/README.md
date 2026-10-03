# 编码器启动失败回归

从 `code/` 根目录运行：

```powershell
& "$env:USERPROFILE\.platformio\penv\Scripts\python.exe" Transmitter/test/audio_start/run.py --output "$env:TEMP\wm_audio_start"
```

脚本使用 MSVC，原样提取生产编码器启动、清理、控制锁和运行状态函数，替换 I2S、转换器、编码器资源 API。覆盖空互斥锁、取锁失败、创建/初始化/启用 I2S、通道转换器、位深转换器及编码器初始化六个失败阶段；分别检查首次启动与正在录音时重配失败的返回值、资源释放、锁释放以及下一次相同启动参数恢复。RF 指令层重试由 `test/rf_link/switch_run.py` 验证。

不验证真实 I2S DMA、PCM1822 上电时序或声音质量；仍需 debug 构建及实机复测。
