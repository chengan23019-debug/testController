# 测功机上位机与下位机以太网通信对接协议说明书 (V2.0)

本文档面向 **上位机（PC 软件）开发**，严格对应下位机固件 [app_protocol_binary.h](file:///d:/code/testController/testController/test_v2/User/app_protocol_binary.h)、[app_dyno_global.h](file:///d:/code/testController/testController/test_v2/User/app_dyno_global.h) 与参考服务端 [dyno_server.py](file:///d:/code/testController/testController/test_v2/dyno_server.py) 的实际字节流实现。

---

## 1. 传输层与连接拓扑

| 项目 | 规范 |
| :--- | :--- |
| **网络角色** | **上位机作 TCP Server**（默认监听端口 `8080`），**下位机作 TCP Client** 主动建连 |
| **集群能力** | 单局域网支持最多 50 台下位机并发连接（每台通过 `CMD_REGISTER` 上报唯一 `station_id` 与 96-bit MCU UID） |
| **Socket 选项** | 建议上位机开启 `TCP_NODELAY = 1`（下位机已禁用 Nagle 算法，配合使用可消除 40~200ms 推流抖动） |
| **字节序** | 统一采用 **小端序（Little-Endian）**，紧凑 1 字节对齐（`#pragma pack(1)`） |
| **重连机制** | 下位机断线后按 `1s -> 2s -> 4s -> 8s` 指数退避自动重连；上位机检测到重复台位号重连时应替换旧连接句柄 |

---

## 2. 通用二进制帧格式

所有上下行数据包固定开销为 **$8\text{ Bytes}$**：

| 偏移 | 字段 | 长度 | 类型 | 说明 |
| :--- | :--- | :--- | :--- | :--- |
| `0` | `Header[0]` | 1 B | `uint8_t` | 固定 `0xAA` |
| `1` | `Header[1]` | 1 B | `uint8_t` | 固定 `0x55`（对应 `uint16_t 0x55AA` 小端序） |
| `2..3` | `Length` | 2 B | `uint16_t` | `Payload` 字节数 $N$（小端序，`0 <= N <= 256`） |
| `4` | `CmdID` | 1 B | `uint8_t` | 指令字枚举 |
| `5` | `Seq` | 1 B | `uint8_t` | 帧序号 `0 ~ 255` 循环递增 |
| `6..6+N-1` | `Payload` | $N$ B | `uint8_t[]` | 业务数据载荷（可为 0 字节） |
| `6+N..7+N` | `CRC16` | 2 B | `uint16_t` | **CRC-16/Modbus**（小端序：低字节在前），校验范围：`Header[0]` 至 `Payload` 末尾 |

### CRC-16/Modbus 参考算法（Python / C 通用）
- 初值：`0xFFFF`，多项式：`0xA001`（反向 `0x8005`），结果不取反，发送时低字节在前、高字节在后。

---

## 3. 指令集总览

| `CmdID` | 方向 | 名称 | Payload 长度 | 是否回 ACK | 说明 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `0x01` | PC $\rightarrow$ MCU | `CMD_HEARTBEAT` | 0 B | 否 | 下行心跳，建议每 **500 ms** 发送一次 |
| `0x02` | MCU $\rightarrow$ PC | `CMD_DATA_REPORT` | 48 B | 否 | 实时遥测（运行态 **50 Hz** / 待机态 **2 Hz**） |
| `0x03` | MCU $\rightarrow$ PC | `CMD_REGISTER` | 15 B | 否 | TCP 建连成功首帧主动上报 |
| `0x10` | PC $\rightarrow$ MCU | `CMD_SET_CONTROL` | 11 B | 是 (`0x80`) | 设置控制模式、目标值、斜坡时间、失速转速下限 |
| `0x11` | PC $\rightarrow$ MCU | `CMD_SET_IO` | 1 B | 是 (`0x80`) | 按掩码控制工具主电源与散热风扇继电器 |
| `0x12` | PC $\rightarrow$ MCU | `CMD_SET_PID` | 21 B | 是 (`0x80`) | 动态下发指定环路 PID 参数与输出限幅 |
| `0x13` | PC $\rightarrow$ MCU | `CMD_SET_SAFETY` | 22 B | 是 (`0x80`) | 动态下发安全红线与心跳超时时间 |
| `0x14` | PC $\rightarrow$ MCU | `CMD_SYS_CTRL` | 1 B | 是 (`0x80`) | 软件急停 / 清除故障锁存 / 扭矩零点去皮 |
| `0x80` | MCU $\rightarrow$ PC | `CMD_ACK` | 3 B | — | 通用指令应答 |

---

## 4. 上行报文格式（MCU $\rightarrow$ PC）

### 4.1 建连注册帧 `CMD_REGISTER (0x03)` — 15 Bytes

TCP 建连成功后由下位机立即发送第一帧，总帧长 $23\text{ B}$。

| 偏移 | 字段 | 类型 | 说明 |
| :--- | :--- | :--- | :--- |
| `0` | `station_id` | `uint8_t` | 硬件台位号（1 ~ 50） |
| `1..12` | `mcu_uid[3]` | `uint32_t[3]` | GD32 芯片 96-bit 全球唯一 ID |
| `13..14` | `fw_version` | `uint16_t` | 固件版本（如 `0x0200` 表示 `V2.00`） |

*Python 解包*：`struct.unpack("<BIIIH", payload)`

### 4.2 实时遥测帧 `CMD_DATA_REPORT (0x02)` — 48 Bytes

总帧长 **$56\text{ Bytes}$**。`work_mode != 0` 时以 `50 Hz`（`20 ms`）推流；`work_mode == 0`（待机）时自动降频为 `2 Hz`（`500 ms`）。

| 偏移 | 字段 | 类型 | 单位/说明 |
| :--- | :--- | :--- | :--- |
| `0..3` | `timestamp_ms` | `uint32_t` | 下位机系统毫秒时间戳 |
| `4` | `work_mode` | `uint8_t` | `0`:待机, `1`:开环, `2`:恒扭, `3`:恒速, `4`:恒 $P_{in}$, `5`:恒 $P_{out}$ |
| `5` | `alarm_flags` | `uint8_t` | 报警位掩码（见第 6 节） |
| `6` | `elec_type` | `uint8_t` | `0`:电参离线, `1`:交流(AC), `2`:直流(DC) |
| `7` | `io_status` | `uint8_t` | `Bit0`:工具主电源, `Bit1`:散热风扇, `Bit7`:控制权(`0:ETH / 1:485`) |
| `8..11` | `torque_nm` | `float` | 实时扭矩（$\text{N}\cdot\text{m}$） |
| `12..15` | `speed_rpm` | `float` | 实时转速（$\text{RPM}$） |
| `16..19` | `mech_power_w` | `float` | 机械输出功率（$\text{W}$） |
| `20..23` | `dac_voltage` | `float` | 当前 DAC 输出电压（$\text{V}$） |
| `24..27` | `elec_voltage` | `float` | 输入电压（$\text{V}$） |
| `28..31` | `elec_current` | `float` | 输入电流（$\text{A}$） |
| `32..35` | `elec_power` | `float` | 输入有功功率（$\text{W}$） |
| `36..39` | `power_factor` | `float` | 功率因数（`-1.0 ~ 1.0`） |
| `40..43` | `elec_frequency` | `float` | 交流频率（$\text{Hz}$） |
| `44..47` | `efficiency` | `float` | 整机效率（$\%$，`0 ~ 100`） |

*Python 解包*：`struct.unpack("<IBBBBffffffffff", payload)`

### 4.3 通用应答帧 `CMD_ACK (0x80)` — 3 Bytes

| 偏移 | 字段 | 类型 | 说明 |
| :--- | :--- | :--- | :--- |
| `0` | `reply_cmd_id` | `uint8_t` | 被应答的原指令字 |
| `1` | `reply_seq` | `uint8_t` | 被应答的原帧序号 `Seq` |
| `2` | `status_code` | `uint8_t` | `0`:成功, `1`:参数非法, `2`:故障锁存中, `3`:控制权被485占用, `4`:未知指令 |

---

## 5. 下行指令格式（PC $\rightarrow$ MCU）

### 5.1 下行心跳 `CMD_HEARTBEAT (0x01)` — 0 Bytes

* **发送周期**：建议每 `500 ms` 发送一次（无载荷，下位机不回 ACK）。
* **超时规则**：当设备处于活跃态（`work_mode != 0` 或 `Bit0` 主电源闭合）时，若超过 `hb_timeout_ms`（默认 `1500 ms`）未收到任何合法以太网帧，下位机将触发 `HB_TIMEOUT` 急停并锁存故障。

### 5.2 控制指令 `CMD_SET_CONTROL (0x10)` — 11 Bytes

| 偏移 | 字段 | 类型 | 说明 |
| :--- | :--- | :--- | :--- |
| `0` | `work_mode` | `uint8_t` | `0`:待机, `1`:开环(V), `2`:恒扭(N·m), `3`:恒速(RPM), `4`:恒 $P_{in}$(W), `5`:恒 $P_{out}$(W) |
| `1..4` | `target_value` | `float` | 目标设定值（单位随 `work_mode` 变化） |
| `5..6` | `ramp_ms` | `uint16_t` | 目标斜坡过渡时间（$\text{ms}$，`0` 表示无斜坡立即切换） |
| `7..10` | `min_speed_rpm` | `float` | **仅模式 `5`（恒 $P_{out}$）有效**：最低允许转速下限（低于此值触发 `STALL` 失速急停） |

*Python 打包*：`struct.pack("<BfHf", work_mode, target_value, ramp_ms, min_speed_rpm)`

### 5.3 I/O 控制 `CMD_SET_IO (0x11)` — 1 Byte

| 偏移 | 字段 | 类型 | 说明 |
| :--- | :--- | :--- | :--- |
| `0` | `io_mask` | `uint8_t` | `Bit0`: 工具主电源继电器 (`1`:吸合, `0`:断开)；`Bit1`: 散热风扇继电器 |

> **安全约束**：处于故障锁存状态时，禁止开启 `Bit0`（返回状态码 `2`）。

### 5.4 PID 参数配置 `CMD_SET_PID (0x12)` — 21 Bytes

| 偏移 | 字段 | 类型 | 说明 |
| :--- | :--- | :--- | :--- |
| `0` | `loop_type` | `uint8_t` | `0`:恒扭矩环, `1`:恒转速环, `2`:恒 $P_{in}$ 外环(输出目标扭矩), `3`:恒 $P_{out}$ 环 |
| `1..4` | `kp` | `float` | 比例系数 |
| `5..8` | `ki` | `float` | 积分系数 |
| `9..12` | `kd` | `float` | 微分系数 |
| `13..16` | `out_min` | `float` | 输出下限（内环一般为 `0.0` V） |
| `17..20` | `out_max` | `float` | 输出上限（内环不超过 `3.3` V；外环 `loop=2` 为最大允许扭矩 N·m） |

### 5.5 安全红线配置 `CMD_SET_SAFETY (0x13)` — 22 Bytes

| 偏移 | 字段 | 类型 | 默认值 | 说明 |
| :--- | :--- | :--- | :--- | :--- |
| `0..3` | `max_torque_nm` | `float` | `100.0` | 过扭红线（$\text{N}\cdot\text{m}$） |
| `4..7` | `max_speed_rpm` | `float` | `30000.0` | 超速红线（$\text{RPM}$） |
| `8..11` | `max_current_a` | `float` | `30.0` | 过流红线（$\text{A}$） |
| `12..15` | `max_temp_c` | `float` | `100.0` | 热电偶过温红线（$^\circ\text{C}$） |
| `16..19` | `max_dac_limit` | `float` | `3.3` | DAC 硬件输出安全上限（$\text{V}$） |
| `20..21` | `hb_timeout_ms` | `uint16_t` | `1500` | 心跳超时阈值（$\text{ms}$，最小 `200`） |

### 5.6 系统控制动作 `CMD_SYS_CTRL (0x14)` — 1 Byte

| 偏移 | 字段 | 类型 | 说明 |
| :--- | :--- | :--- | :--- |
| `0` | `action` | `uint8_t` | `1`: 软件急停（切电源、DAC归零、进入故障锁存）<br>`2`: 清除故障锁存（硬件急停未按下时生效）<br>`3`: 扭矩传感器零点去皮并保存至片内 Flash |

---

## 6. 报警位掩码（`alarm_flags`）与上位机联调建议

| Bit | 掩码值 | 名称 | 触发含义 |
| :--- | :--- | :--- | :--- |
| `Bit0` | `0x01` | `HB_TIMEOUT` | 运行态以太网心跳超时（触发故障锁存） |
| `Bit1` | `0x02` | `OVER_TORQUE` | 连续 3 次采样超最大扭矩（触发故障锁存） |
| `Bit2` | `0x04` | `OVER_SPEED` | 连续 3 次采样超最大转速（触发故障锁存） |
| `Bit3` | `0x08` | `OVER_CURRENT` | 连续 3 次采样超最大电流（触发故障锁存） |
| `Bit4` | `0x10` | `STALL` | 恒 $P_{out}$ 模式下转速跌破 `min_speed_rpm`（触发故障锁存） |
| `Bit5` | `0x20` | `ESTOP` | 软件急停或硬件急停按钮触发（触发故障锁存） |
| `Bit6` | `0x40` | `OVER_TEMP` | 热电偶通道超温（触发故障锁存） |
| `Bit7` | `0x80` | `ELEC_OFFLINE` | JSY-MK-1031 电参模块离线告警（不锁存，恢复在线自动清除） |

### 上位机标准操作流程示例
1. **上线建连**：TCP Server 接收连接，读取 `CMD_REGISTER (0x03)` 获取 `station_id` 与设备绑定；开启每 `500 ms` 一次 `CMD_HEARTBEAT (0x01)`。
2. **启动测试前**：若 `alarm_flags != 0` 且处于锁存态，先发送 `CMD_SYS_CTRL(action=2)` 清除故障；必要时在空载下发送 `CMD_SYS_CTRL(action=3)` 扭矩去皮。
3. **下发试验步**：先发 `CMD_SET_SAFETY`（可选），再发 `CMD_SET_IO(0x03)` 打开风扇与工具电源，最后按配方周期下发 `CMD_SET_CONTROL`（切换模式/目标/斜坡）。
4. **正常停机**：先发 `CMD_SET_CONTROL(mode=0)` 卸荷，待转速归零后发 `CMD_SET_IO(0x02)` 断开主电源并保留风扇散热。
