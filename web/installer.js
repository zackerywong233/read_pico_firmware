/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: MIT
 *
 * 中文：小纸 Pico · 墨简 (PicoPure) 浏览器刷机控制器（基于 WebSerial + esptool-js）：
 *       1. USB 端口过滤（默认仅展示 0x303A 小纸 Pico 相关设备，支持全部串口回退）；
 *       2. 实时硬件核验（ESP32-S3、MAC、Flash 容量与 16 MB SPI 参数同步）；
 *       3. 引导头自检修复（确保 ESP32-S3 Bootloader 为 DIO + 16MB 并重算追加 SHA-256）；
 *       4. 全新安装（擦除内置存储）与保留设置升级（跳过 NVS 与 lfs_state）双模式；
 *       5. 原生 USB-Serial-JTAG 退出下载模式并自动复位启动。
 *
 * English: Guided WebSerial firmware installer for Read Pico · PicoPure (墨简) powered by
 * esptool-js: 0x303A port filtering, live ESP32-S3 verification with 16MB SPI params,
 * bootloader DIO/16MB header + SHA-256 guard, Clean Install vs Keep Settings modes,
 * and ESP32-S3 USB-Serial-JTAG exit-download hard reset sequence.
 */

const ESPTOOL_BUNDLE_URL = "https://unpkg.com/esptool-js@0.4.5/bundle.js";

// 小纸 Pico (ESP32-S3 原生 USB Serial/JTAG) 硬件过滤表
export const READ_PICO_USB_FILTERS = [
  { usbVendorId: 0x303a, usbProductId: 0x1001 }, // ESP32-S3 Native USB Serial/JTAG
  { usbVendorId: 0x303a },                       // Espressif USB Bridge / OTG
];

// 与 partitions.csv 严格对齐的分区偏移常量
export const NVS_PARTITION_OFFSET    = 0x9000;
export const NVS_PARTITION_END       = 0xf000;
export const OTADATA_PARTITION_END   = 0x11000;
export const ASSETS_PARTITION_OFFSET = 0x620000;
export const LFS_STATE_OFFSET        = 0x820000;
export const READ_PICO_FLASH_BYTES   = 16 * 1024 * 1024;
export const FLASH_SECTOR_BYTES       = 0x1000;
export const SPARSE_FF_SKIP_MIN_BYTES = 16 * 1024;
export const ASSETS_CHUNK_BYTES       = 256 * 1024;

