# GD32F470 测功机以太网 OTA 升级系统说明与注意事项

本文档说明基于 **GD32F470ZGT6（1MB 片内 Flash）** 与 **LwIP + FastAPI 上位机** 实现的以太网 OTA（Over-The-Air）固件升级方案、操作流程及关键注意事项。

---

## 1. 片内 Flash 分区规划（1MB = `0x08000000 ~ 0x080FFFFF`）

| 区域 | 起始地址 ~ 结束地址 | 大小 | 扇区 | 用途说明 |
| :--- | :--- | :---: | :---: | :--- |
| **Bootloader** | `0x08000000 ~ 0x08007FFF` | 32 KB | Sector 0~1 | 上电校验 OTA 标志、搬运暂存区固件并跳转 App |
| **OTA 元数据区** | `0x08008000 ~ 0x0800BFFF` | 16 KB | Sector 2 | 存放 `ota_meta_t`（魔数、状态、固件大小、CRC32） |
| **保留区** | `0x0800C000 ~ 0x0800FFFF` | 16 KB | Sector 3 | 预留对齐 |
| **App 主程序区** | `0x08010000 ~ 0x0807FFFF` | 448 KB | Sector 4~7 | 测功机主控程序（FreeRTOS + LwIP + 传感器/控制） |
| **OTA 暂存区** | `0x08080000 ~ 0x080BFFFF` | 256 KB | Sector 8~9 | 接收以太网下发的 `.bin` 新固件并做整包 CRC32 校验 |
| **配置 A/B 备份区** | `0x080C0000 ~ 0x080FFFFF` | 256 KB | Sector 10~11 | 台位号、IP、扭矩去皮/标定等持久化参数（OTA 期间不动） |

---

## 2. 涉及的核心文件

