# 测功机开发阶段临时功能与硬件适配备忘录

本文档记录开发调试阶段的临时改动点及后续清理清单，确保量产/联调定型前可快速清理。

---

## 1. 临时功能：待机态强制 50Hz 推流开关（`[TEMP DEV]`）

### 背景说明
按协议设计，下位机在 `IDLE`（待机）态默认以 `2 Hz`（500 ms）上报遥测，仅在运行态（模式 `1~5`）切换为 `50 Hz`（20 ms）。为方便开发阶段在待机状态下观察传感器波形与实时性，临时增加了一个前端按钮和固件控制动作，允许在待机态强制开启 50Hz 上报。

### 涉及文件与位置（全局搜索 `[TEMP DEV]` 可定位全部改动）

#### 下位机（`User/`）
1. `User/app_protocol_binary.h`
   - 新增临时 `CMD_SYS_CTRL`（`0x14`）动作枚举：
     - `SYS_CTRL_DEV_FORCE_50HZ_ON`（`10U`）
     - `SYS_CTRL_DEV_FORCE_50HZ_OFF`（`11U`）
2. `User/app_dyno_global.h` / `User/app_dyno_global.c`
   - 新增变量 `g_dev_force_50hz` 及接口 `app_dyno_set_dev_force_50hz()`、`app_dyno_get_dev_force_50hz()`。
3. `User/app_protocol_binary.c`
   - 在 `CMD_SYS_CTRL` 分支中处理 `10U` / `11U` 动作。
4. `User/main.c`
   - `app_task_network()` 中推流间隔判定：
     `report_interval_ms = (app_dyno_is_active_mode() || app_dyno_get_dev_force_50hz()) ? 20U : 500U;`

#### 上位机（`HostComputer/`）
1. `HostComputer/main.py`
   - `SysCtrlRequest.action` 校验范围临时放宽至 `1 ~ 11`（正式版改回 `ge=1, le=3`）。
2. `HostComputer/static/index.html`
   - 顶部工具栏临时按钮 `#btnDevForce50Hz`（`50Hz(临时): 关/开`）。
3. `HostComputer/static/app.js`
   - `state.devForce50Hz` 状态及 `#btnDevForce50Hz` 点击事件。

### 后续移除步骤
1. 删除 `HostComputer/static/index.html` 中的 `#btnDevForce50Hz` 按钮及 `HostComputer/static/app.js` 中对应监听逻辑。
2. 将 `HostComputer/main.py` 中 `SysCtrlRequest.action` 改回 `Field(ge=1, le=3)`。
3. 在 `User/` 中搜索 `[TEMP DEV]`，移除 `SYS_CTRL_DEV_FORCE_50HZ_ON/OFF`、`g_dev_force_50hz` 相关函数，并将 `User/main.c` 恢复为 `app_dyno_is_active_mode() ? 20U : 500U;`。

---

## 2. 本次硬件与驱动适配记录

1. **主电源继电器 `K1` 引脚修正**（`User/bsp_io.h`、`User/bsp_io.c`）
   - 根据原理图，`RELAY_CTRL` 实际连接至 **`PE2`**（高电平有效，经与门 `U23` 与 `BUTTON` 相与后驱动 `Q3` 控制 `K1`）。
   - 已启用 `DYNO_IO_ENABLE_HW_PINS` 并绑定 `GPIOE / GPIO_PIN_2`；原占位 `PC0/PC2` 与 EXMC SDRAM 冲突，已做条件编译隔离。
2. **电参模块 JSY-MK-1031 波特率适配**（`User/bsp_jsy_mk1031.h`）
   - 默认波特率由 `19200U` 调整为出厂默认的 **`9600U`**，`JSY_MK1031_POLL_TIMEOUT_MS` 调整为 `80U`，`JSY_MK1031_SILENCE_MS` 调整为 `5U`。

---

## 3. 分支说明：`jsy1031_ina228`

* **基线分支**：基于 `jsy1031_cs1237`（commit `fd4903e`）切出。
* **架构变更**：
  1. **CS1237 独立化**：将 CS1237（扭矩 ADC）从 GD32F470 主控板上剥离，改为使用 **STM32G030** 独立开发采样小板，通过 **RS485** 与主控板通信上报扭矩数据。
  2. **新增 INA228**：在主控板上新增 **INA228**（I2C）高精度电压/电流/功率监测驱动。

