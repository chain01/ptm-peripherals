# SF32LB57 PTM 的 USB CMSIS-DAP 探针

本工程在 SF32LB57-DevKit-LCD N16R8 DPI 上使用 PTM1 产生 SWD 时钟、发送和采样数据，用原生 USB 向电脑提供 CMSIS-DAP v2 Bulk 接口。已在 SiFli-SDK v2.5.2 和 Air32F103 上实测。

| 实测寄存器 | 读数 |
| --- | --- |
| SW-DP DPIDR | `0x2BA01477` |
| AP0 IDR（AHB MEM-AP） | `0x24770011` |
| CPUID（`0xE000ED00`） | `0x412FC230`，Arm Cortex-M3 r2p0 |

当前固件支持 512 字节 CMSIS-DAP 逻辑包、4 个在途命令和 PTM 分批传输，也可以由 57LCD 自主读写 Air32，以片内 SRAM 或板载 PSRAM 作为缓冲。

## 接线

两板 IO 均为 3.3 V。分别用 USB 供电时，板间接三根线。J3 是 57LCD 的 40 针扩展排针，37、38、39 靠近标有 40 的一端。

| 57LCD 扩展排针 | Air32F103 自身的调试口 | 信号 |
| --- | --- | --- |
| J3-37，PA52 / IO26 | PA13 / SWDIO | 双向数据 |
| J3-38，PA53 / IO20 | PA14 / SWCLK | 57LCD 输出时钟 |
| J3-39，GND | GND | 共地 |

