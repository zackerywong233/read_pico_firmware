/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: MIT
 *
 * 中文：小纸 Pico · 墨简 (PicoPure) 浏览器向导式刷机控制器（基于 WebSerial + esptool-js）：
 *       1. USB 端口精准过滤（默认仅展示 0x303A Espressif / 小纸 Pico 相关设备，屏蔽无关蓝牙与调试串口）；
 *       2. 实时硬件识别与防误刷校验（读取芯片型号 ESP32-S3、MAC 地址、Flash 容量与 USB VID/PID）；
 *       3. 安装与清除设置方式选择（全新纯净擦除安装 vs 保留 NVS 与 lfs_state 设置升级）；
 *       4. 五阶段可视化进度条、实时写入速率与可折叠诊断日志；
 *       5. 刷机完成后自动复位与墨水屏唤醒、TF 卡目录及离线升级完整指引。
 *
 * English: Guided WebSerial firmware installer for Read Pico (PicoPure) powered by
 * esptool-js: USB VID/PID port filtering (0x303A), live ESP32-S3 device identification,
 * Clean Erase vs Keep Settings (skipping NVS 0x9000..0xF000 & preserving lfs_state 0x820000+)
 * installation modes, 5-stage progress tracking, and post-flash onboarding guide.
 */

const ESPTOOL_BUNDLE_URL = "https://unpkg.com/esptool-js@0.4.5/bundle.js";

// 小纸 Pico (ESP32-S3 原生 USB Serial/JTAG) 硬件过滤表：仅展示相关设备端口
export const READ_PICO_USB_FILTERS = [
  { usbVendorId: 0x303a, usbProductId: 0x1001 }, // ESP32-S3 Native USB Serial/JTAG
  { usbVendorId: 0x303a },                       // Espressif USB Bridge / OTG
];

// 与 partitions.csv 严格对齐的保留设置切片边界：
// [0x0000 .. 0x9000)   -> bootloader + partition-table
// [0x9000 .. 0xF000)   -> nvs (24 KB，保留升级时跳过，保留已存家庭 Wi-Fi 凭据)
// [0xF000 .. 0x820000) -> otadata + phy_init + ota_0 + assets
// [0x820000 .. end)    -> lfs_state + coredump（位于合并镜像末尾之外，不全片擦除即天然保留）
export const NVS_PARTITION_OFFSET = 0x9000;
export const NVS_PARTITION_END    = 0xf000;
export const LFS_STATE_OFFSET     = 0x820000;

const state = {
  manifest: null,
  firmwareUrl: "./picopure-merged.bin",
  firmwareVersion: "v1.1.0",
  installMode: "clean_erase", // "clean_erase" | "keep_settings"
  port: null,
  transport: null,
  loader: null,
  connected: false,
  flashing: false,
  deviceInfo: null,
  esptoolMod: null,
};

const $ = (id) => document.getElementById(id);

function appendLog(line) {
  const box = $("console-output");
  if (!box) return;
  const clean = String(line ?? "").replace(/\r/g, "");
  if (!clean.trim() && clean !== "\n") return;
  const ts = new Date().toLocaleTimeString("zh-CN", { hour12: false });
  box.textContent += `[${ts}] ${clean.endsWith("\n") ? clean : clean + "\n"}`;
  box.scrollTop = box.scrollHeight;
}

const espLoaderTerminal = {
  clean() {
    const box = $("console-output");
    if (box) box.textContent = "";
  },
  writeLine(data) {
    appendLog(data);
  },
  write(data) {
    if (data && data.trim()) appendLog(data);
  },
};

function uint8ToBinaryString(u8) {
  const CHUNK = 0x8000;
  const parts = [];
  for (let i = 0; i < u8.length; i += CHUNK) {
    parts.push(String.fromCharCode.apply(null, u8.subarray(i, i + CHUNK)));
  }
  return parts.join("");
}

