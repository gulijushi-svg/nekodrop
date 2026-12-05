# RTL8852BE 并发 Wi-Fi（5 GHz）架构设计与四 Agent 协作契约

## 1. 背景与目标

当前 `nekodrop` 的 Realtek 后端（`nekodrop-radio-rtl.exe`）仅支持独占模式（Exclusive）：启动 AWDL 时会禁用 Windows 原生 Wi-Fi 网卡，导致用户断网；同时 RTL8852BE (`PCI\VEN_10EC&DEV_B852`) 此前因 `HalKestrel::coex_mac_init()` 未正确配置 BT-Coex，导致片上 BLE 广播被静默。

本分支（`feat/rtl8852be-concurrent`）在保留 **RTL8852BE BT-Coex 修复** 与 **RTL8852CE (`10EC:C852`) 零回归** 的前提下，参照 `mtradio` + `iwxradio/stashared` 架构新增 `rtlradio/` 并发后端，实现 **AWDL + 5 GHz Wi-Fi STA 时分并发（TDD）**。

---

## 2. 总体架构

```
app/service/ (C# .NET 8)
  ├── CardCatalog.cs       ── 解锁 8852BE Concurrent (仅 5 GHz)
  └── RadioBackends.cs     ── 启动 nekodrop-radio-rtl.exe 与 IPC/TAP 控制
         │
         ▼
rtlradio/ (C++20, nekodrop-radio-rtl.exe)
  ├── radio_rtl_main.cpp   ── TDD 双信道调度主循环 + IPC + TAP 桥接 (dsh)
  ├── rtl_station.{h,cpp}  ── 802.11 STA 状态机 / WPA2 / WPA3 / Null 保活 (Cursor)
  │      ▲ 仅依赖 rtl_hw.h + iwxradio/stashared
  ├── rtl_hw.h             ── 冻结硬件抽象契约 (纯 C++20, 无 devourer 头)
  └── rtl_hw_devourer.cpp  ── devourer / HalKestrel / PcieDmaAx 适配实现 (Anti)
```

---

## 3. 四 Agent 文件归属矩阵（Strict Ownership）

| Agent | Worktree | Branch | 专属可写文件 | 禁止修改 |
| :--- | :--- | :--- | :--- | :--- |
| **Agent 1: Anti** | `d:\nekodrop-dev\wt-anti` | `feat/rtl8852be-hal` | `rtlradio/src/rtl_hw_devourer.cpp` | `rtl_hw.h`, `rtl_station.*`, `radio_rtl_main.cpp`, `CMakeLists.txt`, `app/**`, `scripts/**`, `.github/**` |
| **Agent 2: Cursor** | `d:\nekodrop-dev\wt-cursor` | `feat/rtl8852be-sta` | `rtlradio/src/rtl_station.h`, `rtlradio/src/rtl_station.cpp` | `rtl_hw.h`, `rtl_hw_devourer.cpp`, `radio_rtl_main.cpp`, `CMakeLists.txt`, `mtradio/**`, `iwxradio/**`, `app/**` |
| **Agent 3: dsh** | `d:\nekodrop-dev\wt-dsh` | `feat/rtl8852be-daemon` | `rtlradio/CMakeLists.txt`, `rtlradio/src/radio_rtl_main.cpp` | `rtl_hw.h`, `rtl_hw_devourer.cpp`, `rtl_station.*`, `app/**`, `scripts/**`, `.github/**` |
| **Agent 4: WorkBuddy** | `d:\nekodrop-dev\wt-workbuddy` | `feat/rtl8852be-service-ci` | `app/service/CardCatalog.cs`, `app/service/RadioBackends.cs`, `app/service/Card.cs`, `.github/workflows/build.yml`, `scripts/fetch-deps.ps1`, `scripts/patch-radio-rtl.py` | `rtlradio/**`, `mtradio/**`, `iwxradio/**` |

---

## 4. 冻结契约与符号约定

### 4.1 硬件抽象契约：`rtlradio/src/rtl_hw.h`
- 命名空间：`rtlradio`
- 核心类型：`RtlRxFrame`, `RtlTxRate`, `RtlTxStats`, `RtlIdentityMode`, `IRtlHw`
- 工厂函数：`std::unique_ptr<IRtlHw> create_devourer_hw();`
- 头文件约束：仅允许标准库 `<array>`, `<cstddef>`, `<cstdint>`, `<functional>`, `<memory>`, `<string>`，禁止引入任何 Windows 或 `devourer` 头文件。

### 4.2 STA 状态机契约：`rtlradio::RtlStation`（Cursor 实现，dsh 调用）
`rtlradio/src/rtl_station.h` 须声明 `class RtlStation : public StaDevice`（继承 `iwxradio/src/sta_device.h`），对齐 `MtStation` 公共接口：
- 构造：`RtlStation(IRtlHw &hw, ...)`（与 `radio_rtl_main.cpp` 日志回调约定一致）
- 信道切换与保活：`void on_channel(bool here)`, `bool send_null(bool sleep)`
- 收发与轮询：`bool receive(const RtlRxFrame &frame)`, `bool take(RxFrame &out)`, `void tick()`
- 状态查询：`joined()`, `associated()`, `here()`, `channel()`, `width()`, `ap()`, `stats()`
- `StaDevice` 虚函数覆写中：**`sta_add_rx_ba(...)` 首版必须直接返回 `false`**。

---

## 5. 硬件红线与首版范围

1. **BT-Coex 保活红线**：必须完整保留 `scripts/patch-radio-rtl.py` 对 `HalKestrel::coex_mac_init()` 的 `BTC_ANT_FREERUN`（`GNT_WL=1, GNT_BT=1`）及 `pcie_deinit()` 释放逻辑。
2. **RTL8852CE 零回归**：所有 8852BE 差异化逻辑必须由 `IRtlHw::is_8852b()` 门控，`10EC:C852` 原有逻辑不得破坏。
3. **5 GHz 首版限制**：
   - 首版仅支持 **5 GHz STA 并发**（`StationOn24GHz = false`）。
   - 若用户 Wi-Fi 处于 2.4 GHz，C# 服务层应拦截并发并给出明确提示或回退 Exclusive 模式。
4. **BA CAM 限制**：`KestrelFw::fw_ba_cam()` 仅支持 8852C，8852B 上禁止启用 RX BA CAM（`accept_block_ack()` 与 `RtlStation::sta_add_rx_ba()` 均返回 `false`）。

---

## 6. 里程碑与合入顺序

- **M1（各分支独立编码）**：四位 Agent 在各自 worktree 完成实现并提交本地分支。
- **M2（集成与 GitHub Actions 编译）**：按以下顺序合入 `feat/rtl8852be-concurrent` 并推送触发 `windows-latest` CI：
  1. `feat/rtl8852be-hal` (Anti)
  2. `feat/rtl8852be-sta` (Cursor)
  3. `feat/rtl8852be-daemon` (dsh)
  4. `feat/rtl8852be-service-ci` (WorkBuddy)
- **M3（实机联调）**：下载 CI 产出的 `nekodrop-radio-rtl.exe` 与 `nekodrop.exe`，在 RTL8852BE + Windows 11 5 GHz Wi-Fi 环境下实测：
  - Wi-Fi 不断连（与 iPhone 互传期间可正常访问网页）
  - BLE 广播与发现正常（BT-Coex 不被静默）
  - 退出 nekodrop 后系统 Wi-Fi 正常恢复