const state = {
  manifest: null,
  manifestReadyPromise: null,
  firmwareUrl: "./pico-os-merged.bin",
  firmwareVersion: "v2.2.3",
  expectedSha256: "",
  expectedSize: 0,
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

function sleepMs(ms) {
  return new Promise((resolve) => setTimeout(resolve, ms));
}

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

function decodeJedecFlashMB(jedecId) {
  const capCode = (jedecId >>> 16) & 0xff;
  if (capCode >= 0x14 && capCode <= 0x1c) {
    return (1 << capCode) / (1024 * 1024);
  }
  return 0;
}

function decodeJedecFlashSize(jedecId) {
  const mb = decodeJedecFlashMB(jedecId);
  return mb > 0 ? `${mb} MB` : "未知容量";
}

async function computeSha256Hex(u8) {
  if (!globalThis.crypto?.subtle) return "";
  const digest = new Uint8Array(await globalThis.crypto.subtle.digest("SHA-256", u8));
  return Array.from(digest, (b) => b.toString(16).padStart(2, "0")).join("");
}

// 校验并修正 ESP32-S3 二级引导头为 DIO (0x02) + 16MB/80MHz (0x4F)，同步重算追加的 SHA-256 摘要。
// Ensure ESP32-S3 2nd-stage bootloader header is DIO + 16MB/80MHz and update appended SHA-256 if needed.
export async function normalizeBootloaderHeader(mergedBytes) {
  if (!(mergedBytes instanceof Uint8Array) || mergedBytes.byteLength < 64) {
    return mergedBytes;
  }
  const chipId = mergedBytes[12] | (mergedBytes[13] << 8);
  if (mergedBytes[0] !== 0xe9 || chipId !== 0x0009) {
    return mergedBytes;
  }
  const wantMode = 0x02; // DIO
  const wantSizeFreq = 0x4f; // 16MB (0x4) | 80MHz (0xF)
  if (mergedBytes[2] === wantMode && mergedBytes[3] === wantSizeFreq) {
    return mergedBytes;
  }

  const copy = new Uint8Array(mergedBytes);
  copy[2] = wantMode;
  copy[3] = wantSizeFreq;

  // 解析二级 Bootloader 段表以精确定位末尾 32 字节 SHA-256 摘要位置（偏移 < 0x8000）
  if (copy[23] === 0x01 && globalThis.crypto?.subtle) {
    const view = new DataView(copy.buffer, copy.byteOffset, copy.byteLength);
    const segCount = copy[1];
    let pos = 24;
    let valid = segCount > 0 && segCount <= 16;
    for (let i = 0; valid && i < segCount; i++) {
      if (pos + 8 > 0x8000) {
        valid = false;
        break;
      }
      const segLen = view.getUint32(pos + 4, true);
      pos += 8 + segLen;
      if (pos > 0x8000) valid = false;
    }
    if (valid) {
      const paddedEnd = (pos + 1 + 15) & ~15;
      if (paddedEnd + 32 <= 0x8000) {
        const digest = new Uint8Array(
          await globalThis.crypto.subtle.digest("SHA-256", copy.subarray(0, paddedEnd))
        );
        copy.set(digest, paddedEnd);
      }
    }
  }
  return copy;
}

// ESP32-S3 原生 USB-Serial-JTAG (0x303A:0x1001) 退出下载模式并触发正常 SPI 启动复位序列：
// (RTS=0, DTR=0) 清零 RTC 下载锁存位 -> (RTS=1, DTR=0) 拉低复位 -> (RTS=0, DTR=0) 释放进入应用。
// Exit ESP32-S3 USB-Serial-JTAG download latch and trigger clean SPI flash boot.
export async function resetEsp32S3ToApp(transport, loader = null) {
  if (loader && typeof loader.flashFinish === "function") {
    try {
      await loader.flashFinish(false);
    } catch (_) {
      // Stub 已退出或不支持时忽略
    }
  }
  if (transport && typeof transport.setDTR === "function" && typeof transport.setRTS === "function") {
    await transport.setDTR(false);
    await transport.setRTS(false);
    await sleepMs(100);
    await transport.setDTR(false);
    await transport.setRTS(true);
    await sleepMs(120);
    await transport.setDTR(false);
    await transport.setRTS(false);
    await sleepMs(80);
    return;
  }
  if (loader && typeof loader.hardReset === "function") {
    await loader.hardReset();
  }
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
        ? "开始全新安装（擦除并刷入墨简）"
        : "开始保留设置升级";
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
    ? "小纸 Pico (ESP32-S3)"
    : `不兼容设备 (${info.chipName})`;
  $("dev-chip").textContent = info.chipDesc || info.chipName;
  $("dev-flash").textContent = info.flashSize;
  $("dev-mac").textContent = info.mac || "已读取";
  $("dev-usb").textContent = `${formatHex4(info.usbVid)}:${formatHex4(info.usbPid)}`;

  const badge = $("dev-verify-badge");
  if (badge) {
    badge.textContent = info.compatible ? "✓ 硬件匹配" : "✕ 非 ESP32-S3";
    badge.className = info.compatible ? "verify-badge is-ok" : "verify-badge is-err";
  }

  if (flashBtn) {
    flashBtn.disabled = !info.compatible || state.flashing;
  }
}

async function loadEsptoolModule() {
  if (!state.esptoolMod) {
    appendLog(`加载烧录组件 (${ESPTOOL_BUNDLE_URL})...`);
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
    const part = data?.builds?.[0]?.parts?.[0];
    const partPath = part?.path;
    if (partPath) {
      const verTag = encodeURIComponent(data.version || state.firmwareVersion || "");
      state.firmwareUrl = verTag
        ? `${partPath}${partPath.includes("?") ? "&" : "?"}v=${verTag}`
        : partPath;
    }
    if (typeof part?.sha256 === "string" && /^[0-9a-fA-F]{64}$/.test(part.sha256)) {
      state.expectedSha256 = part.sha256.toLowerCase();
    }
    if (typeof part?.size === "number" && Number.isFinite(part.size) && part.size > 0) {
      state.expectedSize = part.size;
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
  } catch (_) {}
  try {
    if (state.port && state.port.readable) {
      await state.port.close();
    }
  } catch (_) {}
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
    setBanner("error", "当前浏览器不支持 WebSerial，请使用桌面版 Chrome 或 Edge 打开。");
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
          ? "未选择串口。请检查数据线并短按电源键唤醒设备，或点「显示全部串口」重试。"
          : "已取消选择。"
      );
      return;
    }
    setBanner("error", `打开串口失败：${err?.message || err}`);
    return;
  }

  await cleanupConnection();
  state.port = selectedPort;

  const connectBtn = $("btn-connect-filtered");
  if (connectBtn) {
    connectBtn.disabled = true;
    connectBtn.textContent = "正在连接识别…";
  }

  try {
    setProgressStage(1, 8, "正在连接小纸 Pico…", "同步 ESP32-S3 USB Serial/JTAG 加载器");
    const { ESPLoader, Transport } = await loadEsptoolModule();
    const portInfo = selectedPort.getInfo ? selectedPort.getInfo() : {};

    const transport = new Transport(selectedPort, true);
    const loader = new ESPLoader({
      transport,
      baudrate: 460800,
      romBaudrate: 115200,
      terminal: espLoaderTerminal,
    });
    // 在调用 loader.main() 前先登记 transport，确保握手异常进入 catch 时 cleanupConnection 能可靠释放串口锁。
    // Record transport before loader.main() so cleanupConnection() always releases the WebSerial port lock on handshake failure.
    state.transport = transport;
    state.loader = loader;

    const chipDesc = await loader.main();
    const chipName = loader?.chip?.CHIP_NAME || chipDesc || "未知芯片";
    const compatible =
      chipName.toUpperCase().includes("ESP32-S3") ||
      String(chipDesc).toUpperCase().includes("ESP32-S3");

    if (compatible && typeof loader.flashSetParameters === "function") {
      try {
        await loader.flashSetParameters(READ_PICO_FLASH_BYTES);
      } catch (paramErr) {
        appendLog(`同步 16MB Flash 参数提示：${paramErr?.message || paramErr}`);
      }
    }

    let mac = "";
    try {
      if (loader?.chip?.readMac) {
        mac = (await loader.chip.readMac(loader)).toUpperCase();
      }
    } catch (_) {}

    let flashSize = "16 MB";
    let flashMB = 0;
    try {
      if (typeof loader.flashId === "function") {
        const jid = await loader.flashId();
        flashMB = decodeJedecFlashMB(jid);
        flashSize = decodeJedecFlashSize(jid);
      }
    } catch (_) {}

    const flashTooSmall = flashMB > 0 && flashMB < 16;
    const deviceCompatible = compatible && !flashTooSmall;

    state.transport = transport;
    state.loader = loader;
    state.connected = true;
    state.deviceInfo = {
      compatible: deviceCompatible,
      chipName,
      chipDesc,
      mac,
      flashSize,
      usbVid: portInfo.usbVendorId,
      usbPid: portInfo.usbProductId,
    };

    renderDeviceCard(state.deviceInfo);
    updateModeUI();

    if (deviceCompatible) {
      setProgressStage(1, 15, "设备就绪：小纸 Pico (ESP32-S3)", `Flash ${flashSize} · MAC ${mac || "已验证"}`);
      setBanner("ok", "设备验证通过，请选择安装方式后点击开始刷写。");
    } else if (flashTooSmall) {
      setBanner("error", `检测到 Flash 容量仅 ${flashSize}（小纸 Pico 需 16 MB），已拦截刷写。`);
    } else {
      setBanner("error", `检测到 ${chipName}，非小纸 Pico (ESP32-S3)，已拦截刷写。`);
    }
  } catch (err) {
    appendLog(`识别异常：${err?.stack || err?.message || err}`);
    await cleanupConnection();
    setBanner("error", `连接失败：${err?.message || err}。请换用支持数据传输的 USB-A 转 C 线或唤醒设备后重试。`);
  } finally {
    if (connectBtn) {
      connectBtn.disabled = false;
      connectBtn.textContent = state.connected ? "重新选择端口" : "连接并识别设备";
    }
  }
}

