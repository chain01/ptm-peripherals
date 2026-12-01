# SF32LB57 的 PTM 全速 USB HID 鼠标

在 SF32LB57-DevKit-LCD N16R16 QSPI 上，PTM1 通过原生 USB Type-C 口模拟一个全速（12 Mbit/s）HID 鼠标。电脑将其识别为 `SF57 PTM Mouse`。中断 IN 端点 `0x81` 请求每 1 ms 轮询一次，每份报告有 3 字节。macOS 通过 USB 2.0 Hub 实测回报率约 **1,000 Hz**。

## 接线与实现

用数据线把板上的原生 USB 口接到电脑，再把 USB-to-UART 口接到电脑供烧录和串口控制。原生口的 D+ 接 PA35，D− 接 PA36，使用芯片内置的 D+ 上拉，无需外接电阻或跳线。

检测到 VBUS 后，固件短暂开启原生 USB 控制器来启用 D+ 上拉，随后关闭控制器时钟。PTM1 Core0 在同一拍采样两根线并解码 NRZI。遇到位填充错误或非法线态，它会丢弃该包。Core2 区分持续双低的复位信号和恢复信号，并在包结束时限定应答时间。Core3 核对包序号和应答窗口后才驱动引脚。HCPU 在接收期间预选应答，校验令牌或数据 CRC 后交给 Core3，并处理 EP0 控制请求和 EP1 鼠标报告。HCLK 为 240 MHz，每个 USB 位占 20 个 PTM 时钟。接收中断的优先级高于 SysTick，RT-Thread 的系统节拍设为 500 Hz。[PTM 收发实现](src/ptm_phy.c) · [USB 端点与 HID 描述符](src/hid_mouse.c)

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

主机需要 `uv` 和 libusb。关闭串口终端，将两个 USB 口保持连接，在 `usb/` 目录下运行。第一个脚本检查重新枚举、全速描述符、EP0 的 HID `GET_REPORT` 和 EP1 报告。测速脚本在发出串口命令后立即读取 HID。它核对排队数、主机收到的报告数和固件确认数，检查控制读取以及 CRC、复位、发送中止和接收溢出计数。

```sh
uv run --with hidapi --with pyserial --with pyusb python tools/check_ptm_mouse.py --port "$PORT"
uv run --with hidapi --with pyserial --with pyusb python tools/bench_ptm_mouse.py --port "$PORT" --rounds 3 --burst 10000 --reads 100000
```

控制请求测试还需要 Python 包 `libusb1`。它实测 `SET_IDLE` 的报告间隔、取消配置前后的 `GET_STATUS`、EP1 HALT 的设置与清除，以及一次 STALL 后的 EP0 恢复。指定 `--hub-cycles 5` 时，还会挂起和恢复鼠标所在的 Hub 端口五次，最后对该端口发一次真实的总线复位并重新枚举。直接连接主机时可省略此参数。

```sh
uv run --with libusb1 --with hidapi --with pyserial --with pyusb python tools/check_ptm_control.py --port "$PORT" --hub-cycles 5
```

从 `usb/` 目录也可以在主机上单测端点状态机。测试覆盖最后一个数据包的 ACK 丢失、状态包重传、非法控制阶段，以及主机在空闲周期结束前 2 ms 和 4 ms 修改周期的边界。[HID 1.11 第 7.2.4 节](https://www.usb.org/sites/default/files/hid1_11.pdf#page=63)

```sh
cc -std=c11 -Itests/host tests/host/hid_control.c -o /tmp/ptm-hid-control-test
/tmp/ptm-hid-control-test
```

以下结果来自同一台 Mac（macOS 27.2.1）。回报率按连续到达的 EP1 报告间隔计算，每轮排除起始预热样本。报告总数包含预热期间收到的每一份报告，有效吞吐按每份 3 字节计算。

| 固件与测试 | 主机收到 / 固件确认 | 平均回报率 | 有效吞吐 |
| --- | ---: | ---: | ---: |
| 初版，`bInterval=10`，5 轮 × 250 份 | 1,249 / 1,250 | 124.01 Hz | 372.03 B/s |
| 修复前，`bInterval=1`，5 轮 × 250 份 | 1,250 / 1,250 | 997.03 Hz | 2,991.09 B/s |
| 修复前，`bInterval=1`，3 轮 × 10,000 份 | 30,000 / 30,000 | 998.47 Hz | 2,995.40 B/s |
| 修复后，同一轮询间隔，3 轮 × 10,000 份 | 30,000 / 30,000 | 997.43 Hz | 2,992.30 B/s |
| 修复后，macOS 原生 IOHID 回调单独接收一轮 | 30,000 / 30,000 | 997.15 Hz | 2,991.44 B/s |

修复后的 HIDAPI 长测中，EP1 到达间隔的中位数为 0.9996 ms，95 分位数为 1.0586 ms。EP0 的 300,000 次 `GET_REPORT` 全部完成，板端也收到 300,000 个 SETUP。修复前同等长度的测试曾出现一次 `pipe stalled`。本次长测的复位、CRC 错误、发送中止和接收溢出计数增量均为 0。另有 1,892 次应答因时限或总线忙被跳过，计入 `TX_late`。

在同一 USB 2.0 Hub 上，三轮各十次端口挂起和恢复均保留了设备地址和配置。每轮末尾的端口复位都使地址和配置回到 0。另测的十次软件重连也都成功。`SET_IDLE` 设为 20 ms 时，实测报告间隔中位数为 20.00 ms，设为 0 后重复报告停止。用单独的测试固件故意延迟五次 EP1 应答，PTM 五次均拒绝在下一个包的应答窗口发出旧报告，主机重试后每次收到一份报告。
