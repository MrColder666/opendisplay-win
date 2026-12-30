# Changelog

## [v1.0.5] - 2026-12-30

### 新增

- 新增一次性命令 `--restore-main-desktop`（GUI 诊断页「停用虚拟屏并收回窗口到主屏」按钮调用）：把 MTT 虚拟头从桌面拓扑中移除并持久化到 CCD 数据库，写入驱动 XML `<count>0</count>`（不强制重启驱动、不弹 UAC，下次驱动重载/重启后不再自动生成空闲虚拟屏），并把漂出主屏的应用窗口救回主屏工作区。

### 修复

- 修复 MTT 驱动 disable/enable 重载后 GDI 设备名（`\\.\DISPLAYn`）重排导致把 iPad 竖屏分辨率/旋转误设到物理主屏的问题：`ExistingMonitor` 全部改模式/方向/位置/刷新率入口增加硬保护，凡带 `PRIMARY` 标志或 adapter 不是 MTT（`Virtual Display Driver`/`MttVDD`/`MTT`）的目标一律拒绝并记日志。
- 修复未启用副屏（甚至未运行 OpenDisplay）时，MTT 虚拟驱动因配置中残留 `<count>1</count>` 在显示器重枚举/重启后自行把虚拟屏接回桌面，导致新打开的应用窗口全部跑到主屏右侧不可见的虚拟桌面坐标里的问题：
  - 退出 OpenDisplay（`ShutdownMttVddForExit`）统一走 `DisableIdleMttVdd`：完整拆除虚拟头、从活动 CCD 拓扑摘除 MTT 路径并持久化、把驱动 `<count>` 归零并持久化，不再只拆桌面而留 `<count>=1` 隐患。
  - 拆屏完成（CDS detach）及托盘启动检测到残留头时自动调用窗口救援，把所有中心点不在当前任何活动显示器上或可见面积不足 1/4 的应用窗口拉回主屏居中；最小化窗口保留最小化状态但修正其 `rcNormalPosition` 恢复坐标，防止下次恢复再跳回虚拟屏。
- 配套 GUI 升至 `v1.0.5`：修复 GUI 以控制台子系统编译导致从开始菜单/双击启动时弹出黑色命令行窗口的问题，改为纯 GUI 窗口子系统；命令行 `--help` 仍可通过附加父终端正常打印。GUI 发送端查找与持久化配置均指向安装目录内的 `opendisplay-win.exe`。

## [v1.0.4] - 2026-12-29

### 修复

- 修复 iPad 睡眠/锁屏（Bonjour 睡眠代理代答 TCP 三次握手）导致发送端 TCP 显示 `connected` 却在 `waiting for hello` 永久阻塞、唤醒 iPad 后也无法自动恢复的问题：首条 `hello` 阶段加 8 秒 `SO_RCVTIMEO`，超时自动断开按退避重拨，进入串流后恢复阻塞读。

### 变更

- `tools/install_start_menu.py` 改为优先定位脚本所在安装目录（或 `--dir` 指定目录）下的 `opendisplay-win-gui.exe`，不再写死工作区 `shared/` 路径，安装到任意目录后均可直接注册开始菜单快捷方式。
- GUI 同步升至 `v1.0.4` 并以 Release 优化构建打包；发布产物统一包含 `opendisplay-win.exe`、`opendisplay-win-gui.exe`、`app.ico`、`install_start_menu.py`、`README.md`、`CHANGELOG.md` 与 `LICENSE`。

## [v1.0.3] - 2026-12-29

### 新增

- VPN / IPv4 阻断容错：新增 `Connection::ConnectHosts` 并发双栈连接（IPv4 与 mDNS 主机名解析出的 IPv6 链路本地 `fe80::` 同时发起握手，先到先得），UDP 光标通道跟随 TCP 实际连上的对端地址与地址族。当 iPad 开启全局 VPN 吞掉 IPv4 TCP 回程包时，发送端自动尝试经 IPv6 链路直连。
- 默认扩展模式：新配置（或未写 `ipadSide` 的旧配置）默认 `ipadSide="right"`，副屏默认放在主屏右侧作为独立扩展屏，不再默认克隆主屏。`ApplyDualScreenLayout` 禁止从克隆路径继承主屏共享源分辨率，并新增主屏分辨率守护——每次改双屏排版前后校验主屏宽高/刷新率/方向，若被系统改动立即还原。`--dual-screen left|right` 会把所选布局写入 `config.json` 的 `ipadSide`，让托盘自动排版在重连后继续保持扩展而不退回克隆；副屏已处于竖屏扩展时重复执行不再拉回横屏。

### 修复

- 修复旋转在检查「是否克隆」之前就清掉 `pendingSurface.valid` 导致解克隆后不再自动转竖屏的问题；克隆期间保留待旋转请求并只记一次提示日志，解克隆后自动完成旋转。
- 修复 `EnsureMonitorSurface` 切换 MTT 原生竖屏模式失败、编码器 1.5 秒后被拉回横屏的问题：优先枚举并原样应用驱动注册的原生 `DEVMODE`（MTT 原生竖屏 `dmDisplayOrientation` 为 `0`），优先动态应用（`flags=0`）再回退 `CDS_UPDATEREGISTRY`，不再强塞 `DM_DISPLAYORIENTATION`。
- GUI：发送端未运行时，设备卡片明确显示「发送端未运行」并说明当前展示的是历史日志，不再把两小时前的重试记录当成正在连接；卡片新增「启动并连接」一键拉起按钮；克隆提示卡新增「解克隆放右侧」按钮。

## [v1.0.2] - 2026-12-29

### 新增

- 应用图标：`assets/logo.svg` 风格的多分辨率 `app.ico`（16–256px），同时嵌入发送端 `opendisplay-win.exe` 与 GUI `opendisplay-win-gui.exe`。
- GUI 无边框窗口任务栏/Alt-Tab 图标与系统托盘图标统一改用该图标。
- 支持安装到 Windows「开始」菜单：在开始菜单程序目录创建 `OpenDisplay Win.lnk` 快捷方式（指向 GUI，自动找到同目录的发送端）。

### 修复

- 修复 GUI 右下角 toast 提示在 `Area` 内误用 `Layout::bottom_up` 导致卡片被拉满整窗高度、遮挡右侧内容区的问题；改为紧凑 `top_down` 布局，固定在状态栏上方右对齐。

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
