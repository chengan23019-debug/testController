(() => {
  "use strict";

  const MODE_NAMES = {
    0: "IDLE (待机)",
    1: "OPEN_LOOP (开环DAC)",
    2: "CONST_TORQUE (恒扭矩)",
    3: "CONST_SPEED (恒转速)",
    4: "CONST_PIN (恒输入功率)",
    5: "CONST_POUT (恒输出功率)",
  };

  const ELEC_TYPE_NAMES = {
    0: "离线",
    1: "AC (交流)",
    2: "DC (直流)",
  };

  const CHANNELS = [
    { key: "torque_nm", label: "扭矩 (N·m)", color: "#58a6ff", enabled: true },
    { key: "speed_rpm", label: "转速 (RPM)", color: "#3fb950", enabled: true },
    { key: "mech_power_w", label: "机械功率 (W)", color: "#d29922", enabled: true },
    { key: "elec_power", label: "电功率 (W)", color: "#f778ba", enabled: false },
    { key: "efficiency", label: "效率 (%)", color: "#a371f7", enabled: false },
    { key: "elec_voltage", label: "电压 (V)", color: "#79c0ff", enabled: false },
    { key: "elec_current", label: "电流 (A)", color: "#ffa657", enabled: false },
  ];

  const state = {
    ws: null,
    stations: {},
    selectedKey: "",
    hbEnabled: true,
    devForce50Hz: false,
    chartPaused: false,
    timeWindowSec: 30,
    buffers: {},
    hoverIdx: -1,
  };

  const $ = (id) => document.getElementById(id);

  function addLog(msg, level = "info") {
    const list = $("logList");
    const div = document.createElement("div");
    div.className = `log-item ${level}`;
    const ts = new Date().toLocaleTimeString();
    div.textContent = `[${ts}] ${msg}`;
    list.prepend(div);
    while (list.children.length > 150) {
      list.removeChild(list.lastChild);
    }
  }

  async function apiPost(url, body = {}) {
    try {
      const resp = await fetch(url, {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify(body),
      });
      const data = await resp.json();
      if (!resp.ok) {
        const errMsg = Array.isArray(data.detail)
          ? data.detail.map((d) => d.msg || JSON.stringify(d)).join("; ")
          : (typeof data.detail === "string" ? data.detail : JSON.stringify(data.detail || data));
        addLog(errMsg || "请求失败", "err");
        return null;
      }
      return data;
    } catch (err) {
      addLog(`网络异常: ${err.message}`, "err");
      return null;
    }
  }

  function getSelectedKey() {
    if (!state.selectedKey) {
      addLog("当前没有已连接的测功机节点", "warn");
      return null;
    }
    return state.selectedKey;
  }

  function formatStationLabel(s) {
    const idTag = s.station_id !== null && s.station_id !== undefined ? `台位#${s.station_id}` : "未注册";
    const connTag = s.connected ? "在线" : "离线";
    return `${idTag} (${s.addr}) [${connTag}]`;
  }

  function renderStationSelect() {
    const sel = $("stationSelect");
    const keys = Object.keys(state.stations);
    if (keys.length === 0) {
      sel.innerHTML = '<option value="">等待 GD32 上线...</option>';
      state.selectedKey = "";
      return;
    }

    if (!state.selectedKey || !state.stations[state.selectedKey]) {
      const onlineKey = keys.find((k) => state.stations[k].connected) || keys[0];
      state.selectedKey = onlineKey;
      loadHistory(onlineKey);
    }

    sel.innerHTML = "";
    for (const key of keys) {
      const opt = document.createElement("option");
      opt.value = key;
      opt.textContent = formatStationLabel(state.stations[key]);
      if (key === state.selectedKey) opt.selected = true;
      sel.appendChild(opt);
    }
  }

  async function loadHistory(key) {
    try {
      const resp = await fetch(`/api/stations/${encodeURIComponent(key)}/history?limit=1500`);
      if (!resp.ok) return;
      const data = await resp.json();
      state.buffers[key] = data.points || [];
    } catch (_) {}
  }

  function updateUIForSelected() {
    const s = state.stations[state.selectedKey];
    if (!s) {
      $("stConn").textContent = "未连接";
      $("alarmBanner").classList.add("hidden");
      return;
    }

    $("stConn").textContent = s.connected ? `在线 (${s.addr})` : `已断开 (${s.addr})`;
    $("stRate").textContent = `${s.fps} Hz / ${s.crc_errors} CRC`;
    $("stFw").textContent = s.fw_version ? `${s.fw_version} | ${s.uid.slice(0, 8)}...` : "等待注册帧";

    const btnRec = $("btnRecord");
    btnRec.textContent = s.recording ? `停止录波 (${s.recorded_count})` : "开始录波";
    btnRec.classList.toggle("btn-recording", !!s.recording);
    $("btnDownloadCsv").disabled = s.recorded_count === 0;

    const pt = s.latest;
    if (!pt) return;

    $("stMode").textContent = MODE_NAMES[pt.work_mode] || `未知(${pt.work_mode})`;
    $("stCtrlSrc").textContent = pt.ctrl_source_485 ? "RS-485 本地占用" : "以太网主控";
    $("stElecType").textContent = ELEC_TYPE_NAMES[pt.elec_type] || String(pt.elec_type);
    $("stPfFreq").textContent = `${pt.power_factor.toFixed(3)} / ${pt.elec_frequency.toFixed(2)} Hz`;

    $("valTorque").textContent = pt.torque_nm.toFixed(2);
    $("valSpeed").textContent = pt.speed_rpm.toFixed(1);
    $("valMechPwr").textContent = pt.mech_power_w.toFixed(1);
    $("valDac").textContent = pt.dac_voltage.toFixed(3);
    $("valElecV").textContent = pt.elec_voltage.toFixed(2);
    $("valElecI").textContent = pt.elec_current.toFixed(3);
    $("valElecPwr").textContent = pt.elec_power.toFixed(1);
    $("valEff").textContent = pt.efficiency.toFixed(1);

    const banner = $("alarmBanner");
    if (pt.alarms && pt.alarms.length > 0) {
      banner.textContent = `⚠ 触发保护告警: ${pt.alarms.join(" | ")} (请排除异常后点击「清故障」复位)`;
      banner.classList.remove("hidden", "warn");
    } else if (pt.ctrl_source_485) {
      banner.textContent = "ℹ 当前控制权被 RS-485 本地调试占用，以太网处于只读监控状态";
      banner.classList.remove("hidden");
      banner.classList.add("warn");
    } else {
      banner.classList.add("hidden");
    }
  }

  function setupChannelChips() {
    const wrap = $("channelToggles");
    wrap.innerHTML = "";
    CHANNELS.forEach((ch) => {
      const chip = document.createElement("div");
      chip.className = `ch-chip ${ch.enabled ? "active" : ""}`;
      chip.innerHTML = `<span class="ch-dot" style="background:${ch.color}"></span><span>${ch.label}</span>`;
      chip.addEventListener("click", () => {
        ch.enabled = !ch.enabled;
        chip.classList.toggle("active", ch.enabled);
      });
      wrap.appendChild(chip);
    });
  }

  function drawChart() {
    const canvas = $("waveCanvas");
    const rect = canvas.parentElement.getBoundingClientRect();
    const dpr = window.devicePixelRatio || 1;
    const w = Math.max(300, Math.floor(rect.width));
    const h = Math.max(200, Math.floor(rect.height));

    if (canvas.width !== w * dpr || canvas.height !== h * dpr) {
      canvas.width = w * dpr;
      canvas.height = h * dpr;
    }

    const ctx = canvas.getContext("2d");
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    ctx.clearRect(0, 0, w, h);

    const pad = { left: 16, right: 16, top: 18, bottom: 26 };
    const plotW = w - pad.left - pad.right;
    const plotH = h - pad.top - pad.bottom;

    // Grid
    ctx.strokeStyle = "#1d2430";
    ctx.lineWidth = 1;
    for (let i = 0; i <= 4; i++) {
      const y = pad.top + (plotH * i) / 4;
      ctx.beginPath();
      ctx.moveTo(pad.left, y);
      ctx.lineTo(pad.left + plotW, y);
      ctx.stroke();
    }

    const buf = state.buffers[state.selectedKey] || [];
    if (buf.length < 2) {
      ctx.fillStyle = "#8b949e";
      ctx.font = "13px sans-serif";
      ctx.fillText("等待遥测数据流...", pad.left + 10, pad.top + 24);
      requestAnimationFrame(drawChart);
      return;
    }

    const nowSec = buf[buf.length - 1].rx_time;
    const minTime = nowSec - state.timeWindowSec;
    const visible = buf.filter((p) => p.rx_time >= minTime);
    if (visible.length < 2) {
      requestAnimationFrame(drawChart);
      return;
    }

    const activeChannels = CHANNELS.filter((c) => c.enabled);
    activeChannels.forEach((ch, idx) => {
      let minV = Infinity;
      let maxV = -Infinity;
      for (const p of visible) {
        const v = p[ch.key];
        if (v < minV) minV = v;
        if (v > maxV) maxV = v;
      }
      if (minV === maxV) {
        minV -= 1;
        maxV += 1;
      } else {
        const margin = (maxV - minV) * 0.1;
        minV -= margin;
        maxV += margin;
      }

      ctx.strokeStyle = ch.color;
      ctx.lineWidth = 1.8;
      ctx.beginPath();
      visible.forEach((p, i) => {
        const x = pad.left + ((p.rx_time - minTime) / state.timeWindowSec) * plotW;
        const norm = (p[ch.key] - minV) / (maxV - minV);
        const y = pad.top + plotH - norm * plotH;
        if (i === 0) ctx.moveTo(x, y);
        else ctx.lineTo(x, y);
      });
      ctx.stroke();

      // Scale label
      ctx.fillStyle = ch.color;
      ctx.font = "11px monospace";
      const lastVal = visible[visible.length - 1][ch.key];
      ctx.fillText(`${ch.label.split(" ")[0]}: ${lastVal.toFixed(2)}`, pad.left + 8 + idx * 135, pad.top + 12);
    });

    // Time axis labels
    ctx.fillStyle = "#8b949e";
    ctx.font = "11px monospace";
    ctx.fillText(`-${state.timeWindowSec}s`, pad.left, h - 8);
    ctx.fillText("0s (Now)", w - pad.right - 52, h - 8);

    requestAnimationFrame(drawChart);
  }

  function connectWs() {
    const proto = location.protocol === "https:" ? "wss:" : "ws:";
    const ws = new WebSocket(`${proto}//${location.host}/ws`);
    state.ws = ws;

    ws.onopen = () => {
      $("wsDot").className = "brand-dot online";
      $("serverInfo").textContent = "WebSocket 实时通道已连接";
    };

    ws.onclose = () => {
      $("wsDot").className = "brand-dot offline";
      $("serverInfo").textContent = "WebSocket 已断开，2秒后重连...";
      setTimeout(connectWs, 2000);
    };

    ws.onmessage = (evt) => {
      const msg = JSON.parse(evt.data);

      if (msg.type === "init") {
        state.hbEnabled = msg.hb_enabled;
        $("hbLabel").textContent = state.hbEnabled ? "开启" : "关闭";
        $("serverInfo").textContent = `TCP :${msg.tcp_port} | WebSocket 已连接`;
        state.stations = {};
        for (const s of msg.stations) {
          state.stations[s.key] = s;
        }
        renderStationSelect();
        updateUIForSelected();
      } else if (msg.type === "telemetry_batch") {
        for (const [key, item] of Object.entries(msg.stations)) {
          state.stations[key] = item.summary;
          if (!state.chartPaused) {
            if (!state.buffers[key]) state.buffers[key] = [];
            const buf = state.buffers[key];
            buf.push(...item.points);
            if (buf.length > 3500) {
              buf.splice(0, buf.length - 3500);
            }
          }
        }
        updateUIForSelected();
      } else if (msg.type === "station_connected") {
        state.stations[msg.station.key] = msg.station;
        renderStationSelect();
        updateUIForSelected();
        addLog(`节点上线: ${msg.station.addr}`, "ok");
      } else if (msg.type === "station_registered") {
        state.stations[msg.station_key] = msg.station;
        renderStationSelect();
        updateUIForSelected();
        const r = msg.register;
        addLog(`注册成功: 台位#${r.station_id} | 固件 ${r.fw_version} | UID ${r.uid}`, "ok");
      } else if (msg.type === "station_disconnected") {
        if (state.stations[msg.station_key]) {
          state.stations[msg.station_key].connected = false;
        }
        renderStationSelect();
        updateUIForSelected();
        addLog(`节点断开: ${msg.station_key}`, "warn");
      } else if (msg.type === "ack") {
        const a = msg.ack;
        const ok = a.status_code === 0;
        addLog(
          `ACK Cmd=0x${a.reply_cmd_id.toString(16).toUpperCase().padStart(2, "0")} Seq=${a.reply_seq} -> ${a.status_text}`,
          ok ? "ok" : "err"
        );
      } else if (msg.type === "heartbeat_state") {
        state.hbEnabled = msg.enabled;
        $("hbLabel").textContent = state.hbEnabled ? "开启" : "关闭";
      } else if (msg.type === "record_state") {
        if (state.stations[msg.station_key]) {
          state.stations[msg.station_key].recording = msg.recording;
          updateUIForSelected();
        }
      } else if (msg.type === "log") {
        addLog(msg.message, msg.level === "warn" ? "warn" : "info");
      }
    };
  }

  function bindEvents() {
    $("stationSelect").addEventListener("change", (e) => {
      state.selectedKey = e.target.value;
      if (state.selectedKey) loadHistory(state.selectedKey);
      updateUIForSelected();
    });

    $("btnHeartbeat").addEventListener("click", async () => {
      await apiPost("/api/heartbeat", { enabled: !state.hbEnabled });
    });

    // [TEMP DEV] 临时开发调试按钮: 强制 50Hz 上报开关 (后续移除)
    $("btnDevForce50Hz").addEventListener("click", async () => {
      const key = getSelectedKey();
      if (!key) return;
      const next = !state.devForce50Hz;
      const res = await apiPost(`/api/stations/${encodeURIComponent(key)}/sys`, {
        action: next ? 10 : 11,
      });
      if (res) {
        state.devForce50Hz = next;
        $("force50HzLabel").textContent = next ? "开" : "关";
        $("btnDevForce50Hz").classList.toggle("btn-info", next);
        addLog(`[临时开发] 已下发强制 50Hz 上报: ${next ? "开启" : "关闭"}`, "info");
      }
    });

    $("btnRecord").addEventListener("click", async () => {
      const key = getSelectedKey();
      if (!key) return;
      const s = state.stations[key];
      if (s && s.recording) {
        const res = await apiPost(`/api/stations/${encodeURIComponent(key)}/record/stop`);
        if (res) addLog(`录波已停止，共采集 ${res.count} 条数据`, "ok");
      } else {
        const res = await apiPost(`/api/stations/${encodeURIComponent(key)}/record/start`);
        if (res) addLog("开始录波...", "ok");
      }
    });

    $("btnDownloadCsv").addEventListener("click", () => {
      const key = getSelectedKey();
      if (!key) return;
      window.open(`/api/stations/${encodeURIComponent(key)}/record/download`, "_blank");
    });

    $("btnEstop").addEventListener("click", async () => {
      const key = getSelectedKey();
      if (!key) return;
      const res = await apiPost(`/api/stations/${encodeURIComponent(key)}/sys`, { action: 1 });
      if (res) addLog("已下发软件急停 (E-STOP)", "err");
    });

    $("btnClearFault").addEventListener("click", async () => {
      const key = getSelectedKey();
      if (!key) return;
      const res = await apiPost(`/api/stations/${encodeURIComponent(key)}/sys`, { action: 2 });
      if (res) addLog(res.message, "info");
    });

    $("btnTare").addEventListener("click", async () => {
      const key = getSelectedKey();
      if (!key) return;
      const res = await apiPost(`/api/stations/${encodeURIComponent(key)}/sys`, { action: 3 });
      if (res) addLog("已下发扭矩去皮归零指令", "info");
    });

    $("btnIdle").addEventListener("click", async () => {
      const key = getSelectedKey();
      if (!key) return;
      const res = await apiPost(`/api/stations/${encodeURIComponent(key)}/control`, {
        mode: 0,
        target: 0,
        ramp_ms: 200,
        min_speed_rpm: 300,
      });
      if (res) addLog("已切换至 IDLE 待机模式", "info");
    });

    $("formControl").addEventListener("submit", async (e) => {
      e.preventDefault();
      const key = getSelectedKey();
      if (!key) return;
      const res = await apiPost(`/api/stations/${encodeURIComponent(key)}/control`, {
        mode: parseInt($("ctrlMode").value, 10),
        target: parseFloat($("ctrlTarget").value),
        ramp_ms: parseInt($("ctrlRamp").value, 10),
        min_speed_rpm: parseFloat($("ctrlMinSpeed").value || "300"),
      });
      if (res) addLog(res.message, "info");
    });

    $("btnApplyIo").addEventListener("click", async () => {
      const key = getSelectedKey();
      if (!key) return;
      const mask = ($("ioPower").checked ? 1 : 0) | ($("ioFan").checked ? 2 : 0);
      const res = await apiPost(`/api/stations/${encodeURIComponent(key)}/io`, { io_mask: mask });
      if (res) addLog(`已下发 I/O 掩码: 0x${mask.toString(16).toUpperCase()}`, "info");
    });

    $("formPid").addEventListener("submit", async (e) => {
      e.preventDefault();
      const key = getSelectedKey();
      if (!key) return;
      const res = await apiPost(`/api/stations/${encodeURIComponent(key)}/pid`, {
        loop_type: parseInt($("pidLoop").value, 10),
        kp: parseFloat($("pidKp").value),
        ki: parseFloat($("pidKi").value),
        kd: parseFloat($("pidKd").value),
        out_min: parseFloat($("pidOutMin").value),
        out_max: parseFloat($("pidOutMax").value),
      });
      if (res) addLog(res.message, "info");
    });

    $("formSafety").addEventListener("submit", async (e) => {
      e.preventDefault();
      const key = getSelectedKey();
      if (!key) return;
      const res = await apiPost(`/api/stations/${encodeURIComponent(key)}/safety`, {
        max_torque_nm: parseFloat($("safeTorque").value),
        max_speed_rpm: parseFloat($("safeSpeed").value),
        max_current_a: parseFloat($("safeCurr").value),
        max_temp_c: parseFloat($("safeTemp").value),
        max_dac_limit: parseFloat($("safeDac").value),
        hb_timeout_ms: parseInt($("safeHb").value, 10),
      });
      if (res) addLog(res.message, "info");
    });

    $("timeWindow").addEventListener("change", (e) => {
      state.timeWindowSec = parseInt(e.target.value, 10);
    });

    $("btnPauseChart").addEventListener("click", () => {
      state.chartPaused = !state.chartPaused;
      $("btnPauseChart").textContent = state.chartPaused ? "恢复波形" : "暂停波形";
    });

    $("btnClearChart").addEventListener("click", () => {
      if (state.selectedKey) state.buffers[state.selectedKey] = [];
    });

    $("btnClearLog").addEventListener("click", () => {
      $("logList").innerHTML = "";
    });

    document.querySelectorAll(".tab").forEach((btn) => {
      btn.addEventListener("click", () => {
        document.querySelectorAll(".tab").forEach((b) => b.classList.remove("active"));
        document.querySelectorAll(".tab-body").forEach((b) => b.classList.remove("active"));
        btn.classList.add("active");
        $(btn.dataset.tab).classList.add("active");
      });
    });
  }

  setupChannelChips();
  bindEvents();
  connectWs();
  requestAnimationFrame(drawChart);
})();
