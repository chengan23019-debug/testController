"""
GD32F470 Dynamometer Host Computer - B/S Architecture Web Server.

Starts:
- TCP Center Server (default 0.0.0.0:8080) for GD32F470 nodes
- FastAPI HTTP + WebSocket Server (default 0.0.0.0:8000) for Browser UI
"""

from __future__ import annotations

import argparse
import asyncio
import json
from contextlib import asynccontextmanager
from pathlib import Path
from typing import Any

import uvicorn
from fastapi import FastAPI, HTTPException, Request, WebSocket, WebSocketDisconnect
from fastapi.responses import FileResponse, Response
from fastapi.staticfiles import StaticFiles
from pydantic import BaseModel, Field

from tcp_manager import DynoTcpManager
from mdns_service import DynoMdnsAdvertiser

BASE_DIR = Path(__file__).resolve().parent
STATIC_DIR = BASE_DIR / "static"

TCP_HOST = "0.0.0.0"
TCP_PORT = 8080


class ControlRequest(BaseModel):
    mode: int = Field(ge=0, le=5)
    target: float = 0.0
    ramp_ms: int = Field(default=200, ge=0, le=60000)
    min_speed_rpm: float = Field(default=300.0, ge=0.0)


class IoRequest(BaseModel):
    io_mask: int = Field(ge=0, le=255)


class PidRequest(BaseModel):
    loop_type: int = Field(ge=0, le=3)
    kp: float
    ki: float
    kd: float
    out_min: float = 0.0
    out_max: float = 3.3


class SafetyRequest(BaseModel):
    max_torque_nm: float = Field(gt=0)
    max_speed_rpm: float = Field(gt=0)
    max_current_a: float = Field(gt=0)
    max_temp_c: float = Field(gt=0)
    max_dac_limit: float = Field(ge=0.0, le=3.3)
    hb_timeout_ms: int = Field(ge=500, le=60000)


class SysCtrlRequest(BaseModel):
    action: int = Field(ge=1, le=11)  # 1=急停, 2=清故障, 3=去皮, 4=交流测量, 5=直流测量; 10/11 [TEMP DEV] 强制50Hz开关


class CalTorqueRequest(BaseModel):
    cal_mode: int = Field(ge=0, le=1)  # 0=标准扭矩两点标定, 1=直接设置torque_gain(N.m/mV)
    value: float


class DacRequest(BaseModel):
    channel: int = Field(default=1, ge=0, le=1)  # 0=DAC0_OUT0(PA4), 1=DAC0_OUT1(PA5)
    raw_value: int = Field(ge=0, le=4095)  # 12位原始码值 (0 ~ 4095)


class HeartbeatRequest(BaseModel):
    enabled: bool


class WebSocketHub:
    def __init__(self) -> None:
        self._clients: set[WebSocket] = set()

    async def connect(self, ws: WebSocket) -> None:
        await ws.accept()
        self._clients.add(ws)

    def disconnect(self, ws: WebSocket) -> None:
        self._clients.discard(ws)

    async def broadcast(self, payload: dict[str, Any]) -> None:
        if not self._clients:
            return
        text = json.dumps(payload, ensure_ascii=False)
        dead: list[WebSocket] = []
        for ws in list(self._clients):
            try:
                await ws.send_text(text)
            except Exception:
                dead.append(ws)
        for ws in dead:
            self._clients.discard(ws)


ws_hub = WebSocketHub()
event_queue: asyncio.Queue[dict[str, Any]] | None = None
main_loop: asyncio.AbstractEventLoop | None = None


def on_tcp_event(event: dict[str, Any]) -> None:
    if main_loop and event_queue:
        main_loop.call_soon_threadsafe(event_queue.put_nowait, event)


tcp_manager = DynoTcpManager(host=TCP_HOST, port=TCP_PORT, on_event=on_tcp_event)
mdns_advertiser = DynoMdnsAdvertiser(tcp_port=TCP_PORT)


async def _telemetry_broadcaster() -> None:
    """Push batched telemetry at ~15 Hz to keep browser UI smooth."""
    while True:
        await asyncio.sleep(1.0 / 15.0)
        batch = tcp_manager.drain_pending_telemetry()
        if batch:
            await ws_hub.broadcast({"type": "telemetry_batch", "stations": batch})


async def _event_broadcaster() -> None:
    """Push instant TCP events (connect/disconnect/register/ack/logs)."""
    assert event_queue is not None
    while True:
        event = await event_queue.get()
        await ws_hub.broadcast(event)


@asynccontextmanager
async def lifespan(_app: FastAPI):
    global event_queue, main_loop
    main_loop = asyncio.get_running_loop()
    event_queue = asyncio.Queue()
    tcp_manager.host = TCP_HOST
    tcp_manager.port = TCP_PORT
    tcp_manager.start()
    mdns_advertiser.tcp_port = TCP_PORT
    mdns_advertiser.start()

    t_task = asyncio.create_task(_telemetry_broadcaster())
    e_task = asyncio.create_task(_event_broadcaster())
    try:
        yield
    finally:
        t_task.cancel()
        e_task.cancel()
        mdns_advertiser.stop()
        tcp_manager.stop()


app = FastAPI(title="GD32F470 测功机上位机 (B/S)", version="2.0.0", lifespan=lifespan)

if STATIC_DIR.exists():
    app.mount("/static", StaticFiles(directory=str(STATIC_DIR)), name="static")


@app.get("/")
async def index():
    return FileResponse(STATIC_DIR / "index.html")


@app.get("/api/status")
async def get_status():
    return {
        "tcp_host": tcp_manager.host,
        "tcp_port": tcp_manager.port,
        "hb_enabled": tcp_manager.hb_enabled,
        "stations": tcp_manager.list_stations(),
    }


