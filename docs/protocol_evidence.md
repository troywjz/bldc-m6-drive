# M6 协议证据与待验证项

更新：2026-12-12

## 当前接线与串口基线

用户交接记录给出的有效链路为 RS485 半双工、38400 bps、8N1、无校验，电机 ID 1。STM32 PA9/TX 接收发器 DI，PA10/RX 接 RO，PA8 控制 DE 与 `/RE`；PA8 高电平发送、低电平接收。电机白线接 B、黄线接 A，电机黑线与控制地共地，红线接动力电源。交接时电机供电记为 16.5 V DC。交接说明该接线及串口参数已获得有效数据帧，故作为现有通信基线。

以上接线、电压与链路信息来自用户交接；本次未独立复测接线与电压。当前 MCU 基线查询见 `build/baseline/baseline_queries.json`。

## 型号资料与协议口径

| 来源 | 资料所述 | 证据范围 |
|---|---|---|
| 本地《M6 电机使用参考_20230523.pdf》资料口径（M0601C111） | 115200 bps；速度字段 `speed1raw=1rpm`；A0 特殊模式：末字节为模式值、无 CRC；资料电压 18 V | 适用于该 PDF 所述型号和接法。该组参数与当前 38400 RS485 交接链路不同，应分开记录。 |
| [Bittly M0603A 速度环](https://hub.bittly.cn/project/directdrive/m0603a/page/directive/5fd1d6b9-4ab1-4624-8683-7618d0b2ac48) | 10 字节帧；速度字段为大端有符号 int16；CRC-8/MAXIM；示例速度映射表含 `10` 对应 `1 rpm` | M0603A 候选协议。 |
| [EET M0603A 实作文章](https://www.eet-china.com/mp/a455650.html) | 描述 38400、10 字节、CRC-8；速度写入前乘 10；初始化先使能并等待 500 ms，再切速度模式 | 文章作者的 M0603A 实作经验；该文章也描述 LIN 转 UART 的接口。 |
| [DDTRobot 示例仓库](https://github.com/DDTRobot/motor-driver-examples) | `main` 分支目录与 README 列出 M0602C、M1502A | 仓库内容没有直接验证 M0603A。 |

Bittly 与 EET 的 M0603A 资料均采用每 rpm 10 个原始单位。本机实测 A0 08 应答 A1 01，查询模式 01。A0 02 应答 A1 02，查询模式 02。Bittly 模式页面给出示例参数 09，具体作用待核实。

## 候选帧与独立 CRC 计算

CRC 使用 Dallas/Maxim CRC-8，初值 `00`，反射多项式 `0x8C`，覆盖前 9 字节，结果放在第 10 字节。下列 CRC 为按该算法独立计算：

| 用途 | 候选帧（十六进制） | 说明 |
|---|---|---|
| M0603A 使能 | `01 A0 08 00 00 00 00 00 00 6F` | 操作码 A0，子命令 08。 |
| M0603A 速度模式 | `01 A0 02 00 00 00 00 00 00 E4` | 操作码 A0，子命令 02。 |
| 速度原始值 30 | `01 64 00 1E 00 00 00 00 00 18` | 两种候选协议分别对应 3 或 30 rpm。 |
| 速度原始值 10 | `01 64 00 0A 00 00 00 00 00 9F` | M0603A 候选尺度对应 1 rpm；当前电机未验证该换算。 |
| 查询模式 | `01 75 00 00 00 00 00 00 00 47` | 请求结构与 M0603A 页面一致。 |

固件仅允许原始值 ±10 或 ±30，100–500 ms，周期 10–20 ms。实测速度需结合位置变化与现场观察。

## 本机基线查询记录

根 Agent 于本轮从实际 MCU 基线读取 `m6_rx_len`、`m6_rx` 等变量；原始 GDB 记录保存在 `build/baseline/baseline_queries.json`。

- 电机 ID 查询 3 次：每次返回长度 10 字节，首字节均为 `01`，CRC 字节均为 `0F`、`BE`、`38`（各帧按 CRC-8/MAXIM 校验）。
- 模式查询 3 次：每次返回 `01 76 02 00 00 00 00 00 00 F8`，长度 10。该帧 CRC 正确；响应码 `76`、模式字段 `02` 与 M0603A 页面模式查询响应格式相符。
- 交接材料中早先的 `80 76 ... F8` 首字节异常曾在旧保留缓冲区出现；本轮重新执行的 3 次查询均为 `01`，记录在 baseline JSON。

当前读取结果证明这 3 次查询获得一致模式响应。它不验证使能命令、速度命令、速度单位、旋转方向或停止行为。

## 待验证项

1. 当前拆机电机与 M0601C111、M0603A 文档所述硬件版本的对应关系。
2. 当前控制链路实际采用 38400 RS485 帧的完整兼容范围。
3. 使能命令是否需要 500 ms 间隔，及其有效响应特征。
4. `A0 02` 与 `A0 09` 在当前电机上的模式含义差异。
5. 速度原始量的单位、符号、最低可运行值及实际 RPM 映射。
6. 停止、刹车、反转及反馈数据字段的实际行为和含义。

## 来源链接

- [Bittly M0603A 项目与串口接线页](https://hub.bittly.cn/project/directdrive/m0603a)
- [Bittly M0603A 速度环协议页](https://hub.bittly.cn/project/directdrive/m0603a/page/directive/5fd1d6b9-4ab1-4624-8683-7618d0b2ac48)
- [Bittly M0603A 模式切换页](https://hub.bittly.cn/project/directdrive/m0603a/page/directive/b3e911df-418d-430b-b40d-ac1905cfacff)
- [Bittly M0603A 获取模式页](https://hub.bittly.cn/project/directdrive/m0603a/page/directive/6a60c851-7035-477a-afc8-25461447068e)
- [EET M0603A 实作文章](https://www.eet-china.com/mp/a455650.html)
- [DDTRobot motor-driver-examples](https://github.com/DDTRobot/motor-driver-examples)
