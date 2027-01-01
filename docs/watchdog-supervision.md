# 看门狗看护设计（AP 通用存活看门狗 + M7 看门狗）

状态：**第五版（第四轮评审后修订）**。2026-11-14。关键决定：AP 侧用"内核 lockup 检测器导出事件
+ debugfs 驱动"，rt5 上把隔离核 CPU5 显式纳入检测（`watchdog_cpumask`）；M7 侧用 Zephyr
`task_wdt` + WDOG5；rt5 与 cobalt 两个 flavor 都要维护。目标是长期自维护并最终进主线。

本版闭合的评审 blocker：本地补丁与 `check-linux` 校验链冲突（改 `--extra-patch` 白名单）、
WDOG32 arm 序列（UNLOCK→CNT、TOVAL 先于 CS、必须 PRES=256）、M7 硬件兜底余量（20→150 ms）、
`HARDLOCKUP_DETECTOR` 两个选项都必须写；并订正了单核卡死总延迟（30 s）、
cobalt 隔离核的 cpumask 推理（裸 `isolcpus` 不设 `HK_FLAG_KERNEL_NOISE`）与
"cobalt 检测退化"的两种情形。
关联：`docs/linux-hang-protection.md`（需求与三次挂死记录）、`docs/status.md` §4.3 第 6 条（AP 只复位已实测）。

## 1. 谁用哪个看门狗

```
        ┌──────────────────────────── SM (M33, LM0) ────────────────────────────┐
        │  WDOG1 0x442D0000 / WDOG2 0x442E0000                                  │
        │  由 BRD_SM_TimerTick 自喂（brd_sm.c:236-239），切 FCCU 模式（:180）     │
        │  兜底：BRD_SM_SystemReset → WDOG_ANY → PMIC（:484），只放行 WDOG2       │
        └───────────────┬───────────────────────────────────────┬──────────────┘
      FAULT_WDOG5 → lm_reset LM1                     FAULT_WDOG3/4 → lm_reset LM2
        ┌───────────────┴──────────────┐          ┌─────────────┴───────────────┐
        │  M7 (LM1, Zephyr)            │          │  AP (LM2, Linux)            │
        │  WDOG5 0x424B0000 / NVIC 79  │          │  WDOG3 0x42490000 / GIC 77  │
        │  ← 新增：health 线程喂        │          │    ← systemd，60 s，无条件喂 │
        │                              │          │  WDOG4 0x424A0000 / GIC 78  │
        │                              │          │    ← 新增：liveness-wdt 独占 │
        └──────────────────────────────┘          └─────────────────────────────┘
```

| 域 | 看门狗 | 基址 / 中断 | 超时后动作 | 现状 |
| --- | --- | --- | --- | --- |
| SM (LM0) | WDOG1/2 | 0x442D0000 / 0x442E0000 | FCCU → 视反应 | 已在跑 |
| M7 (LM1) | **WDOG5** | 0x424B0000 / NVIC 79 | `FAULT_WDOG5 → lm_reset LM1` | 仅配置，未启用 |
| AP (LM2) | WDOG3 | 0x42490000 / GIC 77 | `FAULT_WDOG3 → lm_reset LM2` | 已实测 |
| AP (LM2) | **WDOG4** | 0x424A0000 / GIC 78 | `FAULT_WDOG4 → lm_reset LM2` | 本次新增 |

依据：`mx95evk.cfg:418,437`（WDOG5 属 M7 EENV）、`:518-519,546-547`（PERLPI/FAULT_WDOG3/4 属 A55 区块）、
`:892-893`（WDOG3/4 OWNER）；基址 `MIMX9596_cm7_COMMON.h:3365-3390`（WDOG5=0x424B0000）、
`MIMX9596_cm7_COMMON.h:168`（`WDOG5_IRQn=79`）；Linux 节点 `imx95.dtsi:791,801`。

> 风险：`LMM_SystemLmReset` 失败时 `DEV_SM_FaultComplete` 会走 FCCU delayed reaction → PMIC 整机复位
> （`dev_sm_fault.c:120-137` + `eMcem_Cfg.c:184-186`）。因此"只复位本域"是**有条件**结论，日志里
> 必须能区分 `Reset LM n` 与 `Board/sys_reset`。

