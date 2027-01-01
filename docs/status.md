# 当前状态与已知问题（M7 通用底座 / 通用节点）

更新于 **2027-01-01**。本文记录 M7 侧固件底座的能力边界、实板证据、**已知问题**和待办，
供隔一段时间回看时快速恢复上下文。数字都有出处；没实测的一律写明"未验证"。

## 1. 结论摘要

M7 现已具备可复用的跨核底座（`lib/intercore`）与可运行的节点应用（`apps/node`）：
- **控制/诊断面（RPMsg/MU7）**：在 `frdm-imx95` 实板跑通回显、实时性打点、核内故障注入与看护；
- **数据面（`cord_ic_shm`，`apps/node/src/cord_shm.{c,h}`）**：已接入 `cord/ports/rtos` 纯核心库，配合 `cord-bsp/modules/cord-ic-shm`（`/dev/cord_ic_shm0`）在预留共享区 `+0x1000` 起发布 `ic_shm` 目录、安全页与状态环，同时保留前 64B `ic_region_hdr` 与 AP 复位重连兼容。

## 2. 代码结构

```text
zephyr/module.yml         仓库根声明为 Zephyr module（底座编成独立库）
lib/intercore/            通用跨核底座（与具体传输、具体业务无关）
  Kconfig                 CONFIG_IC_MAX_CHANNELS / CONFIG_IC_LOG_LEVEL
  message.h               线上消息格式：16 字节头 + 通道类型 + 通用状态码
  link.h/.c               链路：metal/rsc/vring/rpmsg 初始化、MU7 通知、分发、单帧计时
  clock.h/.c              高频时基：DWT 周期计数 + 启动时用 32.768 kHz 计数器标定 CPU 频率
  region.h/.c             共享数据区抽象 + 协议 v2 控制头（host_generation）
apps/node/                通用节点：底座的可运行形态
  src/main.c              注册通道与跨核数据面启动入口
  src/channels/           echo / control / latency 三个 RPMsg 通道
  src/cord_shm.{c,h}      CordOS ic_shm 共享内存数据面（对接 cord/ports/rtos）
  src/health.{c,h}        M7 WDOG5 看护与健康上报
```

约定：

- 接口前缀 `ic_`（`ic_link_*` / `ic_clock_*` / `ic_region_*`），通道实现是 `channel_<name>_handle()`。
- 业务只加通道，不改 link / clock / region 三层：`ic_link_add_channel()` 在 `main()` 里注册，
  必须在 `ic_link_init()` 之前（端点由 init 一次性创建）。
- **一个通道 = 一个 RPMsg 端点**，端点名统一 `rpmsg-raw`。原因：Linux `rpmsg_chrdev` 只按
  名字匹配（`drivers/rpmsg/rpmsg_char.c:534-536`），自定义名字拿不到 `/dev/rpmsgN`；
  而每个 NS 通告会建一个设备节点。
- `/dev/rpmsgN` 的序号由 Linux 按 NS 通告顺序分配，**不能用来认通道**：每个端点都回答
  `IC_MSG_HELLO`（由 link 层统一应答），host 用应答里的 `channel_type` 建映射。
- 非消息帧（老“原样回包”语义，原 rpmsg_echo 应用已删）只在 ECHO 端点上原样回包，
  500/500 的旧验收用例不需要改；其它端点收到非帧数据只计错误、不回包。

## 3. 实板已验证

