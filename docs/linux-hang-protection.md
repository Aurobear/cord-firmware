# Linux 侧卡死防护（需求记录）

更新于 **2026-11-12**。本文记录"为什么 cord-firmware 要关心 Linux 卡死"，以及后续
在 M7/M33 侧做防护时要满足的判据。来源是 cord-bsp 的 EtherCAT 用户态直通模块
（`modules/ecat-enetc4`）在 FRDM-i.MX95 上的三次真实挂死。

## 1. 背景：Linux 会被驱动搞挂

三次事件都发生在 IgH 主站（内核主站）通过我们的驱动收发帧时：

| # | 触发 | 现象 | 根因 |
| --- | --- | --- | --- |
| 1 | 每次 `ec_poll` 读链路 | 掉网数分钟，自愈 | `phy_read_status`（MDIO，会睡眠）被放进 `ec_poll`；IgH 在持锁上下文调用它 |
| 2 | `ethercat slaves` 触发发送 | 掉网数分钟，自愈 | 驱动在 TX 回收路径里 `dev_warn()`；PREEMPT_RT 下 printk 会走控制台锁 |
| 3 | 同上（修完前两条后） | **整机复位**（uptime 归零） | `ndo_start_xmit` 里 `dev_kfree_skb()` 释放了主站 `tx_skb[]` 环里的 skb → UAF → 空指针 |

第 3 次是唯一一次触发整机复位；前两次是内核 stall，靠 stall 结束自愈。

## 2. 现有兜底：整片 SoC 复位

```
/sys/class/watchdog/watchdog0 : i.MX7ULP watchdog, timeout=60s, active
systemd RuntimeWatchdogUSec=1min  ← 正在喂狗
```

内核卡死后 systemd 不再喂狗，约 60 秒后整片 SoC 复位。**M7 也会一起重启。**

如果 M7 将来承担控制任务，这条路径不可接受：Linux 的一个驱动 Bug 会导致
M7 侧的实时任务被无差别重启。

## 3. 目标

1. **只复位 AP（A55 cluster）**，M7/SM 保持运行，rpmsg 端点重新建立后继续工作
2. **可分级**：先记录/告警，再复位；不要一上来就整机重启
3. **可判据**：能区分"Linux 卡死"与"M7 自己卡死"，两者的处置不同

## 4. 可用机制（已核实，不是设想）

### 4.1 SM（跑在 M33）支持按域复位

`cord-bsp/source/boot/imx-sm/boards/mcimx95evk/sm/brd_sm.c:274` 实现
`LMM_REACT_LM_RESET`：按 Lifecycle Manager 域复位。配置已在
`cord-bsp/source/boot/imx-sm/configs/mx95evk.cfg`：

```
418: WDOG5            OWNER
433: FAULT_M7_LOCKUP  OWNER, reaction=lm_reset
434: FAULT_M7_RESET   OWNER, reaction=lm_reset
437: FAULT_WDOG5      OWNER, reaction=lm_reset
```

即：**SM 具备"复位某个 LM 域"的能力**。**已实测（2026-11-13）确认只复位 AP**：

```
# 1) 让 systemd 交出看门狗（临时 drop-in + daemon-reexec）
# 2) 用一个只打开、不喂狗的进程武装 /dev/watchdog0（timeout=60s）
# 3) 抓 /dev/ttyACM1（SM 调试口）
Reset LM 2, reason=fccu, errId=19
```

AP 约 63 s 后掉线、约 41 s 后重新启动（`journalctl` 有 -1/0 两段）；SM 只打印上述一行，
没有 `Reset LM 1`（M7）也没有 `sys_reset`，复位后没有再次打印 SM 启动横幅。
**注意**：这条路径只回答"谁来复位"，不回答"怎么发现 Linux 半死"——喂狗仍由 systemd
无条件执行，本文 §7 第 1 条（喂狗语义）才是检测侧要改的地方。

### 4.2 cord-firmware 侧已有跨核底座

`lib/intercore`（message/link/clock/region）+ `apps/node` 的三条通道（echo /
control / latency）复用同一个 `rpmsg-raw` 端点。加一条 `heartbeat` 通道即可承载
"Linux 心跳 → M7 判活"，业务不动 link/clock。

## 5. 两个候选方案

| | A：SM 直接看护 WDOG5 | B：M7 心跳看护 |
| --- | --- | --- |
| 谁判活 | SM（M33 固件） | M7 应用 |
| 触发 | Linux 喂 WDOG5，超时 SM 复位 AP | Linux 周期发 heartbeat，M7 超时请求 SM 复位 AP |
| 改动 | 使能 WDOG5 + 给 Linux 一个 watchdog 设备 | cord-firmware 新增通道 + Linux 客户端 + SM 复位调用 |
| 优点 | 简单、不占 M7 | 可分级、可记录现场、可只告警 |
| 缺点 | 粒度粗，无法区分卡死类型 | 需要两端协议与超时参数调优 |

建议顺序：先做 A 验证"只复位 AP"这件事能成立（这也是 `status.md` C1/C2 的内容），
再用 B 补分级与现场记录。

## 6. 验收判据（草案，需在实现时细化）

1. Linux 侧制造确定性的卡死（`echo c > /proc/sysrq-trigger`，或驱动里主动自旋），
   **期望**：AP 复位、`uptime` 归零；**M7 uptime 连续**、M7 侧日志有"因心跳超时
   复位 AP"的记录
2. 复位后 `/dev/rpmsgN` 重新出现，`apps/node` 的 echo 通道恢复 500/500
3. 对照：M7 自己崩溃（现有的 fault-inject 用例）时**不**复位 AP
4. 连续 3 次，行为一致；SM 不进入 sys_reset

## 7. 已知风险（实现时必须处理）

- 心跳发送线程不能被 EtherCAT 的 RT 线程饿死（否则正常运行时误复位）：
  要么放在独立 CPU/优先级，要么用"内核看门狗设备"而不是用户态线程
- 复位超时要与 1 kHz 周期共存：超时 < 1 s 会把正常抖动误判为卡死
- 复位后 Linux 重新走完整启动链，M7 侧要清理与旧 rpmsg 端点相关的状态

## 8. 与现有文档的关系

- `docs/status.md` §4.3 第 6 条与 §5 C1/C2 是本文 §4.1 的执行项
- 本文不重复 M7 底座的能力边界、延迟数据与故障注入结果
- cord-bsp 侧的驱动修复与静态检查（`scripts/ec/check-ecat-poll.sh`）负责"别写错"，
  本文的防护负责"写错了谁收尾"，两者互补
