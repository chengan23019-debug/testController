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
    { key: "torque_nm", label: "扭矩 (N·m)", axisLabel: "扭矩N·m", side: "right", color: "#58a6ff", enabled: true, decimals: 4 },
    { key: "speed_rpm", label: "转速 (RPM)", axisLabel: "转速RPM", side: "right", color: "#3fb950", enabled: true, decimals: 1, minSpan: 2.0 },
    { key: "mech_power_w", label: "机械功率 (W)", axisLabel: "输出W", side: "right", color: "#d29922", enabled: true },
    { key: "elec_power", label: "电功率 (W)", axisLabel: "电功W", side: "left", color: "#f778ba", enabled: false },
    { key: "efficiency", label: "效率 (%)", axisLabel: "效率%", side: "right", color: "#a371f7", enabled: false },
    { key: "elec_voltage", label: "电压 (V)", axisLabel: "电压V", side: "left", color: "#79c0ff", enabled: true },
    { key: "elec_current", label: "电流 (A)", axisLabel: "电流A", side: "left", color: "#ffa657", enabled: true },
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
    ioDirty: false,
    ioSyncedKey: "",
    lastReportedIoMask: null,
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
    $("stPfFreq").textContent =
      pt.elec_type === 2
        ? "直流 (无 PF / 0 Hz)"
        : `${pt.power_factor.toFixed(3)} / ${pt.elec_frequency.toFixed(2)} Hz`;

    $("btnElecAc").classList.toggle("btn-primary", pt.elec_type === 1);
    $("btnElecAc").classList.toggle("btn-secondary", pt.elec_type !== 1);
    $("btnElecDc").classList.toggle("btn-primary", pt.elec_type === 2);
    $("btnElecDc").classList.toggle("btn-secondary", pt.elec_type !== 2);

    $("valTorque").textContent = pt.torque_nm.toFixed(4);
    $("valTorquePga").textContent = pt.pga_gain ? `PGA: ${pt.pga_gain}x` : "PGA: --";
    $("valSpeed").textContent = pt.speed_rpm.toFixed(1);
    $("valMechPwr").textContent = pt.mech_power_w.toFixed(1);
    $("valDac").textContent = pt.dac_voltage.toFixed(3);
    $("valElecV").textContent = pt.elec_voltage.toFixed(2);
    $("valElecI").textContent = pt.elec_current.toFixed(3);
    $("valElecPwr").textContent = pt.elec_power.toFixed(1);
    $("valEff").textContent = pt.efficiency.toFixed(1);

    // 同步下位机实际继电器状态 (Bit0: 主电源, Bit1: 散热风扇)
    const reportedIoMask = (pt.io_status || 0) & 0x03;
    const stationSwitched = state.ioSyncedKey !== state.selectedKey;
    const ioChangedOnDevice =
      state.lastReportedIoMask !== null && state.lastReportedIoMask !== reportedIoMask;
    if (stationSwitched || ioChangedOnDevice || !state.ioDirty) {
      $("ioPower").checked = !!(reportedIoMask & 1);
      $("ioFan").checked = !!(reportedIoMask & 2);
      state.ioDirty = false;
      state.ioSyncedKey = state.selectedKey;
    }
    state.lastReportedIoMask = reportedIoMask;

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

  function formatAxisVal(v, decimals) {
    if (decimals !== undefined) return v.toFixed(decimals);
    const abs = Math.abs(v);
    if (abs >= 1000) return v.toFixed(0);
    if (abs >= 10) return v.toFixed(1);
    return v.toFixed(2);
  }

  function drawYAxis(ctx, xAxis, pad, plotH, minV, maxV, color, side, unitLabel, decimals) {
    ctx.save();
    ctx.fillStyle = color;
    ctx.strokeStyle = color;
    ctx.globalAlpha = 0.55;
    ctx.lineWidth = 1;

    const isLeft = side === "left";

    // 纵轴线
    ctx.beginPath();
    ctx.moveTo(xAxis, pad.top);
    ctx.lineTo(xAxis, pad.top + plotH);
    ctx.stroke();

    // 5 个刻度线与数值（上到下对应 maxV 到 minV）
    ctx.globalAlpha = 1;
    ctx.font = "11px monospace";
    ctx.textBaseline = "middle";
    ctx.textAlign = isLeft ? "right" : "left";

    const tickX = isLeft ? xAxis - 4 : xAxis + 4;
    const textX = isLeft ? xAxis - 7 : xAxis + 7;

    if (unitLabel) {
      ctx.font = "bold 10px sans-serif";
      ctx.fillText(unitLabel, textX, 11);
      ctx.font = "11px monospace";
    }

    for (let i = 0; i <= 4; i++) {
      const y = pad.top + (plotH * i) / 4;
      const val = maxV - ((maxV - minV) * i) / 4;

      ctx.beginPath();
      ctx.moveTo(xAxis, y);
      ctx.lineTo(tickX, y);
      ctx.stroke();

      ctx.fillText(formatAxisVal(val, decimals), textX, y);
    }
    ctx.restore();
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

    const activeChannels = CHANNELS.filter((c) => c.enabled);
    const axisStep = 54;
    const leftAxes = activeChannels.filter((c) => c.side === "left").length;
    const rightAxes = activeChannels.filter((c) => c.side === "right").length;
    const pad = {
      left: leftAxes > 0 ? (leftAxes - 1) * axisStep + 56 : 16,
      right: rightAxes > 0 ? (rightAxes - 1) * axisStep + 56 : 16,
      top: 26,
      bottom: 26,
    };
    const plotW = Math.max(120, w - pad.left - pad.right);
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

    let labelX = pad.left + 8;
    let leftIdx = 0;
    let rightIdx = 0;
    activeChannels.forEach((ch) => {
      const getVal = (p) =>
        ch.decimals !== undefined ? Number(p[ch.key].toFixed(ch.decimals)) : p[ch.key];

      let minV = Infinity;
      let maxV = -Infinity;
      for (const p of visible) {
        const v = getVal(p);
        if (v < minV) minV = v;
        if (v > maxV) maxV = v;
      }
      if (minV === maxV) {
        const half = ch.minSpan ? ch.minSpan / 2 : 1;
        minV -= half;
        maxV += half;
      } else {
        const margin = (maxV - minV) * 0.1;
        minV -= margin;
        maxV += margin;
        if (ch.minSpan && maxV - minV < ch.minSpan) {
          const mid = (minV + maxV) / 2;
          minV = mid - ch.minSpan / 2;
          maxV = mid + ch.minSpan / 2;
        }
      }

      const unitLabel = ch.axisLabel || ch.label;
      if (ch.side === "left") {
        const xAxis = pad.left - leftIdx * axisStep;
        drawYAxis(ctx, xAxis, pad, plotH, minV, maxV, ch.color, "left", unitLabel, ch.decimals);
        leftIdx++;
      } else {
        const xAxis = pad.left + plotW + rightIdx * axisStep;
        drawYAxis(ctx, xAxis, pad, plotH, minV, maxV, ch.color, "right", unitLabel, ch.decimals);
        rightIdx++;
      }

      ctx.strokeStyle = ch.color;
      ctx.lineWidth = 1.8;
      ctx.beginPath();
      visible.forEach((p, i) => {
        const x = pad.left + ((p.rx_time - minTime) / state.timeWindowSec) * plotW;
        const norm = (getVal(p) - minV) / (maxV - minV);
        const y = pad.top + plotH - norm * plotH;
        if (i === 0) ctx.moveTo(x, y);
        else ctx.lineTo(x, y);
      });
      ctx.stroke();

      // Scale label
      ctx.fillStyle = ch.color;
      ctx.font = "11px monospace";
      const lastVal = getVal(visible[visible.length - 1]);
      const labelDecimals = ch.decimals !== undefined ? ch.decimals : 2;
      const labelText = `${ch.label.split(" ")[0]}: ${lastVal.toFixed(labelDecimals)}`;
      if (labelX + ctx.measureText(labelText).width < pad.left + plotW) {
        ctx.fillText(labelText, labelX, 14);
        labelX += ctx.measureText(labelText).width + 18;
      }
    });

    // Time axis labels
    ctx.fillStyle = "#8b949e";
    ctx.font = "11px monospace";
    ctx.fillText(`-${state.timeWindowSec}s`, pad.left, h - 8);
    ctx.fillText("0s (Now)", pad.left + plotW - 52, h - 8);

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
        for (const oldKey of msg.removed_keys || []) {
          delete state.stations[oldKey];
          if (state.selectedKey === oldKey) {
            state.selectedKey = msg.station_key;
          }
        }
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
      } else if (msg.type === "ota_progress") {
        if (msg.station_key === state.selectedKey) {
          $("otaProgress").value = msg.percent || 0;
          $("otaStatusText").textContent = msg.message || "";
        }
        if (msg.stage === "done") {
          $("btnStartOta").disabled = false;
          addLog(`[OTA] ${msg.message}`, "ok");
        } else if (msg.stage === "error") {
          $("btnStartOta").disabled = false;
          addLog(`[OTA] ${msg.message}`, "err");
        } else if (msg.stage === "erasing") {
          addLog(`[OTA] ${msg.message}`, "info");
        }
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
      state.ioDirty = false;
      state.ioSyncedKey = "";
      state.lastReportedIoMask = null;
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

    const updateStdTorque = () => {
      const len = parseFloat($("calBarLen").value);
      const weight = parseFloat($("calWeightN").value);
      if (Number.isFinite(len) && Number.isFinite(weight)) {
        $("calStdTorque").value = (weight * (len / 2)).toFixed(4);
      }
    };
    $("calBarLen").addEventListener("input", updateStdTorque);
    $("calWeightN").addEventListener("input", updateStdTorque);

    $("btnCalTare").addEventListener("click", async () => {
      const key = getSelectedKey();
      if (!key) return;
      const res = await apiPost(`/api/stations/${encodeURIComponent(key)}/sys`, { action: 3 });
      if (res) addLog("已下发空载扭矩去皮归零指令", "info");
    });

    $("btnCalStd").addEventListener("click", async () => {
      const key = getSelectedKey();
      if (!key) return;
      const stdTorque = parseFloat($("calStdTorque").value);
      if (!Number.isFinite(stdTorque) || Math.abs(stdTorque) < 1e-6) {
        addLog("标准扭矩不能为 0", "warn");
        return;
      }
      const res = await apiPost(`/api/stations/${encodeURIComponent(key)}/cal_torque`, {
        cal_mode: 0,
        value: stdTorque,
      });
      if (res) addLog(`已下发标准扭矩标定 (${stdTorque.toFixed(4)} N·m)，下位机自动计算 gain 并存 Flash`, "ok");
    });

    $("btnCalDirect").addEventListener("click", async () => {
      const key = getSelectedKey();
      if (!key) return;
      const gain = parseFloat($("calDirectGain").value);
      if (!Number.isFinite(gain) || Math.abs(gain) < 1e-7) {
        addLog("torque_gain 不能为 0", "warn");
        return;
      }
      const res = await apiPost(`/api/stations/${encodeURIComponent(key)}/cal_torque`, {
        cal_mode: 1,
        value: gain,
      });
      if (res) addLog(`已直接下发 torque_gain = ${gain} N·m/mV 并存 Flash`, "ok");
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

    const onIoCheckboxChange = () => {
      const uiMask = ($("ioPower").checked ? 1 : 0) | ($("ioFan").checked ? 2 : 0);
      state.ioDirty = state.lastReportedIoMask === null || uiMask !== state.lastReportedIoMask;
    };
    $("ioPower").addEventListener("change", onIoCheckboxChange);
    $("ioFan").addEventListener("change", onIoCheckboxChange);

    $("btnApplyIo").addEventListener("click", async () => {
      const key = getSelectedKey();
      if (!key) return;
      const mask = ($("ioPower").checked ? 1 : 0) | ($("ioFan").checked ? 2 : 0);
      const res = await apiPost(`/api/stations/${encodeURIComponent(key)}/io`, { io_mask: mask });
      if (res) {
        state.ioDirty = false;
        addLog(`已下发 I/O 掩码: 0x${mask.toString(16).toUpperCase()}`, "info");
      }
    });

    $("btnElecAc").addEventListener("click", async () => {
      const key = getSelectedKey();
      if (!key) return;
      const res = await apiPost(`/api/stations/${encodeURIComponent(key)}/sys`, { action: 4 });
      if (res) addLog("已下发切换交流测量 (AC) 指令", "info");
    });

    $("btnElecDc").addEventListener("click", async () => {
      const key = getSelectedKey();
      if (!key) return;
      const res = await apiPost(`/api/stations/${encodeURIComponent(key)}/sys`, { action: 5 });
      if (res) addLog("已下发切换直流测量 (DC) 指令", "info");
    });

    // DAC2 (PA5 / DAC0_OUT1) 12位原始码值直写 + 电压双向联动
    const DAC1_VREF = 3.3;
    const DAC1_MAX_RAW = 4095;
    const dac1RawToVolt = (raw) => (raw / DAC1_MAX_RAW) * DAC1_VREF;
    const dac1VoltToRaw = (volt) =>
      Math.min(DAC1_MAX_RAW, Math.max(0, Math.round((volt / DAC1_VREF) * DAC1_MAX_RAW)));

    const syncDac1FromRaw = (rawVal, updateRawInput = true) => {
      const raw = Math.min(DAC1_MAX_RAW, Math.max(0, Math.round(rawVal)));
      const volt = dac1RawToVolt(raw);
      if (updateRawInput) $("dac1Raw").value = String(raw);
      $("dac1Slider").value = String(raw);
      $("dac1Voltage").value = volt.toFixed(3);
      $("dac1SliderLabel").textContent = String(raw);
      $("dac1SliderVolt").textContent = volt.toFixed(3);
      return raw;
    };

    $("dac1Raw").addEventListener("input", (e) => {
      const num = parseInt(e.target.value, 10);
      if (Number.isFinite(num)) {
        syncDac1FromRaw(num, false);
      }
    });

    $("dac1Slider").addEventListener("input", (e) => {
      const num = parseInt(e.target.value, 10);
      if (Number.isFinite(num)) {
        syncDac1FromRaw(num, true);
      }
    });

    $("dac1Voltage").addEventListener("input", (e) => {
      const num = parseFloat(e.target.value);
      if (Number.isFinite(num)) {
        const clamped = Math.min(DAC1_VREF, Math.max(0, num));
        const raw = dac1VoltToRaw(clamped);
        $("dac1Raw").value = String(raw);
        $("dac1Slider").value = String(raw);
        $("dac1SliderLabel").textContent = String(raw);
        $("dac1SliderVolt").textContent = dac1RawToVolt(raw).toFixed(3);
      }
    });

    const sendDac1Raw = async (rawValue) => {
      const key = getSelectedKey();
      if (!key) return;
      if (!Number.isInteger(rawValue) || rawValue < 0 || rawValue > DAC1_MAX_RAW) {
        addLog("DAC1 原始码值必须在 0 ~ 4095 整数范围内", "warn");
        return;
      }
      const res = await apiPost(`/api/stations/${encodeURIComponent(key)}/dac`, {
        channel: 1,
        raw_value: rawValue,
      });
      if (res) {
        addLog(
          `已下发 DAC2 (PA5) 码值: ${rawValue} (≈ ${dac1RawToVolt(rawValue).toFixed(3)} V)`,
          "ok"
        );
      }
    };

    $("btnDac1Dec").addEventListener("click", async () => {
      const curr = parseInt($("dac1Raw").value, 10);
      const next = syncDac1FromRaw((Number.isFinite(curr) ? curr : 0) - 1, true);
      await sendDac1Raw(next);
    });

    $("btnDac1Inc").addEventListener("click", async () => {
      const curr = parseInt($("dac1Raw").value, 10);
      const next = syncDac1FromRaw((Number.isFinite(curr) ? curr : 0) + 1, true);
      await sendDac1Raw(next);
    });

    $("btnSetDac1").addEventListener("click", async () => {
      const raw = parseInt($("dac1Raw").value, 10);
      if (!Number.isFinite(raw)) {
        addLog("请输入有效的 DAC1 整数码值 (0 ~ 4095)", "warn");
        return;
      }
      const clamped = syncDac1FromRaw(raw, true);
      await sendDac1Raw(clamped);
    });

    $("btnZeroDac1").addEventListener("click", async () => {
      syncDac1FromRaw(0, true);
      await sendDac1Raw(0);
    });

    $("btnStartOta").addEventListener("click", async () => {
      const key = getSelectedKey();
      if (!key) {
        $("otaStatusText").textContent = "请先等待下位机节点上线";
        return;
      }
      const fileInput = $("otaFile");
      if (!fileInput.files || fileInput.files.length === 0) {
        $("otaStatusText").textContent = "请先点击上方「选择文件」选中 .bin 固件";
        addLog("请先选择 .bin 固件文件", "warn");
        return;
      }
      const file = fileInput.files[0];
      $("btnStartOta").disabled = true;
      $("otaProgress").value = 0;
      $("otaStatusText").textContent = "正在上传固件...";
      try {
        const resp = await fetch(`/api/stations/${encodeURIComponent(key)}/ota`, {
          method: "POST",
          headers: { "Content-Type": "application/octet-stream" },
          body: file,
        });
        const data = await resp.json();
        if (!resp.ok) {
          addLog(data.detail || "OTA 启动失败", "err");
          $("otaStatusText").textContent = data.detail || "OTA 启动失败";
          $("btnStartOta").disabled = false;
        } else {
          addLog(data.message, "info");
        }
      } catch (err) {
        addLog(`OTA 请求异常: ${err.message}`, "err");
        $("btnStartOta").disabled = false;
      }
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