async function downloadFirmwareWithProgress(url) {
  const resp = await fetch(url, { cache: "no-store" });
  if (!resp.ok) {
    throw new Error(`固件下载失败 HTTP ${resp.status} (${url})`);
  }
  const contentLength = Number(resp.headers.get("content-length")) || 0;
  const contentEncoding = (resp.headers.get("content-encoding") || "").toLowerCase();
  // 浏览器会自动解压 HTTP 响应体，Content-Length 在 gzip/br/deflate 时仍是压缩前传输长度。
  // Fetch transparently decodes compressed bodies, while Content-Length can still describe encoded bytes.
  const decodedBody = contentEncoding
    .split(",")
    .some((encoding) => encoding.trim() && encoding.trim() !== "identity");
  let total = decodedBody ? 0 : contentLength;
  if (!resp.body) {
    const buf = await resp.arrayBuffer();
    setProgressStage(2, 28, "固件镜像下载完成", `${(buf.byteLength / (1024 * 1024)).toFixed(2)} MB`);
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
    // 即便中间代理隐藏了 Content-Encoding，解压后的流长于 Content-Length 也表示长度不可直接比较。
    // If an intermediary hides Content-Encoding, decoded bytes exceeding Content-Length also proves it is not comparable.
    if (total > 0 && received > total) total = 0;
    const dlRatio = total > 0 ? Math.min(received / total, 0.99) : 1 - Math.exp(-received / 8_000_000);
    setProgressStage(
      2,
      15 + dlRatio * 15,
      "正在下载墨简 (PicoPure) 固件…",
      total > 0
        ? `${(received / (1024 * 1024)).toFixed(2)} / ${(total / (1024 * 1024)).toFixed(2)} MB`
        : `${(received / (1024 * 1024)).toFixed(2)} MB`
    );
  }

  if (total > 0 && received !== total) {
    throw new Error(`固件下载不完整（预期 ${total} 字节，实际 ${received} 字节），请重试`);
  }

  const merged = new Uint8Array(received);
  let offset = 0;
  for (const ch of chunks) {
    merged.set(ch, offset);
    offset += ch.byteLength;
  }
  setProgressStage(2, 28, "固件镜像下载完成", `${(merged.byteLength / (1024 * 1024)).toFixed(2)} MB`);
  return merged;
}

