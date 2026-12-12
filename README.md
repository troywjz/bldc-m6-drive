# BLDC M6 Drive

## 阶段状态

2026-12-12 实机已完成 ST-Link 烧录校验、59 帧连续诊断和独立使能、速度模式测试。运动实测版占用 RAM 9616 B、Flash 39452 B，拆分版为 9616 B、39504 B。上电空闲，启动自检校验正负速度帧。A0 08 后模式为 01，A0 02 后模式为 02。实测与原始记录见 [调试记录](docs/debug_record.md)。

## 实机图片

![M6 电机与驱动器实物连接](docs/images/m6_drive_setup.jpg)

硬件资料索引见 [hardware](hardware/README.md)。

## 接线图

![STM32F103C8T6 开发板通过 SP3485 连接 M6 四线电机，电池单独供电并共地](docs/images/m6_wiring.svg)

[查看大图](docs/images/m6_wiring.svg) · [下载可编辑的 draw.io 源文件](docs/diagrams/m6_wiring.drawio)

开发板单独供电，模块 V 接开发板 3V3。**电池正极只接电机红线**。电池负极、电机黑线、模块 G 和开发板 GND 接在一起。图中按功能排列端子，实际接线请看模块丝印。

| 从哪里接 | 接到哪里 | 用途 |
|---|---|---|
| STM32 PA9 / USART1_TX | 模块 R（DI） | 发送 |
| STM32 PA10 / USART1_RX | 模块 T（RO） | 接收 |
| STM32 PA8 | 模块 EN（DE 与 /RE 共接） | 高电平发送，低电平接收 |
| STM32 3V3 | 模块 V | 逻辑供电 |
| STM32 GND | 模块 G | 公共地 |
| 电机黄线 | 模块 A | RS485 A |
| 电机白线 | 模块 B | RS485 B |
| 电机红线 | 电池正极（本次实测 16.5 V） | 动力供电 |
| 电机黑线 | 电池负极，与模块 G、开发板 GND 共地 | 动力回路 |

USART1 使用 38400 bps、8N1、半双工，电机 ID 为 1。详见[协议与实测记录](docs/protocol_evidence.md)。

## 自动调试

工程目录执行下列 PowerShell 命令。先退出 VS Code 调试，保持轮子静止。脚本复用 STM32Cube 插件工具。ELF、HEX、BIN 在 build/Debug，日志在 build/debug_logs，旧固件备份在 build/baseline。

```powershell
python scripts/m6_debug.py discover
python scripts/m6_debug.py build
python scripts/m6_debug.py flash
python scripts/m6_debug.py query id --repeat 10
python scripts/m6_debug.py query mode
python scripts/m6_debug.py query other
python scripts/m6_debug.py query version
python scripts/m6_debug.py snapshot
```

发送端按 TC 释放 PA8，收满十字节立即结束。邮箱 g_m6_debug_mailbox 先写 tx 和 tx_len，最后递增 seq，完成时 done_seq 与 seq 一致。只接受已核实的查询和 zero-speed。可用 `python scripts/m6_debug.py query raw --hex C86400000000000000DE` 输入十字节白名单帧。旧 m6_cmd 的 1、3、4、5、6 对应 ID、零给定、模式、其他信息、版本，2 已封锁。history 按 seq 排序查看，rx_count 单位是字节。

## 限时测试

先固定电机、轮子悬空，并在现场准备断电。静止时执行 `python scripts/m6_motion.py prepare`，依次核验 ID、状态、上电模式、使能、速度模式和零给定。分步调试可用 action enable 和 action speed-mode。两项写入均由固件先发送零给定。原始速度按大端有符号数编码，三轮空载位置变化支持每 10 个原始单位约 1 rpm，尚未做全量程标定。独立单次示例为：

```powershell
python scripts/m6_motion.py burst --raw 30 --duration-ms 500 --period-ms 20 --safety-confirmed
```

允许 ±10 和 ±30，时长 100–500 ms，周期 10–20 ms。为保留全程记录，脚本要求时长不超过 27 个发送周期，建议 20 ms 周期，32 条历史可容纳 25 次给定和前后检查。预检核对模式和零给定应答。运动期间禁止连接调试器、复位或烧录。异常时固件退出并尝试三次零给定。若持续转动或停止情况不明，立即切断动力电源。现场确认停止后再执行以下命令。

```powershell
python scripts/m6_motion.py ack-stopped --confirmed-stopped
python scripts/m6_motion.py result
python scripts/m6_debug.py snapshot
```

动作 state=2、result=1 表示流程成功。state=4 表示停止应答有异常，需人工切断动力排查。失能 09 为候选，禁止自动改 ID、保护阈值或永久参数。电流和位置环尚未实测。

## 实测范围

三次半秒测试的原始给定依次为 +30、+30、−30，位置分别变化 +818、+843、−651 计数。正向转动和停止经现场观察，反向由位置及速度反馈交叉核对。零给定仍处于速度模式，可能有保持力矩。实验性电流、位置和刹车只提供编码，未自动下发。

[协议层](Core/Src/m6_driver.c) 负责 CRC、给定及反馈，[收发层](Core/Src/rs485.c) 负责 USART1 与 PA8，[诊断层](Core/Src/m6_debug.c) 负责邮箱、时限与历史。三轮速度与停止的 [84 条原始事务](docs/motion_frames.json) 已保存。复位后 RAM 序号重置，测试后应及时导出。

## ST-Link 连接诊断

保持轮子静止，退出活动调试会话。先执行 `python scripts/m6_debug.py doctor --repeat 5`。该命令仅枚举 ST-Link 并核对实际固件版本。即使工具退出码为 0，缺失版本或出现 DEV_CONNECT_ERR、DEV_USB_COMM_ERR 也会判定失败。日志在 build/debug_logs 的 probe_version 文件中。

探头通过后执行 `python scripts/m6_debug.py doctor --target --repeat 3`。此步骤通过 SWD 热连接，以 950 kHz 请求读取芯片编号和 Flash 起始处的两个字，不执行烧录和复位。只有第二步失败时重点检查目标供电、共地与 SWD 接线。运动锁存在时两个步骤都拒绝运行。
