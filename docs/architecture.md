# cord-firmware 架构（M7 视角）

> 本仓库只负责 M7 侧固件：跨核底座 `lib/intercore` + 节点应用 `apps/node`。
> 整板（A55/M7/M33 三域）与看护权威链见 `cord-bsp/docs/subsystems/intercore/three-domain-supervision.md`，
> 当前状态与待验证项见 [status.md](status.md)。

## 1. 分层与耦合边界

```text
apps/node/            业务：echo / control / latency 三通道；health.c 管 task_wdt
        │             只调用 ic_link_* / ic_clock_* / ic_region_*，不 include OpenAMP
        ▼
lib/intercore/link.h  公共 API（<stdint.h> + message.h，不泄漏 rpmsg/metal 类型）
        │
lib/intercore/link.c  唯一 OpenAMP 适配层：rproc_virtio_* / rpmsg_* / metal_io_* / 资源表解析
        │
        ▼
OpenAMP（Zephyr subsys）+ MU7 + 共享内存（vring 0x8800_0000、rsc 0x8822_0000）
```

约束：换传输（MU7 → 其它 mailbox）或换 SoC 只改 `link.c`；协议语义只写在 `message.h`。

## 2. 核间链路（只画核间，不含 EtherCAT）

```text
                    A55 ×6 · Linux (LM2)
                    ┌───────────────────┐
                    │ PREEMPT_RT + 主站 │
                    └──┬─────────────┬──┘
          ② rpmsg ⇄    │             │   ① SCMI ⇄
        ┌──────────────┘             └──────────────┐
        ▼                                           ▼
   ┌──────────────────┐   ③ SCMI ⇄   ┌──────────────────────┐
   │ M7 · Zephyr      │◀────────────▶│ M33 · SM (LM0)       │
   │ (LM1) node       │              │ SCMI/LMM/FCCU/WDOG   │
   └──────────────────┘              └──────────────────────┘

   单向复位边：M33 ─④ lm_reset(LM2)─▶ A55      M33 ─⑤ lm_reset(LM1)─▶ M7

   环：A55 ─①→ M33 ─④→ A55
       A55 ─②→ M7 ─③→ M33 ─④→ A55
       M7  ─③→ M33 ─⑤→ M7
```

与 M7 相关的是 ②（rpmsg，主力）、③（SCMI 客户端）、⑤（被复位）。

## 3. 与 BSP 的接口契约

| 项 | 约定 | 由谁维护 |
| --- | --- | --- |
| vrings | `0x8800_0000` 起 4 个 vring（各 `0x8000`） | cord-bsp DTS `no-map` + Zephyr 资源表 |
| vdev buffer | `0x8802_0000` 起 `0x100000`（256 个 4 KiB 缓冲） | 同上 |
| resource table | `0x8822_0000` 起 `0x1000`，M7 写模板，Linux 读取/打补丁 | `resources` 模板 + `CONFIG_OPENAMP_RSC_TABLE` |
| MU 通道 | MU7，M7 用 B 侧 | `apps/node/app.overlay` 的 `mbox-consumer` |
| 端点命名 | 三个端点统一 `rpmsg-raw`（Linux `rpmsg_chrdev` 按名绑定） | `link.c` `IC_ENDPOINT_NAME` |
| 消息协议 | magic `FWLB`、16 B 头、`HELLO` 带 `proto_version/caps`、载荷 ≤480 B | `lib/intercore/message.h` |
| 共享数据区 `region` | 可选，`FW_SHM_ADDR/SIZE` 编译宏，默认关闭 | 见下节 |

## 4. 内存：M7 视角（完整划分见 cord-bsp 文档 §4）