function isAllFFRange(buf, start, end) {
  for (let i = start; i < end; i++) {
    if (buf[i] !== 0xff) return false;
  }
  return true;
}

// 按 4KB Flash 扇区拆分稀疏有效段，跳过 >=16KB 的连续 0xFF 空白填充区。
// 防止 0x120000..0x620000 之间 5MB 空白 0xFF 被 zlib 压入单个 16KB 数据包，导致 ESP32-S3 Stub 在 42% 处同步擦写超时卡死。
// Split a padded flash slice into 4KB-aligned non-0xFF segments (skipping >=16KB all-0xFF runs)
// so zlib never packs 5MB of blank 0xFF into one 16KB FLASH_DEFL_DATA packet that stalls the ESP32-S3 stub.
export function splitSparseFlashSegments(
  sliceBytes,
  baseAddress,
  labelPrefix = "固件段",
  minSkipBytes = SPARSE_FF_SKIP_MIN_BYTES
) {
  const segments = [];
  const totalLen = sliceBytes.byteLength;
  let runStart = -1;
  let ffRunStart = -1;

  for (let pos = 0; pos < totalLen; pos += FLASH_SECTOR_BYTES) {
    const secEnd = Math.min(pos + FLASH_SECTOR_BYTES, totalLen);
    if (isAllFFRange(sliceBytes, pos, secEnd)) {
      if (ffRunStart < 0) ffRunStart = pos;
      if (runStart >= 0 && secEnd - ffRunStart >= minSkipBytes) {
        const addr = baseAddress + runStart;
        segments.push({
          label: `${labelPrefix} (0x${addr.toString(16)})`,
          address: addr,
          bytes: sliceBytes.subarray(runStart, ffRunStart),
        });
        runStart = -1;
      }
    } else {
      if (runStart < 0) runStart = pos;
      ffRunStart = -1;
    }
  }

  if (runStart >= 0) {
    const endPos =
      ffRunStart >= 0 && totalLen - ffRunStart >= minSkipBytes ? ffRunStart : totalLen;
    if (endPos > runStart) {
      const addr = baseAddress + runStart;
      segments.push({
        label: `${labelPrefix} (0x${addr.toString(16)})`,
        address: addr,
        bytes: sliceBytes.subarray(runStart, endPos),
      });
    }
  }

  return segments;
}