## 2. M7：用 Zephyr `task_wdt` + WDOG5

### 2.1 硬件与绑定（按评审修正）

- WDOG5 基址 **0x424B0000**（`MIMX9596_cm7_COMMON.h:3384`）、NVIC **79**（`:168`）。
- 绑定为 **`nxp,wdog32`**（`drivers/watchdog/wdt_mcux_wdog32.c`），**不是** `nxp,imx-wdog`（那是 imxRT 版图）。
- **时钟必须用 fixed-clock 的 LPO，不能用 SCMI 总线时钟**：驱动用
  `clock_control_get_rate()` 换算 TOVAL 并写入 **uint16**（`wdt_mcux_wdog32.c:130-131,155`），
  `IMX95_CLK_BUSWAKEUP` 是总线根时钟（约 133 MHz），换算后溢出截断：div=1 时
  `133e6×420/1000 = 55 860 000`，取低 16 位得 23 328 → 实际 **≈0.18 ms**；div=256 时得到 21 595 →
  **≈41.6 ms**。两种都会让板子进入复位循环（文档旧版写的"15 ms"不可复现，已订正为上述区间）。
  A55 dtsi 已有范式：`lpo_clk: lpo32k { compatible="fixed-clock"; clock-frequency=<32000>; }`。
  M7 侧需要新增同样的节点（M7 dtsi 目前没有 wdog/ lpo_clk 节点）。
- 驱动**忽略 `cfg->flags`**（`install_timeout()` 全文不读 flags）→ `WDT_FLAG_RESET_SOC` 是 no-op；
  真正的复位路径是硬件：`CS.INT=0`（`task_wdt` 传 `callback=NULL`）→ 到期产生 WDOG 复位请求 →
  FCCU 故障 → SM。SM 侧映射：`DEV_SM_FAULT_WDOG3/4/5 = 19/20/21`（`dev_sm_fault.h:82-84`），
  且 SM 已把 WDOG3/4/5 从 SRC warm-reset 掩掉（`system_MIMX95_cm33.c:78-88`），
  `WDOG_ANY` 只放行 WDOG2（`board.c:44,409`）⇒ **不会变成整片复位**。

```dts
/ {
        lpo32k: lpo32k {
                compatible = "fixed-clock";
                clock-frequency = <32000>;
        };
};

/* M7 dtsi 里没有 &wdog5 标签，必须新建节点；reg 大小按 A55 的 wdog3/4 取 0x1000 */
&nvic { };

/ {
        wdog5: watchdog@424b0000 {
                compatible = "nxp,wdog32";
                reg = <0x424b0000 0x1000>;
                interrupts = <79 0>;
                interrupt-parent = <&nvic>;
                clocks = <&lpo32k>;
                clk-source = <1>;      /* LPO */
                clk-divider = <256>;   /* 与 i.MX93/94 硬件变体的 prescaler_enable 一致：32 kHz/256 ≈ 125 Hz */
                status = "okay";
        };
};
```

### 2.2 框架与通道

| 项 | 取值 | 说明 |
| --- | --- | --- |
| 框架 | `subsys/task_wdt` | 通道判定 + 硬件兜底喂狗都在框架里 |
| `CONFIG_TASK_WDT` | y | 注意它会 `select REBOOT`（`Kconfig:7`），镜像面变化要写进变更说明 |
| `CONFIG_TASK_WDT_HW_FALLBACK` | y（默认） | 由框架喂 WDOG5，我们不再自己 arm |
| `CONFIG_TASK_WDT_CHANNELS` | **2** | 至少 2：一个给 `task_wdt` 的后台喂狗通道，一个给应用健康通道 |
| `CONFIG_TASK_WDT_MIN_TIMEOUT` | **400** | 必须**严格小于**最小通道超时（400 < 500）；等于会让首次到期走后台通道并多喂一次 |
| `CONFIG_TASK_WDT_HW_FALLBACK_DELAY` | **150** | 硬件狗超时 = MIN_TIMEOUT + DELAY = 550 ms ⇒ 相对 400 ms 喂狗周期有 **150 ms** 余量（旧值 20 ms 只有 5% 余量，低于 LPO 精度假设，会稳态误复位） |
| 通道 | 1 个，500 ms | 低优先级线程每 150 ms `task_wdt_feed()` |
| 线程 | `K_PRIO_PREEMPT(10)`（低于 `main` 的 0） | 被更高优先级线程霸占时拿不到时间片 → 通道超时 |
| 超时 callback | 注册（仅日志） | **不是**为了复位域安全：`sys_reboot(SYS_REBOOT_COLD)` 在 Cortex-M 上是 `NVIC_SystemReset`
（`arch/arm/core/cortex_m/scb.c:41-46`）→ SRMASK 掉 → `FAULT_M7_RESET → lm_reset LM1`，同样只复位 LM1 |