Air32 板上的 PB13/PB14 是出厂 DAPLink 固件调试其他芯片用的引脚。57LCD 的 PA52/PA53 也连接 DPI 屏，本工程关闭显示和摄像头。57LCD 的原生 USB 口连接电脑运行 pyOCD，USB-to-UART 口用于烧录和日志。[57LCD 板卡和 J3 管脚表](https://wiki.sifli.com/board/sf32lb57x/SF32LB57-DevKit-LCD.html) · [Air32 板卡和原理图](https://wiki.luatos.com/chips/air32f103/board.html)

## 编译和烧录 57LCD

先安装 SiFli-SDK v2.5.2 及其工具链。在仓库根目录运行以下命令，将 SDK 路径和 `PORT` 换成本机的安装目录和开发板的 USB-to-UART 端口。

```sh
source /path/to/SiFli-SDK/export.sh --profile default
cd swd/project
scons --board=sf32lb57-lcd_n16r8_dpi_hcpu -j8
PORT=/dev/ttyUSB0
bash build_sf32lb57-lcd_n16r8_dpi_hcpu/uart_download.sh -p "$PORT"
cd ..
```

生成目录中包含应用、引导程序、分区表和 SDK 下载脚本。烧录前关闭占用 CH343 的串口终端。如果需要手动进入下载模式，短接 57LCD 的 J1（BOOT MODE）并复位。烧录后移除 J1 再复位，即可启动探针。

## 从电脑读取 CPUID

将 57LCD 的原生 USB 口连接电脑，在 `swd/` 目录下运行以下命令。pyOCD 0.46.1 使用 attach 模式，Air32 保持运行。

```sh
uvx --python 3.12 --from pyocd==0.46.1 pyocd list --probes
uvx --python 3.12 --from pyocd==0.46.1 pyocd commander -W -u SF57PTM0001 \
    -t cortex_m -M attach -f 100k -O auto_unlock=false -c 'read32 0xe000ed00'
```

```text
Setting SWD clock to 100 kHz
e000ed00:  412fc230                               |A/.0|
```

探针枚举为 `SF32LB57 PTM CMSIS-DAP`，使用 SDK 示例的开发 VID/PID `38F4:FFFF` 和这个固件的固定序列号 `SF57PTM0001`。USB Full-Speed 的 Bulk OUT 为 `0x02`，IN 为 `0x85`，端点最大包长均为 64 字节。一个 CMSIS-DAP 命令或响应可跨多个 USB 事务，逻辑包长由 `DAP_Info` 报告。Windows 的 WinUSB 描述符已加入，主机互通实测使用 macOS。三线连接支持 SWD，外部 nRESET 未接入。[CMSIS-DAP 设备信息命令](https://arm-software.github.io/CMSIS-DAP/latest/group__DAP__Info.html)

## 在 57LCD 上直接读写 Air32

使用 57LCD 的 CH343 串口，参数为 **1000000 baud、8N1**。在 `msh />` 提示符下输入以下命令。第一个参数是请求的 SWCLK 上限（MHz），第二个是每组重复传输 4 KiB 的轮数。读写数据只经过 57LCD 的内存、PTM 和 Air32 的 MEM-AP。串口用来启动测试和打印结果。

```text
swd_bench 80 2048
```

57LCD 先在 1 MHz 下识别 Air32，暂停运行中的内核，两次读取 Flash `0x08000000` 和 SRAM `0x20002000` 起始的 4 KiB 取得参考值，并在片内保存 SRAM 原内容。读测试把目标数据传入 57LCD 的 SRAM（本版地址 `0x2000C800`）或 PSRAM（`0x60000000`），逐字核对。写测试每轮生成不同的数据，只写 Air32 的同一段 SRAM，再独立读回并逐字核对。结束时用 1 MHz 再次校验最后一轮写入，随后恢复原始 SRAM 并回读确认，才让原先运行的内核继续执行。若串口显示 `recovery pending`，保持 57LCD 供电，恢复两板连接后可执行 `swd_bench restore` 重试。

吞吐按有效数据量除以 57LCD 的 DWT 周期计数换算。计时包含每段 MEM-AP 的地址设置、写入完成确认及错误检查。PSRAM 在每块传输前清理并失效缓存，读到 PSRAM 时把缓存写回计入耗时。逐字比较、写后校验读取、产生测试图案和串口打印在计时区间外。单次访问同一 4 KiB 窗口，各轮字节数累加。

下表的单位为 **KiB/s**。每档的六种传输各跑 512 轮，每种累计 2 MiB，全部通过校验。时钟取 57LCD 报告的实际分频值。

| SWCLK（MHz） | Air Flash → 57 SRAM | Air SRAM → 57 SRAM | 57 SRAM → Air SRAM | Air Flash → 57 PSRAM | Air SRAM → 57 PSRAM | 57 PSRAM → Air SRAM |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 20 | 989.0 | 989.0 | 1006.3 | 979.9 | 979.9 | 1002.0 |
| 21.818 | 1049.5 | 1049.5 | 1069.5 | 1039.1 | 1039.0 | 1063.9 |
| 24 | 1118.5 | 1118.5 | 1141.1 | 1106.4 | 1106.4 | 1134.5 |
| 26.667 | 1196.3 | 1196.2 | 1222.2 | 1182.6 | 1182.5 | 1214.8 |
| 30 | 1239.8 | 1239.8 | 1316.1 | 1225.2 | 1225.1 | 1307.5 |
| 34.286 | 937.8 | 937.8 | 1426.3 | 929.5 | 929.5 | 1416.5 |
| 40 | 964.3 | 964.4 | 1555.8 | 955.7 | 955.7 | 1543.9 |
| 48 | 1086.6 | 1086.6 | 1712.3 | 1075.3 | 1075.3 | 1698.0 |
| 60 | 1122.5 | 1122.6 | 1352.3 | 1110.9 | 1110.9 | 1343.2 |
| 80 | 1290.9 | 1291.0 | 1408.8 | 1275.2 | 1275.1 | 1398.7 |

对读、写吞吐最高的两档分别执行了 `swd_bench 80 2048` 和 `swd_bench 48 2048`。每档六组各传 8 MiB，两档合计 96 MiB，24,576 个块逐块校验通过。80 MHz 时，读 Air32 Flash 和 SRAM 到 57 片内 SRAM 分别为 **1290.98 和 1290.97 KiB/s**，读到 PSRAM 分别为 **1275.15 和 1275.13 KiB/s**。48 MHz 时，从 57 片内 SRAM 和 PSRAM 写 Air32 SRAM 分别为 **1712.39 和 1698.05 KiB/s**。每次测试结束都确认 Air32 的 4 KiB SRAM 与原内容逐字相同（CRC32 `5F1AABE2`），并确认内核已恢复运行。

## 连续读取 Air32 内存

在 `swd/` 目录运行以下命令。脚本每轮经 pyOCD 直接调用 MEM-AP 的 `read_memory_block32`，读回 4 KiB 并逐轮计算 SHA-256。计时包含 USB 往返、SWD 传输和主机收数，连接和计算摘要的时间单独排除。未指定 `--sha256` 时用首轮作参照，有已知镜像或独立读回的摘要时可直接传入。

```sh
uv run --python 3.12 --with pyocd==0.46.1 python tools/bench_read.py \
    --clock 1000000 --address 0x08000000 --bytes 4096 --passes 1024
uv run --python 3.12 --with pyocd==0.46.1 python tools/bench_read.py \
    --clock 1000000 --address 0x20002000 --bytes 4096 --passes 512
```

本机实测使用 pyOCD 0.46.1 的 attach 模式，Air32 内核运行。Flash 和 SRAM 各取固定的 4 KiB，在原有 6 ms 固件上各读三遍取得参考摘要。下表是移除 6 ms 间隔时的低速基线，每轮都和对应的参考摘要一致。

| SWCLK | Flash `0x08000000` | SRAM `0x20002000` |
| --- | --- | --- |
| 100 kHz | 32 轮，6.134 KiB/s | 32 轮，6.129 KiB/s |
| 1 MHz | 1,024 轮，47.026 KiB/s | 512 轮，47.062 KiB/s |

旧固件在 100 kHz 和 1 MHz 下的 Flash 吞吐量分别为 0.604 和 0.609 KiB/s。新固件另做了 20 次独立 attach，全部读回同一段 Flash。把这 1,024 个字打乱顺序、逐地址读取，也得到相同摘要。

在同一份诊断固件、同一会话中交替选 6 ms 和 0 ms，每次读 4 KiB 都产生 1,094 个 OK 应答，数据逐字一致。另一次对照只翻转了 DPIDR 读请求的奇偶校验位，采到的 ACK 从 `001` 变为 `111`。随后等待 0、6 或 12 ms，下一次 CTRL/STAT 读仍得到 `111`，执行 SWD 线路复位后恢复为 `001`。这验证了请求校验出错时的行为。历史异常缺少当时的总线波形，起因尚未定位。最早和后续的 Flash 摘要也有过变化，原样刷回旧固件仍得到后续摘要。

## 20 MHz 下的 USB 和 PTM 优化

在同一块 57LCD、同一套 Air32F103 接线和同一台 Mac 上依次测了三版固件。使用 pyOCD 0.46.1，每轮从 Flash `0x08000000` 或 SRAM `0x20002000` 读取 4 KiB，每个区域各读 512 轮。吞吐按总字节数除以总读取时间计算，包括主机收数。每一轮均与此前的低速参考 SHA-256 一致。

| 57LCD 固件 | Flash（KiB/s） | SRAM（KiB/s） |
| --- | ---: | ---: |
| 64 字节、单包、PTM 7 次交接 | 224.733 | 233.236 |
| 512 字节、4 包流水、PTM 7 次交接 | 502.386 | 493.221 |
| 512 字节、4 包流水、PTM 2 批 | 650.015 | 630.246 |

最终固件的 20 MHz 长测对 Flash 和 SRAM 各读了 8,192 轮，每个区域累计 32 MiB，分别为 **645.183 和 620.212 KiB/s**。全程无主机传输错误或摘要差异。20 次独立连接均读对两段内存和 CPUID。另从 Flash `0x08000800` 和 SRAM `0x20001800` 各连续读 8 KiB，跨越 4 KiB 地址边界，两个区域各 32 轮都与 1 MHz 参考值一致。

主机记录显示，每读 4 KiB 从 69 个 CMSIS-DAP 请求减至 9 个，同时最多 4 个在途。在最终固件上交替使用单包和四包窗口，Flash 吞吐从 382.074 增至 669.388 KiB/s，SRAM 从 371.824 增至 659.949 KiB/s。另用单个值匹配命令驱动探针重复读同一地址，根据 256 次和 1,024 次的耗时差估算，探针内每次读取由约 5.68 µs 降到 3.88 µs。

```sh
uv run --python 3.12 --with pyocd==0.46.1 python tools/bench_read.py \
    --clock 20000000 --address 0x08000000 --passes 8192 \
    --sha256 fed9baa20a0907df0b79aaaab3119f9ba1968c77ab043c93e9a52b8617db1555
uv run --python 3.12 --with pyocd==0.46.1 python tools/bench_read.py \
    --clock 20000000 --address 0x20002000 --passes 8192 \
    --sha256 8f12d4c1510b970c54cb31fb04b702c7a6589be54426ea8cad988e5a8acfc8bf
uv run --python 3.12 --with pyocd==0.46.1 python tools/check_dap_pipeline.py
```

两个摘要对应本次测试的 Air32 内容。加 `--single-packet` 可以在相同固件和相同逻辑包长下重测单包窗口。

## 新版固件的高速采样和实测吞吐

同一套接线和 USB 流水固件上，修改前请求 22 MHz（实际 21.818 MHz）能正常读取，24 MHz 时 pyOCD 两次直接连接均报 `Unexpected ACK '0'`。独立发送 DPIDR 请求，原采样点连续 8 次采到 ACK `011` 和 `0x574028EF`。在 24 MHz 保持每位 10 个 PTM 周期，将采样从低电平开始后的第 2 个周期推迟至第 3 个，8 次均得到 ACK `001` 和正确的 `0x2BA01477`。正式固件在这一档选择第 7 个周期，位于通过校验的窗口内部。

下表是正式固件的同条件对照。pyOCD 0.46.1 以 attach 模式读取运行中的 Air32F103，每个区域 512 轮，每轮 4 KiB。Flash 从 `0x08000000` 开始，SRAM 从 `0x20002000` 开始，各档均逐轮匹配对应的低速参考 SHA-256。SWCLK 根据板上报告的 240 MHz HCLK、预分频和指令周期换算，吞吐由 Mac 端计时。

| SWCLK（MHz） | PTM 周期/位 | Flash（KiB/s） | SRAM（KiB/s） |
| ---: | ---: | ---: | ---: |
| 20 | 12 | 659.915 | 631.060 |
| 21.818 | 11 | 644.716 | 679.829 |
| 24 | 10 | 665.070 | 667.289 |
| 26.667 | 9 | 631.532 | 609.651 |
| 30 | 8 | 677.625 | 631.949 |
| 34.286 | 7 | 609.078 | 640.984 |
| 40 | 6 | 640.633 | 648.663 |
| 48 | 5 | 632.135 | 658.701 |
| 60 | 4 | 644.326 | 666.527 |
| 80 | 3 | 661.868 | 623.770 |

24 MHz 加长测试每个区域各读 8 MiB，Flash 为 **624.136 KiB/s**，SRAM 为 **625.107 KiB/s**。80 MHz 各读 32 MiB，Flash 为 **629.351 KiB/s**，SRAM 为 **627.046 KiB/s**。两次长测的每一轮摘要均一致，主机传输错误为 0。24 MHz 的 10 次独立连接和 80 MHz 的 20 次独立连接均读对 CPUID、两段内存和额外的跨页 8 KiB 数据。80 MHz 是当前 PTM 收发循环的最高档，每位 3 个周期，低电平 1 个周期、高电平 2 个周期。

另用 57LCD 的 DWT 核周期计数器核对了连续时钟。诊断固件交替运行 4,096 组 8 位和 32 位 PTM 收发，两种长度相差 98,304 个 SWCLK。80 MHz 档的发送和接收分别测得每位 3.00003、3.00001 个核周期，折合 79.999、80.000 MHz。正式固件上，探针内部重复读 DPIDR 的单次耗时由 24 MHz 的 3.54 µs 降到 80 MHz 的 1.93 µs，同期主机连续读内存的吞吐接近。

在 21.818 MHz 及以上，接收指令在低电平起点后的第 7 或第 8 个 PTM 周期采样。高频下这个延迟可跨过一位或两位，PTM 先发出相应的时钟，在末尾保持 SWCLK 为低并取回剩余位。这样请求、ACK、数据和换向的时钟数都与协议一致。32 种 DPIDR 分段读法覆盖 1–32 位接收，包括末位奇偶校验和换向。

```sh
uv run --python 3.12 --with pyocd==0.46.1 python tools/bench_read.py \
    --clock 80000000 --address 0x08000000 --passes 8192 \
    --sha256 fed9baa20a0907df0b79aaaab3119f9ba1968c77ab043c93e9a52b8617db1555
uv run --python 3.12 --with pyocd==0.46.1 python tools/bench_read.py \
    --clock 80000000 --address 0x20002000 --passes 8192 \
    --sha256 8f12d4c1510b970c54cb31fb04b702c7a6589be54426ea8cad988e5a8acfc8bf
uv run --python 3.12 --with pyocd==0.46.1 python tools/check_dap_pipeline.py --clock 80000000
```

## 64 字节单包固件的高速 SWCLK 实测

在这套 57LCD、Air32F103 和现有接线上，旧版单包固件最高通过持续读取和重复连接测试的是 **21.818 MHz**。在 pyOCD 中请求 **22,000,000 Hz** 即可选到这一档。板上报告 HCLK 为 240 MHz、PTM 预分频为 1、每位 11 个周期。下表的 SWCLK 由这些参数换算，吞吐由电脑端计时。主机传入的频率是允许的上限。[Arm DAP_SWJ_Clock](https://arm-software.github.io/CMSIS-DAP/latest/group__DAP__SWJ__Clock.html)

| SWCLK（MHz） | Flash（KiB/s） | SRAM（KiB/s） | 每个区域读取量 |
| ---: | ---: | ---: | ---: |
| 2 | 79.460 | 80.128 | 1 MiB |
| 4 | 119.947 | 120.137 | 1 MiB |
| 8 | 174.766 | 175.052 | 1 MiB |
| 10 | 189.547 | 190.553 | 1 MiB |
| 12 | 218.946 | 219.678 | 1 MiB |
| 16 | 233.656 | 231.564 | 1 MiB |
| 20 | 243.451 | 243.091 | 1 MiB |
| 21.818 | 254.639 | 255.227 | 8 MiB |

每轮读取 Flash `0x08000000` 或 SRAM `0x20002000` 起始的同一段 4 KiB，所有轮次的 SHA-256 都与对应的低速参考值一致。最高档分别读了 2,048 轮，另做的 20 次独立 attach 都读对了 CPUID 和两段内存。相邻的更快一档为 24 MHz，直接 attach 失败。先在 1 MHz 连上再切到 24 MHz，Flash 和 SRAM 各重试三次，pyOCD 均报告 ACK 错误。其余可选的更高档位约为 26.667、30、34.286、40、48 和 60 MHz，直接 attach 均失败。

复测同一份 Air32 Flash 镜像时，可运行以下命令。其他镜像需换成对应的 SHA-256，或省略 `--sha256` 以首轮读数作参照。

```sh
uv run --python 3.12 --with pyocd==0.46.1 python tools/bench_read.py \
    --clock 22000000 --address 0x08000000 --passes 2048 \
    --sha256 fed9baa20a0907df0b79aaaab3119f9ba1968c77ab043c93e9a52b8617db1555
```

## 工作方式

上电时，57LCD 先读 DPIDR，再请求 DP 调试域和系统域上电，等待两项 ACK。自检选择 AP0，读出 IDR，配置 CSW 为 32 位访问，将 `0xE000ED00` 写入 TAR 并读回核对，再读 DRW。AP 读为延迟返回，最后一次 DP RDBUFF 读取得到真正的 CPUID。自检只写调试端口的控制寄存器。

- `src/swd_regs.h` 提供 `swd_dp_read/write` 和 `swd_ap_read/write`。AP 接口接收 APSEL 和完整的 8 位寄存器偏移，负责选 bank、重试 WAIT 和通过 RDBUFF 完成访问。返回值 1 表示成功，2 表示 WAIT，4 表示 FAULT，8 表示传输或校验错误。
- `src/ptm_swd.c` 将收发指令放在 PTM 核 0 的前两个 TCM 窗口。第一批发送请求头、释放 SWDIO 并采集 ACK。HCPU 检查 ACK 后提交第二批数据、奇偶校验、换向和空闲时钟。长空闲和错误恢复可继续追加时钟。在本板 240 MHz HCLK 下，20 MHz 及以下沿用低电平中段采样，更高档按实测窗口推迟采样。默认 SWCLK 为 100 kHz，每次成功传输保留至少 8 个空闲时钟，固定包间等待为 0。[Arm ADIv5 规范，B4.1 和 B4.3](https://documentation-service.arm.com/static/622222b2e6f58973271ebc21)
- `src/arm_dap/` 包含 Arm CMSIS-DAP v2.1.2 的原版 `DAP.c`、`DAP.h` 和 Apache-2.0 许可证。`src/dap_packet.c` 校验命令长度并对接 PTM 时钟，支持 `DAP_Transfer`、`DAP_TransferBlock`、SWJ/SWD 序列和配置。`src/dap_usb.c` 用 CherryUSB 驱动独立的收发队列。工作线程顺序执行 SWD 命令，USB 可同时接收后续请求并发送先前的响应。长度不足 512 但恰为 64 字节整数倍的响应以零长度包结束。[Arm 固件源代码](https://github.com/ARM-software/CMSIS-DAP/tree/v2.1.2/Firmware) · [CMSIS-DAP 命令规范](https://arm-software.github.io/CMSIS-DAP/latest/modules.html)

USB 调试会话使用 SWD 时，串口自检暂停。主机断开会话后，UART1 每约两秒输出一次自检结果。自检使用默认的 100 kHz，结束后恢复主机请求的时钟设置。CH343 串口参数为 **1000000 baud、8N1**。

```text
SWD: ACK=OK DPIDR=0x2ba01477 parity=OK
MEM-AP: AP0.IDR=0x24770011 CTRL/STAT=0xf0000040 CPUID[0xe000ed00]=0x412fc230
```

## 多块 Air32F103 的离线烧录容量评估

每个工位独占一根 SWDIO 和一根 SWCLK，目标板可以分别上电。SF32LB57x 的 PTM1 有 4 个独立执行核、16 个共享 I/O 通道、64 条 TCM 指令空间。每核从自己的 16 条指令窗口开始取指，向后超出窗口会挤占相邻核。每核的 IBASE、OBASE 可以把同一段程序映射到不同的通道对。SDK v2.5.2 的通用寄存器头列到了 Core7，57x 的实际资源数以芯片手册为准。[UM5701 第 18.1.2、18.1.8 和 18.1.19 节](https://downloads.sifli.com/docs/Datasheet/%E9%94%82%E7%94%B5/UM5701-SF32LB57x-%E7%94%A8%E6%88%B7%E6%89%8B%E5%86%8C%20V0p1p1.pdf#page=431)

| 接法 | 单颗 57 的容量 | 并行方式 |
| --- | --- | --- |
| 沿用现有高速 PTM 指令布局 | 2 路独立 SWD 的设计空间 | 现有生成器在 20、48、80 MHz 分别用 19、24、28 条指令。可让 Core0 和 Core2 各用两个窗口，驱动须按端口管理 FIFO、引脚和事务。实板已验证第 1 路。 |
| 每个工位独占一核 | 4 路独立 SWD | 将换向和 ACK 分支交给 HCPU，PTM 只执行分段收发。以 20 MHz 的位周期编排，用 SDK 指令宏静态编译的收发循环为 16 条，四份正好放入 0–15、16–31、32–47、48–63。四路的实际 SWCLK、总吞吐和成功率待多板测试。 |
| 每核轮流服务两个工位 | 8 个工位 | 16 个 PTM I/O 刚好容纳 8 对独立引脚，复位和电源检测另用普通 I/O。每颗 Air32 自己执行 Flash 擦写，57 在目标忙时给另一工位送页。这种调度可同时传 4 路 SWD 数据，8 颗目标的 Flash 忙时间可以重叠。 |

四路静态验证用的短程序中，指令 0–3 取出描述符并选择方向，4–9 发送，10–14 接收，15 把完成结果放入 FIFO。每段结束时 SWCLK 保持低，HCPU 在段间切换 SWDIO 方向。上述 8 工位按每个工位独占两个 PTM 通道计算。若要求 8 条总线都在同一时刻独立移位，可以用两颗 57 各负责四路。单颗芯片按位成组驱动更多工位则要另行设计收发时序、逐路采样与屏蔽。

以下为四路独立方案的候选接线，第一路沿用实测接线。第 2–4 路是基于 J3 排针和 57x 引脚矩阵的分配，固件目前只驱动第一路。这些引脚同时连接 DPI 显示，使用此分配时沿用当前关闭 DPI 的配置。[57LCD 的 J3 和引脚复用表](https://wiki.sifli.com/board/sf32lb57x/SF32LB57-DevKit-LCD.html)

| 工位 | 57LCD 的 SWDIO → 本工位 Air32 PA13 | 57LCD 的 SWCLK → 本工位 Air32 PA14 |
| --- | --- | --- |
| 1 | J3-37 / PA52 / CH0 | J3-38 / PA53 / CH1 |
| 2 | J3-21 / PA38 / CH2 | J3-22 / PA37 / CH3 |
| 3 | J3-23 / PA40 / CH4 | J3-24 / PA39 / CH5 |
| 4 | J3-26 / PA41 / CH6 | J3-28 / PA42 / CH7 |

四路共地，各工位从自己的目标板引出 VTref 检测电源，复位使用独立开漏 nRESET，上拉取该目标的电源。用支持掉电高阻的双向开关或缓冲器隔离调试线，由该工位的电源有效信号使能，避免 57 经调试线向未上电的目标反灌。各板的 VTref 和 SWDIO 分开。当前 Air32 的 DPIDR 是 `0x2BA01477`（DPv1），没有 SWD v2 的 TARGETSEL 寻址，多块直接并线会同时驱动 ACK 和读数据。[Arm ADIv5 的 TARGETSEL 定义](https://documentation-service.arm.com/static/622222b2e6f58973271ebc21) · [VTref 和调试接口信号定义](https://www.segger.com/products/debug-probes/j-link/technology/interface-description/)

离线使用时，把产品镜像、烧录地址和对应型号的 Flash 算法预存在 57 的 NOR。工位在自己的 VTref 稳定后接入，57 将算法及待写页放入该 Air32 的 SRAM，让目标执行擦除和编程，并逐工位回读 Flash 与镜像核对。固件调度须分别记录每路的地址、ACK/WAIT、超时和校验结果。某一路晚到可独立开始，掉电则只终止该工位并重新识别。板上先前测得的 1.67 MiB/s 对应向目标 SRAM 传输，Flash 产能还取决于擦除、页编程及校验耗时。[合宙 Air32F103 各型号 Flash 算法](https://github.com/openLuat/luatos-soc-air32f103/tree/master/AIR_Jlink_Keil) · [CMSIS-Pack Flash 算法接口](https://open-cmsis-pack.github.io/Open-CMSIS-Pack-Spec/main/html/flashAlgorithm.html)