// 仅裁除分区首尾全 0xFF 空白扇区，保留程序内部所有 0xFF 对齐填充（如 ESP32-S3 64KB MMU 页对齐区），
// 防止保留设置升级（未执行整片擦除）时跳过内部空白段导致旧版固件字节残留混入新镜像！
// Trim only outer leading/trailing all-0xFF 4KB sectors while preserving interior 0xFF padding intact,
// preventing stale bytes from surviving inside MMU alignment gaps during non-erasing keep_settings upgrades.
export function trimOuterFfSegment(sliceBytes, baseAddress, labelPrefix = "固件段") {
  const totalLen = sliceBytes.byteLength;
  let start = 0;
  while (start < totalLen) {
    const secEnd = Math.min(start + FLASH_SECTOR_BYTES, totalLen);
    if (!isAllFFRange(sliceBytes, start, secEnd)) break;
    start = secEnd;
  }
  if (start >= totalLen) return [];

  let end = totalLen;
  while (end > start) {
    const rem = (end - start) % FLASH_SECTOR_BYTES;
    const step = rem === 0 ? FLASH_SECTOR_BYTES : rem;
    const secStart = end - step;
    if (!isAllFFRange(sliceBytes, secStart, end)) break;
    end = secStart;
  }
  if (end <= start) return [];
  const addr = baseAddress + start;
  return [
    {
      label: `${labelPrefix} (0x${addr.toString(16)})`,
      address: addr,
      bytes: sliceBytes.subarray(start, end),
    },
  ];
}