初始化约束（评审 A3）：

```c
if (!device_is_ready(wdt)) { LOG_ERR("wdt not ready"); /* 视为致命 */ }
ret = task_wdt_init(wdt);
if (ret) { LOG_ERR("task_wdt_init failed: %d", ret); return; }   /* 否则静默无狗 */
health_ch = task_wdt_add(500, on_channel_timeout, NULL);
if (health_ch < 0) {
        LOG_ERR("task_wdt_add failed: %d", health_ch);
        return;      /* 没有通道 = 没有看护，必须当致命处理并上报 */
}
```

### 2.3 已知限制（必须写进 README）

1. **多通道会削弱硬件兜底**：`schedule_next_timeout()` 每次被任何 `task_wdt_feed()` 触发都会
   `wdt_feed()`（`task_wdt.c:84-88,248`）。所以将来加第二个业务通道后，只要有一个通道还活着，
   硬件狗就一直被喂——健康通道死亡只剩日志。要么保持**单通道**，要么接受"只有全部通道都死才复位"。
2. **通道超时到硬件复位的实测延迟** = 最后一次喂狗 + 420 ms ≈ 0.9 s（不是 0.42 s）。
3. **CM7 debug halt 时 SM 会门控 WDOG5**（`board.c:420-422`，`IPG_DEBUG_CM7 = WDOG5_MASK`）→ 调试期间挂死不会被狗发现。
4. 没有可用的 `timeleft`：只能用 `WDOG_CNT` 回读验证。
5. **JTAG 调试会被看护打断**：`task_wdt` 调 `wdt_setup(dev, 0)`，驱动据此置
   `enableDebug = true`（`wdt_mcux_wdog32.c:103`，即 debug halt 时**继续计数**），而 SM 又把
   `IPG_DEBUG_CM7` 屏蔽掉（`board.c:420-422`）——两层叠加的结果是：用 JTAG 停下 M7 后，
   WDOG5 仍会在约 0.95 s 后复位它。调试期间要么临时关掉 `CONFIG_TASK_WDT`，要么接受"一停就被复位"。
6. 推迟到一期之后：`CONFIG_TASK_WDT` 会 `select REBOOT`（`Kconfig:7`），镜像面变化需写进变更说明。

## 3. AP：内核 lockup 检测器 + debugfs 驱动（评审后修订）

### 3.1 前置：检测器必须真的编进去

`CONFIG_SOFTLOCKUP_DETECTOR is not set`（`out/linux/rt/build/.config`）+ `config/linux/rt.config` 里没有任何
lockup 开关 ⇒ 任何"读计数"的方案在默认配置下都是**零防护**（计数恒 0）。所以改动项第一条是内核 config：

| 改动 | 值 | 理由 |
| --- | --- | --- |
| `CONFIG_SOFTLOCKUP_DETECTOR` | y | 唯一的检测来源。**落在 `config/linux/imx95.config`（rt 与 cobalt 共享的板级基线）**，不要只写进 `rt.config` —— 后者只是 rt 的叠加层（`Makefile:38,48`） |
| `CONFIG_HARDLOCKUP_DETECTOR` | y（**必需**） | irqs-off 硬锁死只能靠它；softlockup 的 hrtimer 是 `HRTIMER_MODE_REL_PINNED_HARD`，中断关掉时它自己也跑不了 |
| `CONFIG_HARDLOCKUP_DETECTOR_BUDDY` | y（**必需**，且必须先写上一行） | 本机无 `ARM64_PSEUDO_NMI`，buddy 是唯一可用的硬锁后端。注意 `BUDDY` **depends on** `HARDLOCKUP_DETECTOR`（`lib/Kconfig.debug:1227-1233`）：只写 BUDDY 会被 `olddefconfig` 丢弃，`Makefile:242-243` 的逐行强校验直接让构建失败 |
| `softlockup_panic` | **0（硬约束）** | 非 0 时内核先 panic → PSCI `FULL_RESET` → 整片复位，方案目标被内核自己打断 |
| `watchdog_thresh` | 5（sysctl） | 检出延迟 `2×thresh` = 10 s；`sample_period = 2×thresh/5` = 2 s |
| `watchdog_cpumask` | **含 CPU5** | 默认 nohz_full 核被排除（`kernel/watchdog.c:1388-1391`）；本机 `nohz_full=5` 正是 EC 线程所在核 |