function formatHex4(num) {
  if (typeof num !== "number") return "未知";
  return "0x" + num.toString(16).toUpperCase().padStart(4, "0");
}

function decodeJedecFlashSize(jedecId) {
  const capCode = (jedecId >>> 16) & 0xff;
  if (capCode >= 0x14 && capCode <= 0x1c) {
    const mb = (1 << capCode) / (1024 * 1024);
    return `${mb} MB`;
  }
  return "16 MB (小纸 Pico 标配)";
}

function setBanner(type, message) {
  const el = $("status-banner");
  if (!el) return;
  if (!message) {
    el.hidden = true;
    el.textContent = "";
    el.className = "status-banner";
    return;
  }
  el.hidden = false;
  el.className = `status-banner is-${type}`;
  el.textContent = message;
}

function setProgressStage(stageIndex, pct, title, detail) {
  const panel = $("progress-panel");
  if (panel) panel.hidden = false;

  const clamped = Math.max(0, Math.min(100, Math.round(pct)));
  const fill = $("progress-bar-fill");
  const pctEl = $("progress-pct");
  const titleEl = $("progress-stage-title");
  const detailEl = $("progress-stage-detail");

  if (fill) fill.style.width = `${clamped}%`;
  if (pctEl) pctEl.textContent = `${clamped}%`;
  if (titleEl && title) titleEl.textContent = title;
  if (detailEl && detail !== undefined) detailEl.textContent = detail;

  const pills = document.querySelectorAll("[data-stage-step]");
  pills.forEach((pill) => {
    const idx = Number(pill.getAttribute("data-stage-step"));
    pill.classList.toggle("is-done", idx < stageIndex || clamped === 100);
    pill.classList.toggle("is-active", idx === stageIndex && clamped < 100);
  });
}

function updateModeUI() {
  document.querySelectorAll("[data-mode-card]").forEach((card) => {
    const m = card.getAttribute("data-mode-card");
    const active = m === state.installMode;
    card.classList.toggle("is-selected", active);
    const radio = card.querySelector('input[type="radio"]');
    if (radio) radio.checked = active;
  });

  const actionBtn = $("btn-start-flash");
  if (actionBtn && !state.flashing) {
    actionBtn.textContent =
      state.installMode === "clean_erase"
        ? "开始全新擦除并刷入墨简固件"
        : "开始保留设置无损升级固件";
  }
}

function renderDeviceCard(info) {
  const emptyEl = $("device-empty-hint");
  const gridEl = $("device-info-grid");
  const flashBtn = $("btn-start-flash");
  const disBtn = $("btn-disconnect");

  if (!info) {
    if (emptyEl) emptyEl.hidden = false;
    if (gridEl) gridEl.hidden = true;
    if (flashBtn) flashBtn.disabled = true;
    if (disBtn) disBtn.hidden = true;
    return;
  }

  if (emptyEl) emptyEl.hidden = true;
  if (gridEl) gridEl.hidden = false;
  if (disBtn) disBtn.hidden = false;

  $("dev-model").textContent = info.compatible
    ? "小纸 Pico (ESP32-S3 已验证)"
    : `不兼容设备 (${info.chipName})`;
  $("dev-chip").textContent = info.chipDesc || info.chipName;
  $("dev-flash").textContent = info.flashSize;
  $("dev-mac").textContent = info.mac || "已就绪";
  $("dev-usb").textContent = `${formatHex4(info.usbVid)} : ${formatHex4(info.usbPid)}`;

  const badge = $("dev-verify-badge");
  if (badge) {
    badge.textContent = info.compatible ? "✓ 硬件匹配通过" : "✕ 非 ESP32-S3 设备";
    badge.className = info.compatible ? "verify-badge is-ok" : "verify-badge is-err";
  }

  if (flashBtn) {
    flashBtn.disabled = !info.compatible || state.flashing;
  }
}

