# SF32LB57 的 PTM 全速 USB HID 鼠标

在 SF32LB57-DevKit-LCD N16R16 QSPI 上，PTM1 通过原生 USB Type-C 口模拟一个全速（12 Mbit/s）HID 鼠标。电脑将其识别为 `SF57 PTM Mouse`。中断 IN 端点 `0x81` 请求每 1 ms 轮询一次，每份报告有 3 字节。macOS 长测收齐 30,000 份报告，平均回报率为 **998.47 Hz**。

## 接线与实现

用数据线把板上的原生 USB 口接到电脑，再把 USB-to-UART 口接到电脑供烧录和串口控制。原生口的 D+ 接 PA35，D− 接 PA36，使用芯片内置的 D+ 上拉，无需外接电阻或跳线。

检测到 VBUS 后，固件短暂开启原生 USB 控制器来启用 D+ 上拉，随后关闭控制器时钟。PTM1 Core0 接收并解码总线信号，Core3 发送波形。HCPU 处理令牌、CRC、EP0 控制请求和 EP1 鼠标报告。HCLK 为 240 MHz，每个 USB 位占 20 个 PTM 时钟。接收中断的优先级高于 SysTick，RT-Thread 的系统节拍设为 500 Hz。[PTM 收发实现](src/ptm_phy.c) · [USB 端点与 HID 描述符](src/hid_mouse.c)

## 构建和烧录

以下命令从仓库根目录开始，使用 SiFli-SDK v2.5.2。将 SDK 路径和 `PORT` 换成本机的 SDK 目录和开发板的 USB-to-UART 端口。

```sh
source /path/to/SiFli-SDK/export.sh --profile default
cd usb/project
scons --board=sf32lb57-lcd_n16r16_qspi_hcpu -j8
PORT=/dev/ttyUSB0
bash build_sf32lb57-lcd_n16r16_qspi_hcpu/uart_download.sh -p "$PORT"
cd ..
```

## 从串口发送报告

串口为 1,000,000 baud、8N1。在 RT-Thread 的 `msh />` 提示符下可以执行以下命令。

| 命令 | 作用 |
| --- | --- |
| `usbmouse` | 查看枚举状态、时钟与收发计数。枚举完成后应看到 `config=1` 和 `USBCclk=0`。 |
| `usbmouse report` | 发送一份 `00 00 00` 报告，三个按键均松开，X/Y 位移为零。 |
| `usbmouse report 10000` | 将 10,000 份报告排队，等待主机轮询。队列最多容纳 65,535 份。 |
| `usbmouse reconnect` | 软件断开 USB，随后重新枚举。 |

## 主机验证与测速

主机需要 `uv` 和 libusb。关闭串口终端，将两个 USB 口保持连接，在 `usb/` 目录下运行。第一个脚本检查重新枚举、全速描述符、EP0 的 HID `GET_REPORT` 和 EP1 报告。第二个脚本测量主机实际收到的报告，并打印固件的 ACK 增量以供核对。

```sh
uv run --with hidapi --with pyserial --with pyusb python tools/check_ptm_mouse.py --port "$PORT"
uv run --with hidapi --with pyserial --with pyusb python tools/bench_ptm_mouse.py --port "$PORT" --rounds 3 --burst 10000 --reads 100000
```

在同一台 Mac（macOS 27.2.1）上测得以下结果。回报率按连续到达的 EP1 报告间隔计算，每轮跳过串口排队后的预热样本。有效吞吐按每份 3 字节计算。

| 固件与测试 | 主机收到 / 固件确认 | 平均回报率 | 有效吞吐 |
| --- | ---: | ---: | ---: |
| 初版，`bInterval=10`，5 轮 × 250 份 | 1,249 / 1,250 | 124.01 Hz | 372.03 B/s |
| 当前版，`bInterval=1`，5 轮 × 250 份 | 1,250 / 1,250 | 997.03 Hz | 2,991.09 B/s |
| 当前版，`bInterval=1`，3 轮 × 10,000 份 | 30,000 / 30,000 | 998.47 Hz | 2,995.40 B/s |

当前版长测的 EP1 到达间隔中位数为 0.9991 ms，95 分位数为 1.0690 ms。同期 EP0 的 300,000 次 `GET_REPORT` 中有 299,999 次成功，主机报告过一次 `pipe stalled`，后续读取恢复，原因尚未定位。