`watchdog_cpumask` 与 `watchdog_thresh` 落到 rootfs 的 sysctl drop-in（与现有
`config/rootfs/systemd/10-watchdog.conf` 并列），并在启用前**实测** cyclictest
（隔离 vs 纳入检测的抖动差，历史数据 47/52 µs vs 56/65 µs，差约 10–13 µs）。

### 3.2 内核补丁：导出**已有**计数（不新增计数）

内核已有 `softlockup_count` / `hardlockup_count` 并已导出到 sysfs（`kernel/watchdog.c:85-99,395-409`），
但模块拿不到（`static`）。补丁只做两件事：

```c
/* kernel/watchdog.c */
u64 lockup_detector_events(void)          /* 返回 softlockup_count + hardlockup_count */
{
        return (u64)READ_ONCE(softlockup_count) + READ_ONCE(hardlockup_count);
}
EXPORT_SYMBOL_GPL(lockup_detector_events);
EXPORT_SYMBOL_GPL(watchdog_thresh);       /* 模块需要读阈值做一致性检查；现在没导出 */

/* include/linux/nmi.h */
#if IS_ENABLED(CONFIG_LOCKUP_DETECTOR)
u64 lockup_detector_events(void);
#else
static inline u64 lockup_detector_events(void) { return 0; }
#endif
```

要点（评审 B）：
- 计数在 `++softlockup_count` / `++hardlockup_count` 处自增（`:866-869`、`:232-234`），**不要**放在 printk 之后
  （有 `soft_lockup_nmi_warn` / `warned` 早退，放后面会漏计甚至永不增长）。
- `events` 语义是"报告次数"，不是"事故次数"（hardlockup 在 `warned` 之后仍会自增）——debugfs 要写清。
- 32 位内核上 `u64` 读会撕裂；本机 arm64 无碍，patch 里注明前提。

**本地补丁的校验链问题（必须实现，否则构建链红）**：`linux-rt.py` 的 verify 要求"改动文件 ⊆ RT manifest"
（`scripts/linux/linux-rt.py:76-93`），`linux-cobalt.py` 更是集合完全相等比较
（`scripts/linux/linux-cobalt.py:24-28`），而 `kernel/watchdog.c`/`include/linux/nmi.h` **不在**任何 manifest 里。
所以"先 check 再 apply"在当前链路上不可行（apply 之后连 `make check-release` 都会红）。

采用方案：给两个脚本加 **`--extra-patch <file>`**（或 `LOCAL_PATCHES` 环境变量）白名单——
verify 时把该补丁触及的路径从"未记录改动"里剔除，apply 时在固定 overlay 之后再打；
`Makefile` 用变量传入（`LOCAL_WDT_PATCH ?=`），并写进 `patches/linux/local-lockup-events/README.md` 的应用顺序。
替代方案（不推荐）：把补丁并进两个 bundle 的 `manifest.json`/`prepared-source.json` 并重算
`SHA256SUMS`——会让"上游 overlay"与"我们的改动"混在一份哈希清单里，升级时难以区分。

### 3.3 驱动：**不注册 `watchdog_device`**，只做 debugfs + 停喂

评审 B 的四条破坏路径决定了不能走 watchdog core：

| watchdog core 行为 | 后果 |
| --- | --- |
| `open /dev/watchdogN` → `WDOG_HW_RUNNING` → core 每 timeout/2 自动 ping（`watchdog_dev.c:271,204-215`） | latch 失效，永远不复位 |
| `watchdog_open/close` 后引用计数泄漏（`watchdog_dev.c:973-983`） | 模块再也卸不掉 |
| 声明 `WDIOF_MAGICCLOSE` + 用户态写 `'V'`（`:955-965`） | 任何人能替我们关狗，绕过 `enable` |
| probe 时若 `CS.EN` 已为 1 → `WDOG_HW_RUNNING` + `__module_get`（`:1094-1103`） | 模块永久不可卸 |