async function loadEsptoolModule() {
  if (!state.esptoolMod) {
    appendLog(`加载 WebSerial 烧录引擎 (${ESPTOOL_BUNDLE_URL})...`);
    state.esptoolMod = await import(ESPTOOL_BUNDLE_URL);
  }
  return state.esptoolMod;
}

async function loadManifestMetadata() {
  try {
    const resp = await fetch("./manifest.json", { cache: "no-store" });
    if (!resp.ok) return;
    const data = await resp.json();
    state.manifest = data;
    if (data.version) {
      state.firmwareVersion = data.version;
      document.querySelectorAll("[data-fw-version]").forEach((el) => {
        el.textContent = data.version;
      });
    }
    const partPath = data?.builds?.[0]?.parts?.[0]?.path;
    if (partPath) {
      state.firmwareUrl = partPath;
    }
  } catch (err) {
    appendLog(`读取 manifest.json 提示：${err?.message || err}`);
  }
}

async function cleanupConnection() {
  try {
    if (state.transport) {
      await state.transport.disconnect();
    }
  } catch (_) {
    // 忽略断开时的串口状态异常
  }
  try {
    if (state.port && state.port.readable) {
      await state.port.close();
    }
  } catch (_) {
    // 忽略已关闭状态
  }
  state.transport = null;
  state.loader = null;
  state.port = null;
  state.connected = false;
  state.deviceInfo = null;
  renderDeviceCard(null);
}

async function connectAndIdentifyDevice(useFilteredPorts = true) {
  if (state.flashing) return;
  if (!("serial" in navigator)) {
    setBanner("error", "当前浏览器不支持 WebSerial USB 串口。请使用桌面版 Chrome 或 Edge（89+）并通过 HTTPS 打开此页。");
    return;
  }

  setBanner(null, "");
  $("post-flash-guide").hidden = true;

  let selectedPort = null;
  try {
    const reqOpts = useFilteredPorts ? { filters: READ_PICO_USB_FILTERS } : {};
    selectedPort = await navigator.serial.requestPort(reqOpts);
  } catch (err) {
    if (err?.name === "NotFoundError") {
      setBanner(
        "warn",
        useFilteredPorts
          ? "未选择串口。若弹窗中未看到小纸 Pico，请确认使用了支持数据传输的 USB 线、按右侧电源键唤醒设备，或点击下方「兼容模式：显示全部串口」重试。"
          : "已取消串口选择。"
      );
      return;
    }
    setBanner("error", `请求 USB 串口失败：${err?.message || err}`);
    return;
  }

  await cleanupConnection();
  state.port = selectedPort;

  const connectBtn = $("btn-connect-filtered");
  if (connectBtn) {
    connectBtn.disabled = true;
    connectBtn.textContent = "正在握手识别设备…";
  }

  try {
    setProgressStage(1, 8, "第 1/5 步：正在与小纸 Pico 握手通信…", "正在同步 ESP32-S3 USB Serial/JTAG Stub 加载器");
    const { ESPLoader, Transport } = await loadEsptoolModule();
    const portInfo = selectedPort.getInfo ? selectedPort.getInfo() : {};

    const transport = new Transport(selectedPort, true);
    const loader = new ESPLoader({
      transport,
      baudrate: 460800,
      romBaudrate: 115200,
      terminal: espLoaderTerminal,
    });

    const chipDesc = await loader.main();
    const chipName = loader?.chip?.CHIP_NAME || chipDesc || "未知芯片";
    const compatible = chipName.toUpperCase().includes("ESP32-S3") || String(chipDesc).toUpperCase().includes("ESP32-S3");

    let mac = "";
    try {
      if (loader?.chip?.readMac) {
        mac = (await loader.chip.readMac(loader)).toUpperCase();
      }
    } catch (_) {}

    let flashSize = "16 MB";
    try {
      if (typeof loader.flashId === "function") {
        const jid = await loader.flashId();
        flashSize = decodeJedecFlashSize(jid);
      }
    } catch (_) {}

    state.transport = transport;
    state.loader = loader;
    state.connected = true;
    state.deviceInfo = {
      compatible,
      chipName,
      chipDesc,
      mac,
      flashSize,
      usbVid: portInfo.usbVendorId,
      usbPid: portInfo.usbProductId,
    };

    renderDeviceCard(state.deviceInfo);
    updateModeUI();

    if (compatible) {
      setProgressStage(
        1,
        15,
        "设备识别成功：小纸 Pico (ESP32-S3)",
        `Flash ${flashSize} · MAC ${mac || "已读取"} · 请确认上方安装方式后点击开始刷入`
      );
      setBanner("ok", "已成功连接并验证小纸 Pico 硬件！请确认「安装及清除设置方式」，然后点击开始刷入。");
    } else {
      setBanner("error", `检测到当前连接芯片为 ${chipName}，并非小纸 Pico (ESP32-S3)，已自动拦截刷写以保护硬件。`);
    }
  } catch (err) {
    appendLog(`设备识别异常：${err?.stack || err?.message || err}`);
    await cleanupConnection();
    setBanner(
      "error",
      `设备握手失败：${err?.message || err}。请关闭可能占用串口的软件，换用 USB-A 转 C 数据线，或短按右侧电源键唤醒后再试。`
    );
  } finally {
    if (connectBtn) {
      connectBtn.disabled = false;
      connectBtn.textContent = state.connected ? "重新选择小纸 Pico 端口" : "连接并识别小纸 Pico（仅显示相关设备）";
    }
  }
}