### 下位机与工程配置
- **Bootloader**：[Bootloader/main.c](file:///d:/code/testController/testController/test_v2/Bootloader/main.c)、[Project/Bootloader.uvprojx](file:///d:/code/testController/testController/test_v2/Project/Bootloader.uvprojx)
- **App OTA 模块**：[User/app_ota.h](file:///d:/code/testController/testController/test_v2/User/app_ota.h)、[User/app_ota.c](file:///d:/code/testController/testController/test_v2/User/app_ota.c)
- **协议扩展**：[User/app_protocol_binary.h](file:///d:/code/testController/testController/test_v2/User/app_protocol_binary.h)、[User/app_protocol_binary.c](file:///d:/code/testController/testController/test_v2/User/app_protocol_binary.c)
- **App 入口与调度**：[User/main.c](file:///d:/code/testController/testController/test_v2/User/main.c)（重映射 `VTOR` 至 `0x08010000`、轮询 `app_ota_poll_reboot()`）
- **App Keil 工程**：[Project/GD32f450.uvprojx](file:///d:/code/testController/testController/test_v2/Project/GD32f450.uvprojx)（`IROM = 0x08010000`，编译后自动生成 `GD32f450.bin`）

### 上位机
- **协议打包**：[HostComputer/protocol.py](file:///d:/code/testController/testController/test_v2/HostComputer/protocol.py)（`CMD_OTA_BEGIN=0x20`、`CMD_OTA_DATA=0x21`、`CMD_OTA_END=0x22`）
- **分片传输与 ACK 同步**：[HostComputer/tcp_manager.py](file:///d:/code/testController/testController/test_v2/HostComputer/tcp_manager.py)（512B/片 + 逐帧等待 `CMD_ACK` + WebSocket 进度推送）
- **Web 接口与前端**：[HostComputer/main.py](file:///d:/code/testController/testController/test_v2/HostComputer/main.py)（`POST /api/stations/{key}/ota`）、[HostComputer/static/index.html](file:///d:/code/testController/testController/test_v2/HostComputer/static/index.html)、[HostComputer/static/app.js](file:///d:/code/testController/testController/test_v2/HostComputer/static/app.js)

---

## 3. OTA 升级工作流程

1. **开始（`CMD_OTA_BEGIN 0x20`）**：上位机发送固件总字节数与整包 IEEE CRC32；下位机检查处于 `IDLE` 待机态且大小 `<= 256 KB` 后，擦除暂存区（Sector 8/9）并回复 ACK。
2. **分片写入（`CMD_OTA_DATA 0x21`）**：上位机以每片 **512 字节**按顺序发送，下位机逐字写入 `0x08080000 + offset` 并回复 ACK。
3. **校验与复位（`CMD_OTA_END 0x22`）**：下位机对暂存区全量固件重算 CRC32，一致后向 `0x08008000` 写入 `OTA_STATE_PENDING` 标志，回复 ACK 后延迟 150ms 调用 `NVIC_SystemReset()`。
4. **Bootloader 搬运与启动**：重启后 Bootloader 检测到 `OTA_STATE_PENDING`，再次校验暂存区 CRC32，擦除 App 区（Sector 4~7）并搬运新固件，二次校验通过后将标志改为 `OTA_STATE_DONE` 并跳转至 `0x08010000` 运行新固件。

---

## 4. 关键注意事项（必读）

### ① 首次 Keil 烧录顺序与擦除方式
- 首次使用（或更换新主板）必须先打开 [Bootloader.uvprojx](file:///d:/code/testController/testController/test_v2/Project/Bootloader.uvprojx) 烧录到 `0x08000000`，再打开 [GD32f450.uvprojx](file:///d:/code/testController/testController/test_v2/Project/GD32f450.uvprojx) 烧录到 `0x08010000`。
- 在 Keil **Options for Target -> Debug -> Settings -> Flash Download** 中，擦除模式必须选择 **Erase Sectors（扇区擦除）**，**严禁选择 Erase Full Chip（全片擦除）**，否则下载 App 时会把 Bootloader 一并擦掉。

### ② Keil 工程链接地址必须使用 Target 配置
- 在 [GD32f450.uvprojx](file:///d:/code/testController/testController/test_v2/Project/GD32f450.uvprojx) 的 **Linker** 选项卡中，必须保持勾选 **Use Memory Layout from Target Dialog**（`<umfTarg>1</umfTarg>`），确保链接器按 `0x08010000` 生成向量表和代码段。
- 若关闭该选项，链接器会回退到 `0x08000000`，导致烧录 App 时覆盖 Bootloader 且 `SysTick` 中断跑飞。

### ③ App 中断向量表偏移（`VTOR`）
- `system_gd32f4xx.c` 中的 `SystemInit()` 默认会将 `VTOR` 重置为 `0x00`（即 `0x08000000`）。
- 因此 [User/main.c](file:///d:/code/testController/testController/test_v2/User/main.c) 入口第一行必须调用 `nvic_vector_table_set(NVIC_VECTTAB_FLASH, OTA_APP_ADDR - 0x08000000U);`，将向量表重新指向 `0x08010000`，否则首个外设或 `SysTick` 中断就会死机。

### ④ Bootloader 跳转栈顶地址校验范围
- GD32F470ZGT6 拥有 448KB 连续 SRAM（`0x20000000 ~ 0x20070000`），由于工程启用了 FreeRTOS 64KB 堆与 LwIP 缓冲，App 栈顶 `__initial_sp` 通常会高于 128KB（`0x20020000`）。
- [Bootloader/main.c](file:///d:/code/testController/testController/test_v2/Bootloader/main.c) 中必须使用区间判断 `app_sp >= 0x20000000U && app_sp <= 0x20070000U`，不能套用网上常见的 `(app_sp & 0x2FFE0000U) == 0x20000000U`（该掩码仅允许 128KB SRAM）。

### ⑤ 升级前必须处于待机（`IDLE`）模式
- 为防止电机带载运行过程中擦写 Flash 引起控制中断或复位危险，`app_ota_begin()` 会强制检查 `app_dyno_is_active_mode()`。
- 若测功机处于开环、恒扭矩、恒转速或恒功率模式，下位机将拒绝 `CMD_OTA_BEGIN`；请先点击 **一键待机 (IDLE)** 再发起 OTA。

### ⑥ 固件文件格式与大小上限
- 上位机「OTA 升级」页必须选择 Keil 编译后自动生成的二进制文件 **[Project/Objects/GD32f450.bin](file:///d:/code/testController/testController/test_v2/Project/Objects/GD32f450.bin)**，**不能选择 `.hex` 或 `.axf`**。
- 受限于 Sector 8~9 暂存区容量，单次 OTA 固件大小不得超过 **256 KB**（当前固件约 65 KB，余量充足）。

### ⑦ 擦除期间看门狗（FWDGT）与断电保护
- 下位机开启了约 2 秒超时的独立看门狗（FWDGT），而擦除 128KB Flash 扇区耗时较长，[app_ota.c](file:///d:/code/testController/testController/test_v2/User/app_ota.c) 在擦除扇区前后已加入 `fwdgt_counter_reload()` 喂狗。
- 固件传输或校验失败时，原 App 完好无损，设备仍可正常运行；仅在 Bootloader 将暂存区搬运到 App 区的数秒内需保持不断电（即使该阶段意外断电，因暂存区固件与 `OTA_STATE_PENDING` 标志仍在，重新上电后 Bootloader 仍会继续完成搬运）。