所以驱动形态（**不注册 `watchdog_device`，只 debugfs + 停喂**）：

```
DT:  &wdog4 { status = "disabled" };                  /* 不让 imx7ulp_wdt 绑定 */
     liveness-wdt@424a0000 {
             compatible = "bsp-lab,liveness-wdt-imx-wdog32";  /* 变体走 compatible 链；前缀用本仓库自有，
                                                                 不用 linux,（未注册前缀，上游会拒） */
             reg = <0x0 0x424a0000 0x0 0x1000>;               /* 0x1000，与 A55 dtsi 的 wdog3/4 一致 */
             clocks = <&lpo32k_ap>;                           /* 32 kHz fixed-clock，理由同 §2.1 */
     };
```

**arm / refresh / disarm 的寄存器顺序（按 `imx7ulp_wdt.c` 与 `fsl_wdog32.c` 校正）**：

```
arm:
  写 CNT  ← 0xD928C520        /* UNLOCK 写的是 CNT，不是 CS（imx7ulp_wdt.c:117） */
  写 WIN  ← 0                 /* 不启用窗口模式（fsl_wdog32.c:93） */
  写 TOVAL← ticks             /* 必须在 CS 之前写（imx7ulp_wdt.c:245-247） */
  写 CS   ← PRES | UPDATE | CMD32EN | CLK=LPO | EN
refresh:
  写 CNT  ← 0xB480A602        /* 单条 REFRESH；不要把 RCS/ULK 等待放进来 */
disarm:
  写 CNT  ← 0xD928C520        /* UNLOCK */
  写 CS   ← 清 EN（保持 UPDATE=1，否则 CS 是 write-once，写了也不生效）
  回读 CS，要求 EN==0
```

**TOVAL 必须用 PRES=256 的计数频率**：i.MX93/94 的 WDOG32 硬件变体是
`prescaler_enable=true`、`wdog_clock_rate=125`（`imx7ulp_wdt.c:352-356`），即 LPO 32 kHz ÷256 ≈ 125 Hz。
不置 PRES 时 LPO 直接计数（32 kHz），`20000 ms × 32 = 640000` 写进 **16 位 TOVAL** 只剩 50176 ⇒
实际 **≈1.57 s**，每次 refresh 后就复位一次。正确值：

| timeout_ms | PRES | 计数频率 | TOVAL | 上限 |
| --- | --- | --- | --- | --- |
| 20000 | 256 | 125 Hz | 2500 | < 65535 ✓ |
| 30000（第一版调试） | 256 | 125 Hz | 3750 | ✓ |

判据循环：

```
每 poll-ms：events = lockup_detector_events()
            若 events != baseline → action（log 或 停喂）
            否则                 → refresh
```

- `baseline` 必须在 **arm 时**取（计数器跨 insmod 保留，否则"一加载就 latch"）。
- `action`：`log | reset`（两级）。
- 时间线（WDOG4 从**最后一次 refresh** 计时，`timeout_ms=20000`、`thresh=5`）：
  - 单核卡死、poll 仍在 → **10 s** 检出（`2×thresh`）→ 停喂 → **20 s** 后到期 ⇒ **总 ≈30 s**；
  - 全局卡死（poll 也停）→ **20 s** 到期（不依赖计数）；
  - 若 `timeout_ms < 2×thresh×1000`，狗的到期会早于检出 ⇒ 计数通道失效。故默认 20000。
- **`remove()` 在本树的 `struct platform_driver` 是 `void` 返回值**（`include/linux/platform_device.h:272`），
  "返回 `-EBUSY` 拒绝卸载"根本写不出来。可行做法只有两条：
  ① `disarm` 后回读 `CS.EN==0`，失败则 `pr_err` 并把状态留在 debugfs 让人工介入；
  ② 回读失败时 `module_get` 自保（让 `rmmod` 因引用计数失败）。第一版先用 `timeout_ms=30000` 验证 disarm。