async function downloadFirmwareWithProgress(url) {
  const resp = await fetch(url, { cache: "no-store" });
  if (!resp.ok) {
    throw new Error(`HTTP ${resp.status} (${url}) — 请确认发布页已生成 picopure-merged.bin`);
  }
  const total = Number(resp.headers.get("content-length")) || 0;
  if (!resp.body || !total) {
    const buf = await resp.arrayBuffer();
    setProgressStage(2, 28, "第 2/5 步：固件镜像下载完成", `共 ${(buf.byteLength / (1024 * 1024)).toFixed(2)} MB`);
    return new Uint8Array(buf);
  }

  const reader = resp.body.getReader();
  const chunks = [];
  let received = 0;
  while (true) {
    const { done, value } = await reader.read();
    if (done) break;
    chunks.push(value);
    received += value.byteLength;
    const dlRatio = received / total;
    setProgressStage(
      2,
      15 + dlRatio * 15,
      "第 2/5 步：正在下载墨简合并固件镜像…",
      `${(received / (1024 * 1024)).toFixed(2)} / ${(total / (1024 * 1024)).toFixed(2)} MB (${Math.round(dlRatio * 100)}%)`
    );
  }

  const merged = new Uint8Array(received);
  let offset = 0;
  for (const ch of chunks) {
    merged.set(ch, offset);
    offset += ch.byteLength;
  }
  return merged;
}

export function buildFlashSegments(mergedBytes, installMode) {
  if (!(mergedBytes instanceof Uint8Array) || mergedBytes.byteLength < 0x20000) {
    throw new Error("固件镜像尺寸异常，已中止写入以保护设备");
  }
  if (mergedBytes[0] !== 0xe9) {
    throw new Error("固件头部缺少 ESP32-S3 Bootloader 魔数 (0xE9)，已拒绝写入");
  }

  // 模式 1：全新纯净安装（全片擦除 + 0x0 完整写入）
  if (installMode === "clean_erase") {
    return [
      {
        label: "完整系统镜像 (Bootloader + 分区表 + 主程序 + 内置字库/微书)",
        address: 0x0,
        bytes: mergedBytes,
      },
    ];
  }

  // 模式 2：保留设置无损升级（跳过 0x9000..0xF000 NVS，且不触碰 0x820000+ 的 lfs_state）
  const endLimit = Math.min(mergedBytes.byteLength, LFS_STATE_OFFSET);
  const headSlice = mergedBytes.subarray(0x0, NVS_PARTITION_OFFSET);
  const appAndAssetsSlice = mergedBytes.subarray(NVS_PARTITION_END, endLimit);

  return [
    {
      label: "引导与分区表段 (0x0000..0x9000)",
      address: 0x0,
      bytes: headSlice,
    },
    {
      label: "主程序与内置资产段 (0xF000..0x820000，已跳过 NVS 与 lfs_state)",
      address: NVS_PARTITION_END,
      bytes: appAndAssetsSlice,
    },
  ];
}

