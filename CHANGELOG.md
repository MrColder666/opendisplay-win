# Changelog

## [v1.0.1] - 2026-12-29

### 修复

- 一次性命令支持环境变量 `ODW_NO_CONSOLE=1`：设置后跳过 `AttachConsole` 直接写 `log-<pid>.txt`。修复了配套 GUI（非控制台进程）在诊断页运行 `--ble-*` / 其它一次性命令时输出丢失（写入某个祖先控制台屏幕缓冲）甚至退出码异常的问题。

## [v1.0.0] - 2026-12-29

First versioned release of this fork, building on `martinhoess/opendisplay-win`
(commit `54767f0`).

### 新增

- **R1–R6 竖横屏实时驱动与方向一致性**：双向模式注册（含旋转尺寸）、原地旋转、双编码器预热、尊重 iPad hello 上报的方向、150ms 去抖 + 300ms 冷却 + 1500ms 表面宽限期，输入映射线程安全。克隆保护：iPad 头与真实屏幕克隆时拒绝套用旋转模式。
- **C1–C8 连接质量与恢复**：`TCP_NODELAY`、合并写、丢旧保新队列、码率 → fps → 半分辨率自适应阶梯、指数退避重连、光标 UDP、USB 提示与回退、`--preflight` 编码器/驱动预检、liveness 线程。
- **S1–S5 连接简化**：连接向导基础、`_opensidecar._tcp` mDNS 发现与按 `id=` 找回 DHCP 后变化的 IP、一键修复（`--ensure-mtt-vdd` / `--ensure-mtt-edid` / `--cleanup-monitors`）。
- **横向主屏 + 竖向 iPad 双屏扩展方案**：
  - 双屏拓扑管理（`src/display/DualScreen.*`）：CCD 拓扑查询与重排、克隆检测与解克隆（分配空闲 `sourceId`）、主屏保护（绝不丢弃活动物理屏）、拓扑快照与恢复（`--restore-topology`）、`IsHeadArranged` / `ReconcileDualScreen` 自动重排。
  - 窗口位置与跨屏管理（`src/app/WindowLayout.*`）：窗口快照/恢复（hwnd 不落盘）、发送到 iPad、竖屏铺排、一键召回；跨屏移动只改位置不改尺寸，交由 Windows `WM_DPICHANGED` 按目标 DPI 缩放，避免二次缩放。
  - 竖屏 iPad 任务栏自动隐藏与重连后窗口/拓扑自动恢复（`RestoreTopology` / `restoreWindows` / `hideTaskbarOnIpad` / `ipadSide` 配置项 + 托盘「iPad screen」子菜单）。
- **蓝牙低功耗补充通道 B1–B4（`src/net/Ble.*`）**：
  - B1 被动 BLE 扫描兜底：识别自定义 GATT service UUID、Service Data（AD 0x21）或厂商数据（`'OD' 0x01 "ip:port|token|id"`）里的端点。
  - B2 免输 IP 信令：作为 GATT central 读取 `Endpoint`（`ip:port`）、`Token`、`DeviceId`；mDNS 找回失败后在开启 `bleDiscovery` 时按 `deviceIds` 匹配（节流 1 次/分钟）更新配置并重连。
  - B3 反控补充通道：`Command` characteristic 写入 ASCII 命令（`wake` / `reconnect` / `ping`）与二进制指针/键盘控制帧。
  - B4 链路探测：RSSI 平滑均值与距离分级（`near` / `room` / `far` / `edge`）。
  - 所有 GATT 异步操作都在独立 MTA 工作线程执行并带超时，蓝牙栈卡死不会拖住发送线程。
  - 新增一次性命令 `--ble-self-test`、`--ble-scan [seconds]`、`--ble-probe <addr>`、`--ble-command <addr> <cmd>`。
- **版本资源**：`resources.rc` 增加 `VERSIONINFO`（1.0.0.0），`CMakeLists.txt` 设置 `project(... VERSION 1.0.0)`。

### 已知边界

- **B1–B4 端到端依赖 iPad 端 BLE 服务**：当前上游 OpenDisplay 接收端不广播也不提供本服务，因此 Windows 侧能力完整但需 iPad 端配套实现契约（UUID 与帧格式见 README「Optional Bluetooth LE discovery and fallback」一节）后才能端到端工作。
- B3 的 BLE HID 键盘鼠标原生广播（操作系统级蓝牙鼠标键盘配对）需要 iPad 作为 HID host 的角色与系统能力，Windows 端目前提供的是 GATT `Command` 帧通道而非系统 HID 设备仿真。
- 配套液态玻璃 GUI（`../opendisplay-win-gui`，Rust + egui）为本仓库外独立目录的伴随工具，不与发送端一起 commit 进上游分支；尚未做 GUI 的 release 构建（dev 构建与 56 项单元测试已通过）。