- `CS.DBG` 与调试停机：Zephyr 侧已记录 SM 会把 WDOG5 在 CM7 debug halt 时门控
  （`board.c:420-422`，`IPG_DEBUG_CM7 = WDOG5_MASK`）；Linux 侧 WDOG4 没有这层门控，
  本方案**不依赖调试器行为**，但要在 README 里注明"用 JTAG 调试本驱动时狗仍在跑"。
- 一期不做 suspend/resume 与干净 reboot 的狗处理，写进限制。

### 3.4 开关（保持三层，语义细化）

| 层 | 开关 | 关闭后 | 默认 |
| --- | --- | --- | --- |
| 编译 | `CONFIG_LIVENESS_WDT` | 驱动不存在 | `n` |
| DT | 节点 `status` | 不 probe；`&wdog4` 保持 disabled | 板级 |
| 运行期 | `module_param_cb enable` | **disarm**（清 `CS.EN` 并回读校验） | `1` |

补充（评审 B）：
- `enable=0` **不能**实现成"停止刷新"（那是动作，等于主动复位）。
- `enable` 必须用 `module_param_cb`，普通 `module_param` 只改内存变量、不会真 disarm。
- 口径修正：`CONFIG_LOCKUP_DETECTOR=n` + 模块在 + `enable=1` 时，行为**不是**"不比现状差"——
  全局卡死会在 `timeout_ms`（20 s）复位，而现状是 60 s。要如实写成"更激进但更早恢复"。

## 4. 上游策略

### 4.1 主线现状

| 项 | 现状 | 结论 |
| --- | --- | --- |
| `softlockup_count`/`hardlockup_count` | 已有，且已进 sysfs | **不需要新增计数**，只需导出 getter |
| `watchdog_thresh` | 未 `EXPORT_SYMBOL` | 模块读不到，patch 需补导出 |
| `kernel/watchdog.c` 动作出口 | printk / `softlockup_panic` / `nmi_panic` | 无编程接口 |
| `octeon-wdt` | 每核软件心跳 + 两级周期 | 同类先例 |
| `psi` | 系统级 stall | 无 per-CPU；本内核未开 |
| `watchdog_pretimeout` + governor | 复位前动作 | 不是检测 |
| `[RFC] pretimeout notifier governor` | 未合入 | 钩子路线未被接受 |

### 4.2 提交序列

1. `kernel/watchdog: export lockup event counters and watchdog_thresh`
   —— 给已有计数加 getter + 导出 thresh（+ `Documentation/admin-guide/lockup-watchdogs.rst` 一段）
2. `watchdog: liveness-wdt: stop refreshing a domain watchdog on lockup events`
   —— 驱动 + DT binding（**不用字符串 ops selector**，按 `compatible` 分变体）+ selftest

### 4.3 仍会被质疑的点

| 质疑 | 回答 |
| --- | --- |
| "为什么不直接 `softlockup_panic=1`" | panic 走 PSCI `FULL_RESET`，会连带重启同 SoC 的实时核；平台要"只复位本 LM" |
| "为什么不读 sysfs 让用户态做" | 安全动作不应依赖用户态读文件成功；驱动内闭环可在无人值守时工作 |
| "为什么不用 PSI" | 无 per-CPU，且本类嵌入式内核未开 |

## 5. 验证矩阵（按评审重写）

前置断言（每条实验前脚本化）：`/proc/sys/kernel/watchdog`=1、`watchdog_thresh`=5、
`watchdog_cpumask` 含被测核（含 CPU5）、`dmesg | grep "Disabling watchdog on nohz_full"` 为空。