async function startFirmwareFlash() {
  if (!state.connected || !state.loader || !state.deviceInfo?.compatible || state.flashing) {
    return;
  }

  state.flashing = true;
  setBanner(null, "");
  $("post-flash-guide").hidden = true;

  const flashBtn = $("btn-start-flash");
  const connectBtn = $("btn-connect-filtered");
  const compatBtn = $("btn-connect-all");
  const disBtn = $("btn-disconnect");
  if (flashBtn) flashBtn.disabled = true;
  if (connectBtn) connectBtn.disabled = true;
  if (compatBtn) compatBtn.disabled = true;
  if (disBtn) disBtn.disabled = true;

  const tStart = performance.now();

  try {
    // 阶段 2：下载固件镜像
    setProgressStage(2, 16, "第 2/5 步：正在拉取墨简固件镜像…", state.firmwareUrl);
    const mergedBytes = await downloadFirmwareWithProgress(state.firmwareUrl);
    const segments = buildFlashSegments(mergedBytes, state.installMode);

    // 阶段 3：按用户所选模式执行全片擦除或保留分区准备
    if (state.installMode === "clean_erase") {
      setProgressStage(
        3,
        34,
        "第 3/5 步：正在执行全新纯净擦除（初始化内置 Flash 分区）…",
        "预计耗时 10~25 秒，TF 卡书籍与主板 PMU 出厂 VCOM 不受任何影响"
      );
      appendLog("执行 eraseFlash() 全片擦除内置 Flash（保留 PMU VCOM 与 TF 卡）...");
      await state.loader.eraseFlash();
    } else {
      setProgressStage(
        3,
        34,
        "第 3/5 步：已启用保留设置模式，跳过 NVS 与 lfs_state 用户数据区…",
        "保留已存 Wi-Fi 凭据与机身内置阅读设置，仅更新系统代码与只读资产"
      );
      appendLog("保留设置模式：跳过 NVS (0x9000..0xF000) 与 lfs_state (0x820000+)...");
    }

    // 阶段 4：流式压缩写入并校验 MD5
    const totalWriteBytes = segments.reduce((acc, s) => acc + s.bytes.byteLength, 0);
    const segSizes = segments.map((s) => s.bytes.byteLength);
    const fileArray = segments.map((s) => ({
      address: s.address,
      data:
        typeof state.loader.ui8ToBstr === "function"
          ? state.loader.ui8ToBstr(s.bytes)
          : uint8ToBinaryString(s.bytes),
    }));

    const writeStart = performance.now();
    await state.loader.writeFlash({
      fileArray,
      flashSize: "keep",
      flashMode: "keep",
      flashFreq: "keep",
      eraseAll: false,
      compress: true,
      reportProgress(fileIndex, written, total) {
        let completedBefore = 0;
        for (let i = 0; i < fileIndex; i++) completedBefore += segSizes[i];
        const segRatio = total > 0 ? written / total : 0;
        const approxGlobalBytes = completedBefore + segRatio * segSizes[fileIndex];
        const globalRatio = totalWriteBytes > 0 ? approxGlobalBytes / totalWriteBytes : 0;
        const elapsedSec = Math.max(0.2, (performance.now() - writeStart) / 1000);
        const speedKB = Math.round(approxGlobalBytes / 1024 / elapsedSec);

        setProgressStage(
          4,
          38 + globalRatio * 56,
          `第 4/5 步：正在写入固件并校验 (${Math.round(globalRatio * 100)}%)…`,
          `${segments[fileIndex].label} · ${(approxGlobalBytes / (1024 * 1024)).toFixed(2)} / ${(totalWriteBytes / (1024 * 1024)).toFixed(2)} MB · ${speedKB} KB/s`
        );
      },
    });

    // 阶段 5：自动硬件复位重启进入墨简 PicoPure
    setProgressStage(5, 97, "第 5/5 步：写入校验通过，正在重启小纸 Pico…", "正在发送 USB 硬件复位信号");
    try {
      if (typeof state.loader.hardReset === "function") {
        await state.loader.hardReset();
      } else if (state.transport) {
        await state.transport.setDTR(false);
        await state.transport.setRTS(true);
        await new Promise((r) => setTimeout(r, 120));
        await state.transport.setRTS(false);
      }
    } catch (rstErr) {
      appendLog(`自动复位提示：${rstErr?.message || rstErr}`);
    }

    await cleanupConnection();

    const totalSec = ((performance.now() - tStart) / 1000).toFixed(1);
    setProgressStage(
      5,
      100,
      `🎉 墨简 PicoPure ${state.firmwareVersion} 刷写圆满完成！`,
      `总耗时 ${totalSec} 秒 · 请查看下方刷机完成后唤醒与目录说明`
    );
    setBanner("ok", "固件刷入完成！现在可以拔下 USB 数据线，短按小纸 Pico 右侧电源键开始阅读。");

    const postGuide = $("post-flash-guide");
    if (postGuide) {
      postGuide.hidden = false;
      postGuide.scrollIntoView({ behavior: "smooth", block: "nearest" });
    }
  } catch (err) {
    appendLog(`刷写错误：${err?.stack || err?.message || err}`);
    setBanner(
      "error",
      `刷写中断：${err?.message || err}。小纸 Pico 内置 ROM USB 下载模式不会变砖，请保持数据线连接并重新点击「连接并识别小纸 Pico」重试即可。`
    );
  } finally {
    state.flashing = false;
    if (connectBtn) connectBtn.disabled = false;
    if (compatBtn) compatBtn.disabled = false;
    if (disBtn) disBtn.disabled = false;
    if (flashBtn) flashBtn.disabled = !state.connected || !state.deviceInfo?.compatible;
    updateModeUI();
  }
}

