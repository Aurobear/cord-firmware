# Cord Firmware (`cord-firmware`)

源码：[Aurobear/cord-firmware](https://github.com/Aurobear/cord-firmware)（开源，Apache-2.0，见 [LICENSE](LICENSE)），默认主分支 `main`。
恢复依赖见 [BSP 离线归档](../cord-bsp/docs/guides/offline-archive.md)。

M7/M33 等协处理器的自有 RTOS 固件工程；当前包含 FRDM-i.MX95 **M7 通用跨核底座（`lib/intercore`）与通用节点应用（`apps/node`，集成 `cord/ports/rtos` 与 `ic_shm` 共享内存数据面）**。不是 Zephyr 内核分叉，也不是 Linux 用户态驱动仓库。

## 1. 范围与依赖

三仓严格单向解耦：`cord-bsp` 负责平台与内核集成，`cord` 提供平台无关的运行时与可移植 `ports/rtos` 纯核心库，本仓库负责把纯核心装成目标 MCU 的可运行固件。

```text
Work/
+-- cord-bsp/          启动链、Linux、DTB、内核模块、rootfs、统一源码/west 版本锁
+-- cord-firmware/     本仓库：协处理器 RTOS 固件工程
|   +-- lib/intercore/ 通用跨核控制/诊断底座：消息格式 + RPMsg/MU 链路 + DWT 时基 + 共享区
|   +-- apps/node/     通用节点应用：RPMsg 通道 + cord_shm（ic_shm 1kHz 无锁数据面）
|   `-- build/         本地构建缓存、日志、发布集合（忽略）
+-- cord/              平台无关机器人运行时、HAL 与 ports/rtos 纯核心导出
+-- cord-bsp/source/   Zephyr 内核、板级支持和 west 模块
`-- cord-bsp/.venv/    BSP 管理的 Python 构建工具环境（忽略）
```

- 自有 M33 应用将来也放本仓库，但目前未实现，不预建空项目。
- NXP SM/OEI、TF-A、U-Boot 仍归 BSP 启动链，不因运行于 M33 而迁入这里。
- 不复制 Zephyr/modules/venv；继续使用 [BSP 版本锁与 west 管理](../cord-bsp/docs/guides/workspace-and-sources.md)。BSP 对外提供开发环境入口；本仓库自行编译和发布产物，不调用 BSP 内部脚本。也可使用其他兼容的 Zephyr 环境。
- 应用路径从 Makefile 所在目录推导，可覆盖 `FW_OUT`、`BOARD`、`JOBS`。环境接口为 `ZEPHYR_BASE`、`PATH`、`ZEPHYR_TOOLCHAIN_VARIANT` 与对应工具链变量；不解析 BSP 内部配置。

## 1.1 当前状态与已知问题

能力边界、实板证据、已知问题（含未验证项）与下一步统一维护在
[当前状态与已知问题](docs/status.md)。回看项目先读那一页，不要从提交历史推断现状。

## 2. 应用组成

只有一个应用 `apps/node`（通用节点）；不再保留单独的最小回声工程，老“原样回包”
语义由它的 ECHO 端点承担。

| 文件 | 职责 |
|---|---|
| [apps/node/CMakeLists.txt](apps/node/CMakeLists.txt#L3) | 接入外部 Zephyr 构建系统 |
| [apps/node/prj.conf](apps/node/prj.conf#L1) | 应用 Kconfig（OpenAMP/MBOX/MU7） |
| [apps/node/app.overlay](apps/node/app.overlay#L1) | 共享内存、resource table、MU7 的应用配置 |
| [apps/node/linker.ld](apps/node/linker.ld#L1) | 资源表链接布局 |
| [apps/node/src/main.c](apps/node/src/main.c#L27) | 注册 RPMsg 通道并启动 `cord_shm` 跨核数据面与事件循环 |
| [apps/node/src/cord_shm.c](apps/node/src/cord_shm.c#L1) | 基于 `cord/ports/rtos` 在预留共享内存 `+0x1000` 起发布 `ic_shm` 目录、安全页与 1kHz 状态环 |

## 2.1 通用跨核底座（lib/intercore）与通用节点（apps/node）

`lib/intercore` 是给所有 M7 应用复用的基础层，`apps/node` 是它的可运行形态：

```text
zephyr/module.yml         把本仓库根声明为 Zephyr module（底座编成独立库）
lib/intercore/CMakeLists.txt  zephyr_library_named(intercore)，不靠 app 的 target_sources
lib/intercore/Kconfig      CONFIG_IC_MAX_CHANNELS / CONFIG_IC_LOG_LEVEL
lib/intercore/message.h   线上消息格式：16 字节头 + 通道类型 + 通用状态码
lib/intercore/link.h/.c   链路：metal/rsc/vring/rpmsg 初始化、MU7 通知、分发、单帧计时
lib/intercore/clock.h/.c  高频时基：DWT 周期计数 + 启动时标定 CPU 频率
lib/intercore/region.h/.c 共享数据区抽象（默认关闭，地址须先在 Linux DT 预留）
apps/node/src/main.c      注册通道（每个通道一个 RPMsg 端点）
apps/node/src/channels/   echo（回显）/ control（信息、心跳、故障注入）/ latency（打点）
```

命名约定：`ic_` 前缀表示底座提供的接口（`ic_link_*`、`ic_clock_*`、`ic_region_*`），
通道接口是 `channel_<name>_handle()`；通道在 `main()` 里用 `ic_link_add_channel()` 注册，
且必须在 `ic_link_init()` 之前。新增业务只加通道，不改三个基础层。

底座按 Zephyr 库的样子提供门面：

- **打包**：仓库根 `zephyr/module.yml` 声明为 module，`apps/node` 用 `ZEPHYR_EXTRA_MODULES`
  引入。注意 `zephyr_library()` 只在 module/kernel 模式下生效，应用模式 `add_subdirectory`
  编出的库不会被链接（`extensions.cmake` 会告警）。
- **配置**：`CONFIG_IC_MAX_CHANNELS`（通道数，决定静态上下文数组大小）、
  `CONFIG_IC_LOG_LEVEL`（底座日志级别）在 `lib/intercore/Kconfig`，取值可在
  `build/node/zephyr/.config` 核对。
- **日志**：`LOG_MODULE_REGISTER(intercore, CONFIG_IC_LOG_LEVEL)` + `LOG_*`，
  应用侧是 `node` 模块；`prj.conf` 用 `CONFIG_LOG_MODE_MINIMAL=y` 保持体积。

**一个通道 = 一个 RPMsg 端点**，端点名统一 `rpmsg-raw`：Linux `rpmsg_chrdev` 只按名字匹配
（自定义名字拿不到 `/dev/rpmsgN`），每个 NS 通告建一个设备节点。`/dev/rpmsgN` 的序号由
Linux 按通告顺序分配，不能用来认通道：每个端点都回答 `IC_MSG_HELLO`，host 用应答里的
`channel_type` 建映射。非消息帧只在 ECHO 端点上按老“原样回包”语义回包（原来由已删的
`rpmsg_echo` 工程提供），旧用例无需修改。

单帧载荷上限由 `link.c` 在 init 后用 `rpmsg_virtio_get_tx_buffer_size()` 按协商值落定
（成帧载荷当前 **480** = 512 − 16 rpmsg 头 − 16 本层头；非帧原样回包上限 496），并经
`HELLO.max_payload` 告知 host；超过上限回一条 `BAD_LEN` 状态应合并返回 `-EMSGSIZE`，不截断。

计时口径：一条应答装不下本条消息的 svc（应答发出后才知道），所以应答带"本条 mu + 上一条已完成消息的
svc/total"，host 按 `prev_seq` 配对还原逐帧 total；不要用两个分位数相加代替逐样本统计。
统计口径：`INFO` 报全局聚合（含 HELLO/非法类型/非帧消息），`LATENCY` 的最大值是它自己通道的，
两者不能相加。

**双向发送**：请求/应答之外，M7 可以用 `ic_link_send(ch, payload, len)` 主动上报事件（任意上下文、
不阻塞）。约束三条：① 必须已绑定（host 至少发过一条消息，remote 侧才知道对端地址），否则返回
`-ENOTCONN`；② 帧头 `flags` 置 `IC_MSG_FLAG_EVENT`，seq 来自独立的事件序号，host 不能拿它当应答配对；
③ 与应答共用通道 `tx[]`，用一把 mutex 串行化，`trysend` 满 buffer 时返回负值、由调用方计数或丢弃。
目前仓库里还没有事件的消费者（第一个会是心跳/看护通道），host 侧已备好 `Session::receive()`。

Linux 侧的跨核共享内存数据面（`ic_shm`）由 `cord` 的 `base/libcord` 与 `tools/cordctl` 提供，
控制/诊断通道则由 `cord-bsp/tools/` 的 RPMsg 工具与本仓 `message.h` 成对维护。

跨核协议与 Linux 侧原理见 [RPMsg/OpenAMP 调用链](../cord-bsp/docs/subsystems/intercore/rpmsg-openamp.md) 与 [跨核专题总览](../cord-bsp/docs/subsystems/intercore/README.md)。

`lib/intercore` 的 C 源只能在容器里编译；本机 clangd 需要编译数据库时，先构建一次再用
`python3 scripts/gen-clangdb.py` 生成 `build/compile_commands.json`（仓库根的 `.clangd`
指向它），否则诊断全是 "zephyr/kernel.h 找不到"。

## 3. 构建与独立部署

在现有 Ubuntu 26 开发容器内进入本仓库：

```bash
source /path/to/cord-bsp/scripts/zephyr/env.sh
make check
make node JOBS=8
```

```text
apps/node + 已激活的 Zephyr 开发环境
                  |
            make node
                  |
      build/node/                 固定增量编译树
      build/logs/node-build.log   当前构建日志
      build/artifacts/node/      ELF/DTS/config/SHA256SUMS
                  |
      scp ELF 到实际目标文件系统
                  |
      Linux remoteproc 加载，或 U-Boot 提前加载后 Linux attach
```

本仓库只构建应用，不制作 SD、不自动连接或操作板子。部署位置与两种加载方式见 [Zephyr 构建与加载](../cord-bsp/docs/subsystems/zephyr-rtos.md)。remoteproc 加载到内存，不负责烧录。

BSP 不再提供业务固件的委托编译入口，也不要求本仓库存在。BSP 的 hello_world 保留为平台验证样例。集成时显式提供 ELF 文件，不依赖本仓库固定路径。

`.west`、Zephyr 与模块版本锁仍由 BSP 管理。BSP 环境入口在激活时校验依赖并导出 `BSP_ZEPHYR_REVISION`；应用构建仅使用标准环境变量和 west。使用其他兼容环境时，由环境提供者负责依赖一致性。

构建目录保留用于增量编译；源码位置变化时本仓库脚本重新配置 CMake。Python 工具环境由 BSP 在 `.venv/` 中创建和管理，应用不依赖它的目录名。编译通过不等于实板验证。