| # | 项 | 判据 | 期望 |
| --- | --- | --- | --- |
| V1 | M7 硬件在计数 | 两次读 `WDOG5_CNT`（`0x424B0004`），`CS.EN=1`、`INT=0` | CNT 递减；`rmmod`/复位前后对比 |
| V2 | M7 卡死 → 只复位 LM1 | fault-inject 造真卡死 | SM `Reset LM 1` + `reason=fccu, errId=21`；AP uptime 连续 |
| V3 | M7 复位延迟 | 从后台通道最后一次 feed 起算 | ≈0.95 s（MIN=400 + DELAY=550）；V1 的 `CNT` 回读用来核对 LPO 实际频率 |
| V2b | `k_panic` 路径 | `m7-fault-inject.py --case crash_panic` | SM `Reset LM 1` + errId=??（需先记录 `FAULT_M7_RESET` 的实际 errId），AP 连续 |
| V16 | LM1 复位后的 WDOG5 状态 | 复位后重新起 M7，读 `CS.EN` 与 `CNT` | 复位应清零 `CS.EN`；若仍为 1 → 重启即复位循环，必须修 |
| V4 | 计数接口 | `debugfs .../events` + `test_lockup` 注入 | 无事件恒 0；注入后 +1 |
| V5 | WDOG4 硬件在位 | 两次读 `0x424A0004`（CNT）、`CS.EN=1` | 递减；`disarm` 后 `CS.EN=0` |
| V6 | **WDOG4 → 只复位 LM2**（此前从未验证） | `insmod timeout_ms=5000` + debugfs `force_stop_feeding` | SM `Reset LM 2` + `errId=20`（与 WDOG3 的 19 可区分）；M7/SM 连续 |
| V7 | 空闲 10 min / 正常业务 10 min | 不复位 | 负向 |
| V8 | CPU 忙但健康 | `stress-ng --cpu-load 70` + `chrt -f 99 taskset -c 5 busy` 10 min | **不复位**（`chrt` 不能触发 softlockup：stopper 属 `stop_sched_class`，高于 RT） |
| V9 | 正向检出 | `CONFIG_TEST_LOCKUP=m` + `insmod test_lockup.ko time_secs=40 disable_preempt=1` | events +1 → 停喂 → `Reset LM 2` |
| V10 | V9 × 20 轮（`timeout_ms=5000`, `thresh=5`） | 每轮只复位 LM2 | 无一次整片复位 |
| V11 | 卸载 | `rmmod` 后读回 `CS.EN=0`，等 2×timeout | uptime 连续；disarm 失败时应拒绝卸载 |
| V12 | 误检可控 | `action=log` 跑 30 min 业务 | events>0 时只记日志、不复位 |
| V13 | 双 flavor 构建 | `make linux-check KERNEL_FLAVOR=rt` 与 `KERNEL_FLAVOR=cobalt`，各自 prepare + 打本地补丁 | 两个 flavor 都能编出同版本补丁的 Image/modules |
| V14 | cobalt 冒烟 | 引导 `7.2.8-imx95`：`watchdog_cpumask` 含隔离核、`test_lockup` 注入 → events +1 → `Reset LM 2` | 与 rt5 一致的兜底行为 |

## 6. 风险与已知缺口

1. **检测器默认没编** → 装了驱动但零防护（fail-open）。必须把 `SOFTLOCKUP_DETECTOR=y` 作为改动项并前置断言。
2. **`softlockup_panic≠0`** → 内核先 panic → 整片复位（用户态一条 `echo` 就能造成）。
3. **`nohz_full` 与 `watchdog_cpumask`**：默认不检测隔离核；本方案显式纳入 CPU5，需复测抖动。
4. **多通道削弱硬件兜底**（M7）：任何活通道都会喂硬件狗。
5. **`WDOG32` CS write-once**：arm 未置 `UPDATE=1` → `disarm` 静默失败 → `rmmod` 后自复位。
6. **`remove()` 返回值无效**：所有"拒绝卸载"的承诺要用引用计数或回读校验实现。
7. **panic/oops 路径不在本方案范围**：`panic_on_oops`/`panic=10` 仍走 PSCI 整片复位。
7b. **cobalt 的覆盖缺口**（§8 情形②）：oob 任务钉单核死循环且 poll 在其它核时，WDOG4 仍被刷新 → 不复位、events 也不增。
7c. **JTAG 调试会被 WDOG5 打断**（`enableDebug=true` + SM `IPG_DEBUG_CM7` 屏蔽）：调试期需临时关看护。
8. **CM7 debug halt 时 WDOG5 被门控**（M7 侧威胁模型缺口）。
9. **一期不做 suspend/resume 与干净 reboot**：suspend 期间 poll 不跑会误复位。
10. **构建与落盘**：模块 staging、DTS patch bundle、`validation.json` 的 dtb 哈希都要进发布链。

## 7. 回滚

