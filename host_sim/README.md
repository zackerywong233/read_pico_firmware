# 墨简 (PicoPure) 宿主机模拟器 / Host Simulator

`host_sim/` 与真机 100% 共享 `components/board_hal/` 和 `components/picopure_core/` 全部代码，无需物理小纸 Pico 开发板即可在 macOS / Linux 上调试中文排版、EPUB 插图抖动、离线词典与状态机交互。

`host_sim/` shares 100% of `components/board_hal/` and `components/picopure_core/` with the ESP32-S3 target so you can verify CJK typesetting, EPUB illustration dithering, offline dictionary lookup, and UI state flows on macOS or Linux without hardware.

## 构建与运行 / Build & Run

### 方式一：CMake（安装 SDL2 时自动启用桌面窗口） / Option A: CMake (auto-enables SDL2 window)

```bash
cmake -B host_sim/build host_sim
cmake --build host_sim/build
./host_sim/build/picopure_sim
```

桌面窗口快捷键 / Window shortcuts:
- `Left` / `1`: `KEY1`（短按上一页，长按 >=500ms 跳上一章 / 返回）
- `Space` / `2`: `KEY2`（短按呼出菜单/确认，长按 >=500ms 全局逃生直返书架）
- `Right` / `3`: `KEY3`（短按下一页，长按 >=500ms 跳下一章）
- `P`: 顶部电源键（短按休眠页）
- 鼠标点按 / 滑动 / 按住 420ms（正文中按住单字触发离线词典卡片）

### 方式二：零外部依赖编译与无头导出 / Option B: Zero-Dependency CLI & Frame Export

无需安装 `cmake` 或 `SDL2`，直接用系统 `clang` / `gcc` 编译并导出每一帧 4bpp 电子墨水画面为 `.pgm`（macOS「预览」可直接查看）：

```bash
bash host_sim/build_host.sh
./host_sim/build/picopure_sim --smoke --dump-dir host_sim/build/frames
```

脚本化输入示例 / Scripted automation example:

```bash
./host_sim/build/picopure_sim \
  --dump-dir host_sim/build/frames \
  --script "tap:342,600;key3:short;hold:240,420;key2:long;quit"
```
