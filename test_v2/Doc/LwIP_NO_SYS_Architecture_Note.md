# LwIP 网络线程模型选型备注（方案 B：`NO_SYS = 1` Raw API）

## 1. 背景说明

[code_artifact.md](file:///d:/code/testController/testController/test_v2/code_artifact.md) 第 3 章原规划将以太网收发拆分为两个独立任务：
- `Task_NetRx`（阻塞 Socket `recv()` 接收与指令解析）
- `Task_NetTx`（50Hz/2Hz 动态推流），并通过发送互斥锁（Mutex）共享同一 TCP 连接。

在实际工程落地（[lwipopts.h](file:///d:/code/testController/testController/test_v2/User/lwip_port/lwipopts.h)）中，当前代码库采用的是 **`NO_SYS = 1`（Raw API / 回调模式）**。经评估，本次重构明确采用 **方案 B（保留 `NO_SYS = 1` 单网络任务 `Task_Net`）**。

---

## 2. 方案 B 的核心实现方式

在 [main.c](file:///d:/code/testController/testController/test_v2/User/main.c) 的 `app_task_network`（`Task_Net`，优先级 4）中统一运行 LwIP 核心与 TCP 客户端状态机：
1. **非阻塞收包与解析**：通过 `lwip_demo_poll()` 驱动以太网接收与 LwIP 协议栈定时器；收到 TCP 报文后在 `app_tcp_client_recv()` 回调中逐字节喂入 `proto_bin_parse_byte()` 状态机，解析出完整命令帧后立即组装 `CMD_ACK` 并调用 `tcp_write` + `tcp_output` 原路应答。
2. **动态调频推流**：在同一个 `Task_Net` 循环中根据 `app_dyno_is_active_mode()` 动态切换上报周期（运行态 `20 ms / 50 Hz`，待机态 `500 ms / 2 Hz`），调用 `tcp_client_send_telemetry()` 从全局数据池临界区拷贝 `48 Bytes` 遥测快照并封装为 `56 Bytes` 二进制帧发送。
3. **自动重连与首帧注册**：断线后在 `tcp_client_app_poll()` 中按指数退避（`1s -> 2s -> 4s -> 8s`）自动重连，建连成功回调 `app_tcp_client_connected()` 内立即禁用 Nagle 算法（`tcp_nagle_disable`）并发送 `CMD_REGISTER (0x03)` 注册包。

---

## 3. 为什么选择方案 B（工程优势）

1. **严格单线程访问 LwIP 内核，零互斥锁开销**：LwIP 的 `struct tcp_pcb` 在 `NO_SYS = 1` 下仅被 `Task_Net` 单任务访问，既不需要 `sys_arch` 邮箱/信号量适配层，也无需在 `Rx` 与 `Tx` 之间引入发送 Mutex，彻底杜绝跨线程操作 `tcp_pcb` 引发的内存踩踏或死锁风险。
2. **更低的 RAM 与任务切换开销**：省去 `tcpip_thread` 与 Socket/Netconn 缓冲队列，节省约 `8~16 KB` FreeRTOS 堆空间，同时 `160 Hz` `Task_Control` 与 `50 Hz` `Task_SafetyMonitor` 的实时性不受网络线程锁竞争影响。
3. **满足 `50 Hz` 推流与低延迟应答需求**：`Task_Net` 空闲周期为 `2 ms`（突发模式 `1 ms`），配合 `TF_NODELAY`（禁用 Nagle），完全满足 `50 Hz`（`20 ms`）遥测推流与毫秒级指令 ACK 响应。

---

## 4. 后续若需升级为方案 A（Socket 双任务）的迁移条件

若未来业务需要支持**多路并发 TCP 连接**或**阻塞式大文件 OTA/IAP 传输**，可按以下步骤迁移至方案 A：
1. 在 `lwipopts.h` 中将 `NO_SYS` 设为 `0`，开启 `LWIP_NETCONN = 1` 与 `LWIP_SOCKET = 1`。
2. 补齐 `lwip_port/sys_arch.c`（基于 FreeRTOS 信号量/队列/线程的 LwIP OS 封装层）。
3. 将 `tcp_client_app.c` 从 `tcp_new/tcp_write` Raw API 迁移为 `lwip_socket/lwip_recv/lwip_send`，并引入发送 Mutex 保护 `Task_NetRx` 与 `Task_NetTx` 对同一 `sock_fd` 的并发写入。