function initCapabilitiesBanner() {
  const unsupported = $("browser-warning");
  if (!unsupported) return;
  const hasSerial = typeof navigator !== "undefined" && "serial" in navigator;
  const secure = typeof window !== "undefined" && (window.isSecureContext || location.hostname === "localhost" || location.hostname === "127.0.0.1");
  if (!hasSerial || !secure) {
    unsupported.hidden = false;
  }
}

function bindEvents() {
  document.querySelectorAll("[data-mode-card]").forEach((card) => {
    card.addEventListener("click", () => {
      if (state.flashing) return;
      state.installMode = card.getAttribute("data-mode-card") || "clean_erase";
      updateModeUI();
    });
  });

  $("btn-connect-filtered")?.addEventListener("click", () => connectAndIdentifyDevice(true));
  $("btn-connect-all")?.addEventListener("click", () => connectAndIdentifyDevice(false));
  $("btn-start-flash")?.addEventListener("click", () => startFirmwareFlash());
  $("btn-disconnect")?.addEventListener("click", async () => {
    if (state.flashing) return;
    await cleanupConnection();
    setBanner("warn", "已断开与小纸 Pico 的串口连接。");
  });

  if (typeof navigator !== "undefined" && "serial" in navigator) {
    navigator.serial.addEventListener("disconnect", (ev) => {
      if (state.port && ev.target === state.port && !state.flashing) {
        cleanupConnection();
        setBanner("warn", "检测到小纸 Pico USB 连接已断开。");
      }
    });
  }
}

if (typeof document !== "undefined") {
  initCapabilitiesBanner();
  bindEvents();
  updateModeUI();
  loadManifestMetadata();
}