@app.post("/api/heartbeat")
async def set_heartbeat(req: HeartbeatRequest):
    tcp_manager.hb_enabled = req.enabled
    return {"ok": True, "hb_enabled": tcp_manager.hb_enabled}


@app.get("/api/stations/{key}/history")
async def get_history(key: str, limit: int = 1000):
    return {"key": key, "points": tcp_manager.get_history(key, limit=limit)}


def _handle_cmd_result(ok: bool, msg: str, seq: int) -> dict[str, Any]:
    if not ok:
        raise HTTPException(status_code=400, detail=msg)
    return {"ok": True, "message": msg, "seq": seq}


@app.post("/api/stations/{key}/control")
async def post_control(key: str, req: ControlRequest):
    ok, msg, seq = tcp_manager.send_control(key, req.mode, req.target, req.ramp_ms, req.min_speed_rpm)
    return _handle_cmd_result(ok, msg, seq)


@app.post("/api/stations/{key}/io")
async def post_io(key: str, req: IoRequest):
    ok, msg, seq = tcp_manager.send_io(key, req.io_mask)
    return _handle_cmd_result(ok, msg, seq)


@app.post("/api/stations/{key}/pid")
async def post_pid(key: str, req: PidRequest):
    ok, msg, seq = tcp_manager.send_pid(key, req.loop_type, req.kp, req.ki, req.kd, req.out_min, req.out_max)
    return _handle_cmd_result(ok, msg, seq)


@app.post("/api/stations/{key}/safety")
async def post_safety(key: str, req: SafetyRequest):
    ok, msg, seq = tcp_manager.send_safety(
        key,
        req.max_torque_nm,
        req.max_speed_rpm,
        req.max_current_a,
        req.max_temp_c,
        req.max_dac_limit,
        req.hb_timeout_ms,
    )
    return _handle_cmd_result(ok, msg, seq)


@app.post("/api/stations/{key}/sys")
async def post_sys(key: str, req: SysCtrlRequest):
    ok, msg, seq = tcp_manager.send_sys_ctrl(key, req.action)
    return _handle_cmd_result(ok, msg, seq)


@app.post("/api/stations/{key}/cal_torque")
async def post_cal_torque(key: str, req: CalTorqueRequest):
    if req.cal_mode == 0 and abs(req.value) < 1e-6:
        raise HTTPException(status_code=400, detail="标准扭矩不能为 0")
    if req.cal_mode == 1 and abs(req.value) < 1e-7:
        raise HTTPException(status_code=400, detail="torque_gain 不能为 0")
    ok, msg, seq = tcp_manager.send_cal_torque(key, req.cal_mode, req.value)
    return _handle_cmd_result(ok, msg, seq)


@app.post("/api/stations/{key}/dac")
async def post_dac(key: str, req: DacRequest):
    ok, msg, seq = tcp_manager.send_dac(key, req.channel, req.raw_value)
    return _handle_cmd_result(ok, msg, seq)


@app.post("/api/stations/{key}/ota")
async def post_ota(key: str, request: Request):
    fw_bytes = await request.body()
    ok, msg = tcp_manager.start_ota(key, fw_bytes)
    if not ok:
        raise HTTPException(status_code=400, detail=msg)
    return {"ok": True, "message": msg, "size": len(fw_bytes)}


@app.post("/api/stations/{key}/record/start")
async def record_start(key: str):
    if not tcp_manager.start_recording(key):
        raise HTTPException(status_code=404, detail="节点不存在")
    return {"ok": True, "recording": True}


@app.post("/api/stations/{key}/record/stop")
async def record_stop(key: str):
    count = tcp_manager.stop_recording(key)
    return {"ok": True, "recording": False, "count": count}


@app.get("/api/stations/{key}/record/download")
async def record_download(key: str):
    csv_data = tcp_manager.export_csv(key)
    if csv_data is None:
        raise HTTPException(status_code=404, detail="节点不存在")
    safe_name = key.replace(":", "_")
    return Response(
        content=csv_data.encode("utf-8-sig"),
        media_type="text/csv; charset=utf-8",
        headers={"Content-Disposition": f'attachment; filename="dyno_{safe_name}.csv"'},
    )


@app.websocket("/ws")
async def websocket_endpoint(ws: WebSocket):
    await ws_hub.connect(ws)
    try:
        await ws.send_text(
            json.dumps(
                {
                    "type": "init",
                    "tcp_port": tcp_manager.port,
                    "hb_enabled": tcp_manager.hb_enabled,
                    "stations": tcp_manager.list_stations(),
                },
                ensure_ascii=False,
            )
        )
        while True:
            await ws.receive_text()
    except WebSocketDisconnect:
        ws_hub.disconnect(ws)
    except Exception:
        ws_hub.disconnect(ws)


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="GD32F470 测功机 B/S 上位机")
    parser.add_argument("--tcp-host", default="0.0.0.0", help="TCP 服务端监听地址 (默认 0.0.0.0)")
    parser.add_argument("--tcp-port", type=int, default=8080, help="TCP 服务端监听端口 (默认 8080)")
    parser.add_argument("--web-host", default="0.0.0.0", help="Web 服务监听地址 (默认 0.0.0.0)")
    parser.add_argument("--web-port", type=int, default=8000, help="Web 服务监听端口 (默认 8000)")
    return parser.parse_args()


if __name__ == "__main__":
    args = parse_args()
    TCP_HOST = args.tcp_host
    TCP_PORT = args.tcp_port
    print(f"[*] 测功机 TCP 中心服务: {TCP_HOST}:{TCP_PORT}")
    print(f"[*] 测功机 Web 上位机界面: http://127.0.0.1:{args.web_port}")
    uvicorn.run(app, host=args.web_host, port=args.web_port, log_level="info")
