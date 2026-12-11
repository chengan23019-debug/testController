# GD32F470 测功机上位机 (B/S 架构)

基于 FastAPI + WebSocket + 原生 HTML5 Canvas 开发的 B/S 架构测功机上位机。

## 启动方式

```powershell
cd HostComputer
uv run main.py
```

- **TCP 中心服务端**：默认监听 `0.0.0.0:8080`（供 GD32 下位机连接）
- **Web 监控界面**：浏览器访问 `http://127.0.0.1:8000`
- 支持命令行参数自定义端口：`uv run main.py --tcp-port 8080 --web-port 8000`

## 目录说明

- `main.py`：FastAPI 服务、REST API、15Hz 降频 WebSocket 广播
- `tcp_manager.py`：多台位 TCP 连接管理、500ms 心跳保活、环形缓冲与 CSV 录波导出
- `protocol.py`：二进制协议编解码与 CRC16-Modbus 校验
- `static/`：前端页面（`index.html`、`styles.css`、`app.js`）
- `dyno_server.py`：原始 CLI 命令行版本服务端（保留备用）

> 开发阶段临时功能（如 `50Hz(临时)` 按钮）说明见 [Temp_Dev_Notes.md](../Doc/Temp_Dev_Notes.md)。
