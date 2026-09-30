# 电池与充电状态回归

从 `code/` 根目录在配置好 C++ 编译器的终端中运行：

```powershell
python Transmitter/test/power/run.py --compiler cl --output "$env:TEMP/mic-battery-qa"
```

测试实际的 `include/module/battery_monitor.h`：电池供电启动、低电保护所需电量、
USB 迟滞与压降去抖、稳定充电、短暂 CHRG 高电平、充满结束、20Hz 无电池脉冲与
采样混叠、电池热插拔、ADC 噪声/短暂掉值、真实低压电池、校准及时间/边沿计数回绕。

硬件依据：板卡网表的 CHARGING 经 R4 连接 U6.1，BAT 经 R8/R12 分压接 ADC。
[UMW TP4057 数据手册第 8 页](https://www.umw-ic.com/static/pdf/237dc33bb3ff711b005673b5bc907a48.pdf)
说明无电池时 CHRG 闪烁（BAT 接 1µF 时约 20Hz），正常充电保持低电平。
固件用 GPIO ISR 累计边沿辨别脉冲，电源任务每 100ms 采样并发布原子快照；
无电池或尚未确认时使用电量字节 255，不改状态包布局。

实机仍须验证无电池 USB 供电、充电中/充满、电池插拔、USB 插拔与压降、
不同电池电压及容量、GPIO 脉冲波形、ADC 校准和 FreeRTOS 栈余量。
主机测试不能证明实际硬件脉冲频率或 LCD 显色；未连接组装好的板卡时这些项未验证。

2026-09-30：上述状态回归通过，最终 PlatformIO `debug` 构建通过（230.01 秒；
RAM 35,068 字节；Flash 1,257,035 字节）。GPIO ISR 仅在 FreeRTOS 中断临界区内
累加边沿，电源任务短暂持有同一临界区读取计数；中断不调用不保证无锁的标准原子操作。
BLE/WiFi 上报从同一个状态快照取得电量与充电标志，调试汇总同时输出 BAT_VALID/USB/CHG，
便于实机检查。既有未使用 ESP_SR 的分区警告仍存在；未构建 release，也未烧录硬件。