export function buildFlashSegments(mergedBytes, installMode) {
  if (!(mergedBytes instanceof Uint8Array) || mergedBytes.byteLength < ASSETS_PARTITION_OFFSET + 0x1000) {
    throw new Error("固件镜像不完整（缺少内置资产分区），已中止写入");
  }
  if (mergedBytes.byteLength > READ_PICO_FLASH_BYTES) {
    throw new Error("固件镜像超过 16 MB Flash 容量上限，已拒绝写入");
  }
  if (mergedBytes[0] !== 0xe9) {
    throw new Error("固件缺少 ESP32-S3 引导头魔数 (0xE9)，已拒绝写入");
  }
  const chipId = mergedBytes[12] | (mergedBytes[13] << 8);
  if (chipId !== 0x0009) {
    throw new Error(`固件芯片标识不匹配 (0x${chipId.toString(16)})，非 ESP32-S3 镜像`);
  }
  if (mergedBytes[0x8000] !== 0xaa || mergedBytes[0x8001] !== 0x50) {
    throw new Error("固件缺少分区表魔数 (0xAA50 at 0x8000)，已拒绝写入");
  }
  if (mergedBytes[0x20000] !== 0xe9) {
    throw new Error("固件缺少主程序头魔数 (0xE9 at 0x20000)，已拒绝写入");
  }

  if (installMode === "clean_erase") {
    // 全片擦除后整片 Flash 已为 0xFF，仅写入非空有效段（跳过 ota_0 尾部与 ota_1 约 5MB 空白填充）
    const sparse = splitSparseFlashSegments(mergedBytes, 0x0, "完整镜像段");
    return sparse.length > 0
      ? sparse
      : [
          {
            label: "完整镜像 (引导 + 分区表 + 墨简主程序 + 内置字库)",
            address: 0x0,
            bytes: mergedBytes,
          },
        ];
  }

  // 保留设置升级：跳过 NVS (0x9000..0xF000)，显式写入 otadata (0xF000..0x11000) 重置回 ota_0，
  // 跳过主程序与 assets 之间的 5MB 空白 0xFF；对 assets 分区 (0x620000..0x820000) 按 256KB 连续块完整覆写，
  // 避免未擦除扇区残留旧版 LittleFS 块导致挂载异常，且绝不触碰 0x820000+ 的 lfs_state。
  const endLimit = Math.min(mergedBytes.byteLength, LFS_STATE_OFFSET);
  const assetsSegments = [];
  for (let off = ASSETS_PARTITION_OFFSET; off < endLimit; off += ASSETS_CHUNK_BYTES) {
    const segEnd = Math.min(off + ASSETS_CHUNK_BYTES, endLimit);
    assetsSegments.push({
      label: `内置资产分区 (0x${off.toString(16)})`,
      address: off,
      bytes: mergedBytes.subarray(off, segEnd),
    });
  }

  const segments = [
    ...splitSparseFlashSegments(
      mergedBytes.subarray(0x0, NVS_PARTITION_OFFSET),
      0x0,
      "引导与分区表"
    ),
    {
      label: "OTA 引导槽重置 (0x00F000..0x011000)",
      address: NVS_PARTITION_END,
      bytes: mergedBytes.subarray(NVS_PARTITION_END, OTADATA_PARTITION_END),
    },
    ...trimOuterFfSegment(
      mergedBytes.subarray(OTADATA_PARTITION_END, ASSETS_PARTITION_OFFSET),
      OTADATA_PARTITION_END,
      "墨简主程序"
    ),
    ...assetsSegments,
  ];
  return segments;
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
    if (state.manifestReadyPromise) {
      await state.manifestReadyPromise;
    }
    setProgressStage(2, 16, "正在获取墨简 (PicoPure) 固件…", state.firmwareUrl);
    const rawBytes = await downloadFirmwareWithProgress(state.firmwareUrl);
    if (state.expectedSize > 0 && rawBytes.byteLength !== state.expectedSize) {
      throw new Error(
        `固件大小校验失败（预期 ${state.expectedSize} 字节，实际 ${rawBytes.byteLength} 字节）`
      );
    }
    if (state.expectedSha256) {
      const actualSha = await computeSha256Hex(rawBytes);
      if (actualSha && actualSha !== state.expectedSha256) {
        throw new Error("固件 SHA-256 完整性校验失败，请刷新页面后重试");
      }
      if (actualSha) {
        appendLog(`固件 SHA-256 校验通过：${actualSha.slice(0, 16)}…`);
      }
    }
    const mergedBytes = await normalizeBootloaderHeader(rawBytes);
    const segments = buildFlashSegments(mergedBytes, state.installMode);

    if (typeof state.loader.flashSetParameters === "function") {
      try {
        await state.loader.flashSetParameters(READ_PICO_FLASH_BYTES);
      } catch (_) {}
    }

    if (state.installMode === "clean_erase") {
      setProgressStage(3, 34, "正在擦除内置存储…", "约 10–25 秒，TF 卡与 PMU VCOM 不受影响");
      appendLog("执行全片擦除 eraseFlash()...");
      await state.loader.eraseFlash();
    } else {
      setProgressStage(3, 34, "保留设置模式就绪…", "已跳过 NVS 与 lfs_state 用户配置区");
      appendLog("保留设置模式：跳过 NVS (0x9000..0xF000) 与 lfs_state (0x820000+)...");
    }

    const totalWriteBytes = segments.reduce((acc, s) => acc + s.bytes.byteLength, 0);
    const skippedBytes = Math.max(0, mergedBytes.byteLength - totalWriteBytes);
    appendLog(
      `分段写入 ${segments.length} 个有效数据段（有效 ${(totalWriteBytes / (1024 * 1024)).toFixed(2)} MB，已跳过 ${(skippedBytes / (1024 * 1024)).toFixed(2)} MB 空白 0xFF 填充）：` +
        segments
          .map((s) => `0x${s.address.toString(16)}(${Math.round(s.bytes.byteLength / 1024)}KB)`)
          .join(" / ")
    );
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
          `正在写入并校验 (${Math.round(globalRatio * 100)}%)…`,
          `${(approxGlobalBytes / (1024 * 1024)).toFixed(2)} / ${(totalWriteBytes / (1024 * 1024)).toFixed(2)} MB · ${speedKB} KB/s`
        );
      },
    });

    setProgressStage(5, 97, "校验通过，正在重启进入墨简…", "清除 USB 下载锁存并发送硬件复位");
    try {
      await resetEsp32S3ToApp(state.transport, state.loader);
    } catch (rstErr) {
      appendLog(`自动复位提示：${rstErr?.message || rstErr}`);
    }

    await cleanupConnection();

    const totalSec = ((performance.now() - tStart) / 1000).toFixed(1);
    setProgressStage(
      5,
      100,
      `墨简 (PicoPure) ${state.firmwareVersion} 刷写完成`,
      `耗时 ${totalSec} 秒 · 设备正在启动`
    );
    setBanner("ok", "刷写成功！小纸 Pico 正在启动进入墨简 (PicoPure)，现在可以拔下数据线。");

    const postGuide = $("post-flash-guide");
    if (postGuide) {
      postGuide.hidden = false;
      postGuide.scrollIntoView({ behavior: "smooth", block: "nearest" });
    }
  } catch (err) {
    appendLog(`刷写错误：${err?.stack || err?.message || err}`);
    await cleanupConnection();
    setBanner("error", `刷写中断：${err?.message || err}。保持连接并重新点击「连接并识别设备」即可重试。`);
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
  const secure =
    typeof window !== "undefined" &&
    (window.isSecureContext || location.hostname === "localhost" || location.hostname === "127.0.0.1");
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
    setBanner("warn", "已断开串口连接。");
  });

  if (typeof navigator !== "undefined" && "serial" in navigator) {
    navigator.serial.addEventListener("disconnect", (ev) => {
      if (state.port && ev.target === state.port && !state.flashing) {
        cleanupConnection();
        setBanner("warn", "USB 连接已断开。");
      }
    });
  }
}

if (typeof document !== "undefined") {
  initCapabilitiesBanner();
  bindEvents();
  updateModeUI();
  state.manifestReadyPromise = loadManifestMetadata();
}
