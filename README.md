# PTM 外设工程

这个仓库收集用思澈（SiFli）PTM 模拟外设的工程。每个工程独占一个目录，接线、构建和测试说明放在对应的 README 中。

| 工程 | 开发板 | 功能 |
| --- | --- | --- |
| [SWD 调试探针](swd/) | SF32LB57-DevKit-LCD N16R8 DPI | 通过 PTM1 驱动 SWDIO 和 SWCLK，经 USB 提供 CMSIS-DAP v2 接口。已在 Air32F103 上验证。 |
| [USB HID 鼠标](usb/) | SF32LB57-DevKit-LCD N16R16 QSPI | PTM1 通过原生 USB 口的 PA35/PA36 收发全速 USB 数据。3 字节 HID 报告实测 998.47 Hz。 |