| 项目 | 结果 | 证据 |
| --- | --- | --- |
| 老语义回显 | 500/500 通过（8/16/128/495/496 字节逐字节比对） | `cord-bsp docs/validation/raw/2026-11-12-echo.json` |
| M7 CPU 频率 | 799.9 MHz（DWT 对 32.768 kHz 标定，与 RM 第 3 章 800 MHz 上限一致） | 同上 realtime raw |
| 服务路径 total（MU 通知→应答发出） | p50 13.0 µs / p99 13.4 µs / **最坏 16.3 µs**，21999 对逐样本 | `raw/2026-11-12-m7-realtime.json` |
| 分量 | mu p50 4.9 / max 8.2 µs；svc p50 8.1 / max 11.4 µs | 同上 |
| A55 同条件基线 | `cyclictest -i1000` 30 s：min 4 / avg 15 / max 87 µs（空载） | 同批次执行 |
| 核内故障恢复 | 总线错误 / `k_panic` / 关中断死循环：`recovery=enabled` 下 Linux `state` 仍报 `running`，**不自动恢复**；显式 `stop`/`start` 均成功恢复，A55 不重启 | `raw/2026-11-12-m7-fault.json` |
| **多端点** | 一个节点固件建出 **3 个 `/dev/rpmsgN`**（`name=rpmsg-raw`，src 1024/1025/1026）；`stop`→`start` 后设备重建、编号可复用 | 2026-11-12 实板，`state=running` + `ls /sys/class/rpmsg` |
| **HELLO 自描述** | `rpmsg0/1/2` → `channel=1/2/3`、`caps=0x0001/0x001d/0x0003`、`proto=2`、`status=0`、`cps≈799.9e6` | 2026-11-15 实板，逐端点 HELLO（v2 起 control 端点报告 REGION+HOST_BOOT_ID） |
| **幂等上限协商** | `HELLO.max_payload=480`（实测值，与 512−16−16 推导一致） | 同上 |
| **跨核共享区 region** | 1 MiB @`0x88120000`；启动日志 `region=on`、`region selftest mismatches=0`、rpmsg echo 通过 | 2026-11-15 实板 |
| **AP 复位后端点自动重连** | lockup→WDOG4 复位 AP 后：`remoteproc0=attached`（M7 未重启）、`/dev/rpmsg0..2` 自动恢复、M7 日志 `host rebooted … re-announcing 3 endpoints` | 2026-11-15 实板 |
| **回环（新固件）** | 500/500、0 超时 0 错误（8/16/128/495/496，走 ECHO 端点） | `cord-bsp docs/validation/raw/2026-11-12-m7-multiep-echo.json` |
| **延迟 A/B（MBOX vs IPM）** | 同 boot 各 3 轮 21999 对：`total` p50 13.84（mbox）/13.78（ipm）、p99 14.15–14.23 / 14.05–14.35；尾部尖峰两边都有 | `raw/2026-11-12-m7-ab-{mbox,ipm}-r{1,2,3}.json` |
| **动态重载** | `stop`（设备消失）→`start`（设备重建）→ HELLO 全部正常，不重启 Linux、不烧 flash | 同上实测 |

汇总见 `cord-bsp docs/validation/2026-11-12-m7-realtime-fault.json`（标注了"人工汇总"+复现命令）。

## 4. 已知问题

### 4.1 代码层（可以直接修的）

1. **单帧上限现在按协商值取，但仍然是单帧**。`link.c` 在 init 后用
   `rpmsg_virtio_get_tx_buffer_size()` 落定运行期上限 `max_payload`：该函数在 device 角色下
   返回的是 `desc.len - sizeof(struct rpmsg_hdr)`，再减本层 16 字节帧头，所以成帧载荷上限是
   **480**（512 − 16 − 16），非帧原样回包是 496；`HELLO.max_payload` 报前者。超长时回一条
   `BAD_LEN` 状态应合并返回 `-EMSGSIZE`，不截断。剩余限制：超过 480 的载荷只能靠分片，
   本层还没做分片。
2. **单帧 total 只能延后一帧回报**。应答发出前拿不到自己的 svc，因此应答里带的是
   "本条 mu + 上一条已完成消息的 svc/total"（用 `prev_seq` 标明归属）。host 必须按 seq 配对，
   最后一条样本缺 svc。这是协议约束，不是 bug —— 但任何新写的 host 工具都必须遵守，
   不能把两个分位数相加当路径延迟（上一版就是这么错标的）。
3. **非消息帧用 `IC_SEQ_UNSET` 作哨兵**。老回显流与 LATENCY 混跑时，host 必须跳过
   `prev_seq == 0xFFFFFFFF` 的样本，否则会与真实 seq 0 混配。

### 4.2 证据层（结论成立但前提要记录）

4. **`recovery=enabled` 无效这一结论有前提**。实测时该属性为 `enabled` 且已写进报告；
   若换内核/驱动后该属性默认 `disabled`，同样的现象不能归因于"recovery 机制失效"。
   工具现在会在注入前记录该值，但**没有**尝试写 `recover` 主动触发恢复路径。