- 驱动：`rmmod`（回读 `CS.EN=0` 验证）或 DT `status="disabled"`。
- 内核 config：`SOFTLOCKUP_DETECTOR=n` 重编，并撤掉 sysctl drop-in（`watchdog_thresh`/`watchdog_cpumask`）。
- 补丁：从 `patches/linux/local-lockup-events/` 移除后重 prepare。
- M7：`git revert` 或去 dts 节点。

## 8. 多 flavor：rt5 与 cobalt 都要维护

两个 flavor 都在用（`Makefile:31-48`：`KERNEL_FLAVOR=rt|cobalt`，各自独立的 sources/build/modules/artifacts）：

| 项 | rt5（`7.2.8-rt5-imx95`，板上运行中） | cobalt（`7.2.8-imx95`，Dovetail + Xenomai 3.3.3） |
| --- | --- | --- |
| 配置来源 | `config/linux/imx95.config` + `rt.config`（叠加） | `config/linux/imx95.config`（无叠加层） |
| 检测器现状 | `# CONFIG_SOFTLOCKUP_DETECTOR is not set` | 同（`out/linux/cobalt/build/.config`） |
| `NO_HZ_FULL` | 已开，`nohz_full=5` ⇒ 该核被排除（`HK_FLAG_KERNEL_NOISE`） | **未开**。注意：`watchdog_cpumask` 取的是 `HK_TYPE_TIMER = HK_FLAG_KERNEL_NOISE`（`include/linux/sched/isolation.h:24-32`），只有 `nohz_full=` / `isolcpus=nohz` 会设它（`kernel/sched/isolation.c:318-340`）；**裸 `isolcpus=5` 只设 DOMAIN**（`:375-377`）⇒ cobalt 的隔离核**默认仍在检测范围内**，不需要额外加 cpumask，但会承担相应抖动，需在 cobalt 上补一次 cyclictest |
| 内核补丁 | 同一份 `kernel/watchdog.c` 改动 | 同一份，需 rebase 到 cobalt 源树 |
| 驱动 | 同一份 | 同一份（ioremap/clk/FCCU 都在 root domain） |
| 检测语义 | 业务在 Linux 域 ⇒ softlockup 检出 → events +1 | 分两种情形，**不能笼统说"仍会复位"**：<br>① **poll 与卡死同核 / 全局**：poll 跑不了 → 无人喂 WDOG4 → 20 s 后复位 LM2（这时 events 不会 +1，因为检测器也饿死）；<br>② **卡死只在某核、poll 在别的核**：poll 照常刷新 WDOG4 ⇒ **永不复位**，events 也不增 —— 这是 cobalt 下的**真实覆盖缺口**（对应 Xenomai oob 任务钉单核死循环）。<br>缺口处理：一期内接受并在 V14 里显式记录；后续若要覆盖，需要 Cobalt 侧产出进度令牌再纳入判据 |
| 告警面 | `softlockup_count/hardlockup_count` | 同上 |

**补丁的归档方式**：机制见 §3.2 的 `--extra-patch` 白名单。两个 flavor 共用一份源码改动的目录布局：

- `patches/linux/7.2-rt5/` 与 `patches/linux/7.2.8-cobalt-3.3.3/` 的 `manifest.json`/`SHA256SUMS`
  会校验**每个被改文件**的哈希（`scripts/linux/linux-rt.py:26-45`、`linux-cobalt.py:10,17`）。
  我们的补丁若塞进这两个 bundle，`check-linux` 会直接判不一致。
- 因此新增独立目录 `patches/linux/local-lockup-events/`：
  ```
  patches/linux/local-lockup-events/
  ├── 0001-kernel-watchdog-export-lockup-counters-and-thresh.patch
  ├── apply.py            # apply / revert / status，按 flavor 应用到 out/linux/<flavor>/sources/linux
  └── README.md           # 应用顺序：先 check-linux（校验固定 bundle），再 apply 本地补丁
  ```
- 内核升版时：两个 flavor 各跑一次 `check-linux` + `apply.py status`，确认补丁仍是 "applied and clean"，
  冲突面预期 < 20 行。

**两个 flavor 的验证顺序**：rt5 全量（V1–V12）→ cobalt 冒烟（V13/V14）。cobalt 不承诺长期双跑，
但每次内核/补丁升级都要过一遍 V13（编译 + 补丁干净）与 V14（一次 `Reset LM 2`）。