```text
0x0000_0000  ITCM 256 KiB     代码（zephyr,flash=&itcm）
0x2000_0000  DTCM 256 KiB     数据/栈（zephyr,sram=&dtcm）
0x2038_0000  M7MIX 1 MiB      SM 授权给 M7 的私有窗（Linux 不可见）
0x4A06_0000  M7MIX 256 KiB    同上（第二段）
0x8000_0000  DDR 窗起点        授权 0x8000_0000–0x89FF_FFFF；
                              SM 扩窗后 M7 实测可访问 0x8800_0000–0x89FF_FFFF（32 MiB）
              ├ vring/vdevbuffer/rsc  约 1.08 MiB（0x8800_0000 起）
              ├ 空闲 896 KiB + 832 KiB（0x8812_0000 / 0x8823_0000）
              └ region 29 MiB @0x8830_0000（FW_SHM_ADDR=0x88300000, SIZE=0x1D00000）
```

- **SRAM 不放共享数据**：TCM 只有 512 KiB 且是 M7 本地实时执行用；Linux 看不到。
- `region` 与 rpmsg 的区别：vring+端点+16 B 消息头（≤480 B/条）是 rpmsg；`region` 是无消息头、
  无拷贝的裸数据窗（当前 1 MiB）。
- 尺寸：29 MiB（`0x8830_0000`–`0x89FF_FFFF`）。这需要 SM 配置里给 M7 的 `DDR DATA` 窗
  （cord-bsp 计划 P0b，已实板验证：16/29 MiB 自检均 `mismatches=0`）；超过 `0x89FF_FFFF` 会 BUS FAULT。
- 构建：`-DFW_SHM_ADDR=0x88300000 -DFW_SHM_SIZE=0x1D00000`；`FW_SHM_ADDR=0` 即关闭。

## 5. 看护（M7 侧）

- `apps/node/src/health.c`：`task_wdt_init(DEVICE_DT_GET(DT_NODELABEL(wdog5)))`，注册一个
  500 ms 通道，由 `K_PRIO_PREEMPT(10)` 的健康线程每 150 ms kick。
- 停喂 ⇒ WDOG5 超时 ⇒ SM `FAULT_WDOG5 → lm_reset (LM1)`，只复位 M7。
- 实测：`hang_irq` 注入后 SM 打印 `Reset LM 1, reason=fccu, errId=21`，AP uptime 连续；
  M7 重启后自动 `link ready: channels=3 payload=480`。

## 6. AP 单独复位后的自动重连（已实现，协议 v2）

M7 不重启就不会重新发 nameservice 公告，Linux 侧 `/dev/rpmsgN` 会消失；`virtio_get_status()`
观测不到掉线（旧实例被硬件复位，status 停在 `DRIVER_OK`）。实现方式：

- `region` 首 64 B 是控制头 `ic_region_hdr{magic 'ICBG', ver, flags, host_generation}`；
  Linux 每次启动写一个新代数（`liveness-wdt` probe，写后回读校验，并与 DT 的
  `firmware-data` 节点起点交叉核对）。
- `ic_link_run()` 每 200 ms 唤醒一次，比较代数；变化则先 `link_ready=false`、清掉
  `bound/dst/tx_ept/prev`、销毁端点，再重建（`rpmsg_create_ept()` 自动重新公告）。
  重建失败会保留重试意图（最多 5 次，之后停住并记一次 `LOG_ERR`）。
- 协议 v2：`IC_MSG_VERSION=2`，`caps` 新增 `IC_CAP_HOST_BOOT_ID`；v1 帧不再被静默忽略，
  会记一次版本不匹配日志。
- 之所以不用 OpenAMP 资源表的 vendor 条目：资源表模板由 Zephyr 上游维护，本地追加要改上游树；
  `region` 是本项目自有窗口，耦合更小。

实测：**扩窗前**（region 在 `0x88120000`）受控代数变化与真实 `lockup→WDOG4` 复位 AP 两种场景
均通过（`attached` + `/dev/rpmsg0..2` 自动恢复）。
**扩窗后（29 MiB @0x88300000）尚不可复现**：M7 能读到有效控制头（HELLO caps 含
`HOST_BOOT_ID`），但代数变化未触发重建 —— 见 cord-bsp `07-…计划.md` 的 P5（阻塞），
在关闭前不要按"已验证"描述该能力。