5. **"A55 不受影响"只证明了不重启**。判定依据是 A55 uptime 连续，未做 A55 侧延迟/吞吐对照，
   也没有验证 M7 崩溃瞬间 Linux 上是否有其它副作用（如 rpmsg 设备残留）。

### 4.3 架构层（未验证，需要单独授权）

6. **SM 侧看护路径完全没验证**。`WDOG5` 未由固件使能；`mx95evk.cfg:418,433-437` 落在
   **M7 EENV** 区块（区块头 `:340`），`FAULT_M7_LOCKUP`/`FAULT_M7_RESET`/`FAULT_WDOG5 →
   lm_reset` 复位的是 **LM1 = M7 自己**，不能用来证明"只复位 AP"。AP 对应的是 A55
   non-secure 区块（区块头 `:550`）里的 `PERLPI_WDOG3/4`（`:518-519`）与 `FAULT_WDOG3/4 →
   lm_reset`（`:546-547`），而 Linux DT 恰好只启用了 `wdog3`（`imx95-15x15-frdm.dts:1045`）；
   **已实测（2026-11-13）：确实是"只复位 LM2(AP)"**。做法：临时用
   `/etc/systemd/system.conf.d/99-wdt-test.conf` 把 `RuntimeWatchdogSec` 置 0 并
   `systemctl daemon-reexec` 让 systemd 交出 `/dev/watchdog0`，再用一个只打开不喂狗的
   进程武装看门狗（timeout=60 s）。结果：武装后约 63 s AP 掉线、约 41 s 后重新起来
   （`journalctl --list-boots` 有 -1/0 两段，跨 off-by-one 保留）；SM 串口
   （`/dev/ttyACM1`）只打印一行：

   ```
   Reset LM 2, reason=fccu, errId=19
   ```

   即复位作用域是 **LM2=AP**，不是 `LM1`（M7）也不是 `Board`/`sys_reset`；复位后 SM 没有
   再打启动横幅。**仍未验证**：M7 是否真的"连续"（需要 M7 固件在跑才能观测 uptime），
   以及 `Reset LM 2` 之后 M7 侧旧 rpmsg 端点是否需清理。
7. **共享内存数据面未启用**。`region.c` 默认地址 0：`[0x88120000,0x88220000)` 这个候选固件窗
   未在 Linux DT 预留，且 `linux_cma` 的 alloc-ranges 可能覆盖它。启用需要 BSP 侧改 DT + 处理冲突。
8. **没有真实外设负载**。所有延迟数据都是空载、无中断/DMA 竞争的条件，**不能**当作硬实时
   截止时间已验收。接 SPI/CAN 采集后必须重测。
9. **多端点 + HELLO 已上板验证（2026-11-12）**，3 个 `/dev/rpmsgN`、HELLO 各报自己的
   通道、`max_payload=480`、回环 500/500、重载后重建都成立。仍**未验证**的两项：
   ① `ic_link_send()` 主动上报还没有在-tree 消费者（未跑过真实事件流）；
   ② **MBOX vs IPM 已做同 boot A/B（2026-11-12，各 3 轮 21999 对，交替启动）**：
   `total` p50 13.84 vs 13.78 µs（+0.06）、p99 14.15–14.23 vs 14.05–14.35（重叠）、
   `svc` p50 8.98 vs 8.90（+80 ns）；max 尾部两种后端都有偶发尖峰
   （`mu_max` 8.3→17.4 µs 两边都出现），因此“MBOX 实时性更差”不成立。
   仍**未验证**：`ic_link_send()` 主动上报没有在-tree 消费者。
   注：本版 p50 13.8 比历史基线 13.0 高约 0.8 µs，这是两种后端共有的代码变化（应答路径
   新增互斥锁 + P0 的 module/LOG 拆分）或本次 boot 条件，与通知方式无关；未单独归因。

### 4.4 跨仓库约束

9. **协议必须与 cord-bsp 工具成对更新**。`message.h` 的 magic 仍是 `FWLB`、
   版本 1；改字段要同步 `cord-bsp/tools/rpmsg-bench.py`、`m7-fault-inject.py`、
   `rpmsg-check.py`（三者各有 HELLO 常量的手抄副本），数据面 `ic_shm` 字段变更则与
   `cord/base/libcord` 成对校验。数值漂移由 `HELLO.proto_version`
   在运行期暴露（`decode_hello` 直接拒绝不匹配版本），尺寸漂移由两侧 `static_assert` 与
   单测拦住。
10. **构建环境有坑**：容器里必须 `PATH=/workspace/cord-bsp/.venv/bin:$PATH` 且
    `ZEPHYR_BASE=/workspace/cord-bsp/source/zephyr`（不是 `$HOME/Work/zephyr`，那不在 west 工作区里）。

## 5. 下一步（按优先级）

1. **SM 的 LM 与看门狗盘点 + "A55 卡死只复位 AP" 长期稳定性验收**。
2. 接一路外设（LPSPI 或 CAN1）做带负载的延迟重测 —— 补第 8 条，同时验证 pinmux/TRDC。
3. 共享数据区启用（改 Linux DT + 确认 CMA 不冲突）—— 补第 7 条。
4. 修第 1 条（512 上限）—— 与上面任一改动一起做。

## 6. 复现方式

构建（在 `ubuntu-dev:26` 容器内，仓库挂在 `/workspace`）：

```bash
export PATH=/workspace/cord-bsp/.venv/bin:$PATH
export ZEPHYR_BASE=/workspace/cord-bsp/source/zephyr
cd /workspace/cord-firmware && FW_OUT=/tmp/fwout make node
```

部署与验证（在目标板上，`<user>@<board-ip>`，需要 sudo）：

```bash
sudo cp zephyr.elf /lib/firmware/rproc-remoteproc-cm7-fw
echo stop  > /sys/class/remoteproc/remoteproc0/state   # 若已在运行
echo start > /sys/class/remoteproc/remoteproc0/state
python3 /tmp/rpmsg-check.py  --device /dev/rpmsg0 --output echo.json  --count 100
python3 /tmp/rpmsg-bench.py  --device /dev/rpmsg0 --output bench.json --count 20000 --warmup 2000
python3 /tmp/m7-fault-inject.py --case crash_bus --case hang_irq --restart-after --output fault.json
```

注意：故障注入会真的把 M7 打死，`--restart-after` 才会恢复；只走 runtime（不烧 flash.bin）。

## 7. 变更记录

- `eba2ad5` 抽出可复用底座（初版，命名 `rpmsg_base`），加 A1/A2 通道
- `3e27542` README 记录通道划分与文件职责
- `cd792a5` 改名 `lib/intercore` + `apps/node`，修 7 项 review 问题
  （svc 错位、ack 失败仍注入、`max_mu` 语义、短载荷静默丢弃、RESET 未清极值、
  非帧 seq 哨兵、时基注释），并改用逐样本 total 统计
- 未提交批次（多端点 + 兜底同步）：每通道一个 `rpmsg-raw` 端点 + `IC_MSG_HELLO` 自描述；
  载荷上限改按 `rpmsg_virtio_get_tx_buffer_size()` 落定（成帧 480）；删 `apps/rpmsg_echo`；
  底座按 Zephyr 库提供门面（`zephyr/module.yml` + `zephyr_library`、`Kconfig` 的
  `CONFIG_IC_*`、`LOG_MODULE_REGISTER(intercore)` 取代 `printk`）
- 未提交批次（双向发送）：`ic_link_send()` / `ic_link_bound()` / `ic_link_channel()`；事件帧用
  `IC_MSG_FLAG_EVENT` + 独立事件序号；host 侧新增 `Endpoint::read()` / `Session::receive()`。
  **未上板**。通知层已从 IPM 切到 MBOX DT API（`mbox_register_callback_dt` /
  `mbox_send_dt`，overlay 用 `mbox_consumer` 节点，寄存器 1）。依据：Linux `fsl,imx95-mu` 走
  generic xlate（`chan = type*4 + idx`），DT 的 `<&mu7 0 1>`/`<&mu7 1 1>` 对应 TR1/RR1；
  通道号与 payload（`vqid<<16`）均未变。待板端重验通知与延迟。
